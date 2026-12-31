/*
 * Copyright 2020 New Relic Corporation. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * This file contains PHP specific callbacks and functions for transactions.
 */
#include "php_agent.h"
#include "php_api_distributed_trace.h"
#include "php_autorum.h"
#include "php_execute.h"
#include "php_frankenphp.h"
#include "php_frankenphp_gate.h"
#include "php_globals.h"
#include "php_hash.h"
#include "php_header.h"
#include "php_output.h"
#include "php_samplers.h"
#include "php_user_instrument.h"
#include "php_stacked_segment.h"
#include "php_txn.h"
#include "php_txn_private.h"
#include "nr_agent.h"
#include "nr_commands.h"
#include "nr_header.h"
#include "nr_php_packages.h"
#include "nr_rum.h"
#include "nr_segment_children.h"
#include "nr_txn.h"
#include "nr_version.h"
#include "fw_support.h"
#include "util_labels.h"
#include "util_logging.h"
#include "util_memory.h"
#include "util_metrics.h"
#include "util_number_converter.h"
#include "util_sleep.h"
#include "util_strings.h"
#include "zend_ini.h"

static void nr_php_collect_x_request_start(TSRMLS_D) {
  char* x_request_start;

  /*
   * If an incoming X-Request-Start request header is present, it will be
   * available within $_SERVER as HTTP_X_REQUEST_START.  However, if the
   * customer uses NGINX's fastcgi_param to set X-Request-Start, then
   * X-Request-Start will be available within $_SERVER.  Therefore we check
   * both.
   */
  x_request_start = nr_php_get_server_global("HTTP_X_REQUEST_START" TSRMLS_CC);
  if (0 == x_request_start) {
    x_request_start = nr_php_get_server_global("X-Request-Start" TSRMLS_CC);
  }

  nr_txn_set_queue_start(NRPRG(txn), x_request_start);
  nr_free(x_request_start);
}

static void nr_php_set_initial_path(nrtxn_t* txn TSRMLS_DC) {
  const zval* docroot = NULL;
  const zval* uri = NULL;
  const char* suri = NULL;
  int remove_document_root = 0;
  const zval* server;
  const char* whence = NULL;

  if (NULL == txn) {
    return;
  }

  server = &PG(http_globals)[TRACK_VARS_SERVER];

  if (nr_php_is_zval_valid_array(server)) {
    if ((NR_PHP_PROCESS_GLOBALS(special_flags).enable_path_translated)
        && (NULL
            != (uri = nr_php_zend_hash_find(Z_ARRVAL_P(server),
                                            "PATH_TRANSLATED")))) {
      whence = "WT_IS_FILENAME & PATH_TRANSLATED";
      remove_document_root = 1;
      /* uri has a zval with the translated path */
    } else if (NULL
               != (uri = nr_php_zend_hash_find(Z_ARRVAL_P(server),
                                               "SCRIPT_FILENAME"))) {
      whence = "WT_IS_FILENAME & SCRIPT_FILENAME";
      remove_document_root = 1;
      /* uri has a zval with the name of the script */
    } else if (NULL
               != (uri = nr_php_zend_hash_find(Z_ARRVAL_P(server),
                                               "SCRIPT_NAME"))) {
      whence = "WT_IS_FILENAME & SCRIPT_NAME";
      /* uri has a zval with the name of the script */
    } else if (CG(active_op_array)) {
      whence = "WT_IS_FILENAME & op_array";
      suri = nr_php_op_array_file_name(CG(active_op_array));
      /* suri has a char* to the name of the script */
    }

    if ((NULL == uri) && (NULL == suri)) {
      const zval* argv;

      /*
       * couldn't find $_SERVER["SCRIPT_NAME"] or $_SERVER["SCRIPT_FILENAME"]
       * or $_SERVER["PATH_TRANSLATED"] so try php's $_SERVER['argv'][0]
       */
      argv = nr_php_zend_hash_find(Z_ARRVAL_P(server), "argv");
      if (nr_php_is_zval_valid_array(argv)) {
        zval* filename = nr_php_zend_hash_index_find(Z_ARRVAL_P(argv), 0);

        if (nr_php_is_zval_valid_string(filename)) {
          whence = "argv[0]";

          if (NULL
              == nr_php_zend_hash_find(Z_ARRVAL_P(server), "REQUEST_METHOD")) {
            nr_txn_set_as_background_job(txn, "argv and no REQUEST_METHOD");
          }
        }
      }
    }

    if (remove_document_root) {
      docroot = nr_php_zend_hash_find(Z_ARRVAL_P(server), "DOCUMENT_ROOT");

      if (!nr_php_is_zval_valid_string(docroot)) {
        docroot = NULL;
      }
    }
  }

  if (uri || suri) {
    nr_string_len_t len;
    char* s;
    char* q;

    if (uri) {
      len = Z_STRLEN_P(uri);
      s = nr_strndup(Z_STRVAL_P(uri), len);
    } else {
      s = nr_strdup(suri);
      len = nr_strlen(s);
    }

    q = nr_strchr(s, '?');
    if (0 != q) {
      *q = 0; /* remove the tailing query string, e.g., ?foo=34 */
    }

    if (NRINI(remove_trailing_path)) { /* remove the tailing /xyz/zy from
                                          foo/bar.php/xyz/zy */
      q = nr_strstr(s, ".php");
      if (0 != q) {
        q[4] = 0;
      }
    }

    if (remove_document_root && docroot) {
      if (0 == nr_strncmp(s, Z_STRVAL_P(docroot), Z_STRLEN_P(docroot))) {
        char* s2
            = nr_strndup(s + Z_STRLEN_P(docroot), len - Z_STRLEN_P(docroot));

        nr_free(s);
        s = s2;
      }
    }
    nr_txn_set_path(whence, txn, s, NR_PATH_TYPE_URI, NR_NOT_OK_TO_OVERWRITE);
    nr_free(s);
  } else {
    /* couldn't find _SERVER[REQUEST_URI] or argv[0] thus we'll have no path
     * information */
    nr_txn_set_path("default initial path", txn, "<unknown>",
                    NR_PATH_TYPE_UNKNOWN, NR_NOT_OK_TO_OVERWRITE);
  }
}

static int nr_php_capture_request_parameter(zval* element,
                                            nrtxn_t* txn,
                                            zend_hash_key* key TSRMLS_DC) {
#define NR_MAX_STRLEN 512
  char keystr[NR_MAX_STRLEN];
  char datastr[NR_MAX_STRLEN];

  keystr[0] = '\0';
  datastr[0] = '\0';

  if (nr_php_zend_hash_key_is_string(key)) {
    nr_string_len_t keylen = nr_php_zend_hash_key_string_len(key);

    nr_strxcpy(keystr, nr_php_zend_hash_key_string_value(key),
               keylen < NR_MAX_STRLEN ? keylen : NR_MAX_STRLEN - 1);
  } else {
    snprintf(keystr, sizeof(keystr), NR_ULONG_FMT,
             nr_php_zend_hash_key_integer(key));
  }

  nr_php_zval_unwrap(element);

  switch (Z_TYPE_P(element)) {
    case IS_NULL:
      nr_strcpy(datastr, "(null)");
      break;

    case IS_LONG:
      snprintf(datastr, sizeof(datastr), "%ld", (long)Z_LVAL_P(element));
      break;

    case IS_DOUBLE:
      nr_double_to_str(datastr, sizeof(datastr), Z_DVAL_P(element));
      break;

    case IS_TRUE:
      nr_strcpy(datastr, "true");
      break;

    case IS_FALSE:
      nr_strcpy(datastr, "false");
      break;

    case IS_STRING: {
      nr_string_len_t len;

      if (NULL == Z_STR_P(element)) {
        nr_strcpy(datastr, "[invalid string]");
        break;
      }

      len = Z_STRLEN_P(element) < NR_MAX_STRLEN ? Z_STRLEN_P(element)
                                                : NR_MAX_STRLEN - 1;

      nr_strxcpy(datastr, Z_STRVAL_P(element), len);
    } break;

    case IS_ARRAY:
      nr_strcpy(datastr, "[array]");
      break;

    case IS_OBJECT:
      nr_strcpy(datastr, "[object]");
      break;

    case IS_RESOURCE:
      nr_strcpy(datastr, "[resource]");
      break;

#if ZEND_MODULE_API_NO < ZEND_7_3_X_API_NO
    case IS_CONSTANT:
      nr_strcpy(datastr, "[constant]");
      break;
#endif /* PHP < 7.3 */

      /*
       * PHP 5.6.0 beta 2 replaced IS_CONSTANT_ARRAY and IS_CONSTANT_INDEX with
       * IS_CONSTANT_AST. For the purposes of this function, it can be
       * considered the same thing.
       */
    case IS_CONSTANT_AST:
      nr_strcpy(datastr, "[constants]");
      break;

    default:
      nr_strcpy(datastr, "[?]");
      break;
  }

  nr_txn_add_request_parameter(
      txn, keystr, datastr, NRPRG_CTX(deprecated_capture_request_parameters));

  return ZEND_HASH_APPLY_KEEP;
}

static void nr_php_capture_request_parameters(nrtxn_t* txn TSRMLS_DC) {
  zval* data = 0;

  if (0 == txn) {
    return;
  }

  data = nr_php_zend_hash_find(&EG(symbol_table), "_REQUEST");
  if (!nr_php_is_zval_valid_array(data)) {
    return;
  }

  nr_php_zend_hash_zval_apply(
      Z_ARRVAL_P(data), (nr_php_zval_apply_t)nr_php_capture_request_parameter,
      txn TSRMLS_CC);
}

static void nr_php_attribute_helper(nrtxn_t* txn,
                                    const char* name,
                                    const nr_txn_attribute_t* attribute
                                        TSRMLS_DC) {
  char* value = nr_php_get_server_global(name TSRMLS_CC);

  nr_txn_set_string_attribute(txn, attribute, value);
  nr_free(value);
}

static void nr_php_gather_global_params(nrtxn_t* txn TSRMLS_DC) {
  char* request_referer;
  char* content_length;

  if (0 == txn) {
    return;
  }
  request_referer = nr_php_get_server_global("HTTP_REFERER" TSRMLS_CC);
  content_length = nr_php_get_server_global("CONTENT_LENGTH" TSRMLS_CC);

  nr_txn_set_request_referer(txn, request_referer);
  nr_txn_set_request_content_length(txn, content_length);

  nr_php_attribute_helper(txn, "HTTP_ACCEPT",
                          nr_txn_request_accept_header TSRMLS_CC);
  nr_php_attribute_helper(txn, "CONTENT_TYPE",
                          nr_txn_request_content_type TSRMLS_CC);
  nr_php_attribute_helper(txn, "HTTP_HOST", nr_txn_request_host TSRMLS_CC);
  nr_php_attribute_helper(txn, "REQUEST_METHOD",
                          nr_txn_request_method TSRMLS_CC);
  nr_php_attribute_helper(txn, "HTTP_USER_AGENT",
                          nr_txn_request_user_agent_deprecated TSRMLS_CC);
  nr_php_attribute_helper(txn, "HTTP_USER_AGENT",
                          nr_txn_request_user_agent TSRMLS_CC);
  nr_php_attribute_helper(txn, "SERVER_NAME", nr_txn_server_name TSRMLS_CC);

  nr_free(request_referer);
  nr_free(content_length);
}

static void nr_php_modify_attribute_destinations(nr_attribute_config_t* config,
                                                 const char* prefix,
                                                 const char* str,
                                                 uint32_t include,
                                                 uint32_t exclude) {
  int i;
  nrobj_t* rs;
  int ns = 0;

  if ((0 == str) || (0 == str[0])) {
    return;
  }

  rs = nr_strsplit(str, ",", 0);
  ns = nro_getsize(rs);

  if (rs && (ns > 0)) {
    for (i = 0; i < ns; i++) {
      char* match;
      const char* s = nro_get_array_string(rs, i + 1, NULL);

      match = nr_formatf("%s%s", NRBLANKSTR(prefix), NRBLANKSTR(s));
      nr_attribute_config_modify_destinations(config, match, include, exclude);
      nr_free(match);
    }
  }

  nro_delete(rs);
}

/*
 * Purpose : Determine whether an attribute destination should be disabled.
 *
 * Returns : The destination if it should be disabled, and 0 otherwise.
 */
static uint32_t nr_php_attribute_disable_destination_helper(
    const char* new_setting_name,
    int new_setting_value,
    int old_setting_value,
    uint32_t destination) {
  if (nr_php_ini_setting_is_set_by_user(new_setting_name)) {
    /*
     * If the new setting has been explictly set by the user, then use its
     * value.
     */
    if (0 == new_setting_value) {
      return destination;
    } else {
      return 0;
    }
  }

  /*
   * If the new setting has not been explicitly set by the user, then use
   * the replaced setting's value.  Note that this works since the new setting
   * and the replaced setting have the same default value.
   */
  if (0 == old_setting_value) {
    return destination;
  } else {
    return 0;
  }
}

/*
 * Purpose : Translate the PHP ini settings into axiom's attribute configuration
 *           format.  This is messy because of the many old deprecated ini
 *           settings that still need to be supported.
 */
static nr_attribute_config_t* nr_php_create_attribute_config(TSRMLS_D) {
  nr_attribute_config_t* config;
  uint32_t disabled_destinations = 0;

  config = nr_attribute_config_create();

  /*
   * Handle the disabled destinations.
   */
  disabled_destinations |= nr_php_attribute_disable_destination_helper(
      "newrelic.transaction_tracer.attributes.enabled",
      NRINI(transaction_tracer_attributes.enabled),
      NRINI(transaction_tracer_capture_attributes),
      NR_ATTRIBUTE_DESTINATION_TXN_TRACE);

  disabled_destinations |= nr_php_attribute_disable_destination_helper(
      "newrelic.error_collector.attributes.enabled",
      NRINI(error_collector_attributes.enabled),
      NRINI(error_collector_capture_attributes),
      NR_ATTRIBUTE_DESTINATION_ERROR);

  disabled_destinations |= nr_php_attribute_disable_destination_helper(
      "newrelic.transaction_events.attributes.enabled",
      NRINI(transaction_events_attributes.enabled),
      NRINI(analytics_events_capture_attributes),
      NR_ATTRIBUTE_DESTINATION_TXN_EVENT);

  disabled_destinations |= nr_php_attribute_disable_destination_helper(
      "newrelic.span_events.attributes.enabled",
      NRINI(span_events_attributes.enabled),
      NRINI(span_events_attributes.enabled), NR_ATTRIBUTE_DESTINATION_SPAN);

  disabled_destinations |= nr_php_attribute_disable_destination_helper(
      "newrelic.browser_monitoring.attributes.enabled",
      NRINI(browser_monitoring_attributes.enabled),
      NRINI(browser_monitoring_capture_attributes),
      NR_ATTRIBUTE_DESTINATION_BROWSER);

  disabled_destinations |= nr_php_attribute_disable_destination_helper(
      "newrelic.application_logging.forwarding.context_data.enabled",
      NRINI(log_context_data_attributes.enabled), 0,
      NR_ATTRIBUTE_DESTINATION_LOG);

  if (0 == NRINI(attributes.enabled)) {
    disabled_destinations |= NR_ATTRIBUTE_DESTINATION_ALL;
  }

  nr_attribute_config_disable_destinations(config, disabled_destinations);

  /*
   * Handle the destination modifiers.
   */
  nr_php_modify_attribute_destinations(
      config, 0, NRINI(transaction_tracer_attributes.include),
      NR_ATTRIBUTE_DESTINATION_TXN_TRACE, 0);
  nr_php_modify_attribute_destinations(
      config, 0, NRINI(transaction_tracer_attributes.exclude), 0,
      NR_ATTRIBUTE_DESTINATION_TXN_TRACE);

  nr_php_modify_attribute_destinations(
      config, 0, NRINI(error_collector_attributes.include),
      NR_ATTRIBUTE_DESTINATION_ERROR, 0);
  nr_php_modify_attribute_destinations(
      config, 0, NRINI(error_collector_attributes.exclude), 0,
      NR_ATTRIBUTE_DESTINATION_ERROR);

  nr_php_modify_attribute_destinations(
      config, 0, NRINI(transaction_events_attributes.include),
      NR_ATTRIBUTE_DESTINATION_TXN_EVENT, 0);
  nr_php_modify_attribute_destinations(
      config, 0, NRINI(transaction_events_attributes.exclude), 0,
      NR_ATTRIBUTE_DESTINATION_TXN_EVENT);

  nr_php_modify_attribute_destinations(config, 0,
                                       NRINI(span_events_attributes.include),
                                       NR_ATTRIBUTE_DESTINATION_SPAN, 0);
  nr_php_modify_attribute_destinations(config, 0,
                                       NRINI(span_events_attributes.exclude), 0,
                                       NR_ATTRIBUTE_DESTINATION_SPAN);

  nr_php_modify_attribute_destinations(
      config, 0, NRINI(browser_monitoring_attributes.include),
      NR_ATTRIBUTE_DESTINATION_BROWSER, 0);
  nr_php_modify_attribute_destinations(
      config, 0, NRINI(browser_monitoring_attributes.exclude), 0,
      NR_ATTRIBUTE_DESTINATION_BROWSER);

  nr_php_modify_attribute_destinations(
      config, 0, NRINI(log_context_data_attributes.include),
      NR_ATTRIBUTE_DESTINATION_LOG, 0);
  nr_php_modify_attribute_destinations(
      config, 0, NRINI(log_context_data_attributes.exclude), 0,
      NR_ATTRIBUTE_DESTINATION_LOG);

  nr_php_modify_attribute_destinations(config, 0, NRINI(attributes.include),
                                       NR_ATTRIBUTE_DESTINATION_ALL, 0);
  nr_php_modify_attribute_destinations(config, 0, NRINI(attributes.exclude), 0,
                                       NR_ATTRIBUTE_DESTINATION_ALL);

  /*
   * Handle deprecated ignored request parameters.
   */
  nr_php_modify_attribute_destinations(
      config, NR_TXN_REQUEST_PARAMETER_ATTRIBUTE_PREFIX, NRINI(ignored_params),
      0, NR_ATTRIBUTE_DESTINATION_ALL);

  /*
   * The deprecated capture_params is handled when request parameters are
   * captured.
   */

  return config;
}

static nrobj_t* nr_php_txn_get_labels() {
  /*
   * By appending the environment variables to the end of the ini string, we
   * ensure the environmental variables take precedence when it is entered into
   * the label hash.  Additionally, with the environmental and ini values
   * combined, we are able to take advantage of all the previous label
   * structures, tests, and string validation.
   */
  return nr_labels_parse(NR_PHP_PROCESS_GLOBALS(env_labels));
}

static nr_status_t nr_php_txn_collect_label_keys_iter(const char* key,
                                                      const nrobj_t* value,
                                                      void* ptr) {
  nrobj_t* user_data = (nrobj_t*)ptr;

  (void)value;

  if (NULL == key || NULL == user_data) {
    return NR_FAILURE;
  }

  nro_set_array_string(user_data, 0, key);

  return NR_SUCCESS;
}

/*
 * Purpose : Filter the labels hash to exclude any labels that are in the
 *           newrelic.application_logging.forwarding.labels.exclude list.
 *
 * Params  : 1. The labels hash to filter.
 *
 * Returns : A new hash containing the filtered labels.
 *           If no labels exist or all labels are excluded, then return NULL.
 *
 */

nrobj_t* nr_php_txn_get_log_forwarding_labels(nrobj_t* labels) {
  nrobj_t* label_keys = NULL;
  nrobj_t* exclude_labels_list = NULL;
  nrobj_t* exclude_labels_hash = NULL;
  nrobj_t* log_labels = NULL;

  if (NULL == labels || 0 == nro_getsize(labels)) {
    nrl_verbosedebug(NRL_TXN, "%s: No labels defined", __FUNCTION__);
    return NULL;
  }

  /* if logging labels are disabled then nothing to do */
  if (0 == NRINI(log_forwarding_labels_enabled)) {
    nrl_verbosedebug(NRL_TXN, "%s: Log forwarding labels disabled",
                     __FUNCTION__);
    return NULL;
  }

  /* split exclude string on commas - nr_strsplit() will trim leading
   * and trailing whitespace from each string extracted, as well as
   * ignoring empty strings after whitespace trimming
   */
  exclude_labels_list
      = nr_strsplit(NRINI(log_forwarding_labels_exclude), ",", 0);

  /* convert to lowercase to support case insensitive search below
   * will store lowercase version in a hash for more convenient lookup
   */
  exclude_labels_hash = nro_new(NR_OBJECT_HASH);
  for (int i = 0; i < nro_getsize(exclude_labels_list); i++) {
    char* label = nr_string_to_lowercase(
        nro_get_array_string(exclude_labels_list, i + 1, NULL));

    if (!nr_strempty(label)) {
      nro_set_hash_boolean(exclude_labels_hash, label, 1);
    }
    nr_free(label);
  }

  /* original parsed exclude list is no longer needed */
  nro_delete(exclude_labels_list);

  /* collect label keys from existing labels */
  label_keys = nro_new(NR_OBJECT_ARRAY);
  nro_iteratehash(labels, nr_php_txn_collect_label_keys_iter,
                  (void*)label_keys);

  /* filter by going over the list of label keys, seeing if it exists in the
   * exclude hash, and if it does skip it otherwise copy key/value for label
   * to the log labels
   */
  log_labels = nro_new(NR_OBJECT_HASH);
  for (int i = 0; i < nro_getsize(label_keys); i++) {
    const char* key = NULL;
    char* lower_key = NULL;
    int exclude = false;

    key = nro_get_array_string(label_keys, i + 1, NULL);
    if (NULL == key) {
      continue;
    }

    lower_key = nr_string_to_lowercase(key);

    if (1 != nro_get_hash_boolean(exclude_labels_hash, lower_key, NULL)) {
      nro_set_hash_string(log_labels, key,
                          nro_get_hash_string(labels, key, NULL));
    } else {
      nrl_verbosedebug(NRL_TXN, "%s: Excluding label %s", __FUNCTION__,
                       NRSAFESTR(key));
    }
    nr_free(lower_key);
  }

  nro_delete(exclude_labels_hash);
  nro_delete(label_keys);

  /* return NULL if all labels were excluded */
  if (0 == nro_getsize(log_labels)) {
    nro_delete(log_labels);
    log_labels = NULL;
  }

  return log_labels;
}

static void nr_php_txn_prepared_statement_destroy(void* sql) {
  nr_free(sql);
}

bool nr_php_txn_is_policy_secure(const char* policy_name,
                                 const nrtxnopt_t* opts) {
  if (NULL == policy_name) {
    return false;
  }

  if (NULL == opts) {
    return false;
  }

  if (0 == strcmp("record_sql", policy_name)) {
    /*
     * record_sql is considered more secure only when there's no
     * sql reporting.  NR_SQL_RAW and NR_SQL_OBFUSCATED are
     * considered the less secure values.
     */
    return NR_SQL_NONE == opts->tt_recordsql;
  }

  if (0 == strcmp("allow_raw_exception_messages", policy_name)) {
    /*
     * allow_raw_exception_messages is considered insecure when
     * the private newrelic.allow_raw_exception_messages ini value is 1.
     */
    return 0 == opts->allow_raw_exception_messages;
  }

  if (0 == strcmp("custom_events", policy_name)) {
    /*
     * custom_events is considered insecure when the
     * newrelic.custom_events_enabled ini value is 1.
     */
    return 0 == opts->custom_events_enabled;
  }

  if (0 == strcmp("custom_parameters", policy_name)) {
    /*
     * custom_parameters is considered insecure when the
     * newrelic.custom_parameters_enabled ini value is 1.
     */
    return 0 == opts->custom_parameters_enabled;
  }

  /*
   * We reach this point when the policy name is unknown
   */
  nrl_debug(NRL_INIT, "Request unknown security policy: %s", policy_name);
  return false;
}

nrobj_t* nr_php_txn_get_supported_security_policy_settings(nrtxnopt_t* opts) {
  nrobj_t* supported_policy_settings = nro_new(NR_OBJECT_HASH);
  int i;
  int count_supported_policy_names;

  /*
   * The policies we support.  Non supported policies are omitted to save
   * space on the wire (vs. sending them with support/enabled of 0.
   */
  const char* supported_policy_names[]
      = {"record_sql", "allow_raw_exception_messages", "custom_events",
         "custom_parameters"};

  count_supported_policy_names = sizeof(supported_policy_names) / sizeof(char*);
  /* setup default values and object structure for supported policies */
  for (i = 0; i < count_supported_policy_names; i++) {
    nrobj_t* tmp;
    tmp = nro_new(NR_OBJECT_HASH);
    nro_set_hash_boolean(
        tmp, "enabled",
        !nr_php_txn_is_policy_secure(supported_policy_names[i], opts));
    nro_set_hash_boolean(tmp, "supported", 1);
    nro_set_hash(supported_policy_settings, supported_policy_names[i], tmp);
    nro_delete(tmp);
  }

  return supported_policy_settings;
}

#define NR_APP_ERROR_DT_ON_TT_OFF_BACKOFF_SECONDS 60

static void nr_php_txn_log_error_dt_on_tt_off(void) {
  static unsigned n_occur = 0;
  static time_t last_warn = (time_t)(0);
  time_t now = time(0);

  n_occur++;

  if ((now - last_warn) > NR_APP_ERROR_DT_ON_TT_OFF_BACKOFF_SECONDS) {
    last_warn = now;
    nrl_error(NRL_INIT,
              "newrelic.transaction_tracer.enabled must be enabled in order "
              "to use distributed tracing. Occurred %u times.",
              n_occur);
    n_occur = 0;
  }
}

static void nr_php_txn_send_metrics_once(nrtxn_t* txn TSRMLS_DC) {
  char* metname = NULL;

  if (nrunlikely(NULL == NRPRG(txn))) {
    return;
  }

  if (nrlikely(0 != txn->created_logging_onetime_metrics)) {
    return;
  }

#define FMT_BOOL(v) (v) ? "enabled" : "disabled"

  metname = nr_formatf("Supportability/Logging/LocalDecorating/PHP/%s",
                       FMT_BOOL(nr_txn_log_decorating_enabled(txn)));
  nrm_force_add(NRTXN(unscoped_metrics), metname, 0);
  nr_free(metname);

  metname = nr_formatf("Supportability/Logging/Forwarding/PHP/%s",
                       FMT_BOOL(nr_txn_log_forwarding_enabled(txn)));
  nrm_force_add(NRTXN(unscoped_metrics), metname, 0);
  nr_free(metname);

  metname = nr_formatf("Supportability/Logging/Metrics/PHP/%s",
                       FMT_BOOL(nr_txn_log_metrics_enabled(txn)));
  nrm_force_add(NRTXN(unscoped_metrics), metname, 0);
  nr_free(metname);

  metname = nr_formatf("Supportability/Logging/Labels/PHP/%s",
                       FMT_BOOL(nr_txn_log_forwarding_labels_enabled(txn)));
  nrm_force_add(NRTXN(unscoped_metrics), metname, 0);
  nr_free(metname);

  txn->created_logging_onetime_metrics = true;

#undef FMT_BOOL
}

void nr_php_txn_create_agent_version_metric(nrtxn_t* txn) {
  if (NULL == txn) {
    return;
  }

  nrm_force_add(NRTXN(unscoped_metrics),
                "Supportability/PHP/AgentVersion/" NR_VERSION, 0);
}

void nr_php_txn_create_php_version_metric(nrtxn_t* txn, const char* version) {
  char* metric_name = NULL;

  if (NULL == txn) {
    return;
  }

  if (nr_strempty(version)) {
    return;
  }

  metric_name = nr_formatf("Supportability/PHP/Version/%s", version);
  nrm_force_add(NRTXN(unscoped_metrics), metric_name, 0);
  nr_free(metric_name);
}

void nr_php_txn_create_sapi_metric(nrtxn_t* txn, const char* sapi_name) {
  char* metric_name = NULL;

  if (NULL == txn) {
    return;
  }

  if (nr_strempty(sapi_name)) {
    sapi_name = "unknown";
  }

  metric_name = nr_formatf("Supportability/PHP/SAPI/%s", sapi_name);
  nrm_force_add(NRTXN(unscoped_metrics), metric_name, 0);
  nr_free(metric_name);
}

void nr_php_txn_create_agent_php_version_metrics(nrtxn_t* txn) {
  char* version = NULL;

  if (NULL == txn) {
    return;
  }
  nr_php_txn_create_agent_version_metric(txn);

  if (!nr_strempty(NR_PHP_PROCESS_GLOBALS(php_version))) {
    version = NR_PHP_PROCESS_GLOBALS(php_version);
  } else {
    version = "unknown";
  }

  nr_php_txn_create_php_version_metric(txn, version);
}

void nr_php_txn_php_package_create_major_metric(void* value,
                                                const char* key,
                                                size_t key_len,
                                                void* user_data) {
  nrtxn_t* txn = (nrtxn_t*)user_data;
  nr_php_package_t* suggested = value;
  nr_php_package_t* actual = NULL;

  (void)key;
  (void)key_len;

  if (NULL == txn) {
    return;
  }

  if (NULL == suggested) {
    return;
  }

  /* see if the actual packages has a version we can use over the
   * one provided with the suggested package
   */
  actual
      = nr_php_packages_get_package(txn->php_packages, suggested->package_name);

  nrl_verbosedebug(
      NRL_INSTRUMENT,
      "Creating PHP Package Supportability Metric for package "
      "'%s', suggested version '%s', actual version '%s'",
      NRSAFESTR(suggested->package_name), NRSAFESTR(suggested->package_version),
      NRSAFESTR(NULL != actual ? actual->package_version : "NULL"));
  nr_fw_support_add_package_supportability_metric(
      txn, suggested->package_name, suggested->package_version, actual);
}

void nr_php_txn_create_packages_major_metrics(nrtxn_t* txn) {
  if (NULL == txn) {
    return;
  }

  nr_php_packages_iterate(txn->php_package_major_version_metrics_suggestions,
                          nr_php_txn_php_package_create_major_metric, txn);
}

void nr_php_txn_populate_app_info_identity(nr_app_info_t* info,
                                           const char* appnames,
                                           const char* license) {
  const char* lic_to_use;

  if (NULL == info) {
    return;
  }

  if ((NULL == appnames) || ('\0' == appnames[0])) {
    appnames = NRINI(appnames);
  }
  lic_to_use = nr_php_use_license(license);

  info->high_security = NR_PHP_PROCESS_GLOBALS(high_security);
  info->license = (NULL != lic_to_use) ? nr_strdup(lic_to_use) : NULL;
  info->environment = nro_copy(NR_PHP_PROCESS_GLOBALS(appenv));
  info->lang = nr_strdup("php");
  info->version = nr_strdup(nr_version());
  info->appname = nr_strdup(appnames);
  info->redirect_collector = nr_strdup(NR_PHP_PROCESS_GLOBALS(collector));

  /* If DT is disabled we cannot stream 8T events, so disable the observer
   * host; the port setting does not depend on DT being enabled. */
  if (NRINI(distributed_tracing_enabled)) {
    info->trace_observer_host = nr_strdup(NRINI(trace_observer_host));
  } else {
    info->trace_observer_host = nr_strdup("");
  }
  info->trace_observer_port = NRINI(trace_observer_port);
}

/*
 * Joins the trace of the caller that the request headers in $_SERVER name:
 * the distributed tracing payload, or with distributed tracing off, the CAT
 * headers.
 */
static void nr_php_txn_accept_inbound_trace(nrtxn_t* txn) {
  if (txn->options.distributed_tracing_enabled) {
    char* nr_payload = nr_php_get_request_header("HTTP_NEWRELIC");
    char* traceparent = nr_php_get_request_header("HTTP_TRACEPARENT");
    char* tracestate = nr_php_get_request_header("HTTP_TRACESTATE");

    nr_hashmap_t* header_map = nr_header_create_distributed_trace_map(
        nr_payload, traceparent, tracestate);
    nr_php_api_accept_distributed_trace_payload_httpsafe(txn, header_map,
                                                         "HTTP");

    nr_hashmap_destroy(&header_map);
    nr_free(nr_payload);
    nr_free(traceparent);
    nr_free(tracestate);
  } else if (txn->options.cross_process_enabled) {
    char* x_newrelic_id = NULL;
    char* x_newrelic_transaction = NULL;

    x_newrelic_id = nr_php_get_request_header("HTTP_X_NEWRELIC_ID");
    x_newrelic_transaction
        = nr_php_get_request_header("HTTP_X_NEWRELIC_TRANSACTION");

    (void)nr_header_set_cat_txn(txn, x_newrelic_id, x_newrelic_transaction);

    nr_free(x_newrelic_id);
    nr_free(x_newrelic_transaction);
  }
}

nr_status_t nr_php_txn_begin(const char* appnames,
                             const char* license TSRMLS_DC) {
  nrtxnopt_t opts;
  const char* lic_to_use;
  nrobj_t* log_forwarding_labels = NULL;
  nr_attribute_config_t* attribute_config;
  nr_app_info_t info;
  bool is_cli = (0 != NR_PHP_PROCESS_GLOBALS(cli));
  bool inherits_request_headers = true;

  if ((0 == NR_PHP_PROCESS_GLOBALS(enabled)) || (0 == NRINI(enabled))) {
    return NR_FAILURE;
  }

  /*
   * Transaction globals must be zeroed out, whether the transaction can be
   * started or not.
   */
  memset(&NRPRG(txn_globals), 0, sizeof(NRPRG(txn_globals)));

#ifdef ZTS
  /*
   * On a FrankenPHP worker thread, no transaction may begin under off, nor
   * during a worker request on an unsupported version.
   * newrelic_set_appname() and newrelic_start_transaction() begin one even
   * when none is open, so this is where it has to be refused, rather than
   * discarded later.
   */
  if (NR_PHP_PROCESS_GLOBALS(is_frankenphp)
      && nr_php_frankenphp_txn_begin_refused()) {
    nrl_verbosedebug(NRL_TXN,
                     "not beginning a transaction on a FrankenPHP worker "
                     "thread whose worker mode isn't instrumented");
    return NR_FAILURE;
  }
#endif

#if ZEND_MODULE_API_NO < ZEND_7_4_X_API_NO
  /* For PHP 7.4+ user instrumentation is reset at rshutdown. */
  nr_php_reset_user_instrumentation();
#endif

  if (NR_SUCCESS != nr_agent_probe_daemon_connection()) {
    nrl_debug(NRL_INIT, "unable to begin transaction: no daemon connection");
    return NR_FAILURE;
  }

  lic_to_use = nr_php_use_license(license TSRMLS_CC);
  if (0 == lic_to_use) {
    /*
     * Log a debug message if there is not proper-looking license key.
     * Note that this message is debug and not warning:  It may be that the
     * user does not have a default license, and expects to provide one
     * using the API (with newrelic_start_transaction).  In that case, we
     * do not want to log a warning when this function is called by every
     * RINIT.
     */
    nrl_debug(NRL_INIT,
              "unable to begin transaction: license key is missing "
              "or has an invalid format");
    return NR_FAILURE;
  }

  opts.custom_events_enabled = (int)NRINI(custom_events_enabled);
  opts.custom_events_max_samples_stored
      = NRINI(custom_events_max_samples_stored);
  opts.synthetics_enabled = (int)NRINI(synthetics_enabled);
  opts.instance_reporting_enabled = (int)NRINI(instance_reporting_enabled);
  opts.database_name_reporting_enabled
      = (int)NRINI(database_name_reporting_enabled);
  opts.err_enabled = (int)NRINI(errors_enabled);
  opts.request_params_enabled = (int)NRINI(capture_params);
  opts.autorum_enabled = (int)NRINI(browser_monitoring_auto_instrument);
  opts.analytics_events_enabled = (int)NRINI(analytics_events_enabled)
                                  && (int)NRINI(transaction_events_enabled);
  opts.error_events_enabled = (int)NRINI(error_events_enabled);
  opts.tt_enabled = (int)NRINI(tt_enabled);
  opts.ep_enabled = (int)NRINI(ep_enabled);
  opts.tt_recordsql = (nr_tt_recordsql_t)NRINI(tt_recordsql);
  opts.tt_slowsql = (int)NRINI(tt_slowsql);
  opts.apdex_t = 0; /* Set by application */
  opts.tt_threshold = NRINI(tt_threshold);
  opts.ep_threshold = NRINI(ep_threshold);
  opts.ss_threshold = NRINI(ss_threshold);
  opts.cross_process_enabled = (int)NRINI(cross_process_enabled);
  opts.tt_is_apdex_f = NRPRG_SHARED(tt_threshold_is_apdex_f);
  opts.allow_raw_exception_messages = NRINI(allow_raw_exception_messages);
  opts.custom_parameters_enabled = NRINI(custom_parameters_enabled);
  opts.distributed_tracing_enabled = NRINI(distributed_tracing_enabled);
  opts.distributed_tracing_pad_trace_id
      = NRINI(distributed_tracing_pad_trace_id);
  opts.distributed_tracing_exclude_newrelic_header
      = NRINI(distributed_tracing_exclude_newrelic_header);
  opts.span_events_enabled = NRINI(span_events_enabled);
  opts.span_events_max_samples_stored = NRINI(span_events_max_samples_stored);
  opts.max_segments
      = is_cli ? NRINI(tt_max_segments_cli) : NRINI(tt_max_segments_web);
  opts.span_queue_batch_size = NRINI(agent_span_queue_size);
  opts.span_queue_batch_timeout = NRINI(agent_span_queue_timeout);
  opts.dt_sampler_parent_sampled = NRPRG_SHARED(dt_sampler_parent_sampled);
  opts.dt_sampler_parent_not_sampled
      = NRPRG_SHARED(dt_sampler_parent_not_sampled);
  opts.logging_enabled = NRINI(logging_enabled);
  opts.log_decorating_enabled = NRINI(log_decorating_enabled);
  opts.log_forwarding_enabled = NRINI(log_forwarding_enabled);
  opts.log_forwarding_context_data_enabled
      = NRINI(log_context_data_attributes.enabled);
  opts.log_forwarding_log_level = NRINI(log_forwarding_log_level);
  opts.log_events_max_samples_stored = NRINI(log_events_max_samples_stored);
  opts.log_metrics_enabled = NRINI(log_metrics_enabled);
  opts.log_forwarding_labels_enabled = NRINI(log_forwarding_labels_enabled);
  opts.message_tracer_segment_parameters_enabled
      = NRINI(message_tracer_segment_parameters_enabled);

  /*
   * Enable the behaviour whereby asynchronous time is discounted from the total
   * time. This matches the actual behaviour of PHP when Predis and Guzzle are
   * used, which are the only methods by which the PHP agent can create
   * asynchronous segments.
   *
   * In the future, when the PHP agent has support for threaded or evented PHP
   * frameworks, we may want to make this toggleable.
   */
  opts.discount_main_context_blocking = true;

  if ((0 == appnames) || (0 == appnames[0])) {
    appnames = NRINI(appnames);
  }

  nr_memset(&info, 0, sizeof(info));
  nr_php_txn_populate_app_info_identity(&info, appnames, license);
  info.settings = NULL; /* Populated through callback. */
  info.metadata = nro_copy(NR_PHP_PROCESS_GLOBALS(metadata));
  info.labels = nr_php_txn_get_labels();
  info.host_display_name = nr_strdup(NRINI(process_host_display_name));
  info.security_policies_token = nr_strdup(NRINI(security_policies_token));
  info.supported_security_policies
      = nr_php_txn_get_supported_security_policy_settings(&opts);
  info.span_queue_size = NRINI(span_queue_size);
  info.span_events_max_samples_stored = NRINI(span_events_max_samples_stored);

  /* Need to initialize custom and log event max samples to value negotiated
   * between that requested in the INI file and the value returned from the
   * daaemon (based in part on the collector connect response harvest limits) */
  info.log_events_max_samples_stored = NRINI(log_events_max_samples_stored);
  info.custom_events_max_samples_stored
      = NRINI(custom_events_max_samples_stored);
  info.docker_id = nr_strdup(NR_PHP_PROCESS_GLOBALS(docker_id));

  NRPRG_SHARED(app) = nr_agent_find_or_add_app(
      nr_agent_applist, &info,
      /*
       * Settings are provided through a callback:
       * They cannot be calculated once per process,
       * since they depend on per request settings.
       * They are not calculated each transaction to
       * reduce overhead.
       */
      &nr_php_app_settings, NR_PHP_PROCESS_GLOBALS(daemon_app_connect_timeout));
  nr_app_info_destroy_fields(&info);

  if (NULL == NRPRG_SHARED(app)) {
    nrl_debug(NRL_INIT, "unable to begin transaction: app '%.128s' is unknown",
              appnames ? appnames : "");
    return NR_FAILURE;
  }

  attribute_config = nr_php_create_attribute_config(TSRMLS_C);
  log_forwarding_labels
      = nr_php_txn_get_log_forwarding_labels(NRPRG_SHARED(app)->info.labels);
  NRPRG(txn) = nr_txn_begin(NRPRG_SHARED(app), &opts, attribute_config,
                            log_forwarding_labels);
  nrt_mutex_unlock(&(NRPRG_SHARED(app)->app_lock));

  nr_attribute_config_destroy(&attribute_config);
  nro_delete(log_forwarding_labels);

  if (0 == NRPRG(txn)) {
    nrl_debug(NRL_INIT, "no Axiom transaction this time around");
    return NR_FAILURE;
  }

  /*
   * The string pool, and so the index of the PHP context in it, belongs to the
   * transaction: when this transaction was started while PHP is running in a
   * fiber, the fiber's context has to be added to its pool.
   */
  if (NULL != NRPRG_SHARED(current_php_context)) {
    NRPRG(txn)->current_php_context_idx = nr_string_add(
        NRPRG(txn)->trace_strings, NRPRG_SHARED(current_php_context));
  }

  nr_php_txn_send_metrics_once(NRPRG(txn) TSRMLS_CC);

#if ZEND_MODULE_API_NO < ZEND_8_0_X_API_NO \
    || defined OVERWRITE_ZEND_EXECUTE_DATA /* not OAPI */
  /*
   * Disable automated parenting for the default parent context. See
   * php_stacked_segment.h for further details.
   */
  nr_txn_force_current_segment(NRPRG(txn), NRTXN(segment_root));
#endif

  nr_php_collect_x_request_start(TSRMLS_C);
  nr_php_set_initial_path(NRPRG(txn) TSRMLS_CC);

  nr_txn_add_match_files(NRPRG(txn), NRINI(file_name_list));

  if (is_cli) {
    nr_txn_set_as_background_job(NRPRG(txn), "CLI SAPI");
  }

#ifdef ZTS
  /*
   * A FrankenPHP worker thread outside a worker request records no HTTP
   * request. This has to come after the queue start is taken from
   * X-Request-Start above, which it drops, and before the auto-RUM check
   * below, which reads the background status. After a request its $_SERVER
   * still holds the last request's inbound headers, which it mustn't take.
   * The bootstrap is covered too, and has no inbound headers to take.
   */
  if (NR_PHP_PROCESS_GLOBALS(is_frankenphp)) {
    inherits_request_headers = nr_php_frankenphp_txn_starting(NRPRG(txn));
  }
#endif

#if ZEND_MODULE_API_NO < ZEND_8_0_X_API_NO
  NRTXNGLOBAL(mysqli_links) = nr_mysqli_metadata_create();
#endif

  nr_php_add_user_instrumentation(TSRMLS_C);
  nr_php_resource_usage_sampler_start(TSRMLS_C);
  nr_php_gather_global_params(NRPRG(txn) TSRMLS_CC);

  NRTXN(special_flags.no_sql_parsing)
      = NR_PHP_PROCESS_GLOBALS(special_flags).no_sql_parsing;
  NRTXN(special_flags.show_sql_parsing)
      = NR_PHP_PROCESS_GLOBALS(special_flags).show_sql_parsing;
  NRTXN(special_flags.debug_cat)
      = NR_PHP_PROCESS_GLOBALS(special_flags).debug_cat;
  NRTXN(special_flags.debug_dt)
      = NR_PHP_PROCESS_GLOBALS(special_flags).debug_dt;

  NRTXNGLOBAL(prepared_statements)
      = nr_hashmap_create(nr_php_txn_prepared_statement_destroy);

  /*
   * Install the cross process buffer handler:  See the documentation of
   * nr_php_header_output_handler for explanation of its purpose and the
   * the conditionals.
   *
   * Output handlers are technically request globals. However, one can only
   * sensibly check whether to install them once one has an initialized
   * transaction.
   *
   * Already installed handlers are not overwritten.
   */
  if (nr_rum_do_autorum(NRPRG(txn))) {
    nr_php_output_install_handler("New Relic auto-RUM",
                                  nr_php_rum_output_handler TSRMLS_CC);
  }
  if (inherits_request_headers
      && (NR_STATUS_CROSS_PROCESS_START == NRTXN(status.cross_process))
      && nr_php_has_request_header("HTTP_X_NEWRELIC_ID" TSRMLS_CC)) {
    nr_php_output_install_handler("New Relic header",
                                  nr_php_header_output_handler TSRMLS_CC);
  }

  /*
   * A transaction that doesn't inherit the request headers starts its own
   * trace. Its settings are left alone, so its outbound calls and spans are
   * recorded as usual.
   */
  if (inherits_request_headers) {
    nr_php_txn_accept_inbound_trace(NRPRG(txn));
  }

  if (NRPRG(txn)->options.synthetics_enabled) {
    char* encoded = NULL;

    encoded = nr_php_get_request_header("HTTP_X_NEWRELIC_SYNTHETICS" TSRMLS_CC);
    (void)nr_header_set_synthetics_txn(NRPRG(txn), encoded);

    nr_free(encoded);
  }

  if (NRPRG(txn)->options.distributed_tracing_enabled
      && !NRPRG(txn)->options.tt_enabled) {
    nr_php_txn_log_error_dt_on_tt_off();
  }

  /*
   * Only try to instrument preloaded opcache scripts when opcache enabled and
   * preload is not null.  If an INI value does not exist,
   * INI_BOOL/zend_ini_bool_literal returns 0.
   */
  if (NR_PHP_PROCESS_GLOBALS(preload_framework_library_detection)) {
#if ZEND_MODULE_API_NO >= ZEND_8_6_X_API_NO
    bool opcache_enabled = is_cli ? zend_ini_bool_literal("opcache.enable_cli")
                                  : zend_ini_bool_literal("opcache.enable");
#else
    bool opcache_enabled
        = is_cli ? INI_BOOL("opcache.enable_cli") : INI_BOOL("opcache.enable");
#endif
    if ((nr_php_ini_setting_is_set_by_user("opcache.preload"))
        && (opcache_enabled)) {
      nr_php_user_instrumentation_from_opcache(TSRMLS_C);
    }
  }

  return NR_SUCCESS;
}

static int nr_php_txn_should_ignore(int ignoretxn TSRMLS_DC) {
  if (NRTXN(status.ignore)) {
    ignoretxn = 1;
  }

  if ((NRTXN(status.background))
      && (NR_PHP_PROCESS_GLOBALS(special_flags).no_background_jobs)) {
    ignoretxn = 1;
  }

  return ignoretxn;
}

/*
 * Actually shutdown, without checking if we should ignore or if the txn is
 * NULL.
 */
static void nr_php_txn_do_shutdown(nrtxn_t* txn TSRMLS_DC) {
  char* request_uri;

  request_uri = nr_php_get_server_global("REQUEST_URI" TSRMLS_CC);
  nr_txn_set_request_uri(txn, request_uri);
  nr_free(request_uri);

  /*
   * Request parameters are captured here at the end of the request
   * in case the user has used newrelic_enable_params or
   * newrelic_capture_params.  Note, therefore, that request parameters
   * cannot be configured into the browser client config.
   */
  nr_php_capture_request_parameters(txn TSRMLS_CC);
}

void nr_php_txn_shutdown(TSRMLS_D) {
  nrtxn_t* txn = NRPRG(txn);

  if (NULL != txn) {
    nr_php_txn_do_shutdown(txn TSRMLS_CC);
  }
}

void nr_php_txn_handle_fpm_error(nrtxn_t* txn TSRMLS_DC) {
  if (nrunlikely(NULL == txn)) {
    return;
  }

  /*
   * PHP-FPM starts and stops a transaction even if the script it's trying to
   * load doesn't exist or can't be loaded. To avoid a potential MGI on the URI
   * naming, we'll detect that case using a combination of the SAPI name,
   * response code, and whether we ever saw a PHP function or file frame, and
   * if so, use a status code transaction name.
   *
   * Technically, the call count and path type checks are redundant in normal
   * use, but are here just in case anyone is doing crazy things where their
   * entire request is handled in an extension and no PHP frame ever occurs.
   */
  if (NR_PATH_TYPE_URI == txn->status.path_type
      && nr_streq(sapi_module.name, "fpm-fcgi")
      && 0 == NRTXNGLOBAL(execute_count)) {
    char* response_code = nr_formatf("%d", nr_php_http_response_code(TSRMLS_C));

    nr_txn_set_string_attribute(txn, nr_txn_request_uri, txn->path);

    nr_txn_set_path("FPM status code", txn, response_code,
                    NR_PATH_TYPE_STATUS_CODE, NR_NOT_OK_TO_OVERWRITE);

    nr_free(response_code);
  }
}

/*
 * With read_response_headers, the Content-Type and Content-Length are read
 * from the response headers, and the given values are ignored. Without it,
 * the given values are recorded: NULL and -1 record none.
 */
static void nr_php_txn_set_response_header_attributes(
    nrtxn_t* txn,
    bool read_response_headers,
    const char* content_type,
    int content_length) {
  char* response_content_type = NULL;

  if (NULL == txn) {
    return;
  }

  if (txn->status.background) {
    return;
  }

  if (read_response_headers) {
    response_content_type = nr_php_get_response_content_type();
    content_type = response_content_type;
    content_length = nr_php_get_response_content_length();
  }

  nr_txn_set_string_attribute(txn, nr_txn_response_content_type, content_type);
  nr_free(response_content_type);

  if (content_length < 0) {
    return;
  }

  nr_txn_set_long_attribute(txn, nr_txn_response_content_length,
                            content_length);
}

static nr_status_t nr_php_txn_end_internal(int ignoretxn,
                                           int in_post_deactivate,
                                           bool read_response_headers,
                                           const char* content_type,
                                           int content_length) {
  nr_status_t ret;

  if (NULL == NRPRG(txn)) {
    return NR_SUCCESS;
  }

  /*
   * If a transaction is ended while stacked segments are active (e. g.
   * by calling newrelic_end_transaction inside nested function scopes)
   * the stack of stacked segments has to be cleaned up.
   */
#if ZEND_MODULE_API_NO >= ZEND_8_0_X_API_NO \
    && !defined OVERWRITE_ZEND_EXECUTE_DATA
  nr_txn_finalize_parent_stacks(NRPRG(txn));
#else
  nr_php_stacked_segment_unwind(TSRMLS_C);
#endif

  nrl_verbosedebug(NRL_TXN, "%s: Ending the transaction and stack depth = %d",
                   __func__, NRPRG_CTX(php_cur_stack_depth));

  /* Stop all recording although we shouldn't be getting anything */
  NRTXN(status.recording) = 0;

  ignoretxn = nr_php_txn_should_ignore(ignoretxn TSRMLS_CC);

  /* Add the remaining metrics that aren't added on shutdown. */
  if (0 == ignoretxn) {
    nrtxn_t* txn = NRPRG(txn);

    /*
     * We can't access server superglobals if we're in the post-deactivate
     * handler, as they've been freed. The Zend Engine usually sets the type to
     * IS_NULL from PHP 5.3 onwards, but it appears there are
     * not-completely-deterministic cases where this doesn't happen, so instead
     * we just won't ever call nr_php_txn_do_shutdown in this case.
     *
     * Unfortunately, the Zend Engine doesn't actually track the state it's in,
     * so it's effectively impossible to tell in nr_php_get_server_global
     * whether the access is actually valid.
     */
    if (0 == in_post_deactivate) {
      nr_php_txn_do_shutdown(txn TSRMLS_CC);
    }

    nr_txn_pull_composer_packages(txn);

    nrm_force_add(txn->unscoped_metrics,
                  "Supportability/execute/user/call_count",
                  NRTXNGLOBAL(execute_count));

    nrm_force_add(txn->unscoped_metrics,
                  "Supportability/execute/allocated_segment_count",
                  nr_txn_allocated_segment_count(txn));

    /* Agent and PHP version metrics*/
    nr_php_txn_create_agent_php_version_metrics(txn);

    /* SAPI name metric */
    nr_php_txn_create_sapi_metric(txn, sapi_module.name);

#ifdef ZTS
    /*
     * The FrankenPHP metrics: the version and the worker thread's outcome,
     * which every transaction carries, and those that wait for the next
     * transaction the thread sends, which stay pending until the send
     * succeeds.
     */
    if (NR_PHP_PROCESS_GLOBALS(is_frankenphp)) {
      nr_php_frankenphp_txn_sending(txn);
    }
#endif

    /* PHP packages major version metrics */
    nr_php_txn_create_packages_major_metrics(txn);

    /* Add CPU and memory metrics */
    nr_php_resource_usage_sampler_end(TSRMLS_C);

    nr_txn_set_http_status(txn, nr_php_http_response_code(TSRMLS_C));

    nr_framework_create_metric(TSRMLS_C);

    nr_php_txn_set_response_header_attributes(txn, read_response_headers,
                                              content_type, content_length);

    nr_php_txn_handle_fpm_error(txn TSRMLS_CC);

    nr_txn_finalize_parent_stacks(txn);

    nr_txn_end(txn);

    if (0 == txn->status.ignore) {
      /*
       * Check status.ignore again in case it has changed during nr_txn_end.
       */
      if (NR_SUCCESS != nr_agent_probe_daemon_connection()) {
        nrl_debug(NRL_TXN, "%s - no daemon connection", __func__);
      } else {
        ret = nr_cmd_txndata_tx(txn);
        if (NR_SUCCESS == ret) {
          nr_txn_mark_composer_packages_sent(txn);
#ifdef ZTS
          /*
           * Only a transaction that was sent consumes the pending FrankenPHP
           * metrics. Any transaction that isn't sent leaves them for the next
           * one.
           */
          if (NR_PHP_PROCESS_GLOBALS(is_frankenphp)) {
            nr_php_frankenphp_txn_sent();
          }
#endif
        } else {
          nrl_debug(NRL_TXN, "failed to send txn");
        }
      }
    }
  }

  if (0 != ignoretxn) {
    /*
     * This transaction is being ignored -- the pull/send/mark-sent path
     * above was skipped entirely, so entry->last_sent_epoch never
     * advanced. Advance it directly so the next transaction on this
     * thread doesn't inherit and re-report this discarded scan. If this
     * transaction's own Composer scan is what's being discarded, that scan is
     * lost: permanently in a persistent-worker context, where no future
     * autoload event can re-scan, and harmlessly elsewhere, where the next
     * request gets another chance.
     *
     * The worker script on a FrankenPHP worker thread scans once, in the
     * bootstrap, so where the FrankenPHP worker code discards a transaction on
     * purpose, in nr_php_frankenphp_confirm_after_rinit and in the request
     * handler's begin handler, it keeps the scan: both discard through
     * nr_php_frankenphp_discard_open_txn, which clears the transaction's
     * reference to the thread's entry first. That makes the call below return
     * early, so the next transaction that the thread sends reports the scan.
     * Any other ignored transaction on a worker thread, such as one the worker
     * script ignored with newrelic_ignore_transaction(), still discards it.
     *
     * Note this gate reads the ignoretxn local, not txn->status.ignore,
     * and that is deliberate: an ignore-type url or transaction_name rule
     * applied inside nr_txn_end sets status.ignore after the local was
     * computed, so such a transaction has already pulled and falls
     * through here without discarding. That is the wanted behaviour --
     * nothing was handed to the daemon, and a thread typically only scans
     * once in its lifetime, so leaving the unsent scan in the entry lets
     * the next transaction on this thread re-pull and report it instead
     * of losing it for the thread's remaining life. Only a transaction
     * ignored before nr_txn_end runs skipped the pull, and only that one
     * needs the entry reset.
     */
    nr_txn_discard_composer_packages(NRPRG(txn));
  }

  nr_txn_destroy(&NRPRG(txn));

  nr_hashmap_destroy(&NRTXNGLOBAL(guzzle_objs));

  nr_hashmap_destroy(&NRTXNGLOBAL(prepared_statements));
  nr_hashmap_destroy(&NRTXNGLOBAL(curl_metadata));
  nr_hashmap_destroy(&NRTXNGLOBAL(curl_multi_metadata));

#if ZEND_MODULE_API_NO < ZEND_8_0_X_API_NO
  nr_mysqli_metadata_destroy(&NRTXNGLOBAL(mysqli_links));
#endif
  nr_hashmap_destroy(&NRTXNGLOBAL(mysqli_queries));

  return NR_SUCCESS;
}

nr_status_t nr_php_txn_end(int ignoretxn, int in_post_deactivate TSRMLS_DC) {
  return nr_php_txn_end_internal(ignoretxn, in_post_deactivate, true, NULL, -1);
}

nr_status_t nr_php_txn_end_with_response_headers(const char* content_type,
                                                 int content_length) {
  return nr_php_txn_end_internal(0, 0, false, content_type, content_length);
}
