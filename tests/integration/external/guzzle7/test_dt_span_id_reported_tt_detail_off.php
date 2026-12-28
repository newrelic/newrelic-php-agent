<?php
/*
 * Copyright 2026 New Relic Corporation. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

/*DESCRIPTION
The span ID in the traceparent header that the agent adds to a Guzzle 7
request must belong to a span that is reported, otherwise the downstream
transaction cannot attach to the trace and is shown with a missing parent. The
External span of the request is expected to be a child of the span whose ID is
in the header. With newrelic.transaction_tracer.detail = 0 no segment is started for the closure of the agent's Guzzle middleware that adds the headers, so the span ID in them belongs to the closest segment of a function that is recorded, here the root segment.
*/

/*SKIPIF
<?php
require("skipif.inc");
*/

/*INI
newrelic.distributed_tracing_enabled = true
newrelic.distributed_tracing_exclude_newrelic_header = true
newrelic.cross_application_tracer.enabled = false
newrelic.transaction_tracer.threshold = 0
newrelic.transaction_tracer.detail = 0
*/

/*EXPECT
traceparent=found tracestate=found X-NewRelic-ID=missing X-NewRelic-Transaction=missing tracing endpoint reached
*/

/*EXPECT_SPAN_EVENTS_LIKE
[
    [
      {
        "traceId": "??",
        "duration": "??",
        "transactionId": "??",
        "name": "External\/127.0.0.1\/all",
        "guid": "??",
        "type": "Span",
        "category": "http",
        "priority": "??",
        "sampled": true,
        "timestamp": "??",
        "parentId": "ENV[HEADER_SPAN_ID]",
        "span.kind": "client",
        "component": "Guzzle 6"
      },
      {},
      {
        "http.url": "??",
        "http.method": "GET",
        "http.statusCode": 200
      }
    ]
]
*/

require_once(realpath(dirname(__FILE__)) . '/../../../include/config.php');
require_once(realpath(dirname(__FILE__)) . '/../../../include/helpers.php');
require_once(realpath(dirname(__FILE__)) . '/../../../include/unpack_guzzle.php');
require_guzzle(7);

$url = "http://" . make_tracing_url(realpath(dirname(__FILE__)) .  '/../../../include/tracing_endpoint.php');

use GuzzleHttp\Client;

/* Keep the traceparent header of the request that is sent. */
$traceparent = '';
$client = new Client();
$response = $client->get($url, array(
    'on_stats' => function ($stats) use (&$traceparent) {
        $traceparent = $stats->getRequest()->getHeaderLine('traceparent');
    }));
echo $response->getBody();

/* traceparent is 00-<trace id>-<parent span id>-<flags>. */
$parts = explode('-', $traceparent);
env_var_for_expects('HEADER_SPAN_ID', (4 === count($parts)) ? $parts[2] : '');
