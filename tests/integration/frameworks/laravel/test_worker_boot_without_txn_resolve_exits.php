<?php
/*
 * Copyright 2026 New Relic Corporation. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

/*DESCRIPTION
When no transaction is recording at worker boot, the agent resolves the HTTP
kernel and the exception handler from the container on the first recorded
request, before Kernel::handle() runs. If a binding exits while it is resolved
(a dd() in an exception handler's constructor, say), the agent has to cancel
the exit: Kernel::handle() runs after the agent's lookups, and PHP spins
forever if it runs with an exit() pending. The request is then served as usual.
test_application_boot_resolve_exits.php covers the lookups after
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

/*EXPECT
before request
request ran
after request
*/

require_once __DIR__ . '/mock_worker_boot.php';

/* Worker boot: no transaction is recording. */
newrelic_end_transaction(true);
list($app, $kernel) = mock_kernel('mock.route', true);

/* Resolving the exception handler exits. */
$app->exitOnResolve = array('Illuminate\Contracts\Debug\ExceptionHandler');

echo "before request\n";
newrelic_start_transaction(ini_get('newrelic.appname'));
$kernel->handle(new Illuminate\Http\Request, function ($request) {
    echo "request ran\n";
    return 'response';
});

echo "after request\n";
