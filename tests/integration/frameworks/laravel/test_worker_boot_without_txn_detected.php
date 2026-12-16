<?php
/*
 * Copyright 2026 New Relic Corporation. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

/*DESCRIPTION
In production nobody sets newrelic.framework, so a worker that loads Laravel
while no transaction is recording gets its Laravel wrappers from framework
detection, not from the INI setting. The other worker-boot tests force the
framework, which runs the same code while the first transaction is recording.
This test has no INI block: it ends the transaction first and loads the
application classes afterwards, so detection runs with nothing recording.
Exceptions handled by the Laravel exception handler during a later request must
still be reported, and the middleware must still be wrapped.
*/

/*SKIPIF
<?php
if (version_compare(PHP_VERSION, "8.0", "<")) {
  die("skip: PHP < 8.0 doesn't detect frameworks while nothing is recording\n");
}
*/

/*EXPECT_METRICS_EXIST
Errors/all
OtherTransaction/Action/App\Exceptions\Handler@render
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
        "error.message": "Exception 'RuntimeException' with message 'detected boom' in __FILE__:??",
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
ok - exception rendered
*/

/* Worker boot: no transaction is recording when Laravel is loaded. */
newrelic_end_transaction(true);

require_once __DIR__ . '/mock_worker_boot.php';
require_once __DIR__ . '/../../../include/tap.php';

list(, $kernel) = mock_kernel('mock.route', true);

/* A request served by the worker. */
newrelic_start_transaction(ini_get('newrelic.appname'));
$response = $kernel->handle(new Illuminate\Http\Request, function ($request) {
    throw new RuntimeException('detected boom');
});
tap_equal('rendered', $response, 'exception rendered');
