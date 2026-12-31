<?php
/*
 * Copyright 2026 New Relic Corporation. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

/*DESCRIPTION
An application runs a long running closure in a fiber, and the closure calls a
user function registered as a custom tracer. With
newrelic.transaction_tracer.detail set to 0, the closure does not appear as a
span in span events, and the span of the custom tracer is a child of the nearest
function that is recorded, here the root of the transaction.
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
fiber started
traced_in_fiber called
fiber finished
*/

/*EXPECT_SPAN_EVENTS
[
  "?? agent run id",
  {
    "reservoir_size": "??",
    "events_seen": 2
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
        "guid": "ENV[GUID_FIBER_LEAF]",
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
]
*/

require_once(realpath(dirname(__FILE__)) . '/../../../include/helpers.php');

function traced_in_fiber() {
  env_var_for_expects("GUID_FIBER_LEAF", newrelic_get_linking_metadata()['span.id'] ?? '');
  time_nanosleep(0, 100 * 1000);
  echo 'traced_in_fiber called' . PHP_EOL;
}

newrelic_add_custom_tracer('traced_in_fiber');

env_var_for_expects("GUID_ROOT", newrelic_get_linking_metadata()['span.id'] ?? '');

$fiber = new Fiber(function () {
  // prevent from optimizing this function away
  error_reporting(error_reporting());
  // 100 microseconds is 2 x newrelic.special.expensive_node_min
  time_nanosleep(0, 100 * 1000);
  Fiber::suspend();
  traced_in_fiber();
});

$fiber->start();
echo 'fiber started' . PHP_EOL;
$fiber->resume();
echo 'fiber finished' . PHP_EOL;
