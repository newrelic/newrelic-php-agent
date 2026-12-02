<?php
/*
 * Copyright 2026 New Relic Corporation. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

/*DESCRIPTION
Long-running workers (e.g. Laravel Octane on FrankenPHP) construct and boot the
application once. The first requests of a worker run can arrive before the
daemon connects the application, so nothing records them and the agent's
Kernel::handle callback doesn't run for them. Such a request must not use up the
fallback that installs the Laravel wrappers: the first recorded request must
still get them. Request A is served while nothing records and throws; request B
is the first recorded one and throws too. Only B is instrumented, so only B's
error is reported.
*/

/*INI
newrelic.framework = laravel
*/

/*EXPECT_METRICS_EXIST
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
        "error.message": "Exception 'RuntimeException' with message 'recorded boom' in __FILE__:??",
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
ok - unrecorded request exception rendered
ok - not instrumented while unrecorded
ok - recorded request exception rendered
ok - instrumented on the first recorded request
*/

require_once __DIR__ . '/mock_worker_boot.php';
require_once __DIR__ . '/../../../include/tap.php';

/* Worker boot: no transaction is recording. */
newrelic_end_transaction(true);
list($app, $kernel) = mock_kernel('mock.route', true);

/* Request A: nothing records it, so the fallback must not run. */
$response = $kernel->handle(new Illuminate\Http\Request, function ($request) {
    throw new RuntimeException('unrecorded boom');
});
tap_equal('rendered', $response, 'unrecorded request exception rendered');
/* Only the mock kernel looked the exception handler up, to handle A's exception. */
tap_equal(1, $app->resolveCount['Illuminate\Contracts\Debug\ExceptionHandler'], 'not instrumented while unrecorded');

/* Request B: the first recorded request. The fallback installs the wrappers. */
newrelic_start_transaction(ini_get('newrelic.appname'));
$response = $kernel->handle(new Illuminate\Http\Request, function ($request) {
    throw new RuntimeException('recorded boom');
});
tap_equal('rendered', $response, 'recorded request exception rendered');
/* The fallback looked it up too, and the mock kernel did again for B's exception. */
tap_equal(3, $app->resolveCount['Illuminate\Contracts\Debug\ExceptionHandler'], 'instrumented on the first recorded request');
