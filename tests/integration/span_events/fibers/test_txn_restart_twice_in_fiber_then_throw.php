<?php
/*
 * Copyright 2026 New Relic Corporation. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

/*DESCRIPTION
A fiber ends the transaction and starts another one twice in a row, then
suspends in the middle of a traced function that throws an exception when it
is resumed. The main context calls a traced function while the fiber is
suspended and catches the exception. The agent keeps the call stack of each
PHP context of the last transaction: the function called from the main context
is a child of the root of the last transaction, and the function that threw
keeps its own children and is reported with the error.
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
      "guid": "ENV[GUID_THROWS]",
      "name": "Custom\/throws_when_resumed",
      "sampled": true,
      "parentId": "ENV[GUID_ROOT]",
      "traceId": "??",
      "transactionId": "??",
      "timestamp": "??",
      "duration": "??",
      "priority": "??"
    },
    {},
    {
      "error.message": "Uncaught exception 'RuntimeException' with message 'thrown after the restarts' in __FILE__:??",
      "error.class": "RuntimeException"
    }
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
  ]
]
*/

/*EXPECT
transaction restarted twice
fiber suspended
main context ran
Caught exception: thrown after the restarts
ok - throws_when_resumed should have exactly ONE segment with this name.
ok - throws_when_resumed should have exactly 1 children.
ok - main_while_suspended should have exactly ONE segment with this name.
ok - main_while_suspended should have exactly 1 children.
*/

require_once(realpath(dirname(__FILE__)) . '/../../../include/helpers.php');
require_once(realpath(dirname(__FILE__)) . '/../../../include/integration.php');
require_once(realpath(dirname(__FILE__)) . '/../../../include/tap.php');

use NewRelic\Integration\Transaction;

function leaf() {
  time_nanosleep(0, 20000000);
}

function throws_when_resumed() {
  env_var_for_expects("GUID_THROWS", newrelic_get_linking_metadata()['span.id'] ?? '');
  leaf();
  Fiber::suspend();
  throw new RuntimeException('thrown after the restarts');
}

function main_while_suspended() {
  env_var_for_expects("GUID_MAIN", newrelic_get_linking_metadata()['span.id'] ?? '');
  leaf();
}

function in_fiber() {
  newrelic_end_transaction();
  newrelic_start_transaction(ini_get("newrelic.appname"));
  newrelic_end_transaction();
  newrelic_start_transaction(ini_get("newrelic.appname"));
  env_var_for_expects("GUID_ROOT", newrelic_get_linking_metadata()['span.id'] ?? '');
  echo "transaction restarted twice\n";
  throws_when_resumed();
}

foreach (['leaf', 'throws_when_resumed', 'main_while_suspended'] as $name) {
  newrelic_add_custom_tracer($name);
}

$fiber = new Fiber('in_fiber');
$fiber->start();
echo "fiber suspended\n";
main_while_suspended();
echo "main context ran\n";
try {
  $fiber->resume();
} catch (RuntimeException $e) {
  echo "Caught exception: " . $e->getMessage() . "\n";
}

$trace = (new Transaction)->getTrace();

foreach ([['throws_when_resumed', 1], ['main_while_suspended', 1]] as [$name, $children]) {
  $segments = iterator_to_array($trace->findSegmentsByName("Custom/$name"), false);
  tap_equal(1, count($segments), "$name should have exactly ONE segment with this name.");
  if (1 === count($segments)) {
    tap_equal($children, count($segments[0]->children), "$name should have exactly $children children.");
  }
}
