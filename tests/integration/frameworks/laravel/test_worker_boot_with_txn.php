<?php
/*
 * Copyright 2026 New Relic Corporation. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

/*DESCRIPTION
A worker bootstrap that is recorded boots the application inside a
transaction, before Kernel::handle() runs. The application-level wrappers are
installed from Application::boot(), and the HTTP kernel fallback must find
them in place: it must not look the kernel up again, and must not change
naming or error reporting. The regular case, where handle() boots the
application, is test_kernel_handle_boots_application.php.
*/

/*INI
newrelic.framework = laravel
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
        "error.message": "Exception 'RuntimeException' with message 'boom' in __FILE__:??",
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
ok - instrumented once
*/

require_once __DIR__ . '/mock_worker_boot.php';
require_once __DIR__ . '/../../../include/tap.php';

list($app, $kernel) = mock_kernel('mock.route', true);

$response = $kernel->handle(new Illuminate\Http\Request, function ($request) {
    throw new RuntimeException('boom');
});
tap_equal('rendered', $response, 'exception rendered');
tap_equal(1, $app->resolveCount['Illuminate\Contracts\Http\Kernel'], 'instrumented once');
