<?php
/*
 * Copyright 2026 New Relic Corporation. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

/*DESCRIPTION
After Application::boot() the agent resolves the HTTP kernel from the container
to wrap the global middleware. If that lookup throws (for example, during a
Redis or database outage), the agent must catch the exception rather than let
it escape boot(), and must let the next recorded request wrap the middleware
from the Kernel::handle() fallback, which uses the kernel serving the request.
Request 1 boots the application while the kernel can't be resolved; request 2
runs in the same process once the outage is over, so its middleware is
wrapped and its error is reported.
test_worker_boot_without_txn_resolve_handler_throws.php covers the exception
handler's lookup throwing in the fallback.
*/

/*INI
newrelic.framework = laravel
*/

/*EXPECT_METRICS_EXIST
OtherTransaction/Action/mock.route, 1
OtherTransaction/Action/App\Exceptions\Handler@render, 1
Errors/all, 1
Supportability/InstrumentedFunction/App\Http\Middleware\MockMiddleware::handle, 1
*/

/*EXPECT_ERROR_EVENTS
[
  "?? agent run id",
  {
    "reservoir_size": "??",
    "events_seen": 1
  },
  [
    [
      {
        "type": "TransactionError",
        "timestamp": "??",
        "error.class": "RuntimeException",
        "error.message": "Exception 'RuntimeException' with message 'after outage' in __FILE__:??",
        "transactionName": "OtherTransaction\/Action\/App\\Exceptions\\Handler@render",
        "duration": "??",
        "nr.transactionGuid": "??",
        "guid": "??",
        "sampled": true,
        "priority": "??",
        "traceId": "??",
        "spanId": "??"
      },
      {},
      {}
    ]
  ]
]
*/

/*EXPECT
ok - request 1 handled
ok - request 2 exception rendered
ok - kernel looked up once, after boot
*/

require_once __DIR__ . '/mock_worker_boot.php';
require_once __DIR__ . '/../../../include/tap.php';

/*
 * A regular request: the transaction is recording, and Kernel::handle() boots
 * the application.
 */
list($app, $kernel) = mock_kernel('mock.route', false);

/* The container can't resolve the HTTP kernel, e.g. during an outage. */
$app->throwOnResolve = array('Illuminate\Contracts\Http\Kernel');

/* Request 1: the lookup after boot() throws, so the middleware isn't wrapped. */
$response = $kernel->handle(new Illuminate\Http\Request, function ($request) {
    return 'response';
});
tap_equal('response', $response, 'request 1 handled');

/* The outage is over. */
$app->throwOnResolve = array();
newrelic_end_transaction();
newrelic_start_transaction(ini_get('newrelic.appname'));

/* Request 2: the application is booted, so the fallback wraps the middleware. */
$response = $kernel->handle(new Illuminate\Http\Request, function ($request) {
    throw new RuntimeException('after outage');
});
tap_equal('rendered', $response, 'request 2 exception rendered');

/* The fallback doesn't look the kernel up again. */
tap_equal(1, $app->resolveCount['Illuminate\Contracts\Http\Kernel'], 'kernel looked up once, after boot');
