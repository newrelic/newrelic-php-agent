<?php
/*
 * Copyright 2026 New Relic Corporation. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */


/*DESCRIPTION
An application calls a long running user function and a user function that is
listed in newrelic.transaction_tracer.custom. With user functions disabled,
only the calls of the listed function appear as spans in span events.
*/
/*SKIPIF
<?php
if (version_compare(PHP_VERSION, "8.0", "<")) {
  die("skip: the setting applies to the observer hooks, PHP 8.0+ required\n");
}
*/


/*INI
newrelic.transaction_tracer.user_functions_enabled = false
newrelic.special.expensive_node_min = 50us
newrelic.transaction_tracer.custom = "traced_function"
*/

/*EXPECT
long_function called
traced_function called
No alarms and no surprises.
*/

/*EXPECT_SPAN_EVENTS
[
  "?? agent run id",
  {
    "reservoir_size": 10000,
    "events_seen": 2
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
    ],
    [
      {
        "category": "generic",
        "type": "Span",
        "guid": "??",
        "traceId": "??",
        "transactionId": "??",
        "name": "Custom\/traced_function",
        "timestamp": "??",
        "duration": "??",
        "priority": "??",
        "sampled": true,
        "parentId": "??"
      },
      {},
      {}
    ]
  ]
]
*/

function long_function()
{
  error_reporting(error_reporting()); // prevent from optimizing this function away
  time_nanosleep(0, 100 * 1000); // 100 microseconds should be enough (= 2 x newrelic.special.expensive_node_min)
  echo 'long_function called' . PHP_EOL;
}

function traced_function()
{
  error_reporting(error_reporting()); // prevent from optimizing this function away
  time_nanosleep(0, 50000); // force non-zero duration for the segment not to be dropped.
  echo 'traced_function called' . PHP_EOL;
}

// This call will not be a span in span events
long_function();

// This call will be a span in span events
traced_function();

echo 'No alarms and no surprises.'  . PHP_EOL;
