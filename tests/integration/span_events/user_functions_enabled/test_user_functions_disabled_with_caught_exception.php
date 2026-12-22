<?php
/*
 * Copyright 2026 New Relic Corporation. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */


/*DESCRIPTION
An application calls a user function that throws an exception which its
caller catches. With user functions disabled, neither function appears as a
span in span events, and the agent reports no error because the exception does
not reach the top of the transaction.
*/
/*SKIPIF
<?php
if (version_compare(PHP_VERSION, "8.0", "<")) {
  die("skip: the setting applies to the observer hooks, PHP 8.0+ required\n");
}
*/


/*INI
newrelic.distributed_tracing_enabled = true
newrelic.distributed_tracing_exclude_newrelic_header = true
newrelic.cross_application_tracer.enabled = false
newrelic.transaction_tracer.user_functions_enabled = false
newrelic.special.expensive_node_min = 50us
log_errors=0
display_errors=1
*/

/*EXPECT
caught: I'm covered in bees!!!
*/

/*EXPECT_SPAN_EVENTS
[
  "?? agent run id",
  {
    "reservoir_size": 10000,
    "events_seen": 1
  },
  [
    [
      {
        "category": "generic",
        "type": "Span",
        "guid": "??",
        "traceId": "??",
        "transactionId": "??",
        "name": "OtherTransaction/php__FILE__",
        "timestamp": "??",
        "duration": "??",
        "priority": "??",
        "sampled": true,
        "nr.entryPoint": true,
        "transaction.name": "OtherTransaction/php__FILE__"
      },
      {},
      {}
    ]
  ]
]
*/

/*EXPECT_ERROR_EVENTS
null
*/

function inner() {
  error_reporting(error_reporting()); // prevent from optimizing this function away
  throw new Exception("I'm covered in bees!!!");
}

function outer() {
  try {
    inner();
  } catch (Exception $e) {
    echo 'caught: ' . $e->getMessage() . PHP_EOL;
  }
}

outer();
