<?php
/*
 * Copyright 2026 New Relic Corporation. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

/*DESCRIPTION
An application starts three fibers in one order and resumes them in the reverse
order. Each fiber runs a traced function that calls an unrecorded helper, which
calls another traced function. With newrelic.transaction_tracer.detail set to 0,
the inner traced function of each fiber is a child of the traced function of the
same fiber, and the traced function of each fiber is a child of the root, in
whatever order the fibers run.
*/

/*SKIPIF
<?php
if (version_compare(PHP_VERSION, "8.1", "<")) {
  die("skip: PHP 8.1+ required for fibers\n");
}
*/

/*INI
newrelic.distributed_tracing_enabled = 1
newrelic.transaction_tracer.detail = 0
newrelic.special.expensive_node_min = 50us
newrelic.fibers.disabled = false
*/

/*EXPECT
started 1
started 2
started 3
resumed 3
resumed 2
resumed 1
*/

/*EXPECT_SPAN_EVENTS
[
  "?? agent run id",
  {
    "reservoir_size": "??",
    "events_seen": 7
  },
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
        "guid": "ENV[GUID_FN1]",
        "name": "Custom\/fiber_fn_1",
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
        "guid": "ENV[GUID_LEAF1]",
        "name": "Custom\/fiber_leaf_1",
        "sampled": true,
        "parentId": "ENV[GUID_FN1]",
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
        "guid": "ENV[GUID_FN2]",
        "name": "Custom\/fiber_fn_2",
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
        "guid": "ENV[GUID_LEAF2]",
        "name": "Custom\/fiber_leaf_2",
        "sampled": true,
        "parentId": "ENV[GUID_FN2]",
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
        "guid": "ENV[GUID_FN3]",
        "name": "Custom\/fiber_fn_3",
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
        "guid": "ENV[GUID_LEAF3]",
        "name": "Custom\/fiber_leaf_3",
        "sampled": true,
        "parentId": "ENV[GUID_FN3]",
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
]
*/

require_once(realpath(dirname(__FILE__)) . '/../../../include/helpers.php');

function helper($leaf) {
  // prevent from optimizing this function away
  error_reporting(error_reporting());
  time_nanosleep(0, 100 * 1000);
  $leaf();
}

function fiber_leaf_1() {
  env_var_for_expects("GUID_LEAF1", newrelic_get_linking_metadata()['span.id'] ?? '');
  time_nanosleep(0, 100 * 1000);
}

function fiber_fn_1() {
  env_var_for_expects("GUID_FN1", newrelic_get_linking_metadata()['span.id'] ?? '');
  Fiber::suspend();
  helper('fiber_leaf_1');
}

newrelic_add_custom_tracer('fiber_leaf_1');
newrelic_add_custom_tracer('fiber_fn_1');

function fiber_leaf_2() {
  env_var_for_expects("GUID_LEAF2", newrelic_get_linking_metadata()['span.id'] ?? '');
  time_nanosleep(0, 100 * 1000);
}

function fiber_fn_2() {
  env_var_for_expects("GUID_FN2", newrelic_get_linking_metadata()['span.id'] ?? '');
  Fiber::suspend();
  helper('fiber_leaf_2');
}

newrelic_add_custom_tracer('fiber_leaf_2');
newrelic_add_custom_tracer('fiber_fn_2');

function fiber_leaf_3() {
  env_var_for_expects("GUID_LEAF3", newrelic_get_linking_metadata()['span.id'] ?? '');
  time_nanosleep(0, 100 * 1000);
}

function fiber_fn_3() {
  env_var_for_expects("GUID_FN3", newrelic_get_linking_metadata()['span.id'] ?? '');
  Fiber::suspend();
  helper('fiber_leaf_3');
}

newrelic_add_custom_tracer('fiber_leaf_3');
newrelic_add_custom_tracer('fiber_fn_3');

env_var_for_expects("GUID_ROOT", newrelic_get_linking_metadata()['span.id'] ?? '');

$fibers = [];
foreach ([1, 2, 3] as $i) {
  $fibers[$i] = new Fiber('fiber_fn_' . $i);
  $fibers[$i]->start();
  echo 'started ' . $i . PHP_EOL;
}

foreach ([3, 2, 1] as $i) {
  $fibers[$i]->resume();
  echo 'resumed ' . $i . PHP_EOL;
}
