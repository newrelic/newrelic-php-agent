/*
 * Copyright 2020 New Relic Corporation. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * This file handles agent initialization and registration.
 */
#ifndef PHP_NEWRELIC_HDR
#define PHP_NEWRELIC_HDR

#include "nr_banner.h"
#include "nr_mysqli_metadata.h"
#include "nr_segment.h"
#include "nr_txn.h"
#include "php_extension.h"
#include "php_objtable.h"
#include "util_hashmap.h"
#include "util_matcher.h"
#include "util_vector.h"

#define PHP_NEWRELIC_EXT_NAME "newrelic"

extern PHP_MINIT_FUNCTION(newrelic);
extern PHP_MSHUTDOWN_FUNCTION(newrelic);
extern PHP_RINIT_FUNCTION(newrelic);
extern PHP_RSHUTDOWN_FUNCTION(newrelic);
extern PHP_MINFO_FUNCTION(newrelic);
extern int nr_php_post_deactivate(void);

extern void nr_php_late_initialization(void);
extern nrobj_t* nr_php_app_settings(void);

extern zend_module_entry newrelic_module_entry;
#define phpext_newrelic_ptr &newrelic_module_entry

/*
 * Compile guard: ZTS is only supported on PHP 8.3+. Before PHP 8.3, each
 * thread gets its own copy of every internal function, so the agent's handler
 * patch on an internal function reaches only the thread that ran the first
 * RINIT. php-src 3b75f07 ("Stop copying internal functions into each
 * thread", first in PHP 8.3.0) makes the threads share them.
 */
#ifdef ZTS
#if ZEND_MODULE_API_NO < ZEND_8_3_X_API_NO
#error "ZTS is only supported with PHP 8.3+"
#endif
#endif

/*
 * PHP 5.5 and 7.0 both introduced a number of changes to the internal
 * representation of execute data state. These macros abstract away the vast
 * majority of those changes so the rest of the code can simply use the macros
 * and not have to take the different APIs into account.
 */

/* OVERWRITE_ZEND_EXECUTE_DATA allows testing of components with the previous
 * method of overwriting until the handler functions are complete.
 * Additionally, gives us flexibility of toggling back to previous method of
 * instrumentation. When checking in, leave this toggled on to have the CI work
 * as long as possible until the handler functionality is implemented.*/

// #define OVERWRITE_ZEND_EXECUTE_DATA true

#if ZEND_MODULE_API_NO >= ZEND_8_0_X_API_NO \
    && !defined OVERWRITE_ZEND_EXECUTE_DATA /* PHP 8.0+ and OAPI */
#define NR_SPECIALFNPTR_PROTO                              \
  struct _nruserfn_t *wraprec, nr_segment_t *auto_segment, \
      zend_execute_data *execute_data, zval *func_return_value
#define NR_SPECIALFNPTR_ORIG_ARGS \
  wraprec, auto_segment, execute_data, func_return_value
#define NR_SPECIALFN_PROTO                                \
  nruserfn_t *wraprec, zend_execute_data *execute_data, , \
      zval *func_return_value
#define NR_OP_ARRAY (&execute_data->func->op_array)
#define NR_EXECUTE_PROTO \
  zend_execute_data *execute_data, zval *func_return_value
#define NR_EXECUTE_PROTO_OVERWRITE zend_execute_data* execute_data
#define NR_EXECUTE_ORIG_ARGS_OVERWRITE execute_data
#define NR_EXECUTE_ORIG_ARGS execute_data, func_return_value
#define NR_UNUSED_SPECIALFN (void)execute_data
#define NR_UNUSED_FUNC_RETURN_VALUE (void)func_return_value
/* NR_ZEND_EXECUTE_HOOK to be removed in future ticket */
#define NR_ZEND_EXECUTE_HOOK zend_execute_ex
#else
#define NR_SPECIALFNPTR_PROTO                              \
  struct _nruserfn_t *wraprec, nr_segment_t *auto_segment, \
      zend_execute_data *execute_data
#define NR_SPECIALFNPTR_ORIG_ARGS wraprec, auto_segment, execute_data
#define NR_SPECIALFN_PROTO nruserfn_t *wraprec, zend_execute_data *execute_data
#define NR_OP_ARRAY (&execute_data->func->op_array)
#define NR_EXECUTE_PROTO zend_execute_data* execute_data
#define NR_EXECUTE_PROTO_OVERWRITE zend_execute_data* execute_data
#define NR_EXECUTE_ORIG_ARGS_OVERWRITE execute_data
#define NR_EXECUTE_ORIG_ARGS execute_data
#define NR_UNUSED_SPECIALFN (void)execute_data
#define NR_UNUSED_FUNC_RETURN_VALUE
#define NR_ZEND_EXECUTE_HOOK zend_execute_ex
#endif

#if ZEND_MODULE_API_NO >= ZEND_8_0_X_API_NO \
    && !defined OVERWRITE_ZEND_EXECUTE_DATA
#define NR_GET_RETURN_VALUE_PTR &func_return_value
#else
#define NR_GET_RETURN_VALUE_PTR nr_php_get_return_value_ptr(TSRMLS_C)
#endif

#define NR_UNUSED_EXECUTE_DATA (void)execute_data;
#define NR_UNUSED_HT
#define NR_UNUSED_RETURN_VALUE (void)return_value;
#define NR_UNUSED_RETURN_VALUE_PTR
#define NR_UNUSED_RETURN_VALUE_USED
#define NR_UNUSED_THIS_PTR
#define NR_PHP_RECORDSQL_OFF NR_SQL_NONE
#define NR_PHP_RECORDSQL_RAW NR_SQL_RAW
#define NR_PHP_RECORDSQL_OBFUSCATED NR_SQL_OBFUSCATED

/*
 * Convenience macro to handle unused TSRM parameters.
 */
#define NR_UNUSED_TSRMLS

typedef enum {
  NR_FW_UNSET = 0,

  NR_FW_CAKEPHP,
  NR_FW_CODEIGNITER,
  NR_FW_DRUPAL, /* Drupal 6/7 */
  NR_FW_DRUPAL8,
  NR_FW_JOOMLA,
  NR_FW_LARAVEL,
  NR_FW_MAGENTO1,
  NR_FW_MAGENTO2,
  NR_FW_SLIM,
  NR_FW_SYMFONY4,
  NR_FW_WORDPRESS,
  NR_FW_YII1,
  NR_FW_YII2,
  NR_FW_LAMINAS3,
  NR_FW_NONE, /* Must be immediately before NR_FW_MUST_BE_LAST */
  NR_FW_MUST_BE_LAST
} nrframework_t;

typedef struct _nrcallbackfn_t {
  zend_fcall_info fci;
  zend_fcall_info_cache fcc;
  bool is_set;
} nrcallbackfn_t;

/*
 * Per-request globals. This is designed for thread safety.
 * These are the globals that are accessible to each request, of which
 * there may be multiple in a multi-threaded environment. PHP takes care of
 * locking / multiple access via it's TSRM. Thus this is where we store any
 * data that is specific to each request, which is the vast majority of our
 * data. We have very few things that are genuinely global. Those few that are
 * are defined in php_agent.h.
 *
 * These are set by the PHP INI parser.
 * All variables that are set in the INI file actually use a small structure,
 * one that holds the value as well as where the value was set. Please see
 * php_nrini.c for details.
 */
typedef struct _nrinistr_t {
  char* value;
  int where;
} nrinistr_t;

typedef struct _nrinibool_t {
  zend_bool value;
  int where;
} nrinibool_t;

typedef struct _nriniuint_t {
  zend_uint value;
  int where;
} nriniuint_t;

typedef struct _nriniint_t {
  int value;
  int where;
} nriniint_t;

typedef struct _nrinitime_t {
  nrtime_t value;
  int where;
} nrinitime_t;

typedef struct _nrinifw_t {
  nrframework_t value;
  int where;
} nrinifw_t;

/*
 * Various function pointer types used for instrumentation and hook functions.
 */

#if ZEND_MODULE_API_NO < ZEND_7_3_X_API_NO
typedef void (*nrphpfn_t)(INTERNAL_FUNCTION_PARAMETERS);
#else
typedef void(ZEND_FASTCALL* nrphpfn_t)(INTERNAL_FUNCTION_PARAMETERS);
#endif /* PHP < 7.3 */

#if ZEND_MODULE_API_NO >= ZEND_8_1_X_API_NO
typedef void (*nrphperrfn_t)(int type,
                             zend_string* error_filename,
                             uint error_lineno,
                             zend_string* message);
#elif ZEND_MODULE_API_NO == ZEND_8_0_X_API_NO
typedef void (*nrphperrfn_t)(int type,
                             const char* error_filename,
                             uint error_lineno,
                             zend_string* message);
#else
typedef void (*nrphperrfn_t)(int type,
                             const char* error_filename,
                             uint error_lineno,
                             const char* fmt,
                             va_list args)
    ZEND_ATTRIBUTE_PTR_FORMAT(printf, 4, 0);
#endif /* PHP >= 8.0 */
typedef zend_op_array* (*nrphpcfile_t)(zend_file_handle* file_handle,
                                       int type TSRMLS_DC);
typedef zend_op_array* (*nrphpcstr_t)(zval* source_string,
                                      char* filename TSRMLS_DC);
typedef void (*nrphpexecfn_t)(NR_EXECUTE_PROTO_OVERWRITE TSRMLS_DC);
typedef void (*nrphpcufafn_t)(zend_function* func,
                              const zend_function* caller TSRMLS_DC);
typedef int (*nrphphdrfn_t)(sapi_header_struct* sapi_header,
                            sapi_header_op_enum op,
                            sapi_headers_struct* sapi_headers TSRMLS_DC);

typedef void (*nr_php_execute_internal_function_t)(
    zend_execute_data* execute_data,
    zval* return_value);

typedef struct _nr_php_ini_attribute_config_t {
  nrinibool_t enabled;
  nrinistr_t include;
  nrinistr_t exclude;
} nr_php_ini_attribute_config_t;

typedef struct _ini_t {
  nrinistr_t license;   // newrelic.license
  nrinistr_t appnames;  // newrelic.appname
  nrinibool_t enabled;  // newrelic.enabled
  nrinibool_t
      errors_enabled;  // newrelic.error_collector.enabled - paired with RPM
  nrinibool_t
      ignore_user_exception_handler;  // newrelic.error_collector.ignore_user_exception_handler
  nrinibool_t
      ignore_framework_error_exception_handler;  // newrelic.error_collector.ignore_framework_error_exception_handler
  nriniint_t ignore_errors;      // newrelic.error_collector.ignore_errors
  nrinistr_t ignore_exceptions;  // newrelic.error_collector.ignore_exceptions
  nrinibool_t
      record_database_errors;  // newrelic.error_collector.record_database_errors
  nrinibool_t
      prioritize_api_errors;  // newrelic.error_collector.prioritize_api_errors
  nrinibool_t
      remove_trailing_path;  // newrelic.webtransaction.name.remove_trailing_path
  nrinibool_t
      browser_monitoring_auto_instrument;  // newrelic.browser_monitoring.auto_instrument
  nrinibool_t browser_monitoring_debug;  // newrelic.browser_monitoring.debug
  nrinistr_t browser_monitoring_loader;  // newrelic.browser_monitoring.loader

  nrinibool_t drupal_modules;   // newrelic.framework.drupal.modules
  nrinibool_t wordpress_hooks;  // newrelic.framework.wordpress.hooks
  nrinistr_t
      wordpress_hooks_options;  // newrelic.framework.wordpress.hooks.options
  nrinitime_t
      wordpress_hooks_threshold;  // newrelic.framework.wordpress.hooks.threshold
  nrinistr_t
      wordpress_hooks_skip_filename;  // newrelic.framework.wordpress.hooks_skip_filename
  nrinibool_t analytics_events_enabled;  // DEPRECATED
                                         // newrelic.analytics_events.enabled
  nrinibool_t
      transaction_tracer_capture_attributes;  // DEPRECATED
                                              // newrelic.transaction_tracer.capture_attributes
  nrinibool_t
      error_collector_capture_attributes;  // DEPRECATED
                                           // newrelic.error_collector.capture_attributes
  nrinibool_t
      analytics_events_capture_attributes;  // DEPRECATED
                                            // newrelic.analytics_events.capture_attributes
  nrinibool_t
      browser_monitoring_capture_attributes;  // DEPRECATED
                                              // newrelic.browser_monitoring.capture_attributes
  nrinibool_t
      transaction_events_enabled;    // newrelic.transaction_events.enabled
  nrinibool_t error_events_enabled;  // newrelic.error_collector.capture_events
  nr_php_ini_attribute_config_t attributes;  // newrelic.attributes.*
  nr_php_ini_attribute_config_t
      transaction_tracer_attributes;  // newrelic.transaction_tracer.attributes.*
  nr_php_ini_attribute_config_t
      error_collector_attributes;  // newrelic.error_collector.attributes.*
  nr_php_ini_attribute_config_t
      transaction_events_attributes;  // newrelic.transaction_events.attributes.*
  nr_php_ini_attribute_config_t
      span_events_attributes;  // newrelic.span_events.attributes.*
  nr_php_ini_attribute_config_t
      browser_monitoring_attributes;  // newrelic.browser_monitoring.attributes.*
  nr_php_ini_attribute_config_t
      log_context_data_attributes;  // newrelic.application_logging.forwarding.context_data.*
  nrinibool_t custom_events_enabled;  // newrelic.custom_insights_events.enabled
  nriniuint_t
      custom_events_max_samples_stored;  // newrelic.custom_events.max_samples_stored
  nrinibool_t synthetics_enabled;        // newrelic.synthetics.enabled

  nrinibool_t
      instance_reporting_enabled;  // newrelic.datastore_tracer.instance_reporting.enabled
  nrinibool_t
      database_name_reporting_enabled;  // newrelic.datastore_tracer.database_name_reporting.enabled

  /*
   * Cloud relationship settings
   */
  nrinistr_t aws_account_id;  // newrelic.cloud.aws.account_id

  /*
   * Deprecated settings that control request parameter capture.
   */
  nrinibool_t capture_params;  // DEPRECATED newrelic.capture_params
  nrinistr_t ignored_params;   // DEPRECATED newrelic.ignored_params

  nrinibool_t
      tt_enabled;  // newrelic.transaction_tracer.enabled - paired with RPM
  nrinibool_t ep_enabled;  // newrelic.transaction_tracer.explain_enabled
  nriniuint_t tt_detail;   // newrelic.transaction_tracer.detail
  nriniuint_t
      tt_max_segments_web;  // newrelic.transaction_tracer.max_segments_web
  nriniuint_t
      tt_max_segments_cli;   // newrelic.transaction_tracer.max_segments_cli
  nrinibool_t tt_slowsql;    // newrelic.transaction_tracer.slow_sql
  nrinitime_t tt_threshold;  // newrelic.transaction_tracer.threshold
  nrinitime_t ep_threshold;  // newrelic.transaction_tracer.explain_threshold
  nrinitime_t
      ss_threshold;  // newrelic.transaction_tracer.stack_trace_threshold
  nrinibool_t
      cross_process_enabled;  // DEPRECATED
                              // newrelic.cross_application_tracer.enabled

  nriniuint_t max_nesting_level;  // newrelic.special.max_nesting_level (named
                                  // after like-used variable in xdebug)

  nrinistr_t labels;                     // newrelic.labels
  nrinistr_t process_host_display_name;  // newrelic.process_host.display_name
  nrinistr_t file_name_list;             // newrelic.webtransaction.name.files
  nrinibool_t
      tt_inputquery;         // newrelic.transaction_tracer.gather_input_queries
  nriniuint_t tt_recordsql;  // newrelic.transaction_tracer.record_sql
  nrinibool_t fibers_disabled;         // newrelic.fibers.disabled
  nrinifw_t force_framework;           // newrelic.framework
#ifdef ZTS
  nriniuint_t frankenphp_worker_mode;  // newrelic.frankenphp.worker_mode
#endif
  nrinibool_t guzzle_enabled;          // newrelic.guzzle.enabled
  nrinistr_t security_policies_token;  // newrelic.security_policies_token
  nrinibool_t
      allow_raw_exception_messages;  // newrelic.allow_raw_exception_messages
  nrinibool_t custom_parameters_enabled;  // newrelic.custom_parameters_enabled
  nrinibool_t
      distributed_tracing_enabled;  // newrelic.distributed_tracing_enabled
  nrinibool_t
      distributed_tracing_exclude_newrelic_header;  // newrelic.distributed_tracing_exclude_newrelic_header
  nrinibool_t
      distributed_tracing_pad_trace_id;  // newrelic.distributed_tracing.pad_trace_id
  nrinibool_t span_events_enabled;       // newrelic.span_events_enabled
  nriniuint_t
      span_events_max_samples_stored;  // newrelic.span_events.max_samples_stored
  nrinistr_t
      dt_remote_parent_sampled;  // newrelic.distributed_tracing.sampler.remote_parent_sampled
  nrinistr_t
      dt_remote_parent_not_sampled;  // newrelic.distributed_tracing.sampler.remote_parent_not_sampled
  nrinistr_t
      trace_observer_host;  // newrelic.infinite_tracing.trace_observer.host
  nriniuint_t
      trace_observer_port;  // newrelic.infinite_tracing.trace_observer.port
  nriniuint_t
      span_queue_size;  // newrelic.infinite_tracing.span_events.queue_size
  nriniuint_t
      agent_span_queue_size;  // newrelic.infinite_tracing.span_events.agent_queue.size
  nrinitime_t
      agent_span_queue_timeout;  // newrelic.infinite_tracing.span_events.agent_queue.timeout

  /*
   * configuration options for handling application logging
   */
  nrinibool_t logging_enabled;  // newrelic.application_logging.enabled
  nrinibool_t
      log_decorating_enabled;  // newrelic.application_logging.local_decorating.enabled
  nrinibool_t
      log_forwarding_enabled;  // newrelic.application_logging.forwarding.enabled
  nriniuint_t
      log_events_max_samples_stored;  // newrelic.application_logging.forwarding.max_samples_stored
  nrinibool_t
      log_metrics_enabled;  // newrelic.application_logging.metrics.enabled

  nriniuint_t
      log_forwarding_log_level;  // newrelic.application_logging.forwarding.log_level
  nrinibool_t
      log_forwarding_labels_enabled;  // newrelic.application_logging.forwarding.labels.enabled
  nrinistr_t
      log_forwarding_labels_exclude;  // newrelic.application_logging.forwarding.labels.exclude

  /*
   * Configuration option to toggle code level metrics collection.
   */
  nrinibool_t
      code_level_metrics_enabled;  // newrelic.code_level_metrics.enabled

  /*
   * Configuration option to enable or disable package detection for
   * vulnerability management
   */
  nrinibool_t
      vulnerability_management_package_detection_enabled;  // newrelic.vulnerability_management.package_detection.enabled
  nrinibool_t
      vulnerability_management_composer_api_enabled;  // newrelic.vulnerability_management.composer_api.enabled

  /*
   * Configuration options for recording Messaging APIs
   */
  nrinibool_t
      message_tracer_segment_parameters_enabled;  // newrelic.segment_tracer.segment_parameters.enabled
} ini_t;

typedef struct _shared_globals_t {
  /*
   * Pointer to the current context string.
   * If NULL, execution is occuring in the main PHP Process.
   * Otherwise it will point to the fiber context string.
   */
  const char* current_php_context;

  /* Contains the fiber address as a string to use as the async_context.*/
  char fiber_context_string[32];

  /*
   * Contains the parent segment of a fiber only when starting a fiber within a
   * fiber. For all other cases will be null which indicates that the main PHP
   * process is the parent.
   */
  nr_segment_t* fiber_parent_segment;

  /*
   * True from the switch that starts a new fiber until the first call in it.
   * With transaction_tracer.detail = 0, that call is the entry call of the
   * fiber, which gets a segment although it has no wraprec. Set only when
   * the transaction is recording and the function of the fiber is a user
   * function, the calls for which nr_php_instrument_func_begin runs, so that
   * the first call clears it. See nr_php_instrument_func_begin.
   */
  bool fiber_entry_pending;

  nrframework_t
      current_framework;   // Current request framework (forced or detected)
  // Set when the agent starts instrumenting the Laravel application, and
  // cleared again if a container lookup threw. Lasts for the request, or for
  // the worker run.
  bool laravel_app_instrumented;
  bool wordpress_plugins;  // set based on
                           // newrelic.framework.wordpress.hooks.options
  bool wordpress_core;     // set based on
                           // newrelic.framework.wordpress.hooks.options
  nr_matcher_t* wordpress_plugin_matcher;  // Matcher for plugin filenames
  nr_matcher_t* wordpress_theme_matcher;   // Matcher for theme filenames
  nr_matcher_t* wordpress_core_matcher;    // Matcher for plugin filenames
  nr_hashmap_t* wordpress_file_metadata;  // Metadata for plugin and theme names
                                          // given a filename
  nr_hashmap_t* wordpress_clean_tag_cache;  // Cached clean tags
  nrtime_t start_sample;                    // Time of starting rusage query
  struct timeval start_user_time;  // User rusage at transaction's start
  struct timeval start_sys_time;   // System rusage at transaction's start
  int wtfuncs_where;   // Where was newrelic.webtransaction.name.functions set?
  int wtfiles_where;   // Where was newrelic.webtransaction.name.files set?
  int ttcustom_where;  // Where was newrelic.transaction_tracer.custom set?
  nr_php_extensions_t* extensions;  // Instrumented extensions

  /*
   * Save a valid pointer to the sapi_headers_struct for the current response.
   * This field is NULL until the agent detects that the runtime layout
   * sapi_globals_struct differs from compile time.
   */
  sapi_headers_struct* sapi_headers;

  /* decoding of newrelic.distributed_tracing.sampler.remote_parent_sampled and
   * newrelic.distributed_tracing.sampler.remote_parent_not_sampled.
   */
  nr_upstream_parent_sampling_control_t dt_sampler_parent_sampled;
  nr_upstream_parent_sampling_control_t dt_sampler_parent_not_sampled;
  zend_bool tt_threshold_is_apdex_f;  // True if threshold is apdex_f
  nrapp_t* app;  // The application used in the last attempt to initialize a
                 // transaction

  /*
   * List of callback functions used to filter which exceptions caught
   * by the agent's last chance exception handler should recorded as
   * traced errors.
   */
  zend_llist exception_filters;

  nrcallbackfn_t error_group_user_callback;  // The user defined callback for
                                             // error group naming

  nrphpcufafn_t
      cufa_callback;  // The current call_user_func_array callback, if any

  /*
   * The datastore instance of each pgsql connection object (PHP 8.1+), kept
   * for as long as the object lives. It is shared by all Fibers: the pgsql
   * default link is, too.
   */
  nr_php_objtable_t* pgsql_instances;

  /*
   * The SQL of each prepared statement of each pgsql connection object
   * (PHP 8.1+), by statement name, kept for as long as the connection object
   * lives. A statement can be prepared in one transaction and executed in a
   * later one. Unlike pgsql_instances, a connect keeps an existing entry; it
   * marks the connection as the last one, which a call with no connection
   * uses.
   */
  nr_php_objtable_t* pgsql_statements;

  /*
   * The statements (PHP 8.1+) of a call with no connection when no connection
   * was marked as the last one: the connect happened while the agent was not
   * recording. It is dropped when a connect marks a connection as the last
   * one and when the default link is closed. The type is nr_php_pgsql_
   * statements_t, which php_pgsql.c defines.
   */
  void* pgsql_default_statements;

  /*
   * The datastore instance of each Predis node connection object (PHP 8.0+),
   * kept for as long as the object lives.
   */
  nr_php_objtable_t* predis_instances;

  /*
   * The scalar constructor options of each PDO connection, kept for as long as
   * the PDO object lives (before PHP 8.0 until the next connection that has
   * the same handle). The explain connection needs them in a later
   * transaction.
   */
  nr_php_objtable_t* pdo_options;

  /*
   * The SQL of each oci8 statement, by resource id. A statement resource can
   * be used in a later transaction than the one that parsed it. Entries of
   * statements that were freed are dropped when a new statement is parsed.
   */
  nr_hashmap_t* oci_statements;

#if ZEND_MODULE_API_NO >= ZEND_8_0_X_API_NO
  /*
   * The SQL of each mysqli statement object (PHP 8.0+), kept for as long as
   * the object lives. A statement prepared in one transaction can be executed
   * in a later one, for example when it is prepared at FrankenPHP worker
   * start.
   */
  nr_php_objtable_t* mysqli_statement_sql;

  /*
   * PHP 8.0 and later: the metadata of every mysqli link, for the life of the
   * request. The explain connection needs it in a later transaction. An entry
   * is removed when its link is freed: mysqli_link_handles holds one value per
   * link whose destructor removes the entry. Before 8.0 the metadata is kept
   * per transaction (see txn_globals).
   */
  nr_mysqli_metadata_t* mysqli_links;
  nr_php_objtable_t* mysqli_link_handles;
#endif

#if ZEND_MODULE_API_NO < ZEND_7_4_X_API_NO
  /*
   * pid and user_function_wrappers are used to store user function wrappers.
   * Storing this on a request level (as opposed to storing it on transaction
   * level) is more robust when using multiple transactions in one request.
   */
  uint64_t pid;
  nr_vector_t* user_function_wrappers;
#endif
#if ZEND_MODULE_API_NO >= ZEND_8_0_X_API_NO
  /*
  * transient wrappers are stored at request level for thread safety
  */
  struct _nruserfn_t* transient_wraprecs; /* a singly linked list */

#ifdef ZTS
  /*
  * User instrumentation wraprec hashmaps stored at request level for ZTS
  * thread safety. For non-ZTS, these are file-scoped statics in
  * php_user_instrument_wraprec_hashmap.c (persisting from MINIT to MSHUTDOWN).
  */
  struct _nr_func_hashmap* global_funcs_ht; /* hashmap for global functions */
  struct _nr_scope_hashmap* scope_ht;       /* hashmap for scoped methods */
#endif /* ZTS */
#endif
} shared_globals_t;

typedef struct _ctx_globals_t {
  char* doctrine_dql;  // The current Doctrine DQL. Only non-NULL while a
                       // Doctrine object is on the stack.
  size_t drupal_http_request_depth;  // The current depth of
                                     // drupal_http_request() calls
  int php_cur_stack_depth;  // Total current depth of PHP stack, measured in PHP
                            // call frames
  /*
   * We instrument database connection constructors and store the instance
   * information in a hash keyed by a string containing the connection resource
   * id.

   * Some database extensions allow commands without explicit connections and
   * use the last known connection. <database>_last_conn tracks the hashmap key
   * for the last opened connection. Its presence can be used to determine
   * whether the last connection was valid.
   */
  char* mysql_last_conn;
  char* pgsql_last_conn;
  nr_hashmap_t* datastore_connections;

  /*
   * Request parameters are now controlled by attribute configuration.
   * However, for backwards compatibility, the capture of request parameters
   * can still be controlled by:
   *
   *   * API function newrelic_enable_params
   *   * API function newrelic_capture_params
   *   * INI setting newrelic.capture_params
   *
   * This value tracks those mechanisms.
   */
  int deprecated_capture_request_parameters;

  bool check_cufa;  // Whether we need to check cufa because we are
                    // instrumenting hooks, or whether we can skip cufa

  /*
   * The start time of each Predis command that has been written, kept for as
   * long as the command object lives (PHP 8.0 and later) so that a later
   * command object that gets the freed object's handle cannot find it. Before
   * PHP 8.0 the entries are keyed by handle. The time is an absolute time.
   * Copied by pointer into the context of each Fiber, as the map it replaces
   * was: a command written in one Fiber can be read in another.
   */
  nr_php_objtable_t* predis_command_starts;

  nr_segment_t* context_root;  // Pointer to the root segment of a fiber

  /*
   * The entry call of this fiber, for which func_begin started a segment, and
   * the start time of the transaction in which it was started. Used with
   * transaction_tracer.detail = 0, where a function without a wraprec gets no
   * segment, so that the work in a fiber nests below the function that started
   * it. func_end ends the segment when it sees this call again in the same
   * transaction: the transaction may have been restarted during the call. The
   * pointer is only compared, never dereferenced.
   */
  const zend_execute_data* fiber_entry_frame;
  nrtime_t fiber_entry_txn_start;

#if ZEND_MODULE_API_NO >= ZEND_8_0_X_API_NO
  /* Without OAPI, we are able to utilize the call stack to keep track
   * of the previous hooks. With OAPI, we can no longer do this so
   * we track the stack manually */
  nr_stack_t drupal_invoke_all_hooks;   // stack of Drupal hooks
  nr_stack_t drupal_invoke_all_states;  // stack of bools indicating whether the
                                        // current hook needs to be released

  nr_segment_t* drupal_http_request_segment;
  /* Without OAPI, we are able to utilize the call stack to keep track
   * of the previous tags. With OAPI, we can no longer do this so
   * we track the stack manually */
  nr_stack_t wordpress_tags;
  nr_stack_t wordpress_tag_states;  // stack of bools indicating whether the
                                    // current tag needs to be released

  /* Without OAPI, we are able to utilize the call
   * stack to keep track of the current predis_ctx.
   * WIth OAPI, we must track this manually
   */
  nr_stack_t predis_ctxs;
#else
  char* drupal_invoke_all_hook;       // The current Drupal hook
  size_t drupal_invoke_all_hook_len;  // The length of the current Drupal hook
  char* wordpress_tag;                // The current WordPress tag
  char* predis_ctx;  // The current Predis pipeline context name, if any

#endif  // OAPI
} ctx_globals_t;

/*
 * The globals below all refer to a transaction. Those globals contain
 * information related to the active transaction and, contrary to the
 * globals above, have to be reset for each transaction started during a
 * request.
 */
typedef struct _txn_globals_t {
  int execute_count;  // How many times nr_php_execute_enabled was called
  int generating_explain_plan;  // Are we currently working on an explain plan?
  nr_hashmap_t* guzzle_objs;    // Guzzle request object storage: requests that
                                // are currently in progress are stored here
  nr_mysqli_metadata_t* mysqli_links;  // MySQLi link metadata storage
  nr_hashmap_t* mysqli_queries;        // MySQLi query metadata storage
  int curl_ignore_setopt;  // Non-zero to disable curl_setopt instrumentation
  nr_hashmap_t* curl_metadata;        // curl metadata storage
  nr_hashmap_t* curl_multi_metadata;  // curl multi metadata storage
  nr_hashmap_t* prepared_statements;  // Prepared statement storage
} txn_globals_t;

typedef struct _fiber_globals_t {
  ctx_globals_t* ctx_globals;
} fiber_globals_t;

/*
 * Globals
 */
ZEND_BEGIN_MODULE_GLOBALS(newrelic)
ini_t ini;  // INI settings

shared_globals_t shared;  // Shared globals that are not context-dependent

ctx_globals_t ctx;  // Context-specific globals

nrtxn_t* txn;  // The all-important transaction pointer

txn_globals_t txn_globals;  // Transaction Globals

nr_hashmap_t*
    fiber_globals_map;  // Hashmap containing all tracked fiber global contexts

fiber_globals_t* fiber_globals;  // Pointer to the current fiber global context,
                                 // or NULL if main

ZEND_END_MODULE_GLOBALS(newrelic)

/*
 * Zend uses newrelic_globals as the auto-generated name for the per-request
 * globals and then uses the same name to pass the per-request globals
 * as a parameter to the GINIT and GSHUTDOWN functions.
 */

#if defined(__GNUC__)
#pragma GCC diagnostic push
#pragma GCC diagnostic ignored "-Wshadow"
#endif

ZEND_EXTERN_MODULE_GLOBALS(newrelic)

extern PHP_GINIT_FUNCTION(newrelic);
extern PHP_GSHUTDOWN_FUNCTION(newrelic);

#if defined(__GNUC__)
#pragma GCC diagnostic pop
#endif

#if defined(ZTS)
#define NRPRG(X) TSRMG(newrelic_globals_id, zend_newrelic_globals*, X)
#else
#define NRPRG(X) (newrelic_globals.X)
#endif

#define NRINI(Y) (NRPRG(ini).Y.value)
#define NRPRG_SHARED(Y) (NRPRG(shared).Y)
#define NRTXN(Y) (NRPRG(txn)->Y)
#define NRTXNGLOBAL(Y) (NRPRG(txn_globals).Y)

#if ZEND_MODULE_API_NO >= ZEND_8_1_X_API_NO
#define NRPRG_CTX(Y)                                                 \
  ((NULL != NRPRG(fiber_globals) ? NRPRG(fiber_globals)->ctx_globals \
                                 : &NRPRG(ctx))                      \
       ->Y)
#else
#define NRPRG_CTX(Y) (NRPRG(ctx).Y)
#endif

static inline int nr_php_recording(TSRMLS_D) {
  if (nrlikely((0 != NRPRG(txn)) && (0 != NRPRG(txn)->status.recording))) {
    return 1;
  } else {
    return 0;
  }
}

static inline bool is_error_callback_set() {
  return NRPRG_SHARED(error_group_user_callback).is_set;
}

/*
 * Purpose : Print out the transaction. Call this function from the debugger.
 *
 * Params  : 1. The file handle to use.  0 defaults to stdout.
 */
extern void nr_print_txn(FILE* fp);

/*
 * Purpose : Print out global variables. Call this function from the debugger.
 *
 * Params  : 1. The file handle to use.  0 defaults to stdout.
 */
void nr_print_globals(FILE* fp);

/*
 * Purpose : Consults configuration settings and file system markers to decide
 *           if the agent should start the dameon.
 *           See the documentation in:
 *           https://docs.newrelic.com/docs/agents/php-agent/installation/starting-php-daemon
 *           https://docs.newrelic.com/docs/agents/php-agent/configuration/php-agent-configuration
 *
 * Returns : a nr_daemon_startup_mode_t describing the daemon startup mode.
 *
 * Note    : This function only returns valid values after the newrelic PHP
 *           module is initialized.
 */
nr_daemon_startup_mode_t nr_php_get_daemon_startup_mode(void);

#endif /* PHP_NEWRELIC_HDR */
