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

@test "install.sh installs the requirements next to it when CDPATH is exported" {
  stubs="$BATS_TEST_TMPDIR/stubs"
  mkdir "$stubs"
  cat > "$stubs/python3" <<'STUB'
#!/bin/sh
for last; do :; done
mkdir -p "$last/bin"
touch "$last/pyvenv.cfg"
cp "$(dirname "$0")/pip" "$(dirname "$0")/clang-format" "$last/bin"
STUB
  cat > "$stubs/pip" <<'STUB'
#!/bin/sh
for last; do :; done
printf '%s' "$last" > "$(dirname "$0")/requirements-arg"
STUB
  printf '#!/bin/sh\n' > "$stubs/clang-format"
  chmod +x "$stubs/python3" "$stubs/pip" "$stubs/clang-format"
  PATH="$stubs:$PATH"
  cd "$REPO_ROOT"
  export CDPATH="$REPO_ROOT"

  run make/clang-format/install.sh "$BATS_TEST_TMPDIR/venv"

  [ "$status" -eq 0 ]
  [ "$(cat "$BATS_TEST_TMPDIR/venv/bin/requirements-arg")" = "$SCRIPTS/requirements.txt" ]
}
