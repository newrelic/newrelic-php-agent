<?php
/*
 * Copyright 2026 New Relic Corporation. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

/*DESCRIPTION
A fiber started inside another fiber ends the transaction, starts another one
and suspends in the middle of a traced function. The outer fiber, which is
running again in the new transaction, and the main context each call a traced
function while the inner fiber is suspended. The agent keeps the call stack of
each PHP context of the new transaction: every function called from another
context is a child of the root of the new transaction and the function the
inner fiber is suspended in keeps its own children.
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
      "guid": "ENV[GUID_INNER]",
      "name": "Custom\/inner_open",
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
      "guid": "ENV[GUID_OUTER]",
      "name": "Custom\/outer_after_inner",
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
  ]
]
*/

/*EXPECT
transaction restarted in the inner fiber
outer fiber ran
main context ran
outer fiber resumed the inner fiber
ok - inner_open should have exactly ONE segment with this name.
ok - inner_open should have exactly TWO children.
ok - outer_after_inner should have exactly ONE segment with this name.
ok - outer_after_inner should have exactly ONE child.
ok - main_while_suspended should have exactly ONE segment with this name.
ok - main_while_suspended should have exactly ONE child.
*/

require_once(realpath(dirname(__FILE__)) . '/../../../include/helpers.php');
require_once(realpath(dirname(__FILE__)) . '/../../../include/integration.php');
require_once(realpath(dirname(__FILE__)) . '/../../../include/tap.php');

use NewRelic\Integration\Transaction;

function leaf() {
  time_nanosleep(0, 20000000);
}

function inner_open() {
  env_var_for_expects("GUID_INNER", newrelic_get_linking_metadata()['span.id'] ?? '');
  leaf();
  Fiber::suspend();
  leaf();
}

function outer_after_inner() {
  env_var_for_expects("GUID_OUTER", newrelic_get_linking_metadata()['span.id'] ?? '');
  leaf();
}

function main_while_suspended() {
  env_var_for_expects("GUID_MAIN", newrelic_get_linking_metadata()['span.id'] ?? '');
  leaf();
}

function inner_fiber() {
  newrelic_end_transaction();
  newrelic_start_transaction(ini_get("newrelic.appname"));
  env_var_for_expects("GUID_ROOT", newrelic_get_linking_metadata()['span.id'] ?? '');
  echo "transaction restarted in the inner fiber\n";
  inner_open();
}

function outer_fiber() {
  $inner = new Fiber('inner_fiber');
  $inner->start();
  outer_after_inner();
  echo "outer fiber ran\n";
  Fiber::suspend();
  echo "outer fiber resumed the inner fiber\n";
  $inner->resume();
}

foreach (['leaf', 'inner_open', 'outer_after_inner', 'main_while_suspended'] as $name) {
  newrelic_add_custom_tracer($name);
}

$outer = new Fiber('outer_fiber');
$outer->start();
main_while_suspended();
echo "main context ran\n";
$outer->resume();

$trace = (new Transaction)->getTrace();

foreach ([['inner_open', 2], ['outer_after_inner', 1], ['main_while_suspended', 1]] as [$name, $children]) {
  $segments = iterator_to_array($trace->findSegmentsByName("Custom/$name"), false);
  tap_equal(1, count($segments), "$name should have exactly ONE segment with this name.");
  if (1 === count($segments)) {
    $word = (1 === $children) ? 'ONE child' : 'TWO children';
    tap_equal($children, count($segments[0]->children), "$name should have exactly $word.");
  }
}
