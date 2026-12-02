<?php
/*
 * Copyright 2026 New Relic Corporation. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

/*DESCRIPTION
Long-running workers (e.g. Laravel Octane on FrankenPHP) construct and boot the
application once. When no transaction is recording at that point, the agent
installs its Laravel wrappers on the first recorded request. With
newrelic.error_collector.ignore_framework_error_exception_handler set, that
fallback must still wrap the middleware but must not look up or wrap the
exception handler, so an exception handled by the application isn't reported
and doesn't name the transaction. test_worker_boot_without_txn_error.php covers
the same request with the setting off.
*/

/*INI
newrelic.framework = laravel
newrelic.error_collector.ignore_framework_error_exception_handler = true
*/

/*EXPECT_METRICS_EXIST
Supportability/InstrumentedFunction/App\Http\Middleware\MockMiddleware::handle, 1
*/

/*EXPECT_METRICS_DONT_EXIST
Errors/all
OtherTransaction/Action/App\Exceptions\Handler@render
*/

/*EXPECT_ERROR_EVENTS null */

/*EXPECT
ok - exception rendered
ok - kernel not looked up
ok - exception handler looked up only by the application
*/

require_once __DIR__ . '/mock_worker_boot.php';
require_once __DIR__ . '/../../../include/tap.php';

/* Worker boot: no transaction is recording. */
newrelic_end_transaction(true);
list($app, $kernel) = mock_kernel('mock.route', true);

/* A request served by the worker. */
newrelic_start_transaction(ini_get('newrelic.appname'));
$response = $kernel->handle(new Illuminate\Http\Request, function ($request) {
    throw new RuntimeException('worker boom');
});
tap_equal('rendered', $response, 'exception rendered');

/*
 * The fallback wraps the middleware of the kernel serving the request, without
 * looking the kernel up.
 */
tap_equal(0, $app->resolveCount['Illuminate\Contracts\Http\Kernel'] ?? 0, 'kernel not looked up');

/* Only the mock kernel's catch block looked the handler up, not the agent. */
tap_equal(1, $app->resolveCount['Illuminate\Contracts\Debug\ExceptionHandler'], 'exception handler looked up only by the application');
