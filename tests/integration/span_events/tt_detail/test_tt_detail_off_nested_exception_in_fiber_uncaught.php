<?php
/*
 * Copyright 2026 New Relic Corporation. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

/*DESCRIPTION
An application runs a traced function in a fiber, and an unrecorded function
that it calls throws an exception that nothing catches. With
newrelic.transaction_tracer.detail set to 0, the traced function span and the
root span carry the error, the unrecorded function does not appear as a span,
and the agent reports one error for the transaction.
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
log_errors=0
display_errors=1
*/

/*EXPECT_REGEX
^\s*Fatal error: Uncaught Exception: deep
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
      {
        "error.message": "Uncaught exception 'Exception' with message 'deep' in __FILE__:??",
        "error.class": "Exception"
      }
    ],
    [
      {
        "category": "generic",
        "type": "Span",
        "guid": "ENV[GUID_FIBER_FN]",
        "name": "Custom\/fiber_fn",
        "sampled": true,
        "parentId": "ENV[GUID_ROOT]",
        "traceId": "??",
        "transactionId": "??",
        "timestamp": "??",
        "duration": "??",
        "priority": "??"
      },
      {},
      {
        "error.message": "Uncaught exception 'Exception' with message 'deep' in __FILE__:??",
        "error.class": "Exception"
      }
    ]
  ]
]
*/

/*EXPECT_TRACED_ERRORS
[
  "?? agent run id",
  [
    [
      "?? when",
      "OtherTransaction/php__FILE__",
      "Uncaught exception 'Exception' with message 'deep' in __FILE__:??",
      "Exception",
      {
        "stack_trace": "??",
        "agentAttributes": "??",
        "intrinsics": "??"
      },
      "?? transaction ID"
    ]
  ]
]
*/

/*EXPECT_ERROR_EVENTS
[
  "?? agent run id",
  {
    "reservoir_size": "??",
    "events_seen": 1
  },
  [
    [
      {
        "type": "TransactionError",
        "timestamp": "??",
        "error.class": "Exception",
        "error.message": "Uncaught exception 'Exception' with message 'deep' in __FILE__:??",
        "transactionName": "OtherTransaction\/php__FILE__",
        "duration": "??",
        "nr.transactionGuid": "??",
        "guid": "??",
        "sampled": true,
        "priority": "??",
        "traceId": "??",
        "spanId": "??"
      },
      {},
      {}
    ]
  ]
]
*/

require_once(realpath(dirname(__FILE__)) . '/../../../include/helpers.php');

function thrower() {
  // prevent from optimizing this function away
  error_reporting(error_reporting());
  time_nanosleep(0, 100 * 1000);
  throw new Exception('deep');
}

function fiber_fn() {
  env_var_for_expects("GUID_FIBER_FN", newrelic_get_linking_metadata()['span.id'] ?? '');
  Fiber::suspend();
  thrower();
}

newrelic_add_custom_tracer('fiber_fn');
env_var_for_expects("GUID_ROOT", newrelic_get_linking_metadata()['span.id'] ?? '');
$fiber = new Fiber('fiber_fn');
$fiber->start();
$fiber->resume();
echo 'Should not see this.' . PHP_EOL;
