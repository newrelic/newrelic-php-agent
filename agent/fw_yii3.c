/*
 * Copyright 2020 New Relic Corporation. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */
#include "php_agent.h"
#include "php_call.h"
#include "php_user_instrument.h"
#include "php_error.h"
#include "php_execute.h"
#include "php_wrapper.h"
#include "fw_hooks.h"
#include "fw_support.h"
#include "util_logging.h"
#include "util_memory.h"
#include "util_strings.h"

/*
 * There isn't a single package name associated with yii3, nor is there
 * a ubiquitous package whose version nicely lines up to yield the
 * version 3. Instead, we use the package yii-runner.
 */
#define PHP_PACKAGE_NAME "yiisoft/yii-runner"

void nr_yii3_name_transaction_from_matched_route(bool ok_to_overwrite, NR_EXECUTE_PROTO TSRMLS_DC) {
  char* transaction_name = NULL;
  zval* route_zval = NULL;
  zval* route_name = NULL;
  zval* route_data_arg = NULL;
  int name_len;
  nr_txn_assignment_t overwrite_type = ok_to_overwrite ? NR_OK_TO_OVERWRITE : NR_NOT_OK_TO_OVERWRITE;

  route_zval = nr_php_arg_get(1, NR_EXECUTE_ORIG_ARGS TSRMLS_CC);
  if (nr_php_is_zval_valid_object(route_zval)) {
    
    route_data_arg = nr_php_zval_alloc();
    nr_php_zval_str(route_data_arg, "name");
    route_name = nr_php_call(route_zval, "getData", route_data_arg);

    if (nr_php_is_zval_non_empty_string(route_name)) {
      name_len = Z_STRLEN_P(route_name);
      transaction_name = nr_strndup(Z_STRVAL_P(route_name), name_len);
      nr_txn_set_path("Yii3", NRPRG(txn), transaction_name, NR_PATH_TYPE_ACTION,
                      overwrite_type);
    }

    nr_php_zval_free(&route_name);
    nr_php_zval_free(&route_data_arg);
  }

  nr_php_arg_release(&route_zval);
  nr_free(transaction_name);
}
/*
 * Yii3: we intercept RouteCollection::getRoute to name the transaction
 * after the route.
 */
NR_PHP_WRAPPER(nr_yii3_matching_route_success) {
  NR_UNUSED_SPECIALFN;
  (void)wraprec;
  NR_PHP_WRAPPER_REQUIRE_FRAMEWORK(NR_FW_YII3);

  nr_yii3_name_transaction_from_matched_route(false, NR_EXECUTE_ORIG_ARGS);
}
NR_PHP_WRAPPER_END

NR_PHP_WRAPPER(nr_yii3_matching_route_failure) {
  NR_UNUSED_SPECIALFN;
  (void)wraprec;
  NR_PHP_WRAPPER_REQUIRE_FRAMEWORK(NR_FW_YII3);

  nr_yii3_name_transaction_from_matched_route(true, NR_EXECUTE_ORIG_ARGS);
}
NR_PHP_WRAPPER_END


NR_PHP_WRAPPER(nr_yii3_error_handler_wrapper) {
  zval* exception = NULL;

  NR_UNUSED_SPECIALFN;
  (void)wraprec;

  NR_PHP_WRAPPER_REQUIRE_FRAMEWORK(NR_FW_YII3);

  exception = nr_php_arg_get(1, NR_EXECUTE_ORIG_ARGS TSRMLS_CC);
  if (!nr_php_is_zval_valid_object(exception)) {
    nrl_verbosedebug(NRL_FRAMEWORK, "%s: exception is NULL or not an object",
                     __func__);
    goto end;
  }

  if (NR_SUCCESS
      != nr_php_error_record_exception(
          NRPRG(txn), exception, nr_php_error_get_priority(E_ERROR), true,
          "Uncaught exception ", &NRPRG_SHARED(exception_filters) TSRMLS_CC)) {
    nrl_verbosedebug(NRL_FRAMEWORK, "%s: unable to record exception", __func__);
  }

end:
  nr_php_arg_release(&exception);
}
NR_PHP_WRAPPER_END

/*
 * Enable Yii3 instrumentation.
 */
void nr_yii3_enable(TSRMLS_D) {
#if ZEND_MODULE_API_NO >= ZEND_8_0_X_API_NO \
    && !defined OVERWRITE_ZEND_EXECUTE_DATA
  nr_php_wrap_user_function_before_after_clean(
      NR_PSTR("Yiisoft\\Router\\MatchingResult::fromSuccess"),
      NULL, nr_yii3_matching_route_success, NULL);

  if (!NRINI(ignore_framework_error_exception_handler)) {
    nr_php_wrap_user_function(
        NR_PSTR("Yiisoft\\ErrorHandler\\Factory\\"
                "ThrowableResponseFactory::create"),
        nr_yii3_error_handler_wrapper TSRMLS_CC);
  }

  if (NRINI(vulnerability_management_package_detection_enabled)) {
    nr_txn_add_php_package(NRPRG(txn), PHP_PACKAGE_NAME,
                           PHP_PACKAGE_VERSION_UNKNOWN);
  }

  nr_txn_suggest_package_supportability_metric(NRPRG(txn), PHP_PACKAGE_NAME,
                                               PHP_PACKAGE_VERSION_UNKNOWN);
#endif //OAPI
}
