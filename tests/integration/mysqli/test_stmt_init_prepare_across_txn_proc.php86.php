<?php

/*
 * Copyright 2026 New Relic Corporation. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

/*DESCRIPTION
A statement created with mysqli_stmt_init() and prepared with mysqli_stmt_prepare()
in one transaction SHALL be reported with its SQL when it is executed in the next transaction.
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
Deprecated: Function mysqli_stmt_init\(\) is deprecated since 8.6, use mysqli_prepare\(\) instead.*
executed
*/

/*EXPECT_METRICS_EXIST
Datastore/statement/MySQL/tables/select, 1
*/

/*EXPECT_METRICS_DONT_EXIST
Datastore/operation/MySQL/other
*/

/*EXPECT_TRACED_ERRORS
[
  "?? agent run id",
  [
    [
      "??",
      "OtherTransaction\/php__FILE__",
      "PHP Error 'E_DEPRECATED' with message 'Function mysqli_stmt_init() is deprecated since 8.6, use mysqli_prepare() instead' in __FILE__:??",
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

function split_transaction()
{
    newrelic_end_transaction();
    newrelic_start_transaction(ini_get("newrelic.appname"));
}

$stmt = mysqli_stmt_init($link);
if (true !== mysqli_stmt_prepare($stmt, $tables)) {
    echo "prepare failed: " . mysqli_stmt_error($stmt) . "\n";
    exit(1);
}

split_transaction();

mysqli_stmt_execute($stmt);
echo "executed\n";
mysqli_stmt_close($stmt);
