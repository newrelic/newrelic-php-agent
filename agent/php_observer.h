/*
 * Copyright 2022 New Relic Corporation. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * This file is the wrapper for PHP 8+ Observer API (OAPI) functionality.
 *
 * The registered function handlers are the entry points of instrumentation and
 * are implemented in php_execute.c which contains the brains/helper functions
 * required to monitor PHP.
 */

#ifndef NEWRELIC_PHP_AGENT_PHP_OBSERVER_H
#define NEWRELIC_PHP_AGENT_PHP_OBSERVER_H

#if ZEND_MODULE_API_NO >= ZEND_8_0_X_API_NO /* PHP8+ */

#include "Zend/zend_observer.h"

/*
 * nr_exclusive_time_ensure needs an integer number to start out allocating
 * exlusive time slots. For use with fiber suspensions, a reasonable number was
 * chosen. It doesn't limit the number of exclusive time slots to 10. If the
 * number of unused slots is less than 10, it will expand the exclusive time.
 * It's just a starter amount. It is simply a baseline starter declared here so
 * it can be easily changed if needed in the future.
 */
#define NR_PHP_DEFAULT_SUSPEND_TIMES 10

/*
 * Purpose: There are a few various places, aside from the php_execute_* family
 * that will call NR_PHP_PROCESS_GLOBALS(orig_execute) so make it a noop to
 * handle all cases.
 *
 * Params:  NR_EXECUTE_PROTO_OVERWRITE which is not used.
 *
 * Returns : Void
 */
extern void nr_php_observer_no_op(zend_execute_data* execute_data NRUNUSED);

/*
 * Purpose : Register the OAPI function handlers and any other minit actions.
 *
 * Params  : None
 *
 * Returns : Void.
 */
void nr_php_observer_minit();

/*
 * Purpose : Call the necessary functions needed to instrument a function by
 *           updating a transaction or segment for a function that has just
 * started.  This function is registered via the Observer API and will be called
 * by the zend engine every time a function begins.  The zend engine directly
 * provides the zend_execute_data which has all details we need to know about
 * the function. This and nr_php_execute_observer_fcall_end sum to provide all
 * the functionality of nr_php_execute and nr_php _execute_enabled and as such
 * will use all the helper functions they also used.
 *
 *
 * Params  : 1. zend_execute_data: everything we need to know about the
 * function.
 *
 * Returns : Void.
 */
void nr_php_observer_fcall_begin(zend_execute_data* execute_data);
/*
 * Purpose : Call the necessary functions needed to instrument a function when
 *           updating a transaction or segment for a function that has just
 * ended. This function is registered via the Observer API and will be called by
 * the zend engine every time a function ends.  The zend engine directly
 * provides the zend_execute_data and the return_value pointer, both of which
 * have all details that the agent needs to know about the function. This and
 * nr_php_execute_observer_fcall_start sum to provide all the functionality of
 * nr_php_execute and nr_php_execute_enabled and as such will use all the helper
 * functions they also used.
 *
 *
 * Params  : 1. zend_execute_data: everything to know about the function.
 *           2. return_value: function return value information
 *
 * Returns : Void.
 */
void nr_php_observer_fcall_end(zend_execute_data* execute_data,
                               zval* func_return_value);

/*
 * Purpose : The begin handler installed for a user function when
 *           newrelic.transaction_tracer.user_functions_enabled is off. It
 *           does what nr_php_observer_fcall_begin does, except that a
 *           function without a wraprec gets no segment.
 *
 * Params  : 1. zend_execute_data: everything we need to know about the
 *              function.
 *
 * Returns : Void.
 */
void nr_php_observer_fcall_begin_user_functions_disabled(
    zend_execute_data* execute_data);

/*
 * Purpose : The end handler installed for a user function when
 *           newrelic.transaction_tracer.user_functions_enabled is off. It
 *           does what nr_php_observer_fcall_end does, except that it ends no
 *           segment for a function that has no wraprec.
 *
 * Params  : 1. zend_execute_data: everything to know about the function.
 *           2. return_value: function return value information
 *
 * Returns : Void.
 */
void nr_php_observer_fcall_end_user_functions_disabled(
    zend_execute_data* execute_data,
    zval* func_return_value);

#endif /* PHP8+ */

#endif  // NEWRELIC_PHP_AGENT_PHP_OBSERVER_H
