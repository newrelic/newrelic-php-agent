<?php
/*
 * Copyright 2026 New Relic Corporation. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

/*DESCRIPTION
After Application::boot() the agent resolves the HTTP kernel and the exception
handler from the container to wrap them. If a binding exits while it is
resolved (a dd() in an exception handler's constructor, say), the exit must
still end the request from boot(), as it would without the agent: the agent
catches exceptions the lookups throw, but must not cancel an exit().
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
before boot
exit while resolving Illuminate\Contracts\Debug\ExceptionHandler
*/

require_once __DIR__ . '/mock_worker_boot.php';

list($app, $kernel) = mock_kernel('mock.route', false);

/* Resolving the exception handler exits. */
$app->exitOnResolve = array('Illuminate\Contracts\Debug\ExceptionHandler');

echo "before boot\n";
$app->boot();

echo "after boot\n";
