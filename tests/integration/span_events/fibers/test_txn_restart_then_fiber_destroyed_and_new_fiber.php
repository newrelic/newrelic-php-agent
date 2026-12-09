<?php
/*
 * Copyright 2026 New Relic Corporation. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

/*DESCRIPTION
A fiber ends the transaction, starts another one and suspends in the middle of
a traced function, and is then destroyed without being resumed. A new fiber,
which can have the address of the destroyed one, calls a traced function in
the same transaction. The agent keeps the call stack of each PHP context of
the transaction: the function called by the new fiber is a child of the root
of the transaction.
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
      "guid": "ENV[GUID_FIBER]",
      "name": "Custom\/new_fiber",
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
      "guid": "ENV[GUID_NEW]",
      "name": "Custom\/called_by_new_fiber",
      "sampled": true,
      "parentId": "ENV[GUID_FIBER]",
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
transaction restarted
first fiber destroyed
new fiber ran
ok - new_fiber should have exactly ONE segment with this name.
ok - new_fiber should have exactly 1 children.
ok - called_by_new_fiber should have exactly ONE segment with this name.
ok - called_by_new_fiber should have exactly 1 children.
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

function called_by_new_fiber() {
  env_var_for_expects("GUID_NEW", newrelic_get_linking_metadata()['span.id'] ?? '');
  leaf();
}

function first_fiber() {
  newrelic_end_transaction();
  newrelic_start_transaction(ini_get("newrelic.appname"));
  env_var_for_expects("GUID_ROOT", newrelic_get_linking_metadata()['span.id'] ?? '');
  echo "transaction restarted\n";
  suspends_while_open();
}

function new_fiber() {
  env_var_for_expects("GUID_FIBER", newrelic_get_linking_metadata()['span.id'] ?? '');
  called_by_new_fiber();
  echo "new fiber ran\n";
}

foreach (['leaf', 'suspends_while_open', 'new_fiber', 'called_by_new_fiber'] as $name) {
  newrelic_add_custom_tracer($name);
}

$first = new Fiber('first_fiber');
$first->start();
$first = null;
gc_collect_cycles();
echo "first fiber destroyed\n";

$second = new Fiber('new_fiber');
$second->start();

$trace = (new Transaction)->getTrace();

foreach (['new_fiber', 'called_by_new_fiber'] as $name) {
  $segments = iterator_to_array($trace->findSegmentsByName("Custom/$name"), false);
  tap_equal(1, count($segments), "$name should have exactly ONE segment with this name.");
  if (1 === count($segments)) {
    tap_equal(1, count($segments[0]->children), "$name should have exactly 1 children.");
  }
}
