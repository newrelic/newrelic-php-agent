#
# Copyright 2026 New Relic Corporation. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
#
# Shared by the bats tests in this directory. The root comes from the location of the tests, not from git, so the
# suite also runs where git does not work.
#

REPO_ROOT="$(cd "$BATS_TEST_DIRNAME/../../.." && pwd)"
SCRIPTS="$REPO_ROOT/make/clang-format"
