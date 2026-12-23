<?php
/*
 * Copyright 2026 New Relic Corporation. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */


/*DESCRIPTION
An application calls a long running user function and a user function that is
registered as a custom tracer with newrelic_add_custom_tracer(). With user
functions disabled, only the calls of the custom tracer made after it was
registered appear as spans in span events.
*/
/*SKIPIF
<?php
if (version_compare(PHP_VERSION, "8.0", "<")) {
  die("skip: the setting applies to the observer hooks, PHP 8.0+ required\n");
}
*/


/*INI
newrelic.instrumentation.user_functions_enabled = false
newrelic.special.expensive_node_min = 50us
*/

/*EXPECT
long_function called
traced_function called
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
  // prevent from optimizing this function away
  error_reporting(error_reporting());
  // 100 microseconds should be enough (= 2 x expensive_node_min)
  time_nanosleep(0, 100 * 1000);
  echo 'long_function called' . PHP_EOL;
}

function traced_function()
{
  // prevent from optimizing this function away
  error_reporting(error_reporting());
  // force non-zero duration for the segment not to be dropped.
  time_nanosleep(0, 50000);
  echo 'traced_function called' . PHP_EOL;
}

// These calls will not be a span in span events
long_function();
traced_function();

// Add a custom wrapper so that all future calls are recorded as spans
newrelic_add_custom_tracer('traced_function');

// This call will not be a span in span events
long_function();

// This call will be a span in span events
traced_function();

echo 'No alarms and no surprises.'  . PHP_EOL;
