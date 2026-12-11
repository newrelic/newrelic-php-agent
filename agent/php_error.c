/*
 * Copyright 2020 New Relic Corporation. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * This file contains the error callback handler.
 * This is called to record errors for sending to RPM.
 */
#include "php_agent.h"
#include "php_call.h"
#include "php_error.h"
#include "php_hash.h"
#include "php_header.h"
#include "php_globals.h"
#include "php_hooks.h"
#include "php_zval.h"
#include "fw_support.h"
#include "util_logging.h"
#include "util_memory.h"
#include "util_object.h"
#include "util_strings.h"
#include "zend_exceptions.h"

/*
 * Wrap filter functions so they can be safely stored in a zend_llist.
 * Converting a function pointer to a pointer to void is undefined in C,
 * and conforming implementations are required to issue a warning if a
 * pointer to void is converted to a function pointer. Technically, POSIX
 * does allow such conversions, but better safe than sorry.
 */
typedef struct _nr_php_exception_filter_t {
  nr_php_exception_filter_fn fn;
} nr_php_exception_filter_t;

/* Transient macro to free memory in nr_php_error_call_error_group_callback */
#define FREE_MEM                    \
  nr_php_zval_free(&txn_arr);       \
  nr_php_zval_free(&error_arr);     \
  nr_php_zval_free(&group_name_zv); \
  nro_delete(agent_attributes);     \
  nr_free(request_uri);             \
  nr_free(path);                    \
  nr_free(method);

/*
 * Purpose      Execute a user-defined PHP callback function that assigns a
 *              custom group name to an error.
 *
 * @param       txn     The transaction object
 * @param       klass   The error class string
 * @param       message The error message string
 * @param       file    The error file string
 * @param       stack_json  The JSON stack trace string
 */
static void nr_php_error_call_error_group_callback(nrtxn_t* txn,
                                                   char* klass,
                                                   char* message,
                                                   char* file,
                                                   char* stack_json) {
  zval* txn_arr = NULL;
  zval* error_arr = NULL;
  zval* group_name_zv = NULL;
  zend_fcall_info fci;
  zend_fcall_info_cache fcc;
  nrobj_t* agent_attributes = NULL;
  char* group_name_str = NULL;
  char* request_uri = NULL;
  char* path = NULL;
  char* method = NULL;
  int status_code = 0;
  size_t attr_len = 0;

  if (!is_error_callback_set()) {
    return;
  }

  agent_attributes = nr_attributes_agent_to_obj(txn->attributes,
                                                NR_ATTRIBUTE_DESTINATION_ALL);

  request_uri = nr_php_get_server_global("REQUEST_URI" TSRMLS_CC);
  path = nr_strdup(txn->path);
  method = nr_strdup(
      nro_get_hash_string(agent_attributes, "request.method", NULL));
  status_code = nr_php_http_response_code();
  status_code = (status_code < 0) ? 0 : status_code;

  txn_arr = nr_php_zval_alloc();
  error_arr = nr_php_zval_alloc();

  array_init(txn_arr);
  array_init(error_arr);

  nr_php_add_assoc_string(txn_arr, "request_uri",
                          request_uri ? request_uri : "");
  nr_php_add_assoc_string(txn_arr, "path", path);
  nr_php_add_assoc_string(txn_arr, "method", method);
  add_assoc_long(txn_arr, "status_code", (zend_long)status_code);

  nr_php_add_assoc_string(error_arr, "klass", klass);
  nr_php_add_assoc_string(error_arr, "message", message);
  nr_php_add_assoc_string(error_arr, "file", file);
  nr_php_add_assoc_string(error_arr, "stack", stack_json);

  fci = NRPRG_SHARED(error_group_user_callback).fci;
  fcc = NRPRG_SHARED(error_group_user_callback).fcc;

  /*
   * The callback can replace itself, which releases the agent's reference to
   * it. zend_call_function keeps a closure alive while it runs, but not the
   * object of an [$object, 'method'] callable, so hold a reference until the
   * call returns.
   */
  Z_TRY_ADDREF(fci.function_name);
  group_name_zv = nr_php_call_fcall_info(fci, fcc, txn_arr, error_arr);
  zval_ptr_dtor(&fci.function_name);

  if (!nr_php_is_zval_non_empty_string(group_name_zv)) {
    nrl_debug(NRL_MISC,
              "Error Group callback: Invalid return value (Non-Empty "
              "String Required).");
    FREE_MEM;
    return;
  }

  attr_len = Z_STRLEN_P(group_name_zv) > NR_ATTRIBUTE_VALUE_LENGTH_LIMIT
                 ? NR_ATTRIBUTE_VALUE_LENGTH_LIMIT
                 : Z_STRLEN_P(group_name_zv);

  group_name_str = nr_strndup(Z_STRVAL_P(group_name_zv), attr_len);

  nr_attributes_agent_add_string(txn->attributes,
                                 NR_ATTRIBUTE_DESTINATION_ERROR,
                                 "error.group.name", group_name_str);

  FREE_MEM;
  nr_free(group_name_str);
}
#undef FREE_MEM

void nr_php_error_set_error_group_callback(const zend_fcall_info* fci,
                                           const zend_fcall_info_cache* fcc) {
  nrcallbackfn_t old = NRPRG_SHARED(error_group_user_callback);

  /*
   * Store the new callback before releasing the old one: they can be the same
   * callable, and the release can run a destructor that sets another callback.
   */
  NRPRG_SHARED(error_group_user_callback).fci = *fci;
  NRPRG_SHARED(error_group_user_callback).fcc = *fcc;
  NRPRG_SHARED(error_group_user_callback).is_set = true;
  Z_TRY_ADDREF(NRPRG_SHARED(error_group_user_callback).fci.function_name);

  if (old.is_set) {
    zval_ptr_dtor(&old.fci.function_name);
  }
}

void nr_php_error_release_error_group_callback(void) {
  zval callable;

  if (!is_error_callback_set()) {
    return;
  }

  /*
   * Unset the callback before releasing it: the release can run a destructor
   * that records an error or sets another callback.
   */
  ZVAL_COPY_VALUE(&callable,
                  &NRPRG_SHARED(error_group_user_callback).fci.function_name);
  ZVAL_UNDEF(&NRPRG_SHARED(error_group_user_callback).fci.function_name);
  NRPRG_SHARED(error_group_user_callback).is_set = false;

  zval_ptr_dtor(&callable);
}

void nr_php_exception_filters_init(zend_llist* chain) {
  if (chain) {
    zend_llist_init(chain, sizeof(nr_php_exception_filter_t), NULL, 0);
  }
}

void nr_php_exception_filters_destroy(zend_llist* chain) {
  if (chain) {
    zend_llist_clean(chain);
  }
}

static int nr_php_exception_filters_compare(void* a, void* b) {
  nr_php_exception_filter_t* fa = (nr_php_exception_filter_t*)a;
  nr_php_exception_filter_t* fb = (nr_php_exception_filter_t*)b;

  /*
   * zend_llist supports tri-valued comparisons for sorting purposes, but
   * the only well-defined comparisons for function pointers are equality
   * and inequality. Since we never sort the list, we can satisify the
   * interface so long as zero is returned for equality and non-zero for
   * inequality.
   */
  if (fa && fb && (fa->fn == fb->fn)) {
    return 0;
  }
  if ((0 == fa) && (0 == fb)) {
    return 0;
  }
  return 1;
}

nr_status_t nr_php_exception_filters_add(zend_llist* chain,
                                         nr_php_exception_filter_fn fn) {
  nr_php_exception_filter_t filter;

  if ((NULL == chain) || (NULL == fn)) {
    return NR_FAILURE;
  }

  nr_memset(&filter, 0, sizeof(filter));
  filter.fn = fn;

  zend_llist_add_element(chain, &filter);
  return NR_SUCCESS;
}

nr_status_t nr_php_exception_filters_remove(zend_llist* chain,
                                            nr_php_exception_filter_fn fn) {
  if (chain) {
    nr_php_exception_filter_t x;

    nr_memset(&x, 0, sizeof(x));
    x.fn = fn;
    zend_llist_del_element(chain, &x, nr_php_exception_filters_compare);
    return NR_SUCCESS;
  }
  return NR_FAILURE;
}

static nr_php_exception_action_t nr_php_exception_filters_apply(
    zend_llist* chain,
    zval* exception TSRMLS_DC) {
  zend_llist_position pos;
  nr_php_exception_filter_t* elt;

  elt = (nr_php_exception_filter_t*)zend_llist_get_first_ex(chain, &pos);

  /*
   * Give each filter a chance to prevent this exception from being reported.
   */
  while (pos) {
    if (elt && elt->fn) {
      if (NR_PHP_EXCEPTION_FILTER_IGNORE == elt->fn(exception TSRMLS_CC)) {
        return NR_PHP_EXCEPTION_FILTER_IGNORE;
      }
    }

    elt = (nr_php_exception_filter_t*)zend_llist_get_next_ex(chain, &pos);
  }

  return NR_PHP_EXCEPTION_FILTER_REPORT;
}

nr_php_exception_action_t nr_php_ignore_exceptions_ini_filter(
    zval* exception TSRMLS_DC) {
  nrobj_t* names;
  nr_php_exception_action_t action;

  if (0 == nr_php_is_zval_valid_object(exception)) {
    return NR_PHP_EXCEPTION_FILTER_REPORT;
  }

  action = NR_PHP_EXCEPTION_FILTER_REPORT;
  names = nr_strsplit(NRINI(ignore_exceptions), ",", 0 /* discard empty */);

  for (int i = 1, n = nro_getsize(names); i <= n; i++) {
    const char* name = nro_get_array_string(names, i, NULL);

    if (name
        && nr_php_class_entry_instanceof_class(Z_OBJCE_P(exception),
                                               name TSRMLS_CC)) {
      action = NR_PHP_EXCEPTION_FILTER_IGNORE;
      break;
    }
  }

  nro_delete(names);
  return action;
}

PHP_FUNCTION(newrelic_exception_handler) {
  zval* exception = NULL;

  NR_UNUSED_RETURN_VALUE;
  NR_UNUSED_RETURN_VALUE_PTR;
  NR_UNUSED_RETURN_VALUE_USED;
  NR_UNUSED_THIS_PTR;

  if ((FAILURE
       == zend_parse_parameters_ex(ZEND_PARSE_PARAMS_QUIET,
                                   ZEND_NUM_ARGS() TSRMLS_CC, "z", &exception))
      || (NULL == exception)) {
    /*
     * There isn't much useful that we can do here. Let's log an error
     * and return.
     */
    nrl_warning(NRL_ERROR,
                "newrelic_exception_handler: parameter is not a valid zval");
    zend_error(E_ERROR, "Uncaught exception");

    /*
     * zend_error won't return for an E_ERROR, but just in case.
     */
    return;
  }

  /*
   * Let's use this exception to generate an error. The error priority is set
   * to NR_PHP_ERROR_PRIORITY_UNCAUGHT_EXCEPTION to override anything else,
   * _including_ API noticed errors (in case the user uses newrelic_notice_error
   * as their error handler with prioritize_api_errors enabled).
   */

  nr_php_error_record_exception(
      NRPRG(txn), exception, NR_PHP_ERROR_PRIORITY_UNCAUGHT_EXCEPTION, true,
      "Uncaught exception ", &NRPRG_SHARED(exception_filters) TSRMLS_CC);
  /*
   * Finally, we need to generate an E_ERROR to match what PHP would have done
   * if this handler wasn't installed. Happily, PHP exposes an API function
   * that we can use to do this, rather than having to replicate that logic
   * ourselves.
   *
   * zend_exception_error() releases the reference it is given. Our caller
   * only lends us the exception and releases its own reference after we
   * return, so add one for zend_exception_error() to release.
   */
  Z_ADDREF_P(exception);
  zend_exception_error(Z_OBJ_P(exception), E_ERROR TSRMLS_CC);
}

/* PHP Fatal errors: E_ERROR | E_USER_ERROR | E_PARSE | E_CORE_ERROR |
 * E_COMPILE_ERROR | E_RECOVERABLE_ERROR */

int nr_php_error_get_priority(int type) {
  switch (type) {
    case E_PARSE:
      return 50;
    case E_COMPILE_ERROR:
      return 50;
    case E_CORE_ERROR:
      return 50;
    case E_USER_ERROR:
      return 50;
    case E_ERROR:
      return 50;
    case E_RECOVERABLE_ERROR:
      return 50;
    case E_COMPILE_WARNING:
      return 40;
    case E_CORE_WARNING:
      return 40;
    case E_USER_WARNING:
      return 40;
    case E_WARNING:
      return 40;
    case E_DEPRECATED:
      return 30;
    case E_USER_DEPRECATED:
      return 30;
    case E_STRICT: /* Included for backward compatibility */
      return 10;
    case E_USER_NOTICE:
      return 0;
    case E_NOTICE:
      return 0;
    default:
      return 20;
  }
}

void nr_php_error_install_exception_handler(TSRMLS_D) {
  int has_user_exception_handler;

  /*
   * Not calling set_exception_handler() here is intentional: we don't want to
   * generate useless supportability metrics here, nor do we want to risk
   * errors filtering up to the user.
   *
   * Firstly, we need to check the no_exception_handler special: if that's set,
   * then we don't want to do anything anyway.
   */
  if (NR_PHP_PROCESS_GLOBALS(special_flags).no_exception_handler) {
    return;
  }

  /*
   * Although we shouldn't have a scenario in which there's an exception
   * handler installed and this function is called, we'll handle that case
   * anyway in case another extension is trying to do the same thing.
   */
  has_user_exception_handler = (IS_UNDEF != Z_TYPE(EG(user_exception_handler)));

  if (has_user_exception_handler) {
    nrl_verbosedebug(NRL_ERROR,
                     "%s: unexpected user_exception_handler already installed, "
                     "pushing it onto the exception handler stack and "
                     "installing ours instead",
                     __func__);

    /*
     * All we have to do is push the existing handler onto the
     * user_exception_handlers stack. We don't need to copy it: ownership of
     * the pointer simply passes from executor_globals to the stack.
     */
    zend_stack_push(&EG(user_exception_handlers), &EG(user_exception_handler));
  }

  /*
   * Actually allocate and set the user_exception_handler zval. PHP itself
   * will destroy this at the end of the request.
   */
  nr_php_zval_str(&EG(user_exception_handler), "newrelic_exception_handler");
}

/*
 * Purpose : Get the stack trace for an exception.
 *
 * Params  : 1. The exception to get the stack trace from. This argument is not
 *              checked in any way, and is assumed to be a valid Exception
 *              object.
 *
 * Returns : A zval for the stack trace, or NULL if no trace is available. If
 *           the zval is non-NULL, the caller must release it with
 *           Z_TRY_DELREF_P.
 */
static zval* nr_php_error_exception_stack_trace(zval* exception TSRMLS_DC) {
  zval* trace;

  trace = nr_php_get_zval_base_exception_property(exception, "trace");
  if (NULL == trace || nr_php_is_zval_null(trace)) {
    return NULL;
  }
  /*
   * The trace can be an immutable array, for example when a framework sets
   * the property to a literal. Immutable arrays are not refcounted and may
   * live in read-only memory, so only touch the refcount when there is one.
   */
  Z_TRY_ADDREF_P(trace);

  if (!nr_php_is_zval_valid_array(trace)) {
    Z_TRY_DELREF_P(trace);
    return NULL;
  }
  return trace;
}

/*
 * Purpose : Wrapper for Exception::getFile().
 *
 * Params  : 1. The exception to get the file name from. This argument is not
 *              checked in any way, and is assumed to be a valid Exception
 *              object.
 *
 * Returns : A NULL terminated string containing the file name, which the caller
 *           will need to free, or NULL if no file name is available.
 */
static char* nr_php_error_exception_file(zval* exception TSRMLS_DC) {
  zval* file_zv = nr_php_get_zval_object_property(exception, "file");
  char* file = NULL;

  if (nr_php_is_zval_valid_string(file_zv)) {
    file = nr_strndup(Z_STRVAL_P(file_zv), Z_STRLEN_P(file_zv));
  }

  return file;
}

/*
 * Purpose : Wrapper for Exception::getLine().
 *
 * Params  : 1. The exception to get the line number from. This argument is not
 *              checked in any way, and is assumed to be a valid Exception
 *              object.
 *
 * Returns : The 1-indexed line number, or 0 on error.
 */
static long nr_php_error_exception_line(zval* exception TSRMLS_DC) {
  long line = 0;
  zval* line_zv = nr_php_get_zval_object_property(exception, "line");

  /*
   * All scalar types can be coerced to IS_LONG.
   */
  if (nr_php_is_zval_valid_scalar(line_zv)) {
    convert_to_long(line_zv);
    line = Z_LVAL_P(line_zv);
  }

  return line;
}

/*
 * Purpose : Extract a useful message from an exception object.
 *
 * Params  : 1. The exception to get a message from. This argument is not
 *              checked in any way, and is assumed to be a valid Exception
 *              object.
 *
 * Returns : A NULL terminated string containing the message, which the caller
 *           will need to free, or NULL if no message could be extracted.
 */
static char* nr_php_error_exception_message(zval* exception TSRMLS_DC) {
  zval* message_zv
      = nr_php_get_zval_base_exception_property(exception, "message");
  char* message = NULL;

  if (nr_php_is_zval_valid_string(message_zv)) {
    message = nr_strndup(Z_STRVAL_P(message_zv), Z_STRLEN_P(message_zv));
  }

  return message;
}

const char* nr_php_error_get_type_string(int type) {
  /* NOTE: PHP 7 makes E_STRICT irrelevant, reclassifying most of the errors as
   * proper warnings, notices or E_DEPRECATED:
   * https://wiki.php.net/rfc/reclassify_e_strict The E_STRICT constant will be
   * retained for better compatibility, it will simply no longer have meaning in
   * PHP 7. While PHP 7 was backward compatible, PHP 8 does not use E_STRICT.
   */

  /* Note:
   * With PHP7.4+ we should never actually be getting E_ERROR, or
   * E_RECOVERABLE_ERROR here. Both are fatal errors and are handled by the
   * agent's uncaught exceptions logic (unless E_RECOVERABLE_ERROR in which case
   * there is no error to see)
   */
  switch (type) {
    case E_ERROR: /* 1 */
      return "E_ERROR";
    case E_WARNING: /* 2 */
      return "E_WARNING";
    case E_PARSE: /* 4 */
      return "E_PARSE";
    case E_NOTICE: /* 8 */
      return "E_NOTICE";
    case E_CORE_ERROR: /* 16 */
      return "E_CORE_ERROR";
    case E_CORE_WARNING: /* 32 */
      return "E_CORE_WARNING";
    case E_COMPILE_ERROR: /* 64 */
      return "E_COMPILE_ERROR";
    case E_COMPILE_WARNING: /* 128 */
      return "E_COMPILE_WARNING";
    case E_USER_ERROR: /* 256 */
      return "E_USER_ERROR";
    case E_USER_WARNING: /* 512 */
      return "E_USER_WARNING";
    case E_USER_NOTICE: /* 1024 */
      return "E_USER_NOTICE";
    case E_STRICT: /* 2048 */
      return "E_STRICT";
    case E_RECOVERABLE_ERROR: /* 4096 */
      return "E_RECOVERABLE_ERROR";
    case E_DEPRECATED: /* 8192 */
      return "E_DEPRECATED";
    case E_USER_DEPRECATED: /* 16348 */
      return "E_USER_DEPRECATED";
    default:
      return "Error";
  }
}

static int nr_php_should_record_error(int type, const char* format TSRMLS_DC) {
  int errprio;

  if (0 == (EG(error_reporting) & type)) {
    return 0;
  }

  /*
   * Note: The sense of this check is reversed compared to the error_reporting
   * setting.
   */
  if (0 != (NRINI(ignore_errors) & type)) {
    return 0;
  }

  /*
   * Exceptions should only be recorded through our exception handler so that we
   * don't get stack traces with parameters.  Since our exception handler
   * creates an error (to mimic not having an exception handler), this
   * conditional will help us prevent double capture once we start recording
   * more than one error per transaction.
   *
   * Note:  The format string comparison is a fragile check:  This "Uncaught"
   * string is not guaranteed in the PHP runtime.  If there was a better way to
   * detect uncaught exceptions we would do so.  To reduce the chance that this
   * early exit triggers erroneously, we check for the exception error type.
   *
   * In PHP 8.0+, this is no longer a format string so we now omit the %s in the
   * check.
   */
  if ((E_ERROR == type) && (0 == nr_strnicmp(format, NR_PSTR("Uncaught")))) {
    return 0;
  }

  /*
   * For a the following error types:
   * E_WARNING || E_CORE_WARNING || E_COMPILE_WARNING || E_USER_WARNING
   * PHP triggers an exception if EH_THROW is toggled on and then immediately
   * returns after throwing the exception. PHP 7 additionally triggers an
   * exception for E_RECOVERABLE_ERROR. See for more info:
   * https://github.com/php/php-src/blob/master/main/main.c In that case, we
   * should not handle it, but we should exit and let the exception handler
   * deal with it; otherwise, we could record an error even if an exception is
   * caught.
   */
#if ZEND_MODULE_API_NO < ZEND_8_0_X_API_NO
#define E_ERRORS_THROWING_EXCEPTIONS                               \
  (E_WARNING | E_CORE_WARNING | E_COMPILE_WARNING | E_USER_WARNING \
   | E_RECOVERABLE_ERROR)
#else
#define E_ERRORS_THROWING_EXCEPTIONS \
  (E_WARNING | E_CORE_WARNING | E_COMPILE_WARNING | E_USER_WARNING)
#endif

#define E_THROWS_EXCEPTION(e) ((E_ERRORS_THROWING_EXCEPTIONS & e) == e)

  if (EG(error_handling) == EH_THROW && E_THROWS_EXCEPTION(type)) {
    // let the exception handler deal with this error
    return 0;
  }

  errprio = nr_php_error_get_priority(type);

  if (0 == errprio) {
    return 0;
  }
  if (NR_SUCCESS != nr_txn_record_error_worthy(NRPRG(txn), errprio)) {
    return 0;
  }

  return 1;
}

#if ZEND_MODULE_API_NO >= ZEND_8_1_X_API_NO
/*
 * The error_filename and error_lineno locate the error. They are part of the
 * recorded error message because the stack trace does not include the frame
 * that the executor is in.
 */
void nr_php_error_cb(int type,
                     zend_string* error_filename,
                     uint error_lineno,
                     zend_string* message) {
#elif ZEND_MODULE_API_NO == ZEND_8_0_X_API_NO
void nr_php_error_cb(int type,
                     const char* error_filename,
                     uint error_lineno,
                     zend_string* message) {
#else
void nr_php_error_cb(int type,
                     const char* error_filename,
                     uint error_lineno,
                     const char* format,
                     va_list args) {
#endif /* PHP >= 8.1 */
  TSRMLS_FETCH();
  char* stack_json = NULL;
  const char* errclass = NULL;
  char* msg = NULL;
  char* file = NULL;
  char* klass = NULL;
  char* error_message = NULL;

#if ZEND_MODULE_API_NO < ZEND_8_0_X_API_NO
  if (nr_php_should_record_error(type, format TSRMLS_CC)) {
    va_list args2;
    int len;

    va_copy(args2, args);
    len = vasprintf(&msg, format, args2);
    msg[len] = '\0';

#else
  /*
   * In PHP 8.0+, the type is OR'ed with the new E_DONT_BAIL error value. None
   * of our existing routines can handle this addition so we work on a copy
   * with it removed. The original type must still be passed through to PHP's
   * error handler, which bails out on a fatal error unless E_DONT_BAIL is set.
   */
  int orig_type = type;

  type = type & ~E_DONT_BAIL;
  if (nr_php_should_record_error(type, ZSTR_VAL(message))) {
    msg = nr_strdup(ZSTR_VAL(message));

#endif /* PHP < 8.0 */

    stack_json = nr_php_backtrace_to_json(0 TSRMLS_CC);
    errclass = nr_php_error_get_type_string(type);

#if ZEND_MODULE_API_NO < ZEND_8_1_X_API_NO
    file = nr_strdup(error_filename);
#else
    if (NULL != error_filename) {
      file = nr_strndup(ZSTR_VAL(error_filename), ZSTR_LEN(error_filename));
    }
#endif

    /*
     * The format follows the one used for exceptions in
     * nr_php_error_record_exception().
     */
    if ((NULL != file) && ('\0' != file[0]) && (0 != error_lineno)) {
      if (NULL != msg) {
        error_message = nr_formatf("PHP Error '%s' with message '%s' in %s:%ld",
                                   errclass, msg, file, (long)error_lineno);
      } else {
        error_message = nr_formatf("PHP Error '%s' in %s:%ld", errclass, file,
                                   (long)error_lineno);
      }
    } else if (NULL != msg) {
      error_message
          = nr_formatf("PHP Error '%s' with message '%s'", errclass, msg);
    } else {
      error_message = nr_formatf("PHP Error '%s'", errclass);
    }
    nr_txn_record_error(NRPRG(txn), nr_php_error_get_priority(type), true,
                        error_message, errclass, stack_json);

    /*
     * Error Fingerprinting Callback
     */
    if (is_error_callback_set()) {
      klass = nr_strdup(errclass);

      nr_php_error_call_error_group_callback(NRPRG(txn), klass, msg, file,
                                             stack_json);

      nr_free(klass);
    }
    nr_free(error_message);
    nr_free(file);
    nr_free(msg);
    nr_free(stack_json);
  }
  /*
   * Call through to the actual error handler.
   */
  if (0 != NR_PHP_PROCESS_GLOBALS(orig_error_cb)) {
#if ZEND_MODULE_API_NO < ZEND_8_0_X_API_NO
    NR_PHP_PROCESS_GLOBALS(orig_error_cb)
    (type, error_filename, error_lineno, format, args);
#else
    NR_PHP_PROCESS_GLOBALS(orig_error_cb)
    (orig_type, error_filename, error_lineno, message);
#endif /* PHP < 8.0 */
  }
}

nr_status_t nr_php_error_record_exception(nrtxn_t* txn,
                                          zval* exception,
                                          int priority,
                                          bool add_to_current_segment,
                                          const char* prefix,
                                          zend_llist* filters TSRMLS_DC) {
  zend_class_entry* ce;
  char* error_message = NULL;
  char* file;
  char* klass = NULL;
  long line;
  char* message;
  char* stack_json;
  zval* stack_trace;

  if ((NULL == txn)
      || (0 == nr_php_error_zval_is_exception(exception TSRMLS_CC))) {
    return NR_FAILURE;
  }

  if (filters) {
    nr_php_exception_action_t action;

    action = nr_php_exception_filters_apply(filters, exception TSRMLS_CC);
    if (NR_PHP_EXCEPTION_FILTER_IGNORE == action) {
      return NR_SUCCESS;
    }
  }

  if (NULL == prefix) {
    prefix = "Exception ";
  }

  ce = Z_OBJCE_P(exception);
  file = nr_php_error_exception_file(exception TSRMLS_CC);
  klass = nr_strndup(ZEND_STRING_VALUE(ce->name), ZEND_STRING_LEN(ce->name));
  line = nr_php_error_exception_line(exception TSRMLS_CC);
  message = nr_php_error_exception_message(exception TSRMLS_CC);
  stack_trace = nr_php_error_exception_stack_trace(exception TSRMLS_CC);
  stack_json = nr_php_backtrace_to_json(stack_trace TSRMLS_CC);

  /*
   * We could do a single malloc and build the string up from its constituent
   * parts below, but that requires us to calculate the maximum possible length
   * of the error message. I'd prefer to just do one allocation and be done
   * with it via a tree of asprintfs, as ugly as it is.
   *
   * The formats below originally came from newrelic_notice_error, except that
   * the prefix there was hardcoded to "Exception ". (The prefix is settable so
   * that we can distinguish in APM between uncaught and noticed exceptions,
   * which we want to display differently.)
   */
  if (file && line) {
    if (message) {
      error_message = nr_formatf("%s'%s' with message '%s' in %s:%ld", prefix,
                                 klass, message, file, line);
    } else {
      error_message = nr_formatf("%s'%s' in %s:%ld", prefix, klass, file, line);
    }
  } else if (message) {
    error_message
        = nr_formatf("%s'%s' with message '%s'", prefix, klass, message);
  } else {
    error_message = nr_formatf("%s'%s'", prefix, klass);
  }

  /*
   * Error Fingerprinting Callback
   */
  if (is_error_callback_set()) {
    nr_php_error_call_error_group_callback(txn, klass, message, file,
                                           stack_json);
  }

  nr_txn_record_error(NRPRG(txn), priority, add_to_current_segment,
                      error_message, klass, stack_json);

  nr_free(error_message);
  nr_free(file);
  nr_free(klass);
  nr_free(message);
  nr_free(stack_json);
  if (stack_trace) {
    Z_TRY_DELREF_P(stack_trace);
  }

  return NR_SUCCESS;
}

nr_status_t nr_php_error_record_exception_segment(nrtxn_t* txn,
                                                  zval* exception,
                                                  zend_llist* filters
                                                      TSRMLS_DC) {
  char* klass = NULL;
  char* error_message = NULL;
  char* file = NULL;
  char* message = NULL;
  char* prefix = "Uncaught exception ";
  long line = 0;
  zend_class_entry* ce = NULL;
  zval* zend_err_message = NULL;
  zval* zend_err_file = NULL;
  zval* zend_err_line = NULL;

  if ((NULL == txn)
      || (0 == nr_php_error_zval_is_exception(exception TSRMLS_CC))) {
    return NR_FAILURE;
  }

  if (filters) {
    nr_php_exception_action_t action;

    action = nr_php_exception_filters_apply(filters, exception TSRMLS_CC);
    if (NR_PHP_EXCEPTION_FILTER_IGNORE == action) {
      return NR_SUCCESS;
    }
  }

  ce = Z_OBJCE_P(exception);
  klass = nr_strndup(ZEND_STRING_VALUE(ce->name), ZEND_STRING_LEN(ce->name));
  zend_err_file = nr_php_get_zval_object_property(exception, "file" TSRMLS_CC);
  file = nr_strndup(Z_STRVAL_P(zend_err_file), Z_STRLEN_P(zend_err_file));
  zend_err_message
      = nr_php_get_zval_object_property(exception, "message" TSRMLS_CC);
  message
      = nr_strndup(Z_STRVAL_P(zend_err_message), Z_STRLEN_P(zend_err_message));
  zend_err_line = nr_php_get_zval_object_property(exception, "line" TSRMLS_CC);
  line = (long)Z_LVAL_P(zend_err_line);

  if (file && line) {
    if (message) {
      error_message = nr_formatf("%s'%s' with message '%s' in %s:%ld", prefix,
                                 klass, message, file, line);
    } else {
      error_message = nr_formatf("%s'%s' in %s:%ld", prefix, klass, file, line);
    }
  } else if (message) {
    error_message
        = nr_formatf("%s'%s' with message '%s'", prefix, klass, message);
  } else {
    error_message = nr_formatf("%s'%s'", prefix, klass);
  }

  nr_segment_record_exception(nr_txn_get_current_segment_txn_context(txn),
                              error_message, klass);

  nr_free(file);
  nr_free(error_message);
  nr_free(klass);
  nr_free(message);

  return NR_SUCCESS;
}

int nr_php_error_zval_is_exception(zval* zv TSRMLS_DC) {
  return nr_php_object_instanceof_class(zv, "Throwable" TSRMLS_CC);
}

bool nr_php_is_exit_exception(zend_object* exception) {
  if (NULL == exception) {
    return false;
  }
#if ZEND_MODULE_API_NO >= ZEND_8_1_X_API_NO /* PHP 8.1+ */
  return zend_is_unwind_exit(exception) || zend_is_graceful_exit(exception);
#elif ZEND_MODULE_API_NO >= ZEND_8_0_X_API_NO /* PHP 8.0 */
  return zend_is_unwind_exit(exception);
#else
  return false;
#endif
}
