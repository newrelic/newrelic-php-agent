/*
 * Copyright 2026 New Relic Corporation. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

#include "php_frankenphp_gate.h"
#include "php_agent.h"
#include "php_globals.h"
#include "util_memory.h"
#include "util_metrics.h"
#include "util_strings.h"
#include "util_threads.h"

#include <errno.h>
#include <limits.h>
#include <stdlib.h>

#ifdef ZTS

/*
 * New Relic limits a metric name to 255 bytes. Neither the agent nor the
 * daemon checks it, so make sure that a renamed prefix can't break it. The
 * longest version segment is a parsed X.Y.Z with three INT_MAXs: three times
 * ten digits and two dots, longer than the cut of a version that doesn't
 * parse.
 */
#define NR_PHP_FRANKENPHP_PARSED_VERSION_MAX (3 * 10 + 2)

_Static_assert(INT_MAX == 2147483647, "the longest X.Y.Z assumes a 32-bit int");
_Static_assert(NR_PHP_FRANKENPHP_PARSED_VERSION_MAX
                   >= NR_PHP_FRANKENPHP_VERSION_METRIC_MAX,
               "the longest version segment is a parsed one");
_Static_assert(sizeof(NR_PHP_FRANKENPHP_METRIC_VERSION_PREFIX) - 1
                       + NR_PHP_FRANKENPHP_PARSED_VERSION_MAX
                   <= 255,
               "the version metric's name must fit in 255 bytes");
_Static_assert(sizeof(NR_PHP_FRANKENPHP_METRIC_FORCED_PREFIX) - 1
                       + NR_PHP_FRANKENPHP_PARSED_VERSION_MAX
                   <= 255,
               "the forced metric's name must fit in 255 bytes");
_Static_assert(sizeof(NR_PHP_FRANKENPHP_METRIC_UNSUPPORTED_PREFIX) - 1
                       + NR_PHP_FRANKENPHP_PARSED_VERSION_MAX
                   <= 255,
               "the unsupported metric's name must fit in 255 bytes");

/*
 * Reads one decimal number at the cursor, and moves the cursor past it.
 *
 * strtol skips leading white space and accepts a sign, neither of which a
 * version number may have, so the number has to start with an ASCII digit.
 * Anything that doesn't fit in an int is rejected.
 */
static bool nr_php_frankenphp_parse_number(const char** cursor, int* number) {
  const char* start = *cursor;
  char* end = NULL;
  long value;

  if (*start < '0' || *start > '9') {
    return false;
  }

  errno = 0;
  value = strtol(start, &end, 10);
  if (ERANGE == errno || value > INT_MAX) {
    return false;
  }

  *cursor = end;
  *number = (int)value;
  return true;
}

/* The numbers in X.Y.Z. */
#define NR_PHP_FRANKENPHP_VERSION_PARTS 3

bool nr_php_frankenphp_parse_version(const char* version,
                                     nr_php_frankenphp_version_t* out) {
  const char* cursor = version;
  int numbers[NR_PHP_FRANKENPHP_VERSION_PARTS];
  int i;

  if (NULL == version || NULL == out) {
    return false;
  }

  if ('v' == *cursor) {
    cursor += 1;
  }

  for (i = 0; i < NR_PHP_FRANKENPHP_VERSION_PARTS; i++) {
    if (!nr_php_frankenphp_parse_number(&cursor, &numbers[i])) {
      return false;
    }

    if (i < NR_PHP_FRANKENPHP_VERSION_PARTS - 1) {
      if ('.' != *cursor) {
        return false;
      }
      cursor += 1;
    }
  }

  if ('\0' != *cursor) {
    return false;
  }

  out->major = numbers[0];
  out->minor = numbers[1];
  out->patch = numbers[2];
  return true;
}

/* What a version as read from FrankenPHP is. */
typedef enum {
  /* NULL or empty: FrankenPHP reported no version. */
  NR_PHP_FRANKENPHP_VERSION_MISSING,
  /* Not X.Y.Z, such as dev or a git SHA. */
  NR_PHP_FRANKENPHP_VERSION_UNREADABLE,
  /* X.Y.Z, which nr_php_frankenphp_parse_version() parsed. */
  NR_PHP_FRANKENPHP_VERSION_PARSED
} nr_php_frankenphp_version_kind_t;

/*
 * Tells what a version as read from FrankenPHP is, and stores it in parsed
 * when it parses, or zeroes parsed when it doesn't. Every reader of the
 * version asks this, so that they agree on which versions are unknown.
 */
static nr_php_frankenphp_version_kind_t nr_php_frankenphp_read_version(
    const char* version,
    nr_php_frankenphp_version_t* parsed) {
  parsed->major = 0;
  parsed->minor = 0;
  parsed->patch = 0;

  if (nr_strempty(version)) {
    return NR_PHP_FRANKENPHP_VERSION_MISSING;
  }

  if (!nr_php_frankenphp_parse_version(version, parsed)) {
    return NR_PHP_FRANKENPHP_VERSION_UNREADABLE;
  }

  return NR_PHP_FRANKENPHP_VERSION_PARSED;
}

/*
 * The log-once flags, one for each kind of line. They are process-wide, and a
 * misconfigured FRANKENPHP_WORKER makes every classic-mode RINIT on every
 * thread read one, so they are synchronised with the compiler's atomic
 * built-ins and no lock.
 *
 * The built-ins are only lock free for a flag that the CPU can read and write
 * in one access. A type that needed libatomic would be a link error at best, so
 * turn it into a compile error.
 */
static bool nr_php_frankenphp_log_once_flags[NR_PHP_FRANKENPHP_LOG_COUNT];

_Static_assert(
    __atomic_always_lock_free(sizeof(nr_php_frankenphp_log_once_flags[0]), 0),
    "the log-once flags must be lock free, without libatomic");

void nr_php_frankenphp_set_process_info(const char* sapi_name,
                                        const char* version) {
  bool is_frankenphp = (0 == nr_strcmp(sapi_name, "frankenphp"));
  int i;

  NR_PHP_PROCESS_GLOBALS(is_frankenphp) = is_frankenphp ? 1 : 0;

  nr_free(NR_PHP_PROCESS_GLOBALS(frankenphp_version));
  if (is_frankenphp && NULL != version) {
    NR_PHP_PROCESS_GLOBALS(frankenphp_version) = nr_strdup(version);
  }

  for (i = 0; i < NR_PHP_FRANKENPHP_LOG_COUNT; i++) {
    __atomic_store_n(&nr_php_frankenphp_log_once_flags[i], false,
                     __ATOMIC_RELEASE);
  }
}

bool nr_php_frankenphp_log_once(nr_php_frankenphp_log_once_t what) {
  bool* flag;

  /*
   * Every line has a flag, so only a value that isn't a line, such as
   * NR_PHP_FRANKENPHP_LOG_COUNT, fails this. It is refused rather than read
   * past the flags.
   */
  if ((int)what < 0 || (int)what >= NR_PHP_FRANKENPHP_LOG_COUNT) {
    return false;
  }
  flag = &nr_php_frankenphp_log_once_flags[what];

  /*
   * Once the line has been logged, this read is all that runs. It takes no
   * lock and writes nothing, so the threads don't contend for the flag.
   */
  if (__atomic_load_n(flag, __ATOMIC_ACQUIRE)) {
    return false;
  }

  /*
   * Several threads can get here together. The exchange lets exactly one of
   * them see the flag still clear.
   */
  return !__atomic_exchange_n(flag, true, __ATOMIC_ACQ_REL);
}

/*
 * A worker bootstrap's $_SERVER['REQUEST_URI'] is the worker script's
 * URL-escaped base name, as FrankenPHP gives it, so it has no leading slash.
 * So is its SG(request_info).request_uri before FrankenPHP 1.14.2. From 1.14.2
 * that one is SCRIPT_NAME + PATH_INFO (php/frankenphp a9ee2e7), which has one,
 * or is empty for a worker file directly in /. An HTTP request's URI has one,
 * an OPTIONS * request's is *, and an embedding program or a run with no
 * request has an empty one or none. The agent takes those for classic mode,
 * which is the safe direction: the run is recorded as on any other SAPI.
 */
static bool nr_php_frankenphp_uri_is_bootstrap_shaped(const char* request_uri) {
  if (NULL == request_uri || '\0' == request_uri[0]) {
    return false;
  }

  return '/' != request_uri[0] && !nr_streq(request_uri, "*");
}

nr_php_frankenphp_run_t nr_php_frankenphp_classify_run(
    const char* request_uri,
    const char* server_request_uri,
    const char* frankenphp_worker) {
  bool bootstrap_shaped
      = nr_php_frankenphp_uri_is_bootstrap_shaped(request_uri)
        || nr_php_frankenphp_uri_is_bootstrap_shaped(server_request_uri);
  bool worker_env = nr_streq(frankenphp_worker, "1");

  if (bootstrap_shaped && worker_env) {
    return NR_PHP_FRANKENPHP_RUN_BOOTSTRAP;
  }

  if (worker_env) {
    return NR_PHP_FRANKENPHP_RUN_CLASSIC_WORKER_ENV_SET;
  }

  if (bootstrap_shaped) {
    return NR_PHP_FRANKENPHP_RUN_CLASSIC_NO_WORKER_ENV;
  }

  return NR_PHP_FRANKENPHP_RUN_CLASSIC;
}

/*
 * The oldest version the agent supports worker mode on, and the oldest it can
 * work with at all. They are fixed values, not tied to the latest release.
 */
static const nr_php_frankenphp_version_t nr_php_frankenphp_support_floor
    = {1, 11, 2};
static const nr_php_frankenphp_version_t nr_php_frankenphp_technical_floor
    = {NR_PHP_FRANKENPHP_TECHNICAL_FLOOR_MAJOR,
       NR_PHP_FRANKENPHP_TECHNICAL_FLOOR_MINOR,
       NR_PHP_FRANKENPHP_TECHNICAL_FLOOR_PATCH};

static bool nr_php_frankenphp_version_at_least(
    const nr_php_frankenphp_version_t* version,
    const nr_php_frankenphp_version_t* minimum) {
  if (version->major != minimum->major) {
    return version->major > minimum->major;
  }

  if (version->minor != minimum->minor) {
    return version->minor > minimum->minor;
  }

  return version->patch >= minimum->patch;
}

nr_php_frankenphp_mode_t nr_php_frankenphp_mode_for(
    nr_php_frankenphp_setting_t setting,
    const char* version,
    bool* forced) {
  nr_php_frankenphp_version_t parsed;
  bool known;

  if (NULL != forced) {
    *forced = false;
  }

  if (NR_PHP_FRANKENPHP_SETTING_OFF == setting) {
    return NR_PHP_FRANKENPHP_MODE_OFF;
  }

  known = NR_PHP_FRANKENPHP_VERSION_PARSED
          == nr_php_frankenphp_read_version(version, &parsed);

  if (known
      && nr_php_frankenphp_version_at_least(&parsed,
                                            &nr_php_frankenphp_support_floor)) {
    return NR_PHP_FRANKENPHP_MODE_INSTRUMENTED;
  }

  if (NR_PHP_FRANKENPHP_SETTING_FORCE != setting) {
    return NR_PHP_FRANKENPHP_MODE_UNSUPPORTED;
  }

  /*
   * The setting is force, and the version is below the support floor or
   * unknown. An unknown version is taken to be a custom build and is allowed
   * through.
   */
  if (!known
      || nr_php_frankenphp_version_at_least(
          &parsed, &nr_php_frankenphp_technical_floor)) {
    if (NULL != forced) {
      *forced = true;
    }
    return NR_PHP_FRANKENPHP_MODE_INSTRUMENTED;
  }

  return NR_PHP_FRANKENPHP_MODE_UNSUPPORTED;
}

/*
 * How many bytes of each request URI seen at RINIT the gate keeps, with the
 * terminating NUL. The URIs are only logged, so a cut one still says enough.
 */
#define NR_PHP_FRANKENPHP_RINIT_URI_SIZE 256

/*
 * What the agent learned about the current thread at RINIT, kept until
 * RSHUTDOWN. Each FrankenPHP thread runs its own script, so this is per
 * thread. It allocates nothing.
 */
typedef struct {
  nr_php_frankenphp_thread_role_t role;
  /*
   * Decided when the thread becomes a worker thread, and meaningful only on a
   * worker thread.
   */
  nr_php_frankenphp_mode_t mode;
  nr_php_frankenphp_run_t run;
  /*
   * The two request URIs seen at RINIT, SG(request_info).request_uri and
   * $_SERVER['REQUEST_URI'], as nr_php_frankenphp_keep_uri() keeps them: cut
   * at the first ?, # or ;, with control bytes as ?, truncated, and empty when
   * there was none. They are kept whatever their shape, because neither can
   * be read later instead: FrankenPHP updates both for each worker request.
   */
  char rinit_uri[NR_PHP_FRANKENPHP_RINIT_URI_SIZE];
  char rinit_server_uri[NR_PHP_FRANKENPHP_RINIT_URI_SIZE];
  /*
   * The outcome metrics that every transaction the thread sends carries,
   * decided with the mode. The version metric, which every FrankenPHP
   * transaction carries, needs no thread state.
   *
   * It and the pending bits outlive RSHUTDOWN, unlike the rest: a
   * transaction still open at the end of the script run is sent in
   * post-deactivate, after RSHUTDOWN, and carries them. Both are cleared at
   * the next RINIT, so that one worker lifetime's can't go on another
   * lifetime's transactions, or on a classic-mode one.
   */
  nr_php_frankenphp_outcome_t outcome;
  /*
   * The nr_php_frankenphp_pending_t bits: the metrics that go on the next
   * transaction the thread sends, and that a successful send consumes.
   */
  unsigned pending;
} nr_php_frankenphp_thread_t;

static nrt_thread_local nr_php_frankenphp_thread_t nr_php_frankenphp_thread
    = {.role = NR_PHP_FRANKENPHP_THREAD_UNKNOWN,
       .mode = NR_PHP_FRANKENPHP_MODE_INSTRUMENTED,
       .run = NR_PHP_FRANKENPHP_RUN_CLASSIC,
       .rinit_uri = "",
       .rinit_server_uri = "",
       .outcome = NR_PHP_FRANKENPHP_OUTCOME_NONE,
       .pending = 0};

static const char* nr_php_frankenphp_setting_name(
    nr_php_frankenphp_setting_t setting) {
  switch (setting) {
    case NR_PHP_FRANKENPHP_SETTING_FORCE:
      return "force";
    case NR_PHP_FRANKENPHP_SETTING_OFF:
      return "off";
    case NR_PHP_FRANKENPHP_SETTING_AUTO:
    case NR_PHP_FRANKENPHP_SETTING_AUTO_FROM_ON:
      break;
  }

  return "auto";
}

/*
 * Logs, at warning, that the agent records no worker request transactions in
 * this worker lifetime, because the setting doesn't allow the version.
 *
 * The text says why the version is unsupported, and names worker_mode=force
 * only where force helps. It doesn't for a version below the technical floor,
 * which worker mode can't instrument at all, under force too. The others are
 * a version that isn't X.Y.Z, which a source build or a static build without a
 * version reports, and a missing one. The version is as read, quoted.
 */
static void nr_php_frankenphp_log_unsupported(
    nr_php_frankenphp_setting_t setting,
    const char* version) {
  nr_php_frankenphp_version_t parsed;
  nr_php_frankenphp_version_kind_t kind
      = nr_php_frankenphp_read_version(version, &parsed);
  const char* setting_name = nr_php_frankenphp_setting_name(setting);

  if (NR_PHP_FRANKENPHP_VERSION_MISSING == kind) {
    nrl_warning(NRL_INIT,
                NR_PHP_FRANKENPHP_LOG_NO_VERSION
                NR_PHP_FRANKENPHP_LOG_WITH_SETTING NRP_FMT_UQ
                NR_PHP_FRANKENPHP_LOG_NO_TRANSACTIONS
                NR_PHP_FRANKENPHP_LOG_FORCE_HINT,
                NRP_CONFIG(setting_name));
  } else if (NR_PHP_FRANKENPHP_VERSION_UNREADABLE == kind) {
    nrl_warning(NRL_INIT,
                "FrankenPHP " NRP_FMT NR_PHP_FRANKENPHP_LOG_UNREADABLE
                NR_PHP_FRANKENPHP_LOG_WITH_SETTING NRP_FMT_UQ
                NR_PHP_FRANKENPHP_LOG_NO_TRANSACTIONS
                NR_PHP_FRANKENPHP_LOG_FORCE_HINT,
                NRP_CONFIG(version), NRP_CONFIG(setting_name));
  } else if (!nr_php_frankenphp_version_at_least(
                 &parsed, &nr_php_frankenphp_technical_floor)) {
    nrl_warning(NRL_INIT,
                "FrankenPHP " NRP_FMT NR_PHP_FRANKENPHP_LOG_BELOW_FLOOR
                NR_PHP_FRANKENPHP_LOG_NO_TRANSACTIONS,
                NRP_CONFIG(version));
  } else {
    nrl_warning(NRL_INIT,
                "FrankenPHP " NRP_FMT NR_PHP_FRANKENPHP_LOG_UNSUPPORTED
                NR_PHP_FRANKENPHP_LOG_WITH_SETTING NRP_FMT_UQ
                NR_PHP_FRANKENPHP_LOG_NO_TRANSACTIONS
                NR_PHP_FRANKENPHP_LOG_FORCE_HINT,
                NRP_CONFIG(version), NRP_CONFIG(setting_name));
  }
}

/*
 * Decides the mode of a thread that has just become a worker thread, from the
 * setting and the version read at MINIT, and the outcome that every
 * transaction the thread sends in the worker lifetime carries, and logs what
 * they mean. Under off there is no outcome.
 *
 * A version that the setting doesn't allow is logged at warning once per
 * worker lifetime, whether or not a transaction began. A version that only
 * worker_mode=force instruments is logged the same way. Both warnings name
 * the version as read, not as the metrics render it, because a support
 * engineer needs the exact string. worker_mode=off, and worker_mode=on, which
 * is read as auto, are logged once per MINIT.
 */
static void nr_php_frankenphp_decide_mode(void) {
  nr_php_frankenphp_setting_t setting
      = (nr_php_frankenphp_setting_t)NRINI(frankenphp_worker_mode);
  const char* version = NR_PHP_PROCESS_GLOBALS(frankenphp_version);
  bool forced = false;

  nr_php_frankenphp_thread.mode
      = nr_php_frankenphp_mode_for(setting, version, &forced);
  nr_php_frankenphp_thread.outcome = NR_PHP_FRANKENPHP_OUTCOME_NONE;

  if (NR_PHP_FRANKENPHP_SETTING_AUTO_FROM_ON == setting
      && nr_php_frankenphp_log_once(NR_PHP_FRANKENPHP_LOG_ON_MEANS_AUTO)) {
    nrl_warning(NRL_INIT, NR_PHP_FRANKENPHP_INI_WORKER_MODE
                "=on (or 1, true, yes) is read as auto; set it to force to "
                "instrument FrankenPHP versions the agent doesn't support");
  }

  switch (nr_php_frankenphp_thread.mode) {
    case NR_PHP_FRANKENPHP_MODE_OFF:
      if (nr_php_frankenphp_log_once(NR_PHP_FRANKENPHP_LOG_OFF)) {
        nrl_info(NRL_INIT, NR_PHP_FRANKENPHP_INI_WORKER_MODE
                 " is off, so the agent records nothing on FrankenPHP worker "
                 "threads");
      }
      break;

    case NR_PHP_FRANKENPHP_MODE_UNSUPPORTED:
      nr_php_frankenphp_thread.outcome = NR_PHP_FRANKENPHP_OUTCOME_UNSUPPORTED;
      nr_php_frankenphp_log_unsupported(setting, version);
      break;

    case NR_PHP_FRANKENPHP_MODE_INSTRUMENTED:
      nr_php_frankenphp_thread.outcome
          = forced ? NR_PHP_FRANKENPHP_OUTCOME_FORCED
                   : NR_PHP_FRANKENPHP_OUTCOME_INSTRUMENTED;
      if (forced) {
        nrl_warning(NRL_INIT,
                    "FrankenPHP " NRP_FMT
                    " isn't supported in worker mode; "
                    "with " NR_PHP_FRANKENPHP_INI_WORKER_MODE
                    "=force the agent instruments it anyway, which isn't "
                    "supported",
                    NRP_CONFIG(version));
      }
      break;
  }
}

/*
 * Names which of the two signals RINIT saw, for the log lines about what it
 * saw.
 */
static const char* nr_php_frankenphp_run_signals(nr_php_frankenphp_run_t run) {
  switch (run) {
    case NR_PHP_FRANKENPHP_RUN_BOOTSTRAP:
      return "both signals";
    case NR_PHP_FRANKENPHP_RUN_CLASSIC_WORKER_ENV_SET:
      return "FRANKENPHP_WORKER=1 without a worker script's URI";
    case NR_PHP_FRANKENPHP_RUN_CLASSIC_NO_WORKER_ENV:
      return "a worker script's URI without FRANKENPHP_WORKER=1";
    case NR_PHP_FRANKENPHP_RUN_CLASSIC:
      break;
  }

  return "neither signal";
}

/*
 * Keeps a request URI seen at RINIT for the log lines. It is cut at its first
 * ?, # or ;, as nr_txn_set_request_uri() stores a URI, so that no query
 * string reaches the log, and truncated to the buffer. NULL keeps an empty
 * one.
 *
 * A control byte (below 0x20, or 0x7f) is replaced by ?. From FrankenPHP
 * 1.14.2 SG(request_info).request_uri is the decoded path, so a request for
 * /index.php/a%0Ab gives it a newline, which the logger writes as it is, and
 * RINIT logs both URIs on every script run.
 */
static void nr_php_frankenphp_keep_uri(char* dest,
                                       size_t size,
                                       const char* uri) {
  size_t len = (size_t)nr_strcspn(uri, "?#;");
  size_t i;

  if (0 == size) {
    return;
  }

  if (len >= size) {
    len = size - 1;
  }

  for (i = 0; i < len; i++) {
    unsigned char c = (unsigned char)uri[i];

    dest[i] = (c < 0x20 || 0x7f == c) ? '?' : (char)c;
  }
  dest[len] = '\0';
}

/*
 * Classifies the script run from the two request URIs and FRANKENPHP_WORKER.
 *
 * The variable is read from $_SERVER first. Only when it isn't there and
 * either URI is bootstrap-shaped is it read from the SAPI's environment, the
 * one case in which it can make the run a worker bootstrap. Skipping it
 * otherwise can only miss the info line for FRANKENPHP_WORKER=1 on URIs that
 * aren't bootstrap-shaped. Before FrankenPHP v1.12.0 sapi_getenv() is a call
 * into Go, too costly for every classic-mode RINIT. From v1.12.0 it is a C
 * hash lookup.
 */
static nr_php_frankenphp_run_t nr_php_frankenphp_rinit_classify(
    const char* request_uri,
    const char* server_request_uri) {
  char* worker = nr_php_get_server_global("FRANKENPHP_WORKER");
  nr_php_frankenphp_run_t run;

  if (NULL == worker
      && NR_PHP_FRANKENPHP_RUN_CLASSIC_NO_WORKER_ENV
             == nr_php_frankenphp_classify_run(request_uri, server_request_uri,
                                               NULL)) {
    char* env = sapi_getenv(NR_PSTR("FRANKENPHP_WORKER"));

    run = nr_php_frankenphp_classify_run(request_uri, server_request_uri, env);
    if (NULL != env) {
      efree(env);
    }
    return run;
  }

  run = nr_php_frankenphp_classify_run(request_uri, server_request_uri, worker);
  nr_free(worker);
  return run;
}

void nr_php_frankenphp_rinit(void) {
  const char* request_uri = SG(request_info).request_uri;
  char* server_request_uri = nr_php_get_server_global("REQUEST_URI");

  /*
   * The last script run's outcome, and what it left pending that no
   * transaction consumed. They belong to that worker lifetime, so drop them
   * before this run can send anything.
   */
  nr_php_frankenphp_thread.outcome = NR_PHP_FRANKENPHP_OUTCOME_NONE;
  nr_php_frankenphp_thread.pending = 0;

  /*
   * The run is classified from the URIs as they are, because cutting them
   * could change their shape (*?x is bootstrap-shaped, and * isn't), and only
   * then are they cut for the log lines.
   */
  nr_php_frankenphp_thread.run
      = nr_php_frankenphp_rinit_classify(request_uri, server_request_uri);
  nr_php_frankenphp_keep_uri(nr_php_frankenphp_thread.rinit_uri,
                             sizeof(nr_php_frankenphp_thread.rinit_uri),
                             request_uri);
  nr_php_frankenphp_keep_uri(nr_php_frankenphp_thread.rinit_server_uri,
                             sizeof(nr_php_frankenphp_thread.rinit_server_uri),
                             server_request_uri);
  nr_free(server_request_uri);

  nrl_verbosedebug(
      NRL_INIT,
      "FrankenPHP RINIT saw " NRP_FMT_UQ " (request URI " NRP_FMT
      ", $_SERVER['REQUEST_URI'] " NRP_FMT "); the script run is " NRP_FMT_UQ,
      NRP_CONFIG(nr_php_frankenphp_run_signals(nr_php_frankenphp_thread.run)),
      NRP_URL(nr_php_frankenphp_thread.rinit_uri),
      NRP_URL(nr_php_frankenphp_thread.rinit_server_uri),
      NRP_CONFIG(NR_PHP_FRANKENPHP_RUN_BOOTSTRAP == nr_php_frankenphp_thread.run
                     ? "a worker bootstrap"
                     : "classic mode"));

  switch (nr_php_frankenphp_thread.run) {
    case NR_PHP_FRANKENPHP_RUN_BOOTSTRAP:
      nr_php_frankenphp_thread.role = NR_PHP_FRANKENPHP_THREAD_WORKER;
      nr_php_frankenphp_decide_mode();

      /* Under off nothing is recorded on a worker thread. */
      if (NR_PHP_FRANKENPHP_MODE_OFF == nr_php_frankenphp_thread.mode) {
        return;
      }

      /*
       * The bootstrap is named as soon as it begins, so that it keeps the
       * name however it ends: early, with newrelic_end_of_transaction(), or
       * at the end of a worker script that fails before its first
       * frankenphp_handle_request() call. The thread is a worker thread
       * before the transaction begins, so the begin makes it a background
       * job, as it does every transaction begun on a worker thread outside a
       * worker request. On an unsupported version the bootstrap is recorded
       * too, and carries the unsupported metrics.
       */
      nr_php_txn_begin(0, 0);
      if (NULL != NRPRG(txn)) {
        nr_txn_set_path("FrankenPHP worker bootstrap", NRPRG(txn),
                        NR_PHP_FRANKENPHP_BOOTSTRAP_TXN_NAME,
                        NR_PATH_TYPE_CUSTOM, NR_OK_TO_OVERWRITE);
      }
      return;

    case NR_PHP_FRANKENPHP_RUN_CLASSIC_WORKER_ENV_SET:
      if (nr_php_frankenphp_log_once(NR_PHP_FRANKENPHP_LOG_WORKER_ENV_SET)) {
        nrl_info(NRL_INIT,
                 "FRANKENPHP_WORKER is 1 for a request that isn't a worker "
                 "script's bootstrap; the agent takes it for classic mode");
      }
      break;

    case NR_PHP_FRANKENPHP_RUN_CLASSIC_NO_WORKER_ENV:
      if (nr_php_frankenphp_log_once(NR_PHP_FRANKENPHP_LOG_NO_WORKER_ENV)) {
        nrl_info(NRL_INIT,
                 "the request URI " NRP_FMT " ($_SERVER['REQUEST_URI'] " NRP_FMT
                 ") looks like a worker script's, but FRANKENPHP_WORKER isn't "
                 "1; the agent takes the script run for classic mode",
                 NRP_URL(nr_php_frankenphp_thread.rinit_uri),
                 NRP_URL(nr_php_frankenphp_thread.rinit_server_uri));
      }
      break;

    case NR_PHP_FRANKENPHP_RUN_CLASSIC:
      break;
  }

  nr_php_frankenphp_thread.role = NR_PHP_FRANKENPHP_THREAD_CLASSIC;
  nr_php_txn_begin(0, 0);
}

nr_php_frankenphp_thread_role_t nr_php_frankenphp_thread_role(void) {
  return nr_php_frankenphp_thread.role;
}

nr_php_frankenphp_mode_t nr_php_frankenphp_thread_mode(void) {
  return nr_php_frankenphp_thread.mode;
}

nr_php_frankenphp_outcome_t nr_php_frankenphp_thread_outcome(void) {
  return nr_php_frankenphp_thread.outcome;
}

void nr_php_frankenphp_confirm_worker_thread(void) {
  nr_php_frankenphp_thread.role = NR_PHP_FRANKENPHP_THREAD_WORKER;
  nr_php_frankenphp_decide_mode();

  /*
   * RINIT took a worker thread for classic mode, so a signal that the agent
   * reads from FrankenPHP has drifted. The metric goes on the next
   * transaction the thread sends, unless the mode is off, under which the
   * thread sends none. The warning is logged whatever the mode, and names
   * what RINIT saw: the two URIs it kept, because FrankenPHP updates both for
   * each worker request. With both in one line, a drift in either shows.
   */
  if (NR_PHP_FRANKENPHP_MODE_OFF != nr_php_frankenphp_thread.mode) {
    nr_php_frankenphp_thread.pending |= NR_PHP_FRANKENPHP_PENDING_DETECTED_LATE;
  }
  if (nr_php_frankenphp_log_once(NR_PHP_FRANKENPHP_LOG_DETECTED_LATE)) {
    nrl_warning(
        NRL_INIT,
        "RINIT took a FrankenPHP worker thread for classic mode (" NRP_FMT_UQ
        ", request URI " NRP_FMT ", $_SERVER['REQUEST_URI'] " NRP_FMT
        "); the agent records it as a worker thread from now on. The signals "
        "that FrankenPHP gives for a worker script may have changed",
        NRP_CONFIG(nr_php_frankenphp_run_signals(nr_php_frankenphp_thread.run)),
        NRP_URL(nr_php_frankenphp_thread.rinit_uri),
        NRP_URL(nr_php_frankenphp_thread.rinit_server_uri));
  }
}

void nr_php_frankenphp_gate_rshutdown(void) {
  /*
   * The outcome and the pending bits are kept, for a transaction that is
   * still open and is sent in post-deactivate. The next RINIT clears them.
   */
  nr_php_frankenphp_thread.role = NR_PHP_FRANKENPHP_THREAD_UNKNOWN;
  nr_php_frankenphp_thread.mode = NR_PHP_FRANKENPHP_MODE_INSTRUMENTED;
  nr_php_frankenphp_thread.run = NR_PHP_FRANKENPHP_RUN_CLASSIC;
  nr_php_frankenphp_thread.rinit_uri[0] = '\0';
  nr_php_frankenphp_thread.rinit_server_uri[0] = '\0';
}

unsigned nr_php_frankenphp_thread_pending_metrics(void) {
  return nr_php_frankenphp_thread.pending;
}

/*
 * The bytes that a metric name segment may hold: ASCII letters and digits,
 * ., _, + and -. The ranges are spelled out, because isalnum() depends on the
 * locale. Every byte above 0x7F is outside them, so the name stays valid
 * UTF-8 even when the cut splits a character.
 */
static bool nr_php_frankenphp_metric_byte_allowed(unsigned char c) {
  return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z')
         || (c >= 'a' && c <= 'z') || '.' == c || '_' == c || '+' == c
         || '-' == c;
}

char* nr_php_frankenphp_version_metric_name(const char* prefix,
                                            const char* version) {
  nr_php_frankenphp_version_t parsed;
  char segment[NR_PHP_FRANKENPHP_VERSION_METRIC_MAX + 1];
  size_t i;

  if (NULL == prefix) {
    return NULL;
  }

  switch (nr_php_frankenphp_read_version(version, &parsed)) {
    case NR_PHP_FRANKENPHP_VERSION_PARSED:
      return nr_formatf("%s%d.%d.%d", prefix, parsed.major, parsed.minor,
                        parsed.patch);

    case NR_PHP_FRANKENPHP_VERSION_MISSING:
      return nr_formatf("%sunknown", prefix);

    case NR_PHP_FRANKENPHP_VERSION_UNREADABLE:
      break;
  }

  for (i = 0; i < NR_PHP_FRANKENPHP_VERSION_METRIC_MAX && '\0' != version[i];
       i++) {
    segment[i]
        = nr_php_frankenphp_metric_byte_allowed((unsigned char)version[i])
              ? version[i]
              : '_';
  }
  segment[i] = '\0';

  return nr_formatf("%s%s", prefix, segment);
}

/* Adds the metric that the prefix and the version name, once. */
static void nr_php_frankenphp_add_version_metric(nrtxn_t* txn,
                                                 const char* prefix,
                                                 const char* version) {
  char* name = nr_php_frankenphp_version_metric_name(prefix, version);

  nrm_force_add(txn->unscoped_metrics, name, 0);
  nr_free(name);
}

void nr_php_frankenphp_txn_sending(nrtxn_t* txn) {
  const char* version;

  if (NULL == txn) {
    return;
  }

  version = NR_PHP_PROCESS_GLOBALS(frankenphp_version);

  /* Every FrankenPHP transaction, classic mode included. */
  nr_php_frankenphp_add_version_metric(
      txn, NR_PHP_FRANKENPHP_METRIC_VERSION_PREFIX, version);

  /* Every transaction a worker thread sends, once the agent knows it is one. */
  switch (nr_php_frankenphp_thread.outcome) {
    case NR_PHP_FRANKENPHP_OUTCOME_NONE:
      break;

    case NR_PHP_FRANKENPHP_OUTCOME_INSTRUMENTED:
      nrm_force_add(txn->unscoped_metrics,
                    NR_PHP_FRANKENPHP_METRIC_INSTRUMENTED, 0);
      break;

    case NR_PHP_FRANKENPHP_OUTCOME_FORCED:
      nrm_force_add(txn->unscoped_metrics, NR_PHP_FRANKENPHP_METRIC_FORCED, 0);
      nr_php_frankenphp_add_version_metric(
          txn, NR_PHP_FRANKENPHP_METRIC_FORCED_PREFIX, version);
      break;

    case NR_PHP_FRANKENPHP_OUTCOME_UNSUPPORTED:
      nrm_force_add(txn->unscoped_metrics, NR_PHP_FRANKENPHP_METRIC_UNSUPPORTED,
                    0);
      nr_php_frankenphp_add_version_metric(
          txn, NR_PHP_FRANKENPHP_METRIC_UNSUPPORTED_PREFIX, version);
      break;
  }

  /* The next transaction the thread sends, until a send succeeds. */
  if (nr_php_frankenphp_thread.pending
      & NR_PHP_FRANKENPHP_PENDING_DETECTED_LATE) {
    nrm_force_add(txn->unscoped_metrics, NR_PHP_FRANKENPHP_METRIC_DETECTED_LATE,
                  0);
  }
}

void nr_php_frankenphp_txn_sent(void) {
  /* The outcome stays: the thread's next transaction carries it too. */
  nr_php_frankenphp_thread.pending = 0;
}

#endif /* ZTS */
