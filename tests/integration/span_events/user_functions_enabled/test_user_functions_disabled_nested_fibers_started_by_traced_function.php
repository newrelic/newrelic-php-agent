<?php
/*
 * Copyright 2026 New Relic Corporation. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

/*DESCRIPTION
An application calls a traced function from a fiber. The traced function starts
a second fiber, and the second fiber calls another traced function before it
suspends, while the function that started it is still running. The entry
closures of both fibers are not recorded, because user functions are disabled.
The function that the second fiber calls is a child of the nearest recorded
function on the call stack of its own fiber, which is the root of the
transaction, and not of the function that started the fiber. This is the
expected behavior, the same as for any function that is not recorded.
*/

/*SKIPIF
<?php
if (version_compare(PHP_VERSION, "8.1", "<")) {
  die("skip: PHP 8.1+ required for fibers\n");
}
*/

/*INI
newrelic.distributed_tracing_enabled = 1
newrelic.instrumentation.user_functions_enabled = false
newrelic.special.expensive_node_min = 50us
newrelic.fibers.disabled = false
*/

/*EXPECT
late_inner called
inner started
outer finished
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
