<?php
/*
 * Copyright 2026 New Relic Corporation. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

/*DESCRIPTION
An application catches an exception in an unrecorded function, wraps it in a new
exception and throws that, and a traced function further up catches the new
exception. With newrelic.transaction_tracer.detail set to 0, the unrecorded
functions do not appear as spans, the traced function that catches the exception
carries no error, and the agent reports no error.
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
caught: wrapped: deep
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
        "guid": "ENV[GUID_CATCHER]",
        "name": "Custom\/catcher",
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

function wrapper() {
  try {
    thrower();
  } catch (Exception $e) {
    throw new RuntimeException('wrapped: ' . $e->getMessage(), 0, $e);
  }
}

function catcher() {
  env_var_for_expects("GUID_CATCHER", newrelic_get_linking_metadata()['span.id'] ?? '');
  try {
    wrapper();
  } catch (RuntimeException $e) {
    echo 'caught: ' . $e->getMessage() . PHP_EOL;
  }
}

newrelic_add_custom_tracer('catcher');
env_var_for_expects("GUID_ROOT", newrelic_get_linking_metadata()['span.id'] ?? '');
catcher();
