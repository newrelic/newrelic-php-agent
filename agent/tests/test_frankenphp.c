/*
 * Copyright 2026 New Relic Corporation. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Unit tests for FrankenPHP worker mode instrumentation (php_frankenphp.c).
 *
 * The tests register a fake frankenphp_handle_request. The fake copies the
 * real function (FrankenPHP v1.13.0, frankenphp.c) up to the point where
 * zend_call_function returns: argument parsing, the not-in-worker-mode throw
 * and the callback call. The agent's own code runs before the real function,
 * on the callback's frame, and after the real function returns, when it ends
 * the request's transaction. Many tests check when that transaction ends.
 *
 * The rest test the gate (php_frankenphp_gate.c) through the request
 * handling: how RINIT classifies a script run, which request_start_as() sets
 * up, the setting, and the FrankenPHP version, which engine_create_version()
 * sets, with the version and outcome metrics and the metric that says RINIT
 * missed a worker thread.
 *
 * Beyond the call itself, the fake models only what the agent can observe of
 * FrankenPHP's request handling:
 *   - the parts of request setup and teardown that the agent reads: the
 *     request method, reporting an uncaught exception and flushing the output;
 *   - the data that a transaction takes from the superglobals: the request
 *     URI, a queue start, a request parameter and, optionally, inbound
 *     distributed tracing, CAT and Synthetics headers;
 *   - user code that the bootstrap teardown runs inside the first call,
 *     after the agent's wrapper;
 *   - the wait for a request, before the callback is called.
 */
#include "tlib_php.h"

tlib_parallel_info_t parallel_info
    = {.suggested_nthreads = -1, .state_size = 0};

#if defined(ZTS) && ZEND_MODULE_API_NO >= ZEND_8_0_X_API_NO
#include "nr_attributes.h"
#include "nr_commands.h"
#include "nr_distributed_trace.h"
#include "nr_errors.h"
#include "nr_txn.h"
#include "php_agent.h"
#include "php_frankenphp.h"
#include "php_frankenphp_gate.h"
#include "php_globals.h"
#include "php_user_instrument.h"
#include "util_buffer.h"
#include "util_memory.h"
#include "util_obfuscate.h"
#include "util_object.h"
#include "util_string_pool.h"
#include "util_strings.h"
#include "util_text.h"

#include "zend_exceptions.h"
#include "ext/spl/spl_exceptions.h"

#include <unistd.h>

#define BOOTSTRAP_TXN_NAME "OtherTransaction/Custom/frankenphp/worker/bootstrap"
#define OUTSIDE_HANDLE_REQUEST_TXN_NAME \
  "OtherTransaction/Custom/" NR_PHP_FRANKENPHP_OUTSIDE_HANDLE_REQUEST_TXN_NAME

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

/* {{{ Transaction capture */

#define CAPTURE_MAX 16

typedef struct {
  char* name;
  int background;
  bool has_error;
  char* error_message;
  char* user_attributes;  /* JSON */
  char* agent_attributes; /* JSON */
  /* The names of the segments other than the root, each followed by "\n". */
  char* segment_names;
  /*
   * Whether something tried to change whether it is a background job after
   * its name was frozen.
   */
  bool background_change_prevented;
  /* The queue start taken from X-Request-Start, or 0 when there is none. */
  nrtime_t queue_start;
  /*
   * The names of the unscoped metrics that start with
   * FRANKENPHP_METRIC_PREFIX, joined with "\n".
   */
  char* frankenphp_metrics;
  /* The same metrics, each as "<name> <count>\n". */
  char* frankenphp_metric_counts;
  /* The duration, as every reader of the finished transaction gets it. */
  nrtime_t duration;
  /* The root segment's stop time, relative to the transaction's start. */
  nrtime_t root_stop;
  /* The largest stop time of a segment other than the root, or 0. */
  nrtime_t max_segment_stop;
  /*
   * The version of COMPOSER_TEST_PACKAGE in the transaction's packages, which
   * it has when it pulled the scan that seed_composer_scan() left, or NULL.
   */
  char* composer_package_version;
  /* The distributed trace's trace ID, and whether it took an inbound one. */
  char* trace_id;
  bool dt_inbound;
  /* Whether it is a Synthetics transaction. */
  bool synthetics;
  /* The decoded inbound X-NewRelic-ID, and the caller's guid, or NULL. */
  char* cat_client_cross_process_id;
  char* cat_inbound_guid;
} captured_txn_t;

#define FRANKENPHP_METRIC_PREFIX "Supportability/PHP/FrankenPHP/"

/* The version metric for the version that engine_create() gives the agent. */
#define VERSION_METRIC_1_13_1 NR_PHP_FRANKENPHP_METRIC_VERSION_PREFIX "1.13.1"

/* The package that seed_composer_scan() puts in the thread's scan. */
#define COMPOSER_TEST_PACKAGE "vendor/package"

static captured_txn_t captured[CAPTURE_MAX];
static size_t captured_count = 0;

/*
 * While this isn't 0, the capture hook still captures, then decrements it and
 * returns NR_FAILURE, as a failed send to the daemon does.
 */
static int capture_fail_count = 0;

typedef struct {
  const nrtxn_t* txn;
  nrbuf_t* names;
} segment_names_collector_t;

static nr_segment_iter_return_t collect_segment_name(nr_segment_t* segment,
                                                     void* userdata) {
  segment_names_collector_t* collector = (segment_names_collector_t*)userdata;
  const char* name;

  if (segment == collector->txn->segment_root) {
    return NR_SEGMENT_NO_POST_ITERATION_CALLBACK;
  }

  name = NRSAFESTR(nr_string_get(collector->txn->trace_strings, segment->name));
  nr_buffer_add(collector->names, name, nr_strlen(name));
  nr_buffer_add(collector->names, NR_PSTR("\n"));
  return NR_SEGMENT_NO_POST_ITERATION_CALLBACK;
}

static char* capture_segment_names(const nrtxn_t* txn) {
  segment_names_collector_t collector
      = {.txn = txn, .names = nr_buffer_create(256, 256)};
  char* names;

  nr_segment_iterate(txn->segment_root, collect_segment_name, &collector);
  names = nr_strndup((const char*)nr_buffer_cptr(collector.names),
                     nr_buffer_len(collector.names));
  nr_buffer_destroy(&collector.names);
  return names;
}

typedef struct {
  const nrtxn_t* txn;
  nrtime_t max_stop;
} segment_stop_collector_t;

static nr_segment_iter_return_t collect_segment_stop(nr_segment_t* segment,
                                                     void* userdata) {
  segment_stop_collector_t* collector = (segment_stop_collector_t*)userdata;

  if (segment != collector->txn->segment_root
      && segment->stop_time > collector->max_stop) {
    collector->max_stop = segment->stop_time;
  }
  return NR_SEGMENT_NO_POST_ITERATION_CALLBACK;
}

static nrtime_t capture_max_segment_stop(const nrtxn_t* txn) {
  segment_stop_collector_t collector = {.txn = txn, .max_stop = 0};

  nr_segment_iterate(txn->segment_root, collect_segment_stop, &collector);
  return collector.max_stop;
}

/*
 * Returns the names of the transaction's FrankenPHP metrics, joined with
 * "\n", and sets counts to the same metrics, each as "<name> <count>\n".
 */
static char* capture_frankenphp_metrics(const nrtxn_t* txn, char** counts) {
  nrbuf_t* buf = nr_buffer_create(256, 256);
  nrbuf_t* counts_buf = nr_buffer_create(256, 256);
  int size = nrm_table_size(txn->unscoped_metrics);
  char* names;
  int i;

  for (i = 0; i < size; i++) {
    const nrmetric_t* metric = nrm_get_metric(txn->unscoped_metrics, i);
    const char* name = nrm_get_name(txn->unscoped_metrics, metric);
    char* line;

    if (0 != nr_strncmp(name, NR_PSTR(FRANKENPHP_METRIC_PREFIX))) {
      continue;
    }
    if (nr_buffer_len(buf) > 0) {
      nr_buffer_add(buf, NR_PSTR("\n"));
    }
    nr_buffer_add(buf, name, nr_strlen(name));

    line = nr_formatf("%s " NR_TIME_FMT "\n", name, nrm_count(metric));
    nr_buffer_add(counts_buf, line, nr_strlen(line));
    nr_free(line);
  }

  names = nr_strndup((const char*)nr_buffer_cptr(buf), nr_buffer_len(buf));
  *counts = nr_strndup((const char*)nr_buffer_cptr(counts_buf),
                       nr_buffer_len(counts_buf));
  nr_buffer_destroy(&buf);
  nr_buffer_destroy(&counts_buf);
  return names;
}

static nr_status_t capture_txndata_tx(const nrtxn_t* txn) {
  if (captured_count < CAPTURE_MAX) {
    captured_txn_t* c = &captured[captured_count];
    nrobj_t* attrs = nr_attributes_user_to_obj(txn->attributes,
                                               NR_ATTRIBUTE_DESTINATION_ALL);
    nrobj_t* agent_attrs = nr_attributes_agent_to_obj(
        txn->attributes, NR_ATTRIBUTE_DESTINATION_ALL);

    c->name = nr_strdup(txn->name);
    c->background = txn->status.background;
    c->has_error = (NULL != txn->error);
    c->error_message = nr_strdup(nr_error_get_message(txn->error));
    c->user_attributes = nro_to_json(attrs);
    c->agent_attributes = nro_to_json(agent_attrs);
    c->segment_names = capture_segment_names(txn);
    c->background_change_prevented
        = (NULL
           != nrm_find(txn->unscoped_metrics,
                       "Supportability/background_status_change_prevented"));
    c->queue_start = txn->status.http_x_start;
    c->frankenphp_metrics
        = capture_frankenphp_metrics(txn, &c->frankenphp_metric_counts);
    c->duration = nr_txn_duration(txn);
    c->root_stop = txn->segment_root->stop_time;
    c->max_segment_stop = capture_max_segment_stop(txn);
    {
      nr_php_package_t* package = nr_php_packages_get_package(
          txn->php_packages, COMPOSER_TEST_PACKAGE);

      c->composer_package_version
          = (NULL == package) ? NULL : nr_strdup(package->package_version);
    }
    c->trace_id
        = nr_strdup(nr_distributed_trace_get_trace_id(txn->distributed_trace));
    c->dt_inbound = nr_distributed_trace_inbound_is_set(txn->distributed_trace);
    c->synthetics = (NULL != txn->synthetics);
    /* nr_strdup() would make NULL "". */
    c->cat_client_cross_process_id
        = (NULL == txn->cat.client_cross_process_id)
              ? NULL
              : nr_strdup(txn->cat.client_cross_process_id);
    c->cat_inbound_guid = (NULL == txn->cat.inbound_guid)
                              ? NULL
                              : nr_strdup(txn->cat.inbound_guid);
    nro_delete(attrs);
    nro_delete(agent_attrs);
  }
  captured_count += 1;

  if (capture_fail_count > 0) {
    capture_fail_count -= 1;
    return NR_FAILURE;
  }
  return NR_SUCCESS;
}

static void capture_reset(void) {
  size_t i;

  for (i = 0; i < CAPTURE_MAX; i++) {
    nr_free(captured[i].name);
    nr_free(captured[i].error_message);
    nr_free(captured[i].user_attributes);
    nr_free(captured[i].agent_attributes);
    nr_free(captured[i].segment_names);
    nr_free(captured[i].frankenphp_metrics);
    nr_free(captured[i].frankenphp_metric_counts);
    nr_free(captured[i].composer_package_version);
    nr_free(captured[i].trace_id);
    nr_free(captured[i].cat_client_cross_process_id);
    nr_free(captured[i].cat_inbound_guid);
  }
  nr_memset(captured, 0, sizeof(captured));
  captured_count = 0;
  capture_fail_count = 0;
}

/* Whether the captured segment names include the given name. */
static bool segment_names_have(const char* segment_names, const char* name) {
  char* haystack = nr_formatf("\n%s", NRBLANKSTR(segment_names));
  char* needle = nr_formatf("\n%s\n", name);
  bool found = (NULL != nr_strstr(haystack, needle));

  nr_free(haystack);
  nr_free(needle);
  return found;
}

/* Whether the captured transaction carries the given FrankenPHP metric. */
static bool carries_metric(const captured_txn_t* c, const char* metric) {
  char* haystack = nr_formatf("\n%s\n", NRBLANKSTR(c->frankenphp_metrics));
  char* needle = nr_formatf("\n%s\n", metric);
  bool found = (NULL != nr_strstr(haystack, needle));

  nr_free(haystack);
  nr_free(needle);
  return found;
}

static void pass_if_carries(const char* msg,
                            const captured_txn_t* c,
                            const char* metric) {
  tlib_pass_if_true(msg, carries_metric(c, metric), "metrics=%s",
                    NRSAFESTR(c->frankenphp_metrics));
}

static void pass_if_lacks(const char* msg,
                          const captured_txn_t* c,
                          const char* metric) {
  tlib_pass_if_false(msg, carries_metric(c, metric), "metrics=%s",
                     NRSAFESTR(c->frankenphp_metrics));
}

/* Passes if the captured transaction counts the given metric exactly once. */
static void pass_if_carries_once(const char* msg,
                                 const captured_txn_t* c,
                                 const char* metric) {
  char* haystack = nr_formatf("\n%s", NRBLANKSTR(c->frankenphp_metric_counts));
  char* needle = nr_formatf("\n%s 1\n", metric);

  tlib_pass_if_true(msg, NULL != nr_strstr(haystack, needle), "counts=%s",
                    NRSAFESTR(c->frankenphp_metric_counts));
  nr_free(haystack);
  nr_free(needle);
}

/*
 * How many of the captured transaction's metrics start with the prefix. A
 * prefix that ends in / counts the names under it.
 */
static size_t metrics_under(const captured_txn_t* c, const char* prefix) {
  char* haystack = nr_formatf("\n%s", NRBLANKSTR(c->frankenphp_metrics));
  char* needle = nr_formatf("\n%s", prefix);
  const char* cursor = haystack;
  size_t count = 0;

  while (NULL != (cursor = nr_strstr(cursor, needle))) {
    count += 1;
    cursor += nr_strlen(needle);
  }

  nr_free(haystack);
  nr_free(needle);
  return count;
}
/* }}} */

/* {{{ Fake frankenphp_handle_request */

typedef enum {
  FAKE_RETURN_ONLY,      /* parse the argument, return fake.return_value */
  FAKE_CALL,             /* parse the argument, call the callback once */
  FAKE_CALL_AND_FINISH,  /* as FAKE_CALL, as a web request that the fake
                            then finishes as FrankenPHP does */
  FAKE_THROW_NOT_WORKER, /* parse the argument, throw as outside worker mode */
  FAKE_CALL_WITH_REQUEST_DATA, /* as FAKE_CALL, with the request data that
                                  FrankenPHP puts in the superglobals */
} fake_mode_t;

#define FAKE_MAX_CALLS 8

typedef struct {
  bool txn_is_null;
  size_t captured;
  bool requests_started;
  nr_php_frankenphp_thread_role_t role;
} fake_observation_t;

static struct {
  fake_mode_t mode;
  bool return_value;
  bool pass_arg;
  int entered;
  fake_observation_t on_entry[FAKE_MAX_CALLS];
  fake_observation_t after_call[FAKE_MAX_CALLS];
  bool exception_after_call[FAKE_MAX_CALLS];
  /*
   * How long a call that calls the callback sleeps first, in microseconds, as
   * FrankenPHP blocks in waitForWorkerRequest until a request comes.
   */
  useconds_t wait_us;
  /*
   * The open transaction's relative time just before that sleep, which is
   * after the agent's wrapper ran.
   */
  nrtime_t before_wait;
  /*
   * PHP code that a call that calls the callback runs first, or NULL. On the
   * first call FrankenPHP shuts the bootstrap's request down before it waits
   * for a request, and that can run user code, such as a session save
   * handler, after the agent's wrapper ran.
   */
  const char* code_before_call;
  /*
   * Whether FAKE_CALL_WITH_REQUEST_DATA also gives the request inbound
   * distributed tracing, CAT and Synthetics headers.
   */
  bool inbound_headers;
} fake;

static void fake_reset(fake_mode_t mode) {
  nr_memset(&fake, 0, sizeof(fake));
  fake.mode = mode;
  fake.return_value = true;
}

static void fake_observe(fake_observation_t* observation) {
  observation->txn_is_null = (NULL == NRPRG(txn));
  observation->captured = captured_count;
  observation->requests_started = nr_php_frankenphp_requests_started();
  observation->role = nr_php_frankenphp_thread_role();
}

/*
 * Makes the request a web request. FrankenPHP registers the request's server
 * variables before calling the callback; without REQUEST_METHOD the agent
 * makes the transaction a background job, which records no response
 * attributes.
 */
static void fake_start_web_request(void) {
  php_register_variable("REQUEST_METHOD", "GET",
                        &PG(http_globals)[TRACK_VARS_SERVER]);
}

/*
 * The encoding key and a trusted account in the connect reply that tlib_php.c
 * gives the app, which the agent decodes and checks inbound CAT and
 * Synthetics headers with.
 */
#define INBOUND_ENCODING_KEY "d67afc830dab717fd163bfcb0b8b88423e9a1a3b"
#define INBOUND_TRUSTED_ACCOUNT "204549"

#define INBOUND_TRACE_ID "74be672b84ddc4e4b28be285632bbc0a"
#define INBOUND_TRACEPARENT "00-" INBOUND_TRACE_ID "-27ddd2d8890283b4-01"
#define INBOUND_CAT_ID INBOUND_TRUSTED_ACCOUNT "#1234"
#define INBOUND_CAT_GUID "0123456789ABCDEF"

/* Registers the server variable with the value encoded as an inbound header. */
static void fake_register_encoded_header(const char* name, const char* value) {
  char* encoded = nr_obfuscate(value, INBOUND_ENCODING_KEY, 0);

  php_register_variable(name, encoded, &PG(http_globals)[TRACK_VARS_SERVER]);
  nr_free(encoded);
}

/*
 * Gives the request a W3C traceparent, CAT's X-NewRelic-ID and
 * X-NewRelic-Transaction, and a Synthetics header, each of which a
 * transaction begun while the request is in progress accepts.
 */
static void fake_register_inbound_headers(void) {
  php_register_variable("HTTP_TRACEPARENT", INBOUND_TRACEPARENT,
                        &PG(http_globals)[TRACK_VARS_SERVER]);
  fake_register_encoded_header("HTTP_X_NEWRELIC_ID", INBOUND_CAT_ID);
  fake_register_encoded_header("HTTP_X_NEWRELIC_TRANSACTION",
                               "[\"" INBOUND_CAT_GUID
                               "\",false,\"FEDCBA9876543210\",\"12345678\"]");
  fake_register_encoded_header("HTTP_X_NEWRELIC_SYNTHETICS",
                               "[1," INBOUND_TRUSTED_ACCOUNT
                               ",\"resource\",\"job\",\"monitor\"]");
}

/*
 * Gives the request the data a transaction takes from the superglobals: the
 * request URI and the X-Request-Start header in $_SERVER, and a request
 * parameter in $_REQUEST. The parameter is the number of the call, 1 for the
 * first, so that the data of one request differ from the next one's.
 * FrankenPHP resets the superglobals for each request before it calls the
 * callback:
 * https://github.com/php/frankenphp/blob/v1.11.2/frankenphp.c#L474
 * and they keep the request's values after the call. Without this, tlib's
 * $_SERVER holds only the environment. X-Request-Start is in microseconds, as
 * nr_get_time() returns it, which is one of the forms the agent parses.
 */
static void fake_register_request_data(void) {
  char* x_request_start = nr_formatf("t=" NR_TIME_FMT, nr_get_time());
  char* id = nr_formatf("%d", fake.entered);
  char* request_uri = nr_formatf("/r?id=%s", id);
  zval request;

  php_register_variable("REQUEST_URI", request_uri,
                        &PG(http_globals)[TRACK_VARS_SERVER]);
  php_register_variable("HTTP_X_REQUEST_START", x_request_start,
                        &PG(http_globals)[TRACK_VARS_SERVER]);
  nr_free(request_uri);
  nr_free(x_request_start);

  array_init(&request);
  add_assoc_string(&request, "id", id);
  zend_hash_str_update(&EG(symbol_table), ZEND_STRL("_REQUEST"), &request);
  nr_free(id);

  if (fake.inbound_headers) {
    fake_register_inbound_headers();
  }
}

/*
 * Finishes the request as FrankenPHP v1.13.0 does once zend_call_function
 * returns: it reports a pending exception, then flushes every output buffer
 * (frankenphp.c#L901-L921, #L513-L519). Reporting an uncaught exception sets
 * the status to 500 only with display_errors off and headers not yet sent,
 * which tlib's engine doesn't have, so the fake sets it.
 */
static void fake_finish_request(void) {
  zend_object* exception = EG(exception);

  if (NULL != exception && !zend_is_unwind_exit(exception)
      && !zend_is_graceful_exit(exception)) {
    SG(sapi_headers).http_response_code = 500;
    zend_exception_error(exception, E_ERROR);
  }
  php_output_end_all();
}

ZEND_BEGIN_ARG_WITH_RETURN_TYPE_INFO_EX(arginfo_frankenphp_handle_request,
                                        0,
                                        1,
                                        _IS_BOOL,
                                        0)
ZEND_ARG_TYPE_INFO(0, callback, IS_CALLABLE, 0)
ZEND_END_ARG_INFO()

/*
 * Mirrors frankenphp_handle_request() from FrankenPHP v1.13.0 up to the
 * return of zend_call_function:
 * https://github.com/php/frankenphp/blob/v1.13.0/frankenphp.c#L841-L892
 * and, in FAKE_CALL_AND_FINISH mode, what it does after that.
 * The real function parses with Z_PARAM_FUNC; "f" raises the same TypeError
 * and ArgumentCountError.
 */
static ZEND_FUNCTION(frankenphp_handle_request) {
  zend_fcall_info fci;
  zend_fcall_info_cache fcc;
  int call = fake.entered;

  fake.entered += 1;
  if (call < FAKE_MAX_CALLS) {
    fake_observe(&fake.on_entry[call]);
  }

  if (FAILURE == zend_parse_parameters(ZEND_NUM_ARGS(), "f", &fci, &fcc)) {
    RETURN_THROWS();
  }

  if (FAKE_THROW_NOT_WORKER == fake.mode) {
    zend_throw_exception(
        spl_ce_RuntimeException,
        "frankenphp_handle_request() called while not in worker mode", 0);
    RETURN_THROWS();
  }

  if (FAKE_CALL == fake.mode || FAKE_CALL_AND_FINISH == fake.mode
      || FAKE_CALL_WITH_REQUEST_DATA == fake.mode) {
    zval retval;
    zval arg;

    if (NULL != fake.code_before_call) {
      tlib_php_request_eval(fake.code_before_call);
    }

    /*
     * FrankenPHP waits for a request before it sets the request up and calls
     * the callback.
     */
    fake.before_wait = nr_txn_now_rel(NRPRG(txn));
    if (fake.wait_us > 0) {
      usleep(fake.wait_us);
    }

    if (FAKE_CALL_AND_FINISH == fake.mode) {
      fake_start_web_request();
    }
    if (FAKE_CALL_WITH_REQUEST_DATA == fake.mode) {
      fake_register_request_data();
    }

    ZVAL_UNDEF(&retval);
    ZVAL_STRING(&arg, "fake-arg");
    fci.size = sizeof(fci);
    fci.retval = &retval;
    fci.params = fake.pass_arg ? &arg : NULL;
    fci.param_count = fake.pass_arg ? 1 : 0;

    if (SUCCESS == zend_call_function(&fci, &fcc)
        && IS_UNDEF != Z_TYPE(retval)) {
      zval_ptr_dtor(&retval);
    }
    zval_ptr_dtor(&arg);

    if (call < FAKE_MAX_CALLS) {
      fake_observe(&fake.after_call[call]);
      fake.exception_after_call[call] = (NULL != EG(exception));
    }

    /*
     * FAKE_CALL leaves EG(exception) alone, for the test to see the agent's
     * state when zend_call_function returns.
     */
    if (FAKE_CALL_AND_FINISH == fake.mode) {
      fake_finish_request();
    }
    RETURN_TRUE;
  }

  RETURN_BOOL(fake.return_value);
}

static const zend_function_entry fake_frankenphp_functions[]
    = {ZEND_FE(frankenphp_handle_request, arginfo_frankenphp_handle_request)
           ZEND_FE_END};
/* }}} */

/* {{{ Helpers */

#define CASE_COUNT(cases) (sizeof(cases) / sizeof((cases)[0]))

/*
 * Creates an engine with the fake registered and transactions captured. The
 * test SAPI registers the fake at module startup, where FrankenPHP registers
 * the real one (through its own module entry); the agent then wraps it at the
 * first RINIT (nr_php_late_initialization) like any other internal function.
 * Registering it after startup instead leaves it with engine state no real
 * function has, and calling it crashes the engine.
 */
static void engine_create_version(const char* extra_ini, const char* version) {
  char* ini = nr_formatf("%s%s", ENGINE_TEST_INI, NRBLANKSTR(extra_ini));

  tlib_php_engine_create_ex(ini, fake_frankenphp_functions);
  nr_free(ini);

  /*
   * The engine's SAPI is embed, so MINIT took the process for something else.
   * Say what the agent would have read from FrankenPHP at MINIT, as a server
   * reload does when it runs MINIT again.
   */
  nr_php_frankenphp_set_process_info("frankenphp", version);
  nr_cmd_txndata_hook = capture_txndata_tx;
  capture_reset();
  fake_reset(FAKE_RETURN_ONLY);
}

static void engine_create(const char* extra_ini) {
  engine_create_version(extra_ini, "v1.13.1");
}

static void engine_destroy(void) {
  tlib_php_engine_destroy();
  capture_reset();
}

/*
 * The kinds of script run the agent has to tell apart at RINIT. Each sets the
 * two signals it reads: the request URI, which has no leading slash for a
 * worker bootstrap, in $_SERVER and before 1.14.2 in SG too, and has one for an
 * HTTP request, and the FRANKENPHP_WORKER environment variable, which is 1 on
 * a worker thread.
 *
 * FrankenPHP gives the URI twice, in SG(request_info).request_uri and in
 * $_SERVER['REQUEST_URI']. Before 1.14.2 a worker bootstrap's two are the
 * same, and so are a request's when Caddy doesn't rewrite it. When it does,
 * SG's is the rewritten URI and $_SERVER's the original one, which doesn't
 * change the classification. The kinds without a version in their name set
 * both to the URI shown. From 1.14.2 SG's is SCRIPT_NAME + PATH_INFO, which
 * the _V1142 kinds set apart from $_SERVER's.
 */
typedef enum {
  RUN_WORKER_BOOTSTRAP,       /* worker.php, FRANKENPHP_WORKER=1 */
  RUN_CLASSIC,                /* /index.php, variable unset */
  RUN_CLASSIC_WORKER_ENV_SET, /* /index.php, FRANKENPHP_WORKER=1 */
  RUN_BOOTSTRAP_URI_NO_ENV,   /* worker.php, variable unset */
  RUN_NO_SIGNALS,             /* no request URI, variable unset */
  /* SG /index.php, $_SERVER index.php, FRANKENPHP_WORKER=1 */
  RUN_WORKER_BOOTSTRAP_V1142,
  /* SG /index.php, $_SERVER /blog, FRANKENPHP_WORKER=1 */
  RUN_CLASSIC_WORKER_ENV_SET_V1142
} run_kind_t;

/*
 * Starts a request with the given SG(request_info).request_uri,
 * $_SERVER['REQUEST_URI'] and FRANKENPHP_WORKER value, any of which may be
 * NULL, with an empty capture and the fake in the given mode.
 *
 * Everything is set before tlib_php_request_start(). RINIT forces $_SERVER,
 * and the embed SAPI builds it from the process environment only
 * (php_embed_register_variables):
 * https://github.com/php/php-src/blob/php-8.3.37/sapi/embed/php_embed.c#L114-L117
 * So $_SERVER's REQUEST_URI and FRANKENPHP_WORKER go in through setenv().
 * Neither SAPI.c nor main.c writes SG(request_info).request_uri, so the test
 * owns it.
 */
static void request_start_with_uris(char* uri,
                                    const char* server_uri,
                                    const char* worker_env,
                                    fake_mode_t mode) {
  capture_reset();
  fake_reset(mode);
  SG(request_info).request_uri = uri;
  if (NULL != server_uri) {
    setenv("REQUEST_URI", server_uri, 1);
  } else {
    unsetenv("REQUEST_URI");
  }
  if (NULL != worker_env) {
    setenv("FRANKENPHP_WORKER", worker_env, 1);
  } else {
    unsetenv("FRANKENPHP_WORKER");
  }
  tlib_php_request_start();
}

/* As request_start_with_uris, for a request that has a method. */
static void request_start_web_with_uris(char* uri,
                                        const char* server_uri,
                                        const char* worker_env,
                                        fake_mode_t mode) {
  setenv("REQUEST_METHOD", "GET", 1);
  request_start_with_uris(uri, server_uri, worker_env, mode);
}

/*
 * As request_start_with_uris, with the same URI in SG and in $_SERVER, as for
 * a worker bootstrap before FrankenPHP 1.14.2, and for a request that Caddy
 * doesn't rewrite.
 */
static void request_start_with_signals(char* uri,
                                       const char* worker_env,
                                       fake_mode_t mode) {
  request_start_with_uris(uri, uri, worker_env, mode);
}

/*
 * Starts a request that looks like the given kind of run, with an empty
 * capture and the fake in the given mode.
 */
static void request_start_as(run_kind_t kind, fake_mode_t mode) {
  char* uri = NULL;
  const char* worker_env = NULL;

  switch (kind) {
    case RUN_WORKER_BOOTSTRAP:
      uri = "worker.php";
      worker_env = "1";
      break;
    case RUN_CLASSIC:
      uri = "/index.php";
      break;
    case RUN_CLASSIC_WORKER_ENV_SET:
      uri = "/index.php";
      worker_env = "1";
      break;
    case RUN_BOOTSTRAP_URI_NO_ENV:
      uri = "worker.php";
      break;
    case RUN_NO_SIGNALS:
      break;
    case RUN_WORKER_BOOTSTRAP_V1142:
      request_start_with_uris("/index.php", "index.php", "1", mode);
      return;
    case RUN_CLASSIC_WORKER_ENV_SET_V1142:
      request_start_with_uris("/index.php", "/blog", "1", mode);
      return;
  }

  request_start_with_signals(uri, worker_env, mode);
}

/*
 * As request_start_as, for a request that has a method. tlib's transactions
 * are background jobs unless REQUEST_METHOD is set, because the agent takes a
 * request that has argv and no REQUEST_METHOD for a script run from the
 * command line. A test that asserts that a transaction is a background job,
 * or that it keeps its type, has to start the request with this, or the
 * assertion passes without the code under test. FrankenPHP's dummy bootstrap
 * request is a GET too.
 */
static void request_start_web_as(run_kind_t kind, fake_mode_t mode) {
  setenv("REQUEST_METHOD", "GET", 1);
  request_start_as(kind, mode);
}

/* Starts a request that looks like a worker bootstrap. */
static void request_start(fake_mode_t mode) {
  request_start_as(RUN_WORKER_BOOTSTRAP, mode);
}

/* Ends the request, and takes away what request_start_as set up. */
static void request_end(void) {
  tlib_php_request_end();
  SG(request_info).request_uri = NULL;
  unsetenv("REQUEST_URI");
  unsetenv("FRANKENPHP_WORKER");
  unsetenv("REQUEST_METHOD");
}

/*
 * The wraprec of the callable the PHP expression evaluates to. Only for
 * callables that are user functions: nr_php_get_wraprec reads op_array
 * fields.
 */
static nruserfn_t* wraprec_of(const char* expr) {
  zval* callable = tlib_php_request_eval_expr(expr);
  nruserfn_t* wr = nr_php_get_wraprec(nr_php_zval_to_function(callable));

  nr_php_zval_free(&callable);
  return wr;
}

static bool wraprec_has_custom_handlers(const nruserfn_t* wr) {
  return NULL != wr && NULL != wr->fcall_handlers.begin
         && NULL != wr->fcall_handlers.end;
}

/* Passes if the PHP expression evaluates to the expected string. */
static void pass_if_php_string(const char* msg,
                               const char* expected,
                               const char* expr) {
  zval* value = tlib_php_request_eval_expr(expr);

  tlib_pass_if_str_equal(
      msg, expected,
      (NULL != value && IS_STRING == Z_TYPE_P(value)) ? Z_STRVAL_P(value)
                                                       : "<not a string>");
  nr_php_zval_free(&value);
}

/* Passes if the PHP expression evaluates to the expected boolean. */
static void pass_if_php_bool(const char* msg, bool expected, const char* expr) {
  zval* value = tlib_php_request_eval_expr(expr);

  tlib_pass_if_zval_is_bool_value(msg, expected, value);
  nr_php_zval_free(&value);
}

/*
 * How many times the text appears in the agent's log. tlib gives each engine
 * a new log file, so this counts what the current engine logged.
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

/* An INI line that sets the worker mode setting. */
#define WORKER_MODE_INI(value) NR_PHP_FRANKENPHP_INI_WORKER_MODE "=" value "\n"

/* Why a FrankenPHP version is unsupported, which the warning's text follows. */
typedef enum {
  UNSUPPORTED_IN_RANGE,   /* v1.2.4 to v1.11.1: force would instrument it */
  UNSUPPORTED_UNREADABLE, /* not X.Y.Z: force would instrument it */
  UNSUPPORTED_NO_VERSION, /* NULL or empty: force would instrument it */
  UNSUPPORTED_BELOW_FLOOR /* below v1.2.4: force doesn't help */
} unsupported_reason_t;

/*
 * The warning that a worker thread runs on a FrankenPHP version the setting
 * doesn't allow. The version is the one as read, and is ignored when the
 * reason is that there is none. The setting is ignored below the floor.
 */
static char* unsupported_warning_text(unsupported_reason_t reason,
                                      const char* version,
                                      const char* setting) {
  switch (reason) {
    case UNSUPPORTED_IN_RANGE:
      return nr_formatf("FrankenPHP '%s'" NR_PHP_FRANKENPHP_LOG_UNSUPPORTED
                            NR_PHP_FRANKENPHP_LOG_WITH_SETTING
                        "%s" NR_PHP_FRANKENPHP_LOG_NO_TRANSACTIONS
                            NR_PHP_FRANKENPHP_LOG_FORCE_HINT,
                        version, setting);
    case UNSUPPORTED_UNREADABLE:
      return nr_formatf("FrankenPHP '%s'" NR_PHP_FRANKENPHP_LOG_UNREADABLE
                            NR_PHP_FRANKENPHP_LOG_WITH_SETTING
                        "%s" NR_PHP_FRANKENPHP_LOG_NO_TRANSACTIONS
                            NR_PHP_FRANKENPHP_LOG_FORCE_HINT,
                        version, setting);
    case UNSUPPORTED_NO_VERSION:
      return nr_formatf(NR_PHP_FRANKENPHP_LOG_NO_VERSION
                            NR_PHP_FRANKENPHP_LOG_WITH_SETTING
                        "%s" NR_PHP_FRANKENPHP_LOG_NO_TRANSACTIONS
                            NR_PHP_FRANKENPHP_LOG_FORCE_HINT,
                        setting);
    case UNSUPPORTED_BELOW_FLOOR:
      return nr_formatf("FrankenPHP '%s'" NR_PHP_FRANKENPHP_LOG_BELOW_FLOOR
                            NR_PHP_FRANKENPHP_LOG_NO_TRANSACTIONS,
                        version);
  }

  return nr_strdup("");
}

/*
 * Passes if the warning for the reason was logged the given number of times,
 * in whole.
 */
static void pass_if_unsupported_warnings(const char* msg,
                                         size_t expected,
                                         unsupported_reason_t reason,
                                         const char* version,
                                         const char* setting) {
  char* warning = unsupported_warning_text(reason, version, setting);

  tlib_pass_if_size_t_equal(msg, expected, log_count(warning));
  nr_free(warning);
}

/*
 * Passes if the warning that a worker thread runs on a FrankenPHP version that
 * worker_mode=force instruments although it is unsupported, naming the version
 * as read, was logged the given number of times.
 */
static void pass_if_forced_warnings(const char* msg,
                                    size_t expected,
                                    const char* version) {
  char* warning = nr_formatf(
      "FrankenPHP '%s' isn't supported in worker mode; "
      "with " NR_PHP_FRANKENPHP_INI_WORKER_MODE
      "=force the agent instruments "
      "it anyway",
      version);

  tlib_pass_if_size_t_equal(msg, expected, log_count(warning));
  nr_free(warning);
}

/*
 * What is logged, at warning, once per MINIT, when worker_mode=on is read as
 * auto: the whole line after the log's timestamp, pid and tid.
 */
#define ON_MEANS_AUTO_WARNING                                             \
  "warning: " NR_PHP_FRANKENPHP_INI_WORKER_MODE                           \
  "=on (or 1, true, yes) is read as auto; set it to force to instrument " \
  "FrankenPHP versions the agent doesn't support\n"

/*
 * Whether the metric that says RINIT took a worker thread for classic mode is
 * pending on the thread.
 */
static bool detected_late_pending(void) {
  return 0
         != (nr_php_frankenphp_thread_pending_metrics()
             & NR_PHP_FRANKENPHP_PENDING_DETECTED_LATE);
}

/*
 * The warning that RINIT took a worker thread for classic mode, for a run
 * with a worker script's URI and without FRANKENPHP_WORKER.
 */
#define DETECTED_LATE_WARNING                                            \
  "RINIT took a FrankenPHP worker thread for classic mode (a worker "    \
  "script's URI without FRANKENPHP_WORKER=1, request URI 'worker.php', " \
  "$_SERVER['REQUEST_URI'] 'worker.php')"

/* The info line for FRANKENPHP_WORKER=1 on a URI that isn't a worker's. */
#define WORKER_ENV_SET_INFO                                                  \
  "info: FRANKENPHP_WORKER is 1 for a request that isn't a worker script's " \
  "bootstrap; the agent takes it for classic mode\n"

/*
 * The info line for a worker script's URI without FRANKENPHP_WORKER, to fill
 * with the SG and the $_SERVER request URI.
 */
#define NO_WORKER_ENV_INFO_FORMAT                                            \
  "info: a request URI looks like a worker script's (request URI '%s', "     \
  "$_SERVER['REQUEST_URI'] '%s'), but FRANKENPHP_WORKER isn't 1; the agent " \
  "takes the script run for classic mode\n"
/* }}} */

/*
 * Harness check: the fake is in the function table, the agent wrapped it at
 * the first RINIT, and PHP code reaches it.
 */
static void test_harness_fake_is_wrapped_and_reachable(void) {
  zend_function* func = NULL;
  zval* rv = NULL;

  engine_create("");
  request_start(FAKE_RETURN_ONLY);

  func = nr_php_find_function("frankenphp_handle_request");
  tlib_pass_if_not_null("fake is in the function table", func);
  tlib_pass_if_true("the agent replaced the fake's handler",
                    NULL != func
                        && zif_frankenphp_handle_request
                               != func->internal_function.handler,
                    "frankenphp_handle_request was not wrapped");

  rv = tlib_php_request_eval_expr("frankenphp_handle_request(function () {})");
  tlib_pass_if_int_equal("fake entered once", 1, fake.entered);
  tlib_pass_if_zval_is_bool_true("fake's return value reaches PHP", rv);
  nr_php_zval_free(&rv);

  request_end();
  engine_destroy();
}

/*
 * $_SERVER['REQUEST_URI'], or 'unset': pass_if_php_string would give
 * <not a string> for a key that isn't there.
 */
#define SERVER_REQUEST_URI_EXPR \
  "isset($_SERVER['REQUEST_URI']) ? $_SERVER['REQUEST_URI'] : 'unset'"

/*
 * Harness check: a request started as a worker bootstrap has both signals the
 * gate reads, the environment variable in $_SERVER, and request_end takes
 * them away again.
 */
static void test_harness_worker_bootstrap_signals(void) {
  engine_create("");
  request_start_as(RUN_WORKER_BOOTSTRAP, FAKE_RETURN_ONLY);

  tlib_pass_if_int_equal("the process reads as FrankenPHP", 1,
                         NR_PHP_PROCESS_GLOBALS(is_frankenphp));
  tlib_pass_if_str_equal("the process has a FrankenPHP version", "v1.13.1",
                         NR_PHP_PROCESS_GLOBALS(frankenphp_version));
  pass_if_php_string("the variable reaches $_SERVER", "1",
                     "$_SERVER['FRANKENPHP_WORKER']");
  tlib_pass_if_str_equal("the request URI is the worker script", "worker.php",
                         SG(request_info).request_uri);
  pass_if_php_string("$_SERVER has the worker script's URI too", "worker.php",
                     SERVER_REQUEST_URI_EXPR);

  request_end();
  tlib_pass_if_null("request_end clears the request URI",
                    SG(request_info).request_uri);
  tlib_pass_if_null("request_end unsets the variable",
                    getenv("FRANKENPHP_WORKER"));
  tlib_pass_if_null("request_end unsets REQUEST_URI", getenv("REQUEST_URI"));
  engine_destroy();
}

/*
 * Harness check: each kind of run has its own signals, and the web variant
 * adds a request method that the plain one doesn't have, and that doesn't
 * outlive the request.
 */
static void test_harness_run_kinds(void) {
  static const struct {
    run_kind_t kind;
    const char* name;
    const char* uri;
    const char* server_uri;
    const char* worker_env;
  } kinds[] = {
      {.kind = RUN_WORKER_BOOTSTRAP,
       .name = "worker bootstrap",
       .uri = "worker.php",
       .server_uri = "worker.php",
       .worker_env = "1"},
      {.kind = RUN_CLASSIC,
       .name = "classic",
       .uri = "/index.php",
       .server_uri = "/index.php",
       .worker_env = "unset"},
      {.kind = RUN_CLASSIC_WORKER_ENV_SET,
       .name = "classic with the variable",
       .uri = "/index.php",
       .server_uri = "/index.php",
       .worker_env = "1"},
      {.kind = RUN_BOOTSTRAP_URI_NO_ENV,
       .name = "bootstrap URI without the variable",
       .uri = "worker.php",
       .server_uri = "worker.php",
       .worker_env = "unset"},
      {.kind = RUN_NO_SIGNALS,
       .name = "no signals",
       .uri = NULL,
       .server_uri = "unset",
       .worker_env = "unset"},
      {.kind = RUN_WORKER_BOOTSTRAP_V1142,
       .name = "1.14.2 worker bootstrap",
       .uri = "/index.php",
       .server_uri = "index.php",
       .worker_env = "1"},
      {.kind = RUN_CLASSIC_WORKER_ENV_SET_V1142,
       .name = "1.14.2 classic with the variable",
       .uri = "/index.php",
       .server_uri = "/blog",
       .worker_env = "1"},
  };
  const char* method_expr
      = "isset($_SERVER['REQUEST_METHOD']) ? $_SERVER['REQUEST_METHOD'] "
        ": 'unset'";
  size_t i;

  engine_create("");

  for (i = 0; i < sizeof(kinds) / sizeof(kinds[0]); i++) {
    char msg[128];

    request_start_as(kinds[i].kind, FAKE_RETURN_ONLY);

    snprintf(msg, sizeof(msg), "%s: the request URI", kinds[i].name);
    tlib_pass_if_str_equal(msg, kinds[i].uri, SG(request_info).request_uri);
    snprintf(msg, sizeof(msg), "%s: $_SERVER['REQUEST_URI']", kinds[i].name);
    pass_if_php_string(msg, kinds[i].server_uri, SERVER_REQUEST_URI_EXPR);
    snprintf(msg, sizeof(msg), "%s: the variable", kinds[i].name);
    pass_if_php_string(msg, kinds[i].worker_env,
                       "isset($_SERVER['FRANKENPHP_WORKER']) "
                       "? $_SERVER['FRANKENPHP_WORKER'] : 'unset'");
    snprintf(msg, sizeof(msg), "%s: no request method", kinds[i].name);
    pass_if_php_string(msg, "unset", method_expr);

    request_end();
  }

  request_start_web_as(RUN_CLASSIC, FAKE_RETURN_ONLY);
  pass_if_php_string("web variant: a GET", "GET", method_expr);
  request_end();

  request_start_web_with_uris("/index.php", "index.php", "1", FAKE_RETURN_ONLY);
  pass_if_php_string("web variant with URIs: a GET", "GET", method_expr);
  pass_if_php_string("web variant with URIs: $_SERVER['REQUEST_URI']",
                     "index.php", SERVER_REQUEST_URI_EXPR);
  request_end();

  request_start_as(RUN_CLASSIC, FAKE_RETURN_ONLY);
  pass_if_php_string("after a web request: no request method", "unset",
                     method_expr);
  request_end();

  engine_destroy();
}

/* The bootstrap transaction ends before the real function runs. */
static void test_bootstrap_txn_ended_before_real_function(void) {
  engine_create("");
  request_start(FAKE_RETURN_ONLY);

  tlib_php_request_eval("frankenphp_handle_request(function () {});");

  tlib_pass_if_size_t_equal("bootstrap: one transaction captured", 1,
                            captured_count);
  tlib_pass_if_str_equal("bootstrap: name", BOOTSTRAP_TXN_NAME,
                         captured[0].name);
  tlib_pass_if_true("bootstrap: is background", captured[0].background,
                    "background=%d", captured[0].background);
  tlib_pass_if_true(
      "bootstrap: no transaction when the real function is entered",
      fake.on_entry[0].txn_is_null, "NRPRG(txn) was not NULL");
  tlib_pass_if_size_t_equal("bootstrap: sent before the real function", 1,
                            fake.on_entry[0].captured);

  request_end();
  engine_destroy();
}

/*
 * RINIT names the worker bootstrap transaction and makes it a background job
 * as soon as it begins it, so the name holds however the bootstrap ends. The
 * request is a GET, as FrankenPHP's dummy bootstrap request is, so the
 * transaction would otherwise be a web transaction.
 */
static void test_bootstrap_named_at_rinit(void) {
  engine_create("");
  request_start_web_as(RUN_WORKER_BOOTSTRAP, FAKE_RETURN_ONLY);

  tlib_pass_if_not_null("named at RINIT: a transaction", NRPRG(txn));
  if (NULL != NRPRG(txn)) {
    tlib_pass_if_str_equal("named at RINIT: path",
                           "frankenphp/worker/bootstrap", NRPRG(txn)->path);
    tlib_pass_if_int_equal("named at RINIT: path type", NR_PATH_TYPE_CUSTOM,
                           (int)NRPRG(txn)->status.path_type);
    tlib_pass_if_int_equal("named at RINIT: background", 1,
                           NRPRG(txn)->status.background);
  }

  request_end();
  engine_destroy();
}

static nr_status_t mock_cmd_appinfo_unknown(nrapp_t* app) {
  app->state = NR_APP_UNKNOWN;
  return NR_SUCCESS;
}

/* Not recording at bootstrap because the app is unknown. */
static void test_bootstrap_not_recording_app_unknown(void) {
  engine_create("");
  nr_cmd_appinfo_hook = mock_cmd_appinfo_unknown;
  request_start(FAKE_RETURN_ONLY);

  tlib_pass_if_false("app unknown: not recording", nr_php_recording(),
                     "expected the agent not to be recording");
  tlib_php_request_eval(
      "$cb = function () {};"
      "frankenphp_handle_request($cb);");

  tlib_pass_if_size_t_equal("app unknown: nothing captured", 0, captured_count);
  tlib_pass_if_true("app unknown: callable still wrapped",
                    wraprec_has_custom_handlers(wraprec_of("$cb")),
                    "no wraprec with custom handlers");

  request_end();
  engine_destroy();
}

/* Not recording at bootstrap because the transaction is ignored. */
static void test_bootstrap_not_recording_txn_ignored(void) {
  engine_create("");
  request_start(FAKE_RETURN_ONLY);

  tlib_php_request_eval(
      "newrelic_ignore_transaction();"
      "$cb = function () {};"
      "frankenphp_handle_request($cb);");

  tlib_pass_if_size_t_equal("ignored txn: nothing captured", 0, captured_count);
  tlib_pass_if_true("ignored txn: callable still wrapped",
                    wraprec_has_custom_handlers(wraprec_of("$cb")),
                    "no wraprec with custom handlers");

  request_end();
  engine_destroy();

  /*
   * The ignored bootstrap transaction is ended before the real function
   * runs, so the request's transaction doesn't replace it, which would leak
   * it. Valgrind checks the leak.
   */
  engine_create("");
  request_start(FAKE_CALL);

  tlib_php_request_eval(
      "newrelic_ignore_transaction();"
      "$cb = function () {};"
      "frankenphp_handle_request($cb);");

  tlib_pass_if_true("ignored txn: no transaction when the real function is "
                    "entered",
                    fake.on_entry[0].txn_is_null, "NRPRG(txn) was not NULL");
  tlib_pass_if_size_t_equal("ignored txn: the request's transaction captured",
                            1, captured_count);
  tlib_fail_if_str_equal("ignored txn: captured one is not the bootstrap",
                         BOOTSTRAP_TXN_NAME, captured[0].name);

  request_end();
  engine_destroy();
}

/*
 * A bootstrap transaction that the worker script ended early with
 * newrelic_end_of_transaction() is sent before the real function runs, as
 * classic mode sends an ended transaction at the end of the request. Ending
 * it froze its name, so it keeps the name it had then: the bootstrap name
 * that RINIT gave it, or the one the worker script gave it.
 */
static void test_bootstrap_ended_early_is_sent(void) {
  static const struct {
    const char* label;
    const char* code;
    const char* expected_name;
  } cases[] = {
      {"ended bootstrap, unnamed",
       "newrelic_end_of_transaction();"
       "$cb = function () { return 1; };"
       "frankenphp_handle_request($cb);",
       BOOTSTRAP_TXN_NAME},
      {"ended bootstrap, named",
       "newrelic_name_transaction('ended_early');"
       "newrelic_end_of_transaction();"
       "$cb = function () { return 1; };"
       "frankenphp_handle_request($cb);",
       "OtherTransaction/Custom/ended_early"},
  };
  size_t i;

  for (i = 0; i < CASE_COUNT(cases); i++) {
    char msg[128];

    engine_create("");
    request_start(FAKE_CALL);

    tlib_php_request_eval(cases[i].code);

    snprintf(msg, sizeof(msg), "%s: bootstrap plus the request",
             cases[i].label);
    tlib_pass_if_size_t_equal(msg, 2, captured_count);
    snprintf(msg, sizeof(msg), "%s: sent before the real function",
             cases[i].label);
    tlib_pass_if_size_t_equal(msg, 1, fake.on_entry[0].captured);
    snprintf(msg, sizeof(msg),
             "%s: no transaction when the real function is entered",
             cases[i].label);
    tlib_pass_if_true(msg, fake.on_entry[0].txn_is_null,
                      "NRPRG(txn) was not NULL");
    snprintf(msg, sizeof(msg), "%s: keeps the name it ended with",
             cases[i].label);
    tlib_pass_if_str_equal(msg, cases[i].expected_name, captured[0].name);

    request_end();
    engine_destroy();
  }
}

/*
 * A worker script that fails before its first frankenphp_handle_request()
 * call, simulated with newrelic_notice_error(), still sends its bootstrap
 * transaction, at the end of the script run, under the name RINIT gave it and
 * with the error.
 */
static void test_failed_boot_recorded_as_bootstrap(void) {
  engine_create("");
  request_start_web_as(RUN_WORKER_BOOTSTRAP, FAKE_CALL);

  tlib_php_request_eval("newrelic_notice_error('boot failed');");
  request_end();

  tlib_pass_if_size_t_equal("failed boot: one transaction", 1, captured_count);
  tlib_pass_if_str_equal("failed boot: the bootstrap", BOOTSTRAP_TXN_NAME,
                         captured[0].name);
  tlib_pass_if_true("failed boot: background", captured[0].background,
                    "background=%d", captured[0].background);
  tlib_pass_if_true("failed boot: has the error", captured[0].has_error,
                    "the transaction has no error");
  tlib_pass_if_str_equal("failed boot: the error message", "boot failed",
                         captured[0].error_message);

  engine_destroy();
}

/* The real function's return value reaches PHP unchanged. */
static void test_return_value_passes_through(void) {
  zval* rv = NULL;

  engine_create("");
  request_start(FAKE_RETURN_ONLY);

  fake.return_value = false;
  rv = tlib_php_request_eval_expr("frankenphp_handle_request(function () {})");
  tlib_pass_if_zval_is_bool_false("return value: false passes through", rv);
  nr_php_zval_free(&rv);

  fake.return_value = true;
  rv = tlib_php_request_eval_expr("frankenphp_handle_request(function () {})");
  tlib_pass_if_zval_is_bool_true("return value: true passes through", rv);
  nr_php_zval_free(&rv);

  request_end();
  engine_destroy();
}

/* The same callable passed twice reuses its wraprec. */
static void test_same_callable_reuses_wraprec(void) {
  nruserfn_t* first = NULL;
  nruserfn_t* second = NULL;

  engine_create("");
  request_start(FAKE_RETURN_ONLY);

  tlib_php_request_eval(
      "$cb = function () {};"
      "frankenphp_handle_request($cb);");
  first = wraprec_of("$cb");
  tlib_php_request_eval("frankenphp_handle_request($cb);");
  second = wraprec_of("$cb");

  tlib_pass_if_not_null("same callable: wrapped", first);
  tlib_pass_if_ptr_equal("same callable: same wraprec reused", first, second);

  request_end();
  engine_destroy();
}

/*
 * Agent disabled for this request, with the wrapper already installed by
 * an earlier, enabled request. The always-delegate skips the recording check,
 * so the agent's code still runs. A request that is disabled from the start
 * never reaches late initialization, so nothing would be wrapped.
 */
static void test_agent_disabled_for_request(void) {
  zend_function* func = NULL;
  zval* rv = NULL;

  engine_create("");
  request_start(FAKE_RETURN_ONLY);
  request_end();

  NRINI(enabled) = 0;
  request_start(FAKE_CALL);

  func = nr_php_find_function("frankenphp_handle_request");
  tlib_pass_if_true("disabled agent: the agent's wrapper is installed",
                    NULL != func
                        && zif_frankenphp_handle_request
                               != func->internal_function.handler,
                    "frankenphp_handle_request was not wrapped");
  rv = tlib_php_request_eval_expr(
      "frankenphp_handle_request(function () { "
      "$GLOBALS['callback_ran'] = true; })");
  tlib_pass_if_int_equal("disabled agent: fake entered", 1, fake.entered);
  tlib_pass_if_zval_is_bool_true("disabled agent: return value passes through",
                                 rv);
  nr_php_zval_free(&rv);
  rv = tlib_php_request_eval_expr("$callback_ran");
  tlib_pass_if_zval_is_bool_true("disabled agent: callback ran", rv);
  nr_php_zval_free(&rv);
  tlib_pass_if_size_t_equal("disabled agent: nothing captured", 0,
                            captured_count);
  tlib_pass_if_int_equal("disabled agent: the thread's role is still unknown",
                         NR_PHP_FRANKENPHP_THREAD_UNKNOWN,
                         nr_php_frankenphp_thread_role());
  tlib_pass_if_false("disabled agent: detectedLate not pending",
                     detected_late_pending(), "pending=%u",
                     nr_php_frankenphp_thread_pending_metrics());

  request_end();
  engine_destroy();
}

/* {{{ Callables */

/*
 * PHP declarations used by the callable-type cases. Evaluated at the start of
 * each request, because user functions and classes don't outlive a request.
 */
static const char callable_setup[]
    = "function cb_fn() { return 1; }"
      "class CbC {"
      "  public static function sm() { return 1; }"
      "  public function m() { return 1; }"
      "  public function __invoke() { return 1; }"
      "  public function closureInMethod() {"
      "    return function () { return $this; };"
      "  }"
      "  public function staticClosureInMethod() {"
      "    return static function () { return 1; };"
      "  }"
      "}"
      "class CbT {"
      "  public function __call($name, $args) { return 1; }"
      "  public static function __callStatic($name, $args) { return 1; }"
      "}"
      "$o = new CbC();"
      "$t = new CbT();";

typedef struct {
  const char* label;
  const char* expr;
} callable_case_t;

static const callable_case_t wrapped_callables[] = {
    {"closure", "function () { return 1; }"},
    {"arrow function", "fn () => 1"},
    {"function name", "'cb_fn'"},
    {"static method string", "'CbC::sm'"},
    {"static method array", "['CbC', 'sm']"},
    {"instance method array", "[$o, 'm']"},
    {"invokable object", "$o"},
    {"first-class callable function", "cb_fn(...)"},
    {"first-class callable method", "$o->m(...)"},
    {"Closure::fromCallable", "Closure::fromCallable('cb_fn')"},
    /* Closures created inside a method. */
    {"closure created in a method", "$o->closureInMethod()"},
    {"static closure created in a method", "$o->staticClosureInMethod()"},
};

/*
 * phpversion stands in for any internal function because it takes no
 * required arguments: the fake calls the callback with none, and strlen, for
 * one, would throw.
 */
static const callable_case_t rejected_callables[] = {
    {"internal function name", "'phpversion'"},
    {"internal first-class callable", "phpversion(...)"},
    {"__call trampoline", "[$t, 'anything']"},
    {"__callStatic trampoline", "['CbT', 'anything']"},
};
/* }}} */

/* Callable types that get a wraprec with the custom handlers. */
static void test_wrapped_callable_types(void) {
  size_t i;

  engine_create("");
  for (i = 0; i < CASE_COUNT(wrapped_callables); i++) {
    char* code = nr_formatf("$cb = %s; frankenphp_handle_request($cb);",
                            wrapped_callables[i].expr);

    request_start(FAKE_RETURN_ONLY);
    tlib_php_request_eval(callable_setup);
    tlib_php_request_eval(code);
    tlib_pass_if_true(wrapped_callables[i].label,
                      wraprec_has_custom_handlers(wraprec_of("$cb")),
                      "no wraprec with custom handlers");
    request_end();
    nr_free(code);
  }
  engine_destroy();
}

/*
 * Callable types the agent doesn't wrap. Pinned: current behaviour, not
 * necessarily the desired one. They get no per-request transactions, and
 * nothing says so. Checked by behaviour, because nr_php_get_wraprec must not
 * be given an internal function. Each is a valid argument, though, so the
 * first call still ends the bootstrap before the real function runs.
 */
static void test_rejected_callable_types(void) {
  size_t i;

  engine_create("");
  for (i = 0; i < CASE_COUNT(rejected_callables); i++) {
    const char* label = rejected_callables[i].label;
    char* code = nr_formatf(
        "$cb = %s; frankenphp_handle_request($cb); "
        "frankenphp_handle_request($cb);",
        rejected_callables[i].expr);
    char msg[128];

    request_start(FAKE_CALL);
    tlib_php_request_eval(callable_setup);
    tlib_php_request_eval(code);
    tlib_pass_if_int_equal(rejected_callables[i].label, 2, fake.entered);
    tlib_pass_if_false(rejected_callables[i].label,
                       fake.exception_after_call[0], "the callback threw");
    tlib_pass_if_size_t_equal(rejected_callables[i].label, 1, captured_count);
    snprintf(msg, sizeof(msg),
             "%s: the bootstrap sent before the real function", label);
    tlib_pass_if_size_t_equal(msg, 1, fake.on_entry[0].captured);
    snprintf(msg, sizeof(msg),
             "%s: no transaction when the real function is entered", label);
    tlib_pass_if_true(msg, fake.on_entry[0].txn_is_null,
                      "NRPRG(txn) was not NULL");
    request_end();
    nr_free(code);
  }
  engine_destroy();
}

/*
 * PHP 8.2 deprecated callables such as 'self::handle', and the real function
 * reports the deprecation when it parses its argument. The agent resolves the
 * argument too, before the real function runs, and mustn't report it again:
 * the notice would come twice on every call, so twice per worker request. The
 * callable is still wrapped.
 */
static void test_deprecated_callable_reported_once(void) {
  zval* deprecations = NULL;

  engine_create("");
  request_start(FAKE_RETURN_ONLY);
  tlib_php_request_eval(
      "$deprecations = 0;"
      "set_error_handler(function () {"
      "  $GLOBALS['deprecations']++;"
      "  return true;"
      "}, E_DEPRECATED);"
      "class DeprecatedCb {"
      "  public static function handle() { return 1; }"
      "  public static function run() {"
      "    frankenphp_handle_request('self::handle');"
      "  }"
      "}"
      "DeprecatedCb::run();"
      "restore_error_handler();");
  tlib_pass_if_int_equal("deprecated callable: the fake was entered", 1,
                         fake.entered);
  deprecations = tlib_php_request_eval_expr("$deprecations");
  tlib_pass_if_long_equal(
      "deprecated callable: reported once, by the real function", 1,
      (NULL != deprecations && IS_LONG == Z_TYPE_P(deprecations))
          ? Z_LVAL_P(deprecations)
          : -1);
  nr_php_zval_free(&deprecations);
  tlib_pass_if_true(
      "deprecated callable: still wrapped",
      wraprec_has_custom_handlers(wraprec_of("'DeprecatedCb::handle'")),
      "no wraprec with custom handlers");
  request_end();
  engine_destroy();
}

typedef struct {
  const char* label;
  const char* call;
  const char* expected_error;
} invalid_call_case_t;

static const invalid_call_case_t invalid_calls[] = {
    {"no argument", "frankenphp_handle_request()", "ArgumentCountError"},
    {"integer", "frankenphp_handle_request(42)", "TypeError"},
    {"unknown function name", "frankenphp_handle_request('no_such_fn')",
     "TypeError"},
};

/*
 * An invalid argument is rejected by the real function, which raises a
 * TypeError or an ArgumentCountError. The agent leaves the bootstrap
 * transaction alone then: it is still open, with its name, when the real
 * function is entered and when the call has thrown, and it is sent at the end
 * of the script run.
 *
 * An invalid call doesn't end the bootstrap, so a valid call after it still
 * does, as the first call on a worker thread always does, and the run records
 * the bootstrap and one worker request. FAKE_RETURN_ONLY never calls the
 * callback, so only this second part shows that the valid call still begins its
 * request's transaction.
 */
static void test_invalid_argument(void) {
  size_t i;

  engine_create("");
  for (i = 0; i < CASE_COUNT(invalid_calls); i++) {
    const char* label = invalid_calls[i].label;
    char* code = nr_formatf(
        "try { %s; $caught = 'nothing'; }"
        " catch (TypeError $e) { $caught = get_class($e); }",
        invalid_calls[i].call);
    char msg[160];

    request_start(FAKE_RETURN_ONLY);
    tlib_php_request_eval(code);
    snprintf(msg, sizeof(msg), "%s: the error class reaches PHP", label);
    pass_if_php_string(msg, invalid_calls[i].expected_error, "$caught");
    snprintf(msg, sizeof(msg), "%s: the real function is entered once", label);
    tlib_pass_if_int_equal(msg, 1, fake.entered);
    snprintf(msg, sizeof(msg), "%s: nothing sent before the real function",
             label);
    tlib_pass_if_size_t_equal(msg, 0, fake.on_entry[0].captured);
    snprintf(msg, sizeof(msg),
             "%s: the bootstrap is open when the real function is entered",
             label);
    tlib_pass_if_false(msg, fake.on_entry[0].txn_is_null,
                       "NRPRG(txn) was NULL");
    snprintf(msg, sizeof(msg), "%s: the bootstrap is still open after the call",
             label);
    tlib_pass_if_not_null(msg, NRPRG(txn));
    if (NULL != NRPRG(txn)) {
      snprintf(msg, sizeof(msg), "%s: the bootstrap keeps its name", label);
      tlib_pass_if_str_equal(msg, "frankenphp/worker/bootstrap",
                             NRPRG(txn)->path);
    }

    request_end();

    snprintf(msg, sizeof(msg), "%s: one transaction at the end of the run",
             label);
    tlib_pass_if_size_t_equal(msg, 1, captured_count);
    snprintf(msg, sizeof(msg), "%s: it is the bootstrap", label);
    tlib_pass_if_str_equal(msg, BOOTSTRAP_TXN_NAME, captured[0].name);
    nr_free(code);
  }

  for (i = 0; i < CASE_COUNT(invalid_calls); i++) {
    const char* label = invalid_calls[i].label;
    char* code = nr_formatf(
        "try { %s; } catch (TypeError $e) {}"
        "$cb = function () { return 1; };"
        "frankenphp_handle_request($cb);",
        invalid_calls[i].call);
    char msg[160];

    request_start(FAKE_CALL);
    tlib_php_request_eval(code);

    snprintf(msg, sizeof(msg),
             "%s, then a valid call: both reach the real function", label);
    tlib_pass_if_int_equal(msg, 2, fake.entered);
    snprintf(msg, sizeof(msg),
             "%s, then a valid call: the invalid one sent nothing", label);
    tlib_pass_if_size_t_equal(msg, 0, fake.on_entry[0].captured);
    snprintf(msg, sizeof(msg),
             "%s, then a valid call: the bootstrap is open at the invalid one",
             label);
    tlib_pass_if_false(msg, fake.on_entry[0].txn_is_null,
                       "NRPRG(txn) was NULL");
    snprintf(msg, sizeof(msg),
             "%s, then a valid call: the valid one sent the bootstrap first",
             label);
    tlib_pass_if_size_t_equal(msg, 1, fake.on_entry[1].captured);
    snprintf(msg, sizeof(msg),
             "%s, then a valid call: no transaction when the valid one is "
             "entered",
             label);
    tlib_pass_if_true(msg, fake.on_entry[1].txn_is_null,
                      "NRPRG(txn) was not NULL");

    request_end();

    snprintf(msg, sizeof(msg),
             "%s, then a valid call: the bootstrap and one worker request",
             label);
    tlib_pass_if_size_t_equal(msg, 2, captured_count);
    snprintf(msg, sizeof(msg),
             "%s, then a valid call: the first is the bootstrap", label);
    tlib_pass_if_str_equal(msg, BOOTSTRAP_TXN_NAME, captured[0].name);
    snprintf(msg, sizeof(msg),
             "%s, then a valid call: the second is the worker request", label);
    tlib_fail_if_str_equal(msg, BOOTSTRAP_TXN_NAME, captured[1].name);
    nr_free(code);
  }
  engine_destroy();
}

/*
 * In a classic-mode request that has been started, calls
 * frankenphp_handle_request, which throws as the real function does outside
 * worker mode, then ends the request. The agent leaves the request's
 * transaction alone: it is still open after the call, and it is sent at the
 * end of the request under its own name.
 */
static void pass_if_classic_run_keeps_its_transaction(const char* label) {
  char msg[160];

  tlib_php_request_eval(
      "try { frankenphp_handle_request(function () {}); $caught = 'nothing'; }"
      " catch (RuntimeException $e) { $caught = $e->getMessage(); }");

  snprintf(msg, sizeof(msg), "%s: the real function's exception reaches PHP",
           label);
  pass_if_php_string(
      msg, "frankenphp_handle_request() called while not in worker mode",
      "$caught");
  snprintf(msg, sizeof(msg), "%s: nothing sent during the call", label);
  tlib_pass_if_size_t_equal(msg, 0, captured_count);
  snprintf(msg, sizeof(msg), "%s: the transaction is still open", label);
  tlib_pass_if_not_null(msg, NRPRG(txn));

  request_end();

  snprintf(msg, sizeof(msg), "%s: one transaction at the end of the request",
           label);
  tlib_pass_if_size_t_equal(msg, 1, captured_count);
  snprintf(msg, sizeof(msg), "%s: not named as the bootstrap", label);
  tlib_fail_if_str_equal(msg, BOOTSTRAP_TXN_NAME, captured[0].name);
}

/*
 * Called outside worker mode, the real function throws before it calls the
 * request handler. The rest of the request is recorded as usual.
 */
static void test_called_outside_worker_mode(void) {
  engine_create("");
  request_start_as(RUN_CLASSIC, FAKE_THROW_NOT_WORKER);
  pass_if_classic_run_keeps_its_transaction("outside worker mode");
  engine_destroy();
}

/*
 * The runs in which the two signals disagree, or are both missing, are
 * classic mode too: FRANKENPHP_WORKER set for an HTTP request, a worker
 * script's URI without the variable or with a value other than 1, and a run
 * with no request URI at all.
 */
static void test_classic_runs_keep_their_transaction(void) {
  static const struct {
    const char* label;
    run_kind_t kind;
  } kinds[] = {
      {"classic with the variable", RUN_CLASSIC_WORKER_ENV_SET},
      {"bootstrap URI without the variable", RUN_BOOTSTRAP_URI_NO_ENV},
      {"no signals", RUN_NO_SIGNALS},
  };
  size_t i;

  engine_create("");

  for (i = 0; i < CASE_COUNT(kinds); i++) {
    request_start_as(kinds[i].kind, FAKE_THROW_NOT_WORKER);
    pass_if_classic_run_keeps_its_transaction(kinds[i].label);
  }

  request_start_with_signals("worker.php", "0", FAKE_THROW_NOT_WORKER);
  pass_if_classic_run_keeps_its_transaction(
      "bootstrap URI with FRANKENPHP_WORKER=0");

  engine_destroy();
}

/*
 * The two ways in which the signals can disagree are each logged at info,
 * once per MINIT, with the URI that RINIT saw where it matters. A run with
 * neither signal is an ordinary classic-mode run, and logs neither line. The
 * second run of each kind has another URI, so that a line logged again would
 * show.
 */
static void test_signal_disagreement_logged_once(void) {
  static const char worker_env_set[] = WORKER_ENV_SET_INFO;
  char* no_worker_env
      = nr_formatf(NO_WORKER_ENV_INFO_FORMAT, "worker.php", "worker.php");
  char* no_worker_env_again
      = nr_formatf(NO_WORKER_ENV_INFO_FORMAT, "other.php", "other.php");

  /* FRANKENPHP_WORKER with an HTTP request's URI. */
  engine_create("");
  request_start_as(RUN_CLASSIC_WORKER_ENV_SET, FAKE_THROW_NOT_WORKER);
  pass_if_classic_run_keeps_its_transaction("the variable, run 1");
  request_start_with_signals("/other.php", "1", FAKE_THROW_NOT_WORKER);
  pass_if_classic_run_keeps_its_transaction("the variable, run 2");
  tlib_pass_if_size_t_equal("the variable: logged once", 1,
                            log_count(worker_env_set));
  tlib_pass_if_size_t_equal("the variable: nothing about the URI", 0,
                            log_count("looks like a worker script's"));
  engine_destroy();

  /* A worker script's URI without FRANKENPHP_WORKER. */
  engine_create("");
  request_start_as(RUN_BOOTSTRAP_URI_NO_ENV, FAKE_THROW_NOT_WORKER);
  pass_if_classic_run_keeps_its_transaction("the URI, run 1");
  request_start_with_signals("other.php", NULL, FAKE_THROW_NOT_WORKER);
  pass_if_classic_run_keeps_its_transaction("the URI, run 2");
  tlib_pass_if_size_t_equal("the URI: logged once, with the URI", 1,
                            log_count(no_worker_env));
  tlib_pass_if_size_t_equal("the URI: not logged for the second run", 0,
                            log_count(no_worker_env_again));
  tlib_pass_if_size_t_equal("the URI: nothing about the variable", 0,
                            log_count("FRANKENPHP_WORKER is 1"));
  engine_destroy();

  /* Neither signal. */
  engine_create("");
  request_start_as(RUN_CLASSIC, FAKE_THROW_NOT_WORKER);
  pass_if_classic_run_keeps_its_transaction("neither signal");
  tlib_pass_if_size_t_equal("neither signal: nothing about the variable", 0,
                            log_count("FRANKENPHP_WORKER is 1"));
  tlib_pass_if_size_t_equal("neither signal: nothing about the URI", 0,
                            log_count("looks like a worker script's"));
  engine_destroy();

  nr_free(no_worker_env);
  nr_free(no_worker_env_again);
}

/*
 * The SAPI's environment, as FrankenPHP gives it to sapi_getenv(). Only
 * FRANKENPHP_WORKER is set, to 1.
 */
static char* fake_sapi_getenv(const char* name, size_t name_len) {
  static char one[] = "1";

  if (sizeof("FRANKENPHP_WORKER") - 1 == name_len
      && 0 == nr_strncmp(name, "FRANKENPHP_WORKER", (int)name_len)) {
    return one;
  }
  return NULL;
}

/*
 * When $_SERVER doesn't have FRANKENPHP_WORKER, because variables_order has no
 * S, RINIT reads it from the SAPI's environment for a worker script's URI.
 */
static void test_sapi_getenv_fallback(void) {
  char* (*saved_getenv)(const char* name, size_t name_len) = NULL;

  engine_create("variables_order=EGPC\n");
  saved_getenv = sapi_module.getenv;

  sapi_module.getenv = fake_sapi_getenv;
  request_start_as(RUN_BOOTSTRAP_URI_NO_ENV, FAKE_RETURN_ONLY);
  pass_if_php_string("getenv fallback: $_SERVER doesn't have the variable",
                     "unset",
                     "isset($_SERVER['FRANKENPHP_WORKER']) "
                     "? $_SERVER['FRANKENPHP_WORKER'] : 'unset'");
  tlib_pass_if_not_null("getenv fallback: a transaction", NRPRG(txn));
  if (NULL != NRPRG(txn)) {
    tlib_pass_if_str_equal("getenv fallback: named as the bootstrap at RINIT",
                           "frankenphp/worker/bootstrap", NRPRG(txn)->path);
  }
  request_end();
  sapi_module.getenv = saved_getenv;

  request_start_as(RUN_BOOTSTRAP_URI_NO_ENV, FAKE_RETURN_ONLY);
  tlib_pass_if_not_null("without the variable: a transaction", NRPRG(txn));
  if (NULL != NRPRG(txn)) {
    tlib_fail_if_str_equal("without the variable: classic mode",
                           "frankenphp/worker/bootstrap", NRPRG(txn)->path);
  }
  tlib_pass_if_int_equal("without the variable: a classic-mode thread",
                         NR_PHP_FRANKENPHP_THREAD_CLASSIC,
                         nr_php_frankenphp_thread_role());
  request_end();

  engine_destroy();
}

/* How many times the SAPI's environment was read. */
static int sapi_getenv_calls = 0;

/* An empty SAPI environment that counts its reads. */
static char* counting_sapi_getenv(const char* name NRUNUSED,
                                  size_t name_len NRUNUSED) {
  sapi_getenv_calls += 1;
  return NULL;
}

/*
 * Before FrankenPHP v1.12.0 sapi_getenv() is a call into Go, too costly for
 * every classic-mode RINIT; from v1.12.0 it is a C hash lookup. RINIT reads the
 * SAPI's environment only when a URI has a worker script's shape. With
 * variables_order=EGPC $_SERVER never has FRANKENPHP_WORKER, so any other run
 * would read it too if the URIs didn't decide first. $_SERVER has no
 * REQUEST_URI then either, so a 1.14.2 run looks the same as RUN_CLASSIC here,
 * and the table needs no row for it. The next test gives $_SERVER one.
 */
static void test_sapi_getenv_only_for_bootstrap_uri(void) {
  static const struct {
    const char* label;
    run_kind_t kind;
    int expected;
  } kinds[] = {
      {"classic", RUN_CLASSIC, 0},
      {"classic with the variable", RUN_CLASSIC_WORKER_ENV_SET, 0},
      {"no signals", RUN_NO_SIGNALS, 0},
      /* The positive control: the one run that reads it. */
      {"bootstrap URI without the variable", RUN_BOOTSTRAP_URI_NO_ENV, 1},
  };
  char* (*saved_getenv)(const char* name, size_t name_len) = NULL;
  size_t i;

  engine_create("variables_order=EGPC\n");
  saved_getenv = sapi_module.getenv;
  sapi_module.getenv = counting_sapi_getenv;

  for (i = 0; i < CASE_COUNT(kinds); i++) {
    char msg[128];

    sapi_getenv_calls = 0;
    request_start_as(kinds[i].kind, FAKE_RETURN_ONLY);
    snprintf(msg, sizeof(msg), "sapi_getenv, %s: reads at RINIT",
             kinds[i].label);
    tlib_pass_if_int_equal(msg, kinds[i].expected, sapi_getenv_calls);
    request_end();
  }

  sapi_getenv_calls = 0;
  request_start_with_signals("*", NULL, FAKE_RETURN_ONLY);
  tlib_pass_if_int_equal("sapi_getenv, OPTIONS *: reads at RINIT", 0,
                         sapi_getenv_calls);
  request_end();

  sapi_module.getenv = saved_getenv;
  engine_destroy();
}

/*
 * With S in variables_order $_SERVER has REQUEST_URI, so the SAPI's
 * environment is read when either URI has a worker script's shape, and not
 * otherwise. FRANKENPHP_WORKER isn't in the process environment here, so
 * $_SERVER never has it, and only the SAPI's environment can say 1.
 */
static void test_sapi_getenv_for_either_uri(void) {
  static const struct {
    const char* label;
    char* uri;
    const char* server_uri;
    int expected;
  } cases[] = {
      {.label = "1.14.2 bootstrap",
       .uri = "/index.php",
       .server_uri = "index.php",
       .expected = 1},
      {.label = "1.14.2 classic",
       .uri = "/index.php",
       .server_uri = "/blog",
       .expected = 0},
      {.label = "bootstrap shape in SG only",
       .uri = "worker.php",
       .server_uri = "/x",
       .expected = 1},
      {.label = "bootstrap shape in $_SERVER only",
       .uri = "/index.php",
       .server_uri = "x",
       .expected = 1},
  };
  char* (*saved_getenv)(const char* name, size_t name_len) = NULL;
  size_t i;

  engine_create("");
  saved_getenv = sapi_module.getenv;

  sapi_module.getenv = counting_sapi_getenv;
  for (i = 0; i < CASE_COUNT(cases); i++) {
    char msg[128];

    sapi_getenv_calls = 0;
    request_start_with_uris(cases[i].uri, cases[i].server_uri, NULL,
                            FAKE_RETURN_ONLY);
    snprintf(msg, sizeof(msg), "sapi_getenv, %s: reads at RINIT",
             cases[i].label);
    tlib_pass_if_int_equal(msg, cases[i].expected, sapi_getenv_calls);
    request_end();
  }

  sapi_module.getenv = fake_sapi_getenv;
  request_start_with_uris("/index.php", "index.php", NULL, FAKE_RETURN_ONLY);
  pass_if_php_string(
      "1.14.2 getenv fallback: $_SERVER doesn't have the variable", "unset",
      "isset($_SERVER['FRANKENPHP_WORKER']) "
      "? $_SERVER['FRANKENPHP_WORKER'] : 'unset'");
  tlib_pass_if_int_equal("1.14.2 getenv fallback: a worker thread at RINIT",
                         NR_PHP_FRANKENPHP_THREAD_WORKER,
                         nr_php_frankenphp_thread_role());
  tlib_pass_if_not_null("1.14.2 getenv fallback: a transaction", NRPRG(txn));
  if (NULL != NRPRG(txn)) {
    tlib_pass_if_str_equal(
        "1.14.2 getenv fallback: named as the bootstrap at RINIT",
        "frankenphp/worker/bootstrap", NRPRG(txn)->path);
  }
  request_end();

  sapi_module.getenv = saved_getenv;
  engine_destroy();
}

/*
 * One transaction per call. It is still open when zend_call_function
 * returns, and the agent's wrapper ends it once the real function returns,
 * after FrankenPHP has finished the request. The callback returns a non-null
 * value, which FrankenPHP v1.13.0 forwards (frankenphp.c#L892-L899).
 */
static void test_one_transaction_per_call(void) {
  int i;
  size_t sent_after_return;

  engine_create("");
  request_start(FAKE_CALL);

  tlib_php_request_eval(
      "$cb = function () { return ['status' => 200]; };"
      "for ($i = 0; $i < 3; $i++) { frankenphp_handle_request($cb); }");

  tlib_pass_if_int_equal("per-call: fake entered three times", 3, fake.entered);
  tlib_pass_if_size_t_equal("per-call: bootstrap plus three requests", 4,
                            captured_count);
  tlib_pass_if_str_equal("per-call: first is the bootstrap", BOOTSTRAP_TXN_NAME,
                         captured[0].name);
  for (i = 0; i < 3; i++) {
    /* What the wrapper sent after the real function returned. */
    sent_after_return
        = (i < 2) ? fake.on_entry[i + 1].captured : captured_count;

    tlib_fail_if_str_equal("per-call: request is not the bootstrap",
                           BOOTSTRAP_TXN_NAME, captured[i + 1].name);
    tlib_pass_if_true(
        "per-call: no transaction when the real function is entered",
        fake.on_entry[i].txn_is_null, "NRPRG(txn) was not NULL");
    tlib_pass_if_false("per-call: transaction still open after the call",
                       fake.after_call[i].txn_is_null, "NRPRG(txn) was NULL");
    tlib_pass_if_size_t_equal("per-call: nothing sent during the call",
                              fake.on_entry[i].captured,
                              fake.after_call[i].captured);
    tlib_pass_if_size_t_equal("per-call: one transaction sent after the return",
                              fake.after_call[i].captured + 1,
                              sent_after_return);
    tlib_pass_if_false("per-call: no exception", fake.exception_after_call[i],
                       "the callback threw");
  }

  request_end();
  engine_destroy();
}

/* User code in the worker loop between requests is not recorded. */
static void test_user_code_between_requests_not_recorded(void) {
  engine_create("");
  request_start(FAKE_CALL);

  tlib_php_request_eval(
      "function between_requests() { return 1; }"
      "$cb = function () { return 1; };"
      "for ($i = 0; $i < 3; $i++) {"
      "  frankenphp_handle_request($cb);"
      "  between_requests();"
      "}");

  tlib_pass_if_size_t_equal("between requests: no transaction added", 4,
                            captured_count);
  tlib_pass_if_null("between requests: no transaction after the loop",
                    NRPRG(txn));

  request_end();
  engine_destroy();
}

/* Every wrapped callable type gets one transaction per call. */
static void test_each_callable_type_gets_transactions(void) {
  size_t i;

  engine_create("");
  for (i = 0; i < CASE_COUNT(wrapped_callables); i++) {
    char* code = nr_formatf(
        "$cb = %s; frankenphp_handle_request($cb); "
        "frankenphp_handle_request($cb);",
        wrapped_callables[i].expr);

    request_start(FAKE_CALL);
    tlib_php_request_eval(callable_setup);
    tlib_php_request_eval(code);
    tlib_pass_if_size_t_equal(wrapped_callables[i].label, 3, captured_count);
    request_end();
    nr_free(code);
  }
  engine_destroy();
}

/*
 * A closure re-created on each loop pass is recorded on every pass, also when
 * the loop is inside a method. The agent's wrapper wraps each closure before
 * calling the real function, so the request handler's handlers are set by the
 * time Zend installs Observer handlers on the closure's first call. Closures
 * from one declaration in one scope share a runtime cache, so Zend installs
 * them on the first pass only and the later passes reuse them.
 */
static void test_closure_recreated_each_loop_pass(void) {
  engine_create("");
  request_start(FAKE_CALL);
  tlib_php_request_eval(
      "for ($i = 0; $i < 3; $i++) {"
      "  frankenphp_handle_request(function () { return 1; });"
      "}");
  tlib_pass_if_size_t_equal("closure per pass: top-level loop", 4,
                            captured_count);
  request_end();
  engine_destroy();

  engine_create("");
  request_start(FAKE_CALL);
  tlib_php_request_eval(
      "class LoopRunner {"
      "  public function run() {"
      "    for ($i = 0; $i < 3; $i++) {"
      "      frankenphp_handle_request(function () { return $this; });"
      "    }"
      "  }"
      "}"
      "(new LoopRunner())->run();");
  tlib_pass_if_size_t_equal("closure per pass: loop inside a method", 4,
                            captured_count);
  request_end();
  engine_destroy();

  engine_create("");
  request_start(FAKE_CALL);
  tlib_php_request_eval(
      "class StaticLoopRunner {"
      "  public function run() {"
      "    for ($i = 0; $i < 3; $i++) {"
      "      frankenphp_handle_request(static function () { return 1; });"
      "    }"
      "  }"
      "}"
      "(new StaticLoopRunner())->run();");
  tlib_pass_if_size_t_equal(
      "closure per pass: static closure in a loop inside a method", 4,
      captured_count);
  request_end();
  engine_destroy();
}

/*
 * An assumption of the instrumentation, pinned. Zend installs Observer
 * handlers on a function's first call, so a callable that ran before it was
 * passed in keeps the default handlers and never gets per-request
 * transactions. Real worker scripts (FrankenPHP's example, Laravel Octane,
 * Symfony Runtime) pass a closure that only frankenphp_handle_request ever
 * calls, so they never hit this.
 */
static void test_warm_up_call_prevents_transactions(void) {
  engine_create("");
  request_start(FAKE_CALL);

  tlib_php_request_eval(
      "$cb = function () { return 1; };"
      "$cb();"
      "frankenphp_handle_request($cb);"
      "frankenphp_handle_request($cb);");
  tlib_pass_if_size_t_equal("warmed-up closure: bootstrap only", 1,
                            captured_count);

  request_end();
  engine_destroy();
}

/*
 * FrankenPHP v1.13.0 passes the callback one argument when it has one
 * (frankenphp.c#L889-L890).
 */
static void test_callback_with_a_parameter(void) {
  engine_create("");
  request_start(FAKE_CALL);
  fake.pass_arg = true;

  tlib_php_request_eval(
      "$cb = function ($payload) { $GLOBALS['got_payload'] = $payload; };"
      "frankenphp_handle_request($cb);"
      "frankenphp_handle_request($cb);");

  tlib_pass_if_size_t_equal("callback parameter: one transaction per call", 3,
                            captured_count);
  pass_if_php_string("callback parameter: the callback got the argument",
                     "fake-arg", "$got_payload");

  request_end();
  engine_destroy();
}

/* Nothing set in one request leaks into the next. */
static void test_requests_are_isolated(void) {
  engine_create("");
  request_start(FAKE_CALL);

  tlib_php_request_eval(
      "$GLOBALS['request_calls'] = 0;"
      "$cb = function () {"
      "  if (0 === $GLOBALS['request_calls']++) {"
      "    newrelic_name_transaction('named_first');"
      "    newrelic_add_custom_parameter('first_key', 'first_value');"
      "    newrelic_notice_error('first request error');"
      "  }"
      "};"
      "frankenphp_handle_request($cb);"
      "frankenphp_handle_request($cb);");

  tlib_pass_if_size_t_equal("isolation: bootstrap plus two requests", 3,
                            captured_count);
  /* Positive controls: request 1 really has all three. */
  tlib_pass_if_not_null("isolation: request 1 named",
                        nr_strstr(captured[1].name, "named_first"));
  tlib_pass_if_not_null("isolation: request 1 attribute",
                        nr_strstr(captured[1].user_attributes, "first_key"));
  tlib_pass_if_true("isolation: request 1 error", captured[1].has_error,
                    "no error on request 1");
  tlib_pass_if_null("isolation: request 2 not named",
                    nr_strstr(captured[2].name, "named_first"));
  tlib_pass_if_null("isolation: request 2 no attribute",
                    nr_strstr(captured[2].user_attributes, "first_key"));
  tlib_pass_if_false("isolation: request 2 no error", captured[2].has_error,
                     "request 2 has an error");

  request_end();
  engine_destroy();
}

/* Agent API calls that end or ignore the request's transaction. */
static void test_api_calls_inside_callback(void) {
  engine_create("");
  request_start(FAKE_CALL);
  tlib_php_request_eval(
      "$GLOBALS['calls'] = 0;"
      "$cb = function () {"
      "  if (0 === $GLOBALS['calls']++) { newrelic_ignore_transaction(); }"
      "};"
      "frankenphp_handle_request($cb);"
      "frankenphp_handle_request($cb);");
  tlib_pass_if_size_t_equal(
      "ignore_transaction: ignored request not captured, the next is", 2,
      captured_count);
  request_end();
  engine_destroy();

  engine_create("");
  request_start(FAKE_CALL);
  tlib_php_request_eval(
      "$cb = function () { newrelic_end_transaction(); };"
      "frankenphp_handle_request($cb);"
      "frankenphp_handle_request($cb);");
  tlib_pass_if_size_t_equal("end_transaction: one capture per request", 3,
                            captured_count);
  tlib_pass_if_null("end_transaction: no transaction left", NRPRG(txn));
  request_end();
  engine_destroy();
}

/*
 * The request handler's begin handler can't begin a transaction, here because
 * no license key is configured, and the request handler begins one with
 * newrelic_start_transaction() and tlib's default license key. That
 * transaction is the request's: it's ended when frankenphp_handle_request
 * returns, not at the next call, where it would be ended as one begun after a
 * request: a background job.
 */
static void test_api_started_txn_after_failed_begin(void) {
  engine_create("newrelic.license=\n");
  request_start(FAKE_CALL_AND_FINISH);

  tlib_pass_if_null("failed begin: no bootstrap transaction", NRPRG(txn));
  tlib_php_request_eval(
      "$cb = function () {"
      "  newrelic_start_transaction(ini_get('newrelic.appname'),"
      "    'aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa');"
      "  newrelic_name_transaction('started_by_api');"
      "};"
      "frankenphp_handle_request($cb);");

  tlib_pass_if_true(
      "failed begin: no transaction when the real function is entered",
      fake.on_entry[0].txn_is_null, "NRPRG(txn) was not NULL");
  tlib_pass_if_size_t_equal(
      "failed begin: sent when frankenphp_handle_request returns", 1,
      captured_count);
  tlib_pass_if_null("failed begin: no transaction left", NRPRG(txn));
  tlib_pass_if_str_equal("failed begin: keeps its name",
                         "WebTransaction/Custom/started_by_api",
                         captured[0].name);
  tlib_pass_if_false("failed begin: not a background job",
                     captured[0].background, "background=%d",
                     captured[0].background);

  request_end();
  engine_destroy();
}

/*
 * The callback throws. The request's transaction is still open when
 * zend_call_function returns, and the agent's wrapper ends it only after the
 * real function returns, which FrankenPHP does after reporting the exception
 * (frankenphp.c#L908). The exception is on it: Zend calls the Observer end
 * handler while unwinding, and the handler records the exception before
 * zend_exception_error would clear it. The fake leaves the exception pending
 * instead of reporting it, so the worker script catches it here.
 */
static void test_callback_throws(void) {
  int depth = 0;

  engine_create("");
  request_start(FAKE_CALL);

  tlib_php_request_eval(
      "$cb = function () { throw new RuntimeException('direct'); };"
      "try { frankenphp_handle_request($cb); $caught = 'nothing'; }"
      " catch (RuntimeException $e) { $caught = $e->getMessage(); }");

  pass_if_php_string("direct throw: exception reaches the worker script",
                     "direct", "$caught");
  tlib_pass_if_true(
      "direct throw: exception pending when zend_call_function returned",
      fake.exception_after_call[0], "no exception");
  tlib_pass_if_false("direct throw: transaction still open after the call",
                     fake.after_call[0].txn_is_null, "NRPRG(txn) was NULL");
  tlib_pass_if_size_t_equal(
      "direct throw: only the bootstrap sent during the call", 1,
      fake.after_call[0].captured);
  tlib_pass_if_size_t_equal(
      "direct throw: request transaction sent after the return", 2,
      captured_count);
  tlib_pass_if_true("direct throw: exception recorded on the transaction",
                    captured[1].has_error, "the transaction has no error");
  request_end();
  engine_destroy();

  /*
   * Thrown two frames below the callback, on the first call only, with the
   * same handler reused as real worker loops do. The checks at the
   * boundaries show the wrapper ended the throwing request's transaction
   * before the next call; the total alone would not, because a transaction
   * still open at the next call is ended there and sent under the outside
   * handle_request name.
   */
  engine_create("");
  request_start(FAKE_CALL);
  depth = NRPRG_CTX(php_cur_stack_depth);
  tlib_php_request_eval(
      "function nested_inner() { throw new RuntimeException('nested'); }"
      "function nested_middle() { nested_inner(); }"
      "$GLOBALS['throw_calls'] = 0;"
      "$cb = function () {"
      "  if (0 === $GLOBALS['throw_calls']++) { nested_middle(); }"
      "};"
      "try { frankenphp_handle_request($cb); } catch (RuntimeException $e) {}"
      "frankenphp_handle_request($cb);");
  tlib_pass_if_true(
      "nested throw: exception pending when zend_call_function returned",
      fake.exception_after_call[0], "no exception");
  tlib_pass_if_false(
      "nested throw: transaction still open after the throwing call",
      fake.after_call[0].txn_is_null, "NRPRG(txn) was NULL");
  tlib_pass_if_size_t_equal(
      "nested throw: only the bootstrap sent during the call", 1,
      fake.after_call[0].captured);
  tlib_pass_if_true("nested throw: no transaction when the next call starts",
                    fake.on_entry[1].txn_is_null, "NRPRG(txn) was not NULL");
  tlib_pass_if_size_t_equal(
      "nested throw: throwing request's transaction sent first", 2,
      fake.on_entry[1].captured);
  tlib_fail_if_str_equal(
      "nested throw: throwing request's transaction is its own",
      BOOTSTRAP_TXN_NAME, captured[1].name);
  tlib_fail_if_str_equal(
      "nested throw: throwing request's transaction wasn't left open",
      OUTSIDE_HANDLE_REQUEST_TXN_NAME, captured[1].name);
  tlib_pass_if_size_t_equal("nested throw: bootstrap plus two requests", 3,
                            captured_count);
  tlib_pass_if_int_equal("nested throw: stack depth balanced", depth,
                         NRPRG_CTX(php_cur_stack_depth));
  request_end();
  engine_destroy();
}

/*
 * frankenphp_handle_request three user frames deep (nested_main, run, once),
 * as in framework runtimes. The outer frames begin in the bootstrap
 * transaction and end after it.
 */
static void test_nested_call_site(void) {
  int depth = 0;

  engine_create("");
  request_start(FAKE_CALL);
  depth = NRPRG_CTX(php_cur_stack_depth);

  tlib_php_request_eval(
      "class NestedRunner {"
      "  public function run(callable $handler) {"
      "    for ($i = 0; $i < 3; $i++) { $this->once($handler); }"
      "  }"
      "  private function once(callable $handler) {"
      "    return frankenphp_handle_request($handler);"
      "  }"
      "}"
      "function nested_main() {"
      "  (new NestedRunner())->run(function () { return 1; });"
      "}"
      "nested_main();");

  tlib_pass_if_size_t_equal("nested call site: bootstrap plus three requests",
                            4, captured_count);
  tlib_pass_if_int_equal("nested call site: stack depth balanced", depth,
                         NRPRG_CTX(php_cur_stack_depth));
  tlib_pass_if_null("nested call site: no transaction after the loop",
                    NRPRG(txn));

  request_end();
  engine_destroy();
}

/*
 * An exception that leaves the request handler is reported by FrankenPHP
 * after the handler returns, which sets the status to 500. The request's
 * transaction must record both: it ends only after the real function
 * returns.
 */
static void test_uncaught_exception_recorded_with_status_500(void) {
  engine_create("");
  request_start(FAKE_CALL_AND_FINISH);

  tlib_php_request_eval(
      "$cb = function () { throw new RuntimeException('handler failed'); };"
      "frankenphp_handle_request($cb);");

  tlib_pass_if_size_t_equal("uncaught exception: bootstrap plus the request",
                            2, captured_count);
  tlib_pass_if_false("uncaught exception: web transaction",
                     captured[1].background, "background=%d",
                     captured[1].background);
  tlib_pass_if_true("uncaught exception: error recorded", captured[1].has_error,
                    "no error on the request's transaction");
  tlib_pass_if_not_null(
      "uncaught exception: the handler's exception",
      nr_strstr(NRSAFESTR(captured[1].error_message), "handler failed"));
  tlib_pass_if_not_null("uncaught exception: status 500",
                        nr_strstr(NRSAFESTR(captured[1].agent_attributes),
                                  "\"http.statusCode\":500"));
  tlib_pass_if_null("uncaught exception: no transaction left", NRPRG(txn));

  request_end();
  engine_destroy();
}

/*
 * An error group callback that throws while the agent records the request
 * handler's uncaught exception. The agent discards the callback's exception
 * and frees it (valgrind checks the leak), the transaction records the
 * handler's exception, and the exception that FrankenPHP reports is still the
 * handler's.
 */
static void test_throwing_error_group_callback(void) {
  zval* callback_ran = NULL;
  zval* reported = NULL;

  engine_create("");
  request_start(FAKE_CALL_AND_FINISH);

  tlib_php_request_eval(
      "$callback_ran = false;"
      "newrelic_set_error_group_callback(function ($txn, $error) {"
      "  $GLOBALS['callback_ran'] = true;"
      "  throw new LogicException('callback failed');"
      "});"
      "$cb = function () { throw new RuntimeException('handler failed'); };"
      "frankenphp_handle_request($cb);");

  callback_ran = tlib_php_request_eval_expr("$callback_ran");
  tlib_pass_if_zval_is_bool_true("throwing callback: the callback ran",
                                 callback_ran);
  tlib_pass_if_size_t_equal("throwing callback: bootstrap plus the request", 2,
                            captured_count);
  tlib_pass_if_true("throwing callback: error recorded", captured[1].has_error,
                    "no error on the request's transaction");
  tlib_pass_if_not_null(
      "throwing callback: the handler's exception is recorded",
      nr_strstr(NRSAFESTR(captured[1].error_message), "handler failed"));

  reported = tlib_php_request_eval_expr("error_get_last()['message'] ?? ''");
  tlib_pass_if_not_null(
      "throwing callback: FrankenPHP reports the handler's exception",
      nr_strstr(Z_STRVAL_P(reported), "handler failed"));
  tlib_pass_if_null(
      "throwing callback: FrankenPHP doesn't report the callback's",
      nr_strstr(Z_STRVAL_P(reported), "callback failed"));
  tlib_pass_if_null("throwing callback: no exception left", EG(exception));

  nr_php_zval_free(&callback_ran);
  nr_php_zval_free(&reported);
  request_end();
  engine_destroy();
}

/*
 * FrankenPHP flushes the output that is still buffered when the request
 * handler returns, and the agent's auto-RUM output handler injects the
 * browser agent into it then. The worker script's own output buffer, started
 * before the call, sits below the agent's handler and receives the response
 * body.
 */
static void test_buffered_html_gets_browser_agent(void) {
  zval* body = NULL;

  engine_create("");
  request_start(FAKE_CALL_AND_FINISH);

  tlib_php_request_eval(
      "$body = '';"
      "ob_start(function ($out) { $GLOBALS['body'] .= $out; return ''; });"
      "$cb = function () {"
      "  echo '<html><head><title>t</title></head><body>ok</body></html>';"
      "};"
      "frankenphp_handle_request($cb);");

  body = tlib_php_request_eval_expr("$body");
  tlib_pass_if_true("browser agent: body captured",
                    NULL != body && IS_STRING == Z_TYPE_P(body),
                    "$body is not a string");
  if (NULL != body && IS_STRING == Z_TYPE_P(body)) {
    tlib_pass_if_not_null("browser agent: request's body",
                          nr_strstr(Z_STRVAL_P(body), "<body>ok"));
    tlib_pass_if_not_null("browser agent: header injected",
                          nr_strstr(Z_STRVAL_P(body), "window.NREUM"));
    tlib_pass_if_not_null("browser agent: footer injected",
                          nr_strstr(Z_STRVAL_P(body), "NREUM.info"));
  }
  nr_php_zval_free(&body);
  tlib_pass_if_size_t_equal("browser agent: bootstrap plus the request", 2,
                            captured_count);

  request_end();
  engine_destroy();
}

/*
 * The request handler is a worker request only when frankenphp_handle_request
 * calls it. Called directly by the worker script, after the agent wrapped it,
 * it must not begin a transaction.
 */
static void test_direct_call_begins_no_transaction(void) {
  engine_create("");
  request_start(FAKE_CALL);

  tlib_php_request_eval(
      "$cb = function () { return 1; };"
      "frankenphp_handle_request($cb);"
      "$cb();");

  tlib_pass_if_size_t_equal("direct call: bootstrap plus the request only", 2,
                            captured_count);
  tlib_pass_if_null("direct call: no transaction", NRPRG(txn));

  request_end();
  engine_destroy();
}

/*
 * A transaction started in the worker loop between requests is ended at the
 * next frankenphp_handle_request. The client got its response when the call
 * before it returned, so it is a background job, named or not, also in a GET.
 * An unnamed one gets the outside handle_request name, and a named one keeps
 * its name. Captured: [0] bootstrap, [1] request 1, [2] the loop-body
 * transaction, [3] request 2.
 */
static void test_loop_body_txn_ended_as_left(void) {
  engine_create("");
  request_start_web_as(RUN_WORKER_BOOTSTRAP, FAKE_CALL);
  tlib_php_request_eval(
      "$cb = function () { return 1; };"
      "frankenphp_handle_request($cb);"
      "newrelic_start_transaction(ini_get('newrelic.appname'));"
      "frankenphp_handle_request($cb);");
  tlib_pass_if_size_t_equal("loop body unnamed: 4 transactions", 4,
                            captured_count);
  tlib_pass_if_str_equal("loop body unnamed: the outside handle_request name",
                         OUTSIDE_HANDLE_REQUEST_TXN_NAME, captured[2].name);
  tlib_pass_if_true("loop body unnamed: background", captured[2].background,
                    "background=%d", captured[2].background);
  request_end();
  engine_destroy();

  engine_create("");
  request_start_web_as(RUN_WORKER_BOOTSTRAP, FAKE_CALL);
  tlib_php_request_eval(
      "$cb = function () { return 1; };"
      "frankenphp_handle_request($cb);"
      "newrelic_start_transaction(ini_get('newrelic.appname'));"
      "newrelic_name_transaction('loop_body');"
      "frankenphp_handle_request($cb);");
  tlib_pass_if_size_t_equal("loop body named: 4 transactions", 4,
                            captured_count);
  tlib_pass_if_str_equal("loop body named: keeps its name",
                         "OtherTransaction/Custom/loop_body", captured[2].name);
  tlib_pass_if_true("loop body named: background", captured[2].background,
                    "background=%d", captured[2].background);
  request_end();
  engine_destroy();
}

/*
 * A framework that names the transaction started between requests, as an
 * action, wins over the outside handle_request name: the transaction keeps the
 * framework's name and path type, and is a background job. Captured: [0]
 * bootstrap, [1] request 1, [2] the loop-body transaction, [3] request 2.
 */
static void test_loop_body_txn_named_by_framework_keeps_its_name(void) {
  engine_create("");
  request_start_web_as(RUN_WORKER_BOOTSTRAP, FAKE_CALL);
  tlib_php_request_eval(
      "$cb = function () { return 1; };"
      "frankenphp_handle_request($cb);"
      "newrelic_start_transaction(ini_get('newrelic.appname'));");
  tlib_pass_if_not_null("framework-named: a loop-body transaction", NRPRG(txn));
  nr_txn_set_path("test", NRPRG(txn), "fw_action", NR_PATH_TYPE_ACTION,
                  NR_OK_TO_OVERWRITE);
  tlib_php_request_eval("frankenphp_handle_request($cb);");

  tlib_pass_if_size_t_equal("framework-named: 4 transactions", 4,
                            captured_count);
  tlib_pass_if_str_equal("framework-named: keeps its name and path type",
                         "OtherTransaction/Action/fw_action", captured[2].name);
  tlib_pass_if_true("framework-named: background", captured[2].background,
                    "background=%d", captured[2].background);
  request_end();
  engine_destroy();
}

/*
 * A thread that RINIT took for classic mode is a worker thread when a call to
 * frankenphp_handle_request returns with no exception pending: classic mode
 * throws before calling the request handler. Here RINIT misses the variable.
 * For a request handler that the begin handler never sees, only the return
 * confirms the thread. By then FrankenPHP has set up the first request, so the
 * open transaction has recorded it, and it is discarded. The discard doesn't
 * consume the metric that says RINIT missed the thread, so it stays pending,
 * for the thread's next transaction.
 */
static void test_confirmed_by_return(void) {
  size_t unwrapped = 0;
  size_t i;

  /*
   * Handlers that the begin handler never sees: an internal function or a
   * trampoline, which the agent doesn't wrap, and a closure that ran before
   * it was passed in.
   */
  for (i = 0; i < CASE_COUNT(rejected_callables); i++) {
    char* code;
    char msg[128];

    unwrapped += 1;
    code = nr_formatf("$cb = %s; frankenphp_handle_request($cb);",
                      rejected_callables[i].expr);

    engine_create("");
    request_start_web_as(RUN_BOOTSTRAP_URI_NO_ENV, FAKE_CALL);
    tlib_php_request_eval(callable_setup);
    tlib_php_request_eval(code);

    snprintf(msg, sizeof(msg), "confirmed, %s: no transaction left",
             rejected_callables[i].label);
    tlib_pass_if_null(msg, NRPRG(txn));
    snprintf(msg, sizeof(msg), "confirmed, %s: a worker thread",
             rejected_callables[i].label);
    tlib_pass_if_int_equal(msg, NR_PHP_FRANKENPHP_THREAD_WORKER,
                           nr_php_frankenphp_thread_role());
    snprintf(msg, sizeof(msg), "confirmed, %s: nothing sent",
             rejected_callables[i].label);
    tlib_pass_if_size_t_equal(msg, 0, captured_count);
    snprintf(msg, sizeof(msg), "confirmed, %s: detectedLate pending",
             rejected_callables[i].label);
    tlib_pass_if_true(msg, detected_late_pending(), "pending=%u",
                      nr_php_frankenphp_thread_pending_metrics());

    request_end();
    engine_destroy();
    nr_free(code);
  }
  tlib_pass_if_size_t_equal("confirmed: every unwrapped case ran",
                            CASE_COUNT(rejected_callables), unwrapped);

  engine_create("");
  request_start_web_as(RUN_BOOTSTRAP_URI_NO_ENV, FAKE_CALL);
  tlib_php_request_eval(
      "$cb = function () { return 1; };"
      "$cb();"
      "frankenphp_handle_request($cb);");
  tlib_pass_if_null("confirmed, warmed-up closure: no transaction left",
                    NRPRG(txn));
  tlib_pass_if_int_equal("confirmed, warmed-up closure: a worker thread",
                         NR_PHP_FRANKENPHP_THREAD_WORKER,
                         nr_php_frankenphp_thread_role());
  tlib_pass_if_size_t_equal("confirmed, warmed-up closure: nothing sent", 0,
                            captured_count);
  tlib_pass_if_true("confirmed, warmed-up closure: detectedLate pending",
                    detected_late_pending(), "pending=%u",
                    nr_php_frankenphp_thread_pending_metrics());
  request_end();
  engine_destroy();

  /*
   * The request handler replaces the open transaction during the first call.
   * It is a __call trampoline, which the begin handler never sees, so only the
   * return confirms the thread, and by then the replacement has recorded the
   * first request too, so it is discarded.
   */
  engine_create("");
  request_start_web_as(RUN_BOOTSTRAP_URI_NO_ENV, FAKE_CALL);
  tlib_php_request_eval(
      "class AppnameT {"
      "  public function __call($name, $args) {"
      "    $GLOBALS['replaced']"
      "        = newrelic_set_appname(ini_get('newrelic.appname'));"
      "    return 1;"
      "  }"
      "}"
      "$cb = [new AppnameT(), 'anything'];"
      "frankenphp_handle_request($cb);");
  {
    zval* replaced = tlib_php_request_eval_expr("$replaced");

    tlib_pass_if_zval_is_bool_true(
        "confirmed, set_appname: a replacement began", replaced);
    nr_php_zval_free(&replaced);
  }
  tlib_pass_if_null("confirmed, set_appname: no transaction left", NRPRG(txn));
  tlib_pass_if_int_equal("confirmed, set_appname: a worker thread",
                         NR_PHP_FRANKENPHP_THREAD_WORKER,
                         nr_php_frankenphp_thread_role());
  tlib_pass_if_size_t_equal("confirmed, set_appname: nothing sent", 0,
                            captured_count);
  tlib_pass_if_true("confirmed, set_appname: detectedLate pending",
                    detected_late_pending(), "pending=%u",
                    nr_php_frankenphp_thread_pending_metrics());
  request_end();
  engine_destroy();

  /*
   * A handler that the begin handler sees. The begin handler confirms the
   * thread before the first request runs, so the RINIT transaction is sent as
   * the bootstrap when request 1's handler begins, and request 1 has a
   * transaction of its own. Captured: [0] the RINIT transaction, [1] request
   * 1, [2] request 2.
   */
  engine_create("");
  request_start_web_as(RUN_BOOTSTRAP_URI_NO_ENV, FAKE_CALL);
  tlib_php_request_eval(
      "$cb = function () { return 1; };"
      "frankenphp_handle_request($cb);"
      "frankenphp_handle_request($cb);");
  tlib_pass_if_size_t_equal(
      "confirmed, plain closure: nothing sent on entry to call 1", 0,
      fake.on_entry[0].captured);
  tlib_pass_if_size_t_equal(
      "confirmed, plain closure: the bootstrap sent during call 1", 1,
      fake.after_call[0].captured);
  tlib_pass_if_size_t_equal(
      "confirmed, plain closure: request 1 sent when call 1 returned", 2,
      fake.on_entry[1].captured);
  tlib_pass_if_true(
      "confirmed, plain closure: no transaction when call 2 is entered",
      fake.on_entry[1].txn_is_null, "NRPRG(txn) was not NULL");
  tlib_pass_if_size_t_equal(
      "confirmed, plain closure: the bootstrap and two requests", 3,
      captured_count);
  tlib_pass_if_str_equal("confirmed, plain closure: the bootstrap",
                         BOOTSTRAP_TXN_NAME, captured[0].name);
  tlib_pass_if_true("confirmed, plain closure: the bootstrap is background",
                    captured[0].background, "background=%d",
                    captured[0].background);
  tlib_fail_if_str_equal("confirmed, plain closure: request 1",
                         BOOTSTRAP_TXN_NAME, captured[1].name);
  tlib_fail_if_str_equal("confirmed, plain closure: request 2",
                         BOOTSTRAP_TXN_NAME, captured[2].name);
  request_end();
  tlib_pass_if_size_t_equal("confirmed, plain closure: nothing more sent", 3,
                            captured_count);
  engine_destroy();
}

/*
 * The functions that test_handler_called_from_user_code_keeps_its_segment
 * passes to frankenphp_handle_request and calls itself.
 */
static const char direct_call_setup[]
    = "function direct_handler() { return 1; }"
      "function other_fn() { return 1; }"
      "function direct_thrower() { throw new LogicException('direct'); }";

/*
 * A request handler that user code calls itself is recorded like any other
 * function the agent wraps: it gets its own segment, in classic mode and in
 * worker mode, and the stack depth stays balanced, also when it throws. A call
 * from frankenphp_handle_request still gets no segment of its own.
 */
static void test_handler_called_from_user_code_keeps_its_segment(void) {
  int depth = 0;

  /* Classic mode. */
  engine_create("");
  request_start_as(RUN_CLASSIC, FAKE_THROW_NOT_WORKER);
  NR_PHP_PROCESS_GLOBALS(expensive_min) = 0;
  tlib_php_request_eval(direct_call_setup);
  depth = NRPRG_CTX(php_cur_stack_depth);
  tlib_php_request_eval(
      "try { frankenphp_handle_request('direct_handler'); }"
      " catch (RuntimeException $e) { direct_handler(); }"
      "other_fn();");
  tlib_pass_if_int_equal("user code, classic: stack depth balanced", depth,
                         NRPRG_CTX(php_cur_stack_depth));
  request_end();
  tlib_pass_if_size_t_equal("user code, classic: one transaction", 1,
                            captured_count);
  tlib_pass_if_true(
      "user code, classic: the positive control has its segment",
      segment_names_have(captured[0].segment_names, "Custom/other_fn"),
      "segment_names=%s", NRSAFESTR(captured[0].segment_names));
  tlib_pass_if_true(
      "user code, classic: the handler has its segment",
      segment_names_have(captured[0].segment_names, "Custom/direct_handler"),
      "segment_names=%s", NRSAFESTR(captured[0].segment_names));
  engine_destroy();

  /* Classic mode, with a handler that throws. */
  engine_create("");
  request_start_as(RUN_CLASSIC, FAKE_THROW_NOT_WORKER);
  NR_PHP_PROCESS_GLOBALS(expensive_min) = 0;
  tlib_php_request_eval(direct_call_setup);
  depth = NRPRG_CTX(php_cur_stack_depth);
  tlib_php_request_eval(
      "try { frankenphp_handle_request('direct_thrower'); }"
      " catch (RuntimeException $e) {}"
      "try { direct_thrower(); } catch (LogicException $e) {}");
  tlib_pass_if_int_equal("user code, throwing: stack depth balanced", depth,
                         NRPRG_CTX(php_cur_stack_depth));
  request_end();
  tlib_pass_if_size_t_equal("user code, throwing: one transaction", 1,
                            captured_count);
  tlib_pass_if_true(
      "user code, throwing: the handler has its segment",
      segment_names_have(captured[0].segment_names, "Custom/direct_thrower"),
      "segment_names=%s", NRSAFESTR(captured[0].segment_names));
  tlib_pass_if_false("user code, throwing: no error on the transaction",
                     captured[0].has_error, "the transaction has an error");
  engine_destroy();

  /*
   * Worker mode. Captured: [0] bootstrap, [1] request 1, [2] the loop-body
   * transaction, [3] request 2.
   */
  engine_create("");
  request_start_as(RUN_WORKER_BOOTSTRAP, FAKE_CALL);
  NR_PHP_PROCESS_GLOBALS(expensive_min) = 0;
  tlib_php_request_eval(direct_call_setup);
  tlib_php_request_eval(
      "frankenphp_handle_request('direct_handler');"
      "newrelic_start_transaction(ini_get('newrelic.appname'));"
      "direct_handler();"
      "frankenphp_handle_request('direct_handler');");
  tlib_pass_if_size_t_equal("user code, worker: 4 transactions", 4,
                            captured_count);
  tlib_pass_if_true(
      "user code, worker: the loop body has the handler's segment",
      segment_names_have(captured[2].segment_names, "Custom/direct_handler"),
      "segment_names=%s", NRSAFESTR(captured[2].segment_names));
  tlib_pass_if_false(
      "user code, worker: request 1 has no segment for the handler",
      segment_names_have(captured[1].segment_names, "Custom/direct_handler"),
      "segment_names=%s", NRSAFESTR(captured[1].segment_names));
  tlib_pass_if_false(
      "user code, worker: request 2 has no segment for the handler",
      segment_names_have(captured[3].segment_names, "Custom/direct_handler"),
      "segment_names=%s", NRSAFESTR(captured[3].segment_names));
  request_end();
  engine_destroy();
}

/*
 * A transaction started in the worker loop between requests and no longer
 * recording at the next frankenphp_handle_request is ended there too, before
 * the real function runs: sent with its own name if the worker script ended
 * it early with newrelic_end_of_transaction(), discarded if it ignored it.
 * Either way it is a background job from its begin, so the one ended early is
 * sent as one, also in a GET.
 */
static void test_loop_body_txn_not_recording(void) {
  engine_create("");
  request_start_web_as(RUN_WORKER_BOOTSTRAP, FAKE_CALL);
  tlib_php_request_eval(
      "$cb = function () { return 1; };"
      "frankenphp_handle_request($cb);"
      "newrelic_start_transaction(ini_get('newrelic.appname'));"
      "newrelic_name_transaction('loop_body');"
      "newrelic_end_of_transaction();"
      "frankenphp_handle_request($cb);");
  tlib_pass_if_size_t_equal("loop body ended early: 4 transactions", 4,
                            captured_count);
  tlib_pass_if_size_t_equal(
      "loop body ended early: sent before the real function", 3,
      fake.on_entry[1].captured);
  tlib_pass_if_true(
      "loop body ended early: no transaction when the real function is "
      "entered",
      fake.on_entry[1].txn_is_null, "NRPRG(txn) was not NULL");
  tlib_pass_if_str_equal("loop body ended early: keeps its name",
                         "OtherTransaction/Custom/loop_body", captured[2].name);
  request_end();
  engine_destroy();

  engine_create("");
  request_start_web_as(RUN_WORKER_BOOTSTRAP, FAKE_CALL);
  tlib_php_request_eval(
      "$cb = function () { return 1; };"
      "frankenphp_handle_request($cb);"
      "newrelic_start_transaction(ini_get('newrelic.appname'));"
      "newrelic_ignore_transaction();"
      "frankenphp_handle_request($cb);");
  tlib_pass_if_size_t_equal("loop body ignored: 3 transactions", 3,
                            captured_count);
  tlib_pass_if_size_t_equal("loop body ignored: nothing sent for it", 2,
                            fake.on_entry[1].captured);
  tlib_pass_if_true(
      "loop body ignored: no transaction when the real function is entered",
      fake.on_entry[1].txn_is_null, "NRPRG(txn) was not NULL");
  request_end();
  engine_destroy();
}

/*
 * A worker script that replaces the bootstrap transaction before its first
 * call, ending it and starting another one.
 */
static const char bootstrap_replacement_code[]
    = "newrelic_end_transaction();"
      "newrelic_start_transaction(ini_get('newrelic.appname'));"
      "$cb = function () { return 1; };"
      "frankenphp_handle_request($cb);";

/*
 * Passes if bootstrap_replacement_code recorded the RINIT bootstrap, the
 * replacement as the bootstrap too, sent at the first call, and request 1.
 */
static void pass_if_replacement_sent_as_bootstrap(const char* label) {
  char msg[160];

  snprintf(msg, sizeof(msg), "%s: the bootstrap, the replacement, request 1",
           label);
  tlib_pass_if_size_t_equal(msg, 3, captured_count);
  snprintf(msg, sizeof(msg), "%s: the RINIT bootstrap", label);
  tlib_pass_if_str_equal(msg, BOOTSTRAP_TXN_NAME, captured[0].name);
  snprintf(msg, sizeof(msg), "%s: the replacement sent at the first call",
           label);
  tlib_pass_if_size_t_equal(msg, 2, fake.on_entry[0].captured);
  snprintf(msg, sizeof(msg), "%s: the replacement is named as the bootstrap",
           label);
  tlib_pass_if_str_equal(msg, BOOTSTRAP_TXN_NAME, captured[1].name);
  snprintf(msg, sizeof(msg), "%s: the replacement is background", label);
  tlib_pass_if_true(msg, captured[1].background, "background=%d",
                    captured[1].background);
  snprintf(msg, sizeof(msg), "%s: request 1 is its own", label);
  tlib_fail_if_str_equal(msg, BOOTSTRAP_TXN_NAME, captured[2].name);
}

/*
 * A transaction that replaces the bootstrap before the first call records
 * the rest of the bootstrap. It is sent as the bootstrap at the first call,
 * not as a web transaction named after the worker script.
 */
static void test_bootstrap_replaced_before_first_call(void) {
  engine_create("");
  request_start_web_as(RUN_WORKER_BOOTSTRAP, FAKE_CALL);
  tlib_php_request_eval(bootstrap_replacement_code);
  pass_if_replacement_sent_as_bootstrap("replaced bootstrap");
  request_end();
  engine_destroy();
}

/*
 * The bootstrap transaction is a background job from its begin, before the
 * begin decides whether to install the auto-RUM output handler, which
 * doesn't check again later. So the bootstrap gets no auto-RUM handler. A
 * classic-mode GET in the same engine is the positive control: it gets one.
 */
static void test_bootstrap_background_from_begin(void) {
  const char* handlers = "implode(',', ob_list_handlers())";

  engine_create("");

  request_start_web_as(RUN_WORKER_BOOTSTRAP, FAKE_RETURN_ONLY);
  tlib_pass_if_not_null("background from begin: a bootstrap transaction",
                        NRPRG(txn));
  if (NULL != NRPRG(txn)) {
    tlib_pass_if_int_equal("background from begin: background", 1,
                           NRPRG(txn)->status.background);
  }
  pass_if_php_string("background from begin: no auto-RUM handler", "",
                     handlers);
  request_end();

  request_start_web_as(RUN_CLASSIC, FAKE_THROW_NOT_WORKER);
  pass_if_php_string("classic GET: the auto-RUM handler", "New Relic auto-RUM",
                     handlers);
  request_end();

  engine_destroy();
}

/*
 * A bootstrap that is a background job from its begin isn't made one again
 * at the first call. Once its name is frozen, here by the browser agent's
 * footer while it is still recording, that would be refused, and the refusal
 * would add a supportability metric to the bootstrap.
 */
static void test_frozen_background_bootstrap_not_marked_again(void) {
  engine_create("");
  request_start_web_as(RUN_WORKER_BOOTSTRAP, FAKE_CALL);
  tlib_php_request_eval(
      "newrelic_get_browser_timing_header();"
      "newrelic_get_browser_timing_footer();");
  tlib_pass_if_true("frozen background bootstrap: frozen, a background job",
                    NULL != NRPRG(txn) && NRTXN(status.path_is_frozen)
                        && NRTXN(status.background),
                    "txn=%p", (void*)NRPRG(txn));

  tlib_php_request_eval(
      "$cb = function () { return 1; };"
      "frankenphp_handle_request($cb);");
  tlib_pass_if_size_t_equal(
      "frozen background bootstrap: the bootstrap and request 1", 2,
      captured_count);
  tlib_pass_if_str_equal("frozen background bootstrap: the bootstrap",
                         BOOTSTRAP_TXN_NAME, captured[0].name);
  tlib_pass_if_false("frozen background bootstrap: no refused change",
                     captured[0].background_change_prevented,
                     "background_status_change_prevented was added");

  request_end();
  engine_destroy();
}

/*
 * A replacement bootstrap that the worker script names is a background job
 * too, because no HTTP request is in progress before the first call. Here
 * newrelic_set_appname() replaces the RINIT transaction, which it discards by
 * default. The replacement keeps its name. It is sent at the first call, or,
 * when the boot fails, at the end of the script run, and then not with the
 * status that the failed boot leaves.
 */
static void test_named_bootstrap_replacement_is_background(void) {
  static const char replace_and_name[]
      = "newrelic_set_appname(ini_get('newrelic.appname'));"
        "newrelic_name_transaction('boot');";

  engine_create("");

  request_start_web_as(RUN_WORKER_BOOTSTRAP, FAKE_CALL);
  tlib_php_request_eval(replace_and_name);
  tlib_php_request_eval(
      "$cb = function () { return 1; };"
      "frankenphp_handle_request($cb);");
  tlib_pass_if_size_t_equal("named replacement: it and request 1", 2,
                            captured_count);
  tlib_pass_if_str_equal("named replacement: keeps its name",
                         "OtherTransaction/Custom/boot", captured[0].name);
  tlib_pass_if_true("named replacement: background", captured[0].background,
                    "background=%d", captured[0].background);
  tlib_fail_if_str_equal("named replacement: request 1 is its own",
                         "OtherTransaction/Custom/boot", captured[1].name);
  request_end();

  request_start_web_as(RUN_WORKER_BOOTSTRAP, FAKE_CALL);
  tlib_php_request_eval(replace_and_name);
  tlib_php_request_eval("newrelic_notice_error('boot failed');");
  /* The status that a worker script's fatal error leaves. */
  SG(sapi_headers).http_response_code = 500;
  request_end();
  tlib_pass_if_size_t_equal("named failed boot: one transaction", 1,
                            captured_count);
  tlib_pass_if_str_equal("named failed boot: keeps its name",
                         "OtherTransaction/Custom/boot", captured[0].name);
  tlib_pass_if_true("named failed boot: background", captured[0].background,
                    "background=%d", captured[0].background);
  tlib_pass_if_true("named failed boot: has the error", captured[0].has_error,
                    "the transaction has no error");
  tlib_pass_if_null("named failed boot: no status 500",
                    nr_strstr(NRSAFESTR(captured[0].agent_attributes),
                              "\"http.statusCode\":500"));

  engine_destroy();
}

/*
 * A worker script that fails before its first call, simulated with
 * newrelic_notice_error(), after newrelic_set_appname() replaced the RINIT
 * transaction, which it discards by default, is still recorded as the
 * bootstrap. The replacement is unnamed, and it is sent at the end of the
 * script run, with the bootstrap name and the error.
 */
static void test_failed_boot_after_set_appname(void) {
  engine_create("");
  request_start_web_as(RUN_WORKER_BOOTSTRAP, FAKE_CALL);

  tlib_php_request_eval(
      "newrelic_set_appname(ini_get('newrelic.appname'));"
      "newrelic_notice_error('boot failed');");
  request_end();

  tlib_pass_if_size_t_equal("failed boot after set_appname: one transaction", 1,
                            captured_count);
  tlib_pass_if_str_equal("failed boot after set_appname: the bootstrap",
                         BOOTSTRAP_TXN_NAME, captured[0].name);
  tlib_pass_if_true("failed boot after set_appname: background",
                    captured[0].background, "background=%d",
                    captured[0].background);
  tlib_pass_if_true("failed boot after set_appname: has the error",
                    captured[0].has_error, "the transaction has no error");
  tlib_pass_if_str_equal("failed boot after set_appname: the error message",
                         "boot failed", captured[0].error_message);

  engine_destroy();
}

/*
 * The code that the teardown tests run while FrankenPHP shuts the bootstrap's
 * request down: each begins a transaction, and says whether it did in $begun.
 */
static const struct {
  const char* label;
  const char* code;
} teardown_cases[] = {
    {"start_transaction",
     "$begun = newrelic_start_transaction(ini_get('newrelic.appname'));"},
    {"set_appname",
     "$begun = newrelic_set_appname(ini_get('newrelic.appname'));"},
};

/*
 * FrankenPHP shuts the bootstrap's request down inside the first call, after
 * the agent's wrapper ended the bootstrap transaction and before the begin
 * handler runs, and that runs user code: output buffer callbacks and session
 * save handlers. Then it waits for a request in the same call. A transaction
 * that code begins is open when the begin handler runs, and has been open
 * across that wait, which its duration would report. The begin handler
 * discards it, and then begins the worker request's own transaction, instead
 * of overwriting the open one, which nothing would send or free (valgrind
 * checks the leak). Captured: [0] the bootstrap that the wrapper ended, [1]
 * request 1.
 */
static void test_txn_begun_in_bootstrap_teardown_is_discarded(void) {
  size_t i;

  for (i = 0; i < CASE_COUNT(teardown_cases); i++) {
    const char* label = teardown_cases[i].label;
    char msg[160];

    engine_create("");
    request_start_web_as(RUN_WORKER_BOOTSTRAP, FAKE_CALL);
    fake.code_before_call = teardown_cases[i].code;

    tlib_php_request_eval(
        "$cb = function () { return 1; };"
        "frankenphp_handle_request($cb);");

    snprintf(msg, sizeof(msg), "teardown, %s: a transaction began", label);
    pass_if_php_bool(msg, true, "$begun");
    snprintf(msg, sizeof(msg), "teardown, %s: the bootstrap and request 1",
             label);
    tlib_pass_if_size_t_equal(msg, 2, captured_count);
    if (2 == captured_count) {
      snprintf(msg, sizeof(msg), "teardown, %s: the bootstrap", label);
      tlib_pass_if_str_equal(msg, BOOTSTRAP_TXN_NAME, captured[0].name);
      snprintf(msg, sizeof(msg), "teardown, %s: request 1 is its own", label);
      tlib_fail_if_str_equal(msg, BOOTSTRAP_TXN_NAME, captured[1].name);
      tlib_fail_if_str_equal(msg, OUTSIDE_HANDLE_REQUEST_TXN_NAME,
                             captured[1].name);
      snprintf(msg, sizeof(msg), "teardown, %s: request 1 is a web transaction",
               label);
      tlib_pass_if_false(msg, captured[1].background, "background=%d",
                         captured[1].background);
      snprintf(msg, sizeof(msg), "teardown, %s: request 1's outcome metric",
               label);
      pass_if_carries_once(msg, &captured[1],
                           NR_PHP_FRANKENPHP_METRIC_INSTRUMENTED);
    }

    request_end();
    snprintf(msg, sizeof(msg), "teardown, %s: nothing more at the end", label);
    tlib_pass_if_size_t_equal(msg, 2, captured_count);
    engine_destroy();
  }
}

/*
 * On an unsupported version a transaction can begin in the bootstrap teardown
 * too: nr_php_txn_begin refuses only while a worker request is in progress,
 * and none is yet. The begin handler discards it before it checks the mode,
 * as on an instrumented thread. Kept open, request 1 would run into it, and
 * the end of the call would send it with request 1's segments, its uncaught
 * exception and its request data, although an unsupported worker records no
 * worker request transactions.
 */
static void test_txn_begun_in_bootstrap_teardown_unsupported(void) {
  size_t i;
  size_t j;

  for (i = 0; i < CASE_COUNT(teardown_cases); i++) {
    const char* label = teardown_cases[i].label;
    char msg[160];

    engine_create_version("", "v1.11.1");
    request_start_web_as(RUN_WORKER_BOOTSTRAP, FAKE_CALL_AND_FINISH);
    NR_PHP_PROCESS_GLOBALS(expensive_min) = 0;
    fake.code_before_call = teardown_cases[i].code;

    tlib_php_request_eval(
        "function request_one_work() { return 1; }"
        "$ran = false;"
        "$cb = function () {"
        "  $GLOBALS['ran'] = (1 === request_one_work());"
        "  throw new RuntimeException('request one failed');"
        "};"
        "frankenphp_handle_request($cb);");

    snprintf(msg, sizeof(msg), "unsupported teardown, %s: a transaction began",
             label);
    pass_if_php_bool(msg, true, "$begun");
    snprintf(msg, sizeof(msg), "unsupported teardown, %s: request 1 ran",
             label);
    pass_if_php_bool(msg, true, "$ran");
    snprintf(msg, sizeof(msg),
             "unsupported teardown, %s: no transaction in request 1", label);
    tlib_pass_if_true(msg, fake.after_call[0].txn_is_null,
                      "NRPRG(txn) was not NULL");
    snprintf(msg, sizeof(msg), "unsupported teardown, %s: the bootstrap only",
             label);
    tlib_pass_if_size_t_equal(msg, 1, captured_count);
    snprintf(msg, sizeof(msg), "unsupported teardown, %s: the bootstrap",
             label);
    tlib_pass_if_str_equal(msg, BOOTSTRAP_TXN_NAME, captured[0].name);

    for (j = 0; j < captured_count; j++) {
      snprintf(msg, sizeof(msg),
               "unsupported teardown, %s: no request 1 segment in [%zu]", label,
               j);
      tlib_pass_if_false(
          msg,
          segment_names_have(captured[j].segment_names,
                             "Custom/request_one_work"),
          "segment_names=%s", NRSAFESTR(captured[j].segment_names));
      snprintf(msg, sizeof(msg),
               "unsupported teardown, %s: no request 1 exception in [%zu]",
               label, j);
      tlib_pass_if_null(msg, nr_strstr(NRSAFESTR(captured[j].error_message),
                                       "request one failed"));
    }

    request_end();
    snprintf(msg, sizeof(msg),
             "unsupported teardown, %s: nothing more at the end", label);
    tlib_pass_if_size_t_equal(msg, 1, captured_count);
    engine_destroy();
  }
}

/*
 * tlib's default INI doesn't capture request parameters, which the tests of a
 * transaction's request data need.
 */
#define REQUEST_DATA_INI "newrelic.attributes.include=request.parameters.*\n"

/*
 * Passes if the capture has the request data that FAKE_CALL_WITH_REQUEST_DATA
 * gives the request of the given call: the request URI, which the agent keeps
 * without its query string, and the request parameter, which is the number of
 * the call. The JSON escapes the slash.
 */
static void pass_if_has_request_data(const char* label,
                                     const captured_txn_t* c,
                                     int call) {
  char msg[160];
  char* parameter = nr_formatf("\"request.parameters.id\":\"%d\"", call);

  snprintf(msg, sizeof(msg), "%s: request.uri", label);
  tlib_pass_if_not_null(msg, nr_strstr(NRSAFESTR(c->agent_attributes),
                                       "\"request.uri\":\"\\/r\""));
  snprintf(msg, sizeof(msg), "%s: request.parameters.id of call %d", label,
           call);
  tlib_pass_if_true(
      msg, NULL != nr_strstr(NRSAFESTR(c->agent_attributes), parameter),
      "agent_attributes=%s", NRSAFESTR(c->agent_attributes));
  nr_free(parameter);
}

/*
 * Passes if the capture is a worker request's transaction with the request
 * data of the given call and a queue start, as the positive control for a
 * transaction begun after the request.
 */
static void pass_if_worker_request_with_data(const char* label,
                                             const captured_txn_t* c,
                                             int call) {
  char msg[160];

  pass_if_has_request_data(label, c, call);
  snprintf(msg, sizeof(msg), "%s: a queue start", label);
  tlib_pass_if_true(msg, 0 != c->queue_start, "queue_start=" NR_TIME_FMT,
                    c->queue_start);
  snprintf(msg, sizeof(msg), "%s: not background", label);
  tlib_pass_if_false(msg, c->background, "background=%d", c->background);
}

/*
 * Passes if the capture is a transaction begun after the worker request of
 * the given call: it has that request's data, it is a background job, and it
 * has no queue start.
 */
static void pass_if_after_request_with_data(const char* label,
                                            const captured_txn_t* c,
                                            int call) {
  char msg[160];

  pass_if_has_request_data(label, c, call);
  snprintf(msg, sizeof(msg), "%s: background", label);
  tlib_pass_if_true(msg, c->background, "background=%d", c->background);
  snprintf(msg, sizeof(msg), "%s: no queue start", label);
  tlib_pass_if_time_equal(msg, 0, c->queue_start);
}

/*
 * A transaction started between requests is the last request's
 * after-response work. It keeps the data that the superglobals still hold,
 * which are request 1's, not request 2's, but not the queue start from
 * request 1's X-Request-Start, which would measure request 1. Captured: [0]
 * bootstrap, [1] request 1, [2] the loop-body transaction, [3] request 2.
 */
static void test_outside_handle_request_txn_keeps_request_data(void) {
  engine_create(REQUEST_DATA_INI);
  request_start_web_as(RUN_WORKER_BOOTSTRAP, FAKE_CALL_WITH_REQUEST_DATA);
  tlib_php_request_eval(
      "$cb = function () { return 1; };"
      "frankenphp_handle_request($cb);"
      "newrelic_start_transaction(ini_get('newrelic.appname'));"
      "frankenphp_handle_request($cb);");

  tlib_pass_if_size_t_equal("request data: 4 transactions", 4, captured_count);
  pass_if_worker_request_with_data("request data, request 1", &captured[1], 1);
  pass_if_after_request_with_data("request data, between requests",
                                  &captured[2], 1);
  pass_if_worker_request_with_data("request data, request 2", &captured[3], 2);
  request_end();
  engine_destroy();
}

/*
 * Whether the worker script has made its first call lasts for one worker
 * lifetime. After a lifetime with two calls, the next one on the same thread
 * starts again before its first call, so a replacement bootstrap gets the
 * bootstrap name, not the outside handle_request one.
 */
static void test_second_worker_lifetime(void) {
  engine_create("");

  request_start_web_as(RUN_WORKER_BOOTSTRAP, FAKE_CALL);
  tlib_php_request_eval(
      "$cb = function () { return 1; };"
      "frankenphp_handle_request($cb);"
      "frankenphp_handle_request($cb);");
  tlib_pass_if_size_t_equal("first lifetime: bootstrap plus two requests", 3,
                            captured_count);
  tlib_pass_if_true("first lifetime: requests started",
                    nr_php_frankenphp_requests_started(),
                    "requests_started was false");
  request_end();

  request_start_web_as(RUN_WORKER_BOOTSTRAP, FAKE_CALL);
  tlib_php_request_eval(bootstrap_replacement_code);
  pass_if_replacement_sent_as_bootstrap("second lifetime");
  request_end();

  engine_destroy();
}

/*
 * The wrapper records the worker script's first call on every thread, also
 * on one that RINIT took for classic mode. There, a request handler that the
 * begin handler never sees, such as a trampoline, confirms the thread only
 * when call 1 returns, and request 1 must already count as after the first
 * call. RSHUTDOWN forgets it.
 */
static void test_requests_started_on_canary_thread(void) {
  size_t trampolines = 0;
  size_t i;

  engine_create("");
  for (i = 0; i < CASE_COUNT(rejected_callables); i++) {
    char* code;
    char msg[128];

    if (NULL == nr_strstr(rejected_callables[i].label, "trampoline")) {
      continue;
    }
    trampolines += 1;
    code = nr_formatf("$cb = %s; frankenphp_handle_request($cb);",
                      rejected_callables[i].expr);

    request_start_web_as(RUN_BOOTSTRAP_URI_NO_ENV, FAKE_CALL);
    tlib_php_request_eval(callable_setup);
    tlib_php_request_eval(code);

    snprintf(msg, sizeof(msg), "canary, %s: a classic-mode thread in call 1",
             rejected_callables[i].label);
    tlib_pass_if_int_equal(msg, NR_PHP_FRANKENPHP_THREAD_CLASSIC,
                           fake.on_entry[0].role);
    snprintf(msg, sizeof(msg), "canary, %s: requests started in call 1",
             rejected_callables[i].label);
    tlib_pass_if_true(msg, fake.on_entry[0].requests_started,
                      "requests_started was false");

    request_end();
    snprintf(msg, sizeof(msg), "canary, %s: forgotten at RSHUTDOWN",
             rejected_callables[i].label);
    tlib_pass_if_false(msg, nr_php_frankenphp_requests_started(),
                       "requests_started was true");
    nr_free(code);
  }
  tlib_pass_if_size_t_equal("canary: both trampoline cases ran", 2,
                            trampolines);
  engine_destroy();
}

/*
 * The wrapper records the first call also when no transaction was open for
 * it to end. Here no license key is configured, so neither RINIT nor the
 * begin handler begins one, as when the app isn't connected to the daemon yet.
 * A transaction that the worker script starts after call 1 is sent at call 2
 * as an outside handle_request one, not as the bootstrap.
 */
static void test_requests_started_without_open_txn(void) {
  engine_create("newrelic.license=\n");
  request_start_web_as(RUN_WORKER_BOOTSTRAP, FAKE_CALL);

  tlib_pass_if_null("no open transaction: no bootstrap transaction",
                    NRPRG(txn));
  tlib_php_request_eval(
      "$cb = function () { return 1; };"
      "frankenphp_handle_request($cb);"
      "newrelic_start_transaction(ini_get('newrelic.appname'),"
      "  'aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa');"
      "frankenphp_handle_request($cb);");

  tlib_pass_if_size_t_equal("no open transaction: one transaction", 1,
                            captured_count);
  tlib_pass_if_size_t_equal("no open transaction: sent at call 2", 1,
                            fake.on_entry[1].captured);
  tlib_pass_if_str_equal("no open transaction: the outside handle_request name",
                         OUTSIDE_HANDLE_REQUEST_TXN_NAME, captured[0].name);
  tlib_pass_if_true("no open transaction: background", captured[0].background,
                    "background=%d", captured[0].background);

  request_end();
  engine_destroy();
}

/*
 * A worker script can leave its loop after a served request, as with a
 * $maxRequests counter, and start a transaction after that. It is the last
 * request's after-response work too. It is ended at the end of the script
 * run, under the outside handle_request name, with the request data that the
 * agent's RSHUTDOWN attached while the superglobals still held request 1's.
 * After a call that returns false they hold the dummy request's data instead,
 * which these tests leave to FrankenPHP itself: the fake never returns false
 * after calling the callback. Captured: [0] bootstrap, [1] request 1, [2] the
 * transaction started after the loop.
 */
static void test_txn_after_counter_exit_keeps_request_data(void) {
  engine_create(REQUEST_DATA_INI);
  request_start_web_as(RUN_WORKER_BOOTSTRAP, FAKE_CALL_WITH_REQUEST_DATA);
  tlib_php_request_eval(
      "$cb = function () { return 1; };"
      "frankenphp_handle_request($cb);"
      "newrelic_start_transaction(ini_get('newrelic.appname'));");
  request_end();

  tlib_pass_if_size_t_equal("after the loop: 3 transactions", 3,
                            captured_count);
  pass_if_worker_request_with_data("after the loop, request 1", &captured[1],
                                   1);
  tlib_pass_if_str_equal("after the loop: the outside handle_request name",
                         OUTSIDE_HANDLE_REQUEST_TXN_NAME, captured[2].name);
  pass_if_after_request_with_data("after the loop", &captured[2], 1);

  engine_destroy();
}

/* CAT reads its inbound headers only with distributed tracing off. */
#define CAT_INI                              \
  "newrelic.distributed_tracing_enabled=0\n" \
  "newrelic.cross_application_tracer.enabled=1\n"

/*
 * Passes if the capture took the inbound headers that the fake gives a
 * request: the traceparent's trace ID with distributed tracing on, CAT's
 * caller with it off, and Synthetics either way.
 */
static void pass_if_took_inbound_headers(const char* label,
                                         const captured_txn_t* c,
                                         bool cat) {
  char msg[160];

  if (cat) {
    snprintf(msg, sizeof(msg), "%s: the CAT caller's id", label);
    tlib_pass_if_str_equal(msg, INBOUND_CAT_ID, c->cat_client_cross_process_id);
    snprintf(msg, sizeof(msg), "%s: the CAT caller's guid", label);
    tlib_pass_if_str_equal(msg, INBOUND_CAT_GUID, c->cat_inbound_guid);
  } else {
    snprintf(msg, sizeof(msg), "%s: the traceparent's trace ID", label);
    tlib_pass_if_str_equal(msg, INBOUND_TRACE_ID, c->trace_id);
    snprintf(msg, sizeof(msg), "%s: an inbound DT parent", label);
    tlib_pass_if_true(msg, c->dt_inbound, "dt_inbound=%d", c->dt_inbound);
  }
  snprintf(msg, sizeof(msg), "%s: Synthetics", label);
  tlib_pass_if_true(msg, c->synthetics, "synthetics=%d", c->synthetics);
}

/* Passes if the capture took none of the inbound headers. */
static void pass_if_took_no_inbound_headers(const char* label,
                                            const captured_txn_t* c,
                                            bool cat) {
  char msg[160];

  if (cat) {
    snprintf(msg, sizeof(msg), "%s: no CAT caller's id", label);
    tlib_pass_if_null(msg, c->cat_client_cross_process_id);
    snprintf(msg, sizeof(msg), "%s: no CAT caller's guid", label);
    tlib_pass_if_null(msg, c->cat_inbound_guid);
  } else {
    snprintf(msg, sizeof(msg), "%s: a trace ID", label);
    tlib_pass_if_not_null(msg, c->trace_id);
    snprintf(msg, sizeof(msg), "%s: its own trace ID", label);
    tlib_pass_if_true(msg, 0 != nr_strcmp(INBOUND_TRACE_ID, c->trace_id),
                      "trace_id=%s", NRSAFESTR(c->trace_id));
    snprintf(msg, sizeof(msg), "%s: no inbound DT parent", label);
    tlib_pass_if_false(msg, c->dt_inbound, "dt_inbound=%d", c->dt_inbound);
  }
  snprintf(msg, sizeof(msg), "%s: not Synthetics", label);
  tlib_pass_if_false(msg, c->synthetics, "synthetics=%d", c->synthetics);
}

/*
 * Runs one worker request with inbound headers, then begins a transaction
 * with the given code once the call has returned, and checks both. Captured:
 * [0] bootstrap, [1] the worker request, [2] the transaction begun after it.
 *
 * FrankenPHP flushes the request's output buffers when the call returns, so
 * the script does too, and the CAT response header's output handler, which
 * the worker request installed, is gone before the transaction begins.
 */
static void run_txn_after_request_with_inbound_headers(const char* label,
                                                       const char* extra_ini,
                                                       bool cat,
                                                       const char* begin) {
  char msg[160];
  char* code = nr_formatf(
      "$cb = function () { $GLOBALS['inside'] = ob_list_handlers(); };"
      "frankenphp_handle_request($cb);"
      "while (ob_get_level() > 0) { ob_end_flush(); }"
      "%s;"
      "$after = ob_list_handlers();",
      begin);

  engine_create(extra_ini);
  request_start_web_as(RUN_WORKER_BOOTSTRAP, FAKE_CALL_WITH_REQUEST_DATA);
  fake.inbound_headers = true;
  tlib_php_request_eval(code);
  nr_free(code);

  if (cat) {
    snprintf(msg, sizeof(msg),
             "%s: the worker request has the CAT response header handler",
             label);
    pass_if_php_bool(msg, true, "in_array('New Relic header', $inside, true)");
    snprintf(msg, sizeof(msg),
             "%s: the transaction after it has no CAT response header handler",
             label);
    pass_if_php_bool(msg, false, "in_array('New Relic header', $after, true)");
  }
  request_end();

  snprintf(msg, sizeof(msg), "%s: 3 transactions", label);
  tlib_pass_if_size_t_equal(msg, 3, captured_count);
  snprintf(msg, sizeof(msg), "%s, the worker request", label);
  pass_if_took_inbound_headers(msg, &captured[1], cat);
  snprintf(msg, sizeof(msg), "%s, the transaction after it", label);
  pass_if_took_no_inbound_headers(msg, &captured[2], cat);

  engine_destroy();
}

/*
 * A transaction begun after a call has returned doesn't take the inbound
 * headers that the superglobals still hold from the worker request: it
 * doesn't join the request's distributed trace or CAT trip as a second child
 * of the caller, and it isn't a second Synthetics transaction for the one
 * client request. The worker request's own transaction, begun inside the
 * call, takes them, as the control.
 */
static void test_txn_after_request_takes_no_inbound_headers(void) {
  run_txn_after_request_with_inbound_headers(
      "start_transaction, DT", "", false,
      "newrelic_start_transaction(ini_get('newrelic.appname'))");
  run_txn_after_request_with_inbound_headers(
      "set_appname, DT", "", false,
      "newrelic_set_appname(ini_get('newrelic.appname'))");
  run_txn_after_request_with_inbound_headers(
      "start_transaction, CAT", CAT_INI, true,
      "newrelic_start_transaction(ini_get('newrelic.appname'))");
  run_txn_after_request_with_inbound_headers(
      "set_appname, CAT", CAT_INI, true,
      "newrelic_set_appname(ini_get('newrelic.appname'))");
}

/* {{{ The setting, the version check and the gate's metrics */

#define UNSUPPORTED_METRIC_1_11_1 \
  NR_PHP_FRANKENPHP_METRIC_UNSUPPORTED_PREFIX "1.11.1"

/* Two calls to a closure that counts its calls in $calls. */
static const char two_counted_calls[]
    = "$calls = 0;"
      "$cb = function () { $GLOBALS['calls']++; };"
      "frankenphp_handle_request($cb);"
      "frankenphp_handle_request($cb);";

/*
 * Two calls, and a transaction begun between them. When every transaction is
 * recorded, the capture is: [0] the bootstrap, [1] request 1, [2] the outside
 * handle_request transaction, [3] request 2.
 */
static const char two_calls_and_txn_between[]
    = "$cb = function () { return 1; };"
      "frankenphp_handle_request($cb);"
      "newrelic_start_transaction(ini_get('newrelic.appname'));"
      "frankenphp_handle_request($cb);";

static bool unsupported_outcome(void) {
  return NR_PHP_FRANKENPHP_OUTCOME_UNSUPPORTED
         == nr_php_frankenphp_thread_outcome();
}

/*
 * Every FrankenPHP transaction carries the version metric once, with the
 * version as X.Y.Z when it parses, or unknown when there is none: on a worker
 * thread the bootstrap, each worker request and a transaction begun outside a
 * worker request, and every classic-mode transaction, also under off. A
 * transaction that newrelic_set_appname() begins during a request, in place
 * of the one the begin handler began, carries it once, because it is added
 * when a transaction is sent, not when one begins.
 */
static void test_version_metric(void) {
  static const char unknown_metric[]
      = NR_PHP_FRANKENPHP_METRIC_VERSION_PREFIX "unknown";
  static const char* const versions[] = {"v1.13.1", "1.13.1"};
  size_t i;
  size_t t;

  for (i = 0; i < CASE_COUNT(versions); i++) {
    char msg[160];

    engine_create_version("", versions[i]);
    request_start(FAKE_CALL);
    tlib_php_request_eval(two_calls_and_txn_between);
    snprintf(msg, sizeof(msg), "version %s: 4 transactions", versions[i]);
    tlib_pass_if_size_t_equal(msg, 4, captured_count);
    snprintf(msg, sizeof(msg), "version %s: the outside handle_request one",
             versions[i]);
    tlib_pass_if_str_equal(msg, OUTSIDE_HANDLE_REQUEST_TXN_NAME,
                           captured[2].name);
    for (t = 0; t < 4 && t < captured_count; t++) {
      snprintf(msg, sizeof(msg), "version %s: transaction %zu", versions[i], t);
      pass_if_carries_once(msg, &captured[t], VERSION_METRIC_1_13_1);
    }
    request_end();

    request_start_as(RUN_CLASSIC, FAKE_THROW_NOT_WORKER);
    request_end();
    snprintf(msg, sizeof(msg), "version %s: a classic-mode request",
             versions[i]);
    tlib_pass_if_size_t_equal(msg, 1, captured_count);
    pass_if_carries_once(msg, &captured[0], VERSION_METRIC_1_13_1);
    engine_destroy();
  }

  /* A build with no version. */
  engine_create_version("", NULL);
  request_start_as(RUN_CLASSIC, FAKE_THROW_NOT_WORKER);
  request_end();
  tlib_pass_if_size_t_equal("no version: a classic-mode request", 1,
                            captured_count);
  pass_if_carries_once("no version: a classic-mode request", &captured[0],
                       unknown_metric);
  engine_destroy();

  /* off turns off worker mode only. */
  engine_create(WORKER_MODE_INI("off"));
  request_start_as(RUN_CLASSIC, FAKE_THROW_NOT_WORKER);
  request_end();
  tlib_pass_if_size_t_equal("off: a classic-mode request", 1, captured_count);
  pass_if_carries_once("off: a classic-mode request", &captured[0],
                       VERSION_METRIC_1_13_1);
  engine_destroy();

  /* A replacement that newrelic_set_appname() begins during the request. */
  engine_create("");
  request_start(FAKE_CALL);
  tlib_php_request_eval(
      "$cb = function () {"
      "  $GLOBALS['replaced']"
      "      = newrelic_set_appname(ini_get('newrelic.appname'));"
      "};"
      "frankenphp_handle_request($cb);");
  pass_if_php_bool("set_appname in a request: it began a replacement", true,
                   "$replaced");
  tlib_pass_if_size_t_equal(
      "set_appname in a request: the bootstrap and the replacement", 2,
      captured_count);
  pass_if_carries_once("set_appname in a request: the replacement",
                       &captured[1], VERSION_METRIC_1_13_1);
  request_end();
  engine_destroy();
}

/*
 * Passes if the captured transaction carries the outcome metrics of the given
 * outcome, each once, and none of the other outcomes' metrics. version is the
 * <v> that the versioned names end in.
 */
static void pass_if_outcome(const char* label,
                            const captured_txn_t* c,
                            nr_php_frankenphp_outcome_t outcome,
                            const char* version) {
  bool instrumented = (NR_PHP_FRANKENPHP_OUTCOME_INSTRUMENTED == outcome);
  bool forced = (NR_PHP_FRANKENPHP_OUTCOME_FORCED == outcome);
  bool unsupported = (NR_PHP_FRANKENPHP_OUTCOME_UNSUPPORTED == outcome);
  char* forced_name = nr_formatf("%s%s", NR_PHP_FRANKENPHP_METRIC_FORCED_PREFIX,
                                 NRSAFESTR(version));
  char* unsupported_name = nr_formatf(
      "%s%s", NR_PHP_FRANKENPHP_METRIC_UNSUPPORTED_PREFIX, NRSAFESTR(version));
  char msg[200];

  snprintf(msg, sizeof(msg), "%s: Instrumented", label);
  tlib_pass_if_bool_equal(
      msg, instrumented,
      carries_metric(c, NR_PHP_FRANKENPHP_METRIC_INSTRUMENTED));
  snprintf(msg, sizeof(msg), "%s: Forced", label);
  tlib_pass_if_bool_equal(msg, forced,
                          carries_metric(c, NR_PHP_FRANKENPHP_METRIC_FORCED));
  snprintf(msg, sizeof(msg), "%s: names under Forced/", label);
  tlib_pass_if_size_t_equal(
      msg, forced ? 1 : 0,
      metrics_under(c, NR_PHP_FRANKENPHP_METRIC_FORCED_PREFIX));
  snprintf(msg, sizeof(msg), "%s: Unsupported", label);
  tlib_pass_if_bool_equal(
      msg, unsupported,
      carries_metric(c, NR_PHP_FRANKENPHP_METRIC_UNSUPPORTED));
  snprintf(msg, sizeof(msg), "%s: names under Unsupported/", label);
  tlib_pass_if_size_t_equal(
      msg, unsupported ? 1 : 0,
      metrics_under(c, NR_PHP_FRANKENPHP_METRIC_UNSUPPORTED_PREFIX));

  if (instrumented) {
    snprintf(msg, sizeof(msg), "%s: Instrumented, once", label);
    pass_if_carries_once(msg, c, NR_PHP_FRANKENPHP_METRIC_INSTRUMENTED);
  }
  if (forced) {
    snprintf(msg, sizeof(msg), "%s: Forced, once", label);
    pass_if_carries_once(msg, c, NR_PHP_FRANKENPHP_METRIC_FORCED);
    snprintf(msg, sizeof(msg), "%s: %s, once", label, forced_name);
    pass_if_carries_once(msg, c, forced_name);
  }
  if (unsupported) {
    snprintf(msg, sizeof(msg), "%s: Unsupported, once", label);
    pass_if_carries_once(msg, c, NR_PHP_FRANKENPHP_METRIC_UNSUPPORTED);
    snprintf(msg, sizeof(msg), "%s: %s, once", label, unsupported_name);
    pass_if_carries_once(msg, c, unsupported_name);
  }

  nr_free(forced_name);
  nr_free(unsupported_name);
}

/*
 * Passes if the given number of transactions was captured, and each carries
 * the given outcome.
 */
static void pass_if_all_carry_outcome(const char* label,
                                      size_t expected_count,
                                      nr_php_frankenphp_outcome_t outcome,
                                      const char* version) {
  char msg[200];
  size_t i;

  snprintf(msg, sizeof(msg), "%s: %zu transactions", label, expected_count);
  tlib_pass_if_size_t_equal(msg, expected_count, captured_count);
  for (i = 0; i < captured_count && i < CAPTURE_MAX; i++) {
    snprintf(msg, sizeof(msg), "%s, transaction %zu", label, i);
    pass_if_outcome(msg, &captured[i], outcome, version);
  }
}

typedef struct {
  const char* label;
  const char* ini;
  const char* version;
  nr_php_frankenphp_outcome_t outcome;
  /* The <v> of the versioned outcome name and of Version/. */
  const char* rendered;
} outcome_case_t;

/*
 * Every transaction that a worker thread sends in its worker lifetime, once
 * the agent knows it is one, carries exactly one of the three outcomes: the
 * bootstrap, each worker request, and a transaction begun between two calls.
 * force changes nothing on a supported version. An unsupported worker records
 * no worker request, so there only the bootstrap and the transaction that the
 * worker script began itself carry it.
 */
static void test_outcome_metrics(void) {
  static const outcome_case_t cases[] = {
      {"auto v1.13.1", "", "v1.13.1", NR_PHP_FRANKENPHP_OUTCOME_INSTRUMENTED,
       "1.13.1"},
      {"auto 1.13.1", "", "1.13.1", NR_PHP_FRANKENPHP_OUTCOME_INSTRUMENTED,
       "1.13.1"},
      {"force v1.13.1", WORKER_MODE_INI("force"), "v1.13.1",
       NR_PHP_FRANKENPHP_OUTCOME_INSTRUMENTED, "1.13.1"},
      {"force v1.11.1", WORKER_MODE_INI("force"), "v1.11.1",
       NR_PHP_FRANKENPHP_OUTCOME_FORCED, "1.11.1"},
      {"force dev", WORKER_MODE_INI("force"), "dev",
       NR_PHP_FRANKENPHP_OUTCOME_FORCED, "dev"},
      {"force, no version", WORKER_MODE_INI("force"), NULL,
       NR_PHP_FRANKENPHP_OUTCOME_FORCED, "unknown"},
      {"force, empty version", WORKER_MODE_INI("force"), "",
       NR_PHP_FRANKENPHP_OUTCOME_FORCED, "unknown"},
      {"auto v1.11.1", "", "v1.11.1", NR_PHP_FRANKENPHP_OUTCOME_UNSUPPORTED,
       "1.11.1"},
  };
  size_t i;
  size_t t;

  for (i = 0; i < CASE_COUNT(cases); i++) {
    const outcome_case_t* oc = &cases[i];
    bool unsupported = (NR_PHP_FRANKENPHP_OUTCOME_UNSUPPORTED == oc->outcome);
    char* version_metric = nr_formatf(
        "%s%s", NR_PHP_FRANKENPHP_METRIC_VERSION_PREFIX, oc->rendered);
    char msg[200];

    engine_create_version(oc->ini, oc->version);
    request_start(FAKE_CALL);
    snprintf(msg, sizeof(msg), "%s: the thread's outcome", oc->label);
    tlib_pass_if_int_equal(msg, oc->outcome,
                           nr_php_frankenphp_thread_outcome());
    tlib_php_request_eval(two_calls_and_txn_between);

    /*
     * Unsupported: [0] the bootstrap, [1] the transaction begun between the
     * calls. Otherwise every transaction is recorded.
     */
    pass_if_all_carry_outcome(oc->label, unsupported ? 2 : 4, oc->outcome,
                              oc->rendered);
    snprintf(msg, sizeof(msg), "%s: the bootstrap", oc->label);
    tlib_pass_if_str_equal(msg, BOOTSTRAP_TXN_NAME, captured[0].name);
    for (t = 0; t < captured_count && t < CAPTURE_MAX; t++) {
      snprintf(msg, sizeof(msg), "%s, transaction %zu: %s", oc->label, t,
               version_metric);
      pass_if_carries_once(msg, &captured[t], version_metric);
    }
    request_end();
    nr_free(version_metric);
    engine_destroy();
  }

  /*
   * A transaction begun after the last call and still open at RSHUTDOWN is
   * sent in post-deactivate, after RSHUTDOWN forgot the thread's role. It
   * carries the outcome all the same. Captured: [0] the bootstrap, [1]
   * request 1, [2] the transaction begun after the call.
   */
  engine_create("");
  request_start(FAKE_CALL);
  tlib_php_request_eval(
      "$cb = function () { return 1; };"
      "frankenphp_handle_request($cb);"
      "newrelic_start_transaction(ini_get('newrelic.appname'));");
  tlib_pass_if_size_t_equal("open at RSHUTDOWN: two sent before the end", 2,
                            captured_count);
  request_end();
  pass_if_all_carry_outcome("open at RSHUTDOWN", 3,
                            NR_PHP_FRANKENPHP_OUTCOME_INSTRUMENTED, "1.13.1");
  tlib_pass_if_str_equal("open at RSHUTDOWN: the outside handle_request one",
                         OUTSIDE_HANDLE_REQUEST_TXN_NAME, captured[2].name);
  tlib_pass_if_int_equal("open at RSHUTDOWN: the role is forgotten",
                         NR_PHP_FRANKENPHP_THREAD_UNKNOWN,
                         nr_php_frankenphp_thread_role());
  tlib_pass_if_int_equal("open at RSHUTDOWN: the outcome is kept",
                         NR_PHP_FRANKENPHP_OUTCOME_INSTRUMENTED,
                         nr_php_frankenphp_thread_outcome());

  /* A classic-mode request on the same thread carries no outcome. */
  request_start_as(RUN_CLASSIC, FAKE_THROW_NOT_WORKER);
  tlib_pass_if_int_equal("classic mode: no outcome",
                         NR_PHP_FRANKENPHP_OUTCOME_NONE,
                         nr_php_frankenphp_thread_outcome());
  request_end();
  tlib_pass_if_size_t_equal("classic mode: one transaction", 1, captured_count);
  tlib_pass_if_size_t_equal(
      "classic mode: no Worker/ metric", 0,
      metrics_under(&captured[0], "Supportability/PHP/FrankenPHP/Worker/"));
  engine_destroy();

  /* Under off a worker thread has no outcome. */
  engine_create(WORKER_MODE_INI("off"));
  request_start(FAKE_CALL);
  tlib_pass_if_int_equal("off: no outcome", NR_PHP_FRANKENPHP_OUTCOME_NONE,
                         nr_php_frankenphp_thread_outcome());
  request_end();
  engine_destroy();

  /*
   * A thread that RINIT took for classic mode. The transaction that the
   * confirmation sends as the bootstrap carries detectedLate and the outcome;
   * the requests after it carry the outcome only. Captured: [0] the RINIT
   * transaction, [1] request 1, [2] request 2.
   */
  engine_create("");
  request_start_web_as(RUN_BOOTSTRAP_URI_NO_ENV, FAKE_CALL);
  tlib_pass_if_int_equal("canary: no outcome at RINIT",
                         NR_PHP_FRANKENPHP_OUTCOME_NONE,
                         nr_php_frankenphp_thread_outcome());
  tlib_php_request_eval(two_counted_calls);
  pass_if_all_carry_outcome("canary", 3, NR_PHP_FRANKENPHP_OUTCOME_INSTRUMENTED,
                            "1.13.1");
  pass_if_carries_once("canary, the bootstrap: detectedLate", &captured[0],
                       NR_PHP_FRANKENPHP_METRIC_DETECTED_LATE);
  pass_if_lacks("canary, request 1: no detectedLate", &captured[1],
                NR_PHP_FRANKENPHP_METRIC_DETECTED_LATE);
  pass_if_lacks("canary, request 2: no detectedLate", &captured[2],
                NR_PHP_FRANKENPHP_METRIC_DETECTED_LATE);
  request_end();
  engine_destroy();

  /*
   * Each worker lifetime decides its own outcome. Here a server reload in
   * between changes the version from one that force instruments to one that
   * is supported. After them a classic-mode run on the same thread has none.
   */
  engine_create_version(WORKER_MODE_INI("force"), "v1.11.1");
  request_start(FAKE_CALL);
  tlib_php_request_eval(two_counted_calls);
  pass_if_all_carry_outcome("lifetime 1", 3, NR_PHP_FRANKENPHP_OUTCOME_FORCED,
                            "1.11.1");
  request_end();

  nr_php_frankenphp_set_process_info("frankenphp", "v1.13.1");
  request_start(FAKE_CALL);
  tlib_php_request_eval(two_counted_calls);
  pass_if_all_carry_outcome("lifetime 2", 3,
                            NR_PHP_FRANKENPHP_OUTCOME_INSTRUMENTED, "1.13.1");
  request_end();

  request_start_as(RUN_CLASSIC, FAKE_THROW_NOT_WORKER);
  tlib_pass_if_int_equal("after two lifetimes, classic mode: no outcome",
                         NR_PHP_FRANKENPHP_OUTCOME_NONE,
                         nr_php_frankenphp_thread_outcome());
  request_end();
  pass_if_all_carry_outcome("after two lifetimes, classic mode", 1,
                            NR_PHP_FRANKENPHP_OUTCOME_NONE, "1.13.1");
  engine_destroy();
}

/*
 * Under off the agent records nothing on a worker thread. RINIT begins no
 * transaction, the wrapper passes the call straight through without wrapping
 * the request handler, and nr_php_txn_begin refuses to begin one, so
 * newrelic_start_transaction() and newrelic_set_appname() return false there,
 * in a worker request or outside one. Classic mode is recorded as usual.
 */
static void test_setting_off(void) {
  static const char off_info[] = NR_PHP_FRANKENPHP_INI_WORKER_MODE " is off";
  size_t trampolines = 0;
  size_t i;

  engine_create(WORKER_MODE_INI("off"));

  request_start(FAKE_CALL);
  tlib_pass_if_null("off: no transaction after RINIT", NRPRG(txn));
  tlib_php_request_eval(
      "$callback_ran = false;"
      "$cb = function () { $GLOBALS['callback_ran'] = true; };"
      "$returned = frankenphp_handle_request($cb);");
  pass_if_php_bool("off: the call returns true", true, "$returned");
  pass_if_php_bool("off: the callback ran", true, "$callback_ran");
  tlib_pass_if_size_t_equal("off: nothing captured", 0, captured_count);
  tlib_pass_if_false("off: the callback isn't wrapped",
                     wraprec_has_custom_handlers(wraprec_of("$cb")),
                     "the callback has the custom handlers");
  request_end();
  tlib_pass_if_size_t_equal("off: nothing captured at the end", 0,
                            captured_count);

  /*
   * A refused begin zeroes the transaction globals too, as a begin that fails
   * for want of a daemon or a license does.
   */
  request_start(FAKE_CALL);
  NRTXNGLOBAL(execute_count) = 7;
  NRTXNGLOBAL(curl_ignore_setopt) = 1;
  tlib_pass_if_status_failure("off: the begin is refused",
                              nr_php_txn_begin(NULL, NULL));
  tlib_pass_if_null("off: no transaction after the refused begin", NRPRG(txn));
  tlib_pass_if_int_equal("off: the refused begin zeroes execute_count", 0,
                         NRTXNGLOBAL(execute_count));
  tlib_pass_if_int_equal("off: the refused begin zeroes curl_ignore_setopt", 0,
                         NRTXNGLOBAL(curl_ignore_setopt));
  request_end();

  /*
   * newrelic_start_transaction() comes first in each pair: once
   * newrelic_set_appname() has begun a transaction, it returns false anyway.
   */
  request_start(FAKE_CALL);
  tlib_php_request_eval(
      "$boot_start = newrelic_start_transaction(ini_get('newrelic.appname'));"
      "$boot_appname = newrelic_set_appname(ini_get('newrelic.appname'));"
      "$cb = function () {"
      "  $GLOBALS['cb_start']"
      "      = newrelic_start_transaction(ini_get('newrelic.appname'));"
      "  $GLOBALS['cb_appname']"
      "      = newrelic_set_appname(ini_get('newrelic.appname'));"
      "};"
      "frankenphp_handle_request($cb);"
      "$after_start = newrelic_start_transaction(ini_get('newrelic.appname'));"
      "$after_appname = newrelic_set_appname(ini_get('newrelic.appname'));");
  pass_if_php_bool("off, in the bootstrap: start_transaction", false,
                   "$boot_start");
  pass_if_php_bool("off, in the bootstrap: set_appname", false,
                   "$boot_appname");
  pass_if_php_bool("off, in the callback: start_transaction", false,
                   "$cb_start");
  pass_if_php_bool("off, in the callback: set_appname", false, "$cb_appname");
  pass_if_php_bool("off, after the last call: start_transaction", false,
                   "$after_start");
  pass_if_php_bool("off, after the last call: set_appname", false,
                   "$after_appname");
  request_end();
  tlib_pass_if_size_t_equal("off, API calls: nothing captured", 0,
                            captured_count);

  request_start(FAKE_CALL);
  tlib_php_request_eval(
      "newrelic_start_transaction(ini_get('newrelic.appname'));"
      "newrelic_end_transaction();");
  request_end();
  tlib_pass_if_size_t_equal("off, start then end in the bootstrap: nothing", 0,
                            captured_count);

  /*
   * The wrapper returns before it resolves the argument, so it allocates no
   * trampoline (valgrind checks the leak).
   */
  for (i = 0; i < CASE_COUNT(rejected_callables); i++) {
    const char* label = rejected_callables[i].label;
    char* code;
    char msg[128];

    if (NULL == nr_strstr(label, "trampoline")) {
      continue;
    }
    trampolines += 1;
    code = nr_formatf(
        "$cb = %s; frankenphp_handle_request($cb); "
        "frankenphp_handle_request($cb);",
        rejected_callables[i].expr);

    request_start(FAKE_CALL);
    tlib_php_request_eval(callable_setup);
    tlib_php_request_eval(code);
    snprintf(msg, sizeof(msg), "off, %s: both calls pass through", label);
    tlib_pass_if_int_equal(msg, 2, fake.entered);
    snprintf(msg, sizeof(msg), "off, %s: no exception", label);
    tlib_pass_if_false(msg, fake.exception_after_call[0], "the callback threw");
    request_end();
    snprintf(msg, sizeof(msg), "off, %s: nothing captured", label);
    tlib_pass_if_size_t_equal(msg, 0, captured_count);
    nr_free(code);
  }
  tlib_pass_if_size_t_equal("off: both trampoline cases ran", 2, trampolines);

  tlib_pass_if_size_t_equal("off: logged once per MINIT", 1,
                            log_count(off_info));

  /* Classic mode, in the same engine. */
  request_start_as(RUN_CLASSIC, FAKE_THROW_NOT_WORKER);
  tlib_php_request_eval(
      "$appname = newrelic_set_appname(ini_get('newrelic.appname'));");
  pass_if_php_bool("off, classic mode: set_appname works", true, "$appname");
  pass_if_classic_run_keeps_its_transaction("off, classic mode");

  engine_destroy();
}

/*
 * An unsupported worker script whose boot fails before its first call,
 * simulated with newrelic_notice_error(), sends its bootstrap at the end of
 * the script run, after RSHUTDOWN, and the bootstrap carries the unsupported
 * outcome. If RSHUTDOWN cleared the thread's outcome, this transaction, sent
 * after RSHUTDOWN, would lose it.
 */
static void test_unsupported_failed_boot(void) {
  engine_create_version("", "v1.11.1");
  request_start_web_as(RUN_WORKER_BOOTSTRAP, FAKE_CALL);
  tlib_php_request_eval("newrelic_notice_error('boot failed');");
  request_end();

  tlib_pass_if_size_t_equal("unsupported failed boot: one transaction", 1,
                            captured_count);
  tlib_pass_if_str_equal("unsupported failed boot: the bootstrap",
                         BOOTSTRAP_TXN_NAME, captured[0].name);
  tlib_pass_if_true("unsupported failed boot: has the error",
                    captured[0].has_error, "the transaction has no error");
  pass_if_carries("unsupported failed boot: the unsupported metric",
                  &captured[0], UNSUPPORTED_METRIC_1_11_1);

  engine_destroy();
}

typedef struct {
  const char* version;
  const char* ini;
  const char* setting;
  unsupported_reason_t reason;
  const char* metric;
} unsupported_case_t;

/*
 * On a version that the setting doesn't allow, the agent records the
 * bootstrap and no worker request transactions. The bootstrap carries the
 * unsupported metric, and the versioned one with the version as X.Y.Z, or
 * cut and sanitised when it doesn't parse, and the warning names the version
 * as read. The request handler is still wrapped, so that
 * its begin handler marks each worker request as in progress, during which
 * nr_php_txn_begin refuses.
 */
static void test_unsupported_version(void) {
  static const unsupported_case_t cases[] = {
      {"v1.11.1", "", "auto", UNSUPPORTED_IN_RANGE,
       UNSUPPORTED_METRIC_1_11_1},
      {"dev", "", "auto", UNSUPPORTED_UNREADABLE,
       NR_PHP_FRANKENPHP_METRIC_UNSUPPORTED_PREFIX "dev"},
      {"v1.2.3", WORKER_MODE_INI("force"), "force", UNSUPPORTED_BELOW_FLOOR,
       NR_PHP_FRANKENPHP_METRIC_UNSUPPORTED_PREFIX "1.2.3"},
      /*
       * The patch doesn't fit in an int, so the version is unknown, but its
       * first 16 bytes parse as a supported release. The mode comes from the
       * version as read; only the metric's text is cut.
       */
      {"v1.11.20000000000", "", "auto", UNSUPPORTED_UNREADABLE,
       NR_PHP_FRANKENPHP_METRIC_UNSUPPORTED_PREFIX "v1.11.2000000000"},
  };
  size_t trampolines = 0;
  size_t i;

  for (i = 0; i < CASE_COUNT(cases); i++) {
    const char* version = cases[i].version;
    char msg[160];

    engine_create_version(cases[i].ini, version);
    request_start(FAKE_CALL);
    tlib_php_request_eval(two_counted_calls);

    snprintf(msg, sizeof(msg), "unsupported %s: the bootstrap only", version);
    tlib_pass_if_size_t_equal(msg, 1, captured_count);
    snprintf(msg, sizeof(msg), "unsupported %s: named as the bootstrap",
             version);
    tlib_pass_if_str_equal(msg, BOOTSTRAP_TXN_NAME, captured[0].name);
    snprintf(msg, sizeof(msg), "unsupported %s: the bootstrap's metric",
             version);
    pass_if_carries(msg, &captured[0], cases[i].metric);
    snprintf(msg, sizeof(msg), "unsupported %s: the version-free metric",
             version);
    pass_if_carries(msg, &captured[0], NR_PHP_FRANKENPHP_METRIC_UNSUPPORTED);
    snprintf(msg, sizeof(msg), "unsupported %s: no transaction in call 1",
             version);
    tlib_pass_if_true(msg, fake.after_call[0].txn_is_null,
                      "NRPRG(txn) was not NULL");
    snprintf(msg, sizeof(msg), "unsupported %s: no transaction in call 2",
             version);
    tlib_pass_if_true(msg, fake.after_call[1].txn_is_null,
                      "NRPRG(txn) was not NULL");
    snprintf(msg, sizeof(msg), "unsupported %s: the callback ran twice",
             version);
    pass_if_php_string(msg, "2", "(string) $calls");
    snprintf(msg, sizeof(msg), "unsupported %s: the callback is wrapped",
             version);
    tlib_pass_if_true(msg, wraprec_has_custom_handlers(wraprec_of("$cb")),
                      "no wraprec with custom handlers");
    snprintf(msg, sizeof(msg), "unsupported %s: the warning, once", version);
    pass_if_unsupported_warnings(msg, 1, cases[i].reason, version,
                                 cases[i].setting);

    request_end();
    snprintf(msg, sizeof(msg), "unsupported %s: nothing more at the end",
             version);
    tlib_pass_if_size_t_equal(msg, 1, captured_count);
    engine_destroy();
  }

  engine_create_version("", "v1.11.1");

  /* newrelic_set_appname() in a worker request begins nothing. */
  request_start(FAKE_CALL);
  tlib_php_request_eval(
      "$cb = function () {"
      "  $GLOBALS['appname']"
      "      = newrelic_set_appname(ini_get('newrelic.appname'));"
      "};"
      "frankenphp_handle_request($cb);"
      "frankenphp_handle_request($cb);");
  pass_if_php_bool("unsupported, set_appname in a request: returns false",
                   false, "$appname");
  request_end();
  tlib_pass_if_size_t_equal(
      "unsupported, set_appname in a request: the bootstrap only", 1,
      captured_count);
  tlib_pass_if_str_equal(
      "unsupported, set_appname in a request: named as the bootstrap",
      BOOTSTRAP_TXN_NAME, captured[0].name);

  /* Trampolines: valgrind checks that the wrapper releases them. */
  for (i = 0; i < CASE_COUNT(rejected_callables); i++) {
    const char* label = rejected_callables[i].label;
    char* code;
    char msg[128];

    if (NULL == nr_strstr(label, "trampoline")) {
      continue;
    }
    trampolines += 1;
    code = nr_formatf(
        "$cb = %s; frankenphp_handle_request($cb); "
        "frankenphp_handle_request($cb);",
        rejected_callables[i].expr);

    request_start(FAKE_CALL);
    tlib_php_request_eval(callable_setup);
    tlib_php_request_eval(code);
    snprintf(msg, sizeof(msg), "unsupported, %s: both calls", label);
    tlib_pass_if_int_equal(msg, 2, fake.entered);
    snprintf(msg, sizeof(msg), "unsupported, %s: no exception", label);
    tlib_pass_if_false(msg, fake.exception_after_call[0], "the callback threw");
    request_end();
    snprintf(msg, sizeof(msg), "unsupported, %s: the bootstrap only", label);
    tlib_pass_if_size_t_equal(msg, 1, captured_count);
    nr_free(code);
  }
  tlib_pass_if_size_t_equal("unsupported: both trampoline cases ran", 2,
                            trampolines);

  /*
   * newrelic_set_appname() in the bootstrap discards the RINIT transaction
   * and begins a replacement, which is sent as the bootstrap at the first
   * call and carries the unsupported metric.
   */
  request_start(FAKE_CALL);
  tlib_php_request_eval(
      "$replaced = newrelic_set_appname(ini_get('newrelic.appname'));"
      "$cb = function () { return 1; };"
      "frankenphp_handle_request($cb);");
  pass_if_php_bool("unsupported, replaced bootstrap: a replacement began", true,
                   "$replaced");
  tlib_pass_if_size_t_equal(
      "unsupported, replaced bootstrap: sent at the first call", 1,
      fake.on_entry[0].captured);
  request_end();
  tlib_pass_if_size_t_equal("unsupported, replaced bootstrap: only it", 1,
                            captured_count);
  tlib_pass_if_str_equal("unsupported, replaced bootstrap: the bootstrap name",
                         BOOTSTRAP_TXN_NAME, captured[0].name);
  pass_if_carries("unsupported, replaced bootstrap: the metric", &captured[0],
                  UNSUPPORTED_METRIC_1_11_1);
  engine_destroy();

  /*
   * No bootstrap begins when the app isn't connected yet at RINIT. The
   * warning is logged anyway, and the thread's outcome is unsupported, for
   * any transaction the worker script begins itself.
   */
  engine_create_version("", "v1.11.1");
  nr_cmd_appinfo_hook = mock_cmd_appinfo_unknown;
  request_start(FAKE_CALL);
  tlib_pass_if_null("unsupported, app unknown: no bootstrap", NRPRG(txn));
  pass_if_unsupported_warnings("unsupported, app unknown: the warning", 1,
                               UNSUPPORTED_IN_RANGE, "v1.11.1", "auto");
  tlib_php_request_eval(two_counted_calls);
  tlib_pass_if_size_t_equal("unsupported, app unknown: nothing captured", 0,
                            captured_count);
  tlib_pass_if_true("unsupported, app unknown: the outcome",
                    unsupported_outcome(), "outcome=%d",
                    (int)nr_php_frankenphp_thread_outcome());
  request_end();
  engine_destroy();
}

/*
 * The unsupported warning says why the version is unsupported, and names
 * worker_mode=force as a way to instrument it only where force helps: not below
 * v1.2.4, which worker mode can't instrument at all.
 */
static void test_unsupported_warning_says_why(void) {
  static const struct {
    const char* label;
    const char* version;
    const char* ini;
    const char* setting;
    unsupported_reason_t reason;
  } rows[] = {
      {"in range, auto", "v1.11.1", "", "auto", UNSUPPORTED_IN_RANGE},
      {"unreadable, auto", "dev", "", "auto", UNSUPPORTED_UNREADABLE},
      {"git SHA, auto", "0a1b2c3d4e5f60718293a4b5c6d7e8f901234567", "", "auto",
       UNSUPPORTED_UNREADABLE},
      {"no version, auto", NULL, "", "auto", UNSUPPORTED_NO_VERSION},
      {"empty version, auto", "", "", "auto", UNSUPPORTED_NO_VERSION},
      {"below the floor, auto", "v1.1.0", "", "auto", UNSUPPORTED_BELOW_FLOOR},
      {"below the floor, force", "v1.1.0", WORKER_MODE_INI("force"), "force",
       UNSUPPORTED_BELOW_FLOOR},
  };
  size_t i;

  for (i = 0; i < CASE_COUNT(rows); i++) {
    char msg[160];

    engine_create_version(rows[i].ini, rows[i].version);
    request_start(FAKE_CALL);
    tlib_php_request_eval(two_counted_calls);
    request_end();

    snprintf(msg, sizeof(msg), "unsupported warning, %s: the text",
             rows[i].label);
    pass_if_unsupported_warnings(msg, 1, rows[i].reason, rows[i].version,
                                 rows[i].setting);
    if (UNSUPPORTED_BELOW_FLOOR == rows[i].reason) {
      /* The text above stops where a hint would start, so check for one. */
      snprintf(msg, sizeof(msg), "unsupported warning, %s: no force hint",
               rows[i].label);
      tlib_pass_if_size_t_equal(msg, 0,
                                log_count(NR_PHP_FRANKENPHP_LOG_FORCE_HINT));
    }
    engine_destroy();
  }
}

/*
 * The outcome lasts until the next RINIT, not until RSHUTDOWN, so that a
 * transaction sent after RSHUTDOWN carries it. A pending metric that no
 * transaction consumed outlives RSHUTDOWN too. The next RINIT clears both, or
 * they would go on the next classic-mode transaction on the thread.
 */
static void test_outcome_and_pending_cleared_at_next_rinit(void) {
  engine_create_version("", "v1.11.1");
  nr_cmd_appinfo_hook = mock_cmd_appinfo_unknown;
  request_start(FAKE_CALL);
  tlib_php_request_eval(two_counted_calls);
  tlib_pass_if_true("next RINIT: unsupported after the calls",
                    unsupported_outcome(), "outcome=%d",
                    (int)nr_php_frankenphp_thread_outcome());
  request_end();
  tlib_pass_if_true("next RINIT: still unsupported after RSHUTDOWN",
                    unsupported_outcome(), "outcome=%d",
                    (int)nr_php_frankenphp_thread_outcome());

  request_start_as(RUN_CLASSIC, FAKE_THROW_NOT_WORKER);
  tlib_pass_if_int_equal("next RINIT: no outcome in classic mode",
                         NR_PHP_FRANKENPHP_OUTCOME_NONE,
                         nr_php_frankenphp_thread_outcome());
  request_end();
  engine_destroy();

  /*
   * RINIT misses a worker thread whose request handler is a __call
   * trampoline, so only the return of call 1 confirms it, and the confirmation
   * discards the RINIT transaction. The script run ends with nothing sent, so
   * detectedLate is still pending after RSHUTDOWN.
   */
  engine_create("");
  request_start_web_as(RUN_BOOTSTRAP_URI_NO_ENV, FAKE_CALL);
  tlib_php_request_eval(callable_setup);
  tlib_php_request_eval(
      "$cb = [$t, 'anything'];"
      "frankenphp_handle_request($cb);");
  request_end();
  tlib_pass_if_size_t_equal("next RINIT: nothing sent by the missed thread", 0,
                            captured_count);
  tlib_pass_if_true("next RINIT: detectedLate pending after RSHUTDOWN",
                    detected_late_pending(), "pending=%u",
                    nr_php_frankenphp_thread_pending_metrics());

  request_start_as(RUN_CLASSIC, FAKE_THROW_NOT_WORKER);
  tlib_pass_if_int_equal("next RINIT: nothing pending in classic mode", 0,
                         (int)nr_php_frankenphp_thread_pending_metrics());
  request_end();
  tlib_pass_if_size_t_equal("next RINIT: the classic-mode transaction", 1,
                            captured_count);
  pass_if_lacks("next RINIT: the classic-mode transaction lacks detectedLate",
                &captured[0], NR_PHP_FRANKENPHP_METRIC_DETECTED_LATE);
  engine_destroy();
}

/*
 * With worker_mode=force, v1.2.4, the technical floor, is instrumented, and so
 * is an unknown version. Each worker lifetime on a version below the support
 * floor logs a warning, naming the version as read. A supported version logs
 * none. The forced outcome, not the version metric, which every FrankenPHP
 * transaction carries, shows that force made the difference.
 */
static void test_force_allows_technical_floor(void) {
  static const char version_metric[]
      = NR_PHP_FRANKENPHP_METRIC_VERSION_PREFIX "1.2.4";
  static const char forced_metric[]
      = NR_PHP_FRANKENPHP_METRIC_FORCED_PREFIX "1.2.4";
  static const char* const forced_versions[] = {"dev", "v1.2.4"};
  size_t i;

  engine_create_version(WORKER_MODE_INI("force"), "v1.2.4");
  request_start(FAKE_CALL);
  tlib_php_request_eval(two_counted_calls);

  tlib_pass_if_size_t_equal("technical floor: bootstrap plus two requests", 3,
                            captured_count);
  tlib_pass_if_str_equal("technical floor: the bootstrap", BOOTSTRAP_TXN_NAME,
                         captured[0].name);
  tlib_fail_if_str_equal("technical floor: request 1", BOOTSTRAP_TXN_NAME,
                         captured[1].name);
  tlib_fail_if_str_equal("technical floor: request 2", BOOTSTRAP_TXN_NAME,
                         captured[2].name);
  pass_if_carries("technical floor: request 1's version metric", &captured[1],
                  version_metric);
  pass_if_carries("technical floor: request 2's version metric", &captured[2],
                  version_metric);
  pass_if_carries_once("technical floor: request 1 is forced", &captured[1],
                       NR_PHP_FRANKENPHP_METRIC_FORCED);
  pass_if_carries_once("technical floor: request 1's forced version",
                       &captured[1], forced_metric);
  pass_if_carries_once("technical floor: request 2 is forced", &captured[2],
                       NR_PHP_FRANKENPHP_METRIC_FORCED);
  pass_if_carries_once("technical floor: request 2's forced version",
                       &captured[2], forced_metric);
  pass_if_lacks("technical floor: request 1 isn't instrumented as supported",
                &captured[1], NR_PHP_FRANKENPHP_METRIC_INSTRUMENTED);

  request_end();
  engine_destroy();

  /* One warning per worker lifetime, two lifetimes in each engine. */
  for (i = 0; i < CASE_COUNT(forced_versions); i++) {
    const char* version = forced_versions[i];
    char msg[128];

    engine_create_version(WORKER_MODE_INI("force"), version);

    request_start(FAKE_CALL);
    tlib_php_request_eval(two_counted_calls);
    snprintf(msg, sizeof(msg), "force %s: instrumented in lifetime 1", version);
    tlib_pass_if_size_t_equal(msg, 3, captured_count);
    snprintf(msg, sizeof(msg), "force %s: a warning after lifetime 1", version);
    pass_if_forced_warnings(msg, 1, version);
    request_end();

    request_start(FAKE_CALL);
    tlib_php_request_eval(two_counted_calls);
    snprintf(msg, sizeof(msg), "force %s: instrumented in lifetime 2", version);
    tlib_pass_if_size_t_equal(msg, 3, captured_count);
    request_end();
    snprintf(msg, sizeof(msg), "force %s: a warning per worker lifetime",
             version);
    pass_if_forced_warnings(msg, 2, version);

    engine_destroy();
  }

  /* A supported version needs no forcing, so it logs nothing. */
  engine_create_version(WORKER_MODE_INI("force"), "v1.11.2");
  request_start(FAKE_CALL);
  tlib_php_request_eval(two_counted_calls);
  tlib_pass_if_size_t_equal("force v1.11.2: instrumented", 3, captured_count);
  request_end();
  pass_if_forced_warnings("force v1.11.2: no warning", 0, "v1.11.2");
  tlib_pass_if_size_t_equal("force v1.11.2: nothing logged as unsupported", 0,
                            log_count("isn't supported in worker mode"));
  engine_destroy();
}

/*
 * worker_mode=on, which an INI file can also spell 1, true and yes, is read as
 * auto: v1.11.1 is unsupported and v1.13.1 is instrumented. The agent says so
 * once per MINIT, when the first worker thread decides its mode, and never
 * on a classic-mode request.
 */
static void test_on_means_auto(void) {
  static const char* const settings[] = {
      WORKER_MODE_INI("on"),
      WORKER_MODE_INI("\"true\""),
  };
  size_t i;

  for (i = 0; i < CASE_COUNT(settings); i++) {
    const char* ini = settings[i];
    char msg[128];

    /* Unsupported: the bootstrap only, with the on-means-auto line once over
       two worker lifetimes. */
    engine_create_version(ini, "v1.11.1");
    request_start(FAKE_CALL);
    tlib_php_request_eval(two_counted_calls);
    snprintf(msg, sizeof(msg), "on, v1.11.1, setting %zu: the bootstrap only",
             i);
    tlib_pass_if_size_t_equal(msg, 1, captured_count);
    pass_if_carries("on, v1.11.1: the unsupported metric", &captured[0],
                    UNSUPPORTED_METRIC_1_11_1);
    pass_if_unsupported_warnings("on, v1.11.1: the warning names auto", 1,
                                 UNSUPPORTED_IN_RANGE, "v1.11.1", "auto");
    request_end();

    request_start(FAKE_CALL);
    tlib_php_request_eval(two_counted_calls);
    tlib_pass_if_size_t_equal("on, v1.11.1: lifetime 2: the bootstrap only", 1,
                              captured_count);
    request_end();
    snprintf(msg, sizeof(msg),
             "on, setting %zu: logged once over two lifetimes", i);
    tlib_pass_if_size_t_equal(msg, 1, log_count(ON_MEANS_AUTO_WARNING));
    pass_if_forced_warnings("on, v1.11.1: nothing is forced", 0, "v1.11.1");
    engine_destroy();

    /* Supported: the requests are recorded. */
    engine_create_version(ini, "v1.13.1");
    request_start(FAKE_CALL);
    tlib_php_request_eval(two_counted_calls);
    snprintf(msg, sizeof(msg),
             "on, v1.13.1, setting %zu: bootstrap plus two requests", i);
    tlib_pass_if_size_t_equal(msg, 3, captured_count);
    tlib_fail_if_str_equal("on, v1.13.1: request 1", BOOTSTRAP_TXN_NAME,
                           captured[1].name);
    tlib_fail_if_str_equal("on, v1.13.1: request 2", BOOTSTRAP_TXN_NAME,
                           captured[2].name);
    request_end();
    snprintf(msg, sizeof(msg), "on, v1.13.1, setting %zu: logged once", i);
    tlib_pass_if_size_t_equal(msg, 1, log_count(ON_MEANS_AUTO_WARNING));
    engine_destroy();

    /* A classic-mode request decides no worker mode, so it logs nothing. */
    engine_create_version(ini, "v1.11.1");
    request_start_as(RUN_CLASSIC, FAKE_RETURN_ONLY);
    request_end();
    snprintf(msg, sizeof(msg), "on, classic mode, setting %zu: nothing logged",
             i);
    tlib_pass_if_size_t_equal(msg, 0, log_count(ON_MEANS_AUTO_WARNING));
    engine_destroy();
  }
}

/*
 * A thread that RINIT took for classic mode, on an unsupported version. The
 * begin handler confirms it as a worker thread before request 1 runs, and
 * sends the RINIT transaction as the bootstrap. It carries the unsupported
 * outcome and detectedLate, and its send consumes detectedLate, the only
 * pending metric.
 * The confirmation decides the mode, so neither call begins a transaction.
 */
static void test_canary_unsupported(void) {
  engine_create_version("", "v1.11.1");
  request_start_web_as(RUN_BOOTSTRAP_URI_NO_ENV, FAKE_CALL);
  tlib_php_request_eval(two_counted_calls);

  tlib_pass_if_int_equal("canary, unsupported: a worker thread",
                         NR_PHP_FRANKENPHP_THREAD_WORKER,
                         nr_php_frankenphp_thread_role());
  tlib_pass_if_size_t_equal("canary, unsupported: the bootstrap only", 1,
                            captured_count);
  tlib_pass_if_str_equal("canary, unsupported: named as the bootstrap",
                         BOOTSTRAP_TXN_NAME, captured[0].name);
  pass_if_carries("canary, unsupported: the bootstrap's unsupported metric",
                  &captured[0], UNSUPPORTED_METRIC_1_11_1);
  pass_if_carries("canary, unsupported: the bootstrap's detectedLate",
                  &captured[0], NR_PHP_FRANKENPHP_METRIC_DETECTED_LATE);
  tlib_pass_if_true("canary, unsupported: no transaction in call 1",
                    fake.after_call[0].txn_is_null, "NRPRG(txn) was not NULL");
  tlib_pass_if_true("canary, unsupported: no transaction in call 2",
                    fake.after_call[1].txn_is_null, "NRPRG(txn) was not NULL");
  tlib_pass_if_null("canary, unsupported: no transaction left", NRPRG(txn));
  pass_if_php_string("canary, unsupported: the callback ran twice", "2",
                     "(string) $calls");
  pass_if_unsupported_warnings("canary, unsupported: the warning", 1,
                               UNSUPPORTED_IN_RANGE, "v1.11.1", "auto");
  tlib_pass_if_int_equal("canary, unsupported: the pending metrics consumed", 0,
                         (int)nr_php_frankenphp_thread_pending_metrics());

  request_end();
  tlib_pass_if_size_t_equal("canary, unsupported: nothing more at the end", 1,
                            captured_count);
  engine_destroy();
}

/*
 * A thread that RINIT took for classic mode, under off. The begin handler
 * confirms it as a worker thread during call 1, decides the mode and discards
 * the RINIT transaction, so from then on the thread records nothing. Nothing
 * will carry the detected-late metric, so it isn't made pending; the warning
 * is still logged.
 *
 * A request handler that the begin handler never sees, here a __call
 * trampoline, is confirmed only when call 1 returns, and the RINIT
 * transaction is discarded then.
 */
static void test_canary_with_setting_off(void) {
  const callable_case_t* trampoline = NULL;
  size_t i;

  engine_create(WORKER_MODE_INI("off"));
  request_start_web_as(RUN_BOOTSTRAP_URI_NO_ENV, FAKE_CALL);
  tlib_pass_if_not_null("canary, off: a classic-mode transaction at RINIT",
                        NRPRG(txn));

  tlib_php_request_eval(
      "$cb = function () { return 1; };"
      "frankenphp_handle_request($cb);");
  tlib_pass_if_true("canary, off: no transaction in call 1",
                    fake.after_call[0].txn_is_null, "NRPRG(txn) was not NULL");
  tlib_pass_if_null("canary, off: no transaction after call 1", NRPRG(txn));
  tlib_pass_if_false("canary, off: detectedLate isn't pending",
                     detected_late_pending(), "detectedLate is pending");

  tlib_php_request_eval(
      "$started = newrelic_start_transaction(ini_get('newrelic.appname'));");
  pass_if_php_bool("canary, off: start_transaction returns false", false,
                   "$started");

  tlib_php_request_eval("frankenphp_handle_request($cb);");
  tlib_pass_if_size_t_equal("canary, off: nothing captured by call 2", 0,
                            captured_count);

  request_end();
  tlib_pass_if_size_t_equal("canary, off: nothing captured at the end", 0,
                            captured_count);

  for (i = 0; i < CASE_COUNT(rejected_callables); i++) {
    if (nr_streq(rejected_callables[i].label, "__call trampoline")) {
      trampoline = &rejected_callables[i];
    }
  }
  tlib_pass_if_not_null("canary, off: a __call trampoline case", trampoline);
  if (NULL != trampoline) {
    char* code = nr_formatf("$cb = %s; frankenphp_handle_request($cb);",
                            trampoline->expr);

    request_start_web_as(RUN_BOOTSTRAP_URI_NO_ENV, FAKE_CALL);
    tlib_php_request_eval(callable_setup);
    tlib_php_request_eval(code);
    tlib_pass_if_false("canary, off, trampoline: the transaction in call 1",
                       fake.after_call[0].txn_is_null, "NRPRG(txn) was NULL");
    tlib_pass_if_null("canary, off, trampoline: no transaction after call 1",
                      NRPRG(txn));
    tlib_pass_if_false("canary, off, trampoline: detectedLate isn't pending",
                       detected_late_pending(), "detectedLate is pending");
    tlib_php_request_eval(
        "$started = newrelic_start_transaction(ini_get('newrelic.appname'));");
    pass_if_php_bool("canary, off, trampoline: start_transaction returns false",
                     false, "$started");
    request_end();
    tlib_pass_if_size_t_equal("canary, off, trampoline: nothing captured", 0,
                              captured_count);
    tlib_pass_if_size_t_equal(
        "canary, off, trampoline: the warning, once for both confirmations", 1,
        log_count(DETECTED_LATE_WARNING));
    nr_free(code);
  }

  engine_destroy();
}

/*
 * MINIT runs again on a server reload, and, from FrankenPHP v1.12.5, when
 * rebootAllThreads() restarts PHP for opcache_reset() or a worker restart. The
 * mode and the outcome follow the version it reads then.
 */
static void test_version_changes_on_minit(void) {
  engine_create("");

  request_start(FAKE_CALL);
  tlib_php_request_eval(
      "$cb = function () { return 1; };"
      "frankenphp_handle_request($cb);");
  tlib_pass_if_size_t_equal("v1.13.1: bootstrap plus the request", 2,
                            captured_count);
  pass_if_lacks("v1.13.1: the bootstrap isn't unsupported", &captured[0],
                NR_PHP_FRANKENPHP_METRIC_UNSUPPORTED);
  pass_if_carries("v1.13.1: the bootstrap is instrumented", &captured[0],
                  NR_PHP_FRANKENPHP_METRIC_INSTRUMENTED);
  pass_if_carries("v1.13.1: the request's metric", &captured[1],
                  VERSION_METRIC_1_13_1);
  request_end();

  nr_php_frankenphp_set_process_info("frankenphp", "v1.11.1");

  request_start(FAKE_CALL);
  tlib_php_request_eval(
      "$cb = function () { return 1; };"
      "frankenphp_handle_request($cb);");
  tlib_pass_if_size_t_equal("then v1.11.1: the bootstrap only", 1,
                            captured_count);
  tlib_pass_if_str_equal("then v1.11.1: the bootstrap", BOOTSTRAP_TXN_NAME,
                         captured[0].name);
  pass_if_carries("then v1.11.1: unsupported", &captured[0],
                  UNSUPPORTED_METRIC_1_11_1);
  pass_if_carries("then v1.11.1: the version-free unsupported metric",
                  &captured[0], NR_PHP_FRANKENPHP_METRIC_UNSUPPORTED);
  pass_if_lacks("then v1.11.1: not instrumented", &captured[0],
                NR_PHP_FRANKENPHP_METRIC_INSTRUMENTED);
  request_end();

  engine_destroy();
}
/* }}} */

/* {{{ A worker thread that RINIT missed */

/*
 * The tests call such a thread a canary thread: RINIT took it for classic
 * mode, and a later call to frankenphp_handle_request shows that it is a
 * worker thread.
 */

/*
 * Passes if the capture has none of the request data that
 * FAKE_CALL_WITH_REQUEST_DATA gives request 1.
 */
static void pass_if_lacks_request_data(const char* label,
                                       const captured_txn_t* c) {
  char msg[160];

  snprintf(msg, sizeof(msg), "%s: no request.uri from request 1", label);
  tlib_pass_if_null(msg, nr_strstr(NRSAFESTR(c->agent_attributes),
                                   "\"request.uri\":\"\\/r\""));
  snprintf(msg, sizeof(msg), "%s: no request.parameters.id from request 1",
           label);
  tlib_pass_if_null(msg, nr_strstr(NRSAFESTR(c->agent_attributes),
                                   "\"request.parameters.id\":\"1\""));
}

/*
 * Passes if the capture is the transaction that the begin handler sent as
 * the bootstrap of a thread that RINIT took for classic mode: named as the
 * bootstrap, a background job, and carrying the metric that says RINIT
 * missed the thread.
 */
static void pass_if_canary_bootstrap(const char* label,
                                     const captured_txn_t* c) {
  char msg[160];

  snprintf(msg, sizeof(msg), "%s: named as the bootstrap", label);
  tlib_pass_if_str_equal(msg, BOOTSTRAP_TXN_NAME, c->name);
  snprintf(msg, sizeof(msg), "%s: background", label);
  tlib_pass_if_true(msg, c->background, "background=%d", c->background);
  snprintf(msg, sizeof(msg), "%s: detectedLate", label);
  pass_if_carries(msg, c, NR_PHP_FRANKENPHP_METRIC_DETECTED_LATE);
}

/*
 * A worker script whose bootstrap RINIT missed, with request data in
 * requests 1 and 2 and a transaction started between them. bootstrap_code, if
 * any, runs first, in the bootstrap.
 */
static void run_canary_with_request_data(const char* bootstrap_code) {
  engine_create(REQUEST_DATA_INI);
  request_start_web_as(RUN_BOOTSTRAP_URI_NO_ENV, FAKE_CALL_WITH_REQUEST_DATA);
  if (NULL != bootstrap_code) {
    tlib_php_request_eval(bootstrap_code);
  }
  tlib_php_request_eval(
      "$cb = function () { return 1; };"
      "frankenphp_handle_request($cb);"
      "newrelic_start_transaction(ini_get('newrelic.appname'));"
      "frankenphp_handle_request($cb);");
}

/*
 * FrankenPHP waits for a request inside frankenphp_handle_request, before it
 * calls the request handler, and on a quiet thread that wait can last hours.
 * The begin handler sends the RINIT transaction as the bootstrap, stopped
 * when the agent's wrapper was called, not after the wait. The bootstrap's
 * own work runs many times slower under valgrind, so the stop is compared
 * with the time just before the wait, not with a fixed threshold. Without the
 * stop time it would be at least 200 ms later.
 */
static void test_canary_bootstrap_duration_excludes_wait(void) {
  engine_create("");
  request_start_web_as(RUN_BOOTSTRAP_URI_NO_ENV, FAKE_CALL);
  fake.wait_us = 200000;

  tlib_php_request_eval(
      "$cb = function () { return 1; };"
      "frankenphp_handle_request($cb);");

  tlib_pass_if_size_t_equal("excludes the wait: the bootstrap and request 1", 2,
                            captured_count);
  tlib_pass_if_str_equal("excludes the wait: the bootstrap", BOOTSTRAP_TXN_NAME,
                         captured[0].name);
  tlib_pass_if_true("excludes the wait: stopped before the wait",
                    captured[0].root_stop <= fake.before_wait,
                    "root_stop=" NR_TIME_FMT " before_wait=" NR_TIME_FMT,
                    captured[0].root_stop, fake.before_wait);

  request_end();
  engine_destroy();
}

/*
 * A worker loop inside a function, as in a framework's runtime: that
 * function's segment is still open when frankenphp_handle_request is called.
 * It stops when the bootstrap does, so that neither the segment nor its span
 * carries the wait. The test above can't show this, because top-level code
 * opens no segment.
 */
static void test_canary_duration_with_loop_in_function(void) {
  engine_create("");
  request_start_web_as(RUN_BOOTSTRAP_URI_NO_ENV, FAKE_CALL);
  fake.wait_us = 200000;

  tlib_php_request_eval(
      "function worker_loop($cb) { return frankenphp_handle_request($cb); }"
      "worker_loop(function () { return 1; });");

  tlib_pass_if_size_t_equal("loop in a function: the bootstrap and request 1",
                            2, captured_count);
  tlib_pass_if_str_equal("loop in a function: the bootstrap",
                         BOOTSTRAP_TXN_NAME, captured[0].name);
  tlib_pass_if_true("loop in a function: the function's segment is in it",
                    0 != captured[0].max_segment_stop,
                    "max_segment_stop=" NR_TIME_FMT,
                    captured[0].max_segment_stop);
  tlib_pass_if_true("loop in a function: no segment stops after the bootstrap",
                    captured[0].max_segment_stop <= captured[0].root_stop,
                    "max_segment_stop=" NR_TIME_FMT " root_stop=" NR_TIME_FMT,
                    captured[0].max_segment_stop, captured[0].root_stop);
  tlib_pass_if_true("loop in a function: stopped before the wait",
                    captured[0].root_stop <= fake.before_wait,
                    "root_stop=" NR_TIME_FMT " before_wait=" NR_TIME_FMT,
                    captured[0].root_stop, fake.before_wait);

  request_end();
  engine_destroy();
}

/*
 * User code in the bootstrap teardown, which FrankenPHP runs inside the first
 * call, after the agent's wrapper and before the wait for a request, can
 * begin a transaction: a session save handler that calls
 * newrelic_set_appname() replaces the RINIT transaction, and one that calls
 * newrelic_start_transaction() after the bootstrap ended its own begins one
 * where none was open. Either has been open across the wait, which the
 * wrapper's stop time can't be applied to, so the confirmation discards it, as
 * the begin handler discards one on a known worker thread. Nothing is sent
 * for the bootstrap, so detectedLate stays pending, and request 1 carries it.
 */
static void test_canary_txn_begun_in_teardown_discarded(void) {
  static const struct {
    const char* label;
    const char* bootstrap_code;
    const char* teardown_code;
  } cases[] = {
      {"replaced", NULL,
       "$begun = newrelic_set_appname(ini_get('newrelic.appname'));"},
      {"begun where none was open", "newrelic_end_transaction(true);",
       "$begun = newrelic_start_transaction(ini_get('newrelic.appname'));"},
  };
  size_t i;

  engine_create("");
  for (i = 0; i < CASE_COUNT(cases); i++) {
    const char* label = cases[i].label;
    char msg[160];

    request_start_web_as(RUN_BOOTSTRAP_URI_NO_ENV, FAKE_CALL);
    if (NULL != cases[i].bootstrap_code) {
      tlib_php_request_eval(cases[i].bootstrap_code);
      snprintf(msg, sizeof(msg),
               "teardown canary, %s: no transaction at the call", label);
      tlib_pass_if_null(msg, NRPRG(txn));
    }
    fake.code_before_call = cases[i].teardown_code;

    tlib_php_request_eval(
        "$cb = function () { return 1; };"
        "frankenphp_handle_request($cb);");

    snprintf(msg, sizeof(msg), "teardown canary, %s: a transaction began",
             label);
    pass_if_php_bool(msg, true, "$begun");
    snprintf(msg, sizeof(msg), "teardown canary, %s: a worker thread", label);
    tlib_pass_if_int_equal(msg, NR_PHP_FRANKENPHP_THREAD_WORKER,
                           nr_php_frankenphp_thread_role());
    snprintf(msg, sizeof(msg), "teardown canary, %s: request 1 only", label);
    tlib_pass_if_size_t_equal(msg, 1, captured_count);
    snprintf(msg, sizeof(msg),
             "teardown canary, %s: request 1 isn't the bootstrap", label);
    tlib_fail_if_str_equal(msg, BOOTSTRAP_TXN_NAME, captured[0].name);
    snprintf(msg, sizeof(msg), "teardown canary, %s: request 1's detectedLate",
             label);
    pass_if_carries_once(msg, &captured[0],
                         NR_PHP_FRANKENPHP_METRIC_DETECTED_LATE);

    request_end();
  }
  engine_destroy();
}

/*
 * A transaction that began while RINIT took the thread for classic mode is a
 * web transaction, and once its name is frozen it can't become a background
 * job. Sent as the bootstrap, it would carry request 1's HTTP status and
 * response headers, so the begin handler's confirmation discards it. Its name
 * is frozen when the worker script ended it early with
 * newrelic_end_of_transaction(), also after newrelic_set_appname() began it in
 * place of the RINIT transaction, and when the browser agent's footer froze it
 * while it was still recording. Nothing is sent for the bootstrap, so the
 * metric that says RINIT missed the thread stays pending, and request 1
 * carries it: the transaction was discarded, not lost in some other way.
 */
static void test_canary_frozen_bootstrap_discarded(void) {
  static const struct {
    const char* label;
    const char* code;
    bool replaces;
  } cases[] = {
      {"ended early", "newrelic_end_of_transaction();", false},
      {"replaced, then ended early",
       "$replaced = newrelic_set_appname(ini_get('newrelic.appname'));"
       "newrelic_end_of_transaction();",
       true},
      {"frozen by the footer",
       "newrelic_get_browser_timing_header();"
       "newrelic_get_browser_timing_footer();",
       false},
  };
  size_t i;

  engine_create("");
  for (i = 0; i < CASE_COUNT(cases); i++) {
    const char* label = cases[i].label;
    char msg[160];

    request_start_web_as(RUN_BOOTSTRAP_URI_NO_ENV, FAKE_CALL);
    tlib_php_request_eval(cases[i].code);

    if (cases[i].replaces) {
      snprintf(msg, sizeof(msg), "frozen canary, %s: a replacement began",
               label);
      pass_if_php_bool(msg, true, "$replaced");
    }
    snprintf(msg, sizeof(msg),
             "frozen canary, %s: a web transaction with a frozen name", label);
    tlib_pass_if_true(msg,
                      NULL != NRPRG(txn) && NRTXN(status.path_is_frozen)
                          && !NRTXN(status.background),
                      "txn=%p", (void*)NRPRG(txn));

    tlib_php_request_eval(
        "$cb = function () { return 1; };"
        "frankenphp_handle_request($cb);");

    snprintf(msg, sizeof(msg), "frozen canary, %s: nothing sent in call 1",
             label);
    tlib_pass_if_size_t_equal(msg, 0, fake.after_call[0].captured);
    snprintf(msg, sizeof(msg), "frozen canary, %s: request 1 only", label);
    tlib_pass_if_size_t_equal(msg, 1, captured_count);
    snprintf(msg, sizeof(msg),
             "frozen canary, %s: request 1 isn't the bootstrap", label);
    tlib_fail_if_str_equal(msg, BOOTSTRAP_TXN_NAME, captured[0].name);
    snprintf(msg, sizeof(msg), "frozen canary, %s: request 1's detectedLate",
             label);
    pass_if_carries(msg, &captured[0], NR_PHP_FRANKENPHP_METRIC_DETECTED_LATE);

    request_end();
  }
  engine_destroy();
}

/*
 * A thread that RINIT took for classic mode began a web transaction, so RINIT
 * installed the auto-RUM output handler for it, and the confirmation doesn't
 * remove it. HTML that the worker script's bootstrap outputs and flushes then
 * gets the browser agent while the transaction is still a web one, and the
 * footer freezes its name. The begin handler's confirmation discards it, as
 * it does any frozen bootstrap of a missed thread, so no web transaction is
 * sent for the bootstrap that the browser agent's timing points at: request 1
 * is the only transaction, and carries the detected-late metric that the
 * discard left pending.
 */
static void test_canary_bootstrap_html_with_browser_agent_discarded(void) {
  engine_create("");
  request_start_web_as(RUN_BOOTSTRAP_URI_NO_ENV, FAKE_CALL);
  tlib_pass_if_true("canary HTML: a web transaction at RINIT",
                    NULL != NRPRG(txn) && !NRTXN(status.background), "txn=%p",
                    (void*)NRPRG(txn));

  tlib_php_request_eval(
      "echo '<html><head><title>boot</title></head><body>boot</body></html>';"
      "ob_flush();");
  tlib_pass_if_true("canary HTML: the header injected",
                    NULL != NRPRG(txn) && NRTXN(status.rum_header), "txn=%p",
                    (void*)NRPRG(txn));
  tlib_pass_if_true("canary HTML: the footer injected",
                    NULL != NRPRG(txn) && NRTXN(status.rum_footer), "txn=%p",
                    (void*)NRPRG(txn));
  tlib_pass_if_true("canary HTML: a web transaction with a frozen name",
                    NULL != NRPRG(txn) && NRTXN(status.path_is_frozen)
                        && !NRTXN(status.background),
                    "txn=%p", (void*)NRPRG(txn));

  tlib_php_request_eval(
      "$cb = function () { return 1; };"
      "frankenphp_handle_request($cb);");

  tlib_pass_if_size_t_equal("canary HTML: nothing sent in call 1", 0,
                            fake.after_call[0].captured);
  tlib_pass_if_size_t_equal("canary HTML: request 1 only", 1, captured_count);
  tlib_fail_if_str_equal("canary HTML: request 1 isn't the bootstrap",
                         BOOTSTRAP_TXN_NAME, captured[0].name);
  pass_if_carries("canary HTML: request 1's detectedLate", &captured[0],
                  NR_PHP_FRANKENPHP_METRIC_DETECTED_LATE);

  request_end();
  tlib_pass_if_size_t_equal("canary HTML: nothing more at the end", 1,
                            captured_count);
  engine_destroy();
}

/*
 * The pending metrics are consumed only by a transaction that was sent. Here
 * the bootstrap's send fails, so request 1 carries them too, and its send
 * consumes them. If they were cleared when the bootstrap was about to be sent,
 * request 1 wouldn't carry them. The version and the outcome, which every
 * transaction carries, are on both, once each.
 */
static void test_pending_flags_survive_failed_send(void) {
  engine_create("");
  request_start_web_as(RUN_BOOTSTRAP_URI_NO_ENV, FAKE_CALL);
  capture_fail_count = 1;

  tlib_php_request_eval(
      "$cb = function () { return 1; };"
      "frankenphp_handle_request($cb);");

  tlib_pass_if_size_t_equal("failed send: the bootstrap and request 1", 2,
                            captured_count);
  tlib_pass_if_str_equal("failed send: the bootstrap", BOOTSTRAP_TXN_NAME,
                         captured[0].name);
  pass_if_carries("failed send: the bootstrap's detectedLate", &captured[0],
                  NR_PHP_FRANKENPHP_METRIC_DETECTED_LATE);
  pass_if_carries_once("failed send: request 1's detectedLate", &captured[1],
                       NR_PHP_FRANKENPHP_METRIC_DETECTED_LATE);
  pass_if_carries_once("failed send: the bootstrap's outcome", &captured[0],
                       NR_PHP_FRANKENPHP_METRIC_INSTRUMENTED);
  pass_if_carries_once("failed send: request 1's outcome", &captured[1],
                       NR_PHP_FRANKENPHP_METRIC_INSTRUMENTED);
  pass_if_carries_once("failed send: the bootstrap's version", &captured[0],
                       VERSION_METRIC_1_13_1);
  pass_if_carries_once("failed send: request 1's version", &captured[1],
                       VERSION_METRIC_1_13_1);
  tlib_pass_if_int_equal("failed send: consumed by request 1", 0,
                         (int)nr_php_frankenphp_thread_pending_metrics());

  request_end();
  engine_destroy();
}

/*
 * RINIT misses the worker bootstrap, because FRANKENPHP_WORKER isn't set, and
 * takes the thread for classic mode. The begin handler shows that it is a
 * worker thread before request 1 runs. The RINIT transaction isn't ended on
 * entry to the first call, as a worker thread's bootstrap is, but when
 * request 1's handler begins. FrankenPHP has set up request 1 by then, so the
 * transaction is ended without the request data that the superglobals hold.
 * It is sent as the bootstrap, and carries the metric that says RINIT missed
 * the thread. Request 1 has its own transaction. Captured: [0] the RINIT
 * transaction, [1] request 1, [2] the outside handle_request transaction, [3]
 * request 2.
 */
static void test_canary_bootstrap_uri_without_env(void) {
  run_canary_with_request_data(NULL);

  tlib_pass_if_size_t_equal("canary: nothing sent on entry to call 1", 0,
                            fake.on_entry[0].captured);
  tlib_pass_if_size_t_equal("canary: 4 transactions", 4, captured_count);
  pass_if_canary_bootstrap("canary, the RINIT transaction", &captured[0]);
  pass_if_lacks_request_data("canary, the RINIT transaction", &captured[0]);
  pass_if_carries_once("canary, request 1: the outcome metric", &captured[1],
                       NR_PHP_FRANKENPHP_METRIC_INSTRUMENTED);
  pass_if_lacks("canary, request 1: no detectedLate", &captured[1],
                NR_PHP_FRANKENPHP_METRIC_DETECTED_LATE);
  pass_if_has_request_data("canary, request 1", &captured[1], 1);
  tlib_pass_if_str_equal("canary: the outside handle_request transaction",
                         OUTSIDE_HANDLE_REQUEST_TXN_NAME, captured[2].name);
  tlib_fail_if_str_equal("canary, request 2: not the bootstrap",
                         BOOTSTRAP_TXN_NAME, captured[3].name);
  pass_if_carries_once("canary, request 2: the outcome metric", &captured[3],
                       NR_PHP_FRANKENPHP_METRIC_INSTRUMENTED);
  tlib_pass_if_size_t_equal("canary: the warning, once", 1,
                            log_count(DETECTED_LATE_WARNING));

  request_end();
  engine_destroy();
}

/*
 * RINIT can take a worker thread for classic mode with either signal missing,
 * or with both. The begin handler confirms the thread during call 1 whatever
 * RINIT saw, and the warning says which signals that was. The other tests of
 * a missed bootstrap have its URI without FRANKENPHP_WORKER; these have the
 * variable with an HTTP request's URI, and neither signal. Captured: [0] the
 * RINIT transaction, sent as the bootstrap, [1] request 1, [2] request 2.
 */
static void test_detected_late_whatever_rinit_saw(void) {
  static const struct {
    const char* label;
    run_kind_t kind;
    /* What the warning says RINIT saw. */
    const char* signals;
  } kinds[] = {
      {"the variable without the URI", RUN_CLASSIC_WORKER_ENV_SET,
       "FRANKENPHP_WORKER=1 without a worker script's URI"},
      {"neither signal", RUN_CLASSIC, "neither signal"},
  };
  size_t i;

  for (i = 0; i < CASE_COUNT(kinds); i++) {
    const char* label = kinds[i].label;
    char* warning = nr_formatf(
        "warning: RINIT took a FrankenPHP worker thread for classic mode (%s, "
        "request URI '/index.php', $_SERVER['REQUEST_URI'] '/index.php'); "
        "the agent records it as a worker thread "
        "from now on. The signals that FrankenPHP gives for a worker script "
        "may have changed\n",
        kinds[i].signals);
    char msg[160];
    size_t t;

    engine_create("");
    request_start_web_as(kinds[i].kind, FAKE_CALL);
    snprintf(msg, sizeof(msg), "detected late, %s: classic mode at RINIT",
             label);
    tlib_pass_if_int_equal(msg, NR_PHP_FRANKENPHP_THREAD_CLASSIC,
                           nr_php_frankenphp_thread_role());

    tlib_php_request_eval(two_counted_calls);

    snprintf(msg, sizeof(msg), "detected late, %s: a worker thread", label);
    tlib_pass_if_int_equal(msg, NR_PHP_FRANKENPHP_THREAD_WORKER,
                           nr_php_frankenphp_thread_role());
    snprintf(msg, sizeof(msg),
             "detected late, %s: the bootstrap and 2 requests", label);
    tlib_pass_if_size_t_equal(msg, 3, captured_count);
    snprintf(msg, sizeof(msg), "detected late, %s, the RINIT transaction",
             label);
    pass_if_canary_bootstrap(msg, &captured[0]);
    snprintf(msg, sizeof(msg), "detected late, %s: detectedLate, once", label);
    pass_if_carries_once(msg, &captured[0],
                         NR_PHP_FRANKENPHP_METRIC_DETECTED_LATE);
    for (t = 0; t < 3 && t < captured_count; t++) {
      snprintf(msg, sizeof(msg), "detected late, %s, transaction %zu", label,
               t);
      pass_if_outcome(msg, &captured[t], NR_PHP_FRANKENPHP_OUTCOME_INSTRUMENTED,
                      "1.13.1");
    }
    for (t = 1; t < 3 && t < captured_count; t++) {
      snprintf(msg, sizeof(msg),
               "detected late, %s, request %zu: no detectedLate", label, t);
      pass_if_lacks(msg, &captured[t], NR_PHP_FRANKENPHP_METRIC_DETECTED_LATE);
    }
    snprintf(msg, sizeof(msg), "detected late, %s: the warning names it, once",
             label);
    tlib_pass_if_size_t_equal(msg, 1, log_count(warning));

    request_end();
    engine_destroy();
    nr_free(warning);
  }
}

/*
 * FrankenPHP 1.14.2 gives a worker bootstrap SCRIPT_NAME + PATH_INFO in
 * SG(request_info).request_uri, and the worker script's base name in
 * $_SERVER['REQUEST_URI']. RINIT recognises the bootstrap from $_SERVER's,
 * whatever the worker script is called, so nothing is detected late. The last
 * two cases check RINIT only: a worker file directly in /, whose SCRIPT_NAME
 * is empty, and an absolute path, which 1.14.2 can't give but which is tested
 * defensively.
 */
static void test_bootstrap_v1142_recognised_at_rinit(void) {
  static const struct {
    char* uri;
    const char* server_uri;
    bool calls;
  } cases[] = {
      {.uri = "/index.php", .server_uri = "index.php", .calls = true},
      {.uri = "/frankenphp-worker.php",
       .server_uri = "frankenphp-worker.php",
       .calls = true},
      {.uri = "/worker", .server_uri = "worker", .calls = true},
      {.uri = "/my worker.php", .server_uri = "my%20worker.php", .calls = true},
      {.uri = "", .server_uri = "index.php", .calls = false},
      {.uri = "/app/public/index.php",
       .server_uri = "index.php",
       .calls = false},
  };
  size_t i;

  for (i = 0; i < CASE_COUNT(cases); i++) {
    const char* uri = cases[i].uri;
    char msg[160];
    size_t t;

    engine_create("");
    request_start_web_with_uris(cases[i].uri, cases[i].server_uri, "1",
                                FAKE_CALL);

    snprintf(msg, sizeof(msg),
             "1.14.2 bootstrap '%s': a worker thread at RINIT", uri);
    tlib_pass_if_int_equal(msg, NR_PHP_FRANKENPHP_THREAD_WORKER,
                           nr_php_frankenphp_thread_role());
    snprintf(msg, sizeof(msg), "1.14.2 bootstrap '%s': named at RINIT", uri);
    tlib_pass_if_not_null(msg, NRPRG(txn));
    if (NULL != NRPRG(txn)) {
      tlib_pass_if_str_equal(msg, "frankenphp/worker/bootstrap",
                             NRPRG(txn)->path);
    }

    if (cases[i].calls) {
      tlib_php_request_eval(two_counted_calls);
      snprintf(msg, sizeof(msg), "1.14.2 bootstrap '%s': the bootstrap first",
               uri);
      tlib_pass_if_true(msg, captured_count > 0, "captured_count=%zu",
                        captured_count);
      if (captured_count > 0) {
        tlib_pass_if_str_equal(msg, BOOTSTRAP_TXN_NAME, captured[0].name);
      }
    }

    request_end();
    for (t = 0; t < captured_count; t++) {
      snprintf(msg, sizeof(msg),
               "1.14.2 bootstrap '%s': no detectedLate in [%zu]", uri, t);
      pass_if_lacks(msg, &captured[t], NR_PHP_FRANKENPHP_METRIC_DETECTED_LATE);
    }
    snprintf(msg, sizeof(msg), "1.14.2 bootstrap '%s': no warning", uri);
    tlib_pass_if_size_t_equal(
        msg, 0, log_count("RINIT took a FrankenPHP worker thread"));
    engine_destroy();
  }
}

/*
 * On FrankenPHP 1.14.2 a classic-mode request has a leading slash in both
 * URIs, so it stays classic, with FRANKENPHP_WORKER misconfigured too. The
 * role is read before pass_if_classic_run_keeps_its_transaction(), which ends
 * the request, and each case has its own engine, so that its lines are its
 * own.
 *
 * This guards against taking too much for a bootstrap: a request with a
 * leading slash in both URIs stays classic, whatever FRANKENPHP_WORKER says.
 */
static void test_classic_v1142_stays_classic(void) {
  engine_create("");
  request_start_as(RUN_CLASSIC_WORKER_ENV_SET_V1142, FAKE_THROW_NOT_WORKER);
  tlib_pass_if_int_equal("1.14.2 classic with the variable: classic at RINIT",
                         NR_PHP_FRANKENPHP_THREAD_CLASSIC,
                         nr_php_frankenphp_thread_role());
  pass_if_classic_run_keeps_its_transaction("1.14.2 classic with the variable");
  tlib_pass_if_size_t_equal(
      "1.14.2 classic with the variable: the info line, once", 1,
      log_count(WORKER_ENV_SET_INFO));
  engine_destroy();

  engine_create("");
  request_start_with_uris("/index.php", "/blog", NULL, FAKE_THROW_NOT_WORKER);
  tlib_pass_if_int_equal("1.14.2 classic: classic at RINIT",
                         NR_PHP_FRANKENPHP_THREAD_CLASSIC,
                         nr_php_frankenphp_thread_role());
  pass_if_classic_run_keeps_its_transaction("1.14.2 classic");
  tlib_pass_if_size_t_equal("1.14.2 classic: nothing about the variable", 0,
                            log_count("FRANKENPHP_WORKER is 1"));
  tlib_pass_if_size_t_equal("1.14.2 classic: nothing about the URI", 0,
                            log_count("looks like a worker script's"));
  engine_destroy();
}

/*
 * A php_server or worker env directive can replace $_SERVER['REQUEST_URI'].
 * Before FrankenPHP 1.14.2 SG(request_info).request_uri still has the
 * bootstrap shape, so RINIT still recognises the bootstrap. From 1.14.2
 * neither URI has the shape then, and the canary catches it at runtime.
 *
 * This guards against reading $_SERVER's URI alone: SG's still decides here.
 */
static void test_env_override_before_v1142(void) {
  engine_create("");
  request_start_with_uris("worker.php", "/x", "1", FAKE_RETURN_ONLY);
  tlib_pass_if_int_equal("env override: a worker thread at RINIT",
                         NR_PHP_FRANKENPHP_THREAD_WORKER,
                         nr_php_frankenphp_thread_role());
  tlib_pass_if_not_null("env override: a transaction", NRPRG(txn));
  if (NULL != NRPRG(txn)) {
    tlib_pass_if_str_equal("env override: named as the bootstrap at RINIT",
                           "frankenphp/worker/bootstrap", NRPRG(txn)->path);
  }
  request_end();
  engine_destroy();
}

/*
 * Only $_SERVER['REQUEST_URI'] has the bootstrap shape, as with an env
 * REQUEST_URI without a leading slash, and FRANKENPHP_WORKER isn't set. The
 * run is classic mode, and the info line names both URIs.
 */
static void test_server_uri_without_variable_logged(void) {
  char* info = nr_formatf(NO_WORKER_ENV_INFO_FORMAT, "/index.php", "x");

  engine_create("");
  request_start_with_uris("/index.php", "x", NULL, FAKE_THROW_NOT_WORKER);
  tlib_pass_if_int_equal("$_SERVER URI without the variable: classic at RINIT",
                         NR_PHP_FRANKENPHP_THREAD_CLASSIC,
                         nr_php_frankenphp_thread_role());
  pass_if_classic_run_keeps_its_transaction(
      "$_SERVER URI without the variable");
  tlib_pass_if_size_t_equal(
      "$_SERVER URI without the variable: the info line names both URIs", 1,
      log_count(info));
  engine_destroy();
  nr_free(info);
}

/*
 * The known gap: with variables_order lacking S, $_SERVER is empty, and on
 * FrankenPHP 1.14.2 SG(request_info).request_uri has a leading slash. Neither
 * URI has the bootstrap shape, so RINIT doesn't ask sapi_getenv(), although
 * it would read FRANKENPHP_WORKER=1 there, and takes the bootstrap for
 * classic mode. The first call confirms the worker thread, and the canary
 * fires.
 *
 * This pins the gap, so it must change when the gap is closed.
 */
static void test_canary_v1142_without_s(void) {
  static const char warning[]
      = "warning: RINIT took a FrankenPHP worker thread for classic mode "
        "(neither signal, request URI '/index.php', $_SERVER['REQUEST_URI'] "
        "'')";
  char* (*saved_getenv)(const char* name, size_t name_len) = NULL;

  engine_create("variables_order=EGPC\n");
  saved_getenv = sapi_module.getenv;
  sapi_module.getenv = fake_sapi_getenv;

  request_start_with_uris("/index.php", NULL, NULL, FAKE_CALL);
  tlib_pass_if_int_equal("1.14.2 without S: classic at RINIT",
                         NR_PHP_FRANKENPHP_THREAD_CLASSIC,
                         nr_php_frankenphp_thread_role());
  tlib_php_request_eval(two_counted_calls);
  tlib_pass_if_int_equal("1.14.2 without S: a worker thread after the calls",
                         NR_PHP_FRANKENPHP_THREAD_WORKER,
                         nr_php_frankenphp_thread_role());
  tlib_pass_if_true("1.14.2 without S: a transaction sent", captured_count > 0,
                    "captured_count=%zu", captured_count);
  if (captured_count > 0) {
    pass_if_carries_once("1.14.2 without S: detectedLate on the first",
                         &captured[0], NR_PHP_FRANKENPHP_METRIC_DETECTED_LATE);
  }
  tlib_pass_if_size_t_equal("1.14.2 without S: the warning, once", 1,
                            log_count(warning));

  request_end();
  sapi_module.getenv = saved_getenv;
  engine_destroy();
}

/*
 * Every RINIT logs, at verbosedebug, both URIs and what it made of them.
 * Each line is the run's own: the second run has no $_SERVER URI, and shows
 * none rather than the first run's. The URIs are logged without a query
 * string, a fragment or ; parameters, as the agent stores a request URI. From
 * FrankenPHP 1.14.2 SG's is the decoded path, so a request for
 * /index.php/a%0Ab gives it a newline; a control byte is logged as ?, so that
 * a request can't add a line of its own to the log.
 */
static void test_rinit_logs_both_uris(void) {
  /*
   * In a variable: tlib's assertion puts the expression it is given into a
   * format, and the %0A of a literal in it would read as a conversion.
   */
  static const char control_bytes_line[]
      = "FrankenPHP RINIT saw neither signal (request URI "
        "'/index.php/a?forged?[0m?', $_SERVER['REQUEST_URI'] "
        "'/index.php/a%0Ab'); the script run is classic mode";

  engine_create("");
  request_start_as(RUN_WORKER_BOOTSTRAP_V1142, FAKE_RETURN_ONLY);
  request_end();
  request_start_with_uris("/index.php", NULL, NULL, FAKE_RETURN_ONLY);
  request_end();
  request_start_with_uris("/blog?token=secret", "/blog;s=1?token=secret#x",
                          NULL, FAKE_RETURN_ONLY);
  request_end();
  request_start_with_uris("/index.php/a\nforged\x1b[0m\x7f", "/index.php/a%0Ab",
                          NULL, FAKE_RETURN_ONLY);
  request_end();

  tlib_pass_if_size_t_equal(
      "RINIT log: the 1.14.2 bootstrap", 1,
      log_count("FrankenPHP RINIT saw both signals (request URI '/index.php', "
                "$_SERVER['REQUEST_URI'] 'index.php'); the script run is a "
                "worker bootstrap"));
  tlib_pass_if_size_t_equal(
      "RINIT log: no $_SERVER URI", 1,
      log_count("FrankenPHP RINIT saw neither signal (request URI "
                "'/index.php', $_SERVER['REQUEST_URI'] ''); the script run "
                "is classic mode"));
  tlib_pass_if_size_t_equal(
      "RINIT log: URIs without their query", 1,
      log_count("FrankenPHP RINIT saw neither signal (request URI '/blog', "
                "$_SERVER['REQUEST_URI'] '/blog'); the script run is classic "
                "mode"));
  tlib_pass_if_size_t_equal("RINIT log: no query string", 0,
                            log_count("token=secret"));
  tlib_pass_if_size_t_equal("RINIT log: control bytes logged as ?", 1,
                            log_count(control_bytes_line));
  tlib_pass_if_size_t_equal("RINIT log: no line starts with the forged text", 0,
                            log_count("\nforged"));
  engine_destroy();
}

/*
 * The RINIT line about the URIs, to fill with the SG and the $_SERVER URI as
 * the gate keeps them. A run that isn't a worker bootstrap ends in classic
 * mode, whatever signals its URIs give.
 */
#define RINIT_URIS_LOG_FORMAT                                         \
  "(request URI '%s', $_SERVER['REQUEST_URI'] '%s'); the script run " \
  "is classic mode"

/*
 * Runs a request without FRANKENPHP_WORKER, with the given
 * SG(request_info).request_uri and $_SERVER['REQUEST_URI'], in an engine of its
 * own, and passes if RINIT logged the URIs as the kept ones.
 */
static void pass_if_rinit_keeps_uris(const char* msg,
                                     char* uri,
                                     const char* server_uri,
                                     const char* kept_uri,
                                     const char* kept_server_uri) {
  char* line = nr_formatf(RINIT_URIS_LOG_FORMAT, kept_uri, kept_server_uri);

  engine_create("");
  request_start_with_uris(uri, server_uri, NULL, FAKE_RETURN_ONLY);
  request_end();
  tlib_pass_if_size_t_equal(msg, 1, log_count(line));
  engine_destroy();
  nr_free(line);
}

/*
 * What RINIT keeps of a URI, besides what test_rinit_logs_both_uris() shows.
 * The bytes from 0x80 on are kept, as a decoded path has UTF-8 in it. The
 * control bytes are the ones below 0x20, and 0x7f, so a space and ~ are kept
 * and 0x1f isn't. The cut is at the first ?, # or ;, whichever comes first,
 * and $_SERVER's URI is kept the same way as SG's.
 */
static void test_rinit_keeps_uris_as_documented(void) {
  static const struct {
    const char* label;
    char* uri;
    const char* server_uri;
    const char* kept_uri;
    const char* kept_server_uri;
  } cases[] = {
      {.label = "bytes from 0x80",
       .uri = "/caf\xc3\xa9\x9b",
       .server_uri = "/caf%C3%A9",
       .kept_uri = "/caf\xc3\xa9\x9b",
       .kept_server_uri = "/caf%C3%A9"},
      {.label = "a space, 0x1f and ~",
       .uri = "/a b\x1f~",
       .server_uri = "/ok",
       .kept_uri = "/a b?~",
       .kept_server_uri = "/ok"},
      {.label = "only control bytes",
       .uri = "\n\x01",
       .server_uri = "/ok",
       .kept_uri = "??",
       .kept_server_uri = "/ok"},
      {.label = "cut at the first byte",
       .uri = "?x",
       .server_uri = "#y",
       .kept_uri = "",
       .kept_server_uri = ""},
      {.label = "cut at #",
       .uri = "/x#frag",
       .server_uri = "/ok",
       .kept_uri = "/x",
       .kept_server_uri = "/ok"},
      {.label = "cut at ; without ?",
       .uri = "/x;p=1",
       .server_uri = "/ok",
       .kept_uri = "/x",
       .kept_server_uri = "/ok"},
      {.label = "control bytes in $_SERVER's",
       .uri = "/ok",
       .server_uri = "/s\nforged",
       .kept_uri = "/ok",
       .kept_server_uri = "/s?forged"},
  };
  size_t i;

  for (i = 0; i < CASE_COUNT(cases); i++) {
    char msg[128];

    snprintf(msg, sizeof(msg), "RINIT log: %s", cases[i].label);
    pass_if_rinit_keeps_uris(msg, cases[i].uri, cases[i].server_uri,
                             cases[i].kept_uri, cases[i].kept_server_uri);
  }
}

/*
 * How many bytes of a URI the gate keeps: NR_PHP_FRANKENPHP_RINIT_URI_SIZE,
 * which php_frankenphp_gate.c doesn't share, less the terminating NUL.
 */
#define RINIT_URI_KEPT_BYTES 255

/* A URI of a slash, count a's and the tail. */
static char* slash_a_tail_uri(size_t count, const char* tail) {
  char* uri = (char*)nr_malloc(1 + count + nr_strlen(tail) + 1);

  uri[0] = '/';
  nr_memset(uri + 1, 'a', count);
  nr_strcpy(uri + 1 + count, tail);
  return uri;
}

/*
 * A URI of 255 bytes is kept whole and one of 256 or more is cut to 255, as
 * SG's and as $_SERVER's. The last case has its ? within the 255 bytes and is
 * longer than 255 with its query string, so the cut at the ? shows on a URI
 * over the limit.
 */
static void test_rinit_truncates_uris(void) {
  static const struct {
    size_t count;
    const char* tail;
  } cases[] = {
      {RINIT_URI_KEPT_BYTES - 1, ""},
      {RINIT_URI_KEPT_BYTES, ""},
      {RINIT_URI_KEPT_BYTES + 45, ""},
      {RINIT_URI_KEPT_BYTES - 5, "?token=secret"},
  };
  size_t i;

  for (i = 0; i < CASE_COUNT(cases); i++) {
    size_t kept_count = cases[i].count;
    char* uri = slash_a_tail_uri(cases[i].count, cases[i].tail);
    char* kept;
    char msg[128];

    if (kept_count > RINIT_URI_KEPT_BYTES - 1) {
      kept_count = RINIT_URI_KEPT_BYTES - 1;
    }
    kept = slash_a_tail_uri(kept_count, "");

    snprintf(msg, sizeof(msg), "RINIT log: SG's URI of %zu a's and '%s'",
             cases[i].count, cases[i].tail);
    pass_if_rinit_keeps_uris(msg, uri, "/ok", kept, "/ok");
    snprintf(msg, sizeof(msg), "RINIT log: $_SERVER's URI of %zu a's and '%s'",
             cases[i].count, cases[i].tail);
    pass_if_rinit_keeps_uris(msg, "/ok", uri, "/ok", kept);

    nr_free(kept);
    nr_free(uri);
  }
}

/*
 * The line about the URIs is written on every script run, classic mode
 * included, so it must not be logged above verbosedebug. At debug, the level
 * below it, the line that is logged once per MINIT is there, and this one
 * isn't.
 */
static void test_rinit_uris_line_is_verbosedebug(void) {
  engine_create("newrelic.loglevel=debug\n");
  request_start_as(RUN_CLASSIC_WORKER_ENV_SET, FAKE_RETURN_ONLY);
  request_end();

  tlib_pass_if_size_t_equal("debug level: the info line is logged", 1,
                            log_count(WORKER_ENV_SET_INFO));
  tlib_pass_if_size_t_equal("debug level: the line about the URIs isn't", 0,
                            log_count("FrankenPHP RINIT saw"));
  engine_destroy();
}

/*
 * newrelic_set_appname() in a bootstrap that RINIT missed discards the RINIT
 * transaction, by default, and begins a replacement, which records the rest
 * of the bootstrap. The replacement is sent as the bootstrap when request 1's
 * handler begins, and carries detectedLate. Captured: [0] the replacement, [1]
 * request 1, [2] the outside handle_request transaction, [3] request 2.
 */
static void test_canary_after_set_appname(void) {
  run_canary_with_request_data(
      "$replaced = newrelic_set_appname(ini_get('newrelic.appname'));");

  pass_if_php_bool("canary after set_appname: a replacement began", true,
                   "$replaced");
  tlib_pass_if_size_t_equal("canary after set_appname: 4 transactions", 4,
                            captured_count);
  pass_if_canary_bootstrap("canary after set_appname, the replacement",
                           &captured[0]);
  pass_if_lacks_request_data("canary after set_appname, the replacement",
                             &captured[0]);
  pass_if_lacks("canary after set_appname, request 1: no detectedLate",
                &captured[1], NR_PHP_FRANKENPHP_METRIC_DETECTED_LATE);
  tlib_pass_if_str_equal(
      "canary after set_appname: the outside handle_request transaction",
      OUTSIDE_HANDLE_REQUEST_TXN_NAME, captured[2].name);

  request_end();
  engine_destroy();
}

/*
 * A bootstrap that RINIT missed and that the worker script named keeps its
 * name, and is a background job. It began while the thread was taken for
 * classic mode, so it was not marked as one when it began: the begin handler's
 * confirmation marks it. Without that it would be sent as
 * WebTransaction/Custom/boot.
 */
static void test_canary_named_bootstrap(void) {
  engine_create("");
  request_start_web_as(RUN_BOOTSTRAP_URI_NO_ENV, FAKE_CALL);

  tlib_php_request_eval(
      "newrelic_name_transaction('boot');"
      "$cb = function () { return 1; };"
      "frankenphp_handle_request($cb);");

  tlib_pass_if_size_t_equal("named canary: it and request 1", 2,
                            captured_count);
  tlib_pass_if_str_equal("named canary: keeps its name",
                         "OtherTransaction/Custom/boot", captured[0].name);
  tlib_pass_if_true("named canary: background", captured[0].background,
                    "background=%d", captured[0].background);
  pass_if_carries("named canary: detectedLate", &captured[0],
                  NR_PHP_FRANKENPHP_METRIC_DETECTED_LATE);
  tlib_fail_if_str_equal("named canary: request 1 is its own",
                         "OtherTransaction/Custom/boot", captured[1].name);
  tlib_fail_if_str_equal("named canary: request 1 isn't the bootstrap",
                         BOOTSTRAP_TXN_NAME, captured[1].name);

  request_end();
  engine_destroy();
}

/*
 * RINIT began no transaction, because the app wasn't connected to the daemon
 * yet. The confirmation still makes the metric pending, for the next
 * transaction the thread sends. Here the app is still backing off when
 * request 1 begins, so nothing is sent, and the metric stays pending.
 */
static void test_canary_without_rinit_txn(void) {
  nr_status_t (*saved_appinfo_hook)(nrapp_t*) = NULL;

  engine_create("");
  saved_appinfo_hook = nr_cmd_appinfo_hook;
  nr_cmd_appinfo_hook = mock_cmd_appinfo_unknown;
  request_start_web_as(RUN_BOOTSTRAP_URI_NO_ENV, FAKE_CALL);
  tlib_pass_if_null("no RINIT transaction: none at RINIT", NRPRG(txn));
  nr_cmd_appinfo_hook = saved_appinfo_hook;

  tlib_php_request_eval(
      "$cb = function () { return 1; };"
      "frankenphp_handle_request($cb);");

  tlib_pass_if_int_equal("no RINIT transaction: a worker thread",
                         NR_PHP_FRANKENPHP_THREAD_WORKER,
                         nr_php_frankenphp_thread_role());
  tlib_pass_if_size_t_equal("no RINIT transaction: nothing sent", 0,
                            captured_count);
  tlib_pass_if_true("no RINIT transaction: detectedLate pending",
                    detected_late_pending(), "pending=%u",
                    nr_php_frankenphp_thread_pending_metrics());

  request_end();
  engine_destroy();
}

/*
 * A bootstrap that RINIT missed and that the worker script ignored is
 * discarded by the confirmation, without being sent, so the metric stays
 * pending, and request 1 carries it.
 */
static void test_canary_after_ignored_bootstrap(void) {
  engine_create("");
  request_start_web_as(RUN_BOOTSTRAP_URI_NO_ENV, FAKE_CALL);

  tlib_php_request_eval(
      "newrelic_ignore_transaction();"
      "$cb = function () { return 1; };"
      "frankenphp_handle_request($cb);");

  tlib_pass_if_size_t_equal("ignored canary: nothing sent during call 1", 0,
                            fake.after_call[0].captured);
  tlib_pass_if_size_t_equal("ignored canary: request 1 only", 1,
                            captured_count);
  tlib_fail_if_str_equal("ignored canary: request 1 isn't the bootstrap",
                         BOOTSTRAP_TXN_NAME, captured[0].name);
  pass_if_carries("ignored canary: request 1's detectedLate", &captured[0],
                  NR_PHP_FRANKENPHP_METRIC_DETECTED_LATE);

  request_end();
  engine_destroy();
}

/*
 * Leaves in the thread's Composer entry what a successful scan leaves there:
 * one package, collected, under a new epoch that no transaction has sent. The
 * open transaction holds the entry, as every transaction does from its begin.
 */
static void seed_composer_scan(void) {
  nr_composer_thread_entry_t* entry
      = (NULL == NRPRG(txn)) ? NULL : NRPRG(txn)->composer_info.entry;

  tlib_pass_if_not_null("seeded scan: the thread's Composer entry", entry);
  if (NULL == entry) {
    return;
  }

  nr_php_packages_destroy(&entry->packages);
  entry->packages = nr_php_packages_create();
  nr_php_packages_add_package(
      entry->packages,
      nr_php_package_create_with_source(COMPOSER_TEST_PACKAGE, "1.2.3",
                                        NR_PHP_PACKAGE_SOURCE_COMPOSER));
  entry->status = NR_COMPOSER_API_STATUS_PACKAGES_COLLECTED;
  entry->epoch += 1;
}

/*
 * The bootstrap scans the Composer packages once, when it loads the
 * autoloader, and a worker thread doesn't scan again. When only the return of
 * call 1 confirms a thread that RINIT took for classic mode, here because the
 * request handler is a __call trampoline, the RINIT transaction is discarded,
 * and the scan must outlive it: the next transaction the thread sends, here
 * one begun between calls 1 and 2, pulls it.
 */
static void test_confirmed_by_return_keeps_composer_scan(void) {
  engine_create("");
  request_start_web_as(RUN_BOOTSTRAP_URI_NO_ENV, FAKE_CALL);
  seed_composer_scan();
  tlib_php_request_eval(callable_setup);

  tlib_php_request_eval(
      "$cb = [$t, 'anything'];"
      "frankenphp_handle_request($cb);");
  tlib_pass_if_int_equal("composer scan: confirmed by the return",
                         NR_PHP_FRANKENPHP_THREAD_WORKER,
                         nr_php_frankenphp_thread_role());
  tlib_pass_if_null("composer scan: the RINIT transaction discarded",
                    NRPRG(txn));
  tlib_pass_if_size_t_equal("composer scan: nothing sent in call 1", 0,
                            captured_count);

  tlib_php_request_eval(
      "newrelic_start_transaction(ini_get('newrelic.appname'));"
      "frankenphp_handle_request($cb);");
  tlib_pass_if_size_t_equal("composer scan: the next transaction", 1,
                            captured_count);
  tlib_pass_if_str_equal("composer scan: it pulled the scan", "1.2.3",
                         captured[0].composer_package_version);

  request_end();
  engine_destroy();
}

/*
 * In classic mode frankenphp_handle_request throws before it calls the
 * request handler, so the begin handler never runs and an exception is
 * pending on return: nothing confirms the thread. Its transaction is still
 * open after the call, and the request is recorded as one classic-mode
 * transaction, whose only FrankenPHP metric is the version.
 */
static void test_canary_not_fired_in_classic_mode(void) {
  engine_create("");
  request_start_web_as(RUN_CLASSIC, FAKE_THROW_NOT_WORKER);

  tlib_php_request_eval(
      "$called = false;"
      "try {"
      "  frankenphp_handle_request(function () {"
      "    $GLOBALS['called'] = true;"
      "  });"
      "} catch (RuntimeException $e) {}");

  pass_if_php_bool("classic mode: the request handler wasn't called", false,
                   "$called");
  tlib_pass_if_int_equal("classic mode: still a classic-mode thread",
                         NR_PHP_FRANKENPHP_THREAD_CLASSIC,
                         nr_php_frankenphp_thread_role());
  tlib_pass_if_not_null("classic mode: the transaction is still open",
                        NRPRG(txn));
  tlib_pass_if_size_t_equal("classic mode: nothing sent during the call", 0,
                            captured_count);
  tlib_pass_if_int_equal("classic mode: nothing pending", 0,
                         (int)nr_php_frankenphp_thread_pending_metrics());

  request_end();
  tlib_pass_if_size_t_equal("classic mode: one transaction", 1, captured_count);
  tlib_fail_if_str_equal("classic mode: not the bootstrap", BOOTSTRAP_TXN_NAME,
                         captured[0].name);
  tlib_pass_if_str_equal("classic mode: only the version metric",
                         VERSION_METRIC_1_13_1,
                         NRSAFESTR(captured[0].frankenphp_metrics));

  engine_destroy();
}
/* }}} */
#endif /* ZTS && PHP 8.0+ */

void test_main(void* p NRUNUSED) {
#if defined(ZTS) && ZEND_MODULE_API_NO >= ZEND_8_0_X_API_NO
  test_harness_fake_is_wrapped_and_reachable();
  test_harness_worker_bootstrap_signals();
  test_harness_run_kinds();
  test_bootstrap_txn_ended_before_real_function();
  test_bootstrap_named_at_rinit();
  test_bootstrap_not_recording_app_unknown();
  test_bootstrap_not_recording_txn_ignored();
  test_bootstrap_ended_early_is_sent();
  test_failed_boot_recorded_as_bootstrap();
  test_return_value_passes_through();
  test_same_callable_reuses_wraprec();
  test_agent_disabled_for_request();
  test_wrapped_callable_types();
  test_rejected_callable_types();
  test_deprecated_callable_reported_once();
  test_invalid_argument();
  test_called_outside_worker_mode();
  test_classic_runs_keep_their_transaction();
  test_signal_disagreement_logged_once();
  test_sapi_getenv_fallback();
  test_sapi_getenv_only_for_bootstrap_uri();
  test_sapi_getenv_for_either_uri();
  test_one_transaction_per_call();
  test_user_code_between_requests_not_recorded();
  test_each_callable_type_gets_transactions();
  test_closure_recreated_each_loop_pass();
  test_warm_up_call_prevents_transactions();
  test_callback_with_a_parameter();
  test_requests_are_isolated();
  test_api_calls_inside_callback();
  test_api_started_txn_after_failed_begin();
  test_callback_throws();
  test_nested_call_site();
  test_uncaught_exception_recorded_with_status_500();
  test_throwing_error_group_callback();
  test_buffered_html_gets_browser_agent();
  test_direct_call_begins_no_transaction();
  test_loop_body_txn_ended_as_left();
  test_loop_body_txn_named_by_framework_keeps_its_name();
  test_confirmed_by_return();
  test_handler_called_from_user_code_keeps_its_segment();
  test_loop_body_txn_not_recording();
  test_bootstrap_replaced_before_first_call();
  test_bootstrap_background_from_begin();
  test_frozen_background_bootstrap_not_marked_again();
  test_named_bootstrap_replacement_is_background();
  test_failed_boot_after_set_appname();
  test_txn_begun_in_bootstrap_teardown_is_discarded();
  test_txn_begun_in_bootstrap_teardown_unsupported();
  test_outside_handle_request_txn_keeps_request_data();
  test_second_worker_lifetime();
  test_requests_started_on_canary_thread();
  test_requests_started_without_open_txn();
  test_txn_after_counter_exit_keeps_request_data();
  test_txn_after_request_takes_no_inbound_headers();
  test_version_metric();
  test_outcome_metrics();
  test_setting_off();
  test_unsupported_failed_boot();
  test_unsupported_version();
  test_unsupported_warning_says_why();
  test_outcome_and_pending_cleared_at_next_rinit();
  test_force_allows_technical_floor();
  test_on_means_auto();
  test_canary_unsupported();
  test_canary_with_setting_off();
  test_version_changes_on_minit();
  test_canary_bootstrap_duration_excludes_wait();
  test_canary_duration_with_loop_in_function();
  test_canary_txn_begun_in_teardown_discarded();
  test_canary_frozen_bootstrap_discarded();
  test_canary_bootstrap_html_with_browser_agent_discarded();
  test_pending_flags_survive_failed_send();
  test_canary_bootstrap_uri_without_env();
  test_detected_late_whatever_rinit_saw();
  test_bootstrap_v1142_recognised_at_rinit();
  test_classic_v1142_stays_classic();
  test_env_override_before_v1142();
  test_server_uri_without_variable_logged();
  test_canary_v1142_without_s();
  test_rinit_logs_both_uris();
  test_rinit_keeps_uris_as_documented();
  test_rinit_truncates_uris();
  test_rinit_uris_line_is_verbosedebug();
  test_canary_after_set_appname();
  test_canary_named_bootstrap();
  test_canary_without_rinit_txn();
  test_canary_after_ignored_bootstrap();
  test_confirmed_by_return_keeps_composer_scan();
  test_canary_not_fired_in_classic_mode();
#endif
}
