<?php
/*
 * Copyright 2026 New Relic Corporation. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

/*DESCRIPTION
Long-running workers (e.g. Laravel Octane on FrankenPHP) construct and boot the
application once. When no transaction is recording at that point, the agent
resolves the exception handler from the container on the first recorded
request, before Kernel::handle() runs, and wraps the middleware of the kernel
serving the request without looking the kernel up. If the exception handler's
lookup throws (its dependencies reach Redis or a database during an outage),
the agent must catch the exception rather than let it escape handle(), and
must retry the lookup on the next recorded request, so that the exception
handler is wrapped once the outage is over. The middleware, wrapped on the
first request, stays wrapped. test_application_boot_resolve_throws.php covers
the HTTP kernel's lookup throwing after Application::boot().
*/

/*INI
newrelic.framework = laravel
*/

/*EXPECT_METRICS_EXIST
OtherTransaction/Action/mock.route, 1
OtherTransaction/Action/App\Exceptions\Handler@render, 1
Errors/all, 1
Supportability/InstrumentedFunction/App\Http\Middleware\MockMiddleware::handle, 2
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
ok - kernel not looked up
ok - exception handler looked up on both requests, and by the kernel
*/

require_once __DIR__ . '/mock_worker_boot.php';
require_once __DIR__ . '/../../../include/tap.php';

/* Worker boot: no transaction is recording. */
newrelic_end_transaction(true);
list($app, $kernel) = mock_kernel('mock.route', true);

/* Only the exception handler can't be resolved, e.g. during an outage. */
$app->throwOnResolve = array('Illuminate\Contracts\Debug\ExceptionHandler');

/*
 * Request 1. The mock kernel resolves the exception handler only when the
 * request throws, so only the agent's lookup hits the throwing container.
 */
newrelic_start_transaction(ini_get('newrelic.appname'));
$response = $kernel->handle(new Illuminate\Http\Request, function ($request) {
    return 'response';
});
tap_equal('response', $response, 'request 1 handled');

/* The outage is over. */
$app->throwOnResolve = array();
newrelic_end_transaction();
newrelic_start_transaction(ini_get('newrelic.appname'));

/* Request 2. */
$response = $kernel->handle(new Illuminate\Http\Request, function ($request) {
    throw new RuntimeException('after outage');
});
tap_equal('rendered', $response, 'request 2 exception rendered');

tap_equal(0, $app->resolveCount['Illuminate\Contracts\Http\Kernel'] ?? 0, 'kernel not looked up');

/*
 * The agent looks the exception handler up on requests 1 and 2, and the mock
 * kernel looks it up once more, to handle request 2's exception.
 */
tap_equal(3, $app->resolveCount['Illuminate\Contracts\Debug\ExceptionHandler'], 'exception handler looked up on both requests, and by the kernel');
