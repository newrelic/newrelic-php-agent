<?php
/*
 * Copyright 2026 New Relic Corporation. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

/*DESCRIPTION
An application runs a fiber whose function is an internal function that calls no
PHP code (strlen), then calls a function that is not recorded. With
newrelic.transaction_tracer.detail set to 0 the fiber's entry is not a user
function, so nothing marks the next call as the entry of a fiber: the function
has no segment, and the span ID it reads is the root span's.
*/

/*SKIPIF
<?php
if (version_compare(PHP_VERSION, "8.1", "<")) {
  die("skip: PHP 8.1+ required for fibers\n");
}
*/

/*INI
newrelic.distributed_tracing_enabled = 1
newrelic.transaction_tracer.detail = 0
newrelic.special.expensive_node_min = 50us
newrelic.fibers.disabled = false
*/

/*EXPECT
fiber finished
span id is the root's
done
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
        "guid": "??",
        "name": "Custom\/traced_work",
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

function traced_work() {
  time_nanosleep(0, 100 * 1000);
}

newrelic_add_custom_tracer('traced_work');

function plain($root) {
  $id = newrelic_get_linking_metadata()['span.id'] ?? '';
  echo ($id === $root ? "span id is the root's" : 'span id is not the root\'s') . PHP_EOL;
  traced_work();
}

$root = newrelic_get_linking_metadata()['span.id'] ?? '';
env_var_for_expects("GUID_ROOT", $root);

$fiber = new Fiber('strlen');
$fiber->start('abc');
echo 'fiber finished' . PHP_EOL;

plain($root);
echo 'done' . PHP_EOL;
