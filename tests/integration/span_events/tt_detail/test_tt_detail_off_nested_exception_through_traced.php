<?php
/*
 * Copyright 2026 New Relic Corporation. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

/*DESCRIPTION
An application calls an unrecorded function that calls a traced function. An
unrecorded function two levels below the traced function throws an exception,
which passes through the traced function and is caught by the first function.
With newrelic.transaction_tracer.detail set to 0,
the traced function span carries the error, the root does not, and the agent
reports no error because the exception does not reach the top of the
transaction.
*/

/*SKIPIF
<?php
if (version_compare(PHP_VERSION, "8.0", "<")) {
  die("skip: the setting applies to the observer hooks, PHP 8.0+ required\n");
}
*/

/*INI
newrelic.distributed_tracing_enabled = 1
newrelic.transaction_tracer.detail = 0
newrelic.special.expensive_node_min = 50us
log_errors=0
display_errors=1
*/

/*EXPECT
caught: deep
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
        "guid": "ENV[GUID_LEVEL2]",
        "name": "Custom\/level2",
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
null
*/

/*EXPECT_ERROR_EVENTS
null
*/

require_once(realpath(dirname(__FILE__)) . '/../../../include/helpers.php');

function thrower() {
  // prevent from optimizing this function away
  error_reporting(error_reporting());
  time_nanosleep(0, 100 * 1000);
  throw new Exception('deep');
}

function level3() {
  thrower();
}

function level2() {
  env_var_for_expects("GUID_LEVEL2", newrelic_get_linking_metadata()['span.id'] ?? '');
  level3();
}

function level1() {
  // prevent from optimizing this function away
  error_reporting(error_reporting());
  try {
    level2();
  } catch (Exception $e) {
    echo 'caught: ' . $e->getMessage() . PHP_EOL;
  }
}

newrelic_add_custom_tracer('level2');
env_var_for_expects("GUID_ROOT", newrelic_get_linking_metadata()['span.id'] ?? '');
level1();
