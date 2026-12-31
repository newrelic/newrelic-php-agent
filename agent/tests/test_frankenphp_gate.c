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
 * The test of the INI setting and the test of the per-thread state create
 * engines, and tlib runs MINIT and MSHUTDOWN itself, which set up and tear
 * down the process globals. They run after the others.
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

#include <errno.h>
#include <pthread.h>

/*
 * A thread on which ts_resource() first sets up resources gets an execution
 * timer from PHP, which zend_max_execution_timer_shutdown() deletes. That
 * function isn't ZEND_API, so some libphp builds export it and some don't
 * (test_php_minit.c calls it directly, so it needs one that does). The
 * reference is weak, so the test links either way, and deletes the timer
 * where it can. Where it can't, the timer isn't deleted.
 */
#ifdef ZEND_MAX_EXECUTION_TIMERS
#pragma weak zend_max_execution_timer_shutdown
#endif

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
 * The names customers see, spelled out, so that an edit to one of them fails
 * a test instead of changing what customers see.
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
   * A second call is what MINIT running again does, on a server reload or,
   * from FrankenPHP v1.12.5, when rebootAllThreads() restarts PHP: the new
   * version replaces the old one, and the copy of the old one is freed
   * (valgrind checks that).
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

/* How many threads race for a line, and how many times. */
#define LOG_ONCE_RACE_THREADS 8
#define LOG_ONCE_RACE_ROUNDS 50

static pthread_barrier_t log_once_race_barrier;
static int log_once_race_winners;
static int log_once_race_exited;

/*
 * What the racers of a round wait for before they race: the round releases
 * them once it has tried to start all of them, and says whether they race,
 * which they do only if all of them started. The barrier that lines them up
 * is set up only then, for a count that is reached.
 */
static struct {
  pthread_mutex_t mutex;
  pthread_cond_t cond;
  bool released;
  bool race;
} log_once_race_start
    = {PTHREAD_MUTEX_INITIALIZER, PTHREAD_COND_INITIALIZER, false, false};

/*
 * Waits for the round to release it, then for every other racer, then asks to
 * log the line.
 */
static void* log_once_racer(void* arg NRUNUSED) {
  bool race;

  pthread_mutex_lock(&log_once_race_start.mutex);
  while (!log_once_race_start.released) {
    pthread_cond_wait(&log_once_race_start.cond, &log_once_race_start.mutex);
  }
  race = log_once_race_start.race;
  pthread_mutex_unlock(&log_once_race_start.mutex);

  if (race) {
    pthread_barrier_wait(&log_once_race_barrier);
    if (nr_php_frankenphp_log_once(NR_PHP_FRANKENPHP_LOG_DETECTED_LATE)) {
      __atomic_fetch_add(&log_once_race_winners, 1, __ATOMIC_RELAXED);
    }
  }
  __atomic_fetch_add(&log_once_race_exited, 1, __ATOMIC_RELAXED);
  return NULL;
}

typedef int (*race_thread_create_t)(pthread_t*,
                                    const pthread_attr_t*,
                                    void* (*)(void*),
                                    void*);

/*
 * Runs one round, and returns how many racers started. When one can't be
 * started, it starts no more, and releases those that did without a race:
 * the barrier would wait for the missing one forever. Only the racers that
 * started are joined.
 */
static int log_once_race_round(race_thread_create_t create) {
  pthread_t threads[LOG_ONCE_RACE_THREADS];
  int threads_started = 0;
  bool race;
  int i;

  log_once_race_winners = 0;
  log_once_race_exited = 0;
  log_once_race_start.released = false;
  log_once_race_start.race = false;

  for (i = 0; i < LOG_ONCE_RACE_THREADS; i++) {
    if (0 != create(&threads[i], NULL, log_once_racer, NULL)) {
      break;
    }
    threads_started += 1;
  }

  race = (LOG_ONCE_RACE_THREADS == threads_started);
  if (race) {
    pthread_barrier_init(&log_once_race_barrier, NULL, LOG_ONCE_RACE_THREADS);
  }

  pthread_mutex_lock(&log_once_race_start.mutex);
  log_once_race_start.race = race;
  log_once_race_start.released = true;
  pthread_cond_broadcast(&log_once_race_start.cond);
  pthread_mutex_unlock(&log_once_race_start.mutex);

  for (i = 0; i < threads_started; i++) {
    pthread_join(threads[i], NULL);
  }
  if (race) {
    pthread_barrier_destroy(&log_once_race_barrier);
  }

  return threads_started;
}

/*
 * Every FrankenPHP thread asks the log-once flags, so several can ask for the
 * same line at once. In each round the threads are released together, and
 * exactly one of them may log the line. Each round starts with the flags
 * cleared, as after a server reload. A round whose racers can't all be
 * started fails the test and ends it, without a race.
 */
static void test_log_once_across_threads(void) {
  int rounds_with_one_winner = 0;
  int round;

  nr_php_global_init();

  for (round = 0; round < LOG_ONCE_RACE_ROUNDS; round++) {
    int threads_started;

    nr_php_frankenphp_set_process_info("frankenphp", "v1.13.1");
    threads_started = log_once_race_round(pthread_create);
    if (LOG_ONCE_RACE_THREADS != threads_started) {
      tlib_pass_if_int_equal("log_once race: every thread started",
                             LOG_ONCE_RACE_THREADS, threads_started);
      nr_php_global_destroy();
      return;
    }

    if (1 == log_once_race_winners) {
      rounds_with_one_winner += 1;
    }
  }

  tlib_pass_if_int_equal("log_once race: every round ran", LOG_ONCE_RACE_ROUNDS,
                         round);
  tlib_pass_if_int_equal("log_once race: one winner in every round",
                         LOG_ONCE_RACE_ROUNDS, rounds_with_one_winner);
  tlib_pass_if_bool_equal(
      "log_once race: logged for this thread too", false,
      nr_php_frankenphp_log_once(NR_PHP_FRANKENPHP_LOG_DETECTED_LATE));

  nr_php_global_destroy();
}

/* The racer that a round fails to create, counting from 1. */
#define LOG_ONCE_RACE_FAILED_CREATE 3

static int log_once_race_creates;

/* pthread_create, except that it fails on one call, as when out of threads. */
static int create_failing_once(pthread_t* thread,
                               const pthread_attr_t* attr,
                               void* (*start)(void*),
                               void* arg) {
  log_once_race_creates += 1;
  if (LOG_ONCE_RACE_FAILED_CREATE == log_once_race_creates) {
    return EAGAIN;
  }
  return pthread_create(thread, attr, start, arg);
}

/*
 * A round in which a racer can't be started stops creating racers, and
 * releases the ones that started without letting them race, so that none of
 * them waits for one that never comes. Only they are joined. Nothing is
 * logged, so this thread may still log the line.
 */
static void test_log_once_race_round_without_every_thread(void) {
  int threads_started;

  nr_php_global_init();
  nr_php_frankenphp_set_process_info("frankenphp", "v1.13.1");
  log_once_race_creates = 0;

  threads_started = log_once_race_round(create_failing_once);

  tlib_pass_if_int_equal("short round: the racers before the failure started",
                         LOG_ONCE_RACE_FAILED_CREATE - 1, threads_started);
  tlib_pass_if_int_equal("short round: no racer after the failure",
                         LOG_ONCE_RACE_FAILED_CREATE, log_once_race_creates);
  tlib_pass_if_int_equal("short round: every racer that started ended",
                         threads_started, log_once_race_exited);
  tlib_pass_if_int_equal("short round: no race", 0, log_once_race_winners);
  tlib_pass_if_bool_equal(
      "short round: not logged", true,
      nr_php_frankenphp_log_once(NR_PHP_FRANKENPHP_LOG_DETECTED_LATE));

  nr_php_global_destroy();
}

typedef struct {
  const char* label;
  nr_php_frankenphp_thread_role_t role;
  nr_php_frankenphp_mode_t mode;
  nr_php_frankenphp_outcome_t outcome;
  unsigned pending;
} thread_state_t;

/* Reads what the gate keeps about the current thread. */
static void thread_state_read(thread_state_t* state, const char* label) {
  state->label = label;
  state->role = nr_php_frankenphp_thread_role();
  state->mode = nr_php_frankenphp_thread_mode();
  state->outcome = nr_php_frankenphp_thread_outcome();
  state->pending = nr_php_frankenphp_thread_pending_metrics();
}

static void pass_if_thread_state(const thread_state_t* state,
                                 nr_php_frankenphp_thread_role_t role,
                                 nr_php_frankenphp_mode_t mode,
                                 nr_php_frankenphp_outcome_t outcome,
                                 unsigned pending) {
  char msg[128];

  snprintf(msg, sizeof(msg), "%s: role", state->label);
  tlib_pass_if_int_equal(msg, role, state->role);
  snprintf(msg, sizeof(msg), "%s: mode", state->label);
  tlib_pass_if_int_equal(msg, mode, state->mode);
  snprintf(msg, sizeof(msg), "%s: outcome", state->label);
  tlib_pass_if_int_equal(msg, outcome, state->outcome);
  snprintf(msg, sizeof(msg), "%s: pending", state->label);
  tlib_pass_if_uint_equal(msg, pending, state->pending);
}

/* What the second thread saw of its own state, for the first to check. */
typedef struct {
  thread_state_t on_start;
  thread_state_t confirmed;
  thread_state_t sent;
  thread_state_t after_rshutdown;
} second_thread_t;

/*
 * A second FrankenPHP thread. Like FrankenPHP's own, it gets its own TSRM
 * resources first, because the gate reads the setting from them. It is made
 * a worker thread, sends a transaction and ends its script run. tlib's
 * assertions aren't thread safe, so it only records what it saw.
 */
static void* second_thread_main(void* arg) {
  second_thread_t* second = (second_thread_t*)arg;

  ts_resource(0);

  thread_state_read(&second->on_start, "second thread, on start");
  nr_php_frankenphp_confirm_worker_thread();
  thread_state_read(&second->confirmed, "second thread, confirmed");
  nr_php_frankenphp_txn_sent();
  thread_state_read(&second->sent, "second thread, after a send");
  nr_php_frankenphp_gate_rshutdown();
  thread_state_read(&second->after_rshutdown, "second thread, after RSHUTDOWN");

#ifdef ZEND_MAX_EXECUTION_TIMERS
  /* Delete this thread's execution timer, where libphp exports the call. */
  if (NULL != zend_max_execution_timer_shutdown) {
    zend_max_execution_timer_shutdown();
  }
#endif
  /*
   * The thread's TSRM resources give it a copy of the working directory,
   * which only the end of a request frees, and this thread runs none:
   * https://github.com/php/php-src/blob/php-8.3.37/Zend/zend_virtual_cwd.c#L143-L150
   * https://github.com/php/php-src/blob/php-8.3.37/Zend/zend_virtual_cwd.c#L242-L249
   */
  virtual_cwd_deactivate();
  ts_free_thread();
  return NULL;
}

/*
 * What the gate keeps about a thread is the thread's own: a worker thread's
 * role, mode, outcome and pending metrics don't show on another thread, and
 * what another thread does to its own doesn't change them. Here the first
 * thread is a worker thread on an unsupported version, and the second becomes
 * one on a supported version after a server reload, then sends a transaction,
 * which consumes its pending metric, and ends its script run.
 *
 * It creates an engine, so it runs with the test of the INI setting.
 */
static void test_thread_state_is_per_thread(void) {
  second_thread_t second;
  thread_state_t first;
  pthread_t thread;
  int created;

  nr_memset(&second, 0, sizeof(second));
  tlib_php_engine_create(ENGINE_TEST_INI);

  nr_php_frankenphp_set_process_info("frankenphp", "v1.11.1");
  nr_php_frankenphp_confirm_worker_thread();
  thread_state_read(&first, "first thread, before the second runs");
  pass_if_thread_state(&first, NR_PHP_FRANKENPHP_THREAD_WORKER,
                       NR_PHP_FRANKENPHP_MODE_UNSUPPORTED,
                       NR_PHP_FRANKENPHP_OUTCOME_UNSUPPORTED,
                       NR_PHP_FRANKENPHP_PENDING_DETECTED_LATE);

  nr_php_frankenphp_set_process_info("frankenphp", "v1.13.1");
  created = pthread_create(&thread, NULL, second_thread_main, &second);
  tlib_pass_if_int_equal("second thread: started", 0, created);
  if (0 != created) {
    /* There is no thread to join, nor any state of its own to check. */
    nr_php_frankenphp_txn_sent();
    nr_php_frankenphp_gate_rshutdown();
    tlib_php_engine_destroy();
    return;
  }
  pthread_join(thread, NULL);

  /* The thread-local initial state, not the first thread's. */
  pass_if_thread_state(&second.on_start, NR_PHP_FRANKENPHP_THREAD_UNKNOWN,
                       NR_PHP_FRANKENPHP_MODE_INSTRUMENTED,
                       NR_PHP_FRANKENPHP_OUTCOME_NONE, 0);
  pass_if_thread_state(&second.confirmed, NR_PHP_FRANKENPHP_THREAD_WORKER,
                       NR_PHP_FRANKENPHP_MODE_INSTRUMENTED,
                       NR_PHP_FRANKENPHP_OUTCOME_INSTRUMENTED,
                       NR_PHP_FRANKENPHP_PENDING_DETECTED_LATE);
  pass_if_thread_state(&second.sent, NR_PHP_FRANKENPHP_THREAD_WORKER,
                       NR_PHP_FRANKENPHP_MODE_INSTRUMENTED,
                       NR_PHP_FRANKENPHP_OUTCOME_INSTRUMENTED, 0);
  pass_if_thread_state(&second.after_rshutdown,
                       NR_PHP_FRANKENPHP_THREAD_UNKNOWN,
                       NR_PHP_FRANKENPHP_MODE_INSTRUMENTED,
                       NR_PHP_FRANKENPHP_OUTCOME_INSTRUMENTED, 0);

  thread_state_read(&first, "first thread, after the second ran");
  pass_if_thread_state(&first, NR_PHP_FRANKENPHP_THREAD_WORKER,
                       NR_PHP_FRANKENPHP_MODE_UNSUPPORTED,
                       NR_PHP_FRANKENPHP_OUTCOME_UNSUPPORTED,
                       NR_PHP_FRANKENPHP_PENDING_DETECTED_LATE);

  nr_php_frankenphp_txn_sent();
  nr_php_frankenphp_gate_rshutdown();
  tlib_php_engine_destroy();
}

typedef struct {
  const char* uri;
  const char* server_uri;
  const char* env;
  nr_php_frankenphp_run_t expected;
} classify_row_t;

static void test_classify_run(void) {
  static const classify_row_t rows[] = {
      /*
       * A bootstrap-shaped URI and FRANKENPHP_WORKER exactly "1". Before
       * FrankenPHP 1.14.2 a worker bootstrap's two URIs are the same.
       */
      {.uri = "worker.php",
       .server_uri = "worker.php",
       .env = "1",
       .expected = NR_PHP_FRANKENPHP_RUN_BOOTSTRAP},
      {.uri = "public/worker.php",
       .server_uri = "public/worker.php",
       .env = "1",
       .expected = NR_PHP_FRANKENPHP_RUN_BOOTSTRAP},
      {.uri = "x",
       .server_uri = "x",
       .env = "1",
       .expected = NR_PHP_FRANKENPHP_RUN_BOOTSTRAP},

      /* An HTTP request, or a run with no signals at all. */
      {.uri = "/index.php",
       .server_uri = "/index.php",
       .env = NULL,
       .expected = NR_PHP_FRANKENPHP_RUN_CLASSIC},
      {.uri = "*",
       .server_uri = "*",
       .env = NULL,
       .expected = NR_PHP_FRANKENPHP_RUN_CLASSIC},
      {.uri = "",
       .server_uri = "",
       .env = NULL,
       .expected = NR_PHP_FRANKENPHP_RUN_CLASSIC},
      {.uri = NULL,
       .server_uri = NULL,
       .env = NULL,
       .expected = NR_PHP_FRANKENPHP_RUN_CLASSIC},

      /* The variable is "1" but neither URI is bootstrap-shaped. */
      {.uri = "/index.php",
       .server_uri = "/index.php",
       .env = "1",
       .expected = NR_PHP_FRANKENPHP_RUN_CLASSIC_WORKER_ENV_SET},
      {.uri = "/",
       .server_uri = "/",
       .env = "1",
       .expected = NR_PHP_FRANKENPHP_RUN_CLASSIC_WORKER_ENV_SET},
      {.uri = "*",
       .server_uri = "*",
       .env = "1",
       .expected = NR_PHP_FRANKENPHP_RUN_CLASSIC_WORKER_ENV_SET},
      {.uri = "",
       .server_uri = "",
       .env = "1",
       .expected = NR_PHP_FRANKENPHP_RUN_CLASSIC_WORKER_ENV_SET},
      {.uri = NULL,
       .server_uri = NULL,
       .env = "1",
       .expected = NR_PHP_FRANKENPHP_RUN_CLASSIC_WORKER_ENV_SET},

      /* A URI is bootstrap-shaped but the variable isn't exactly "1". */
      {.uri = "worker.php",
       .server_uri = "worker.php",
       .env = NULL,
       .expected = NR_PHP_FRANKENPHP_RUN_CLASSIC_NO_WORKER_ENV},
      {.uri = "worker.php",
       .server_uri = "worker.php",
       .env = "0",
       .expected = NR_PHP_FRANKENPHP_RUN_CLASSIC_NO_WORKER_ENV},
      {.uri = "worker.php",
       .server_uri = "worker.php",
       .env = "true",
       .expected = NR_PHP_FRANKENPHP_RUN_CLASSIC_NO_WORKER_ENV},
      {.uri = "worker.php",
       .server_uri = "worker.php",
       .env = "",
       .expected = NR_PHP_FRANKENPHP_RUN_CLASSIC_NO_WORKER_ENV},
      {.uri = "worker.php",
       .server_uri = "worker.php",
       .env = " 1",
       .expected = NR_PHP_FRANKENPHP_RUN_CLASSIC_NO_WORKER_ENV},

      /*
       * FrankenPHP 1.14.2: SG is SCRIPT_NAME + PATH_INFO, $_SERVER the base
       * name.
       */
      {.uri = "/index.php",
       .server_uri = "index.php",
       .env = "1",
       .expected = NR_PHP_FRANKENPHP_RUN_BOOTSTRAP},
      {.uri = "/frankenphp-worker.php",
       .server_uri = "frankenphp-worker.php",
       .env = "1",
       .expected = NR_PHP_FRANKENPHP_RUN_BOOTSTRAP},
      {.uri = "/worker",
       .server_uri = "worker",
       .env = "1",
       .expected = NR_PHP_FRANKENPHP_RUN_BOOTSTRAP},
      /* $_SERVER's is the URL-escaped name, and SG's the decoded path. */
      {.uri = "/my worker.php",
       .server_uri = "my%20worker.php",
       .env = "1",
       .expected = NR_PHP_FRANKENPHP_RUN_BOOTSTRAP},
      /* A worker file directly in /: SCRIPT_NAME is empty. */
      {.uri = "",
       .server_uri = "index.php",
       .env = "1",
       .expected = NR_PHP_FRANKENPHP_RUN_BOOTSTRAP},
      /* Defensive: 1.14.2 can't give an absolute path. */
      {.uri = "/app/public/index.php",
       .server_uri = "index.php",
       .env = "1",
       .expected = NR_PHP_FRANKENPHP_RUN_BOOTSTRAP},
      {.uri = "/app/public/index.php",
       .server_uri = NULL,
       .env = "1",
       .expected = NR_PHP_FRANKENPHP_RUN_CLASSIC_WORKER_ENV_SET},
      /* variables_order without S on 1.14.2: the known gap. */
      {.uri = "/index.php",
       .server_uri = NULL,
       .env = NULL,
       .expected = NR_PHP_FRANKENPHP_RUN_CLASSIC},
      /*
       * An env REQUEST_URI replaces $_SERVER's. Before 1.14.2 SG's URI still
       * decides, and from 1.14.2 neither URI has the shape.
       */
      {.uri = "worker.php",
       .server_uri = "/x",
       .env = "1",
       .expected = NR_PHP_FRANKENPHP_RUN_BOOTSTRAP},
      {.uri = "/index.php",
       .server_uri = "/x",
       .env = "1",
       .expected = NR_PHP_FRANKENPHP_RUN_CLASSIC_WORKER_ENV_SET},
      /* Only $_SERVER's has the shape. */
      {.uri = "/index.php",
       .server_uri = "x",
       .env = NULL,
       .expected = NR_PHP_FRANKENPHP_RUN_CLASSIC_NO_WORKER_ENV},
      /* Classic on 1.14.2, with and without FRANKENPHP_WORKER=1. */
      {.uri = "/index.php",
       .server_uri = "/blog?p=1",
       .env = NULL,
       .expected = NR_PHP_FRANKENPHP_RUN_CLASSIC},
      {.uri = "/index.php",
       .server_uri = "/blog?p=1",
       .env = "1",
       .expected = NR_PHP_FRANKENPHP_RUN_CLASSIC_WORKER_ENV_SET},
      /* An empty $_SERVER URI reads like none. */
      {.uri = "/index.php",
       .server_uri = "",
       .env = "1",
       .expected = NR_PHP_FRANKENPHP_RUN_CLASSIC_WORKER_ENV_SET},
      /* Either URI alone says so, whatever the other is. */
      {.uri = "worker.php",
       .server_uri = NULL,
       .env = "1",
       .expected = NR_PHP_FRANKENPHP_RUN_BOOTSTRAP},
      {.uri = "worker.php",
       .server_uri = "",
       .env = "1",
       .expected = NR_PHP_FRANKENPHP_RUN_BOOTSTRAP},
      {.uri = "*",
       .server_uri = "index.php",
       .env = "1",
       .expected = NR_PHP_FRANKENPHP_RUN_BOOTSTRAP},
  };
  size_t i;

  for (i = 0; i < sizeof(rows) / sizeof(rows[0]); i++) {
    char what[160];

    snprintf(what, sizeof(what), "classify_run(uri=%s, server=%s, env=%s)",
             NULL == rows[i].uri ? "NULL" : rows[i].uri,
             NULL == rows[i].server_uri ? "NULL" : rows[i].server_uri,
             NULL == rows[i].env ? "NULL" : rows[i].env);

    tlib_pass_if_int_equal(what, rows[i].expected,
                           nr_php_frankenphp_classify_run(
                               rows[i].uri, rows[i].server_uri, rows[i].env));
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
#if ZEND_MODULE_API_NO >= ZEND_8_6_X_API_NO
  char* log = nr_read_file_contents(zend_ini_string_literal("newrelic.logfile"),
                                    64 * 1024 * 1024);
#else
  char* log
      = nr_read_file_contents(INI_STR("newrelic.logfile"), 64 * 1024 * 1024);
#endif
  const char* cursor = log;
  size_t count = 0;

  while (NULL != (cursor = nr_strstr(cursor, text))) {
    count += 1;
    cursor += nr_strlen(text);
  }

  nr_free(log);
  return count;
}

#define TEN_XS "xxxxxxxxxx"
#define HUNDRED_XS \
  TEN_XS TEN_XS TEN_XS TEN_XS TEN_XS TEN_XS TEN_XS TEN_XS TEN_XS TEN_XS
/* An invalid value longer than the 256 bytes of NRP_CONFIG. */
#define LONG_INVALID_VALUE HUNDRED_XS HUNDRED_XS HUNDRED_XS

/*
 * Creates an engine for each value, so it has to run after the tests that
 * don't use an engine (see the comment at the top of the file).
 *
 * Each value is written after the = exactly as it would be in a php.ini, so
 * the unquoted ones go through the INI parser's keyword rewriting first: it
 * hands the handler "1" for on, yes and true, and an empty string for off, no,
 * false, none and null. An empty value is therefore off, not auto. A quoted
 * value reaches the handler as written.
 */
static void test_ini_worker_mode(void) {
  static const ini_row_t rows[] = {
      /* Not set anywhere: the default. */
      {NULL, NR_PHP_FRANKENPHP_SETTING_AUTO},
      /* An invalid value is refused, so the default stays, and the agent logs
         a warning, once, so that the administrator can see why. */
      {"maybe", NR_PHP_FRANKENPHP_SETTING_AUTO, 1},
      {"disabled", NR_PHP_FRANKENPHP_SETTING_AUTO, 1},
      /* The warning cuts a long value at NRP_CONFIG's 256 bytes. */
      {LONG_INVALID_VALUE, NR_PHP_FRANKENPHP_SETTING_AUTO, 1},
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
      /* Unquoted, off, no, false, none and null reach the handler as an empty
         value, which is off. */
      {"OFF", NR_PHP_FRANKENPHP_SETTING_OFF},
      {"no", NR_PHP_FRANKENPHP_SETTING_OFF},
      {"false", NR_PHP_FRANKENPHP_SETTING_OFF},
      {"none", NR_PHP_FRANKENPHP_SETTING_OFF},
      {"null", NR_PHP_FRANKENPHP_SETTING_OFF},
      /* The parser hands 0 over as "0", which is off too. */
      {"0", NR_PHP_FRANKENPHP_SETTING_OFF},
      /* Quoted, the words are off too. Refused, they would leave the default,
         auto, in place of what the configuration meant. */
      {"\"OFF\"", NR_PHP_FRANKENPHP_SETTING_OFF},
      {"\"false\"", NR_PHP_FRANKENPHP_SETTING_OFF},
      {"\"FALSE\"", NR_PHP_FRANKENPHP_SETTING_OFF},
      {"\"no\"", NR_PHP_FRANKENPHP_SETTING_OFF},
      {"\"none\"", NR_PHP_FRANKENPHP_SETTING_OFF},
      {"\"null\"", NR_PHP_FRANKENPHP_SETTING_OFF},
      {"\"NULL\"", NR_PHP_FRANKENPHP_SETTING_OFF},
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

    /*
     * Each refused value logs the warning once; a value the handler accepts,
     * the quoted words included, logs nothing.
     */
    snprintf(what, sizeof(what), "warnings for %s=%s",
             NR_PHP_FRANKENPHP_INI_WORKER_MODE,
             NULL == rows[i].value ? "(no line)" : rows[i].value);
    tlib_pass_if_size_t_equal(
        what, rows[i].warnings,
        log_count("Invalid " NR_PHP_FRANKENPHP_INI_WORKER_MODE " value"));

    if (0 < rows[i].warnings) {
      /* The same format and bound as the warning's. */
      char* warning = nr_formatf("Invalid " NR_PHP_FRANKENPHP_INI_WORKER_MODE
                                 " value " NRP_FMT "; using \"auto\" instead.",
                                 NRP_CONFIG(rows[i].value));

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
  test_log_once_across_threads();
  test_log_once_race_round_without_every_thread();
  test_classify_run();
  test_mode_for();
  test_version_metric_name();

  /* Last: they create engines. */
  test_ini_worker_mode();
  test_thread_state_is_per_thread();
#endif
}
