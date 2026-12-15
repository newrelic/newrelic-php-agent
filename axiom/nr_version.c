/*
 * Copyright 2020 New Relic Corporation. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

#include "nr_axiom.h"
#include "nr_version.h"

/*
 * NR_VERSION ultimately comes from the top-level VERSION file.
 */
#ifndef NR_VERSION
#define NR_VERSION "unreleased"
#endif

/*
 * NR_COMMIT ultimately comes from the command $(git rev-parse HEAD)
 */
#ifndef NR_COMMIT
#define NR_COMMIT ""
#endif

/*
 * Current version naming scheme is gemstones
 *
 *   wallflower         06May2024 (10.20)
 *   xerophyllum        20May2024 (10.21)
 *   yarrow             26Jun2024 (10.22)
 *   zinnia             30Jul2024 (11.0)
 *   amethyst           26Aug2024 (11.1)
 *   bowenite           30Sep2024 (11.2)
 *   corundum           21Oct2024 (11.3)
 *   diamond            09Dec2024 (11.4)
 *   emerald            13Jan2025 (11.5)
 *   fluorite           18Feb2025 (11.6)
 *   gaspeite           19Mar2025 (11.7)
 *   hiddenite          21Apr2025 (11.8)
 *   indicolite         13May2025 (11.9)
 *   jade               25Jun2025 (11.10)
 *   kernite            11Aug2025 (12.0)
 *   lizardite          09Sep2025 (12.1)
 *   malachite          19Nov2025 (12.2)
 *   nephrite           15Dec2025 (12.3)
 *   obsidian           12Jan2026 (12.4)
 *   peridot            10Feb2026 (12.5)
 *   quartz             31Mar2026 (12.6)
 *   ruby               12May2026 (12.7)
 *   sapphire           29Jun2026 (12.8)
 *   topaz              27Jul2026 (12.9)
 *   unakite            31Aug2026 (12.10)
 *   variscite          21Sept2026 (12.11)
 *   witherite          21Oct2026 (12.12)
 *   xenotime           17Nov2026 (12.13)
 *   yoderite           09Dec2026 (12.14)
 *   zircon             15Dec2026 (12.15)
 */
#define NR_CODENAME "asparagus"

const char* nr_version(void) {
  return NR_STR2(NR_VERSION);
}

const char* nr_version_verbose(void) {
  return NR_STR2(NR_VERSION) " (\"" NR_CODENAME
                             "\" - \"" NR_STR2(NR_COMMIT) "\")";
}
