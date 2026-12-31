<?php
/*
 * Copyright 2026 New Relic Corporation. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

/*DESCRIPTION
An application starts a fiber a, which calls a traced function. The traced
function starts a fiber b, which calls another traced function, which starts a
fiber c. An unrecorded function in c starts a fiber d, which calls a third
traced function. With newrelic.transaction_tracer.detail set to 0 the entry
closures of the fibers and the unrecorded function are not recorded. The first
traced function is a child of the root. Each of the others is a child of the
traced function that started the fiber it runs in, as it would be if it had
been called by it, however many fibers and unrecorded functions are in between.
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
done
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
        "guid": "ENV[GUID_A]",
        "name": "Custom\/a_fn",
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
        "guid": "ENV[GUID_B]",
        "name": "Custom\/b_fn",
        "sampled": true,
        "parentId": "ENV[GUID_A]",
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
        "guid": "ENV[GUID_D]",
        "name": "Custom\/d_fn",
        "sampled": true,
        "parentId": "ENV[GUID_B]",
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

function d_fn() {
  env_var_for_expects("GUID_D", newrelic_get_linking_metadata()['span.id'] ?? '');
  time_nanosleep(0, 100 * 1000);
}

function unrecorded() {
  $d = new Fiber(function () {
    // prevent from optimizing this function away
    error_reporting(error_reporting());
    d_fn();
  });
  $d->start();
}

function b_fn() {
  env_var_for_expects("GUID_B", newrelic_get_linking_metadata()['span.id'] ?? '');
  time_nanosleep(0, 100 * 1000);
  $c = new Fiber(function () {
    error_reporting(error_reporting());
    unrecorded();
  });
  $c->start();
}

function a_fn() {
  env_var_for_expects("GUID_A", newrelic_get_linking_metadata()['span.id'] ?? '');
  time_nanosleep(0, 100 * 1000);
  $b = new Fiber(function () {
    error_reporting(error_reporting());
    b_fn();
  });
  $b->start();
}

newrelic_add_custom_tracer('a_fn');
newrelic_add_custom_tracer('b_fn');
newrelic_add_custom_tracer('d_fn');

env_var_for_expects("GUID_ROOT", newrelic_get_linking_metadata()['span.id'] ?? '');

$a = new Fiber(function () {
  error_reporting(error_reporting());
  a_fn();
});
$a->start();

echo 'done' . PHP_EOL;
