<?php
/*
 * Copyright 2026 New Relic Corporation. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

/*DESCRIPTION
An application starts a fiber whose entry function is not recorded. The fiber
suspends inside a traced function and is never resumed: the application drops
it. PHP unwinds the fiber when it is destroyed, so the traced function ends.
With newrelic.transaction_tracer.detail set to 0 the fiber has a segment of its
own, which ends when its entry function ends, here when PHP unwinds the fiber.
The traced function is a child of the transaction's root span, and no segment
stays open.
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
fiber dropped
done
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
        "guid": "ENV[GUID_WORK]",
        "name": "Custom\/suspended_work",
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

function suspended_work() {
  env_var_for_expects("GUID_WORK", newrelic_get_linking_metadata()['span.id'] ?? '');
  time_nanosleep(0, 100 * 1000);
  Fiber::suspend();
  time_nanosleep(0, 100 * 1000);
}

newrelic_add_custom_tracer('suspended_work');

env_var_for_expects("GUID_ROOT", newrelic_get_linking_metadata()['span.id'] ?? '');

$fiber = new Fiber(function () {
  // prevent from optimizing this function away
  error_reporting(error_reporting());
  suspended_work();
});

$fiber->start();
echo 'fiber started' . PHP_EOL;
$fiber = null;
echo 'fiber dropped' . PHP_EOL;
echo 'done' . PHP_EOL;
