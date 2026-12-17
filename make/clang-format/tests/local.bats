#!/usr/bin/env bats
#
# Copyright 2026 New Relic Corporation. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
#

bats_require_minimum_version 1.5.0
load helpers

setup_file() {
  setup_file_venv
}

@test "check: an uncommitted non-conforming line is reported" {
  make_repo
  pr_write src/new.c "$(conforming)"
  printf '%s\n' "$MISFORMATTED" > src/new.c

  run_local check dev

  [ "$status" -eq 1 ]
  output_has 'diff --git a/src/new.c'
}

@test "check: conforming branch commits pass" {
  make_repo
  pr_write src/new.c "$(conforming)"

  run_local check dev

  [ "$status" -eq 0 ]
  output_has 'The changed lines follow .clang-format.'
}

@test "check from a subdirectory" {
  make_repo
  pr_write src/new.c "$MISFORMATTED"
  # A directory that does not contain the change: git pathspecs are relative to it, unless the script leaves it.
  mkdir docs
  cd ./docs

  run_local check dev

  [ "$status" -eq 1 ]
  output_has 'diff --git a/src/new.c'
  output_has '  src/new.c'
}

@test "a missing base ref says how to fix it" {
  make_repo
  pr_write src/new.c "$MISFORMATTED"

  run_local check no-such-ref

  [ "$status" -eq 2 ]
  output_has 'cannot find no-such-ref: fetch it, or set CLANG_FORMAT_BASE'
}

@test "check: an external diff driver in the git config is refused" {
  make_repo
  git config diff.external true
  pr_write src/new.c "$MISFORMATTED"

  run_local check dev

  [ "$status" -eq 2 ]
  output_has 'diff.external is set'
  output_has 'make clang-format runs no git diff, so the setting does not affect it'
  output_has 'git config --show-origin diff.external'
}

@test "check: an external diff driver in the git config does not matter when no C or header line changed" {
  make_repo
  git config diff.external true
  pr_write README.md 'text'

  run_local check dev

  [ "$status" -eq 0 ]
  output_has 'nothing to check'
}

# --separate-stderr: the diff is on stdout, so the messages are not.
@test "check: without GITHUB_ACTIONS=true, warnings and errors are plain, on stderr" {
  make_repo
  pr_write src/new.c "$MISFORMATTED"

  run --separate-stderr "$SCRIPTS/changed-lines.sh" check dev

  [ "$status" -eq 1 ]
  [ "$stderr" = 'warning: The changed lines do not follow .clang-format' ]
  output_lacks 'warning'

  run --separate-stderr "$SCRIPTS/changed-lines.sh" check no-such-ref

  [ "$status" -eq 2 ]
  [ "$stderr" = 'error: cannot find no-such-ref: fetch it, or set CLANG_FORMAT_BASE' ]
  [ -z "$output" ]
}

@test "check: GITHUB_ACTIONS=false is not GitHub Actions" {
  make_repo
  pr_write src/new.c "$MISFORMATTED"
  export GITHUB_ACTIONS=false

  run --separate-stderr "$SCRIPTS/changed-lines.sh" check dev

  [ "$status" -eq 1 ]
  [ "$stderr" = 'warning: The changed lines do not follow .clang-format' ]
  output_lacks '::'
}

@test "fix: reformats the lines the branch changes and nothing else" {
  make_repo
  pr_write src/old.c "$MISFORMATTED"
  git branch -f dev pr
  # dev moves on after the branch started, so the tip of dev is not the fork point.
  git checkout -q dev
  pr_write src/old.c 'int  g=2;'
  git checkout -q pr
  pr_write src/new.c "$MISFORMATTED"
  # Only the stat data of the file changes, which git diff-files reports until the index is refreshed.
  touch -t 200001010000 src/new.c

  run_local fix dev

  [ "$status" -eq 0 ]
  [ "$(cat src/new.c)" = "$(conforming)" ]
  [ "$(cat src/old.c)" = "$MISFORMATTED" ]
}

@test "fix: refuses files with unstaged changes" {
  make_repo
  pr_write src/new.c "$MISFORMATTED"
  printf '%s\n' 'int g(void){return 2;}' >> src/new.c
  before="$(cat src/new.c)"

  run_local fix dev

  [ "$status" -eq 2 ]
  output_has 'unstaged changes'
  [ "$(cat src/new.c)" = "$before" ]
}

@test "fix: nothing to change" {
  make_repo
  pr_write src/new.c "$(conforming)"

  run_local fix dev

  [ "$status" -eq 0 ]
  [ -z "$(git status --porcelain)" ]
}

@test "fix: no C or header file changed" {
  make_repo
  pr_write README 'hello'

  run_local fix dev

  [ "$status" -eq 0 ]
  [ -z "$(git status --porcelain)" ]
}

@test "fix: files that git-clang-format skips make it exit 2" {
  make_repo
  pr_write .clang-format-ignore 'src/new.c'
  pr_write src/new.c "$MISFORMATTED"

  run_local fix dev

  [ "$status" -eq 2 ]
  output_has 'git-clang-format checked no file, yet C or header lines were added (listed above)'
  [ "$(cat src/new.c)" = "$MISFORMATTED" ]
}

@test "fix: a git-clang-format that exits 1 without listing changed files has crashed" {
  make_repo
  pr_write src/new.c "$MISFORMATTED"
  real="$CLANG_FORMAT_VENV"
  stub_venv
  printf '#!/bin/sh\nexit 1\n' > "$stub/bin/git-clang-format"
  chmod +x "$stub/bin/git-clang-format"
  ln -s "$real/bin/clang-format" "$stub/bin/clang-format"

  run_local fix dev

  [ "$status" -eq 2 ]
  output_has 'git-clang-format exited with status 1 but listed no changed files; it probably crashed'
  [ "$(cat src/new.c)" = "$MISFORMATTED" ]
}

@test "fix: formats with an external diff driver set, as it runs no git diff" {
  make_repo
  git config diff.external true
  pr_write src/new.c "$MISFORMATTED"
  export GIT_EXTERNAL_DIFF=true

  run_local fix dev

  [ "$status" -eq 0 ]
  [ "$(cat src/new.c)" = "$(conforming)" ]
}

@test "check: a file whose name git quotes is not checked, so the check cannot complete" {
  make_repo
  pr_write src/ok.c "$(conforming)"
  pr_write 'src/a"b.c' "$MISFORMATTED"

  run_local check dev

  [ "$status" -eq 2 ]
  unchecked_are '"src/a\"b.c"'
}

@test "fix: formats the files it can, then reports a file whose name git quotes" {
  make_repo
  pr_write src/new.c "$MISFORMATTED"
  pr_write 'src/a"b.c' "$MISFORMATTED"

  run_local fix dev

  [ "$status" -eq 2 ]
  unchecked_are '"src/a\"b.c"'
  [ "$(cat src/new.c)" = "$(conforming)" ]
  [ "$(cat 'src/a"b.c')" = "$MISFORMATTED" ]
}
