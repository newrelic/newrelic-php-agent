<?php
/*
 * Copyright 2026 New Relic Corporation. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

/*DESCRIPTION
An application iterates over two generators that each take a long time to
produce a value. One generator is registered as a custom tracer with
newrelic_add_custom_tracer(), the other has no specific instrumentation. A
generator begins and ends once for every resume, and the last resume ends the
generator. With newrelic.transaction_tracer.detail set to 0, the registered generator appears in
span events and the other one does not, and every resume of a generator ends
the segment that it began, or none.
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
plain_generator: 0
plain_generator: 1
traced_generator: 0
traced_generator: 1
No alarms and no surprises.
*/

/*EXPECT_SPAN_EVENTS
[
  "?? agent run id",
  {
    "reservoir_size": 10000,
    "events_seen": 4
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
        "name": "Custom\/traced_generator",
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
        "name": "Custom\/traced_generator",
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
        "name": "Custom\/traced_generator",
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

function plain_generator()
{
  for ($i = 0; $i < 2; $i++) {
    // prevent from optimizing this function away
    error_reporting(error_reporting());
    // 100 microseconds (= 2 x newrelic.special.expensive_node_min)
    time_nanosleep(0, 100 * 1000);
    yield $i;
  }
  // the resume that ends the generator is long enough to be recorded
  time_nanosleep(0, 100 * 1000);
}

function traced_generator()
{
  for ($i = 0; $i < 2; $i++) {
    // prevent from optimizing this function away
    error_reporting(error_reporting());
    time_nanosleep(0, 100 * 1000);
    yield $i;
  }
  // the resume that ends the generator is long enough to be recorded
  time_nanosleep(0, 100 * 1000);
}

newrelic_add_custom_tracer('traced_generator');

foreach (plain_generator() as $value) {
  echo 'plain_generator: ' . $value . PHP_EOL;
}

foreach (traced_generator() as $value) {
  echo 'traced_generator: ' . $value . PHP_EOL;
}

echo 'No alarms and no surprises.' . PHP_EOL;
