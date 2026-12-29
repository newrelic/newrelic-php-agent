<?php
/*
 * Copyright 2026 New Relic Corporation. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

/*DESCRIPTION
An application calls an unrecorded function that catches an exception thrown by
an unrecorded function two levels below a traced function. The exception passes
through the traced function. With newrelic.transaction_tracer.detail set to 0,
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
      "guid": "ENV[GUID_MIDDLE]",
      "name": "Custom\/middle",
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

function below_middle() {
  thrower();
}

function middle() {
  env_var_for_expects("GUID_MIDDLE", newrelic_get_linking_metadata()['span.id'] ?? '');
  below_middle();
}

function outer_catcher() {
  // prevent from optimizing this function away
  error_reporting(error_reporting());
  try {
    middle();
  } catch (Exception $e) {
    echo 'caught: ' . $e->getMessage() . PHP_EOL;
  }
}

newrelic_add_custom_tracer('middle');
env_var_for_expects("GUID_ROOT", newrelic_get_linking_metadata()['span.id'] ?? '');
outer_catcher();
