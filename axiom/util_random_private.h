/*
 * Copyright 2020 New Relic Corporation. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * This file contains functions that are exposed for testing.
 */
#ifndef UTIL_RANDOM_PRIVATE_HDR
#define UTIL_RANDOM_PRIVATE_HDR

#include <stdint.h>

#include "util_random.h"

/*
 * Purpose : Seed a random number generator on behalf of a process.
 *
 * Params  : 1. The URNG to seed.
 *           2. The seed value. Only the lowest 32-bits are used.
 *           3. The process id. It is mixed into the state, and recorded as
 *              the process that seeded the URNG.
 *
 * Notes   : Two processes that use the same seed still draw different
 *           numbers, unless their pids are equal in the lowest 16 bits.
 */
extern void nr_random_seed_for_pid(nr_random_t* rnd, uint64_t seed, int pid);

#endif /* UTIL_RANDOM_PRIVATE_HDR */
