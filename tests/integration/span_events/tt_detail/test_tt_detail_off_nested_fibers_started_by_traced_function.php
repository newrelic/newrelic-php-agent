<?php
/*
 * Copyright 2026 New Relic Corporation. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

/*DESCRIPTION
An application calls a traced function from a fiber. The traced function starts
a second fiber, and the second fiber calls another traced function before it
suspends, while the function that started it is still running. The entry
closures of both fibers are not recorded, because
newrelic.transaction_tracer.detail is 0. The function that the second fiber
calls is a child of the function that started the fiber, as it would be if it
had been called by it: a fiber has a segment of its own for the work in it,
which is parented to the function that started the fiber.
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
late_inner called
inner started
outer finished
*/

/*EXPECT_SPAN_EVENTS
[
  "?? agent run id",
  {
    "reservoir_size": "??",
    "events_seen": 3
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
    ]
  ]
]
*/

require_once(realpath(dirname(__FILE__)) . '/../../../include/helpers.php');

function outer_work() {
  env_var_for_expects("GUID_OUTER", newrelic_get_linking_metadata()['span.id'] ?? '');
  time_nanosleep(0, 100 * 1000);
  $inner = new Fiber(function () {
    // prevent from optimizing this function away
    error_reporting(error_reporting());
    time_nanosleep(0, 100 * 1000);
    late_inner();
    Fiber::suspend();
  });
  $inner->start();
  echo 'inner started' . PHP_EOL;
  $inner->resume();
}

function late_inner() {
  env_var_for_expects("GUID_LATE", newrelic_get_linking_metadata()['span.id'] ?? '');
  time_nanosleep(0, 100 * 1000);
  echo 'late_inner called' . PHP_EOL;
}

newrelic_add_custom_tracer('outer_work');
newrelic_add_custom_tracer('late_inner');

env_var_for_expects("GUID_ROOT", newrelic_get_linking_metadata()['span.id'] ?? '');

$outer = new Fiber(function () {
  // prevent from optimizing this function away
  error_reporting(error_reporting());
  time_nanosleep(0, 100 * 1000);
  outer_work();
});

$outer->start();
echo 'outer finished' . PHP_EOL;
