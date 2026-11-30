/*
 * Copyright 2026 New Relic Corporation. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

#ifndef PHP_FRANKENPHP_H
#define PHP_FRANKENPHP_H

#include "php_includes.h"
#include "nr_txn.h"

#ifdef ZTS

extern void nr_php_frankenphp_handle_request(INTERNAL_FUNCTION_PARAMETERS);

/*
 * Purpose : End the worker request transaction once frankenphp_handle_request
 *           has returned, if this call began one. A call that returns with no
 *           exception pending on a thread that RINIT took for classic mode
 *           makes it a worker thread, and discards its open transaction. The
 *           begin handler confirms the thread before the first request runs,
 *           so that happens only when the call didn't reach a request handler
 *           that the begin handler sees: for a request handler that it never
 *           sees, and when the worker stops before its first request and the
 *           call returns false without calling the request handler.
 */
extern void nr_php_frankenphp_handle_request_end(void);

/*
 * Purpose : Reset the worker request state that a bailout left behind: the
 *           flag that a worker request is being handled, which says nothing
 *           about whether a transaction records it, and the saved response
 *           headers. Also reset what the gate learned about the thread at
 *           RINIT, with nr_php_frankenphp_gate_rshutdown(), whether the worker
 *           script has made its first call, and the stop time that the
 *           wrapper noted on a thread that RINIT took for classic mode.
 *
 *           First, on a worker thread outside a worker request, name the
 *           transaction that is still open after the phase it recorded, as
 *           frankenphp_handle_request does, without ending it.
 */
extern void nr_php_frankenphp_rshutdown(void);

/*
 * Purpose : Tell whether the worker script has called
 *           frankenphp_handle_request with a valid argument in this script
 *           run. It is set on every thread, whatever its role, so a caller
 *           checks the role itself.
 *
 *           Exposed for tests: the agent reads the flag directly, and nothing
 *           outside the tests calls this.
 *
 * Returns : True from the first such call until RSHUTDOWN.
 */
extern bool nr_php_frankenphp_requests_started(void);

/*
 * Purpose : Mark a transaction that nr_php_txn_begin is beginning on a
 *           worker thread outside a worker request, in the bootstrap or after
 *           a request, as a background job, drop the queue start it took
 *           from X-Request-Start, which belongs to the last request, and turn
 *           off Synthetics for it, whose header belongs to that request too.
 *           nr_php_txn_begin calls this on FrankenPHP before it decides
 *           whether to install the auto-RUM output handler.
 *
 *           It also tells nr_php_txn_begin whether the transaction may take
 *           the inbound distributed tracing and CAT headers in $_SERVER, and
 *           install the output handler that answers CAT. On a worker thread
 *           after a request $_SERVER still holds the last request's, and a
 *           transaction that took them would join that request's trace as a
 *           second child of its caller. The bootstrap, the other transaction
 *           begun outside a worker request, is covered too, and has no
 *           inbound headers to take. Those headers are skipped in
 *           nr_php_txn_begin rather than here, because their settings also
 *           govern outbound calls and spans.
 *
 * Params  : 1. The transaction being begun.
 *
 * Returns : False on a worker thread outside a worker request, whether or
 *           not txn is NULL, and true otherwise: whether the transaction
 *           may take the inbound headers.
 */
extern bool nr_php_frankenphp_txn_starting(nrtxn_t* txn);

/*
 * Purpose : Tell nr_php_txn_begin whether it must refuse to begin a
 *           transaction on FrankenPHP: on a worker thread under off, and on
 *           a worker thread on an unsupported version while a worker request
 *           is in progress. newrelic_set_appname() and
 *           newrelic_start_transaction() begin a transaction even when none
 *           is open, so refusing there means that nothing has to be discarded
 *           later.
 *
 * Returns : True if no transaction may begin.
 */
extern bool nr_php_frankenphp_txn_begin_refused(void);

#endif

#endif
