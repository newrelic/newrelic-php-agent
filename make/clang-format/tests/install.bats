#!/usr/bin/env bats
#
# Copyright 2026 New Relic Corporation. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
#

load helpers

@test "install.sh refuses a non-empty directory that is not a venv" {
  dir="$BATS_TEST_TMPDIR/not-a-venv"
  mkdir "$dir"
  touch "$dir/keep"

  run "$SCRIPTS/install.sh" "$dir"

  [ "$status" -eq 2 ]
  [ -f "$dir/keep" ]
  [[ "$output" == *"not a virtual environment"* ]]
}

@test "install.sh cleans up when python3 -m venv fails" {
  mkdir "$BATS_TEST_TMPDIR/stub"
  cat > "$BATS_TEST_TMPDIR/stub/python3" <<'STUB'
#!/bin/sh
for last; do :; done
mkdir -p "$last"
touch "$last/pyvenv.cfg"
exit 1
STUB
  chmod +x "$BATS_TEST_TMPDIR/stub/python3"
  PATH="$BATS_TEST_TMPDIR/stub:$PATH"

  run "$SCRIPTS/install.sh" "$BATS_TEST_TMPDIR/venv"

  [ "$status" -eq 2 ]
  [ ! -e "$BATS_TEST_TMPDIR/venv" ]
  [[ "$output" == *"install python3-venv"* ]]
}
