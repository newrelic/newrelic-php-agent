<?php
/*
 * Copyright 2026 New Relic Corporation. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

/*DESCRIPTION
In a regular request the HTTP kernel boots the application from within
Kernel::handle(). A request that succeeds must be named after the matched
route, which the router's prepareResponse() reports, and must run the
middleware wrapper once. No error is reported, and the agent looks the kernel
up once: the wrappers are installed from Application::boot(), and the kernel
fallback, which runs before handle() boots anything, finds the application
not booted yet and leaves it alone.
*/

/*INI
newrelic.framework = laravel
*/

/*EXPECT_METRICS_EXIST
OtherTransaction/Action/mock.route
Supportability/InstrumentedFunction/App\Http\Middleware\MockMiddleware::handle, 1
*/

/*EXPECT_METRICS_DONT_EXIST
Errors/all
*/

/*EXPECT_ERROR_EVENTS null */

/*EXPECT
ok - request handled
ok - instrumented once
*/

require_once __DIR__ . '/mock_worker_boot.php';
require_once __DIR__ . '/../../../include/tap.php';

list($app, $kernel) = mock_kernel('mock.route', false);

$response = $kernel->handle(new Illuminate\Http\Request, function ($request) {
    return 'response';
});
tap_equal('response', $response, 'request handled');
tap_equal(1, $app->resolveCount['Illuminate\Contracts\Http\Kernel'], 'instrumented once');
