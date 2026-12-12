<?php
/*
 * Copyright 2026 New Relic Corporation. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

/*DESCRIPTION
A fiber calls newrelic_set_appname(), which ends the transaction and starts
another one, and suspends in the middle of a traced function. While the fiber
is suspended, the main context calls another traced function. The agent keeps
the call stack of each PHP context of the new transaction: the function called
from the main context is a child of the root of the new transaction and the
function the fiber is suspended in keeps its own children.
*/

/*SKIPIF
<?php
if (version_compare(PHP_VERSION, "8.1", "<")) {
  die("skip: PHP 8.1+ required\n");
}
*/

/*INI
newrelic.distributed_tracing_enabled=1
newrelic.transaction_tracer.enabled = true
newrelic.transaction_tracer.threshold = 0
newrelic.transaction_tracer.detail = 1
newrelic.fibers.disabled = false
*/

/*EXPECT_SPAN_EVENTS_LIKE
[
  [
    {
      "category": "generic",
      "type": "Span",
      "guid": "ENV[GUID_ROOT]",
      "name": "OtherTransaction\/php__FILE__",
      "sampled": true,
      "nr.entryPoint": true,
      "transaction.name": "OtherTransaction\/php__FILE__",
      "traceId": "??",
      "transactionId": "??",
      "timestamp": "??",
      "duration": "??",
      "priority": "??"
    },
    {},
    {}
  ],
  [
    {
      "category": "generic",
      "type": "Span",
      "guid": "ENV[GUID_OPEN]",
      "name": "Custom\/suspends_while_open",
      "sampled": true,
      "parentId": "ENV[GUID_ROOT]",
      "traceId": "??",
      "transactionId": "??",
      "timestamp": "??",
      "duration": "??",
      "priority": "??"
    },
    {},
    {}
  ],
  [
    {
      "category": "generic",
      "type": "Span",
      "guid": "ENV[GUID_MAIN]",
      "name": "Custom\/main_while_suspended",
      "sampled": true,
      "parentId": "ENV[GUID_ROOT]",
      "traceId": "??",
      "transactionId": "??",
      "timestamp": "??",
      "duration": "??",
      "priority": "??"
    },
    {},
    {}
  ],
  [
    {
      "category": "generic",
      "type": "Span",
      "guid": "ENV[GUID_AFTER]",
      "name": "Custom\/after_resume",
      "sampled": true,
      "parentId": "ENV[GUID_ROOT]",
      "traceId": "??",
      "transactionId": "??",
      "timestamp": "??",
      "duration": "??",
      "priority": "??"
    },
    {},
    {}
  ]
]
*/

/*EXPECT
appname set
fiber suspended
main context ran
fiber resumed
ok - suspends_while_open should have exactly ONE segment with this name.
ok - suspends_while_open should have exactly 2 children.
ok - main_while_suspended should have exactly ONE segment with this name.
ok - main_while_suspended should have exactly 1 children.
ok - after_resume should have exactly ONE segment with this name.
ok - after_resume should have exactly 1 children.
*/

require_once(realpath(dirname(__FILE__)) . '/../../../include/helpers.php');
require_once(realpath(dirname(__FILE__)) . '/../../../include/integration.php');
require_once(realpath(dirname(__FILE__)) . '/../../../include/tap.php');

use NewRelic\Integration\Transaction;

function leaf() {
  time_nanosleep(0, 20000000);
}

function suspends_while_open() {
  env_var_for_expects("GUID_OPEN", newrelic_get_linking_metadata()['span.id'] ?? '');
  leaf();
  Fiber::suspend();
  leaf();
}

function main_while_suspended() {
  env_var_for_expects("GUID_MAIN", newrelic_get_linking_metadata()['span.id'] ?? '');
  leaf();
}

function after_resume() {
  env_var_for_expects("GUID_AFTER", newrelic_get_linking_metadata()['span.id'] ?? '');
  leaf();
}

function in_fiber() {
  newrelic_set_appname(ini_get("newrelic.appname"));
  env_var_for_expects("GUID_ROOT", newrelic_get_linking_metadata()['span.id'] ?? '');
  echo "appname set\n";
  suspends_while_open();
  after_resume();
}

foreach (['leaf', 'suspends_while_open', 'main_while_suspended', 'after_resume'] as $name) {
  newrelic_add_custom_tracer($name);
}

$fiber = new Fiber('in_fiber');
$fiber->start();
echo "fiber suspended\n";
main_while_suspended();
echo "main context ran\n";
$fiber->resume();
echo "fiber resumed\n";

$trace = (new Transaction)->getTrace();

foreach ([['suspends_while_open', 2], ['main_while_suspended', 1], ['after_resume', 1]] as [$name, $children]) {
  $segments = iterator_to_array($trace->findSegmentsByName("Custom/$name"), false);
  tap_equal(1, count($segments), "$name should have exactly ONE segment with this name.");
  if (1 === count($segments)) {
    tap_equal($children, count($segments[0]->children), "$name should have exactly $children children.");
  }
}
