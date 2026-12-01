<?php
/*
 * Copyright 2026 New Relic Corporation. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

/*DESCRIPTION
Long-running workers (e.g. Laravel Octane on FrankenPHP) construct and boot the
application once. When no transaction is recording at that point, the agent
installs its Laravel wrappers once, on the first recorded request. Every later
request must return early from that fallback, and must still be named, have its
error reported and run the middleware wrapper. Three requests run in one
worker: one that throws, one that returns, and one that throws again.
*/

/*SKIPIF
<?php
if (version_compare(PHP_VERSION, "7.4", "<")) {
  die("skip: PHP < 7.4 resets user instrumentation when a transaction starts\n");
}
*/

/*INI
newrelic.framework = laravel
*/

/*EXPECT_METRICS_EXIST
OtherTransaction/Action/mock.route, 1
OtherTransaction/Action/App\Exceptions\Handler@render, 2
Errors/all, 2
Supportability/InstrumentedFunction/App\Http\Middleware\MockMiddleware::handle, 3
*/

/*EXPECT_ERROR_EVENTS
[
  "?? agent run id",
  {
    "reservoir_size": "??",
    "events_seen": 2
  },
  [
    [
      {
        "type": "TransactionError",
        "timestamp": "??",
        "error.class": "RuntimeException",
        "error.message": "Exception 'RuntimeException' with message 'worker boom 1' in __FILE__:??",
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
    ],
    [
      {
        "type": "TransactionError",
        "timestamp": "??",
        "error.class": "RuntimeException",
        "error.message": "Exception 'RuntimeException' with message 'worker boom 3' in __FILE__:??",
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
ok - request 1 exception rendered
ok - request 2 handled
ok - request 3 exception rendered
ok - instrumented once
*/

require_once __DIR__ . '/mock_worker_boot.php';
require_once __DIR__ . '/../../../include/tap.php';

/* Worker boot: no transaction is recording. */
newrelic_end_transaction(true);
list($app, $kernel) = mock_kernel('mock.route', true);

/* Request 1: the fallback installs the wrappers. */
newrelic_start_transaction(ini_get('newrelic.appname'));
$response = $kernel->handle(new Illuminate\Http\Request, function ($request) {
    throw new RuntimeException('worker boom 1');
});
tap_equal('rendered', $response, 'request 1 exception rendered');
newrelic_end_transaction();

/* Request 2: the fallback returns early, and the route still names it. */
newrelic_start_transaction(ini_get('newrelic.appname'));
$response = $kernel->handle(new Illuminate\Http\Request, function ($request) {
    return 'response';
});
tap_equal('response', $response, 'request 2 handled');
newrelic_end_transaction();

/* Request 3: the end of the script closes its transaction. */
newrelic_start_transaction(ini_get('newrelic.appname'));
$response = $kernel->handle(new Illuminate\Http\Request, function ($request) {
    throw new RuntimeException('worker boom 3');
});
tap_equal('rendered', $response, 'request 3 exception rendered');

/* The fallback looked the kernel up on request 1 only. */
tap_equal(1, $app->resolveCount['Illuminate\Contracts\Http\Kernel'], 'instrumented once');
