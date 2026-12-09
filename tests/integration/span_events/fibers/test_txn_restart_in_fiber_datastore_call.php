<?php
/*
 * Copyright 2026 New Relic Corporation. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

/*DESCRIPTION
A fiber ends the transaction, starts another one and suspends in the middle of
a traced function that has run a database query. While the fiber is
suspended, the main context calls a traced function that runs a query. The
agent keeps the call stack of each PHP context of the new transaction: the
datastore segment of each query is a child of the traced function that ran
it, and the traced functions are children of the root of the new transaction.
*/

/*SKIPIF
<?php
if (version_compare(PHP_VERSION, "8.1", "<")) {
  die("skip: PHP 8.1+ required\n");
}
if (!extension_loaded("pdo_sqlite")) {
  die("skip: pdo_sqlite is not loaded\n");
}
*/

/*INI
newrelic.distributed_tracing_enabled=1
newrelic.transaction_tracer.enabled = true
newrelic.transaction_tracer.threshold = 0
newrelic.transaction_tracer.detail = 1
newrelic.datastore_tracer.instance_reporting.enabled = 0
newrelic.datastore_tracer.database_name_reporting.enabled = 0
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
      "name": "Custom\/queries_while_open",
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
      "name": "Custom\/main_query",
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
transaction restarted
fiber suspended
main context ran
fiber resumed
ok - queries_while_open should have exactly ONE segment with this name.
ok - queries_while_open should have exactly 2 children.
ok - queries_while_open children should all be named 'Datastore/operation/SQLite/select'.
ok - main_query should have exactly ONE segment with this name.
ok - main_query should have exactly 1 children.
ok - main_query children should all be named 'Datastore/operation/SQLite/select'.
*/

require_once(realpath(dirname(__FILE__)) . '/../../../include/helpers.php');
require_once(realpath(dirname(__FILE__)) . '/../../../include/integration.php');
require_once(realpath(dirname(__FILE__)) . '/../../../include/tap.php');

use NewRelic\Integration\Transaction;

function queries_while_open($pdo) {
  env_var_for_expects("GUID_OPEN", newrelic_get_linking_metadata()['span.id'] ?? '');
  $pdo->query('SELECT 1');
  Fiber::suspend();
  $pdo->query('SELECT 2');
}

function main_query($pdo) {
  env_var_for_expects("GUID_MAIN", newrelic_get_linking_metadata()['span.id'] ?? '');
  $pdo->query('SELECT 3');
}

function in_fiber($pdo) {
  newrelic_end_transaction();
  newrelic_start_transaction(ini_get("newrelic.appname"));
  env_var_for_expects("GUID_ROOT", newrelic_get_linking_metadata()['span.id'] ?? '');
  echo "transaction restarted\n";
  queries_while_open($pdo);
}

foreach (['queries_while_open', 'main_query'] as $name) {
  newrelic_add_custom_tracer($name);
}

$pdo = new PDO('sqlite::memory:');

$fiber = new Fiber('in_fiber');
$fiber->start($pdo);
echo "fiber suspended\n";
main_query($pdo);
echo "main context ran\n";
$fiber->resume();
echo "fiber resumed\n";

$trace = (new Transaction)->getTrace();

foreach ([['queries_while_open', 2], ['main_query', 1]] as [$name, $children]) {
  $segments = iterator_to_array($trace->findSegmentsByName("Custom/$name"), false);
  tap_equal(1, count($segments), "$name should have exactly ONE segment with this name.");
  if (1 === count($segments)) {
    tap_equal($children, count($segments[0]->children), "$name should have exactly $children children.");
    $names = array_values(array_unique(array_map(function ($child) { return $child->name; }, $segments[0]->children)));
    tap_equal(['Datastore/operation/SQLite/select'], $names, "$name children should all be named 'Datastore/operation/SQLite/select'.");
  }
}
