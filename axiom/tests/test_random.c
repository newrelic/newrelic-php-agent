/*
 * Copyright 2020 New Relic Corporation. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

#include "nr_axiom.h"

#include <stddef.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>

#include "util_random.h"
#include "util_random_private.h"
#include "util_syscalls.h"

#include "tlib_main.h"

static void test_range_bad_params(void) {
  nr_random_t* rnd = nr_random_create();

  nr_random_seed(rnd, 345345);

  tlib_pass_if_ulong_equal("NULL rnd", 0, nr_random_range(NULL, 10));
  tlib_pass_if_ulong_equal("negative max (max too large)", 0,
                           nr_random_range(rnd, -1));
  tlib_pass_if_ulong_equal("zero max", 0, nr_random_range(rnd, 0));
  tlib_pass_if_ulong_equal("one max", 0, nr_random_range(rnd, 1));
  tlib_pass_if_ulong_equal(
      "max too large", 0,
      nr_random_range(rnd, NR_RANDOM_MAX_EXCLUSIVE_LIMIT + 1));

  nr_random_destroy(&rnd);
}

static void test_range(void) {
  nr_random_t* rnd;
  unsigned long x;
  int i;
  unsigned long max_exclusive;

  rnd = nr_random_create();

  nr_random_seed(rnd, 345345);

  /*
   * Test that multiple calls with the same parameters return different values.
   * Note that this tests that we can get 0 and 9 (the min and max return
   * value).
   */
  tlib_pass_if_ulong_equal("random from range", 0, nr_random_range(rnd, 10));
  tlib_pass_if_ulong_equal("random from range", 7, nr_random_range(rnd, 10));
  tlib_pass_if_ulong_equal("random from range", 3, nr_random_range(rnd, 10));
  tlib_pass_if_ulong_equal("random from range", 5, nr_random_range(rnd, 10));
  tlib_pass_if_ulong_equal("random from range", 3, nr_random_range(rnd, 10));
  tlib_pass_if_ulong_equal("random from range", 9, nr_random_range(rnd, 10));

  /* Test the min. */
  tlib_pass_if_ulong_equal("min max_exclusive", 0, nr_random_range(rnd, 2));
  tlib_pass_if_ulong_equal("min max_exclusive", 1, nr_random_range(rnd, 2));
  tlib_pass_if_ulong_equal("min max_exclusive", 1, nr_random_range(rnd, 2));

  /* Test the max. */
  tlib_pass_if_ulong_equal("max max_exclusive", 1391330424,
                           nr_random_range(rnd, NR_RANDOM_MAX_EXCLUSIVE_LIMIT));
  tlib_pass_if_ulong_equal("max max_exclusive", 58941426,
                           nr_random_range(rnd, NR_RANDOM_MAX_EXCLUSIVE_LIMIT));
  tlib_pass_if_ulong_equal("max max_exclusive", 2045540820,
                           nr_random_range(rnd, NR_RANDOM_MAX_EXCLUSIVE_LIMIT));

  /*
   * Test that the numbers are always in range.  Here max_exclusive is chosen
   * specifically to increase code coverage since it maximizes
   * NR_RANDOM_MAX_EXCLUSIVE_LIMIT - largest_multiple
   */
  max_exclusive = (NR_RANDOM_MAX_EXCLUSIVE_LIMIT / 2) + 1;
  for (i = 0; i < 100; i++) {
    x = nr_random_range(rnd, max_exclusive);
    tlib_pass_if_true("random number in range", x < max_exclusive, "x=%ld", x);
  }

  nr_random_destroy(&rnd);
}

static void test_real(void) {
  double rv;
  nr_random_t* rnd;

  rnd = nr_random_create();
  nr_random_seed(rnd, 345345);

  rv = nr_random_real(NULL);
  tlib_pass_if_double_equal("NULL nr_random_real", -1.0, rv);

  rv = nr_random_real(rnd);
  tlib_fail_if_double_equal("nr_random_real", 0.0, rv);

  nr_random_destroy(&rnd);
}

#define FORKED_DRAWS 2

/*
 * Fork a child that seeds rnd if child_seed is not NULL, then calls
 * nr_random_reseed_if_forked() and sends its next FORKED_DRAWS numbers back
 * through a pipe. The child makes no tlib calls.
 */
static bool draw_in_forked_child(nr_random_t* rnd,
                                 const uint64_t* child_seed,
                                 unsigned long draws[FORKED_DRAWS]) {
  int fds[2];
  int status = -1;
  ssize_t len;
  pid_t pid;

  if (0 != pipe(fds)) {
    return false;
  }

  pid = fork();
  if (pid < 0) {
    close(fds[0]);
    close(fds[1]);
    return false;
  }

  if (0 == pid) {
    unsigned long result[FORKED_DRAWS];
    int i;

    close(fds[0]);
    if (NULL != child_seed) {
      nr_random_seed(rnd, *child_seed);
    }
    nr_random_reseed_if_forked(rnd);
    for (i = 0; i < FORKED_DRAWS; i++) {
      result[i] = nr_random_range(rnd, NR_RANDOM_MAX_EXCLUSIVE_LIMIT);
    }
    len = write(fds[1], result, sizeof(result));
    _exit((ssize_t)sizeof(result) == len ? 0 : 1);
  }

  close(fds[1]);
  len = read(fds[0], draws, sizeof(draws[0]) * FORKED_DRAWS);
  close(fds[0]);
  waitpid(pid, &status, 0);

  return (ssize_t)(sizeof(draws[0]) * FORKED_DRAWS) == len && WIFEXITED(status)
         && 0 == WEXITSTATUS(status);
}

static void test_reseed_if_forked(void) {
  const uint64_t child_seed = 12345;
  nr_random_t* rnd = nr_random_create_from_seed(345345);
  nr_random_t* reference = nr_random_create_from_seed(345345);
  unsigned long parent[FORKED_DRAWS];
  unsigned long seeded[FORKED_DRAWS];
  unsigned long first[FORKED_DRAWS];
  unsigned long second[FORKED_DRAWS];
  unsigned long child[FORKED_DRAWS];
  int i;

  /*
   * Should not crash.
   */
  nr_random_reseed_if_forked(NULL);

  for (i = 0; i < FORKED_DRAWS; i++) {
    parent[i] = nr_random_range(reference, NR_RANDOM_MAX_EXCLUSIVE_LIMIT);
  }
  nr_random_seed(reference, child_seed);
  for (i = 0; i < FORKED_DRAWS; i++) {
    seeded[i] = nr_random_range(reference, NR_RANDOM_MAX_EXCLUSIVE_LIMIT);
  }

  nr_random_reseed_if_forked(rnd);

  tlib_pass_if_true("first forked child drew",
                    draw_in_forked_child(rnd, NULL, first),
                    "fork or pipe failed");
  tlib_pass_if_true("second forked child drew",
                    draw_in_forked_child(rnd, NULL, second),
                    "fork or pipe failed");
  tlib_pass_if_true("a forked child does not draw the parent's numbers",
                    first[0] != parent[0] || first[1] != parent[1],
                    "child=%lu,%lu parent=%lu,%lu", first[0], first[1],
                    parent[0], parent[1]);
  tlib_pass_if_true("forked children draw different numbers",
                    first[0] != second[0] || first[1] != second[1],
                    "first=%lu,%lu second=%lu,%lu", first[0], first[1],
                    second[0], second[1]);

  tlib_pass_if_true("seeding forked child drew",
                    draw_in_forked_child(rnd, &child_seed, child),
                    "fork or pipe failed");
  for (i = 0; i < FORKED_DRAWS; i++) {
    tlib_pass_if_ulong_equal("a seed set in a forked child is kept", seeded[i],
                             child[i]);
  }

  for (i = 0; i < FORKED_DRAWS; i++) {
    tlib_pass_if_ulong_equal(
        "the seeding process keeps its numbers", parent[i],
        nr_random_range(rnd, NR_RANDOM_MAX_EXCLUSIVE_LIMIT));
  }

  nr_random_destroy(&reference);
  nr_random_destroy(&rnd);
}

static void draw_two(nr_random_t* rnd, unsigned long draws[2]) {
  draws[0] = nr_random_range(rnd, NR_RANDOM_MAX_EXCLUSIVE_LIMIT);
  draws[1] = nr_random_range(rnd, NR_RANDOM_MAX_EXCLUSIVE_LIMIT);
}

/*
 * Children forked together can reseed from the same clock reading, so the
 * pid is what keeps their numbers apart.
 */
static void test_seed_for_pid(void) {
  const uint64_t seed = 345345;
  const int pid = nr_getpid();
  nr_random_t* rnd = nr_random_create();
  nr_random_t* other = nr_random_create();
  unsigned long a[2];
  unsigned long b[2];

  /*
   * Should not crash.
   */
  nr_random_seed_for_pid(NULL, seed, pid);

  nr_random_seed_for_pid(rnd, seed, 1000);
  draw_two(rnd, a);
  nr_random_seed_for_pid(other, seed, 1000);
  draw_two(other, b);
  tlib_pass_if_true("the same seed and pid give the same numbers",
                    a[0] == b[0] && a[1] == b[1], "a=%lu,%lu b=%lu,%lu", a[0],
                    a[1], b[0], b[1]);

  nr_random_seed_for_pid(other, seed, 1001);
  draw_two(other, b);
  tlib_pass_if_true("the same seed and another pid give different numbers",
                    a[0] != b[0] || a[1] != b[1], "a=%lu,%lu b=%lu,%lu", a[0],
                    a[1], b[0], b[1]);

  nr_random_seed(other, seed);
  draw_two(other, b);
  tlib_pass_if_true("the pid changes the numbers of a seed",
                    a[0] != b[0] || a[1] != b[1], "a=%lu,%lu b=%lu,%lu", a[0],
                    a[1], b[0], b[1]);

  nr_random_seed_for_pid(rnd, seed, pid);
  nr_random_reseed_if_forked(rnd);
  draw_two(rnd, a);
  nr_random_seed_for_pid(other, seed, pid);
  draw_two(other, b);
  tlib_pass_if_true("a generator seeded for this process is not reseeded",
                    a[0] == b[0] && a[1] == b[1], "a=%lu,%lu b=%lu,%lu", a[0],
                    a[1], b[0], b[1]);

  nr_random_seed_for_pid(rnd, seed, pid + 1);
  nr_random_reseed_if_forked(rnd);
  draw_two(rnd, a);
  nr_random_seed_for_pid(other, seed, pid + 1);
  draw_two(other, b);
  tlib_pass_if_true("a generator seeded for another process is reseeded",
                    a[0] != b[0] || a[1] != b[1], "a=%lu,%lu b=%lu,%lu", a[0],
                    a[1], b[0], b[1]);

  nr_random_destroy(&other);
  nr_random_destroy(&rnd);
}

tlib_parallel_info_t parallel_info = {.suggested_nthreads = 2, .state_size = 0};

void test_main(void* p NRUNUSED) {
  test_range_bad_params();
  test_range();
  test_real();
  test_reseed_if_forked();
  test_seed_for_pid();
}
