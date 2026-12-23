/*
 * Copyright 2020 New Relic Corporation. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * This files handles the termination that happens once per request.
 */
#include "php_agent.h"
#include "php_curl_md.h"
#include "php_error.h"
#include "php_fibers.h"
#include "php_frankenphp.h"
#include "php_globals.h"
#include "php_user_instrument.h"
#include "php_user_instrument_wraprec_hashmap.h"
#include "php_wrapper.h"
#include "php_mysqli.h"
#include "php_oci.h"
#include "php_pdo.h"
#include "php_pgsql.h"
#include "util_logging.h"
#include "util_syscalls.h"
#include "lib_guzzle4.h"

#ifdef TAGS
void zm_deactivate_newrelic(void); /* ctags landing pad only */
#endif

/*
 * This function is invoked by the Zend Engine during request shutdown. At the
 * point this is called, the Zend Engine has already called all shutdown
 * functions registered with register_shutdown_function(), called all
 * destructors for objects that were unreachable from the global scope, and
 * flushed all output buffers.
 *
 * In spite of the above, note that it _is_ possible for further PHP code to be
 * executed after this function is called: the executor is still running, and
 * other extensions may execute PHP functions or code from their shutdown
 * functions. This most commonly manifests if a custom session handler is in
 * use: in a normal PHP environment, shutdown functions are run in alphabetical
 * order, so a callable or object registered with session_set_save_handler()
 * may still be executed after us.
 *
 * More specifically, you should be very careful destroying state in this
 * function: if userland instrumentation relies on that state, you should
 * assume that it needs to survive this function.
 */
PHP_RSHUTDOWN_FUNCTION(newrelic) {
  (void)type;
  (void)module_number;

  nrl_verbosedebug(NRL_INIT, "RSHUTDOWN processing started");

#if ZEND_MODULE_API_NO >= ZEND_8_1_X_API_NO
  // Set the fiber_globals pointer to NULL to prevent trying to access the
  // fiber-specific global values when freeing below. Fiber globals are free'd
  // separately in a dedicated function called in nr_php_post_deactivate.
  NRPRG(fiber_globals) = NULL;
#endif

  /* nr_php_txn_shutdown will check for a NULL transaction. */
  nr_php_txn_shutdown(TSRMLS_C);

  /*
   * Release the error group callback here, not in post-deactivate: the
   * executor shuts down between the two and frees the objects it refers to.
   */
  nr_php_error_release_error_group_callback();

  nr_guzzle4_rshutdown(TSRMLS_C);
  nr_curl_rshutdown(TSRMLS_C);
  nr_php_mysqli_rshutdown();
#ifdef ZTS
  nr_php_frankenphp_rshutdown();
#endif

  nrl_verbosedebug(NRL_INIT, "RSHUTDOWN processing done");

  return SUCCESS;
}

/*
 * When the php-fpm master isn't root, opcache.preload runs the preload script
 * as a request in the master itself (opcache.preload_user applies only to a
 * root master). The agent opens the daemon connection in that request, after
 * MINIT closed it, and every worker that the master forks afterwards would
 * inherit it. The master serves no other request, so close the connection
 * when the preload request ends.
 */
static void nr_php_close_daemon_connection_after_preload(void) {
  if (0 == NR_PHP_PROCESS_GLOBALS(fpm_minit_pid)
      || nr_getpid() != NR_PHP_PROCESS_GLOBALS(fpm_minit_pid)) {
    return;
  }

  nrl_debug(NRL_DAEMON,
            "closing the daemon connection after a request in the php-fpm "
            "master, so that its workers don't inherit it");
  nr_agent_close_daemon_connection();
}

/*
 * This function is invoked by the Zend Engine during the post-RSHUTDOWN phase
 * via zend_post_deactivate_modules(). Between the RSHUTDOWN function above and
 * this function, the following things have happened:
 *
 * 1. The output subsystem has been completely shut down.
 * 2. The names of the registered shutdown functions have been freed.
 * 3. Superglobals have been destroyed.
 * 4. Request globals have been destroyed. In spite of the name, this only
 *    covers a handful of internal globals: most notably, the last error
 *    message and file, and the temporary directory.
 * 5. The executor has been shut down, and request-scoped INI settings have
 *    been destroyed.
 *
 * The most important takeaway here is that nothing within
 * nr_php_post_deactivate() can touch the per-request executor state. You can't
 * access anything in EG(current_execute_data), and you can't execute PHP code.
 * You can, however, clean up whatever needs cleaning up, end the transaction
 * and send data to the daemon.
 */
int nr_php_post_deactivate(void) {
  TSRMLS_FETCH();

  nrl_verbosedebug(NRL_INIT, "post-deactivate processing started");

#if ZEND_MODULE_API_NO >= ZEND_8_1_X_API_NO
  // Set the fiber_globals pointer to NULL to prevent trying to access the
  // fiber-specific global values when freeing below. Fiber globals are free'd
  // separately in a dedicated function.
  NRPRG(fiber_globals) = NULL;
#endif

  /*
   * PHP 7 has a singleton trampoline op array that is used for the life of an
   * executor (which, in non-ZTS mode, is the life of the process). We need to
   * ensure that it goes back to having a NULL wraprec, lest we accidentally try
   * to dereference a transient wraprec that is about to be destroyed.
   *
   * For PHP 7.4+ we are not using the op_array for wraprecs
   */
#if ZEND_MODULE_API_NO < ZEND_7_4_X_API_NO
  EG(trampoline).op_array.reserved[NR_PHP_PROCESS_GLOBALS(zend_offset)] = NULL;
#endif
  /*
   * End the txn before we clean up all the globals it might need.
   */
  if (nrlikely(0 != NRPRG(txn))) {
    (void)nr_php_txn_end(0, 1 TSRMLS_CC);
  }

  nr_php_close_daemon_connection_after_preload();

  nr_php_remove_transient_user_instrumentation();

#ifdef ZTS
  /* ZTS: destroy per-request hashmaps. Non-ZTS hashmaps persist to MSHUTDOWN. */
  nr_php_user_instrument_wraprec_hashmap_destroy();
  nrl_verbosedebug(NRL_INSTRUMENT, "%s: destroyed wraprec hashmaps", __func__);
#endif

  nr_php_exception_filters_destroy(&NRPRG_SHARED(exception_filters));

  nr_matcher_destroy(&NRPRG_SHARED(wordpress_plugin_matcher));
  nr_matcher_destroy(&NRPRG_SHARED(wordpress_core_matcher));
  nr_matcher_destroy(&NRPRG_SHARED(wordpress_theme_matcher));
  nr_hashmap_destroy(&NRPRG_SHARED(wordpress_file_metadata));
  nr_hashmap_destroy(&NRPRG_SHARED(wordpress_clean_tag_cache));

  nr_free(NRPRG_CTX(mysql_last_conn));
  nr_free(NRPRG_CTX(pgsql_last_conn));
  nr_hashmap_destroy(&NRPRG_CTX(datastore_connections));
#if ZEND_MODULE_API_NO >= ZEND_8_1_X_API_NO
  /*
   * Only here: the engine has freed its objects and dropped its weak
   * references by now, and no weak reference call is made.
   */
  nr_php_objtable_destroy(&NRPRG_SHARED(pgsql_instances));
  nr_php_objtable_destroy(&NRPRG_SHARED(pgsql_statements));
  nr_php_pgsql_default_statements_destroy();
#endif
#if ZEND_MODULE_API_NO >= ZEND_8_0_X_API_NO
  nr_php_objtable_destroy(&NRPRG_SHARED(predis_instances));
#endif
  nr_php_objtable_destroy(&NRPRG_SHARED(pdo_options));
  nr_php_oci_statements_destroy();
#if ZEND_MODULE_API_NO >= ZEND_8_0_X_API_NO
  nr_php_objtable_destroy(&NRPRG_SHARED(mysqli_statement_sql));
#endif
  nr_php_mysqli_links_destroy();
#if ZEND_MODULE_API_NO >= ZEND_8_0_X_API_NO \
    && !defined OVERWRITE_ZEND_EXECUTE_DATA
  /*
   * Pre-OAPI, this variables were kept on the call stack and
   * therefore had no need to be in an nr_stack
   */
  nr_stack_destroy_fields(&NRPRG_CTX(wordpress_tags));
  nr_stack_destroy_fields(&NRPRG_CTX(wordpress_tag_states));
  nr_stack_destroy_fields(&NRPRG_CTX(drupal_invoke_all_hooks));
  nr_stack_destroy_fields(&NRPRG_CTX(drupal_invoke_all_states));
#endif

#if ZEND_MODULE_API_NO >= ZEND_8_0_X_API_NO \
    && !defined OVERWRITE_ZEND_EXECUTE_DATA
  nr_stack_destroy_fields(&NRPRG_CTX(predis_ctxs));
#else
  nr_free(NRPRG_CTX(predis_ctx));
#endif /* OAPI */
  nr_php_objtable_destroy(&NRPRG_CTX(predis_command_starts));

#if ZEND_MODULE_API_NO >= ZEND_7_4_X_API_NO
  nr_php_reset_user_instrumentation();
#else
  nr_vector_destroy(&NRPRG_SHARED(user_function_wrappers));
#endif

  NRPRG_SHARED(cufa_callback) = NULL;

  NRPRG_SHARED(current_framework) = NR_FW_UNSET;
  NRPRG_SHARED(laravel_app_instrumented) = false;
#if ZEND_MODULE_API_NO >= ZEND_8_0_X_API_NO \
    && !defined OVERWRITE_ZEND_EXECUTE_DATA
  NRPRG_CTX(drupal_http_request_segment) = NULL;
#endif

#if ZEND_MODULE_API_NO >= ZEND_8_1_X_API_NO
  nr_fiber_destroy_global_hashmap(&NRPRG(fiber_globals_map));
#endif

  nrl_verbosedebug(NRL_INIT, "post-deactivate processing done");
  return SUCCESS;
}
