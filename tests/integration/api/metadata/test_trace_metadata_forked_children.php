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

/*SKIPIF
<?php
if (!extension_loaded('pcntl')
    && !file_exists(ini_get('extension_dir') . '/pcntl.so')) {
  die("warn: pcntl extension required\n");
}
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
