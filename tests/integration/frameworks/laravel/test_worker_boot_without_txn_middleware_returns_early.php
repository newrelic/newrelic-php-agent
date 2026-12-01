<?php
/*
 * Copyright 2026 New Relic Corporation. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

/*DESCRIPTION
Long-running workers (e.g. Laravel Octane on FrankenPHP) construct and boot the
application once. When no transaction is recording at that point (for example,
the daemon has not connected the application yet), the global middleware must
still be wrapped for the requests handled afterwards: a middleware that ends
the request without calling its successor names the transaction, because the
router never gets to name it after the matched route.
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
OtherTransaction/Action/App\Http\Middleware\ReturnsEarlyMiddleware::handle
*/

/*EXPECT_METRICS_DONT_EXIST
OtherTransaction/Action/mock.route
*/

/*EXPECT
ok - middleware ended the request
*/

require_once __DIR__ . '/mock_worker_boot.php';
require_once __DIR__ . '/../../../include/tap.php';

/* Worker boot: no transaction is recording. */
newrelic_end_transaction(true);
list(, $kernel) = mock_kernel('mock.route', true,
    'App\Http\Middleware\ReturnsEarlyMiddleware');

/* A request served by the worker. */
newrelic_start_transaction(ini_get('newrelic.appname'));
$response = $kernel->handle(new Illuminate\Http\Request, function ($request) {
    return 'response';
});
tap_equal('early', $response, 'middleware ended the request');
