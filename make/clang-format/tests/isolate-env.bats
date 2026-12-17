#!/usr/bin/env bats
#
# Copyright 2026 New Relic Corporation. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
#

load helpers

# Git exports GIT_DIR and GIT_INDEX_FILE to a hook, and a hook may run these tests: a fixture would then act on the
# repository that runs the hook.
@test "isolate_env unsets what points git elsewhere or makes a test write into the CI job" {
  names="GIT_DIR GIT_INDEX_FILE GIT_WORK_TREE GIT_CONFIG_COUNT GIT_CONFIG_PARAMETERS GIT_EXTERNAL_DIFF"
  names="$names GITHUB_ACTIONS GITHUB_BASE_REF GITHUB_STEP_SUMMARY CLANG_FORMAT_REPORTED"
  for name in $names; do
    export "$name=$BATS_TEST_TMPDIR/set-by-the-test"
  done

  isolate_env

  for name in $names; do
    if printenv "$name" > /dev/null; then
      echo "$name is still set" >&2
      return 1
    fi
  done
}
