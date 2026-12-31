/*
 * Copyright 2020 New Relic Corporation. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

#include "nr_axiom.h"

#include <stddef.h>
#include <stdio.h>

#include "nr_agent.h"
#include "nr_app.h"
#include "nr_app_private.h"
#include "nr_commands.h"
#include "nr_rules.h"
#include "util_memory.h"
#include "util_metrics.h"
#include "util_reply.h"
#include "util_sleep.h"
#include "util_strings.h"
#include "util_system.h"
#include "util_threads.h"
#include "util_time.h"

#include "tlib_main.h"

#define TEST_LICENSE "0123456789012345678901234567890123456789"
#define TEST_AGENT_RUN_ID "12345678"
#define TEST_LABELS_JSON \
  "{\"Data Center\":\"US-East\",\"Server Color\":\"Beige\"}"
#define TEST_METADATA_JSON \
  "{\"NEW_RELIC_METADATA_ZIP\":\"zap\",\"NEW_RELIC_METADATA_ONE\":\"one\"}"

typedef struct _test_app_state_t {
  bool cmd_appinfo_succeed;
  int cmd_appinfo_called;
  bool last_daemon_query_reset;
  /*
   * When set, a successful nr_cmd_appinfo_tx mock call sets the app to
   * cmd_appinfo_state rather than to the global nr_cmd_appinfo_tx_state,
   * which other tests change while test_main runs in several threads.
   */
  bool use_cmd_appinfo_state;
  nrapptype_t cmd_appinfo_state;
  /*
   * When set, nr_cmd_appinfo_tx mock calls fail until another thread sets
   * lock_taken_during_wait. Both threads access cmd_appinfo_called and
   * lock_taken_during_wait only with the app locked.
   */
  bool fail_until_lock_taken;
  bool lock_taken_during_wait;
} test_app_state_t;

nr_status_t nr_agent_probe_daemon_connection(void) {
  return NR_SUCCESS;
}

typedef struct _nrintharvest_t {
  int dummy;
} nrintharvest_t;

static nrobj_t* settings_callback_fn(void) {
  return nro_create_from_json("[\"my_settings\"]");
}

#define NR_EXPECTED_PRINTABLE_LICENSE "12...89"

static void test_app_match(void) {
  nr_status_t rv;
  nrapp_t app;
  nr_app_info_t info;

  nr_memset(&info, 0, sizeof(info));
  nr_memset(&app.info, 0, sizeof(app.info));

  app.info.license = nr_strdup("mylicense");
  app.info.appname = nr_strdup("one;two");

  rv = nr_app_match(0, 0);
  tlib_pass_if_status_failure("zero params", rv);

  rv = nr_app_match(&app, 0);
  tlib_pass_if_status_failure("null info", rv);

  info.license = nr_strdup("mylicense");
  info.appname = nr_strdup("one;two");
  rv = nr_app_match(0, &info);
  tlib_pass_if_status_failure("null app", rv);
  nr_app_info_destroy_fields(&info);

  info.license = nr_strdup("mylicense");
  info.appname = NULL;
  rv = nr_app_match(&app, &info);
  tlib_pass_if_status_failure("null appname", rv);
  nr_app_info_destroy_fields(&info);

  info.license = NULL;
  info.appname = nr_strdup("one;two");
  rv = nr_app_match(&app, &info);
  tlib_pass_if_status_failure("license doesnt match", rv);
  nr_app_info_destroy_fields(&info);

  info.license = nr_strdup("mylicense");
  info.appname = nr_strdup("on;two");
  rv = nr_app_match(&app, &info);
  tlib_pass_if_status_failure("appname doesnt match", rv);
  nr_app_info_destroy_fields(&info);

  info.license = nr_strdup("mylicense");
  info.appname = nr_strdup("onee");
  rv = nr_app_match(&app, &info);
  tlib_pass_if_status_failure("appname doesnt match", rv);
  nr_app_info_destroy_fields(&info);

  info.license = nr_strdup("mylicense");
  info.appname = nr_strdup("on");
  rv = nr_app_match(&app, &info);
  tlib_pass_if_status_failure("appname doesnt match", rv);
  nr_app_info_destroy_fields(&info);

  info.license = nr_strdup("mylicense");
  info.appname = nr_strdup("one;two");
  rv = nr_app_match(&app, &info);
  tlib_pass_if_status_success("multiple appname success", rv);
  nr_app_info_destroy_fields(&info);

  info.license = nr_strdup("mylicense");
  info.appname = nr_strdup("one;other");
  rv = nr_app_match(&app, &info);
  tlib_pass_if_status_failure("all appnames are used", rv);
  nr_app_info_destroy_fields(&info);

  info.license = nr_strdup("mylicense");
  info.appname = nr_strdup("one");
  rv = nr_app_match(&app, &info);
  tlib_pass_if_status_failure("all appnames are used", rv);
  nr_app_info_destroy_fields(&info);

  info.license = nr_strdup("mylicense");
  info.appname = nr_strdup("one;two;three");
  rv = nr_app_match(&app, &info);
  tlib_pass_if_status_failure("all appnames are used", rv);
  nr_app_info_destroy_fields(&info);

  info.license = nr_strdup("mylicense");
  info.appname = nr_strdup("one;two");
  info.trace_observer_host = nr_strdup("trace-observer");
  rv = nr_app_match(&app, &info);
  tlib_pass_if_status_failure("trace observer host failure", rv);
  nr_app_info_destroy_fields(&info);

  app.info.trace_observer_host = nr_strdup("trace-observer");
  info.license = nr_strdup("mylicense");
  info.appname = nr_strdup("one;two");
  info.trace_observer_host = NULL;
  rv = nr_app_match(&app, &info);
  tlib_pass_if_status_failure("trace observer host failure", rv);
  nr_app_info_destroy_fields(&info);

  info.license = nr_strdup("mylicense");
  info.appname = nr_strdup("one;two");
  info.trace_observer_host = nr_strdup("trace-observer");
  rv = nr_app_match(&app, &info);
  tlib_pass_if_status_success("trace observer host success", rv);
  nr_app_info_destroy_fields(&info);

  info.license = nr_strdup("mylicense");
  info.appname = nr_strdup("one;two");
  info.trace_observer_host = nr_strdup("trace-observer");
  info.trace_observer_port = 443;
  rv = nr_app_match(&app, &info);
  tlib_pass_if_status_failure("trace observer port failure", rv);
  nr_app_info_destroy_fields(&info);

  info.license = nr_strdup("mylicense");
  info.appname = nr_strdup("one;two");
  info.trace_observer_host = nr_strdup("trace-observer");
  info.trace_observer_port = 443;
  app.info.trace_observer_port = 443;
  rv = nr_app_match(&app, &info);
  tlib_pass_if_status_success("trace observer port success", rv);
  nr_app_info_destroy_fields(&info);
  nr_app_info_destroy_fields(&app.info);
}

static void test_applist_create_destroy(void) {
  nrapplist_t* applist;

  applist = nr_applist_create();
  tlib_pass_if_not_null("applist created", applist);

  nr_applist_destroy(&applist);
  tlib_pass_if_null("applist destroy", applist);

  /* Don't blow up */
  applist = 0;
  nr_applist_destroy(0);
  nr_applist_destroy(&applist);
}

static void test_find_or_add_app(void) {
  int i;
  nrapp_t* app;
  nrapplist_t* applist = nr_applist_create();
  nr_app_info_t info;
  char* appname;
  char* license;
  char* system_host_name = nr_system_get_hostname();
  char* trace_observer_host;

  license = nr_strdup("1234500000000000000000000000000000006789");
  appname = nr_strdup("test-app");
  trace_observer_host = nr_strdup("trace-observer");

  nr_memset(&info, 0, sizeof(info));
  info.license = license;
  info.version = nr_strdup("my_version");
  info.lang = nr_strdup("my_language");
  info.appname = appname;
  info.settings = nro_create_from_json("[\"my_settings\"]");
  info.environment = nro_create_from_json("[\"my_environment\"]");
  info.labels = nro_create_from_json(TEST_LABELS_JSON);
  info.metadata = nro_create_from_json(TEST_METADATA_JSON);
  info.host_display_name = nr_strdup("my_host_display_name");
  info.high_security = 0;
  info.redirect_collector = nr_strdup("collector.newrelic.com");
  info.trace_observer_host = trace_observer_host;

  tlib_pass_if_int_equal("applist starts empty", 0, applist->num_apps);

  /*
   * Test : Bad Parameters
   */
  app = nr_app_find_or_add_app(0, 0);
  tlib_pass_if_null("zero params", app);
  app = nr_app_find_or_add_app(applist, 0);
  tlib_pass_if_null("zero info", app);
  app = nr_app_find_or_add_app(0, &info);
  tlib_pass_if_null("zero applist", app);

  /*
   * Fill up applist
   */
  for (i = 0; i < NR_APP_LIMIT; i++) {
    char entity_name[64];
    char app_name[80];
    char lic[64];

    /* License must be 40 characters for plicense creation. */
    snprintf(lic, 41, "12345%05d000000000000000000000000006789", i);
    snprintf(entity_name, 64, "appname%d", i);
    snprintf(app_name, 80, "%s;OtherApp", entity_name);

    info.appname = app_name;
    info.license = lic;

    app = nr_app_find_or_add_app(applist, &info);

    tlib_pass_if_not_null("new app", app);
    tlib_pass_if_int_equal("new app", i + 1, applist->num_apps);
    if (0 != app) {
      tlib_pass_if_str_equal("new app", app_name, app->info.appname);
      tlib_pass_if_str_equal("new app", entity_name, app->entity_name);
      tlib_pass_if_str_equal("new app", lic, app->info.license);
      tlib_pass_if_str_equal("new app", info.version, app->info.version);
      tlib_pass_if_str_equal("new app", info.lang, app->info.lang);
      tlib_pass_if_str_equal("new app", NR_EXPECTED_PRINTABLE_LICENSE,
                             app->plicense);
      tlib_pass_if_int_equal("new app", (int)NR_APP_UNKNOWN, (int)app->state);
      test_obj_as_json("new app", app->info.settings, "[\"my_settings\"]");
      test_obj_as_json("new app", app->info.environment,
                       "[\"my_environment\"]");
      test_obj_as_json("new app", app->info.labels, TEST_LABELS_JSON);
      test_obj_as_json("new app", app->info.metadata, TEST_METADATA_JSON);
      tlib_pass_if_str_equal("new app", info.host_display_name,
                             app->info.host_display_name);
      tlib_pass_if_str_equal("new app", info.redirect_collector,
                             app->info.redirect_collector);
      tlib_pass_if_str_equal("new app", system_host_name, app->host_name);
      tlib_pass_if_str_equal("new app", info.trace_observer_host,
                             app->info.trace_observer_host);
      nrt_mutex_unlock(&app->app_lock);
    }
  }

  /*
   * Adding app to full applist fails
   */
  info.appname = appname;
  info.license = license;
  app = nr_app_find_or_add_app(applist, &info);
  tlib_pass_if_null("full applist", app);

  /*
   * Adding an app with a different trace observer fails, since it's a "new"
   * app.
   */
  info.trace_observer_host = NULL;
  tlib_pass_if_null("full, non-matching app",
                    nr_app_find_or_add_app(applist, &info));

  /*
   * Find those apps
   */
  for (i = 0; i < NR_APP_LIMIT; i++) {
    char entity_name[64];
    char app_name[80];
    char lic[64];

    snprintf(lic, 41, "12345%05d000000000000000000000000006789", i);
    snprintf(entity_name, 64, "appname%d", i);
    snprintf(app_name, 80, "%s;OtherApp", entity_name);

    info.appname = app_name;
    info.license = lic;
    info.trace_observer_host = trace_observer_host;

    app = nr_app_find_or_add_app(applist, &info);

    tlib_pass_if_not_null("find app", app);
    if (0 != app) {
      tlib_pass_if_str_equal("new app", app_name, app->info.appname);
      tlib_pass_if_str_equal("new app", entity_name, app->entity_name);
      tlib_pass_if_str_equal("find app", lic, app->info.license);
      tlib_pass_if_str_equal("find app", info.version, app->info.version);
      tlib_pass_if_str_equal("find app", info.lang, app->info.lang);
      tlib_pass_if_str_equal("find app", NR_EXPECTED_PRINTABLE_LICENSE,
                             app->plicense);
      tlib_pass_if_int_equal("find app", (int)NR_APP_UNKNOWN, (int)app->state);
      test_obj_as_json("find app", app->info.settings, "[\"my_settings\"]");
      test_obj_as_json("find app", app->info.environment,
                       "[\"my_environment\"]");
      test_obj_as_json("find app", app->info.labels, TEST_LABELS_JSON);
      test_obj_as_json("find app", app->info.metadata, TEST_METADATA_JSON);
      tlib_pass_if_str_equal("find app", info.host_display_name,
                             app->info.host_display_name);
      tlib_pass_if_str_equal("new app", info.redirect_collector,
                             app->info.redirect_collector);
      tlib_pass_if_str_equal("new app", system_host_name, app->host_name);
      tlib_pass_if_str_equal("new app", info.trace_observer_host,
                             app->info.trace_observer_host);
      nrt_mutex_unlock(&app->app_lock);
    }
  }

  info.appname = appname;
  info.license = license;
  appname = NULL;
  license = NULL;
  nr_free(system_host_name);
  nr_app_info_destroy_fields(&info);
  nr_applist_destroy(&applist);
}

static void test_app_find_locked(void) {
  nrapplist_t* applist = nr_applist_create();
  nrapp_t* app = NULL;
  nr_app_info_t info;
  nr_app_info_t search_info;

  nr_memset(&info, 0, sizeof(info));
  info.license = nr_strdup("0123456789012345678901234567890123456789");
  info.appname = nr_strdup("Test App");
  info.trace_observer_host = nr_strdup("");
  /* nr_app_info_valid() requires these to be non-NULL as well. */
  info.environment = nro_create_from_json("[]");
  info.lang = nr_strdup("php");
  info.version = nr_strdup("1.0");
  info.redirect_collector = nr_strdup("collector.newrelic.com");

  /* Bad parameters */
  tlib_pass_if_null("NULL applist", nr_app_find_locked(NULL, &info));
  tlib_pass_if_null("NULL info", nr_app_find_locked(applist, NULL));

  /* No match yet: does not create */
  tlib_pass_if_null("no match, empty applist",
                    nr_app_find_locked(applist, &info));
  tlib_pass_if_int_equal("no creation side effect", 0, applist->num_apps);

  /* Create the app via the existing creating path, then find it */
  app = nr_app_find_or_add_app(applist, &info);
  tlib_pass_if_not_null("app created", app);
  if (app) {
    nrt_mutex_unlock(&app->app_lock);
  }

  nr_memset(&search_info, 0, sizeof(search_info));
  search_info.license = nr_strdup(info.license);
  search_info.appname = nr_strdup(info.appname);
  search_info.trace_observer_host = nr_strdup("");
  search_info.environment = nro_create_from_json("[]");
  search_info.lang = nr_strdup("php");
  search_info.version = nr_strdup("1.0");
  search_info.redirect_collector = nr_strdup("collector.newrelic.com");

  app = nr_app_find_locked(applist, &search_info);
  tlib_pass_if_not_null("match found", app);
  if (app) {
    nrt_mutex_unlock(&app->app_lock);
  }
  tlib_pass_if_int_equal("still just one app, no duplicate creation", 1,
                         applist->num_apps);

  nr_app_info_destroy_fields(&info);
  nr_app_info_destroy_fields(&search_info);
  nr_applist_destroy(&applist);
}

static void test_find_or_add_app_high_security_mismatch(void) {
  nrapp_t* app;
  nr_app_info_t info;
  nrapplist_t* applist = nr_applist_create();

  nr_memset(&info, 0, sizeof(info));
  info.license = nr_strdup("1234500000000000000000000000000000006789");
  info.version = nr_strdup("my_version");
  info.lang = nr_strdup("my_language");
  info.appname = nr_strdup("test-app");
  info.settings = nro_create_from_json("[\"my_settings\"]");
  info.environment = nro_create_from_json("[\"my_environment\"]");
  info.labels = nro_create_from_json(TEST_LABELS_JSON);
  info.metadata = nro_create_from_json(TEST_METADATA_JSON);
  info.high_security = 0;
  info.redirect_collector = nr_strdup("collector.newrelic.com");

  tlib_pass_if_int_equal("applist starts empty", 0, applist->num_apps);

  /*
   * Add the app without high security.
   */
  app = nr_app_find_or_add_app(applist, &info);
  tlib_pass_if_not_null("app added", app);
  if (app) {
    tlib_pass_if_int_equal("app has high security off", 0,
                           app->info.high_security);
    nrt_mutex_unlock(&app->app_lock);
  }

  /*
   * Find the same app without high security.
   */
  app = nr_app_find_or_add_app(applist, &info);
  tlib_pass_if_not_null("app found", app);
  if (app) {
    tlib_pass_if_int_equal("app has high security off", 0,
                           app->info.high_security);
    nrt_mutex_unlock(&app->app_lock);
  }

  /*
   * Looking for the same app with high security on fails.
   */
  info.high_security = 1;
  app = nr_app_find_or_add_app(applist, &info);
  tlib_pass_if_null("app added", app);

  nr_applist_destroy(&applist);

  applist = nr_applist_create();

  /*
   * Perform the same tests, but this time with high security being true on the
   * app that was first added.
   */
  info.high_security = 1;
  app = nr_app_find_or_add_app(applist, &info);
  tlib_pass_if_not_null("app added", app);
  if (app) {
    tlib_pass_if_int_equal("app has high security on", 1,
                           app->info.high_security);
    nrt_mutex_unlock(&app->app_lock);
  }
  app = nr_app_find_or_add_app(applist, &info);
  tlib_pass_if_not_null("app found", app);
  if (app) {
    tlib_pass_if_int_equal("app has high security on", 1,
                           app->info.high_security);
    nrt_mutex_unlock(&app->app_lock);
  }

  info.high_security = 0;
  app = nr_app_find_or_add_app(applist, &info);
  tlib_pass_if_null("app added", app);

  nr_applist_destroy(&applist);
  nr_app_info_destroy_fields(&info);
}

static void test_find_locked_high_security_mismatch(void) {
  nrapp_t* app;
  nr_app_info_t info;
  nrapplist_t* applist = nr_applist_create();

  nr_memset(&info, 0, sizeof(info));
  info.license = nr_strdup("1234500000000000000000000000000000006789");
  info.version = nr_strdup("my_version");
  info.lang = nr_strdup("my_language");
  info.appname = nr_strdup("test-app");
  info.environment = nro_create_from_json("[\"my_environment\"]");
  info.trace_observer_host = nr_strdup("");
  info.redirect_collector = nr_strdup("collector.newrelic.com");
  info.high_security = 0;

  /*
   * Add the app without high security.
   */
  app = nr_app_find_or_add_app(applist, &info);
  tlib_pass_if_not_null("app added", app);
  if (app) {
    nrt_mutex_unlock(&app->app_lock);
  }

  /*
   * Finding the same app with high security on fails -- before the fix,
   * nr_app_find_locked() never checked high_security at all and would
   * have returned the mismatched app.
   */
  info.high_security = 1;
  app = nr_app_find_locked(applist, &info);
  tlib_pass_if_null("mismatched high security not found", app);

  /*
   * Finding the same app with matching high security still succeeds --
   * confirms the check doesn't false-positive.
   */
  info.high_security = 0;
  app = nr_app_find_locked(applist, &info);
  tlib_pass_if_not_null("matching high security found", app);
  if (app) {
    nrt_mutex_unlock(&app->app_lock);
  }

  nr_applist_destroy(&applist);
  nr_app_info_destroy_fields(&info);
}

/*
 * This global variable allows us to control the app state
 * set by the local nr_cmd_appinfo_tx mock function.
 */
nrapptype_t nr_cmd_appinfo_tx_state = NR_APP_OK;

nr_status_t nr_cmd_appinfo_tx(nrapp_t* app) {
  test_app_state_t* p = (test_app_state_t*)tlib_getspecific();

  p->cmd_appinfo_called += 1;

  if (p->last_daemon_query_reset) {
    app->last_daemon_query = 0;
  }

  if (p->fail_until_lock_taken && !p->lock_taken_during_wait) {
    return NR_FAILURE;
  }

  if (p->cmd_appinfo_succeed) {
    app->state = p->use_cmd_appinfo_state ? (int)p->cmd_appinfo_state
                                          : (int)nr_cmd_appinfo_tx_state;
    return NR_SUCCESS;
  }

  return NR_FAILURE;
}

static void test_agent_should_do_app_daemon_query(void) {
  int do_query;
  nrapp_t app;
  time_t now = time(0);

  do_query = nr_agent_should_do_app_daemon_query(0, now);
  tlib_pass_if_int_equal("null app", 0, do_query);

  /*
   * Test : Application Unknown
   */
  app.state = NR_APP_UNKNOWN;
  app.failed_daemon_query_count = 0;
  app.last_daemon_query = now - (NR_APP_UNKNOWN_QUERY_BACKOFF_SECONDS - 1);
  do_query = nr_agent_should_do_app_daemon_query(&app, now);
  tlib_pass_if_int_equal("app unknown no failed queries do query", 1, do_query);

  app.state = NR_APP_UNKNOWN;
  app.failed_daemon_query_count = 0;
  app.last_daemon_query = now - (NR_APP_UNKNOWN_QUERY_BACKOFF_SECONDS + 1);
  do_query = nr_agent_should_do_app_daemon_query(&app, now);
  tlib_pass_if_int_equal("app unknown no failed queries do query", 1, do_query);

  app.state = NR_APP_UNKNOWN;
  app.failed_daemon_query_count = 999;
  app.last_daemon_query
      = now - (NR_APP_UNKNOWN_QUERY_BACKOFF_LIMIT_SECONDS - 1);
  do_query = nr_agent_should_do_app_daemon_query(&app, now);
  tlib_pass_if_int_equal("app unknown max backoff too soon", 0, do_query);

  app.state = NR_APP_UNKNOWN;
  app.failed_daemon_query_count = 999;
  app.last_daemon_query
      = now - (NR_APP_UNKNOWN_QUERY_BACKOFF_LIMIT_SECONDS + 1);
  do_query = nr_agent_should_do_app_daemon_query(&app, now);
  tlib_pass_if_int_equal("app unknown max backoff do query", 1, do_query);

  /*
   * Test : Application OK
   */
  app.state = NR_APP_OK;
  app.last_daemon_query = now - (NR_APP_REFRESH_QUERY_PERIOD_SECONDS - 1);
  do_query = nr_agent_should_do_app_daemon_query(&app, now);
  tlib_pass_if_int_equal("app ok too soon", 0, do_query);

  app.state = NR_APP_OK;
  app.last_daemon_query = now - (NR_APP_REFRESH_QUERY_PERIOD_SECONDS + 1);
  do_query = nr_agent_should_do_app_daemon_query(&app, now);
  tlib_pass_if_int_equal("app ok do query", 1, do_query);

  app.state = NR_APP_INVALID;
  app.last_daemon_query = now - (NR_APP_REFRESH_QUERY_PERIOD_SECONDS + 1);
  do_query = nr_agent_should_do_app_daemon_query(&app, now);
  tlib_pass_if_int_equal("invalid app", 0, do_query);
}

static void test_agent_find_or_add_app(void) {
  test_app_state_t* p = (test_app_state_t*)tlib_getspecific();
  nrapp_t* app;
  nr_app_info_t info;
  nrapplist_t* applist = nr_applist_create();
  nrapptype_t original_state;
  char* system_host_name = nr_system_get_hostname();

  nr_memset(&info, 0, sizeof(info));
  info.version = nr_strdup("my_version");
  info.lang = nr_strdup("my_language");
  info.license = nr_strdup("1234500000000000000000000000000000006789");
  info.appname = nr_strdup("my_appname");
  info.settings = NULL;
  info.environment = nro_create_from_json("[\"my_environment\"]");
  info.labels = nro_create_from_json(TEST_LABELS_JSON);
  info.metadata = nro_create_from_json(TEST_METADATA_JSON);
  info.high_security = 555;
  info.redirect_collector = nr_strdup("collector.newrelic.com");
  info.security_policies_token = nr_strdup("");

  tlib_pass_if_int_equal("applist starts empty", 0, applist->num_apps);

  /*
   * Test : Bad Parameters
   */
  app = nr_agent_find_or_add_app(NULL, NULL, settings_callback_fn, 0);
  tlib_pass_if_null("zero params", app)
      tlib_pass_if_int_equal("zero params", 0, applist->num_apps);

  app = nr_agent_find_or_add_app(applist, NULL, settings_callback_fn, 0);
  tlib_pass_if_null("NULL info", app)
      tlib_pass_if_int_equal("NULL info", 0, applist->num_apps);

  app = nr_agent_find_or_add_app(NULL, &info, settings_callback_fn, 0);
  tlib_pass_if_null("NULL applist", app)
      tlib_pass_if_int_equal("NULL applist", 0, applist->num_apps);

  /*
   * Test : Application added, queried, but unknown and not returned
   */
  p->cmd_appinfo_succeed = false;
  p->cmd_appinfo_called = 0;
  app = nr_agent_find_or_add_app(applist, &info, NULL, 0);
  tlib_pass_if_null("new app", app);
  tlib_pass_if_int_equal("new app", 1, applist->num_apps);
  tlib_pass_if_int_equal("new app", 1, p->cmd_appinfo_called);
  app = applist->apps[0];
  tlib_pass_if_not_null("new app", app);
  if (0 != app) {
    tlib_pass_if_int_equal("new app", info.high_security,
                           app->info.high_security);
    tlib_pass_if_str_equal("new app", info.appname, app->info.appname);
    tlib_pass_if_str_equal("new app", info.license, app->info.license);
    tlib_pass_if_str_equal("new app", info.version, app->info.version);
    tlib_pass_if_str_equal("new app", info.lang, app->info.lang);
    tlib_pass_if_str_equal("new app", NR_EXPECTED_PRINTABLE_LICENSE,
                           app->plicense);
    tlib_pass_if_int_equal("new app", (int)NR_APP_UNKNOWN, (int)app->state);
    tlib_pass_if_null("new app", app->info.settings);
    test_obj_as_json("new app", app->info.environment, "[\"my_environment\"]");
    test_obj_as_json("new app", app->info.labels, TEST_LABELS_JSON);
    test_obj_as_json("new app", app->info.metadata, TEST_METADATA_JSON);
    tlib_pass_if_str_equal("new app", info.redirect_collector,
                           app->info.redirect_collector);
    tlib_pass_if_str_equal("new app", system_host_name, app->host_name);

    /* No unlock here because the app actually came in unlocked from the
     * applist. */
  }

  /*
   * Test : Same app, but no cmd appinfo, since it is too soon. Settings added.
   */
  p->cmd_appinfo_succeed = false;
  p->cmd_appinfo_called = 0;
  app = nr_agent_find_or_add_app(applist, &info, settings_callback_fn, 0);
  tlib_pass_if_null("find app no appinfo", app);
  tlib_pass_if_int_equal("find app no appinfo", 1, applist->num_apps);
  tlib_pass_if_int_equal("find app no appinfo", 0, p->cmd_appinfo_called);
  app = applist->apps[0];
  if (0 != app) {
    tlib_pass_if_int_equal("find app no appinfo", 1,
                           app->failed_daemon_query_count);
    test_obj_as_json("settings added from callback", app->info.settings,
                     "[\"my_settings\"]");

    /* No unlock here because the app actually came in unlocked from the
     * applist. */
  }

  /*
   * Test : No multiple appinfo calls on failure, despite timeout
   */

  original_state = nr_cmd_appinfo_tx_state;
  nr_cmd_appinfo_tx_state = NR_APP_INVALID;

  p->cmd_appinfo_succeed = true;
  p->cmd_appinfo_called = 0;
  p->last_daemon_query_reset = true;
  app = applist->apps[0];
  if (0 != app) {
    app->last_daemon_query = 0;
    app->failed_daemon_query_count = 0;
  }
  app = nr_agent_find_or_add_app(applist, &info, settings_callback_fn,
                                 100 * NR_TIME_DIVISOR_MS);
  tlib_pass_if_not_null("no multiple calls on invalid app", app);
  tlib_pass_if_int_equal("no multiple calls on invalid app",
                         p->cmd_appinfo_called, 1);

  nr_cmd_appinfo_tx_state = original_state;

  /*
   * Test : Timeout enforces multiple appinfo calls
   */
  nr_free(info.appname);
  info.appname = nr_strdup("appname_multiple_calls");
  p->cmd_appinfo_succeed = false;
  p->cmd_appinfo_called = 0;
  p->last_daemon_query_reset = true;
  app = nr_agent_find_or_add_app(applist, &info, settings_callback_fn,
                                 100 * NR_TIME_DIVISOR_MS);
  tlib_pass_if_null("fail after timeout", app);
  tlib_pass_if_true("fail after timeout", p->cmd_appinfo_called > 1,
                    "multiple appinfo calls expected, got %d",
                    p->cmd_appinfo_called);

  /*
   * Test : Command appinfo succeeds
   */
  p->cmd_appinfo_succeed = true;
  p->cmd_appinfo_called = 0;
  app = applist->apps[1];
  if (0 != app) {
    app->last_daemon_query = 0;
    app->failed_daemon_query_count = 1;
  }
  app = nr_agent_find_or_add_app(applist, &info, settings_callback_fn, 0);
  tlib_pass_if_not_null("app with appinfo", app);
  tlib_pass_if_int_equal("app with appinfo", 2, applist->num_apps);
  tlib_pass_if_int_equal("app with appinfo", 1, p->cmd_appinfo_called);
  if (0 != app) {
    tlib_pass_if_int_equal("app with appinfo", (int)NR_APP_OK, (int)app->state);
    tlib_pass_if_int_equal("app with appinfo", 0,
                           app->failed_daemon_query_count);
    nrt_mutex_unlock(&app->app_lock);
  }

  /*
   * Test : New app, but null labels
   */
  p->cmd_appinfo_succeed = false;
  p->cmd_appinfo_called = 0;
  nr_free(info.appname);
  info.appname = nr_strdup("appname_null_labels");
  nro_delete(info.labels);
  app = nr_agent_find_or_add_app(applist, &info, settings_callback_fn, 0);
  tlib_pass_if_null("new app NULL labels", app);
  tlib_pass_if_int_equal("new app NULL labels", 3, applist->num_apps);
  tlib_pass_if_int_equal("new app NULL labels", 1, p->cmd_appinfo_called);
  app = applist->apps[2];
  tlib_pass_if_not_null("new app NULL labels", app);
  if (0 != app) {
    test_obj_as_json("new app NULL labels", app->info.labels, "null");

    /* No unlock here because the app actually came in unlocked from the
     * applist. */
  }

  /*
   * Test : New app, but null metadata
   */
  p->cmd_appinfo_succeed = false;
  p->cmd_appinfo_called = 0;
  nr_free(info.appname);
  info.appname = nr_strdup("appname_null_metadata");
  nro_delete(info.metadata);
  app = nr_agent_find_or_add_app(applist, &info, settings_callback_fn, 0);
  tlib_pass_if_null("new app NULL metadata", app);
  tlib_pass_if_int_equal("new app NULL metadata", 4, applist->num_apps);
  tlib_pass_if_int_equal("new app NULL metadata", 1, p->cmd_appinfo_called);
  app = applist->apps[3];
  tlib_pass_if_not_null("new app NULL metadata", app);
  if (0 != app) {
    test_obj_as_json("new app NULL metadata", app->info.metadata, "null");

    /* No unlock here because the app actually came in unlocked from the
     * applist. */
  }

  /*
   * Test : New app, but empty metadata
   */
  p->cmd_appinfo_succeed = false;
  p->cmd_appinfo_called = 0;
  nr_free(info.appname);
  info.appname = nr_strdup("appname_empty_metadata");
  nro_delete(info.metadata);
  info.metadata = nro_create_from_json("{}");
  app = nr_agent_find_or_add_app(applist, &info, settings_callback_fn, 0);
  tlib_pass_if_null("new app empty metadata", app);
  tlib_pass_if_int_equal("new app empty metadata", 5, applist->num_apps);
  tlib_pass_if_int_equal("new app empty metadata", 1, p->cmd_appinfo_called);
  app = applist->apps[4];
  tlib_pass_if_not_null("new app empty metadata", app);
  if (0 != app) {
    test_obj_as_json("new app empty metadata", app->info.metadata, "{}");

    /* No unlock here because the app actually came in unlocked from the
     * applist. */
  }

  /*
   * Test : Unable to add application due to full applist.
   */
  p->cmd_appinfo_succeed = false;
  p->cmd_appinfo_called = 0;
  applist->num_apps = NR_APP_LIMIT;
  nr_free(info.appname);
  info.appname = nr_strdup("other_appname");
  app = nr_agent_find_or_add_app(applist, &info, settings_callback_fn, 0);
  tlib_pass_if_null("full applist", app);
  tlib_pass_if_int_equal("full applist", 0, p->cmd_appinfo_called);

  /*
   * Test : HSM and Language Agent Security Policy (LASP) are both set.
   * First try to add app when both HSM and LASP are set, expect
   * failure. Then turn off HSM and try again, expecting success.
   */
  p->cmd_appinfo_succeed = true;
  p->cmd_appinfo_called = 0;
  applist->num_apps = 5;
  nr_free(info.appname);
  info.appname = nr_strdup("appname_security");
  info.high_security = 1;
  nr_free(info.security_policies_token);
  info.security_policies_token = nr_strdup("any_token");
  app = nr_agent_find_or_add_app(applist, &info, settings_callback_fn, 0);
  tlib_pass_if_null("new app test HSM and LASP", app);
  tlib_pass_if_int_equal("new app test HSM and LASP", 0, p->cmd_appinfo_called);
  // Turn HSM off and try again, expecting a success
  info.high_security = 0;
  app = nr_agent_find_or_add_app(applist, &info, settings_callback_fn, 0);
  tlib_pass_if_not_null("new app test HSM and LASP", app);
  tlib_pass_if_int_equal("new app test HSM and LASP", 1, p->cmd_appinfo_called);
  tlib_pass_if_int_equal("new app test HSM and LASP", app->info.high_security,
                         0);
  tlib_pass_if_str_equal("new app test HSM and LASP",
                         app->info.security_policies_token, "any_token");
  tlib_pass_if_str_equal("new app test HSM and LASP", system_host_name,
                         app->host_name);

  nrt_mutex_unlock(&app->app_lock);

  nr_free(info.appname);
  nr_free(info.security_policies_token);
  nr_free(system_host_name);
  nr_app_info_destroy_fields(&info);
  nr_applist_destroy(&applist);
}

static void test_wait_info_init(nr_app_info_t* info, const char* appname) {
  nr_memset(info, 0, sizeof(*info));
  info->version = nr_strdup("my_version");
  info->lang = nr_strdup("my_language");
  info->license = nr_strdup(TEST_LICENSE);
  info->appname = nr_strdup(appname);
  info->environment = nro_create_from_json("[]");
  info->redirect_collector = nr_strdup("collector.newrelic.com");
  info->security_policies_token = nr_strdup("");
}

/*
 * Adds an unknown app to the list with the given backoff, without querying
 * the daemon.
 */
static void test_wait_add_app(nrapplist_t* applist,
                              const nr_app_info_t* info,
                              int failed_daemon_query_count,
                              time_t last_daemon_query) {
  nrapp_t* app = nr_app_find_or_add_app(applist, info);

  tlib_pass_if_not_null("app added", app);
  if (NULL == app) {
    return;
  }
  app->state = NR_APP_UNKNOWN;
  app->failed_daemon_query_count = failed_daemon_query_count;
  app->last_daemon_query = last_daemon_query;
  nrt_mutex_unlock(&app->app_lock);
}

/*
 * The app's state only changes through a daemon query, so the wait ends at
 * once when the backoff allows no query before the timeout.
 */
static void test_agent_find_or_add_app_no_query_before_timeout(void) {
  test_app_state_t* p = (test_app_state_t*)tlib_getspecific();
  test_app_state_t saved = *p;
  nrapplist_t* applist = nr_applist_create();
  nr_app_info_t info;
  nrapp_t* app;
  nrtime_t start;
  nrtime_t duration;
  const nrtime_t timeout = 1 * NR_TIME_DIVISOR;

  test_wait_info_init(&info, "appname_no_query_before_timeout");
  /*
   * Five failed queries put the next one
   * NR_APP_UNKNOWN_QUERY_BACKOFF_LIMIT_SECONDS (10) seconds after the last
   * one, well past the timeout even when the test crosses a second boundary.
   */
  test_wait_add_app(applist, &info, 5, time(0));

  p->cmd_appinfo_succeed = false;
  p->cmd_appinfo_called = 0;
  p->last_daemon_query_reset = false;
  p->fail_until_lock_taken = false;

  start = nr_get_time();
  app = nr_agent_find_or_add_app(applist, &info, NULL, timeout);
  duration = nr_time_duration(start, nr_get_time());

  tlib_pass_if_null("no query before timeout", app);
  tlib_pass_if_int_equal("no query before timeout", 0, p->cmd_appinfo_called);
  tlib_pass_if_true("no query before timeout: no wait", duration < timeout,
                    "duration=" NR_TIME_FMT " timeout=" NR_TIME_FMT, duration,
                    timeout);

  *p = saved;
  nr_app_info_destroy_fields(&info);
  nr_applist_destroy(&applist);
}

/*
 * When the backoff allows a query before the timeout, the agent waits for it
 * and returns the app the query connects.
 */
static void test_agent_find_or_add_app_query_before_timeout(void) {
  test_app_state_t* p = (test_app_state_t*)tlib_getspecific();
  test_app_state_t saved = *p;
  nrapplist_t* applist = nr_applist_create();
  nr_app_info_t info;
  nrapp_t* app;

  test_wait_info_init(&info, "appname_query_before_timeout");
  /*
   * One failed query a second ago: the next one is allowed
   * NR_APP_UNKNOWN_QUERY_BACKOFF_SECONDS (2) seconds after it, so within a
   * second.
   */
  test_wait_add_app(applist, &info, 1, time(0) - 1);

  p->cmd_appinfo_succeed = true;
  p->use_cmd_appinfo_state = true;
  p->cmd_appinfo_state = NR_APP_OK;
  p->cmd_appinfo_called = 0;
  p->last_daemon_query_reset = false;
  p->fail_until_lock_taken = false;

  app = nr_agent_find_or_add_app(applist, &info, NULL, 3 * NR_TIME_DIVISOR);

  tlib_pass_if_not_null("query before timeout", app);
  tlib_pass_if_int_equal("query before timeout", 1, p->cmd_appinfo_called);
  if (NULL != app) {
    tlib_pass_if_int_equal("query before timeout", (int)NR_APP_OK,
                           (int)app->state);
    nrt_mutex_unlock(&app->app_lock);
  }

  *p = saved;
  nr_app_info_destroy_fields(&info);
  nr_applist_destroy(&applist);
}

typedef struct _test_wait_lock_args_t {
  nrapplist_t* applist;
  const nr_app_info_t* info;
  test_app_state_t* state;
} test_wait_lock_args_t;

/*
 * Runs in a second thread. Looks the app up and locks it, as a transaction
 * start for the same app would, until it holds the lock after the waiting
 * thread's first daemon query.
 */
static void* test_wait_take_app_lock(void* arg) {
  test_wait_lock_args_t* args = (test_wait_lock_args_t*)arg;
  int i;

  for (i = 0; i < 6000; i++) {
    nrapp_t* app = nr_app_find_locked(args->applist, args->info);
    bool taken = false;

    if (NULL != app) {
      if (args->state->cmd_appinfo_called > 0) {
        args->state->lock_taken_during_wait = true;
        taken = true;
      }
      nrt_mutex_unlock(&app->app_lock);
    }

    if (taken) {
      break;
    }
    nr_msleep(1);
  }

  return NULL;
}

/*
 * The agent doesn't hold the app's lock while it sleeps between queries.
 * Queries fail until a second thread has taken the lock after the first
 * query, so the wait only gets the app if that happens during the wait.
 */
static void test_agent_find_or_add_app_unlocked_while_waiting(void) {
  test_app_state_t* p = (test_app_state_t*)tlib_getspecific();
  test_app_state_t saved = *p;
  nrapplist_t* applist = nr_applist_create();
  nr_app_info_t info;
  nrapp_t* app;
  nrthread_t thread;
  test_wait_lock_args_t args;

  test_wait_info_init(&info, "appname_unlocked_while_waiting");
  test_wait_add_app(applist, &info, 0, 0);

  /* Every poll sends a query. */
  p->last_daemon_query_reset = true;
  p->cmd_appinfo_succeed = true;
  p->use_cmd_appinfo_state = true;
  p->cmd_appinfo_state = NR_APP_OK;
  p->fail_until_lock_taken = true;
  p->lock_taken_during_wait = false;
  p->cmd_appinfo_called = 0;

  args.applist = applist;
  args.info = &info;
  args.state = p;
  tlib_pass_if_status_success(
      "unlocked while waiting: thread created",
      nrt_create(&thread, NULL, test_wait_take_app_lock, &args));
  app = nr_agent_find_or_add_app(applist, &info, NULL, 5 * NR_TIME_DIVISOR);
  nrt_join(thread, NULL);

  tlib_pass_if_not_null("unlocked while waiting", app);
  if (NULL != app) {
    nrt_mutex_unlock(&app->app_lock);
  }

  *p = saved;
  nr_app_info_destroy_fields(&info);
  nr_applist_destroy(&applist);
}

/*
 * The agent waits for an app to connect only once. After a wait that timed
 * out, a later call makes one attempt, whatever its timeout.
 */
static void test_agent_find_or_add_app_waits_once_after_timeout(void) {
  test_app_state_t* p = (test_app_state_t*)tlib_getspecific();
  test_app_state_t saved = *p;
  nrapplist_t* applist = nr_applist_create();
  nr_app_info_t info;
  nrapp_t* app;
  const nrtime_t timeout = 100 * NR_TIME_DIVISOR_MS;

  test_wait_info_init(&info, "appname_waits_once_after_timeout");
  test_wait_add_app(applist, &info, 0, 0);

  /* Every poll sends a query, and every query fails. */
  p->last_daemon_query_reset = true;
  p->cmd_appinfo_succeed = false;
  p->fail_until_lock_taken = false;
  p->cmd_appinfo_called = 0;

  app = nr_agent_find_or_add_app(applist, &info, NULL, timeout);
  tlib_pass_if_null("first call waits", app);
  tlib_pass_if_true("first call waits", p->cmd_appinfo_called > 1,
                    "multiple appinfo calls expected, got %d",
                    p->cmd_appinfo_called);
  tlib_pass_if_true("first call waits", applist->apps[0]->connect_wait_done,
                    "connect_wait_done=%d",
                    (int)applist->apps[0]->connect_wait_done);

  p->cmd_appinfo_called = 0;
  app = nr_agent_find_or_add_app(applist, &info, NULL, timeout);
  tlib_pass_if_null("second call makes one attempt", app);
  tlib_pass_if_int_equal("second call makes one attempt", 1,
                         p->cmd_appinfo_called);

  /* The app still connects when a later query succeeds. */
  p->cmd_appinfo_succeed = true;
  p->use_cmd_appinfo_state = true;
  p->cmd_appinfo_state = NR_APP_OK;
  p->cmd_appinfo_called = 0;
  app = nr_agent_find_or_add_app(applist, &info, NULL, timeout);
  tlib_pass_if_not_null("later call connects", app);
  tlib_pass_if_int_equal("later call connects", 1, p->cmd_appinfo_called);
  if (NULL != app) {
    tlib_pass_if_int_equal("later call connects", (int)NR_APP_OK,
                           (int)app->state);
    nrt_mutex_unlock(&app->app_lock);
  }

  *p = saved;
  nr_app_info_destroy_fields(&info);
  nr_applist_destroy(&applist);
}

/*
 * A call that found the app connected counts as the wait too: when the app
 * is unknown again later, such as after a daemon restart, a call makes one
 * attempt, whatever its timeout.
 */
static void test_agent_find_or_add_app_waits_once_after_connect(void) {
  test_app_state_t* p = (test_app_state_t*)tlib_getspecific();
  test_app_state_t saved = *p;
  nrapplist_t* applist = nr_applist_create();
  nr_app_info_t info;
  nrapp_t* app;
  const nrtime_t timeout = 100 * NR_TIME_DIVISOR_MS;

  test_wait_info_init(&info, "appname_waits_once_after_connect");
  test_wait_add_app(applist, &info, 0, 0);

  /* Every poll sends a query. */
  p->last_daemon_query_reset = true;
  p->cmd_appinfo_succeed = true;
  p->use_cmd_appinfo_state = true;
  p->cmd_appinfo_state = NR_APP_OK;
  p->fail_until_lock_taken = false;
  p->cmd_appinfo_called = 0;

  app = nr_agent_find_or_add_app(applist, &info, NULL, timeout);
  tlib_pass_if_not_null("first call connects", app);
  tlib_pass_if_int_equal("first call connects", 1, p->cmd_appinfo_called);
  if (NULL != app) {
    tlib_pass_if_true("first call connects", app->connect_wait_done,
                      "connect_wait_done=%d", (int)app->connect_wait_done);
    nrt_mutex_unlock(&app->app_lock);
  }

  /* The daemon no longer knows the app. */
  p->cmd_appinfo_state = NR_APP_UNKNOWN;
  p->cmd_appinfo_called = 0;
  app = nr_agent_find_or_add_app(applist, &info, NULL, timeout);
  tlib_pass_if_null("lost app makes one attempt", app);
  tlib_pass_if_int_equal("lost app makes one attempt", 1,
                         p->cmd_appinfo_called);

  *p = saved;
  nr_app_info_destroy_fields(&info);
  nr_applist_destroy(&applist);
}

static void test_verify_id(void) {
  nrapp_t* app;
  nrapplist_t* applist = nr_applist_create();
  nr_app_info_t info;

  nr_memset(&info, 0, sizeof(info));
  info.version = nr_strdup("my_version");
  info.lang = nr_strdup("my_language");
  info.license = nr_strdup("1234500000000000000000000000000000006789");
  info.appname = nr_strdup("my_appname");
  info.settings = NULL;
  info.environment = nro_create_from_json("[\"my_environment\"]");
  info.labels = nro_create_from_json(TEST_LABELS_JSON);
  info.metadata = nro_create_from_json(TEST_METADATA_JSON);
  info.high_security = 0;
  info.redirect_collector = nr_strdup("collector.newrelic.com");

  tlib_pass_if_int_equal("applist starts empty", 0, applist->num_apps);

  app = nr_app_verify_id(applist, TEST_AGENT_RUN_ID);
  tlib_pass_if_null("empty applist", app);

  /*
   * Add an app and connect it.
   */
  app = nr_agent_find_or_add_app(applist, &info, settings_callback_fn, 0);
  tlib_fail_if_null("new app", app);
  applist->apps[0]->state = NR_APP_OK;
  applist->apps[0]->agent_run_id = nr_strdup(TEST_AGENT_RUN_ID);
  nrt_mutex_unlock(&app->app_lock);

  app = nr_app_verify_id(applist, NULL);
  tlib_pass_if_null("zero agent run id", app);

  app = nr_app_verify_id(applist, "foo" TEST_AGENT_RUN_ID);
  tlib_pass_if_null("wrong run id", app);

  applist->apps[0]->state = NR_APP_UNKNOWN;
  app = nr_app_verify_id(applist, TEST_AGENT_RUN_ID);
  tlib_pass_if_null("app not ok", app);
  applist->apps[0]->state = NR_APP_OK;

  app = nr_app_verify_id(0, TEST_AGENT_RUN_ID);
  tlib_pass_if_null("null applist", app);

  app = nr_app_verify_id(applist, TEST_AGENT_RUN_ID);
  tlib_pass_if_not_null("verify daemon id success", app);
  if (app) {
    nrt_mutex_unlock(&app->app_lock);
  }

  /* Do it again to ensure no locking problems */
  app = nr_app_verify_id(applist, TEST_AGENT_RUN_ID);
  tlib_pass_if_not_null("verify daemon id success", app);
  if (app) {
    nrt_mutex_unlock(&app->app_lock);
  }

  nr_applist_destroy(&applist);
  nr_app_info_destroy_fields(&info);
}

// clang-format off

static void test_app_consider_appinfo_first_txn(void) {
  test_app_state_t* p = (test_app_state_t*)tlib_getspecific();
  nrapp_t app = {0};
  time_t now = time(0);
  
  // first transaction with uninitialized app should query appinfo
  app.state = NR_APP_UNKNOWN;
  app.failed_daemon_query_count = 0; // as set by create_new_app()
  app.last_daemon_query = 0; // as set by create_new_app()
  nr_memset(p, 0, sizeof(test_app_state_t));
  p->cmd_appinfo_succeed = false; // first appinfo query fails
  nr_app_consider_appinfo(&app, now);

  tlib_pass_if_true("first transaction with uninitialized app should query appinfo", 1 == p->cmd_appinfo_called,
    "Expected cmd_appinfo_called to be 1, but it was %d", p->cmd_appinfo_called);
  tlib_pass_if_true("first transaction with uninitialized app should query appinfo", now == app.last_daemon_query,
    "Expected last_daemon_query to be updated, but it was not");
  tlib_pass_if_true("first transaction with uninitialized app should query appinfo", 1 == app.failed_daemon_query_count,
    "Expected failed_daemon_query_count to be 1, but it was %d", app.failed_daemon_query_count);
}

static void test_app_consider_appinfo_backoff(void) {
  test_app_state_t* p = (test_app_state_t*)tlib_getspecific();
  nrapp_t app = {0};
  time_t now = time(0);

  for (int failed_daemon_query_count = 1; failed_daemon_query_count < 10; failed_daemon_query_count++) {
    for (int time_since_last_query = 0; time_since_last_query <= failed_daemon_query_count * NR_APP_UNKNOWN_QUERY_BACKOFF_SECONDS + 1; time_since_last_query++) {
      // Setup app state before each test case
      app.state = NR_APP_UNKNOWN;
      app.failed_daemon_query_count = failed_daemon_query_count;
      app.last_daemon_query = now - time_since_last_query;
      // Setup mock state
      nr_memset(p, 0, sizeof(test_app_state_t));
      p->cmd_appinfo_succeed = false;
      // Simulate appinfo consideration at the specified query time
      nr_app_consider_appinfo(&app, now);
      if (time_since_last_query >= failed_daemon_query_count * NR_APP_UNKNOWN_QUERY_BACKOFF_SECONDS ||
          time_since_last_query >= NR_APP_UNKNOWN_QUERY_BACKOFF_LIMIT_SECONDS) {
        tlib_pass_if_true("expected to query appinfo",
          1 == p->cmd_appinfo_called,
          "failed_daemon_query_count=%d, now=%ld, last_query=%ld, expected cmd_appinfo_called to be 1, but it was %d", 
          failed_daemon_query_count, now, now - time_since_last_query, p->cmd_appinfo_called);
        tlib_pass_if_true("expected to query appinfo",
          now == app.last_daemon_query,
          "failed_daemon_query_count=%d, now=%ld, last_query=%ld, expected last_daemon_query to be %ld, but it was %ld", 
          failed_daemon_query_count, now, now - time_since_last_query, now, app.last_daemon_query);
        tlib_pass_if_true("expected to query appinfo",
          failed_daemon_query_count + 1 == app.failed_daemon_query_count,
          "failed_daemon_query_count=%d, now=%ld, last_query=%ld, expected failed_daemon_query_count to be %d, but it was %d", 
          failed_daemon_query_count, now, now - time_since_last_query, failed_daemon_query_count + 1, app.failed_daemon_query_count);
      } else {
        tlib_pass_if_true("expected NOT to query appinfo",
          0 == p->cmd_appinfo_called,
          "failed_daemon_query_count=%d, now=%ld, last_query=%ld, expected cmd_appinfo_called to be 0, but it was %d", 
          failed_daemon_query_count, now, now - time_since_last_query, p->cmd_appinfo_called);
        tlib_pass_if_true("expected NOT to query appinfo",
          now - time_since_last_query == app.last_daemon_query,
          "failed_daemon_query_count=%d, now=%ld, last_query=%ld, expected last_daemon_query to be %ld, but it was %ld", 
          failed_daemon_query_count, now, now - time_since_last_query, now - time_since_last_query, app.last_daemon_query);
        tlib_pass_if_true("expected NOT to query appinfo",
          failed_daemon_query_count == app.failed_daemon_query_count,
          "failed_daemon_query_count=%d, now=%ld, last_query=%ld, expected failed_daemon_query_count to be %d, but it was %d", 
          failed_daemon_query_count, now, now - time_since_last_query, failed_daemon_query_count, app.failed_daemon_query_count);
      }
    }
  }
}

static void test_app_consider_appinfo_refresh(void) {
  test_app_state_t* p = (test_app_state_t*)tlib_getspecific();
  nrapp_t app = {0};
  time_t last_daemon_query = time(0);
  struct test_case {
    const char* description;
    time_t elapsed_time;
    int cmd_appinfo_called;
  } test_cases[] = {
    {"too soon should not query appinfo", NR_APP_REFRESH_QUERY_PERIOD_SECONDS - 1, 0},
    {"right on time should query appinfo", NR_APP_REFRESH_QUERY_PERIOD_SECONDS, 1},
    {"enough time should query appinfo", NR_APP_REFRESH_QUERY_PERIOD_SECONDS + 1, 1}
  };

  for (size_t i = 0; i < sizeof(test_cases) / sizeof(test_cases[0]); i++) {
    struct test_case* tc = &test_cases[i];
    time_t query_time = last_daemon_query + tc->elapsed_time;

    // Set app state before each test case
    app.state = NR_APP_OK;
    app.last_daemon_query = last_daemon_query;

    // Simulate appinfo consideration at the specified query time
    nr_memset(p, 0, sizeof(test_app_state_t));
    p->cmd_appinfo_succeed = true;
    nr_app_consider_appinfo(&app, query_time);

    tlib_pass_if_int_equal(tc->description, tc->cmd_appinfo_called, p->cmd_appinfo_called);
    if (tc->cmd_appinfo_called) {
      tlib_pass_if_true(tc->description, query_time == app.last_daemon_query,
        "Expected last_daemon_query to be updated, but it was not");
    } else {
      tlib_pass_if_true(tc->description, last_daemon_query == app.last_daemon_query,
        "Expected last_daemon_query to remain unchanged, but it was updated");
    }
  }
}

// clang-format on

static void test_app_consider_appinfo(void) {
  nrapp_t app;
  time_t now = time(0);
  // null checks
  tlib_pass_if_false("nr_app_consider_appinfo: null check",
                     nr_app_consider_appinfo(NULL, time(0)),
                     "Expected false, got true");

  app.state = NR_APP_OK;
  app.failed_daemon_query_count = 0;
  app.last_daemon_query = (int)now - 1;
  tlib_pass_if_false("nr_app_consider_appinfo: one second ago",
                     nr_app_consider_appinfo(&app, now),
                     "Expected false, got true");

  app.state = NR_APP_OK;
  app.failed_daemon_query_count = 0;
  app.last_daemon_query = (int)now - 60;
  tlib_pass_if_true("nr_app_consider_appinfo: one minute ago",
                    nr_app_consider_appinfo(&app, now),
                    "Expected true, got false");

  tlib_pass_if_equal("nr_app_consider_appinfo: state", NR_APP_OK, app.state,
                     nrapptype_t, "%d");

  tlib_pass_if_int_equal("nr_app_consider_appinfo: failed_daemon_query_count",
                         app.failed_daemon_query_count, 0);

  // If the real time clock (RTC) was adjusted by hand
  // and the time's far enough in the future, appinfo updates
  app.state = NR_APP_OK;
  app.last_daemon_query = (int)now + 60;
  app.failed_daemon_query_count = 0;
  tlib_pass_if_true("nr_app_consider_appinfo: one minute in to the future",
                    nr_app_consider_appinfo(&app, now),
                    "Expected true, got false");

  tlib_pass_if_equal("nr_app_consider_appinfo: state", NR_APP_OK, app.state,
                     nrapptype_t, "%d");

  tlib_pass_if_int_equal("nr_app_consider_appinfo: failed_daemon_query_count",
                         app.failed_daemon_query_count, 0);

  tlib_pass_if_true("nr_app_consider_appinfo: last_daemon_query",
                    app.last_daemon_query < (int)now + 60,
                    "Expected updated last_daemon_query");

  // If the real time clock (RTC) was adjusted by hand
  // and the time's NOT far enough in the future, appinfo does not update
  app.state = NR_APP_OK;
  app.last_daemon_query = (int)now + NR_APP_REFRESH_QUERY_PERIOD_SECONDS - 1;
  app.failed_daemon_query_count = 0;
  tlib_pass_if_false("nr_app_consider_appinfo: one minute in to the future",
                     nr_app_consider_appinfo(&app, now),
                     "Expected true, got false");

  tlib_pass_if_equal("nr_app_consider_appinfo: state", NR_APP_OK, app.state,
                     nrapptype_t, "%d");

  tlib_pass_if_int_equal("nr_app_consider_appinfo: failed_daemon_query_count",
                         app.failed_daemon_query_count, 0);
}

static void test_app_consider_appinfo_failure(void) {
  nrapp_t app;
  time_t now = time(0);
  nrapptype_t original_state;

  // grab the original return value of the mocked nr_cmd_appinfo
  original_state = nr_cmd_appinfo_tx_state;

  // mock the status we want nr_cmd_appinfo to return
  nr_cmd_appinfo_tx_state = NR_APP_UNKNOWN;

  // tests that failed_daemon_query_count is set on a failure
  app.state = NR_APP_OK;
  app.last_daemon_query = (int)now - 60;
  app.failed_daemon_query_count = 0;

  tlib_pass_if_true("nr_app_consider_appinfo: one minute ago",
                    nr_app_consider_appinfo(&app, now),
                    "Expected true, got false");

  tlib_pass_if_equal("nr_app_consider_appinfo: state", NR_APP_UNKNOWN,
                     app.state, nrapptype_t, "%d");

  tlib_pass_if_int_equal("nr_app_consider_appinfo: failed_daemon_query_count ",
                         app.failed_daemon_query_count, 1);

  // tests that failed_daemon_query_count is _incremented_ on a failure
  app.state = NR_APP_OK;
  app.last_daemon_query = (int)now - 60;
  app.failed_daemon_query_count = 1;
  tlib_pass_if_true("nr_app_consider_appinfo: one minute ago",
                    nr_app_consider_appinfo(&app, now),
                    "Expected true, got false");

  tlib_pass_if_equal("nr_app_consider_appinfo: state", NR_APP_UNKNOWN,
                     app.state, nrapptype_t, "%d");

  tlib_pass_if_int_equal("nr_app_consider_appinfo: failed_daemon_query_count ",
                         app.failed_daemon_query_count, 2);

  // restore the original return value of the mocked nr_cmd_appinfo
  nr_cmd_appinfo_tx_state = original_state;
}

static void test_get_primary_app_name(void) {
  char* result;

  /*
   * Test : Bad parameters.
   */
  tlib_pass_if_null("NULL appname", nr_app_get_primary_app_name(NULL));
  tlib_pass_if_null("empty appname", nr_app_get_primary_app_name(""));

  /*
   * Test : No rollup.
   */
  result = nr_app_get_primary_app_name("App Name");
  tlib_pass_if_str_equal("no rollup", "App Name", result);
  nr_free(result);

  /*
   * Test : Rollup.
   */
  result = nr_app_get_primary_app_name("App Name;Foo;Bar");
  tlib_pass_if_str_equal("rollup", "App Name", result);
  nr_free(result);
}

static void test_app_entity_type_get(void) {
  nrapp_t app;

  /*
   * Test : Bad parameters.
   */
  tlib_pass_if_null("NULL app", nr_app_get_entity_type(NULL));

  /*
   * Test : Constant string "SERVICE" returned
   */
  tlib_pass_if_str_equal("static entity type", "SERVICE",
                         nr_app_get_entity_type(&app));
}

static void test_app_entity_name_get(void) {
  nrapp_t app;

  /*
   * Test : Bad parameters.
   */
  tlib_pass_if_null("NULL app", nr_app_get_entity_name(NULL));

  /*
   * Test : Entity name (primary app name) returned.
   *
   * Correct initialization of entity_name is tested in
   * test_find_or_add_app.
   */
  app.entity_name = "A";
  tlib_pass_if_str_equal("entity name", "A", nr_app_get_entity_name(&app));
}

static void test_app_host_name_get(void) {
  nrapp_t app;

  /*
   * Test : Bad parameters.
   */
  tlib_pass_if_null("NULL app", nr_app_get_host_name(NULL));

  /*
   * Test : Host name returned
   *
   * Correct initialization of host_name is tested in
   * test_find_or_add_app.
   */
  app.host_name = "host.com";
  tlib_pass_if_str_equal("entity name", "host.com", nr_app_get_host_name(&app));
}

static void test_app_entity_guid_get(void) {
  nrapp_t app;

  /*
   * Test : Bad parameters.
   */
  tlib_pass_if_null("NULL app", nr_app_get_entity_guid(NULL));

  /*
   * Test : Entity guid returned
   *
   * Correct initialization of the entity guid is tested in
   * test_cmd_appinfo.c/test_process_connected_app.
   */
  app.entity_guid = "00112233445566778899aa";
  tlib_pass_if_str_equal("entity name", "00112233445566778899aa",
                         nr_app_get_entity_guid(&app));
}

static void test_get_or_create_thread_harvest(void) {
  nrapp_t app = {0};
  nrapp_t empty = {0};
  nr_app_harvest_stats_t* h1;
  nr_app_harvest_stats_t* h2;

  nrt_mutex_init(&app.app_lock, 0);
  app.harvest_map
      = nr_hashmap_create((nr_hashmap_dtor_func_t)nr_app_harvest_stats_dtor);
  nr_app_update_harvest_config(&app, 1000 * NR_TIME_DIVISOR,
                               60 * NR_TIME_DIVISOR, 10);

  /* NULL app returns NULL. */
  tlib_pass_if_null("NULL app", nr_app_get_or_create_thread_harvest(NULL, 1));

  /* NULL harvest_map returns NULL. */
  tlib_pass_if_null("NULL harvest_map",
                    nr_app_get_or_create_thread_harvest(&empty, 1));

  /* First call for key 1 creates an entry. */
  h1 = nr_app_get_or_create_thread_harvest(&app, 1);
  tlib_pass_if_not_null("first call returns non-NULL", h1);

  /* Stats start zeroed and next_harvest set (non-zero means init ran). */
  tlib_pass_if_true("next_harvest initialised", h1->next_harvest > 0,
                    "next_harvest=%" PRIu64, h1->next_harvest);

  /* Stats counters start zeroed. */
  tlib_pass_if_uint64_t_equal("transactions_seen zeroed", 0,
                              h1->transactions_seen);
  tlib_pass_if_uint64_t_equal("transactions_sampled zeroed", 0,
                              h1->transactions_sampled);

  /* Second call for key 1 returns the same pointer. */
  h2 = nr_app_get_or_create_thread_harvest(&app, 1);
  tlib_pass_if_true("same pointer on second call", h1 == h2,
                    "h1=%p h2=%p", (void*)h1, (void*)h2);

  /* Different key returns a different pointer. */
  h2 = nr_app_get_or_create_thread_harvest(&app, 2);
  tlib_pass_if_not_null("key 2 non-NULL", h2);
  tlib_pass_if_true("different pointer for different key", h1 != h2,
                    "h1=%p h2=%p", (void*)h1, (void*)h2);

  nr_hashmap_destroy(&app.harvest_map);
  nrt_mutex_destroy(&app.app_lock);
}

static void test_sync_harvest_config(void) {
  nrapp_t app = {0};
  nr_app_harvest_stats_t* h1;
  nr_app_harvest_stats_t* h2;

  nrt_mutex_init(&app.app_lock, 0);
  app.harvest_map
      = nr_hashmap_create((nr_hashmap_dtor_func_t)nr_app_harvest_stats_dtor);

  /* Initial config: connect_timestamp=100, frequency=60, target=10. */
  nr_app_update_harvest_config(&app, 100, 60, 10);

  /* Create two per-thread entries and advance their stats. */
  h1 = nr_app_get_or_create_thread_harvest(&app, 1);
  h2 = nr_app_get_or_create_thread_harvest(&app, 2);
  h1->transactions_seen = 5;
  h2->transactions_seen = 7;

  /* NULL app does not crash. */
  nr_app_update_harvest_config(NULL, 100, 60, 10);

  /* Same config — stats should be preserved. */
  nr_app_update_harvest_config(&app, 100, 60, 10);
  tlib_pass_if_uint64_t_equal("key 1 stats preserved after no-change update", 5,
                              h1->transactions_seen);
  tlib_pass_if_uint64_t_equal("key 2 stats preserved after no-change update", 7,
                              h2->transactions_seen);

  /* New connect_timestamp — stats should be reset. */
  nr_app_update_harvest_config(&app, 200, 60, 10);
  tlib_pass_if_uint64_t_equal("key 1 stats reset after connect_timestamp change",
                              0, h1->transactions_seen);
  tlib_pass_if_uint64_t_equal("key 2 stats reset after connect_timestamp change",
                              0, h2->transactions_seen);

  /* Advance counters and zero next_harvest to verify both are reset on the
   * next config change. */
  h1->transactions_seen = 3;
  h2->transactions_seen = 8;
  h1->next_harvest = 0;
  h2->next_harvest = 0;

  /* Frequency-only change — stats reset and next_harvest recalculated. */
  nr_app_update_harvest_config(&app, 200, 30, 10);
  tlib_pass_if_uint64_t_equal("key 1 stats reset after frequency change", 0,
                              h1->transactions_seen);
  tlib_pass_if_uint64_t_equal("key 2 stats reset after frequency change", 0,
                              h2->transactions_seen);
  tlib_pass_if_true("key 1 next_harvest recalculated after frequency change",
                    h1->next_harvest > 0,
                    "next_harvest=%" PRIu64, h1->next_harvest);
  tlib_pass_if_true("key 2 next_harvest recalculated after frequency change",
                    h2->next_harvest > 0,
                    "next_harvest=%" PRIu64, h2->next_harvest);

  nr_hashmap_destroy(&app.harvest_map);
  nrt_mutex_destroy(&app.app_lock);
}

static void test_get_or_create_thread_rnd(void) {
  nrapp_t app = {0};
  nr_random_t* r1;
  nr_random_t* r2;

  /* NULL app returns NULL. */
  tlib_pass_if_null("NULL app", nr_app_get_or_create_thread_rnd(NULL, 1));

  /* NULL rnd_map returns NULL. */
  tlib_pass_if_null("NULL rnd_map",
                    nr_app_get_or_create_thread_rnd(&app, 1));

  app.rnd_map = nr_hashmap_create((nr_hashmap_dtor_func_t)nr_app_rnd_dtor);

  /* First call for key 1 creates a seeded entry. */
  r1 = nr_app_get_or_create_thread_rnd(&app, 1);
  tlib_pass_if_not_null("first call returns non-NULL", r1);

  /*
   * The "< 1000" pulls little weight -- nr_random_range() is range-bounded for
   * any seed, so it's near-tautological (would only trip if the range contract
   * regressed). The real check here is that calling the RNG on the returned
   * generator does not crash. Seeding is verified in test_random.c:test_range.
   */
  tlib_pass_if_true("rnd is usable (RNG call does not crash)",
                    nr_random_range(r1, 1000) < 1000,
                    "rnd=%p", (void*)r1);

  /* Second call for key 1 returns the same pointer (no re-seed). */
  r2 = nr_app_get_or_create_thread_rnd(&app, 1);
  tlib_pass_if_true("same pointer on second call", r1 == r2,
                    "r1=%p r2=%p", (void*)r1, (void*)r2);

  /* Different key returns a different pointer. */
  r2 = nr_app_get_or_create_thread_rnd(&app, 2);
  tlib_pass_if_not_null("key 2 non-NULL", r2);
  tlib_pass_if_true("different pointer for different key", r1 != r2,
                    "r1=%p r2=%p", (void*)r1, (void*)r2);

  nr_hashmap_destroy(&app.rnd_map);
}

static void test_get_or_create_thread_composer_entry(void) {
  nrapp_t app = {0};
  nr_composer_thread_entry_t* e1;
  nr_composer_thread_entry_t* e2;
  nr_composer_thread_entry_t* e_same_key;

  tlib_pass_if_null("NULL app",
                    nr_app_get_or_create_thread_composer_entry(NULL, 1));

  app.composer_map = NULL;
  tlib_pass_if_null("NULL composer_map",
                    nr_app_get_or_create_thread_composer_entry(&app, 1));

  app.composer_map
      = nr_hashmap_create((nr_hashmap_dtor_func_t)nr_app_composer_entry_dtor);

  e1 = nr_app_get_or_create_thread_composer_entry(&app, 1);
  tlib_pass_if_not_null("entry created", e1);
  tlib_pass_if_int_equal("starts UNSET", NR_COMPOSER_API_STATUS_UNSET,
                         e1->status);
  tlib_pass_if_null("starts with no packages", e1->packages);
  tlib_pass_if_uint64_t_equal("starts at epoch 0", 0, e1->epoch);
  tlib_pass_if_uint64_t_equal("starts at last_sent_epoch 0", 0,
                              e1->last_sent_epoch);

  e1->status = NR_COMPOSER_API_STATUS_PACKAGES_COLLECTED;
  e1->epoch = 7;
  e_same_key = nr_app_get_or_create_thread_composer_entry(&app, 1);
  tlib_pass_if_true("same pointer for same key", e1 == e_same_key,
                    "e1=%p e_same_key=%p", (void*)e1, (void*)e_same_key);
  tlib_pass_if_int_equal("mutation preserved",
                         NR_COMPOSER_API_STATUS_PACKAGES_COLLECTED,
                         e_same_key->status);
  tlib_pass_if_uint64_t_equal("epoch preserved", 7, e_same_key->epoch);

  e2 = nr_app_get_or_create_thread_composer_entry(&app, 2);
  tlib_pass_if_not_null("different key, different entry", e2);
  tlib_pass_if_true("different pointer for different key", e1 != e2,
                    "e1=%p e2=%p", (void*)e1, (void*)e2);
  tlib_pass_if_int_equal("independent, still UNSET",
                         NR_COMPOSER_API_STATUS_UNSET, e2->status);

  nr_hashmap_destroy(&app.composer_map);
}

static void test_app_tid_maps_evict(void) {
  nrapp_t app = {0};
  nr_composer_thread_entry_t* entry;

  nrt_mutex_init(&app.app_lock, 0);
  app.harvest_map
      = nr_hashmap_create((nr_hashmap_dtor_func_t)nr_app_harvest_stats_dtor);
  app.rnd_map = nr_hashmap_create((nr_hashmap_dtor_func_t)nr_app_rnd_dtor);
  app.composer_map
      = nr_hashmap_create((nr_hashmap_dtor_func_t)nr_app_composer_entry_dtor);
  app.tid_owner_map = nr_hashmap_create(NULL);

  nr_app_get_or_create_thread_rnd(&app, 1);
  entry = nr_app_get_or_create_thread_composer_entry(&app, 1);
  entry->packages = nr_php_packages_create();
  nr_app_get_or_create_thread_harvest(&app, 1);
  tlib_pass_if_not_null("owner recorded",
                        nr_hashmap_index_get(app.tid_owner_map, 1));

  nr_app_tid_maps_evict(NULL, 1); /* must not crash */

  nr_app_tid_maps_evict(&app, 1);
  tlib_pass_if_null("rnd evicted", nr_hashmap_index_get(app.rnd_map, 1));
  tlib_pass_if_null("composer entry evicted (and its packages destroyed)",
                    nr_hashmap_index_get(app.composer_map, 1));
  tlib_pass_if_null("harvest evicted",
                    nr_hashmap_index_get(app.harvest_map, 1));
  tlib_pass_if_null("owner record evicted",
                    nr_hashmap_index_get(app.tid_owner_map, 1));

  nr_hashmap_destroy(&app.harvest_map);
  nr_hashmap_destroy(&app.rnd_map);
  nr_hashmap_destroy(&app.composer_map);
  nr_hashmap_destroy(&app.tid_owner_map);
  nrt_mutex_destroy(&app.app_lock);
}

static void test_app_tid_maps_destroy(void) {
  nrapp_t app = {0};

  app.harvest_map
      = nr_hashmap_create((nr_hashmap_dtor_func_t)nr_app_harvest_stats_dtor);
  app.rnd_map = nr_hashmap_create((nr_hashmap_dtor_func_t)nr_app_rnd_dtor);
  app.composer_map
      = nr_hashmap_create((nr_hashmap_dtor_func_t)nr_app_composer_entry_dtor);
  app.tid_owner_map = nr_hashmap_create(NULL);

  nr_app_tid_maps_destroy(NULL); /* must not crash */

  nr_app_tid_maps_destroy(&app);
  tlib_pass_if_null("harvest_map nulled", app.harvest_map);
  tlib_pass_if_null("rnd_map nulled", app.rnd_map);
  tlib_pass_if_null("composer_map nulled", app.composer_map);
  tlib_pass_if_null("tid_owner_map nulled", app.tid_owner_map);
}

static void test_composer_entry_cross_app_isolation(void) {
  nrapp_t app_a = {0};
  nrapp_t app_b = {0};
  nr_composer_thread_entry_t* entry_a;
  nr_composer_thread_entry_t* entry_b;

  /*
   * Simulates FrankenPHP worker mode: one OS process, per-app thread pools,
   * so the SAME tid can legitimately show up under two different nrapp_t
   * instances. This is the bug the per-(app,thread) map closes relative to
   * the old process-global design: writes to one app's entry must never
   * leak into another app's entry for the identical tid.
   */
  app_a.composer_map
      = nr_hashmap_create((nr_hashmap_dtor_func_t)nr_app_composer_entry_dtor);
  app_b.composer_map
      = nr_hashmap_create((nr_hashmap_dtor_func_t)nr_app_composer_entry_dtor);

  entry_a = nr_app_get_or_create_thread_composer_entry(&app_a, 42);
  entry_b = nr_app_get_or_create_thread_composer_entry(&app_b, 42);

  entry_a->status = NR_COMPOSER_API_STATUS_PACKAGES_COLLECTED;
  entry_a->epoch = 1;

  tlib_pass_if_int_equal("app_b's entry for same tid unaffected",
                         NR_COMPOSER_API_STATUS_UNSET, entry_b->status);
  tlib_pass_if_uint64_t_equal("app_b's epoch unaffected", 0, entry_b->epoch);

  nr_hashmap_destroy(&app_a.composer_map);
  nr_hashmap_destroy(&app_b.composer_map);
}

static void test_composer_entry_same_app_multi_thread_isolation(void) {
  nrapp_t app = {0};
  nr_composer_thread_entry_t* entry_1;
  nr_composer_thread_entry_t* entry_2;

  app.composer_map
      = nr_hashmap_create((nr_hashmap_dtor_func_t)nr_app_composer_entry_dtor);

  entry_1 = nr_app_get_or_create_thread_composer_entry(&app, 1);
  entry_2 = nr_app_get_or_create_thread_composer_entry(&app, 2);

  entry_1->status = NR_COMPOSER_API_STATUS_PACKAGES_COLLECTED;
  entry_1->epoch = 3;

  tlib_pass_if_int_equal("thread 2 unaffected by thread 1's completion",
                         NR_COMPOSER_API_STATUS_UNSET, entry_2->status);
  tlib_pass_if_uint64_t_equal("thread 2 epoch unaffected", 0, entry_2->epoch);

  nr_hashmap_destroy(&app.composer_map);
}

/*
 * The tid owner map tests. Each per-thread map is keyed by tid, and a tid can
 * be reused by a new thread after the old one exited without its GSHUTDOWN
 * eviction. The owner map records which thread incarnation created a tid's
 * entries, so a new thread on a reused tid starts from fresh entries.
 */

/*
 * An owner value no live thread can have: incarnations are assigned from 1
 * upwards, one per thread.
 */
#define TEST_STALE_OWNER ((void*)UINTPTR_MAX)

static void test_tid_maps_create(nrapp_t* app) {
  app->harvest_map
      = nr_hashmap_create((nr_hashmap_dtor_func_t)nr_app_harvest_stats_dtor);
  app->rnd_map = nr_hashmap_create((nr_hashmap_dtor_func_t)nr_app_rnd_dtor);
  app->composer_map
      = nr_hashmap_create((nr_hashmap_dtor_func_t)nr_app_composer_entry_dtor);
  app->tid_owner_map = nr_hashmap_create(NULL);
}

static void test_tid_maps_free(nrapp_t* app) {
  nr_hashmap_destroy(&app->harvest_map);
  nr_hashmap_destroy(&app->rnd_map);
  nr_hashmap_destroy(&app->composer_map);
  nr_hashmap_destroy(&app->tid_owner_map);
}

static void test_tid_owner_same_thread(void) {
  nrapp_t app = {0};
  nr_composer_thread_entry_t* e1;
  nr_composer_thread_entry_t* e2;
  void* owner;

  test_tid_maps_create(&app);

  e1 = nr_app_get_or_create_thread_composer_entry(&app, 1);
  owner = nr_hashmap_index_get(app.tid_owner_map, 1);
  tlib_pass_if_not_null("first getter call records an owner", owner);

  e1->epoch = 7;
  nr_app_get_or_create_thread_rnd(&app, 1);
  nr_app_get_or_create_thread_harvest(&app, 1);
  e2 = nr_app_get_or_create_thread_composer_entry(&app, 1);
  tlib_pass_if_true("same thread keeps its entry", e1 == e2, "e1=%p e2=%p",
                    (void*)e1, (void*)e2);
  tlib_pass_if_uint64_t_equal("same thread's state preserved", 7, e2->epoch);
  tlib_pass_if_true("owner unchanged",
                    owner == nr_hashmap_index_get(app.tid_owner_map, 1),
                    "owner=%p", owner);

  test_tid_maps_free(&app);
}

static void test_tid_owner_stale_evicts(void) {
  nrapp_t app = {0};
  nr_composer_thread_entry_t* entry;
  nr_app_harvest_stats_t* ah;
  void* owner;

  /*
   * Entries left under tid 1 by a thread that exited without its GSHUTDOWN
   * eviction. They are created with no owner map so that no owner is
   * recorded, and the owner is then set to one that isn't this thread.
   */
  test_tid_maps_create(&app);
  nr_hashmap_destroy(&app.tid_owner_map);
  entry = nr_app_get_or_create_thread_composer_entry(&app, 1);
  entry->epoch = 7;
  ah = nr_app_get_or_create_thread_harvest(&app, 1);
  ah->transactions_seen = 5;
  nr_app_get_or_create_thread_rnd(&app, 1);
  app.tid_owner_map = nr_hashmap_create(NULL);
  nr_hashmap_index_update(app.tid_owner_map, 1, TEST_STALE_OWNER);

  /* This thread's first access under tid 1 is through the rnd getter. */
  tlib_pass_if_not_null("rnd returned",
                        nr_app_get_or_create_thread_rnd(&app, 1));

  tlib_pass_if_null("stale composer entry evicted",
                    nr_hashmap_index_get(app.composer_map, 1));
  tlib_pass_if_null("stale harvest entry evicted",
                    nr_hashmap_index_get(app.harvest_map, 1));
  owner = nr_hashmap_index_get(app.tid_owner_map, 1);
  tlib_pass_if_true("owner record replaced",
                    NULL != owner && TEST_STALE_OWNER != owner, "owner=%p",
                    owner);

  entry = nr_app_get_or_create_thread_composer_entry(&app, 1);
  tlib_pass_if_uint64_t_equal("fresh composer entry", 0, entry->epoch);
  ah = nr_app_get_or_create_thread_harvest(&app, 1);
  tlib_pass_if_uint64_t_equal("fresh harvest entry", 0, ah->transactions_seen);

  test_tid_maps_free(&app);
}

static void test_tid_owner_missing_record_keeps_entry(void) {
  nrapp_t app = {0};
  nr_random_t* rnd;

  /*
   * An entry put in the map directly, with no owner record, as some tests do.
   * No getter has seen this tid, so the entry is kept.
   */
  test_tid_maps_create(&app);
  rnd = nr_random_create();
  nr_hashmap_index_set(app.rnd_map, 1, rnd);

  tlib_pass_if_true("entry without an owner record is kept",
                    rnd == nr_app_get_or_create_thread_rnd(&app, 1), "rnd=%p",
                    (void*)rnd);
  tlib_pass_if_not_null("owner recorded",
                        nr_hashmap_index_get(app.tid_owner_map, 1));

  test_tid_maps_free(&app);
}

typedef struct _test_tid_owner_thread_args_t {
  nrapp_t* app;
  uint64_t key;
  nr_composer_thread_entry_t* entry;
} test_tid_owner_thread_args_t;

static void* test_tid_owner_first_thread(void* arg) {
  test_tid_owner_thread_args_t* args = (test_tid_owner_thread_args_t*)arg;
  nr_app_harvest_stats_t* ah;

  args->entry
      = nr_app_get_or_create_thread_composer_entry(args->app, args->key);
  if (args->entry) {
    args->entry->epoch = 7;
  }
  nr_app_get_or_create_thread_rnd(args->app, args->key);
  ah = nr_app_get_or_create_thread_harvest(args->app, args->key);
  if (ah) {
    ah->transactions_seen = 5;
  }

  /* Exits without evicting, as if GSHUTDOWN never ran. */
  return NULL;
}

static void* test_tid_owner_second_thread(void* arg) {
  test_tid_owner_thread_args_t* args = (test_tid_owner_thread_args_t*)arg;

  args->entry
      = nr_app_get_or_create_thread_composer_entry(args->app, args->key);
  return NULL;
}

static void test_tid_owner_reused_tid_new_thread(void) {
  nrapp_t app = {0};
  test_tid_owner_thread_args_t args = {.app = &app, .key = 77, .entry = NULL};
  nrthread_t thread;
  void* first_owner;
  void* second_owner;

  /*
   * Two real threads in turn use the same key, which is how a reused tid
   * looks to the maps. The second thread is new, so its incarnation must be
   * new too.
   */
  test_tid_maps_create(&app);

  tlib_pass_if_status_success(
      "first thread created",
      nrt_create(&thread, NULL, test_tid_owner_first_thread, &args));
  nrt_join(thread, NULL);
  first_owner = nr_hashmap_index_get(app.tid_owner_map, 77);
  tlib_pass_if_not_null("first thread recorded an owner", first_owner);

  args.entry = NULL;
  tlib_pass_if_status_success(
      "second thread created",
      nrt_create(&thread, NULL, test_tid_owner_second_thread, &args));
  nrt_join(thread, NULL);
  second_owner = nr_hashmap_index_get(app.tid_owner_map, 77);

  tlib_pass_if_true("new thread has a different incarnation",
                    NULL != second_owner && first_owner != second_owner,
                    "first_owner=%p second_owner=%p", first_owner,
                    second_owner);
  tlib_pass_if_not_null("new thread got an entry", args.entry);
  if (args.entry) {
    tlib_pass_if_uint64_t_equal("new thread does not inherit composer state", 0,
                                args.entry->epoch);
  }
  tlib_pass_if_null("dead thread's harvest entry evicted",
                    nr_hashmap_index_get(app.harvest_map, 77));
  /* The second thread never called the rnd getter, so nothing replaced it. */
  tlib_pass_if_null("dead thread's rnd entry evicted",
                    nr_hashmap_index_get(app.rnd_map, 77));

  test_tid_maps_free(&app);
}

static void test_tid_owner_map_null(void) {
  nrapp_t app = {0};
  nr_composer_thread_entry_t* e1;
  nr_composer_thread_entry_t* e2;

  /* Without an owner map the getters behave as before. */
  test_tid_maps_create(&app);
  nr_hashmap_destroy(&app.tid_owner_map);

  e1 = nr_app_get_or_create_thread_composer_entry(&app, 1);
  tlib_pass_if_not_null("entry created", e1);
  e1->epoch = 7;
  e2 = nr_app_get_or_create_thread_composer_entry(&app, 1);
  tlib_pass_if_true("same entry", e1 == e2, "e1=%p e2=%p", (void*)e1,
                    (void*)e2);
  tlib_pass_if_uint64_t_equal("state preserved", 7, e2->epoch);

  test_tid_maps_free(&app);
}

tlib_parallel_info_t parallel_info
    = {.suggested_nthreads = 4, .state_size = sizeof(test_app_state_t)};

void test_main(void* p NRUNUSED) {
  test_applist_create_destroy();

  test_app_match();
  test_find_or_add_app();
  test_app_find_locked();
  test_find_or_add_app_high_security_mismatch();
  test_find_locked_high_security_mismatch();
  test_agent_should_do_app_daemon_query();
  test_agent_find_or_add_app();
  test_agent_find_or_add_app_no_query_before_timeout();
  test_agent_find_or_add_app_query_before_timeout();
  test_agent_find_or_add_app_unlocked_while_waiting();
  test_agent_find_or_add_app_waits_once_after_timeout();
  test_agent_find_or_add_app_waits_once_after_connect();
  test_verify_id();
  test_app_consider_appinfo();
  test_app_consider_appinfo_failure();
  test_get_primary_app_name();
  test_app_entity_name_get();
  test_app_entity_type_get();
  test_app_host_name_get();
  test_app_entity_guid_get();
  test_app_consider_appinfo_first_txn();
  test_app_consider_appinfo_backoff();
  test_app_consider_appinfo_refresh();
  test_get_or_create_thread_harvest();
  test_sync_harvest_config();
  test_get_or_create_thread_rnd();
  test_get_or_create_thread_composer_entry();
  test_app_tid_maps_evict();
  test_app_tid_maps_destroy();
  test_composer_entry_cross_app_isolation();
  test_composer_entry_same_app_multi_thread_isolation();
  test_tid_owner_same_thread();
  test_tid_owner_stale_evicts();
  test_tid_owner_missing_record_keeps_entry();
  test_tid_owner_reused_tid_new_thread();
  test_tid_owner_map_null();
}
