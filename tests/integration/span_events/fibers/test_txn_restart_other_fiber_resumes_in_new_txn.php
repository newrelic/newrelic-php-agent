<?php
/*
 * Copyright 2026 New Relic Corporation. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

/*DESCRIPTION
A fiber ends the transaction, starts another one and suspends in the middle
of a traced function. Another fiber, which was started in the previous
transaction and is suspended, is then resumed and calls a traced function, and
the main context calls one as well. The agent keeps the call stack of each
PHP context of the new transaction, including the context of a fiber that
existed before the new transaction started: the functions called from the
other fiber and from the main context are children of the root of the new
transaction and the function the first fiber is suspended in keeps its own
children.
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
      "guid": "ENV[GUID_A]",
      "name": "Custom\/a_open",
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
      "guid": "ENV[GUID_B]",
      "name": "Custom\/b_after",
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
      "name": "Custom\/main_fn",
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
fiber b suspended
transaction restarted in fiber a
fiber b ran
main context ran
fiber a resumed
ok - a_open should have exactly ONE segment with this name.
ok - a_open should have exactly TWO children.
ok - b_after should have exactly ONE segment with this name.
ok - b_after should have exactly ONE child.
ok - main_fn should have exactly ONE segment with this name.
ok - main_fn should have exactly ONE child.
*/

require_once(realpath(dirname(__FILE__)) . '/../../../include/helpers.php');
require_once(realpath(dirname(__FILE__)) . '/../../../include/integration.php');
require_once(realpath(dirname(__FILE__)) . '/../../../include/tap.php');

use NewRelic\Integration\Transaction;

function leaf() {
  time_nanosleep(0, 20000000);
}

function a_open() {
  env_var_for_expects("GUID_A", newrelic_get_linking_metadata()['span.id'] ?? '');
  leaf();
  Fiber::suspend();
  leaf();
}

function b_after() {
  env_var_for_expects("GUID_B", newrelic_get_linking_metadata()['span.id'] ?? '');
  leaf();
}

function main_fn() {
  env_var_for_expects("GUID_MAIN", newrelic_get_linking_metadata()['span.id'] ?? '');
  leaf();
}

function fiber_a() {
  newrelic_end_transaction();
  newrelic_start_transaction(ini_get("newrelic.appname"));
  env_var_for_expects("GUID_ROOT", newrelic_get_linking_metadata()['span.id'] ?? '');
  echo "transaction restarted in fiber a\n";
  a_open();
}

function fiber_b() {
  Fiber::suspend();
  echo "fiber b ran\n";
  b_after();
}

foreach (['leaf', 'a_open', 'b_after', 'main_fn'] as $name) {
  newrelic_add_custom_tracer($name);
}

$b = new Fiber('fiber_b');
$a = new Fiber('fiber_a');
$b->start();
echo "fiber b suspended\n";
$a->start();
$b->resume();
main_fn();
echo "main context ran\n";
$a->resume();
echo "fiber a resumed\n";

$trace = (new Transaction)->getTrace();

foreach ([['a_open', 2], ['b_after', 1], ['main_fn', 1]] as [$name, $children]) {
  $segments = iterator_to_array($trace->findSegmentsByName("Custom/$name"), false);
  tap_equal(1, count($segments), "$name should have exactly ONE segment with this name.");
  if (1 === count($segments)) {
    $word = (1 === $children) ? 'ONE child' : 'TWO children';
    tap_equal($children, count($segments[0]->children), "$name should have exactly $word.");
  }
}
