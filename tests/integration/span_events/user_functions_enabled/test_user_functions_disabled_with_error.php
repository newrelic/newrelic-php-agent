<?php
/*
 * Copyright 2026 New Relic Corporation. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */


/*DESCRIPTION
An application calls a user function that raises an uncaught error. With user
functions disabled, the function does not appear as a span in span events, and
the agent reports the error as an error of the transaction.
*/
/*SKIPIF
<?php
if (version_compare(PHP_VERSION, "8.0", "<")) {
  die("skip: the setting applies to the observer hooks, PHP 8.0+ required
");
}
*/


/*INI
newrelic.transaction_tracer.user_functions_enabled = false
newrelic.special.expensive_node_min = 50us
log_errors=0
display_errors=1
*/

/*EXPECT_REGEX
^\s*Fatal error: Uncaught Error: I'm covered in bees!!!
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
      {
        "error.message": "Uncaught exception 'Error' with message 'I'm covered in bees!!!' in __FILE__:??",
        "error.class": "Error"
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
      "Uncaught exception 'Error' with message 'I'm covered in bees!!!' in __FILE__:??",
      "Error",
      {
        "stack_trace": [
          " in custom_function_not_exceeding_tt_detail_threshold_but_throwing_error called at __FILE__ (??)"
        ],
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
        "error.class": "Error",
        "error.message": "Uncaught exception 'Error' with message 'I'm covered in bees!!!' in __FILE__:??",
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

function custom_function_not_exceeding_tt_detail_threshold_but_throwing_error() {
  error_reporting(error_reporting()); // prevent from optimizing this function away
  throw new Error("I'm covered in bees!!!");
  echo 'custom_function_not_exceeding_tt_detail_threshold_but_throwing_error called' . PHP_EOL;
}

custom_function_not_exceeding_tt_detail_threshold_but_throwing_error();

echo 'Should not see this.'  . PHP_EOL;
