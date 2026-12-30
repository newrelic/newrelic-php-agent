/*
 * Copyright 2020 New Relic Corporation. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

#include "tlib_php.h"

#include <errno.h>
#include <string.h>
#include <sys/socket.h>
#include <unistd.h>

#include "php_agent.h"
#include "php_globals.h"
#include "nr_agent.h"
#include "util_syscalls.h"

tlib_parallel_info_t parallel_info = {.suggested_nthreads = 1, .state_size = 0};

/*
 * Run one request with a connected socket as the daemon connection and
 * fpm_minit_pid set to the given value, and return whether the connection is
 * still open when the request has ended. The agent doesn't use the connection
 * during the request: tlib_php stubs the daemon commands.
 */
static bool daemon_connection_open_after_request(int fpm_minit_pid) {
  int socks[2];
  char c;
  ssize_t len;
  bool open;

  tlib_php_request_start();

  /*
   * tlib_php's fake daemon fd may be closed already, so socketpair() can
   * reuse its number, and nr_set_daemon_fd() would then close the new socket
   * as the old connection. Drop the old connection first.
   */
  nr_set_daemon_fd(-1);
  if (0 != socketpair(AF_UNIX, SOCK_STREAM, 0, socks)) {
    tlib_php_request_end();
    tlib_pass_if_true("socketpair", false, "%s", strerror(errno));
    return false;
  }
  nr_set_daemon_fd(socks[0]);
  NR_PHP_PROCESS_GLOBALS(fpm_minit_pid) = fpm_minit_pid;

  tlib_php_request_end();
  NR_PHP_PROCESS_GLOBALS(fpm_minit_pid) = 0;

  /* A closed connection reads as end of file, an open one would block. */
  len = recv(socks[1], &c, 1, MSG_DONTWAIT);
  open = (-1 == len && (EAGAIN == errno || EWOULDBLOCK == errno));

  nr_set_daemon_fd(-1);
  close(socks[1]);
  return open;
}

/*
 * With opcache.preload and a php-fpm master that isn't root, PHP runs the
 * preload script as a request in the master. The agent connects to the daemon
 * in it, and the workers the master forks would inherit the connection, so
 * the request's end closes it. Other requests keep the connection: closing it
 * would cost the next request's first daemon call over TCP.
 */
static void test_fpm_master_closes_daemon_connection(void) {
  tlib_pass_if_true("not php-fpm: the connection stays open",
                    daemon_connection_open_after_request(0), "closed");
  tlib_pass_if_true("a php-fpm worker: the connection stays open",
                    daemon_connection_open_after_request(nr_getpid() + 1),
                    "closed");
  tlib_pass_if_false("the php-fpm master: the connection is closed",
                     daemon_connection_open_after_request(nr_getpid()), "open");
}

void test_main(void* p NRUNUSED) {
  tlib_php_engine_create("");

  test_fpm_master_closes_daemon_connection();

  tlib_php_engine_destroy();
}
