<?php
/*
 * Copyright 2026 New Relic Corporation. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

/*DESCRIPTION
When the application was booted while no transaction was recording, the agent
reads the HTTP kernel's application's $booted property on the first recorded
request, to avoid calling into PHP code on every request. If the class doesn't
declare $booted, the agent must not read it, as reading it would call the
class's __get(), which can throw (Laravel's Container::__get() throws for an
unbound key).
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

/*
 * The kernel's $app is an object without a $booted property, whose __get()
 * throws.
 */
$setApp = Closure::bind(function ($value) {
    $this->app = $value;
}, $kernel, get_class($kernel));
$setApp(new class {
    public function __get($key) {
        throw new LogicException("magic read of $key");
    }
});

/* A request served by the worker. */
newrelic_start_transaction(ini_get('newrelic.appname'));
$response = $kernel->handle(new Illuminate\Http\Request, function ($request) {
    return 'response';
});
tap_equal('response', $response, 'request handled');
