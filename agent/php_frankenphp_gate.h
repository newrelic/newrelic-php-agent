/*
 * Copyright 2026 New Relic Corporation. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * The gate decides whether the agent instruments FrankenPHP's worker mode. It
 * keeps what the agent learns about the FrankenPHP process at every MINIT, and
 * the helpers that read it.
 */

#ifndef PHP_FRANKENPHP_GATE_H
#define PHP_FRANKENPHP_GATE_H

#include "php_includes.h"
#include "nr_axiom.h"
#include "nr_txn.h"

#ifdef ZTS

/*
 * The names. Each is defined here and nowhere else, and the code and the tests
 * use these macros, so renaming one means changing this header, plus any
 * comment that spells the name out. The INI setting's name is spelled out in
 * agent/scripts/newrelic.ini.template too.
 *
 * Each name that ends in / is a prefix, which
 * nr_php_frankenphp_version_metric_name() follows with the FrankenPHP version.
 */

/* The INI setting that turns worker mode instrumentation on or off. */
#define NR_PHP_FRANKENPHP_INI_WORKER_MODE "newrelic.frankenphp.worker_mode"

/* On every FrankenPHP transaction the agent sends, classic mode included. */
#define NR_PHP_FRANKENPHP_METRIC_VERSION_PREFIX \
  "Supportability/PHP/FrankenPHP/Version/"

/*
 * The three outcomes of a worker thread, one of which goes on every
 * transaction the thread sends in its worker lifetime, once the agent knows
 * it is a worker thread.
 */

/* A version the agent supports. */
#define NR_PHP_FRANKENPHP_METRIC_INSTRUMENTED \
  "Supportability/PHP/FrankenPHP/Worker/Instrumented"

/*
 * A version the agent doesn't support, which worker_mode=force instruments
 * anyway. The prefix is followed by the version.
 */
#define NR_PHP_FRANKENPHP_METRIC_FORCED \
  "Supportability/PHP/FrankenPHP/Worker/Forced"
#define NR_PHP_FRANKENPHP_METRIC_FORCED_PREFIX \
  NR_PHP_FRANKENPHP_METRIC_FORCED "/"

/*
 * A version the setting doesn't allow. The prefix is followed by the version.
 */
#define NR_PHP_FRANKENPHP_METRIC_UNSUPPORTED \
  "Supportability/PHP/FrankenPHP/Worker/Unsupported"
#define NR_PHP_FRANKENPHP_METRIC_UNSUPPORTED_PREFIX \
  NR_PHP_FRANKENPHP_METRIC_UNSUPPORTED "/"

/*
 * How many bytes of a version that doesn't parse a metric name keeps. A
 * version that parses is rendered as X.Y.Z and never cut. A pre-release
 * version such as v1.12.0-beta.1 fits, and so do the first 16 hex digits of
 * the git SHA that a static build without a version reports, which are enough
 * to name the commit.
 */
#define NR_PHP_FRANKENPHP_VERSION_METRIC_MAX 16

/*
 * A worker thread that RINIT took for classic mode, and that the agent
 * detected as a worker thread only later.
 */
#define NR_PHP_FRANKENPHP_METRIC_DETECTED_LATE \
  "Supportability/PHP/FrankenPHP/Worker/detectedLate"

/*
 * The name of the transaction that is open on a worker thread outside a
 * frankenphp_handle_request() call: between two calls, or after the last one.
 * It is sent as
 * OtherTransaction/Custom/frankenphp/worker/outside_handle_request.
 */
#define NR_PHP_FRANKENPHP_OUTSIDE_HANDLE_REQUEST_TXN_NAME \
  "frankenphp/worker/outside_handle_request"

/*
 * The name of the worker bootstrap transaction. It is sent as
 * OtherTransaction/Custom/frankenphp/worker/bootstrap.
 */
#define NR_PHP_FRANKENPHP_BOOTSTRAP_TXN_NAME "frankenphp/worker/bootstrap"

/*
 * The technical floor: the oldest FrankenPHP version that the agent can
 * instrument worker mode on at all, under worker_mode=force too. The gate's
 * floor and the warning for a version below it are both built from these
 * numbers, so the two can't disagree.
 */
#define NR_PHP_FRANKENPHP_TECHNICAL_FLOOR_MAJOR 1
#define NR_PHP_FRANKENPHP_TECHNICAL_FLOOR_MINOR 2
#define NR_PHP_FRANKENPHP_TECHNICAL_FLOOR_PATCH 4

/* The string literal vX.Y.Z for three integer constants. */
#define NR_PHP_FRANKENPHP_VERSION_LITERAL(X, Y, Z) \
  "v" NR_STR2(X) "." NR_STR2(Y) "." NR_STR2(Z)

#define NR_PHP_FRANKENPHP_TECHNICAL_FLOOR_TEXT                               \
  NR_PHP_FRANKENPHP_VERSION_LITERAL(NR_PHP_FRANKENPHP_TECHNICAL_FLOOR_MAJOR, \
                                    NR_PHP_FRANKENPHP_TECHNICAL_FLOOR_MINOR, \
                                    NR_PHP_FRANKENPHP_TECHNICAL_FLOOR_PATCH)

/*
 * The parts of the warning logged, once per worker lifetime, when the gate
 * records no worker request transactions. Which parts a warning has depends
 * on why the version is unsupported:
 *
 *   FrankenPHP '<version>' + LOG_UNSUPPORTED + LOG_WITH_SETTING + <setting>
 *     + LOG_NO_TRANSACTIONS + LOG_FORCE_HINT
 *       a version from v1.2.4 to v1.11.1
 *   FrankenPHP '<version>' + LOG_UNREADABLE + ... (the same)
 *       a version that isn't X.Y.Z: a source build reports dev, and a static
 *       build without a version reports a git SHA
 *       https://github.com/php/frankenphp/blob/v1.11.2/frankenphp.h#L9-L11
 *       https://github.com/php/frankenphp/blob/v1.11.2/build-static.sh#L82-L84
 *   LOG_NO_VERSION + LOG_WITH_SETTING + <setting> + LOG_NO_TRANSACTIONS
 *     + LOG_FORCE_HINT
 *       no version, or an empty one
 *   FrankenPHP '<version>' + LOG_BELOW_FLOOR + LOG_NO_TRANSACTIONS
 *       a version below v1.2.4, which worker_mode=force doesn't help, so no
 *       setting and no hint
 */
#define NR_PHP_FRANKENPHP_LOG_UNSUPPORTED " isn't supported in worker mode"
#define NR_PHP_FRANKENPHP_LOG_UNREADABLE \
  " can't be read as X.Y.Z and" NR_PHP_FRANKENPHP_LOG_UNSUPPORTED
#define NR_PHP_FRANKENPHP_LOG_NO_VERSION \
  "FrankenPHP, with no version reported," NR_PHP_FRANKENPHP_LOG_UNSUPPORTED
#define NR_PHP_FRANKENPHP_LOG_BELOW_FLOOR             \
  " is below " NR_PHP_FRANKENPHP_TECHNICAL_FLOOR_TEXT \
  ", which worker mode can't instrument at all"
#define NR_PHP_FRANKENPHP_LOG_WITH_SETTING \
  " with " NR_PHP_FRANKENPHP_INI_WORKER_MODE "="
#define NR_PHP_FRANKENPHP_LOG_NO_TRANSACTIONS \
  ", so the agent records no worker request transactions in this worker " \
  "lifetime"
#define NR_PHP_FRANKENPHP_LOG_FORCE_HINT \
  "; set " NR_PHP_FRANKENPHP_INI_WORKER_MODE \
  "=force to instrument it anyway, which isn't supported"

/*
 * A FrankenPHP version that nr_php_frankenphp_parse_version() parsed: the
 * three numbers of X.Y.Z, in order. Each is a non-negative int; the parser
 * rejects a version whose numbers don't fit. They are compared major first,
 * then minor, then patch.
 */
typedef struct {
  int major; /* X: the major version. */
  int minor; /* Y: the minor version. */
  int patch; /* Z: the patch version. */
} nr_php_frankenphp_version_t;

/*
 * Purpose : Parse a FrankenPHP version, as the module's version string holds
 *           it.
 *
 *           One leading lowercase v is stripped. What is left must be exactly
 *           X.Y.Z: three decimal numbers, each starting with a digit and
 *           fitting in an int, with nothing before, between or after them.
 *           Anything else, such as dev, a git SHA, a release candidate or an
 *           empty string, is an unknown version.
 *
 * Params  : 1. The version string. May be NULL.
 *           2. Where to store the parsed version.
 *
 * Returns : True if the version was parsed. False for an unknown version, in
 *           which case the output is left alone.
 */
extern bool nr_php_frankenphp_parse_version(const char* version,
                                            nr_php_frankenphp_version_t* out);

/*
 * Purpose : Record what the agent learned about the process at MINIT, and
 *           clear the log-once flags.
 *
 *           MINIT runs again when the server reloads its configuration, and,
 *           from FrankenPHP v1.12.5, when rebootAllThreads() restarts PHP for
 *           opcache_reset() or a worker restart, so this is called again then,
 *           and what it records replaces what an earlier call recorded.
 *
 *           It runs only at MINIT, when no thread serves a request: both paths
 *           stop every PHP thread before MINIT runs again, as
 *           nr_php_populate_frankenphp_process_globals in php_minit.c says:
 *           https://github.com/php/frankenphp/blob/v1.13.6/phpmainthread.go#L162-L214
 *           So nothing reads the process globals while it writes them, and it
 *           writes them without synchronisation.
 *
 *           Sets is_frankenphp in the process globals to 1 when the SAPI is
 *           frankenphp, and to 0 otherwise. Replaces frankenphp_version with a
 *           copy of the version when the SAPI is frankenphp, or with NULL
 *           when it isn't or when the version is NULL.
 *
 * Params  : 1. The name of the SAPI. May be NULL.
 *           2. The version of the frankenphp module. May be NULL.
 */
extern void nr_php_frankenphp_set_process_info(const char* sapi_name,
                                               const char* version);

/* The lines that nr_php_frankenphp_log_once() logs once each. */
typedef enum {
  NR_PHP_FRANKENPHP_LOG_OFF,
  NR_PHP_FRANKENPHP_LOG_WORKER_ENV_SET,
  NR_PHP_FRANKENPHP_LOG_NO_WORKER_ENV,
  NR_PHP_FRANKENPHP_LOG_ON_MEANS_AUTO,
  NR_PHP_FRANKENPHP_LOG_DETECTED_LATE,
  /* How many lines there are, not a line. The flags are sized from it. */
  NR_PHP_FRANKENPHP_LOG_COUNT
} nr_php_frankenphp_log_once_t;

/*
 * Purpose : Tell the caller whether it is the first to log the given line
 *           since the last nr_php_frankenphp_set_process_info(), which every
 *           MINIT calls. A process that outlives a MINIT, as on a
 *           configuration reload, logs each line again after it.
 *
 *           It is thread safe. A misconfigured FRANKENPHP_WORKER makes every
 *           classic-mode RINIT on every thread ask, so once a line has been
 *           logged, asking again takes no lock and writes nothing.
 *
 * Params  : 1. Which line.
 *
 * Returns : True the first time it is called for the line, false after that.
 */
extern bool nr_php_frankenphp_log_once(nr_php_frankenphp_log_once_t what);

/*
 * What a script run turned out to be, going by the two signals FrankenPHP
 * gives the agent: the request URI, which it gives twice, and the
 * FRANKENPHP_WORKER variable.
 *
 * Each signal catches a case in which the other fails, so a run is a worker
 * bootstrap only when both say so. When they disagree the run is classic mode,
 * and the two kinds of disagreement are told apart so that each can be logged.
 */
typedef enum {
  /* An HTTP request, or a run that has neither signal. */
  NR_PHP_FRANKENPHP_RUN_CLASSIC,
  /* A worker script's bootstrap: both signals say so. */
  NR_PHP_FRANKENPHP_RUN_BOOTSTRAP,
  /* The variable is "1", but neither URI is bootstrap-shaped. */
  NR_PHP_FRANKENPHP_RUN_CLASSIC_WORKER_ENV_SET,
  /* A URI is bootstrap-shaped, but the variable isn't "1". */
  NR_PHP_FRANKENPHP_RUN_CLASSIC_NO_WORKER_ENV
} nr_php_frankenphp_run_t;

/*
 * Purpose : Classify a script run from the two request URIs and the value of
 *           the FRANKENPHP_WORKER variable.
 *
 *           A URI is bootstrap-shaped when it isn't NULL, isn't empty, has no
 *           leading slash and isn't *. The URI signal holds when either URI
 *           is: from FrankenPHP 1.14.2 only $_SERVER['REQUEST_URI'] is, for a
 *           worker bootstrap. The variable counts only when it is exactly "1":
 *           "0", "true", "" and " 1" count as unset.
 *
 * Params  : 1. SG(request_info).request_uri. May be NULL.
 *           2. $_SERVER['REQUEST_URI']. May be NULL.
 *           3. The value of FRANKENPHP_WORKER. May be NULL.
 *
 * Returns : How the run is classified.
 */
extern nr_php_frankenphp_run_t nr_php_frankenphp_classify_run(
    const char* request_uri,
    const char* server_request_uri,
    const char* frankenphp_worker);

/* What newrelic.frankenphp.worker_mode is set to. */
typedef enum {
  /* Instrument the versions the agent supports. The default. */
  NR_PHP_FRANKENPHP_SETTING_AUTO = 0,
  /* Also instrument versions the agent can work with but doesn't support. */
  NR_PHP_FRANKENPHP_SETTING_FORCE,
  NR_PHP_FRANKENPHP_SETTING_OFF,
  /*
   * on, 1, true or yes: read as auto. It is kept apart from auto only so that
   * the agent can say so in its log, once per MINIT, when the first worker
   * thread decides its mode.
   */
  NR_PHP_FRANKENPHP_SETTING_AUTO_FROM_ON
} nr_php_frankenphp_setting_t;

/* What the agent does with worker mode, given the setting and the version. */
typedef enum {
  /* Worker mode is recorded. */
  NR_PHP_FRANKENPHP_MODE_INSTRUMENTED,
  /*
   * The version is one the agent doesn't support, so no worker request
   * transaction is recorded. The worker script's bootstrap is, and so is any
   * transaction that the script begins itself outside a worker request. They
   * carry the Worker/Unsupported and Worker/Unsupported/<version> metrics.
   */
  NR_PHP_FRANKENPHP_MODE_UNSUPPORTED,
  /* The setting turned worker mode instrumentation off. */
  NR_PHP_FRANKENPHP_MODE_OFF
} nr_php_frankenphp_mode_t;

/*
 * Purpose : Decide what the agent does with worker mode.
 *
 *           With worker_mode=off the answer is off, whatever the version. With
 *           worker_mode=auto, and with auto_from_on, which is auto, worker mode
 *           is instrumented from v1.11.2, the oldest version the agent
 *           supports, and unsupported below that. An unknown version (NULL,
 *           empty or unparseable) is unsupported under auto. With
 *           worker_mode=force, it is instrumented from v1.2.4, the oldest
 *           version the agent can work with, and also when the version is
 *           unknown, as on a custom build, and unsupported only below v1.2.4.
 *           The two floors are fixed, not tied to the latest release.
 *
 *           "Forced" is not a mode: a forced worker thread behaves exactly as
 *           an instrumented one, so the answer is instrumented, and the
 *           out-parameter tells the two apart.
 *
 * Params  : 1. The setting.
 *           2. The version as read from FrankenPHP, which may be NULL. It is
 *              parsed by nr_php_frankenphp_parse_version().
 *           3. Where to store whether worker_mode=force made the difference.
 *              It is set to false on entry, and to true only when the answer is
 *              instrumented and the version is unknown or below v1.11.2. May
 *              be NULL.
 *
 * Returns : What the agent does.
 */
extern nr_php_frankenphp_mode_t nr_php_frankenphp_mode_for(
    nr_php_frankenphp_setting_t setting,
    const char* version,
    bool* forced);

/* What the agent takes the current thread for, in this script run. */
typedef enum {
  /* RINIT didn't classify the run, as when the agent is disabled for it. */
  NR_PHP_FRANKENPHP_THREAD_UNKNOWN = 0,
  /* RINIT took the run for classic mode, and nothing has shown otherwise. */
  NR_PHP_FRANKENPHP_THREAD_CLASSIC,
  /* A worker thread: RINIT saw a worker bootstrap, or a call showed it. */
  NR_PHP_FRANKENPHP_THREAD_WORKER
} nr_php_frankenphp_thread_role_t;

/*
 * Purpose : Classify the script run, and begin its transaction. RINIT calls
 *           this on FrankenPHP instead of beginning the transaction itself.
 *
 *           First it drops the last script run's outcome, and the metrics
 *           that are still pending from it, which no transaction consumed.
 *
 *           The run is classified once, from the two request URIs,
 *           SG(request_info).request_uri and $_SERVER['REQUEST_URI'], and the
 *           FRANKENPHP_WORKER variable, and the classification is kept until
 *           RSHUTDOWN, with both URIs, cut at the first ?, # or ;, with
 *           control bytes as ? and truncated. Both URIs and the
 *           classification are logged at verbosedebug. A worker bootstrap
 *           makes the thread a worker thread, and decides its mode from the
 *           setting and the version. Unless the mode is off, its transaction
 *           is named as the bootstrap and made a background job as soon as it
 *           begins. Every other run is classic mode, and its transaction
 *           begins as on any other SAPI. Each of the two ways in which the
 *           signals can disagree is logged once per MINIT.
 */
extern void nr_php_frankenphp_rinit(void);

/*
 * Purpose : Tell what the agent takes the current thread for.
 *
 * Returns : The thread's role until RSHUTDOWN.
 */
extern nr_php_frankenphp_thread_role_t nr_php_frankenphp_thread_role(void);

/*
 * Purpose : Tell what the agent does with worker mode on the current thread.
 *
 * Returns : The mode that nr_php_frankenphp_mode_for() gives for the setting
 *           and the version read at MINIT, decided when the thread became a
 *           worker thread. Meaningful only on a worker thread.
 */
extern nr_php_frankenphp_mode_t nr_php_frankenphp_thread_mode(void);

/*
 * Which outcome metric the transactions that the current thread sends carry.
 * It is decided with the mode, when the thread becomes a worker thread, and
 * lasts for the worker lifetime: it outlives RSHUTDOWN, because a transaction
 * still open then is sent in post-deactivate, and the next RINIT clears it.
 */
typedef enum {
  /* Not a worker thread, or one under off: no outcome metric. */
  NR_PHP_FRANKENPHP_OUTCOME_NONE = 0,
  /* Worker/Instrumented. */
  NR_PHP_FRANKENPHP_OUTCOME_INSTRUMENTED,
  /* Worker/Forced and Worker/Forced/<version>. */
  NR_PHP_FRANKENPHP_OUTCOME_FORCED,
  /* Worker/Unsupported and Worker/Unsupported/<version>. */
  NR_PHP_FRANKENPHP_OUTCOME_UNSUPPORTED
} nr_php_frankenphp_outcome_t;

/*
 * Purpose : Tell which outcome metric the current thread's transactions carry.
 *
 *           Exposed for tests: the gate reads the outcome directly, and
 *           nothing outside the tests calls this.
 *
 * Returns : The outcome of the thread's worker lifetime, or
 *           NR_PHP_FRANKENPHP_OUTCOME_NONE.
 */
extern nr_php_frankenphp_outcome_t nr_php_frankenphp_thread_outcome(void);

/*
 * Purpose : Make the current thread a worker thread, once a call has shown
 *           that RINIT took it for classic mode wrongly, and decide its mode
 *           and its outcome as RINIT does for a worker bootstrap.
 *
 *           Unless the mode is off, it also makes the detected-late metric
 *           pending, for the next transaction the thread sends. Whatever the
 *           mode, it logs a warning, once per MINIT, with what RINIT saw:
 *           the run's classification and the two request URIs.
 */
extern void nr_php_frankenphp_confirm_worker_thread(void);

/*
 * Purpose : Forget what RINIT learned about the current thread: its role and
 *           mode, the run's classification and the two request URIs.
 *
 *           The outcome and the pending metrics are kept: a transaction still
 *           open when the script run ends is sent after RSHUTDOWN, and carries
 *           them.
 */
extern void nr_php_frankenphp_gate_rshutdown(void);

/*
 * The supportability metrics that wait for the next transaction the thread
 * sends, as bits. Unlike the version and the outcome, which go on every
 * transaction, each of these goes on one: the next one the thread sends in
 * the worker lifetime, because the transaction that should carry it may not
 * exist when the agent learns of it: RINIT began none, because the app wasn't
 * connected to the daemon yet, or the confirmation discards the open one.
 */
typedef enum {
  /* RINIT took a worker thread for classic mode: Worker/detectedLate. */
  NR_PHP_FRANKENPHP_PENDING_DETECTED_LATE = 1u << 0
} nr_php_frankenphp_pending_t;

/*
 * Purpose : Tell which metrics are pending on the current thread.
 *
 *           Exposed for tests: the gate reads the pending bits directly, and
 *           nothing outside the tests calls this.
 *
 * Returns : The nr_php_frankenphp_pending_t bits that are set.
 */
extern unsigned nr_php_frankenphp_thread_pending_metrics(void);

/*
 * Purpose : Build the name of a metric that ends in the FrankenPHP version.
 *
 *           A version that nr_php_frankenphp_parse_version() parses is
 *           rendered as X.Y.Z, without the leading v, so that v1.13.1 and
 *           1.13.1 give the same name. Any other version is rendered as
 *           unknown when it is NULL or empty, and otherwise as its first
 *           NR_PHP_FRANKENPHP_VERSION_METRIC_MAX bytes, with every byte other
 *           than an ASCII letter, a digit, ., _, + or - replaced by _, so that
 *           the version can't add segments to the name or make it invalid
 *           UTF-8.
 *
 * Params  : 1. The metric's prefix, which ends in /.
 *           2. The version as read from FrankenPHP. May be NULL.
 *
 * Returns : The metric name, which the caller must free, or NULL when the
 *           prefix is NULL.
 */
extern char* nr_php_frankenphp_version_metric_name(const char* prefix,
                                                   const char* version);

/*
 * Purpose : Add the FrankenPHP metrics to a transaction that is about to be
 *           sent: Version/<version>, then the thread's outcome metrics, if
 *           it has an outcome, then the pending metrics. The version and the
 *           outcome go on every transaction, so they are never pending. The
 *           pending metrics stay pending until nr_php_frankenphp_txn_sent()
 *           says that the send succeeded.
 *
 *           It reads no thread state but the outcome and the pending metrics,
 *           both of which outlive RSHUTDOWN, so it also works in
 *           post-deactivate.
 *
 * Params  : 1. The transaction.
 */
extern void nr_php_frankenphp_txn_sending(nrtxn_t* txn);

/*
 * Purpose : Clear the pending metrics, once the transaction that carries them
 *           has been sent. The outcome is kept for the thread's next
 *           transaction.
 */
extern void nr_php_frankenphp_txn_sent(void);

#endif /* ZTS */

#endif /* PHP_FRANKENPHP_GATE_H */
