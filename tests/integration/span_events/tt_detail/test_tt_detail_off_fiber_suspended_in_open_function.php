<?php
/*
 * Copyright 2026 New Relic Corporation. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

/*DESCRIPTION
An application suspends a fiber inside an unrecorded function that a traced
function called. While the fiber is suspended, the main context calls another
traced function. With newrelic.transaction_tracer.detail set to 0, the function
the main context calls is a child of the root, and the function the fiber calls
after it is resumed is a child of the traced function the fiber suspended in.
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
fiber suspended
main work done
fiber resumed
*/

/*EXPECT_SPAN_EVENTS
[
  "?? agent run id",
  {
    "reservoir_size": "??",
    "events_seen": 4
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
        "guid": "ENV[GUID_OPEN]",
        "name": "Custom\/suspends_while_open",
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
        "guid": "ENV[GUID_AFTER]",
        "name": "Custom\/after_resume",
        "sampled": true,
        "parentId": "ENV[GUID_OPEN]",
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
        "guid": "ENV[GUID_MAIN]",
        "name": "Custom\/main_while_suspended",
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

function suspender() {
  // prevent from optimizing this function away
  error_reporting(error_reporting());
  time_nanosleep(0, 100 * 1000);
  Fiber::suspend();
  time_nanosleep(0, 100 * 1000);
}

function suspends_while_open() {
  env_var_for_expects("GUID_OPEN", newrelic_get_linking_metadata()['span.id'] ?? '');
  suspender();
  after_resume();
}

function main_while_suspended() {
  env_var_for_expects("GUID_MAIN", newrelic_get_linking_metadata()['span.id'] ?? '');
  time_nanosleep(0, 100 * 1000);
  echo 'main work done' . PHP_EOL;
}

function after_resume() {
  env_var_for_expects("GUID_AFTER", newrelic_get_linking_metadata()['span.id'] ?? '');
  time_nanosleep(0, 100 * 1000);
}

newrelic_add_custom_tracer('suspends_while_open');
newrelic_add_custom_tracer('main_while_suspended');
newrelic_add_custom_tracer('after_resume');

env_var_for_expects("GUID_ROOT", newrelic_get_linking_metadata()['span.id'] ?? '');

$fiber = new Fiber('suspends_while_open');
$fiber->start();
echo 'fiber suspended' . PHP_EOL;
main_while_suspended();
$fiber->resume();
echo 'fiber resumed' . PHP_EOL;
