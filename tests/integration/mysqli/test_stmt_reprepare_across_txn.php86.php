<?php

/*
 * Copyright 2026 New Relic Corporation. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

/*DESCRIPTION
A statement prepared a second time with different SQL SHALL be reported with the SQL of the second prepare when it is executed in a later transaction.
mysqli_stmt_init is deprecated in PHP 8.6+.
Ensure the agent does not break when it is used in an application, record the generated E_DEPRECATED error.
*/

/*SKIPIF
<?php
require("skipif.inc");
if (version_compare(PHP_VERSION, "8.6", "<")) {
  die("skip: deprecation warning 8.6+ specific\n");
}
*/

/*INI
newrelic.transaction_tracer.explain_enabled = false
*/

/*EXPECT_REGEX
Deprecated: Method mysqli::stmt_init\(\) is deprecated since 8.6, use mysqli::prepare\(\) instead.*
executed
*/

/*EXPECT_METRICS_EXIST
Datastore/statement/MySQL/columns/select, 1
*/

/*EXPECT_METRICS_DONT_EXIST
Datastore/statement/MySQL/tables/select
Datastore/operation/MySQL/other
*/

/*EXPECT_TRACED_ERRORS
[
  "?? agent run id",
  [
    [
      "??",
      "OtherTransaction\/php__FILE__",
      "PHP Error 'E_DEPRECATED' with message 'Method mysqli::stmt_init() is deprecated since 8.6, use mysqli::prepare() instead' in __FILE__:??",
      "E_DEPRECATED",
      {
        "stack_trace": [],
        "agentAttributes": {},
        "intrinsics": {
          "totalTime": "??",
          "cpu_time": "??",
          "cpu_user_time": "??",
          "cpu_sys_time": "??",
          "guid": "??",
          "traceId": "??",
          "sampled": "??",
          "priority": "??"
        }
      },
      "?? transaction ID"
    ]
  ]
]
*/

require_once(realpath(dirname(__FILE__)) . '/mysqli.inc');

mysqli_report(MYSQLI_REPORT_OFF);

$link = mysqli_connect(
    $MYSQL_HOST,
    $MYSQL_USER,
    $MYSQL_PASSWD,
    $MYSQL_DB,
    $MYSQL_PORT,
    $MYSQL_SOCKET
);
if (false === $link) {
    echo "connect failed: " . mysqli_connect_error() . "\n";
    exit(1);
}

$tables = "SELECT TABLE_NAME FROM information_schema.tables WHERE table_name = 'TRIGGERS'";
$columns = "SELECT COLUMN_NAME FROM information_schema.columns WHERE column_name = 'TABLE_NAME'";

function split_transaction()
{
    newrelic_end_transaction();
    newrelic_start_transaction(ini_get("newrelic.appname"));
}

$stmt = $link->stmt_init();
if (true !== $stmt->prepare($tables) || true !== $stmt->prepare($columns)) {
    echo "prepare failed: " . $stmt->error . "\n";
    exit(1);
}

split_transaction();

$stmt->execute();
echo "executed\n";
$stmt->close();
