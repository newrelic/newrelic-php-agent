/*
 * Copyright 2022 New Relic Corporation. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 *
 * This file handles the initialization that happens once per module load.
 */
#include "php_agent.h"

#include <dlfcn.h>
#include <signal.h>

#include <Zend/zend_exceptions.h>

#include "php_api_distributed_trace.h"
#include "php_environment.h"
#include "php_error.h"
#include "php_execute.h"
#include "php_extension.h"
#include "php_fibers.h"
#include "php_globals.h"
#include "php_header.h"
#include "php_hooks.h"
#include "php_internal_instrument.h"
#include "php_observer.h"
#include "php_samplers.h"
#include "php_txn.h"
#include "php_user_instrument.h"
#include "php_user_instrument_wraprec_hashmap.h"
#include "php_vm.h"
#include "php_wrapper.h"
#include "lib_guzzle4.h"
#include "lib_guzzle6.h"
#include "nr_agent.h"
#include "nr_app.h"
#include "nr_banner.h"
#include "nr_daemon_spawn.h"
#include "util_logging.h"
#include "util_memory.h"
#include "util_signals.h"
#include "util_strings.h"
#include "util_syscalls.h"
#include "util_threads.h"

/*
 * Observer API functionality was added with PHP 8.0.
 *
 * The Observer API provide function handlers that trigger on every userland
 * function begin and end.  The handlers provide all zend_execute_data and the
 * end handler provides the return value pointer. The previous way to hook into
 * PHP was via zend_execute_ex which will hook all userland function calls with
 * significant overhead for doing the call. However, depending on user stack
 * size settings, it could potentially generate an extremely deep call stack in
 * PHP because zend_execute_ex limits stack size to whatever user settings
 * are. Observer API bypasses the stack overflow issue that an agent could run
 * into when intercepting userland calls.  Additionally, with PHP 8.0, JIT
 * optimizations could optimize out a call to zend_execute_ex and the agent
 * would not be able to overwite that call properly as the agent wouldn't have
 * access to the JITed information.  This could lead to segfaults and caused PHP
 * to decide to disable JIT when detecting extensions that overwrote
 * zend_execute_ex.
 *
 * It only provides ZEND_USER_FUNCTIONS yet as it was assumed mechanisms already
 * exist to monitor internal functions by overwriting internal function
 * handlers.  This will be included in PHP 8.2: Registered
 * zend_observer_fcall_init handlers are now also called for internal functions.
 *
 * Without overwriting the execute function and therefore being responsible for
 * continuing the execution of ALL functions that we intercepted,  the agent is
 * provided zend_execute_data on each function start/end and is then able to use
 * it with our currently existing logic and instrumentation.
 */

#if ZEND_MODULE_API_NO >= ZEND_8_0_X_API_NO /* PHP8+ */
/*
 * Register the begin and end function handlers with the Observer API.
 */
static zend_observer_fcall_handlers nr_php_fcall_register_handlers(
    zend_execute_data* execute_data) {
  zend_observer_fcall_handlers handlers = {NULL, NULL};
  nruserfn_t* wr = NULL;
  if (NULL == execute_data) {
    return handlers;
  }
  if ((NULL == execute_data->func)
      || (ZEND_INTERNAL_FUNCTION == execute_data->func->type)) {
    return handlers;
  }

  if (nrunlikely(0 == NR_PHP_PROCESS_GLOBALS(enabled))) {
    // This should not happen - fcall_init callback is registered in MINIT,
    // which does not execute if agent is globally disabled. Regardless of the
    // unlikelihood, agent should not instrument anything when it is disabled.
    return handlers;
  }

  if (0 == NRINI(enabled)) {
    // Agent is globally enabled but disabled for this PHP request. In this
    // case the agent should not do anything during this PHP request. This
    // is safe because Zend caches whatever handlers returned here for the
    // current PHP request only. New PHP request gets a fresh cache without
    // inheriting anything from the previous request, i.e. fcall_init callback
    // will be called again.
    return handlers;
  }

  if (nrunlikely(NR_PHP_PROCESS_GLOBALS(special_flags).show_executes)) {
    nr_php_show_exec("observe", execute_data, NULL);
  }

  if (OP_ARRAY_IS_A_FILE(NR_OP_ARRAY)) {
    /*
     * Let's get the framework info.
     */
    nr_php_execute_file(NR_OP_ARRAY, execute_data, NULL TSRMLS_CC);
    return handlers;
  }

  // The function cache slots are not available if the function is a trampoline
  if (execute_data->func->op_array.fn_flags & ZEND_ACC_CALL_VIA_TRAMPOLINE) {
    if (nrl_should_print(NRL_VERBOSEDEBUG, NRL_INSTRUMENT)) {
      char* name = nr_php_function_debug_name(execute_data->func);
      nrl_verbosedebug(NRL_INSTRUMENT, "%s - %s is a trampoline function",
                       __func__, NRSAFESTR(name));
      nr_free(name);
    }
    return handlers;
  }

  // clang-format off
  wr = ZEND_OP_ARRAY_EXTENSION(NR_OP_ARRAY, NR_PHP_PROCESS_GLOBALS(op_array_extension_handle));
  if (NULL == wr) {
    zend_string* func_name = NR_OP_ARRAY->function_name;
    zend_string* scope_name = OP_ARRAY_IS_A_METHOD(NR_OP_ARRAY) ? NR_OP_ARRAY->scope->name : NULL;
    wr = nr_php_user_instrument_wraprec_hashmap_get(func_name, scope_name);
    // store the wraprec in the op_array extension for the duration of the request for later lookup
    ZEND_OP_ARRAY_EXTENSION(NR_OP_ARRAY, NR_PHP_PROCESS_GLOBALS(op_array_extension_handle)) = wr;
  } else if (NR_USERFN_T_MAGIC == wr->magic) {
    if (nrl_should_print(NRL_VERBOSEDEBUG, NRL_INSTRUMENT)) {
      nrl_verbosedebug(NRL_INSTRUMENT, "%s - wraprec already installed", __func__);
    }
  } else {
    if (nrl_should_print(NRL_VERBOSEDEBUG, NRL_INSTRUMENT)) {
      nrl_verbosedebug(NRL_INSTRUMENT, "%s - wraprec is invalid", __func__);
    }
    wr = NULL;
  }

  // use default handlers for all user functions
  handlers.begin = nr_php_observer_fcall_begin;
  handlers.end = nr_php_observer_fcall_end;

  // override default handlers with wraprec's custom handlers - all or nothing,
  // because the default begin and end handlers work as a pair
  if (NULL != wr && NULL != wr->fcall_handlers.begin && NULL != wr->fcall_handlers.end) {
    handlers.begin = wr->fcall_handlers.begin;
    handlers.end = wr->fcall_handlers.end;
  }
  return handlers;
  // clang-format on
}

#if ZEND_MODULE_API_NO > ZEND_8_0_X_API_NO /* PHP8.1+ */

#define NR_FIBER_USED_CREATE_METRIC                    \
  if (NULL != NRPRG(txn)) {                            \
    nrm_force_add(NRPRG(txn)->unscoped_metrics,        \
                  "Supportability/PHP/Fiber/used", 0); \
  }

static void nr_fiber_disable(zend_fiber_context* fiber_context) {
  if (nrunlikely(NR_PHP_PROCESS_GLOBALS(special_flags).show_fibers)) {
    nr_fiber_show_fiber(fiber_context, "init/destroy");
  }
  if (NULL != NRPRG(txn)) {
    /* Fiber init/destroy detected, end and keep the transaction. */
    nrl_verbosedebug(
        NRL_INSTRUMENT,
        "Transaction is truncated because PHP Fiber use is detected.");
    NR_FIBER_USED_CREATE_METRIC
    nr_php_txn_end(0, 0 TSRMLS_CC);
  }
}

static void nr_fiber_switch_disable(zend_fiber_context* from,
                                    zend_fiber_context* to) {
  if (nrunlikely(NR_PHP_PROCESS_GLOBALS(special_flags).show_fibers)) {
    nr_fiber_show_fiber(from, "switch from");
    nr_fiber_show_fiber(to, "switch to");
  }
  if (NULL != NRPRG(txn)) {
    /* Fiber switch detected, end and keep the transaction. */
    nrl_verbosedebug(
        NRL_INSTRUMENT,
        "Transaction is truncated because PHP Fiber use is detected.");
    NR_FIBER_USED_CREATE_METRIC
    nr_php_txn_end(0, 0 TSRMLS_CC);
  }
}

static void nr_fiber_init_observe(zend_fiber_context* zfc) {
  char zfc_key[32];
  NR_FIBER_USED_CREATE_METRIC

  if (NULL == zfc) {
    nrl_warning(
        NRL_AGENT,
        "PHP failed to provide a non-null fiber context needed for a "
        "fiber aware transaction and must therefore end the transaction.");
    nr_php_txn_end(0, 0 TSRMLS_CC);
    return;
  }
  if (nrunlikely(NR_PHP_PROCESS_GLOBALS(special_flags).show_fibers)) {
    nr_fiber_show_fiber(zfc, "init");
  }
  if (NULL == NRPRG(fiber_globals_map)) {
    // initialize the fiber global hashmap if it does not already exist
    if (NR_FAILURE == nr_fiber_init_global_hashmap(&NRPRG(fiber_globals_map))) {
      nrl_warning(
          NRL_AGENT,
          "Failed to initialize the fiber global hashmap needed for a fiber "
          "aware transaction and must therefore end the transaction.");
      nr_php_txn_end(0, 0 TSRMLS_CC);
      return;
    }
  }

  snprintf(zfc_key, sizeof(zfc_key), "%p", zfc);

  // Add the current context to the global hashmap for the new fiber
  if (NR_FAILURE
      == nr_add_fiber_context_to_global_hashmap(
          NRPRG(fiber_globals_map),
          NRPRG(fiber_globals) ? NRPRG(fiber_globals)->ctx_globals
                               : &NRPRG(ctx),
          zfc_key)) {
    nrl_warning(
        NRL_AGENT,
        "Failed to add fiber context to global hashmap for fiber %s needed "
        "for a fiber aware transaction and must therefore end the "
        "transaction.",
        zfc_key);
    nr_php_txn_end(0, 0 TSRMLS_CC);
  }
}

/*
 * Purpose: End the segment of a fiber, if one was started for it and the
 *          transaction it belongs to is still the current one.
 *
 * Params:  1. The context of the fiber.
 *          2. The context globals of the fiber.
 *
 * Notes:   Clears the segment in the globals, so it is ended once.
 */
static void nr_fiber_end_segment(zend_fiber_context* zfc, ctx_globals_t* ctx) {
  nrtxn_t* txn = NRPRG(txn);
  nr_segment_t* segment = NULL;
  zend_fiber* zfc_fiber = NULL;
  zend_function* func = NULL;

  if (NULL == ctx || NULL == ctx->fiber_segment) {
    return;
  }

  segment = ctx->fiber_segment;
  ctx->fiber_segment = NULL;

  if (NULL == txn || ctx->fiber_segment_txn != txn
      || ctx->fiber_segment_txn_start != nr_txn_start_time(txn)) {
    return;
  }

  zfc_fiber = zend_fiber_from_context(zfc);
  if (NULL != zfc_fiber) {
    func = zfc_fiber->fci_cache.function_handler;
  }

  nr_php_fiber_segment_end(segment, func);
}

/*
 * Purpose: Observer for the destruction of a fiber: ends the segment of the
 *          fiber if it is still open and removes the context globals of the
 *          fiber.
 *
 * Params:  1. The context of the fiber.
 *
 * Returns: Void.
 */
static void nr_fiber_destroy_observe(zend_fiber_context* zfc) {
  char zfc_key[32];

  NR_FIBER_USED_CREATE_METRIC

  if (NULL == zfc) {
    nrl_warning(
        NRL_AGENT,
        "PHP failed to provide a non-null fiber context needed for a "
        "fiber aware transaction and must therefore end the transaction.");
    nr_php_txn_end(0, 0 TSRMLS_CC);
    return;
  }

  if (nrunlikely(NR_PHP_PROCESS_GLOBALS(special_flags).show_fibers)) {
    nr_fiber_show_fiber(zfc, "destroy");
  }

  snprintf(zfc_key, sizeof(zfc_key), "%p", zfc);
  if (0 == nr_strcmp(NRPRG_SHARED(fiber_context_string), zfc_key)) {
    // clear the current fiber global ptr if it is the context to be
    // destroyed
    NRPRG(fiber_globals) = NULL;
  }

  /*
   * End the segment of a fiber that never switched out as dead, for example
   * one that is destroyed while it is suspended.
   * nr_fiber_switch_global_context only looks up the globals here.
   */
  {
    fiber_globals_t* fiber_globals_of_zfc = NULL;

    if (NR_SUCCESS
            == nr_fiber_switch_global_context(NRPRG(fiber_globals_map),
                                              &fiber_globals_of_zfc, zfc_key)
        && NULL != fiber_globals_of_zfc) {
      nr_fiber_end_segment(zfc, fiber_globals_of_zfc->ctx_globals);
    }
  }

  // Remove the entry in the fiber global hashmap for this fiber
  if (NR_FAILURE
      == nr_remove_fiber_context_from_global_hashmap(NRPRG(fiber_globals_map),
                                                     zfc_key)) {
    nrl_warning(
        NRL_AGENT,
        "Failed to remove fiber context from global hashmap for fiber %s",
        zfc_key);
  }
}

static inline void nr_fiber_set_contexts(zend_fiber_context* zfc) {
  nrtxn_t* txn = NRPRG(txn);

  /*
   * Directly updating current_async_context to reflect which PHP context we
   * are switching into. This intentionally bypasses nr_txn_set_current_segment
   * because a fiber switch does not start or end a segment — it only moves
   * PHP execution from one already-active context to another. The per-context
   * segment stacks are left untouched.
   *
   * nr_txn_set_current_segment and nr_txn_retire_current_segment also maintain
   * current_async_context as a side effect of segment push/pop. Those functions
   * must remain the owners of current_async_context within a single context.
   * This is the one callsite where the field is written outside that contract,
   * and it is safe here because the stacks themselves are already correct —
   * only the "which context is PHP currently running in" pointer needs
   * updating.
   */

  if (zfc->kind != zend_ce_fiber) {
    /* Context is the Main PHP Process */
    NRPRG_SHARED(current_php_context) = NULL;
    NRPRG_SHARED(fiber_context_string)[0] = '\0';
    if (nrlikely(NULL != txn)) {
      txn->current_async_context = 0;
      txn->current_php_context_idx = 0;
    }
  } else {
    snprintf(NRPRG_SHARED(fiber_context_string),
             sizeof(NRPRG_SHARED(fiber_context_string)), "%p", zfc);
    NRPRG_SHARED(current_php_context) = NRPRG_SHARED(fiber_context_string);
    if (nrlikely(NULL != txn)) {
      txn->current_php_context_idx = nr_string_add(
          txn->trace_strings, NRPRG_SHARED(current_php_context));
      txn->current_async_context = txn->current_php_context_idx;
    }
  }
}

/*
 * Purpose: Update the current segment of a fiber context when a fiber has
 * been suspended.  The php_current_context is context to use.
 *
 * Params:  zend_fiber_context* zfc of the "from" fiber in a switch
 *
 * Returns : Void
 * Note: caller is responsible for:
 *              1) verifying zfc is not NULL.
 *              2) calling this before nr_fiber_set_contexts has been called
 *                so we don't have to calculate the context twice
 *
 * Ensure we don't count fiber suspend time in the segment's exclusive time
 * or duration. In addition to a fiber being able to suspend itself via
 * Fiber::suspend(), since ONLY ONE fiber can run at a time, any fiber that
 * calls another will automatically be marked ZEND_FIBER_STATUS_SUSPENDED.
 *
 * We deliberately only mark suspend_time for the self-suspend case
 * (fiber->caller == NULL). An earlier version handled both cases and got
 * exact timings to subtract from the exclusive time, but the reclaimed suspend
 * time then showed up as an
 * uninstrumented gap on the response time breakdown graph, since PHP is
 * displayed there as a remainder and any unattributed gap makes PHP look
 * like it was missing.
 * The spec says as an alternative to subtracting from exclusive time, an agent
 * MAY choose to subtract blocking, non-actionable times directly from the
 * duration.
 * Those subtractions are done when the metric is generated.
 *
 * To detect self-suspend via Fiber::suspend(), check:
 * 1) the "from" fiber context status is ZEND_FIBER_STATUS_RUNNING
 * 2) the fiber in the "from" fiber context, has a fiber->caller value of
 * NULL

 */
static inline void nr_fiber_handle_fiber_suspend(zend_fiber_context* zfc) {
  nr_segment_t* fiber_segment = NULL;
  zend_fiber* zfc_fiber = NULL;

  if (NULL == NRPRG(txn)) {
    /* nothing to do if the txn is NULL */
    return;
  }
  if (zfc->kind != zend_ce_fiber) {
    /* Context is the Main PHP Process and can't suspend itself and
     * `main` is not a real zend_fiber,
     * so calling zend_fiber_from_context()/reading ->caller on it is reading
     * off a non-Fiber context.
     */
    return;
  }

  if (ZEND_FIBER_STATUS_RUNNING == zfc->status) {
    zfc_fiber = zend_fiber_from_context(zfc);

    if (nrunlikely(NULL == zfc_fiber)) {
      nrl_verbosedebug(
          NRL_INSTRUMENT,
          "PHP Issue: The Fiber associated with %p is unexpectedly NULL.", zfc);
      return;
    }
    if (NULL == zfc_fiber->caller) {
      /* This fiber has suspended itself.*/
      fiber_segment = nr_php_txn_get_current_segment_php_context(NRPRG(txn));

      if (NULL != fiber_segment && 0 == fiber_segment->stop_time) {
        fiber_segment->stop_time = nr_txn_now_rel(NRPRG(txn));
      }
    }
  }
}

/*
 * Purpose: Update the exclusive current segment of a fiber context when a
 * fiber is reanimated (via resume or caller ending or called fiber
 * ending/suspending) after being suspended; the "to" in a switch.
 *
 * Params:  none
 *
 * Returns : Void
 * Note: caller is responsible for:
 *              1) verifying zfc is not NULL.
 *              2) ensuring the "to" fiber is ZEND_FIBER_STATUS_SUSPENDED
 *              3) calling this after nr_fiber_set_contexts has been called
 *                so we don't have to calculate the context twice
 * During a fiber switch, update the exclusive time of a the "to" fiber context
 *
 * The "to" segment's stop_time is nonzero only if
 * nr_fiber_handle_fiber_suspend() marked it as self-suspended on a prior
 * switch; that's the only case suspend_time accumulates here. If stop_time
 * is 0 (see the else branch below), this resume was not preceded by a
 * tracked self-suspend - e.g. it called/resumed a nested fiber instead -
 * and is intentionally left uncorrected (see nr_fiber_handle_fiber_suspend
 * above for why).
 */
static inline void nr_fiber_handle_suspend_time() {
  nr_segment_t* fiber_segment = NULL;
  nrtime_t current_time = 0;
  nrtime_t current_suspend_time = 0;

  if (NULL == NRPRG(txn)) {
    /* nothing to do if the txn is NULL */
    return;
  }

  current_time = nr_txn_now_rel(NRPRG(txn));

  fiber_segment = nr_php_txn_get_current_segment_php_context(NRPRG(txn));

  if (NULL == fiber_segment) {
    return; /* Valid case - ex: will happen if there was a txn stop. */
  }

  /*
    * Check if the stop time was set.
    * if stop_time is 0, this segment was never marked self-suspended.
    */
  if (nrlikely(0 != fiber_segment->stop_time)) {
    /* Add the suspension which existed from the previous stop time to the
     * current time.
     *
     * Check the operands before subtracting, not the subtraction's result:
     * nrtime_t is unsigned, so if current_time were ever less than
     * fiber_segment->stop_time, current_time - fiber_segment->stop_time
     * would underflow into a huge wrapped value rather than something
     * negative/zero, and a post-hoc "> 0" check on that result can't
     * reliably detect it (a wrapped value is still > 0 too). */
    if (nrlikely(current_time > fiber_segment->stop_time)) {
      current_suspend_time = current_time - fiber_segment->stop_time;
      fiber_segment->suspend_time += current_suspend_time;
    } else {
      /* This case should not happen.*/
      nrl_verbosedebug(NRL_AGENT, "Cannot have stop_time greater than current time.");
    }

    /* reset the stop_time now that the fiber is resumed. */
    fiber_segment->stop_time = 0;
  }
}

/*
 * Purpose: Determine the parent for a new, given fiber context and set the
 * fiber_parent_segment global accordingly.
 *
 * Params:  zend_fiber_context* zfc
 *
 * Returns : Void
 * Note: caller is responsible for verifying zfc is not NULL.
 *
 * The fiber_parent_segment is only set to non-NULL when starting a fiber
 within a fiber.
 * For all other cases it will be null which indicates that the main PHP
 process is the parent.
 * In the case of end/start txn happening within fibers, this can also be
 null due to the following
 * current agent behavior when a txn ends/starts:
 * 1) when a segment is discarded, its children get re-parented to its
 parent
 * 2) when a txn is ended, all segments (even those that haven't completed
 yet) are closed
 * 3) For subsequent children of a calling segment that was closed by the
 txn end, since the calling segment no longer exists, the main process
 becomes the parent.
 *
 */
static inline void nr_fiber_set_fiber_parent_segment(zend_fiber_context* zfc) {
  if (zfc->kind != zend_ce_fiber) {
    /* Main fiber is the parent, set to NULL. */
    NRPRG_SHARED(fiber_parent_segment) = NULL;
  } else {
    char* parent_fiber_context_string = nr_formatf("%p", zfc);
    NRPRG_SHARED(fiber_parent_segment)
        = nr_txn_get_current_segment(NRPRG(txn), parent_fiber_context_string);
    nr_free(parent_fiber_context_string);
  }
}

static void nr_fiber_switch_observe(zend_fiber_context* from,
                                    zend_fiber_context* to) {
  NR_FIBER_USED_CREATE_METRIC

  if (NULL == from || NULL == to) {
    nrl_warning(
        NRL_AGENT,
        "PHP failed to provide a non-null fiber context needed for a "
        "fiber aware transaction and must therefore end the transaction.");
    nr_php_txn_end(0, 0 TSRMLS_CC);
    return;
  }

  if (nrunlikely(NR_PHP_PROCESS_GLOBALS(special_flags).show_fibers)) {
    nr_fiber_show_fiber(from, "switch from");
    nr_fiber_show_fiber(to, "switch to");
  }

  /*
   * If kind != zend_ce_fiber that means the fiber context is the MAIN php
   * context not an actual fiber.
   */

  /* We are switching between fibers that already exist.  Check if it's
   * because the "from" fiber suspended itself using Fiber::suspend vs
   * other things like resuming a child fiber or completing an exiting to
   * a parent fiber.
   */

  nr_fiber_handle_fiber_suspend(from);

  /* A fiber that has finished ends its segment. */
  if (ZEND_FIBER_STATUS_DEAD == from->status && from->kind == zend_ce_fiber
      && NULL != NRPRG(fiber_globals)) {
    nr_fiber_end_segment(from, NRPRG(fiber_globals)->ctx_globals);
  }

  /* Set the proper context for the fiber context we are switching into. */

  nr_fiber_set_contexts(to);

  /* If we are starting a new fiber.  We need to ensure it is properly
   * parented to the "from" context. */
  if (ZEND_FIBER_STATUS_INIT == to->status) {
    nr_fiber_set_fiber_parent_segment(from);
  } else if (ZEND_FIBER_STATUS_SUSPENDED == to->status) {
    nr_fiber_handle_suspend_time();
  }

  /*
   * With transaction_tracer.detail = 0 the entry function of a fiber gets no
   * segment, as no function without a wraprec does. Start a segment for the
   * fiber itself, so that the work in it nests below the function that
   * started the fiber, as if it had been called, and so that the fiber always
   * has a segment in its context. It takes the parent set above, which is
   * used up here. It is ended when the fiber finishes and, like the segment of
   * any function at detail 0, is discarded unless it has an ID or attributes.
   * It is not needed when the function the fiber runs has a wraprec: that
   * function gets a segment, and the parent.
   */
  bool fiber_segment_wanted = false;

  if (ZEND_FIBER_STATUS_INIT == to->status && to->kind == zend_ce_fiber
      && NULL != NRPRG(txn) && 1 == nr_php_recording()
      && 0 == NRINI(tt_detail)) {
    zend_fiber* to_fiber = zend_fiber_from_context(to);
    zend_function* to_function
        = (NULL != to_fiber) ? to_fiber->fci_cache.function_handler : NULL;

    fiber_segment_wanted
        = (NULL != to_function && ZEND_USER_FUNCTION == to_function->type
           && NULL == nr_php_get_wraprec(to_function));
  }

  if (NR_FAILURE
      == nr_fiber_switch_global_context(NRPRG(fiber_globals_map),
                                        &NRPRG(fiber_globals),
                                        NRPRG_SHARED(current_php_context))) {
    nrl_warning(NRL_AGENT,
                "Failed to switch fiber context to %s needed for a fiber aware "
                "transaction and must therefore end the transaction.",
                NRPRG_SHARED(current_php_context));
    nr_php_txn_end(0, 0 TSRMLS_CC);
  }

  if (fiber_segment_wanted && NULL != NRPRG(fiber_globals)) {
    nrtxn_t* txn = NRPRG(txn);
    nr_segment_t* segment = nr_segment_start_with_idx(
        txn, NRPRG_SHARED(fiber_parent_segment), txn->current_php_context_idx);

    NRPRG_SHARED(fiber_parent_segment) = NULL;
    if (NULL != segment) {
      NRPRG_CTX(fiber_segment) = segment;
      NRPRG_CTX(fiber_segment_txn) = txn;
      NRPRG_CTX(fiber_segment_txn_start) = nr_txn_start_time(txn);
    }
  }
}

#endif /* PHP 8.1+ */

void nr_php_observer_no_op(zend_execute_data* execute_data NRUNUSED) {};

void nr_php_observer_minit() {
  /*
   * Register the Observer API function handlers.
   */
  zend_observer_fcall_register(nr_php_fcall_register_handlers);

  /*
   * For Observer API with PHP 8+, we no longer need to ovewrwrite the zend
   * execute hook.  orig_execute is called various ways in various places,
   * so turn it into a no_op when using OAPI.
   */
  NR_PHP_PROCESS_GLOBALS(orig_execute) = nr_php_observer_no_op;

#if ZEND_MODULE_API_NO > ZEND_8_0_X_API_NO /* PHP 8.1+ */

  /*
   * Register the Observer API fiber handlers.
   */

  /*
   * Life cycle of a fiber:
   * 1) fiber->start which triggers
   *    a) fiber init
   *    b) fiber switch from calling context to fiber context
   * 2) fiber->resume which triggers
   *    a) fiber switch from calling context to fiber context
   * 3) fiber->suspend which triggers
   *    a) fiber switch from fiber context to calling context
   * 4) fiber exits/completes which triggers
   *    a) fiber switch from fiber context to calling context
   *    b) fiber destroy
   * 5) calling function exits without calling fiber->resume which triggers
   *    a) fiber switch from calling context to fiber context
   *    b) fiber switch from fiber context to calling context
   *    c) fiber destroy
   */
  if (NRINI(fibers_disabled)) {
    zend_observer_fiber_init_register(nr_fiber_disable);
    zend_observer_fiber_switch_register(nr_fiber_switch_disable);
    zend_observer_fiber_destroy_register(nr_fiber_disable);
  } else {
    zend_observer_fiber_init_register(nr_fiber_init_observe);
    zend_observer_fiber_switch_register(nr_fiber_switch_observe);
    zend_observer_fiber_destroy_register(nr_fiber_destroy_observe);
  }

#endif /* PHP 8.1+ */
}

#endif
