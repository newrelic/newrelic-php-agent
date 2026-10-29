/*
 * Copyright 2020 New Relic Corporation. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * This file handles the initialization that happens once per module load.
 */
#include "php_agent.h"

#include <dlfcn.h>
#include <pthread.h>
#include <setjmp.h>
#include <signal.h>

#include "php_api_distributed_trace.h"
#include "php_environment.h"
#include "php_error.h"
#include "php_extension.h"
#include "php_frankenphp_gate.h"
#include "php_globals.h"
#include "php_header.h"
#include "php_hooks.h"
#include "php_internal_instrument.h"
#include "php_samplers.h"
#include "php_user_instrument.h"
#include "php_user_instrument_wraprec_hashmap.h"
#include "php_vm.h"
#include "php_wrapper.h"
#include "fw_wordpress.h"
#include "lib_aws_sdk_php.h"
#include "lib_guzzle4.h"
#include "lib_guzzle6.h"
#include "nr_agent.h"
#include "nr_app.h"
#include "nr_banner.h"
#include "nr_daemon_spawn.h"
#include "util_logging.h"
#include "util_memory.h"
#include "util_signals.h"
#include "util_strings.h"
#include "util_syscalls.h"
#include "util_threads.h"

#include "php_observer.h"

#if defined(__GLIBC__)
#if (((__GLIBC__) > 2) || (((__GLIBC__) == 2) && ((__GLIBC_MINOR__) > 17)))
#if defined(__x86_64__)
__asm__(".symver dlopen,dlopen@GLIBC_2.2.5");
__asm__(".symver dlsym,dlsym@GLIBC_2.2.5");
__asm__(".symver dlclose,dlclose@GLIBC_2.2.5");
#elif defined(__aarch64__)
__asm__(".symver dlopen,dlopen@GLIBC_2.17");
__asm__(".symver dlsym,dlsym@GLIBC_2.17");
__asm__(".symver dlclose,dlclose@GLIBC_2.17");
#endif
#endif
#endif

static void php_newrelic_init_globals(zend_newrelic_globals* nrg) {
  if (nrunlikely(NULL == nrg)) {
    return;
  }

  nr_memset(nrg, 0, sizeof(*nrg));
  nrg->ini.enabled.value = 1;
  nrg->ini.enabled.where = PHP_INI_STAGE_STARTUP;
  nrg->shared.current_framework = NR_FW_UNSET;
}

/*
 * Purpose : The customer-facing configurations newrelic.daemon.port and
 *           newrelic.daemon.address are aliases of each other.  However
 *           both cannot be set simultaneously.  This function examines
 *           whether each of these values has been set and returns a
 *           pointer to the daemon's address path. If both have been set,
 *           it returns a pointer to the string supplied by
 *           newrelic.daemon.address. If neither value has been set, a
 *           pointer to the default daemon location is returned.
 *
 * Returns : A pointer to the daemon's address path. The setting
 *           newrelic.daemon.address takes precedence over
 *           newrelic.daemon.port.
 */
static char* php_newrelic_init_daemon_path(void) {
  int port_is_set = nr_php_ini_setting_is_set_by_user("newrelic.daemon.port");
  int address_is_set
      = nr_php_ini_setting_is_set_by_user("newrelic.daemon.address");

  /* newrelic.daemon.address takes precedence */
  if (port_is_set && address_is_set) {
    nrl_warning(
        NRL_INIT,
        "Both newrelic.daemon.address and newrelic.daemon.port are set. "
        "Using newrelic.daemon.address: %s",
        NR_PHP_PROCESS_GLOBALS(address_path));
    return NR_PHP_PROCESS_GLOBALS(address_path);
  }
  if (port_is_set) {
    return NR_PHP_PROCESS_GLOBALS(udspath);
  } else if (address_is_set) {
    return NR_PHP_PROCESS_GLOBALS(address_path);
  }
  return NR_PHP_INI_DEFAULT_PORT;
}

/*
 * Zend uses newrelic_globals as the auto-generated name for the per-request
 * globals and then uses the same name to pass the per-request globals
 * as a parameter to the GINIT and GSHUTDOWN functions.
 */
#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wshadow"
#endif

/*
 * Initialize per-request globals.
 */
#ifdef TAGS
void zm_globals_ctor_newrelic(
    zend_newrelic_globals* newrelic_globals); /* ctags landing pad only */
#endif
PHP_GINIT_FUNCTION(newrelic) {
  NR_UNUSED_TSRMLS;

  php_newrelic_init_globals(newrelic_globals);
}

/*
 * Clean-up per-request globals.
 */
#ifdef TAGS
void zm_globals_dtor_newrelic(
    zend_newrelic_globals* newrelic_globals); /* ctags landing pad only */
#endif
PHP_GSHUTDOWN_FUNCTION(newrelic) {
  NR_UNUSED_TSRMLS;

  /*
   * Note that this is allocated the first time RINIT is called, rather than
   * in the more obvious GINIT function. nr_php_extension_instrument_dtor can
   * cope with an uninitialised extensions structure.
   */
  nr_php_extension_instrument_destroy(&newrelic_globals->shared.extensions);

  /*
   * Remove this thread's per-thread harvest stats entry from every app's
   * harvest_map so it is not left dangling after the thread exits.
   * Also removes the per-thread RNG state entry from rnd_map, the
   * per-thread Composer detection status entry from composer_map, and the
   * thread's tid_owner_map record.
   */
  if (nr_agent_applist) {
    uint64_t key = (uint64_t)nr_gettid();

    nrt_mutex_lock(&nr_agent_applist->applist_lock);
    for (int i = 0; i < nr_agent_applist->num_apps; i++) {
      nrapp_t* app = nr_agent_applist->apps[i];
      if (app
          && (app->harvest_map || app->rnd_map || app->composer_map
              || app->tid_owner_map)) {
        nrt_mutex_lock(&app->app_lock);
        nr_app_tid_maps_evict(app, key);
        nrt_mutex_unlock(&app->app_lock);
      }
    }
    nrt_mutex_unlock(&nr_agent_applist->applist_lock);
  }
}

#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

/*
 * Consults configuration settings and file system markers to decide if the
 * agent should start the dameon
 */
nr_daemon_startup_mode_t nr_php_get_daemon_startup_mode(void) {
  /*
   * Never launch a daemon if there exists a manual configuration file.
   * If the file /etc/newrelic/newrelic.cfg exists, the agent will never
   * start the daemon as it assumes the daemon is meant to be started by
   * its startup script, not via the agent. This setting has no meaning
   * to, and does not appear in newrelic.cfg.
   */
  if (0 == nr_access("/etc/newrelic/newrelic.cfg", F_OK)) {
    return NR_DAEMON_STARTUP_INIT;
  }

  if (3 == NR_PHP_PROCESS_GLOBALS(no_daemon_launch)) {
    /*
     * The agent will never start the daemon.
     * Use this if you are configuring the daemon via newrelic.cfg and
     * starting it outside of the agent.
     */
    return NR_DAEMON_STARTUP_INIT;
  }

  if (NR_PHP_PROCESS_GLOBALS(cli)) {
    /*
     * If command line version of PHP was used, the agent will not start the
     * daemon.
     */
    if (1 == NR_PHP_PROCESS_GLOBALS(no_daemon_launch)) {
      return NR_DAEMON_STARTUP_INIT;
    }
  } else {
    /*
     * If non-command line version of PHP was used (for example Apache or
     * php-fpm) then the agent will not start the daemon (only the command
     * line usage will start the daemon).
     */
    if (2 == NR_PHP_PROCESS_GLOBALS(no_daemon_launch)) {
      return NR_DAEMON_STARTUP_INIT;
    }
  }

  if (NULL == NR_PHP_PROCESS_GLOBALS(daemon_conn_params)) {
    nrl_verbosedebug(
        NRL_DAEMON,
        "Daemon connection information is unknown. Unable to check whether "
        "connection settings specify a host different from the local host. "
        "Daemon will not be started by the agent.");
    return NR_DAEMON_STARTUP_INIT;
  }

  if (NR_AGENT_CONN_TCP_HOST_PORT
      == NR_PHP_PROCESS_GLOBALS(daemon_conn_params)->type) {
    /*
     * Never start the daemon if the daemon connection settings specify a host
     * different from the local host
     */
    nrl_info(NRL_DAEMON,
             "Daemon connection settings specify a host different from the "
             "local host. Daemon will not be started by the Agent.");
    return NR_DAEMON_STARTUP_INIT;
  }

  return NR_DAEMON_STARTUP_AGENT;
}

/*
 * Returns : NR_FAILURE if it is a threaded MPM, and NR_SUCCESS otherwise.
 */
static nr_status_t nr_php_check_for_threaded_mpm(TSRMLS_D) {
  if ((0 != NR_PHP_PROCESS_GLOBALS(is_apache))
      && (0 != NR_PHP_PROCESS_GLOBALS(apache_threaded))) {
    NR_PHP_PROCESS_GLOBALS(mpm_bad) = 1;
    php_error_docref(
        NULL TSRMLS_CC, E_WARNING,
        "You attempted to load the New Relic module, but you appear to be "
        "using a "
        "threaded Apache MPM (--with-mpm=worker/event). This MPM is not "
        "supported by PHP or New Relic, as it has known stability issues.");
    return NR_FAILURE;
  }

  return NR_SUCCESS;
}

#define NR_PHP_UPGRADE_LICENSE_KEY_FILE "/etc/newrelic/upgrade_please.key"

static char* nr_php_check_for_upgrade_license_key(void) {
  FILE* keyfile = fopen(NR_PHP_UPGRADE_LICENSE_KEY_FILE, "r");

  if (keyfile) {
    char tmpstr[NR_LICENSE_SIZE + 16];
    size_t br = fread(tmpstr, 1, NR_LICENSE_SIZE, keyfile);

    fclose(keyfile);
    tmpstr[NR_LICENSE_SIZE] = 0;
    if (NR_LICENSE_SIZE == br) {
      return nr_strdup(tmpstr);
    }
  }

  return 0;
}

static nr_status_t nr_php_check_8T_DT_config(TSRMLS_D) {
  /* check if infinite tracing is enabled and DT disabled */
  if (!nr_strempty(NRINI(trace_observer_host))
      && !NRINI(distributed_tracing_enabled)) {
    nrl_warning(
        NRL_INIT,
        "Infinite tracing will be DISABLED because distributed tracing is"
        " disabled and infinite tracing requires distributed tracing to be "
        "enabled.  Please check the"
        " value of 'newrelic.distributed_tracing_enabled' in the agent "
        "configuration.");
    return NR_FAILURE;
  }
  return NR_SUCCESS;
}

static void nr_php_check_CAT_DT_config(TSRMLS_D) {
  if (NRINI(distributed_tracing_enabled) && NRINI(cross_process_enabled)) {
    // send a warning message to agent log
    nrl_warning(NRL_INIT,
                "Cross Application Tracing will be DISABLED because "
                "Distributed Tracing is enabled. CAT functionality has been "
                "superseded by DT and will be removed in a future release. The "
                "New Relic PHP Agent Team suggests manually disabling CAT via "
                "the 'newrelic.cross_application_tracer.enabled' INI setting "
                "in your INI file and enabling DT via the "
                "'newrelic.distributed_tracing_enabled' INI setting.");

    // set CAT INI value to disabled (just to be safe)
    NRINI(cross_process_enabled) = 0;
  }
}

/*
 * @brief Check the INI values for 'logging_enabled',
 *        'log_forwarding_enabled', and 'log_decorating_enabled' and log a
 *        warning on invalid configuration state.
 *
 */
static void nr_php_check_logging_config(TSRMLS_D) {
  if (!NRINI(logging_enabled) && NRINI(log_forwarding_enabled)) {
    nrl_warning(NRL_INIT,
                "Log Forwarding will be DISABLED because logging is disabled. "
                "Log Forwarding requires Logging to be enabled. Please check "
                "'newrelic.application_logging.logging.enabled' in the agent "
                "configuration.");
  }

  if (!NRINI(logging_enabled) && NRINI(log_decorating_enabled)) {
    nrl_warning(NRL_INIT,
                "Log Decorating will be DISABLED because logging is disabled. "
                "Log Decorating requires Logging to be enabled. Please check "
                "'newrelic.application_logging.logging.enabled' in the agent "
                "configuration.");
  }

  if (NRINI(logging_enabled) && NRINI(log_forwarding_enabled)
      && NRINI(log_decorating_enabled)) {
    nrl_warning(NRL_INIT,
                "Log Forwarding and Log Decorating have been enabled! "
                "This could lead to duplicated ingest of log messages! "
                "Check newrelic.application_logging.forwarding.enabled and "
                "newrelic.application_logging.local_decorating.enabled in the "
                "agent configuration.");
  }
}

/*
 * @brief Check the INI values for 'log_forwarding_enabled'
 *        and 'high_security' and log a warning on invalid
 *        configuration state.
 *
 */
static void nr_php_check_high_security_log_forwarding(TSRMLS_D) {
  if (NR_PHP_PROCESS_GLOBALS(high_security) && NRINI(log_forwarding_enabled)) {
    nrl_warning(
        NRL_INIT,
        "Log Forwarding will be DISABLED because High Security mode "
        "is enabled. Please check 'newrelic.high_security' in the agent "
        "configuration.");
  }
}

static char* nr_php_get_agent_specific_info(void) {
  const char* php_version;
  const char* zend_type;
  char web_server_info[512];
  char buf[512];

  web_server_info[0] = '\0';
  if (NR_PHP_PROCESS_GLOBALS(is_apache)) {
    snprintf(web_server_info, sizeof(web_server_info),
             "apache='%d.%d.%d%s' mpm=%s", NR_PHP_PROCESS_GLOBALS(apache_major),
             NR_PHP_PROCESS_GLOBALS(apache_minor),
             NR_PHP_PROCESS_GLOBALS(apache_patch),
             NR_PHP_PROCESS_GLOBALS(apache_add),
             (1 == NR_PHP_PROCESS_GLOBALS(apache_threaded)) ? "threaded"
                                                            : "prefork");
  }

  if (NR_PHP_PROCESS_GLOBALS(php_version)
      && (0 != NR_PHP_PROCESS_GLOBALS(php_version)[0])) {
    php_version = NR_PHP_PROCESS_GLOBALS(php_version);
  } else {
    php_version = "unknown";
  }

#ifdef ZTS
  zend_type = "yes";
#else
  zend_type = "no";
#endif

  buf[0] = '\0';
  snprintf(buf, sizeof(buf), " php='%s' zts=%s sapi='%s' %s", php_version,
           zend_type, sapi_module.name, web_server_info);

  return nr_strdup(buf);
}

/*
 * IMPORTANT: lifted directly out of Apache's httpd.h
 */
typedef struct nr_ap_version {
  int major;              /**< major number */
  int minor;              /**< minor number */
  int patch;              /**< patch number */
  const char* add_string; /**< additional string like "-dev" */
} nr_ap_version_t;

static void nr_php_populate_apache_process_globals(void) {
  void* handle;
  void (*mpmptr)(int, int*);
  void (*verptr)(nr_ap_version_t*);
  nr_ap_version_t av;
  int is_threaded = 0;

  handle = dlopen(0, RTLD_LAZY | RTLD_GLOBAL);

  if (0 == handle) {
    return;
  }

  mpmptr = (void (*)(int, int*))dlsym(handle, "ap_mpm_query");
  if (0 == mpmptr) {
    mpmptr = (void (*)(int, int*))dlsym(handle, "_ap_mpm_query");
  }

  verptr = (void (*)(nr_ap_version_t*))dlsym(handle, "ap_get_server_revision");
  if (0 == verptr) {
    verptr
        = (void (*)(nr_ap_version_t*))dlsym(handle, "_ap_get_server_revision");
  }

  if ((0 == mpmptr) || (0 == verptr)) {
    return;
  }

  is_threaded = 0;
  mpmptr(2 /*AP_MPMQ_IS_THREADED*/, &is_threaded);

  nr_memset(&av, 0, sizeof(av));
  verptr(&av);

  dlclose(handle);

  if (av.major) {
    NR_PHP_PROCESS_GLOBALS(is_apache) = 1;
    NR_PHP_PROCESS_GLOBALS(apache_major) = av.major;
    NR_PHP_PROCESS_GLOBALS(apache_minor) = av.minor;
    NR_PHP_PROCESS_GLOBALS(apache_patch) = av.patch;
    NR_PHP_PROCESS_GLOBALS(apache_add) = nr_strdup(av.add_string);
    NR_PHP_PROCESS_GLOBALS(apache_threaded) = is_threaded ? 1 : 0;
  }
}

static void nr_php_populate_cli_process_globals(void) {
  /*
   * The CLI SAPI reports its name as cli. The CLI Web server reports its name
   * as cli-server.
   */
  if (0 == nr_strcmp(sapi_module.name, "cli")) {
    NR_PHP_PROCESS_GLOBALS(cli) = 1;
  }
}

#ifdef ZTS
static void nr_php_populate_frankenphp_process_globals(void) {
  /*
   * FrankenPHP registers its module before the agent's MINIT runs. This runs
   * at every MINIT, because MSHUTDOWN clears the process globals that this
   * fills (nr_php_global_destroy), so a MINIT that follows an MSHUTDOWN starts
   * from empty ones. FrankenPHP runs MSHUTDOWN only once Shutdown() has drained
   * every PHP thread, and MINIT runs again on a later Init():
   * https://github.com/php/frankenphp/blob/v1.11.2/frankenphp.go#L356-L383
   * https://github.com/php/frankenphp/blob/v1.11.2/phpmainthread.go#L81-L106
   * https://github.com/php/frankenphp/blob/v1.11.2/phpmainthread.go#L147-L156
   * From v1.12.5 rebootAllThreads(), which opcache_reset() and a worker
   * restart (from the admin API or the file watcher) call, shuts the main
   * thread down and starts a new one, so MSHUTDOWN and MINIT run then too. It
   * first waits until every PHP thread has stopped:
   * https://github.com/php/frankenphp/blob/v1.13.6/phpmainthread.go#L162-L214
   * https://github.com/php/frankenphp/blob/v1.13.6/frankenphp.c#L2177-L2182
   * Either way no thread reads the process globals while they are cleared and
   * filled.
   */
  const zend_module_entry* fp
      = (const zend_module_entry*)zend_hash_str_find_ptr(&module_registry,
                                                         NR_PSTR("frankenphp"));

  nr_php_frankenphp_set_process_info(sapi_module.name,
                                     NULL != fp ? fp->version : NULL);
}
#endif

static void nr_php_populate_sapi_process_globals(void) {
  nr_php_populate_apache_process_globals();
  nr_php_populate_cli_process_globals();
#ifdef ZTS
  nr_php_populate_frankenphp_process_globals();
#endif
}

static bool nr_php_process_may_fork(void) {
  if (NR_PHP_PROCESS_GLOBALS(cli)) {
    return false;
  }

#ifdef ZTS
  if (NR_PHP_PROCESS_GLOBALS(is_frankenphp)) {
    return false;
  }
#endif

  return true;
}

static char* nr_php_get_php_version_number(TSRMLS_D) {
  char* version = 0;
  zval* php_ver = nr_php_get_constant("PHP_VERSION" TSRMLS_CC);

  if (0 == php_ver) {
    return 0;
  }

  if (nr_php_is_zval_non_empty_string(php_ver)) {
    version = nr_strndup(Z_STRVAL_P(php_ver), Z_STRLEN_P(php_ver));
  }

  nr_php_zval_free(&php_ver);

  return version;
}

#ifdef TAGS
void zm_startup_newrelic(void); /* ctags landing pad only */
#endif
PHP_MINIT_FUNCTION(newrelic) {
  nr_status_t ret;
  char* daemon_address;
  nr_daemon_startup_mode_t daemon_startup_mode;
  int daemon_connect_succeeded;
  nr_conn_params_t* conn_params;

#if ZEND_MODULE_API_NO < ZEND_8_0_X_API_NO /* < PHP8 */
  zend_extension dummy;
#else
  char dummy[] = "newrelic";
#endif

  (void)type;

  nr_php_global_init();
  NR_PHP_PROCESS_GLOBALS(enabled) = 1;
  NR_PHP_PROCESS_GLOBALS(our_module_number) = module_number;
  NR_PHP_PROCESS_GLOBALS(php_version) = nr_php_get_php_version_number(TSRMLS_C);
  NR_PHP_PROCESS_GLOBALS(upgrade_license_key)
      = nr_php_check_for_upgrade_license_key();
  NR_PHP_PROCESS_GLOBALS(high_security) = 0;
  NR_PHP_PROCESS_GLOBALS(preload_framework_library_detection) = 1;
  nr_php_populate_sapi_process_globals();
  nr_php_api_distributed_trace_register_userland_class(TSRMLS_C);

  /*
   * As of 01Jan2014, we don't even try to support Apache threaded mpm.
   * If we detect that we're running in that environment, just disable the
   * agent. There are no overrides.
   */
  if (NR_SUCCESS != nr_php_check_for_threaded_mpm(TSRMLS_C)) {
    /*
     * Here we return SUCCESS, despite the lack of it.  The global 'enabled'
     * flag prevents future execution by this module.
     *
     * See zend_startup_module_ex and zend_startup_modules within zend_API.c
     * This is tricky code:
     * Note that the return values of zend_startup_module_ex do not match those
     * expected by zend_hash_apply.
     */
    NR_PHP_PROCESS_GLOBALS(enabled) = 0;
    return SUCCESS;
  }

  /*
   * The internal function wrap records are created prior to reading the ini
   * entries so that they can be properly disabled by:
   *   newrelic.special.disable_instrumentation
   */
  nr_php_generate_internal_wrap_records();

  /*
   * Initialize wraprec hashmaps before INI registration so that INI OnModify
   * handlers (nr_wtfuncs_mh, nr_ttcustom_mh) can create wraprecs.
   *
   * NTS: creates file-scoped statics that persist until MSHUTDOWN.
   * ZTS: creates process-global ini_scope_ht / ini_global_funcs_ht that are
   * deep copied into per-request hashmaps at RINIT.
   */
#if ZEND_MODULE_API_NO >= ZEND_8_0_X_API_NO
#ifdef ZTS
  nr_php_user_instrument_wraprec_hashmap_ini_init();
#else
  nr_php_user_instrument_wraprec_hashmap_init();
#endif
#endif
  nr_php_register_ini_entries(module_number TSRMLS_CC);
#ifdef ZTS
  /*
   * Registration ran the INI handlers with ZEND_INI_STAGE_STARTUP, which
   * applied the process-global settings and staged the INI wraprecs. PHP
   * repeats those STARTUP-stage calls on every new thread; this flag makes
   * the handlers skip the process-global part for those.
   */
  NR_PHP_PROCESS_GLOBALS(ini_startup_done) = 1;
#endif

  if (0 == NR_PHP_PROCESS_GLOBALS(enabled)) {
  disbad:
    nrl_info(NRL_INIT, "New Relic PHP Agent globally disabled");
    NR_PHP_PROCESS_GLOBALS(enabled) = 0;
    nrl_close_log_file();
    return SUCCESS;
  }

  /* Determine i) the daemon location and ii) the type of connection
   * required between the daemon and agent. Then setup the necessary
   * communication parameters required for that to happen */
  daemon_address = php_newrelic_init_daemon_path();

  nrl_info(NRL_INIT, "attempt daemon connection via '%s'", daemon_address);

  conn_params = nr_conn_params_init(daemon_address);
  NR_PHP_PROCESS_GLOBALS(daemon_conn_params) = conn_params;

  ret = nr_agent_initialize_daemon_connection_parameters(conn_params);
  if (NR_FAILURE == ret) {
    nrl_warning(NRL_INIT, "daemon connection initialization failed");
    goto disbad;
  }

  daemon_startup_mode = nr_php_get_daemon_startup_mode();

  {
    char* agent_specific_info = nr_php_get_agent_specific_info();
    nr_banner(daemon_address, daemon_startup_mode, agent_specific_info);
    nr_free(agent_specific_info);
  }

  if (0 == nr_php_use_license(0 TSRMLS_CC)) {
    nrl_warning(
        NRL_INIT,
        "A global default license has not been set or has invalid format. "
        "Please add a 'newrelic.license' key in the global php.ini or "
        "in the newrelic.ini file, or ensure that a valid license is "
        "provided on a per-virtual host or per-directory basis.");
  }

  /*
   * Attempt to connect to the daemon here.  Note that we do this no matter
   * the startup mode.  This delay allows CLI processes enough time to
   * connect. Since they handle a single request, they cannot wait through a
   * request for the connection to finish.
   */
#define NR_PHP_MINIT_DAEMON_CONNECTION_TIMEOUT_MS 10
  daemon_connect_succeeded
      = nr_agent_try_daemon_connect(NR_PHP_MINIT_DAEMON_CONNECTION_TIMEOUT_MS);

  if (0 == daemon_connect_succeeded) {
    if (NR_DAEMON_STARTUP_AGENT == daemon_startup_mode) {
      nr_daemon_args_t daemon_args;
      pid_t daemon_pid = -1;

      nr_memset(&daemon_args, 0, sizeof(daemon_args));

      daemon_args.proxy = NR_PHP_PROCESS_GLOBALS(proxy);
      daemon_args.daemon_address = daemon_address;
      daemon_args.tls_cafile = NR_PHP_PROCESS_GLOBALS(ssl_cafile);
      daemon_args.tls_capath = NR_PHP_PROCESS_GLOBALS(ssl_capath);

#define NR_PHP_DAEMON_PIDFILE "newrelic-daemon.pid"
      daemon_args.pidfile = NR_PHP_PROCESS_GLOBALS(pidfile);
      if (0 == nr_php_ini_setting_is_set_by_user("newrelic.daemon.pidfile")) {
        if (0 == nr_access("/var/run", W_OK)) {
          daemon_args.pidfile = "/var/run/" NR_PHP_DAEMON_PIDFILE;
        } else if (0 == nr_access("/var/pid", W_OK)) {
          daemon_args.pidfile = "/var/pid/" NR_PHP_DAEMON_PIDFILE;
        } else if (0 == nr_access("/var/log/newrelic", W_OK)) {
          daemon_args.pidfile = "/var/log/newrelic/" NR_PHP_DAEMON_PIDFILE;
        } else if (0 == nr_access("/var/log", W_OK)) {
          daemon_args.pidfile = "/var/log/" NR_PHP_DAEMON_PIDFILE;
        } else {
          nrl_warning(NRL_INIT,
                      "unable to find suitable pidfile location, using none");
          daemon_args.pidfile = NULL;
        }
      }

      /*
       * If `start_timeout` is set, this will be passed on to the daemon
       * via the `--wait-for-port` flag. Consequently the daemon progenitor
       * process will wait until the worker process has initialized the
       * socket and, because the daemon is started with `--agent`, gathered
       * the utilization data it needs to connect an app (or return after
       * the specified timeout). Without that data, the first appinfo query
       * would add the app, but its connect would start only once the data
       * arrives, too late for a short `app_connect_timeout`.
       *
       * Here `start_timeout` is set to the value of the configuration setting
       * `newrelic.daemon.start_timeout`. If no timeout was set, a default of
       * `0s` is used, which causes the progenitor process to return
       * immediately, without waiting. This corresponds to legacy agent/daemon
       * behavior.
       */
      daemon_args.start_timeout = NR_PHP_PROCESS_GLOBALS(daemon_start_timeout);
      if (NULL == daemon_args.start_timeout
          || ('\0' == daemon_args.start_timeout[0])) {
        daemon_args.start_timeout = "0s";
      }

      daemon_args.logfile = NR_PHP_PROCESS_GLOBALS(daemon_logfile);
      daemon_args.loglevel = NR_PHP_PROCESS_GLOBALS(daemon_loglevel);
      daemon_args.auditlog = NR_PHP_PROCESS_GLOBALS(daemon_auditlog);
      daemon_args.app_timeout = NR_PHP_PROCESS_GLOBALS(daemon_app_timeout);
      daemon_args.integration_mode
          = NR_PHP_PROCESS_GLOBALS(daemon_special_integration);
      daemon_args.debug_http
          = NR_PHP_PROCESS_GLOBALS(daemon_special_curl_verbose);
      daemon_args.utilization = NR_PHP_PROCESS_GLOBALS(utilization);

      daemon_pid
          = nr_spawn_daemon(NR_PHP_PROCESS_GLOBALS(daemon), &daemon_args);

      if (-1 == daemon_pid) {
        goto disbad;
      }
    } else {
      nrl_warning(NRL_DAEMON,
                  "failed to connect to the newrelic-daemon.  The agent "
                  "expects a daemon "
                  "to be started externally. "
                  "Please refer to: " NR_PHP_AGENT_EXT_DOCS_URL
                  "advanced-installation/starting-php-daemon-advanced/"
                  "#daemon-external");
    }
  }

  /*
   * If this is a web server master process (eg Apache mod_php), it may
   * fork worker processes.  In order to prevent sharing of the daemon
   * connection fd, we want to close the connection before the fork.
   * If the process is not going to fork (eg CLI, FrankenPHP), keep the
   * connection: the socket is non-blocking, so over TCP a new connect
   * returns EINPROGRESS and the first transaction would be dropped for
   * having no daemon connection.
   *
   * Previously, an atfork handler was registered in order to close
   * the connection only if a fork occurred.  However, this was problematic
   * on FreeBSD and OS X for Apache graceful restarts, presumably because the
   * atfork handler function pointer referenced extension code which could be
   * removed by Apache.
   */
  if (nr_php_process_may_fork()) {
    nr_agent_close_daemon_connection();
  }

  /* Do some checking of configuration settings and handle accordingly */

  /* If infinite tracing (8T) is enabled but distributed tracing (DT) is
   * disabled this is an unworkable combination because span IDs cannot be
   * assigned to segments and this causes problems in
   * axiom/nr_segment.c::nr_segment_to_span_event() Output a warning about this
   * config issue and also that 8T will be disabled
   */
  nr_php_check_8T_DT_config(TSRMLS_C);

  nr_php_check_CAT_DT_config(TSRMLS_C);

  nr_php_check_logging_config(TSRMLS_C);
  nr_php_check_high_security_log_forwarding(TSRMLS_C);

  /*
   * Save the original PHP hooks and then apply our own hooks. The agent is
   * almost fully operational now. The last remaining initialization that
   * takes place (see the function below) is called on the very first call
   * to RINIT. The reason this is done is that we want to do some work once
   * ALL extensions have been loaded. Here during the MINIT phase there may
   * still be many other extensions to come and some, like XDEBUG, are not
   * very well behaved citizens and we need to ensure certain initialization
   * tasks are run only once the PHP VM engine is ticking over fully.
   */

/* PHP 5.x,7.x or not OAPI */
#if ZEND_MODULE_API_NO < ZEND_8_0_X_API_NO \
    || defined OVERWRITE_ZEND_EXECUTE_DATA
  NR_PHP_PROCESS_GLOBALS(orig_execute) = NR_ZEND_EXECUTE_HOOK;
  NR_ZEND_EXECUTE_HOOK = nr_php_execute;
#else
  nr_php_observer_minit();
#endif

  if (NR_PHP_PROCESS_GLOBALS(instrument_internal)) {
    nrl_info(
        NRL_AGENT,
        "enabling internal function instrumentation (this might be slow!)");

    /*
     * We use execute_internal as a fallback as that's what PHP does
     * internally: it's entirely normal for zend_execute_internal to be NULL,
     * in which case it's implied that execute_internal will be the internal
     * executor used.
     */
    NR_PHP_PROCESS_GLOBALS(orig_execute_internal)
        = zend_execute_internal ? zend_execute_internal : execute_internal;
    zend_execute_internal = nr_php_execute_internal;
  }

  /*
   * Save the SAPI module header handler so we can use our own wrapper.
   */
  NR_PHP_PROCESS_GLOBALS(orig_header_handler) = sapi_module.header_handler;
  sapi_module.header_handler = nr_php_header_handler;

#define NR_INFO_SPECIAL_FLAGS(field)                  \
  if (NR_PHP_PROCESS_GLOBALS(special_flags).field) {  \
    nrl_info(NRL_INIT, "special_flags." #field "=1"); \
  }
  NR_INFO_SPECIAL_FLAGS(no_sql_parsing);
  NR_INFO_SPECIAL_FLAGS(show_sql_parsing);
  NR_INFO_SPECIAL_FLAGS(enable_path_translated);
  NR_INFO_SPECIAL_FLAGS(no_background_jobs);
  NR_INFO_SPECIAL_FLAGS(show_executes);
  NR_INFO_SPECIAL_FLAGS(show_execute_params);
  NR_INFO_SPECIAL_FLAGS(show_execute_stack);
  NR_INFO_SPECIAL_FLAGS(show_execute_returns);
  NR_INFO_SPECIAL_FLAGS(show_executes_untrimmed);
  NR_INFO_SPECIAL_FLAGS(no_signal_handler);
  NR_INFO_SPECIAL_FLAGS(debug_autorum);
  NR_INFO_SPECIAL_FLAGS(show_loaded_files);
  NR_INFO_SPECIAL_FLAGS(debug_cat);
  NR_INFO_SPECIAL_FLAGS(debug_dt);
#undef NR_INFO_SPECIAL_FLAGS

  nr_guzzle4_minit(TSRMLS_C);
  nr_guzzle6_minit(TSRMLS_C);
  nr_wordpress_minit();
#if ZEND_MODULE_API_NO >= ZEND_8_1_X_API_NO /* PHP 8.1+ */
  nr_aws_sdk_minit();
#endif
  nr_php_set_opcode_handlers();

  nrl_debug(NRL_INIT, "MINIT processing done");
#if ZEND_MODULE_API_NO >= ZEND_8_0_X_API_NO /* PHP 8.0+ */
  NR_PHP_PROCESS_GLOBALS(zend_offset) = zend_get_resource_handle(dummy);
  NR_PHP_PROCESS_GLOBALS(op_array_extension_handle)
      = zend_get_op_array_extension_handle("newrelic");
#if ZEND_MODULE_API_NO >= ZEND_8_4_X_API_NO /* PHP 8.4+ */
  /* When observer API is used by an extension, both handles (for user
   * and internal functions) must be initialized, even when one of them
   * is not used (as in our case). Observer API was changed in PHP 8.4.
   * For more details see: https://github.com/php/php-src/pull/14252 */
  (void)zend_get_internal_function_extension_handle("newrelic");
#endif
#else
  NR_PHP_PROCESS_GLOBALS(zend_offset) = zend_get_resource_handle(&dummy);
#endif
  return (SUCCESS);
}

/*
 * The most frames of the PHP stack the fatal signal handler writes. The read of
 * a stack that was torn down, or damaged, does not always fault: it can follow
 * a pointer into freed memory, and a limit keeps that from looping.
 */
#define NR_PHP_FATAL_TRACE_MAX_FRAMES 1000

/*
 * While a thread reads the PHP stack in the fatal signal handler: where to jump
 * back to if the read faults, in that thread's stack frame
 * (nr_php_guarded_backtrace_fd). NULL when the thread is not reading it. Only a
 * pointer is thread-local: a module's thread-local storage that is large enough
 * not to fit in the process's static thread-local storage is allocated, with
 * malloc, the first time a thread touches it, and that is not wanted in a
 * signal handler. Nothing about the signal handlers changes while the stack is
 * read: the fatal signal handler itself finds the pointer and jumps back.
 */
static nrt_thread_local sigjmp_buf* volatile nr_php_backtrace_guard = NULL;

/*
 * Write the PHP stack of the current thread, unless it cannot be read.
 *
 * The PHP stack is read from the thread's PHP globals. A thread that PHP does
 * not know, or whose PHP storage PHP has already torn down (a thread that is
 * exiting, for example in FrankenPHP when the C library aborts on a corrupted
 * heap while it frees the thread), has none: in a thread-safe PHP the thread's
 * TSRM storage is found through a thread key that ts_free_thread clears, so
 * there is no PHP state when it is NULL, and nothing is read and nothing is
 * allocated. Reading the globals of such a thread would fault inside the
 * handler, and that second signal would replace the original one, so the
 * original is never reported and the core is not that of the original failure.
 *
 * For any other thread that has no valid globals (damaged storage, storage
 * freed from another thread) the read is guarded: a fault makes
 * nr_php_fatal_signal_handler jump back to the sigsetjmp below. The handler
 * runs with every signal blocked, and a blocked synchronous SIGSEGV ends the
 * process, so the two signals of a fault are unblocked for the length of the
 * read. If the fault happened while a lock was held, the lock stays held, which
 * does not matter as nothing after the jump takes a lock: the handler writes a
 * line, restores the signal mask, and reraises the original signal.
 */
void nr_php_guarded_backtrace_fd(int fd) {
  sigjmp_buf jump;
  sigset_t faults;
  sigset_t old_mask;

#ifdef ZTS
  if (NULL == tsrm_get_ls_cache()) {
    nr_write(fd, NR_PSTR("PHP execution trace not available: the thread has no "
                         "PHP state\n"));
    return;
  }
#endif

  sigemptyset(&faults);
  sigaddset(&faults, SIGSEGV);
  sigaddset(&faults, SIGBUS);
  pthread_sigmask(SIG_UNBLOCK, &faults, &old_mask);

  if (0 == sigsetjmp(jump, 1)) {
    nr_php_backtrace_guard = &jump;
    nr_php_backtrace_fd(fd, NR_PHP_FATAL_TRACE_MAX_FRAMES);
  } else {
    nr_write(fd,
             NR_PSTR("PHP execution trace not available: reading it failed\n"));
  }
  nr_php_backtrace_guard = NULL;

  pthread_sigmask(SIG_SETMASK, &old_mask, NULL);
}

/*
 * A SIGSEGV or SIGBUS is a fault of the read unless the signal was sent: with
 * kill(), raise(), sigqueue() or by a timer or an asynchronous I/O completion.
 * The codes of the signals that were sent are listed, not those of the faults,
 * so that a fault code that a kernel or an architecture adds later (a memory
 * tag mismatch, for example) is still taken for a fault.
 *
 * Linux also has SI_DETHREAD (sent by the kernel when a thread calls execve,
 * and only with SIGKILL) and SI_ASYNCNL (completion of getaddrinfo_a, which
 * sends a signal only if the caller asks for one). They were considered and
 * left out: neither arrives as a SIGSEGV or SIGBUS in practice, and a sent
 * signal taken for a fault only gives a misleading message.
 */
bool nr_php_signal_is_fault(int sig, const siginfo_t* info) {
  if (SIGSEGV != sig && SIGBUS != sig) {
    return false;
  }
  if (NULL == info) {
    return true;
  }
  switch (info->si_code) {
    case SI_USER:
    case SI_QUEUE:
    case SI_TIMER:
    case SI_MESGQ:
    case SI_ASYNCIO:
#ifdef SI_TKILL
    case SI_TKILL:
#endif
#ifdef SI_SIGIO
    case SI_SIGIO:
#endif
      return false;
    default:
      return true;
  }
}

static void nr_php_fatal_signal_handler(int sig,
                                        siginfo_t* info,
                                        void* context NRUNUSED) {
  int fd;

  if (NULL != nr_php_backtrace_guard) {
    /*
     * A signal while the PHP stack is read. A fault of the read (SIGSEGV or
     * SIGBUS from the kernel) jumps back. Any other signal, including a
     * SIGSEGV that was sent with kill(), gives up the trace: the process ends
     * with that signal.
     */
    if (nr_php_signal_is_fault(sig, info)) {
      siglongjmp(*nr_php_backtrace_guard, 1);
    }
    nr_php_backtrace_guard = NULL;
    nr_signal_reraise(sig);
    return;
  }

  fd = nrl_get_log_fd();
  if (fd >= 0) {
    nr_signal_tracer_common(sig);  // TODO: nr_backtrace_fd (fd);
    nr_write(fd, NR_PSTR("PHP execution trace follows...\n"));
    nr_php_guarded_backtrace_fd(fd);
  }

  /*
   * Reraise the signal with the default signal handler so that the OS can
   * dump core or perform any other configured action.
   */
  nr_signal_reraise(sig);
}

void nr_php_late_initialization(void) {
  TSRMLS_FETCH();
  nrl_debug(NRL_INIT, "late_init called from pid=%d", nr_getpid());

  /*
   * The applist should be created here (after the web server forks),
   * so that the applist mutexes do not need to be re-initialized.
   */
  nr_agent_applist = nr_applist_create();
  if (NULL == nr_agent_applist) {
    nrl_error(NRL_INIT, "unable to initialize applist structure");
  }

  /*
   * We have learned that the popular Xdebug extension does not "play well
   * with others" with regards to its replacement of the error handler.
   * Since they actually do want to replace it, not simply trap it, this is
   * reasonable behavior. However, it makes it difficult for us to trap and
   * forward the errors, so if a user has Xdebug loaded, we do not install
   * our own error callback handler. Otherwise, we do.
   */

  if (0 == zend_get_extension("Xdebug")) {
    NR_PHP_PROCESS_GLOBALS(orig_error_cb) = zend_error_cb;
    zend_error_cb = nr_php_error_cb;
  } else {
    nrl_warning(NRL_INIT,
                "the Xdebug extension prevents the New Relic agent from "
                "gathering errors. No errors will be recorded.");
  }

  /*
   * Install our signal handler, unless the user has set a special flag
   * telling us not to.
   */
  if (0 == (NR_PHP_PROCESS_GLOBALS(special_flags).no_signal_handler)) {
    nr_signal_handler_install_siginfo(nr_php_fatal_signal_handler);
  }

  NR_PHP_PROCESS_GLOBALS(appenv) = nr_php_get_environment(TSRMLS_C);

  NR_PHP_PROCESS_GLOBALS(done_instrumentation) = 1;
  nr_php_add_internal_instrumentation(TSRMLS_C);

  nr_php_initialize_samplers();
}
