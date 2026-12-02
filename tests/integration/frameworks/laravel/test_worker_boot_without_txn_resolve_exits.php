<?php
/*
 * Copyright 2026 New Relic Corporation. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

/*DESCRIPTION
When no transaction is recording at worker boot, the agent resolves the
exception handler from the container on the first recorded request, before
Kernel::handle() runs. If a binding exits while it is resolved
(a dd() in an exception handler's constructor, say), the agent has to cancel
the exit: Kernel::handle() runs after the agent's lookups, and with an exit()
pending it never returned in testing. The request is then served as usual.
The agent must not retry the lookups on later requests, or the binding would
exit, and print its output, on every request of the worker run, where without
the agent it would run only on a request that throws. Two requests run in one
worker. The fallback doesn't look the HTTP kernel up: it wraps the middleware
of the kernel serving the request. test_application_boot_resolve_exits.php covers the lookups after
Application::boot(), where the exit ends the request.
*/

/*SKIPIF
<?php
if (version_compare(PHP_VERSION, "8.0", "<")) {
  die("skip: PHP < 8.0 exit() isn't an exception\n");
}
*/

/*INI
newrelic.framework = laravel
*/

/*EXPECT_METRICS_EXIST
OtherTransaction/Action/mock.route, 2
*/

/*EXPECT
exit while resolving Illuminate\Contracts\Debug\ExceptionHandler
ok - request 1 handled
ok - request 2 handled
ok - kernel not looked up
ok - exception handler looked up once
*/

require_once __DIR__ . '/mock_worker_boot.php';
require_once __DIR__ . '/../../../include/tap.php';

/* Worker boot: no transaction is recording. */
newrelic_end_transaction(true);
list($app, $kernel) = mock_kernel('mock.route', true);

/* Resolving the exception handler exits. */
$app->exitOnResolve = array('Illuminate\Contracts\Debug\ExceptionHandler');

/* Request 1: the agent's lookup of the exception handler exits. */
newrelic_start_transaction(ini_get('newrelic.appname'));
$response = $kernel->handle(new Illuminate\Http\Request, function ($request) {
    return 'response';
});
tap_equal('response', $response, 'request 1 handled');
newrelic_end_transaction();

/* Request 2: the end of the script closes its transaction. */
newrelic_start_transaction(ini_get('newrelic.appname'));
$response = $kernel->handle(new Illuminate\Http\Request, function ($request) {
    return 'response';
});
tap_equal('response', $response, 'request 2 handled');

tap_equal(0, $app->resolveCount['Illuminate\Contracts\Http\Kernel'] ?? 0, 'kernel not looked up');
tap_equal(1, $app->resolveCount['Illuminate\Contracts\Debug\ExceptionHandler'], 'exception handler looked up once');
