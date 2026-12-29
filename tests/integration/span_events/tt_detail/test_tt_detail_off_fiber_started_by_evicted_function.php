<?php
/*
 * Copyright 2026 New Relic Corporation. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

/*DESCRIPTION
A traced function that runs in a fiber starts a second fiber, which suspends
before it calls anything the agent records. The traced function ends, and many
longer traced functions follow, so that with a low segment limit the segment of
the first one is dropped: it is the shortest by far, also when the test runs
slowly. Then the second fiber is resumed and calls a traced function. With
newrelic.transaction_tracer.detail set to 0 the fiber has a segment of its own.
When the segment of the traced function that started the fiber is dropped, the
segment of the fiber becomes a child of its parent, so the traced function that
the fiber calls is a child of the parent of the dropped segment, here the root,
and nothing refers to the dropped segment.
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
newrelic.transaction_tracer.max_segments_cli = 6
newrelic.fibers.disabled = false
*/

/*EXPECT
done
*/

/*EXPECT_SPAN_EVENTS_LIKE
[
  [
    {
      "category": "generic",
      "type": "Span",
      "guid": "ENV[GUID_LATE]",
      "name": "Custom\/late_work",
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

$b = new Fiber(function () {
  // prevent from optimizing this function away
  error_reporting(error_reporting());
  Fiber::suspend();
  late_work();
});

function starter_fn() {
  global $b;
  time_nanosleep(0, 20 * 1000);
  $b->start();
}

function filler() {
  time_nanosleep(0, 20000 * 1000);
}

function late_work() {
  env_var_for_expects("GUID_LATE", newrelic_get_linking_metadata()['span.id'] ?? '');
  time_nanosleep(0, 30000 * 1000);
}

newrelic_add_custom_tracer('starter_fn');
newrelic_add_custom_tracer('filler');
newrelic_add_custom_tracer('late_work');

env_var_for_expects("GUID_ROOT", newrelic_get_linking_metadata()['span.id'] ?? '');

$a = new Fiber(function () {
  error_reporting(error_reporting());
  starter_fn();
});
$a->start();

for ($i = 0; $i < 12; $i++) {
  filler();
}

$b->resume();

echo 'done' . PHP_EOL;
