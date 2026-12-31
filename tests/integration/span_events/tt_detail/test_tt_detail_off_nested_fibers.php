<?php
/*
 * Copyright 2026 New Relic Corporation. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

/*DESCRIPTION
An application starts a fiber from a traced function that runs in another
fiber, and the new fiber suspends before it calls anything the agent records.
With newrelic.transaction_tracer.detail set to 0, the closures of both fibers
are not recorded. The function the inner fiber calls when it is resumed later
is a child of the traced function that started the inner fiber, as it would be
if it had been called by it: a fiber has a segment of its own for the work in
it, which is parented to the function that started the fiber.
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
inner started
outer started
main work done
inner resumed
outer finished
*/

/*EXPECT_SPAN_EVENTS
[
  "?? agent run id",
  {
    "reservoir_size": "??",
    "events_seen": 5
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
        "guid": "ENV[GUID_MAIN]",
        "name": "Custom\/main_work",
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
        "name": "Custom\/outer_work",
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
        "guid": "ENV[GUID_LATE]",
        "name": "Custom\/late_inner",
        "sampled": true,
        "parentId": "ENV[GUID_OUTER]",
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
        "name": "Custom\/after_work",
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
]
*/

require_once(realpath(dirname(__FILE__)) . '/../../../include/helpers.php');

$inner = null;

function outer_work() {
  global $inner;
  env_var_for_expects("GUID_OUTER", newrelic_get_linking_metadata()['span.id'] ?? '');
  time_nanosleep(0, 100 * 1000);
  $inner = new Fiber(function () {
    // prevent from optimizing this function away
    error_reporting(error_reporting());
    time_nanosleep(0, 100 * 1000);
    Fiber::suspend();
    late_inner();
  });
  $inner->start();
  echo 'inner started' . PHP_EOL;
}

function after_work() {
  env_var_for_expects("GUID_AFTER", newrelic_get_linking_metadata()['span.id'] ?? '');
  time_nanosleep(0, 100 * 1000);
}

function main_work() {
  env_var_for_expects("GUID_MAIN", newrelic_get_linking_metadata()['span.id'] ?? '');
  time_nanosleep(0, 100 * 1000);
  echo 'main work done' . PHP_EOL;
}

function late_inner() {
  env_var_for_expects("GUID_LATE", newrelic_get_linking_metadata()['span.id'] ?? '');
  time_nanosleep(0, 100 * 1000);
}

newrelic_add_custom_tracer('outer_work');
newrelic_add_custom_tracer('after_work');
newrelic_add_custom_tracer('main_work');
newrelic_add_custom_tracer('late_inner');

env_var_for_expects("GUID_ROOT", newrelic_get_linking_metadata()['span.id'] ?? '');

$outer = new Fiber(function () {
  // prevent from optimizing this function away
  error_reporting(error_reporting());
  time_nanosleep(0, 100 * 1000);
  outer_work();
  after_work();
  Fiber::suspend();
  echo 'outer finished' . PHP_EOL;
});

$outer->start();
echo 'outer started' . PHP_EOL;
main_work();
$inner->resume();
echo 'inner resumed' . PHP_EOL;
$outer->resume();
