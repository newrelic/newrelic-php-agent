/*
 * Copyright 2026 New Relic Corporation. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Unit tests for the FrankenPHP worker-mode gate (php_frankenphp_gate.c).
 *
 * Most of these tests need no engine. They call the gate's functions directly
 * and read the process globals they set, so those that touch the process
 * globals wrap their work in nr_php_global_init() and
 * nr_php_global_destroy().
 *
 * The test of the INI setting creates engines, and tlib runs MINIT and
 * MSHUTDOWN itself, which set up and tear down the process globals. It runs
 * after the others.
 */
#include "tlib_php.h"

tlib_parallel_info_t parallel_info
    = {.suggested_nthreads = -1, .state_size = 0};

#if defined(ZTS) && ZEND_MODULE_API_NO >= ZEND_8_0_X_API_NO
#include "php_agent.h"
#include "php_frankenphp_gate.h"
#include "php_globals.h"
#include "util_memory.h"
#include "util_strings.h"
#include "util_text.h"

/*
 * PHP 8.5 always loads OPcache, so every engine these tests create maps
 * OPcache's shared memory. After several engines in one process, valgrind
 * loses track of the address space and crashes (seen with valgrind 3.25.1 on
 * amd64 musl). These tests don't need OPcache, which isn't loaded on PHP 8.4
 * and older, so turn it off.
 */
#if ZEND_MODULE_API_NO >= ZEND_8_5_X_API_NO
#define ENGINE_TEST_INI "opcache.enable=0\n"
#else
#define ENGINE_TEST_INI ""
#endif

/*
 * The decided names, spelled out, so that an edit to one of them fails a test
 * instead of changing what customers see.
 */
static void test_names(void) {
  tlib_pass_if_str_equal("the setting", "newrelic.frankenphp.worker_mode",
                         NR_PHP_FRANKENPHP_INI_WORKER_MODE);
  tlib_pass_if_str_equal("the version metric's prefix",
                         "Supportability/PHP/FrankenPHP/Version/",
                         NR_PHP_FRANKENPHP_METRIC_VERSION_PREFIX);
  tlib_pass_if_str_equal("the instrumented metric",
                         "Supportability/PHP/FrankenPHP/Worker/Instrumented",
                         NR_PHP_FRANKENPHP_METRIC_INSTRUMENTED);
  tlib_pass_if_str_equal("the forced metric",
                         "Supportability/PHP/FrankenPHP/Worker/Forced",
                         NR_PHP_FRANKENPHP_METRIC_FORCED);
  tlib_pass_if_str_equal("the forced metric's prefix",
                         "Supportability/PHP/FrankenPHP/Worker/Forced/",
                         NR_PHP_FRANKENPHP_METRIC_FORCED_PREFIX);
  tlib_pass_if_str_equal("the unsupported metric",
                         "Supportability/PHP/FrankenPHP/Worker/Unsupported",
                         NR_PHP_FRANKENPHP_METRIC_UNSUPPORTED);
  tlib_pass_if_str_equal("the unsupported metric's prefix",
                         "Supportability/PHP/FrankenPHP/Worker/Unsupported/",
                         NR_PHP_FRANKENPHP_METRIC_UNSUPPORTED_PREFIX);
  tlib_pass_if_str_equal("the detected-late metric",
                         "Supportability/PHP/FrankenPHP/Worker/detectedLate",
                         NR_PHP_FRANKENPHP_METRIC_DETECTED_LATE);
  tlib_pass_if_str_equal("the transaction outside handle_request",
                         "frankenphp/worker/outside_handle_request",
                         NR_PHP_FRANKENPHP_OUTSIDE_HANDLE_REQUEST_TXN_NAME);
  tlib_pass_if_str_equal("the bootstrap transaction",
                         "frankenphp/worker/bootstrap",
                         NR_PHP_FRANKENPHP_BOOTSTRAP_TXN_NAME);
  tlib_pass_if_str_equal("the technical floor, as the warning gives it",
                         "v1.2.4", NR_PHP_FRANKENPHP_TECHNICAL_FLOOR_TEXT);
}

typedef struct {
  const char* input;
  bool ok;
  int major;
  int minor;
  int patch;
} parse_row_t;

static void test_parse_version(void) {
  static const parse_row_t rows[] = {
      {"v1.13.1", true, 1, 13, 1}, {"1.13.0", true, 1, 13, 0},
      {"v1.2.4", true, 1, 2, 4},   {"v2.0.0", true, 2, 0, 0},
      {"dev", false, 0, 0, 0},     {"", false, 0, 0, 0},
      {NULL, false, 0, 0, 0},      {"vv1.2.3", false, 0, 0, 0},
      {"V1.2.3", false, 0, 0, 0},  {"1.2", false, 0, 0, 0},
      {"1.2.3.4", false, 0, 0, 0}, {"v1.13.1-rc.1", false, 0, 0, 0},
      {" 1.2.3", false, 0, 0, 0},  {"1.2.3 ", false, 0, 0, 0},
      {"1..3", false, 0, 0, 0},    {"1.-2.3", false, 0, 0, 0},
      {"1.2.-3", false, 0, 0, 0},  {"+1.2.3", false, 0, 0, 0},
      {"1. 2.3", false, 0, 0, 0},  {"99999999999.0.0", false, 0, 0, 0},
      {"abc123f", false, 0, 0, 0}, {"1.13.1+build", false, 0, 0, 0},
  };
  size_t i;
  nr_php_frankenphp_version_t untouched = {-1, -1, -1};

  for (i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
    char what[128];
    nr_php_frankenphp_version_t out = untouched;
    bool ok;

    snprintf(what, sizeof(what), "parse_version(%s)",
             NULL == rows[i].input ? "NULL" : rows[i].input);

    ok = nr_php_frankenphp_parse_version(rows[i].input, &out);
    tlib_pass_if_bool_equal(what, rows[i].ok, ok);

    if (rows[i].ok) {
      tlib_pass_if_int_equal(what, rows[i].major, out.major);
      tlib_pass_if_int_equal(what, rows[i].minor, out.minor);
      tlib_pass_if_int_equal(what, rows[i].patch, out.patch);
    } else {
      tlib_pass_if_int_equal(what, untouched.major, out.major);
      tlib_pass_if_int_equal(what, untouched.minor, out.minor);
      tlib_pass_if_int_equal(what, untouched.patch, out.patch);
    }
  }

  tlib_pass_if_bool_equal("parse_version with no output", false,
                          nr_php_frankenphp_parse_version("v1.2.3", NULL));
}

static void test_process_info(void) {
  nr_php_global_init();

  nr_php_frankenphp_set_process_info("frankenphp", "v1.11.2");
  tlib_pass_if_int_equal("frankenphp SAPI", 1,
                         NR_PHP_PROCESS_GLOBALS(is_frankenphp));
  tlib_pass_if_str_equal("frankenphp SAPI keeps the version", "v1.11.2",
                         NR_PHP_PROCESS_GLOBALS(frankenphp_version));

  /*
   * A second call is what a server reload does: the new version replaces the
   * old one, and the copy of the old one is freed (valgrind checks that).
   */
  nr_php_frankenphp_set_process_info("frankenphp", "v1.13.1");
  tlib_pass_if_int_equal("second call: still frankenphp", 1,
                         NR_PHP_PROCESS_GLOBALS(is_frankenphp));
  tlib_pass_if_str_equal("second call: the new version wins", "v1.13.1",
                         NR_PHP_PROCESS_GLOBALS(frankenphp_version));

  nr_php_frankenphp_set_process_info("frankenphp", NULL);
  tlib_pass_if_int_equal("no version: still frankenphp", 1,
                         NR_PHP_PROCESS_GLOBALS(is_frankenphp));
  tlib_pass_if_null("no version: the old version is gone",
                    NR_PHP_PROCESS_GLOBALS(frankenphp_version));

  nr_php_frankenphp_set_process_info("frankenphp", "v1.13.1");
  nr_php_frankenphp_set_process_info("embed", "v1.13.1");
  tlib_pass_if_int_equal("other SAPI", 0,
                         NR_PHP_PROCESS_GLOBALS(is_frankenphp));
  tlib_pass_if_null("other SAPI: no version, whatever was passed",
                    NR_PHP_PROCESS_GLOBALS(frankenphp_version));

  nr_php_frankenphp_set_process_info("frankenphp", "v1.13.1");
  nr_php_frankenphp_set_process_info(NULL, "v1.13.1");
  tlib_pass_if_int_equal("no SAPI name", 0,
                         NR_PHP_PROCESS_GLOBALS(is_frankenphp));
  tlib_pass_if_null("no SAPI name: no version",
                    NR_PHP_PROCESS_GLOBALS(frankenphp_version));

  /* Left set for nr_php_global_destroy() to free. */
  nr_php_frankenphp_set_process_info("frankenphp", "v1.2.4");

  nr_php_global_destroy();
}

static void test_log_once(void) {
  nr_php_global_init();
  nr_php_frankenphp_set_process_info("frankenphp", "v1.13.1");

  tlib_pass_if_bool_equal(
      "first call", true,
      nr_php_frankenphp_log_once(NR_PHP_FRANKENPHP_LOG_OFF));
  tlib_pass_if_bool_equal(
      "second call", false,
      nr_php_frankenphp_log_once(NR_PHP_FRANKENPHP_LOG_OFF));
  tlib_pass_if_bool_equal(
      "third call", false,
      nr_php_frankenphp_log_once(NR_PHP_FRANKENPHP_LOG_OFF));

  /* Each kind of line has its own flag. */
  tlib_pass_if_bool_equal(
      "another kind: first call", true,
      nr_php_frankenphp_log_once(NR_PHP_FRANKENPHP_LOG_WORKER_ENV_SET));
  tlib_pass_if_bool_equal(
      "another kind: second call", false,
      nr_php_frankenphp_log_once(NR_PHP_FRANKENPHP_LOG_WORKER_ENV_SET));
  tlib_pass_if_bool_equal(
      "a kind not yet logged", true,
      nr_php_frankenphp_log_once(NR_PHP_FRANKENPHP_LOG_NO_WORKER_ENV));
  tlib_pass_if_bool_equal(
      "on read as auto: first call", true,
      nr_php_frankenphp_log_once(NR_PHP_FRANKENPHP_LOG_ON_MEANS_AUTO));
  tlib_pass_if_bool_equal(
      "detected late: first call", true,
      nr_php_frankenphp_log_once(NR_PHP_FRANKENPHP_LOG_DETECTED_LATE));
  tlib_pass_if_bool_equal(
      "detected late: second call", false,
      nr_php_frankenphp_log_once(NR_PHP_FRANKENPHP_LOG_DETECTED_LATE));
  tlib_pass_if_bool_equal(
      "the count isn't a line", false,
      nr_php_frankenphp_log_once(NR_PHP_FRANKENPHP_LOG_COUNT));

  /* A server reload runs MINIT again, which clears every flag. */
  nr_php_frankenphp_set_process_info("frankenphp", "v1.13.1");
  tlib_pass_if_bool_equal(
      "after set_process_info: first call", true,
      nr_php_frankenphp_log_once(NR_PHP_FRANKENPHP_LOG_OFF));
  tlib_pass_if_bool_equal(
      "after set_process_info: second call", false,
      nr_php_frankenphp_log_once(NR_PHP_FRANKENPHP_LOG_OFF));
  tlib_pass_if_bool_equal(
      "after set_process_info: another kind", true,
      nr_php_frankenphp_log_once(NR_PHP_FRANKENPHP_LOG_WORKER_ENV_SET));

  nr_php_global_destroy();
}

typedef struct {
  const char* uri;
  const char* env;
  nr_php_frankenphp_run_t expected;
} classify_row_t;

static void test_classify_run(void) {
  static const classify_row_t rows[] = {
      /* A bootstrap-shaped URI and FRANKENPHP_WORKER exactly "1". */
      {"worker.php", "1", NR_PHP_FRANKENPHP_RUN_BOOTSTRAP},
      {"public/worker.php", "1", NR_PHP_FRANKENPHP_RUN_BOOTSTRAP},
      {"x", "1", NR_PHP_FRANKENPHP_RUN_BOOTSTRAP},

      /* An HTTP request, or a run with no signals at all. */
      {"/index.php", NULL, NR_PHP_FRANKENPHP_RUN_CLASSIC},
      {"*", NULL, NR_PHP_FRANKENPHP_RUN_CLASSIC},
      {"", NULL, NR_PHP_FRANKENPHP_RUN_CLASSIC},
      {NULL, NULL, NR_PHP_FRANKENPHP_RUN_CLASSIC},

      /* The variable is "1" but the URI isn't bootstrap-shaped. */
      {"/index.php", "1", NR_PHP_FRANKENPHP_RUN_CLASSIC_WORKER_ENV_SET},
      {"/", "1", NR_PHP_FRANKENPHP_RUN_CLASSIC_WORKER_ENV_SET},
      {"*", "1", NR_PHP_FRANKENPHP_RUN_CLASSIC_WORKER_ENV_SET},
      {"", "1", NR_PHP_FRANKENPHP_RUN_CLASSIC_WORKER_ENV_SET},
      {NULL, "1", NR_PHP_FRANKENPHP_RUN_CLASSIC_WORKER_ENV_SET},

      /* The URI is bootstrap-shaped but the variable isn't exactly "1". */
      {"worker.php", NULL, NR_PHP_FRANKENPHP_RUN_CLASSIC_NO_WORKER_ENV},
      {"worker.php", "0", NR_PHP_FRANKENPHP_RUN_CLASSIC_NO_WORKER_ENV},
      {"worker.php", "true", NR_PHP_FRANKENPHP_RUN_CLASSIC_NO_WORKER_ENV},
      {"worker.php", "", NR_PHP_FRANKENPHP_RUN_CLASSIC_NO_WORKER_ENV},
      {"worker.php", " 1", NR_PHP_FRANKENPHP_RUN_CLASSIC_NO_WORKER_ENV},
  };
  size_t i;

  for (i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
    char what[128];

    snprintf(what, sizeof(what), "classify_run(uri=%s, env=%s)",
             NULL == rows[i].uri ? "NULL" : rows[i].uri,
             NULL == rows[i].env ? "NULL" : rows[i].env);

    tlib_pass_if_int_equal(
        what, rows[i].expected,
        nr_php_frankenphp_classify_run(rows[i].uri, rows[i].env));
  }
}

typedef struct {
  nr_php_frankenphp_setting_t setting;
  const char* version;
  nr_php_frankenphp_mode_t expected;
  bool expected_forced;
} mode_row_t;

static void test_mode_for(void) {
  /* In the order of nr_php_frankenphp_setting_t. */
  static const char* const setting_names[]
      = {"auto", "force", "off", "auto_from_on"};
  static const mode_row_t rows[] = {
      /* auto: instrumented from v1.11.2, unsupported below it and when the
         version is unknown. Nothing is forced. */
      {NR_PHP_FRANKENPHP_SETTING_AUTO, "v1.11.2",
       NR_PHP_FRANKENPHP_MODE_INSTRUMENTED, false},
      {NR_PHP_FRANKENPHP_SETTING_AUTO, "v1.13.1",
       NR_PHP_FRANKENPHP_MODE_INSTRUMENTED, false},
      {NR_PHP_FRANKENPHP_SETTING_AUTO, "1.13.0",
       NR_PHP_FRANKENPHP_MODE_INSTRUMENTED, false},
      {NR_PHP_FRANKENPHP_SETTING_AUTO, "v2.0.0",
       NR_PHP_FRANKENPHP_MODE_INSTRUMENTED, false},
      {NR_PHP_FRANKENPHP_SETTING_AUTO, "v1.11.1",
       NR_PHP_FRANKENPHP_MODE_UNSUPPORTED, false},
      {NR_PHP_FRANKENPHP_SETTING_AUTO, "v1.2.4",
       NR_PHP_FRANKENPHP_MODE_UNSUPPORTED, false},
      {NR_PHP_FRANKENPHP_SETTING_AUTO, "v1.2.3",
       NR_PHP_FRANKENPHP_MODE_UNSUPPORTED, false},
      {NR_PHP_FRANKENPHP_SETTING_AUTO, "dev",
       NR_PHP_FRANKENPHP_MODE_UNSUPPORTED, false},
      {NR_PHP_FRANKENPHP_SETTING_AUTO, "", NR_PHP_FRANKENPHP_MODE_UNSUPPORTED,
       false},
      {NR_PHP_FRANKENPHP_SETTING_AUTO, NULL, NR_PHP_FRANKENPHP_MODE_UNSUPPORTED,
       false},

      /* force: instrumented from the technical floor, v1.2.4, and when the
         version is unknown, as on a custom build. It is forced when the
         version is below the support floor or unknown. */
      {NR_PHP_FRANKENPHP_SETTING_FORCE, "v1.11.2",
       NR_PHP_FRANKENPHP_MODE_INSTRUMENTED, false},
      {NR_PHP_FRANKENPHP_SETTING_FORCE, "v1.11.1",
       NR_PHP_FRANKENPHP_MODE_INSTRUMENTED, true},
      {NR_PHP_FRANKENPHP_SETTING_FORCE, "v1.2.4",
       NR_PHP_FRANKENPHP_MODE_INSTRUMENTED, true},
      {NR_PHP_FRANKENPHP_SETTING_FORCE, "dev",
       NR_PHP_FRANKENPHP_MODE_INSTRUMENTED, true},
      {NR_PHP_FRANKENPHP_SETTING_FORCE, "abc123f",
       NR_PHP_FRANKENPHP_MODE_INSTRUMENTED, true},
      {NR_PHP_FRANKENPHP_SETTING_FORCE, "", NR_PHP_FRANKENPHP_MODE_INSTRUMENTED,
       true},
      {NR_PHP_FRANKENPHP_SETTING_FORCE, NULL,
       NR_PHP_FRANKENPHP_MODE_INSTRUMENTED, true},
      {NR_PHP_FRANKENPHP_SETTING_FORCE, "v1.2.3",
       NR_PHP_FRANKENPHP_MODE_UNSUPPORTED, false},
      {NR_PHP_FRANKENPHP_SETTING_FORCE, "v1.0.0",
       NR_PHP_FRANKENPHP_MODE_UNSUPPORTED, false},

      /* off: off, whatever the version. */
      {NR_PHP_FRANKENPHP_SETTING_OFF, "v1.13.1", NR_PHP_FRANKENPHP_MODE_OFF,
       false},
      {NR_PHP_FRANKENPHP_SETTING_OFF, "v1.11.1", NR_PHP_FRANKENPHP_MODE_OFF,
       false},
      {NR_PHP_FRANKENPHP_SETTING_OFF, "v1.2.3", NR_PHP_FRANKENPHP_MODE_OFF,
       false},
      {NR_PHP_FRANKENPHP_SETTING_OFF, NULL, NR_PHP_FRANKENPHP_MODE_OFF, false},

      /* on, which the INI handler keeps apart so that it can be logged, is
         auto here. */
      {NR_PHP_FRANKENPHP_SETTING_AUTO_FROM_ON, "v1.11.2",
       NR_PHP_FRANKENPHP_MODE_INSTRUMENTED, false},
      {NR_PHP_FRANKENPHP_SETTING_AUTO_FROM_ON, "v1.11.1",
       NR_PHP_FRANKENPHP_MODE_UNSUPPORTED, false},
      {NR_PHP_FRANKENPHP_SETTING_AUTO_FROM_ON, "dev",
       NR_PHP_FRANKENPHP_MODE_UNSUPPORTED, false},
      {NR_PHP_FRANKENPHP_SETTING_AUTO_FROM_ON, NULL,
       NR_PHP_FRANKENPHP_MODE_UNSUPPORTED, false},
  };
  size_t i;

  for (i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
    char what[128];
    /* Set to the opposite of every expectation, to show that it is written. */
    bool forced = !rows[i].expected_forced;

    snprintf(what, sizeof(what), "mode_for(%s, %s)",
             setting_names[rows[i].setting],
             NULL == rows[i].version ? "NULL" : rows[i].version);

    tlib_pass_if_int_equal(
        what, rows[i].expected,
        nr_php_frankenphp_mode_for(rows[i].setting, rows[i].version, &forced));

    snprintf(what, sizeof(what), "mode_for(%s, %s) forced",
             setting_names[rows[i].setting],
             NULL == rows[i].version ? "NULL" : rows[i].version);
    tlib_pass_if_bool_equal(what, rows[i].expected_forced, forced);

    /* The out-parameter is optional. */
    snprintf(what, sizeof(what), "mode_for(%s, %s) without forced",
             setting_names[rows[i].setting],
             NULL == rows[i].version ? "NULL" : rows[i].version);
    tlib_pass_if_int_equal(
        what, rows[i].expected,
        nr_php_frankenphp_mode_for(rows[i].setting, rows[i].version, NULL));
  }
}

typedef struct {
  const char* version;
  const char* suffix;
} version_name_row_t;

/*
 * The last segment of a name that ends in the version is X.Y.Z for a version
 * that parses. Any other version is cut to 16 bytes, with every byte outside
 * [0-9A-Za-z._+-] replaced by _, or is unknown when there is none. Each
 * prefix renders the version the same way. Valgrind checks that nothing is
 * read past the cut or leaked.
 */
static void test_version_metric_name(void) {
  static const char* const prefixes[] = {
      NR_PHP_FRANKENPHP_METRIC_VERSION_PREFIX,
      NR_PHP_FRANKENPHP_METRIC_FORCED_PREFIX,
      NR_PHP_FRANKENPHP_METRIC_UNSUPPORTED_PREFIX,
  };
  static const char longest_parsed[] = "2147483647.2147483647.2147483647";
  static const version_name_row_t rows[] = {
      /* Versions that parse lose the v. */
      {"v1.11.1", "1.11.1"},
      {"1.13.0", "1.13.0"},
      {"v2.0.0", "2.0.0"},
      /* The only way the segment can be longer than 16 bytes. */
      {"v2147483647.2147483647.2147483647", longest_parsed},
      {"dev", "dev"},
      {NULL, "unknown"},
      {"", "unknown"},
      {"0123456789abcdef0123456789abcdef01234567", "0123456789abcdef"},
      {"v1.13.1-custom12", "v1.13.1-custom12"},
      {"v1.13.1-custom123", "v1.13.1-custom12"},
      {"v1.13.1-rc.1", "v1.13.1-rc.1"},
      {"1.13.1+build", "1.13.1+build"},
      {"my build/2", "my_build_2"},
      {" 1.2.3", "_1.2.3"},
      {"v1.2.3\n", "v1.2.3_"},
      {"v1.2.3-\xc3\xa9", "v1.2.3-__"},
      /* The cut falls inside the last character. */
      {"v1.13.1-custom1\xc3\xa9", "v1.13.1-custom1_"},
      {"///", "___"},
      {"V1.2.3-RC1", "V1.2.3-RC1"},
      /* Each byte after 09 is next to an allowed range. */
      {"AZaz09*,:@[^`{", "AZaz09________"},
      /*
       * The patch doesn't fit in an int, so the version doesn't parse, and
       * is cut, although its first 16 bytes would parse.
       */
      {"v1.11.20000000000", "v1.11.2000000000"},
  };
  size_t p;
  size_t i;

  tlib_pass_if_size_t_equal("the longest X.Y.Z is 32 bytes", 32,
                            sizeof(longest_parsed) - 1);

  for (p = 0; p < sizeof(prefixes) / sizeof(prefixes[0]); p++) {
    for (i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
      char what[128];
      char* expected = nr_formatf("%s%s", prefixes[p], rows[i].suffix);
      char* name
          = nr_php_frankenphp_version_metric_name(prefixes[p], rows[i].version);

      snprintf(what, sizeof(what), "version_metric_name(%s), row %zu",
               prefixes[p], i);
      tlib_pass_if_str_equal(what, expected, name);

      nr_free(name);
      nr_free(expected);
    }
  }

  tlib_pass_if_null("version_metric_name with no prefix",
                    nr_php_frankenphp_version_metric_name(NULL, "v1.13.1"));
}

typedef struct {
  const char* value; /* NULL: no line in the INI at all */
  nr_php_frankenphp_setting_t expected;
  size_t warnings; /* How many times the agent says it refused the value */
} ini_row_t;

/*
 * How many times the text appears in the agent's log. tlib gives each engine a
 * new log file, so this counts what the current engine logged.
 */
static size_t log_count(const char* text) {
  char* log
      = nr_read_file_contents(INI_STR("newrelic.logfile"), 64 * 1024 * 1024);
  const char* cursor = log;
  size_t count = 0;

  while (NULL != (cursor = nr_strstr(cursor, text))) {
    count += 1;
    cursor += nr_strlen(text);
  }

  nr_free(log);
  return count;
}

/*
 * Creates an engine for each value, so it has to run after the tests that
 * don't use an engine (see the comment at the top of the file).
 *
 * Each value is written after the = exactly as it would be in a php.ini, so
 * the unquoted ones go through the INI parser's keyword rewriting first: it
 * hands the handler "1" for on, yes and true, and an empty string for off, no,
 * false and none. An empty value is therefore off, not auto. A quoted value
 * reaches the handler as written.
 */
static void test_ini_worker_mode(void) {
  static const ini_row_t rows[] = {
      /* Not set anywhere: the default. */
      {NULL, NR_PHP_FRANKENPHP_SETTING_AUTO},
      /* An invalid value is refused, so the default stays, and the agent logs
         a warning, once, so that the administrator can see why. */
      {"maybe", NR_PHP_FRANKENPHP_SETTING_AUTO, 1},
      {"disabled", NR_PHP_FRANKENPHP_SETTING_AUTO, 1},
      /* An empty value, which is also what an unquoted off becomes. */
      {"", NR_PHP_FRANKENPHP_SETTING_OFF},
      /* on, yes, true and 1 are read as auto, and kept apart so that the agent
         can say so. Unquoted, the first three reach the handler as 1. */
      {"on", NR_PHP_FRANKENPHP_SETTING_AUTO_FROM_ON},
      {"yes", NR_PHP_FRANKENPHP_SETTING_AUTO_FROM_ON},
      {"true", NR_PHP_FRANKENPHP_SETTING_AUTO_FROM_ON},
      {"1", NR_PHP_FRANKENPHP_SETTING_AUTO_FROM_ON},
      /* Quoted, the parser leaves the value alone, and the handler matches the
         words itself, in any case. */
      {"\"On\"", NR_PHP_FRANKENPHP_SETTING_AUTO_FROM_ON},
      {"\"true\"", NR_PHP_FRANKENPHP_SETTING_AUTO_FROM_ON},
      {"\"TRUE\"", NR_PHP_FRANKENPHP_SETTING_AUTO_FROM_ON},
      {"\"yes\"", NR_PHP_FRANKENPHP_SETTING_AUTO_FROM_ON},
      {"force", NR_PHP_FRANKENPHP_SETTING_FORCE},
      {"FORCE", NR_PHP_FRANKENPHP_SETTING_FORCE},
      {"\"Force\"", NR_PHP_FRANKENPHP_SETTING_FORCE},
      /* Unquoted, off, no, false and none reach the handler as an empty value,
         which is off. */
      {"OFF", NR_PHP_FRANKENPHP_SETTING_OFF},
      {"no", NR_PHP_FRANKENPHP_SETTING_OFF},
      {"false", NR_PHP_FRANKENPHP_SETTING_OFF},
      {"none", NR_PHP_FRANKENPHP_SETTING_OFF},
      /* The parser hands 0 over as "0", which is off too. */
      {"0", NR_PHP_FRANKENPHP_SETTING_OFF},
      /* Quoted, the words are off too. Refused, they would leave the default,
         auto, in place of what the configuration meant. */
      {"\"OFF\"", NR_PHP_FRANKENPHP_SETTING_OFF},
      {"\"false\"", NR_PHP_FRANKENPHP_SETTING_OFF},
      {"\"FALSE\"", NR_PHP_FRANKENPHP_SETTING_OFF},
      {"\"no\"", NR_PHP_FRANKENPHP_SETTING_OFF},
      {"\"none\"", NR_PHP_FRANKENPHP_SETTING_OFF},
      {"auto", NR_PHP_FRANKENPHP_SETTING_AUTO},
      {"\"AUTO\"", NR_PHP_FRANKENPHP_SETTING_AUTO},
  };
  size_t i;

  for (i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
    char what[128];
    char* ini;

    snprintf(what, sizeof(what), "%s=%s", NR_PHP_FRANKENPHP_INI_WORKER_MODE,
             NULL == rows[i].value ? "(no line)" : rows[i].value);

    if (NULL == rows[i].value) {
      ini = nr_strdup(ENGINE_TEST_INI);
    } else {
      char* line = nr_formatf("%s=%s\n", NR_PHP_FRANKENPHP_INI_WORKER_MODE,
                              rows[i].value);

      ini = nr_formatf("%s%s", ENGINE_TEST_INI, line);
      nr_free(line);
    }

    tlib_php_engine_create(ini);
    nr_free(ini);
    tlib_php_request_start();

    tlib_pass_if_int_equal(what, rows[i].expected,
                           NRINI(frankenphp_worker_mode));

    /* A value the handler accepts, the quoted words included, logs nothing. */
    snprintf(what, sizeof(what), "warnings for %s=%s",
             NR_PHP_FRANKENPHP_INI_WORKER_MODE,
             NULL == rows[i].value ? "(no line)" : rows[i].value);
    tlib_pass_if_size_t_equal(
        what, rows[i].warnings,
        log_count("Invalid " NR_PHP_FRANKENPHP_INI_WORKER_MODE " value"));

    if (0 < rows[i].warnings) {
      char* warning = nr_formatf(
          "Invalid " NR_PHP_FRANKENPHP_INI_WORKER_MODE
          " value \"%s\"; using \"auto\" instead.",
          rows[i].value);

      tlib_pass_if_size_t_equal(what, 1, log_count(warning));
      nr_free(warning);
    }

    tlib_php_request_end();
    tlib_php_engine_destroy();
  }
}
#endif /* ZTS && PHP 8.0+ */

void test_main(void* p NRUNUSED) {
#if defined(ZTS) && ZEND_MODULE_API_NO >= ZEND_8_0_X_API_NO
  test_names();
  test_parse_version();
  test_process_info();
  test_log_once();
  test_classify_run();
  test_mode_for();
  test_version_metric_name();

  /* Last: it creates engines. */
  test_ini_worker_mode();
#endif
}
