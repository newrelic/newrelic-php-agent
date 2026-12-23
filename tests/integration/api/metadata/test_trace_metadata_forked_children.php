<?php
/*
 * Copyright 2020 New Relic Corporation. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

/*DESCRIPTION
Test that transactions started in processes forked from the same parent get
different trace ids. A long-running CLI server can fork its workers after the
agent has started, and each worker must draw its ids from its own random number
generator, not from its copy of the parent's.
*/

/*PHPMODULES
extension=pcntl.so
*/

/*INI
newrelic.distributed_tracing_enabled = true
*/

/*EXPECT
ok - forked children have different trace ids
*/

require_once(realpath(dirname(__FILE__)) . '/../../../include/tap.php');

/*
 * Warn here rather than in SKIPIF: the integration runner ignores a warn from
 * SKIPIF unless -warnisfail is given, and would run the test without pcntl.
 */
if (!function_exists('pcntl_fork')) {
  die("warn: pcntl extension required\n");
}

function trace_id_from_forked_child() {
  $pair = stream_socket_pair(STREAM_PF_UNIX, STREAM_SOCK_STREAM, STREAM_IPPROTO_IP);
  $pid = pcntl_fork();

  if (0 === $pid) {
    fclose($pair[0]);
    newrelic_end_transaction(true);
    newrelic_start_transaction(ini_get('newrelic.appname'));
    fwrite($pair[1], newrelic_get_trace_metadata()['trace_id']);
    newrelic_end_transaction(true);
    exit(0);
  }

  fclose($pair[1]);
  $trace_id = stream_get_contents($pair[0]);
  fclose($pair[0]);
  pcntl_waitpid($pid, $status);

  return $trace_id;
}

$first = trace_id_from_forked_child();
$second = trace_id_from_forked_child();

tap_not_equal($first, $second, 'forked children have different trace ids');
