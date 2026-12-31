<?php
/*
 * Copyright 2026 New Relic Corporation. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

/*DESCRIPTION
An application calls a function that registers itself as a custom tracer while
it runs, from a traced function that calls another traced function afterwards.
With newrelic.transaction_tracer.detail set to 0, the first call of the function
gets no span and does not end the segment of its caller, so the traced function
called after it is still a child of the caller. The second call of the function
gets a span.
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
done
*/

/*EXPECT_SPAN_EVENTS
[
  "?? agent run id",
  {
    "reservoir_size": "??",
    "events_seen": 6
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
        "guid": "ENV[GUID_P1]",
        "name": "Custom\/parent_fn",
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
    ],
    [
      {
        "category": "generic",
        "type": "Span",
        "guid": "ENV[GUID_A1]",
        "name": "Custom\/after_fn",
        "sampled": true,
        "parentId": "ENV[GUID_P1]",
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
        "guid": "ENV[GUID_P2]",
        "name": "Custom\/parent_fn",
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
    ],
    [
      {
        "category": "generic",
        "type": "Span",
        "guid": "ENV[GUID_T2]",
        "name": "Custom\/target_fn",
        "sampled": true,
        "parentId": "ENV[GUID_P2]",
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
        "guid": "ENV[GUID_A2]",
        "name": "Custom\/after_fn",
        "sampled": true,
        "parentId": "ENV[GUID_P2]",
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

function target_fn($n) {
  // prevent from optimizing this function away
  error_reporting(error_reporting());
  newrelic_add_custom_tracer('target_fn');
  if (2 == $n) {
    env_var_for_expects("GUID_T2", newrelic_get_linking_metadata()['span.id'] ?? '');
  }
  time_nanosleep(0, 100 * 1000);
}

function after_fn($n) {
  env_var_for_expects("GUID_A" . $n, newrelic_get_linking_metadata()['span.id'] ?? '');
  time_nanosleep(0, 100 * 1000);
}

function parent_fn($n) {
  env_var_for_expects("GUID_P" . $n, newrelic_get_linking_metadata()['span.id'] ?? '');
  target_fn($n);
  after_fn($n);
}

newrelic_add_custom_tracer('parent_fn');
newrelic_add_custom_tracer('after_fn');

env_var_for_expects("GUID_ROOT", newrelic_get_linking_metadata()['span.id'] ?? '');

parent_fn(1);
parent_fn(2);
echo 'done' . PHP_EOL;
