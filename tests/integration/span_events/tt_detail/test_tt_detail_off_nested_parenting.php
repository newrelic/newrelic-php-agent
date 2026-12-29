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
traced_leaf called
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
      "guid": "ENV[GUID_LEAF]",
      "name": "Custom\/traced_leaf",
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
*/

require_once(realpath(dirname(__FILE__)) . '/../../../include/helpers.php');

function traced_leaf() {
  env_var_for_expects("GUID_LEAF", newrelic_get_linking_metadata()['span.id'] ?? '');
  time_nanosleep(0, 100 * 1000);
  echo 'traced_leaf called' . PHP_EOL;
}

function untraced_middle() {
  // prevent from optimizing this function away
  error_reporting(error_reporting());
  // 100 microseconds is 2 x newrelic.special.expensive_node_min
  time_nanosleep(0, 100 * 1000);
  traced_leaf();
}

newrelic_add_custom_tracer('traced_leaf');

env_var_for_expects("GUID_ROOT", newrelic_get_linking_metadata()['span.id'] ?? '');

untraced_middle();
