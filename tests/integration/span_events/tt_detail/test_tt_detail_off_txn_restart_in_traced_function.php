<?php
/*
 * Copyright 2026 New Relic Corporation. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

/*DESCRIPTION
An application calls a user function that is registered as a custom tracer.
The function ends the transaction and starts a new one, then calls a long
running user function and returns. With newrelic.transaction_tracer.detail set to 0, the end of the
call finds a segment that is not the one that its beginning started. The agent
SHALL NOT break: the new transaction is reported and does not contain the
long running function.
*/

/*SKIPIF
<?php
if (version_compare(PHP_VERSION, "8.0", "<")) {
  die("skip: the setting applies to the observer hooks, PHP 8.0+ required\n");
}
*/

/*INI
newrelic.transaction_tracer.detail = 0
newrelic.special.expensive_node_min = 50us
*/

/*EXPECT
transaction restarted
long_function called
No alarms and no surprises.
*/

/*EXPECT_SPAN_EVENTS
[
  "?? agent run id",
  {
    "reservoir_size": 10000,
    "events_seen": 3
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
        "name": "<unknown>",
        "timestamp": "??",
        "duration": "??",
        "priority": "??",
        "sampled": true,
        "parentId": "??"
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

function long_function()
{
  // prevent from optimizing this function away
  error_reporting(error_reporting());
  // 100 microseconds (= 2 x newrelic.special.expensive_node_min)
  time_nanosleep(0, 100 * 1000);
  echo 'long_function called' . PHP_EOL;
}

function traced_function()
{
  newrelic_end_transaction();
  newrelic_start_transaction(ini_get("newrelic.appname"));
  echo 'transaction restarted' . PHP_EOL;
  long_function();
}

newrelic_add_custom_tracer('traced_function');

traced_function();

echo 'No alarms and no surprises.' . PHP_EOL;
