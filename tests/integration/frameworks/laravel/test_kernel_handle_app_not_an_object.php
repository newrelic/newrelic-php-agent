<?php
/*
 * Copyright 2026 New Relic Corporation. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

/*DESCRIPTION
When the application was booted while no transaction was recording, the agent
reads the HTTP kernel's $app property on the first recorded request to decide
whether to wrap the booted application. If $app is not an object, the agent
must leave it alone, even if it is an array with a truthy "booted" key, rather
than treat it as the application and call into it.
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
OtherTransaction/Action/mock.route
*/

/*EXPECT_METRICS_DONT_EXIST
Errors/all
*/

/*EXPECT_ERROR_EVENTS null */

/*EXPECT
ok - request handled
*/

require_once __DIR__ . '/mock_worker_boot.php';
require_once __DIR__ . '/../../../include/tap.php';

/* Worker boot: no transaction is recording. */
newrelic_end_transaction(true);
list($app, $kernel) = mock_kernel('mock.route', true);

/* The kernel's $app is an array that looks booted. */
$setApp = Closure::bind(function ($value) {
    $this->app = $value;
}, $kernel, get_class($kernel));
$setApp(array('booted' => true));

/* A request served by the worker. */
newrelic_start_transaction(ini_get('newrelic.appname'));
$response = $kernel->handle(new Illuminate\Http\Request, function ($request) {
    return 'response';
});
tap_equal('response', $response, 'request handled');
