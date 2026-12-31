<?php
/*
 * Copyright 2026 New Relic Corporation. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

/*DESCRIPTION
An application calls a long running user function that has no specific
instrumentation, and that function calls a user function registered as a custom
tracer. With newrelic.transaction_tracer.detail set to 0, the first function
does not appear as a span in span events, and the span of the custom tracer is a
child of the nearest function that is recorded, here the root of the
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
*/

/*EXPECT
level2 called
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
      {}
    ]
  ]
]
*/

require_once(realpath(dirname(__FILE__)) . '/../../../include/helpers.php');

function level2() {
  env_var_for_expects("GUID_LEVEL2", newrelic_get_linking_metadata()['span.id'] ?? '');
  time_nanosleep(0, 100 * 1000);
  echo 'level2 called' . PHP_EOL;
}

function level1() {
  // prevent from optimizing this function away
  error_reporting(error_reporting());
  // 100 microseconds is 2 x newrelic.special.expensive_node_min
  time_nanosleep(0, 100 * 1000);
  level2();
}

newrelic_add_custom_tracer('level2');

env_var_for_expects("GUID_ROOT", newrelic_get_linking_metadata()['span.id'] ?? '');

level1();
