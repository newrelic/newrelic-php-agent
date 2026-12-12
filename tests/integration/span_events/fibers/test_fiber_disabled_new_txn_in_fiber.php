<?php
/*
 * Copyright 2026 New Relic Corporation. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

/*DESCRIPTION
With newrelic.fibers.disabled set, the agent ends the transaction when a fiber
is used and does not instrument the rest of the request. A fiber starts
another transaction with newrelic_start_transaction() and runs a traced
function. The new transaction is recorded: the traced function is a child of
the root of the new transaction.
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
newrelic.fibers.disabled = true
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
      "guid": "ENV[GUID_TRACED]",
      "name": "Custom\/traced_in_fiber",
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
transaction started in the fiber
traced function ran
fiber resumed
*/

require_once(realpath(dirname(__FILE__)) . '/../../../include/helpers.php');

function leaf() {
  time_nanosleep(0, 20000000);
}

function traced_in_fiber() {
  env_var_for_expects("GUID_TRACED", newrelic_get_linking_metadata()['span.id'] ?? '');
  leaf();
  echo "traced function ran\n";
}

function in_fiber() {
  newrelic_start_transaction(ini_get("newrelic.appname"));
  env_var_for_expects("GUID_ROOT", newrelic_get_linking_metadata()['span.id'] ?? '');
  echo "transaction started in the fiber\n";
  traced_in_fiber();
  Fiber::suspend();
}

newrelic_add_custom_tracer('traced_in_fiber');

$fiber = new Fiber('in_fiber');
$fiber->start();
$fiber->resume();
echo "fiber resumed\n";
