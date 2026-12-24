<?php
/*
 * Copyright 2026 New Relic Corporation. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

/*DESCRIPTION
With newrelic.transaction_tracer.detail = 0 the agent creates the segment of a
user function only when something needs it. Here a Datastore segment is recorded
first, inside a nested call, and the function asks for the span ID afterwards.
The Datastore segment must be parented as if the function had had its segment
from the start: the nested call is dropped, so its span's parent ID has to
equal the span ID from the header. That holds on every PHP version: the parent
is the kept function segment with the Observer API, and the root segment
without it.
*/

/*INI
newrelic.distributed_tracing_enabled = true
newrelic.distributed_tracing_exclude_newrelic_header = true
newrelic.cross_application_tracer.enabled = false
newrelic.transaction_tracer.threshold = 0
newrelic.transaction_tracer.detail = 0
*/

/*EXPECT
ok - insert function succeeded
ok - traceparent header is present
*/

/*EXPECT_SPAN_EVENTS_LIKE
[
    [
      {
        "type": "Span",
        "traceId": "??",
        "transactionId": "??",
        "sampled": true,
        "priority": "??",
        "name": "Datastore\/statement\/FakeDB\/other\/other",
        "guid": "??",
        "timestamp": "??",
        "duration": "??",
        "category": "datastore",
        "parentId": "ENV[HEADER_SPAN_ID]",
        "span.kind": "client",
        "component": "FakeDB"
      },
      {},
      {
        "db.instance": "unknown",
        "peer.hostname": "unknown",
        "peer.address": "unknown:unknown"
      }
    ]
]
*/

require_once(realpath(dirname(__FILE__)) . '/../../../include/helpers.php');
require_once(realpath(dirname(__FILE__)) . '/../../../include/tap.php');

function query()
{
    newrelic_record_datastore_segment(function () {
        time_nanosleep(0, 1000000);
    }, array(
        'product' => 'FakeDB',
    ));
}

function query_then_insert_headers()
{
    query();

    $headers = array();
    $inserted = newrelic_insert_distributed_trace_headers($headers);

    return array($inserted, $headers);
}

list($inserted, $headers) = query_then_insert_headers();

/* traceparent is 00-<trace id>-<parent span id>-<flags>. */
$traceparent = isset($headers['traceparent']) ? $headers['traceparent'] : '';
$parts = explode('-', $traceparent);
$has_span_id = (4 === count($parts)) && (1 === preg_match('/^[0-9a-f]{16}$/', $parts[2]));

tap_assert($inserted, 'insert function succeeded');
tap_assert($has_span_id, 'traceparent header is present');

/* Hand the span ID to the EXPECT_SPAN_EVENTS_LIKE block above. */
env_var_for_expects('HEADER_SPAN_ID', $has_span_id ? $parts[2] : '');
