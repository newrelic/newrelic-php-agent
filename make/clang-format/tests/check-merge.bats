#!/usr/bin/env bats
#
# Copyright 2026 New Relic Corporation. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
#

load helpers

setup_file() {
  setup_file_venv
}

stub_venv() {
  stub="$BATS_TEST_TMPDIR/stub-venv"
  mkdir -p "$stub/bin"
  CLANG_FORMAT_VENV="$stub"
}

@test "no C or header file changed" {
  make_repo
  pr_write README 'hello'
  merge_pr

  run_check_merge

  [ "$status" -eq 0 ]
  output_has 'nothing to check'
  [ ! -e "$BATS_TEST_TMPDIR/summary.md" ]
}

@test "only deletes C lines" {
  make_repo
  pr_write src/base.c "$(head -n 3 src/base.c)"
  merge_pr

  run_check_merge

  [ "$status" -eq 0 ]
  output_has 'nothing to check'
}

@test "conforming C lines" {
  make_repo
  conforming="$(echo "$MISFORMATTED" |
    "$CLANG_FORMAT_VENV/bin/clang-format" --style=file:.clang-format --assume-filename=src/new.c)"
  pr_write src/new.c "$conforming"
  merge_pr

  run_check_merge

  [ "$status" -eq 0 ]
  output_has 'follow .clang-format'
}

@test "non-conforming C lines" {
  make_repo
  pr_write src/new.c "$MISFORMATTED"
  merge_pr

  run_check_merge

  [ "$status" -eq 1 ]
  output_has 'diff --git a/src/new.c'
  summary_has '### The lines this pull request changes do not follow'
  grep -qx '````diff' "$BATS_TEST_TMPDIR/summary.md"
  summary_has 'make clang-format CLANG_FORMAT_BASE=<remote>/dev'
  summary_has 'git fetch <remote> dev'
  [ -e "$BATS_TEST_TMPDIR/reported" ]
}

@test "GITHUB_BASE_REF names the base in the recipe" {
  make_repo
  pr_write src/new.c "$MISFORMATTED"
  merge_pr
  export GITHUB_BASE_REF=main

  run_check_merge

  [ "$status" -eq 1 ]
  summary_has '<remote>/main'
}

@test "change only under axiom/vendor" {
  make_repo
  pr_write axiom/vendor/new.c "$MISFORMATTED"
  merge_pr

  run_check_merge

  [ "$status" -eq 0 ]
  output_has 'nothing to check'
}

@test ".clang-format missing" {
  make_repo
  pr_write src/new.c "$MISFORMATTED"
  git rm -q .clang-format
  git commit -q -m 'remove .clang-format'
  merge_pr

  run_check_merge

  [ "$status" -eq 2 ]
  summary_has '### The clang-format check could not run'
  summary_has 'failed with exit status 2'
  [ -e "$BATS_TEST_TMPDIR/reported" ]
}

@test ".clang-format-ignore skips the file" {
  make_repo
  pr_write .clang-format-ignore 'src/new.c'
  pr_write src/new.c "$MISFORMATTED"
  merge_pr

  run_check_merge

  [ "$status" -eq 2 ]
  summary_has 'checked no file'
}

@test "non-ASCII file name" {
  make_repo
  pr_write 'src/é.c' "$MISFORMATTED"
  merge_pr

  run_check_merge

  [ "$status" -eq 2 ]
  output_has 'checked no file'
}

@test "a non-conforming file with a space in its name is reported" {
  make_repo
  pr_write 'src/a b.c' "$MISFORMATTED"
  merge_pr

  run_check_merge

  [ "$status" -eq 1 ]
  output_has 'diff --git a/src/a b.c'
}

@test "git-clang-format crashes" {
  make_repo
  pr_write src/new.c "$MISFORMATTED"
  merge_pr
  real="$CLANG_FORMAT_VENV"
  stub_venv
  printf '#!/bin/sh\nexit 1\n' > "$stub/bin/git-clang-format"
  chmod +x "$stub/bin/git-clang-format"
  ln -s "$real/bin/clang-format" "$stub/bin/clang-format"

  run_check_merge

  [ "$status" -eq 2 ]
  output_has 'probably crashed'
}

@test "HEAD has no second parent" {
  make_repo
  pr_write src/new.c "$MISFORMATTED"

  run_check_merge

  [ "$status" -eq 2 ]
  output_has 'HEAD has no second parent'
}

@test "a diff over 500000 bytes is cut at a line boundary" {
  make_repo
  pr_write src/new.c "$(awk 'BEGIN { for (i = 1; i <= 20000; i++) printf "int  v_%d=1;\n", i }')"
  merge_pr

  run_check_merge

  [ "$status" -eq 1 ]
  summary="$BATS_TEST_TMPDIR/summary.md"
  [ "$(( $(wc -c < "$summary") ))" -lt 510000 ]
  summary_has 'The diff is cut at 500000 bytes'
  after_diff="$(awk 'previous ~ /^[-+]int / && $0 !~ /^[-+]int / { print; exit } { previous = $0 }' "$summary")"
  [ "$after_diff" = '````' ]
}

@test "the fence is longer than any backtick run" {
  make_repo
  pr_write src/new.c "$(printf '%s\n' '/*````*/' "$MISFORMATTED")"
  merge_pr

  run_check_merge

  [ "$status" -eq 1 ]
  grep -qx '`````diff' "$BATS_TEST_TMPDIR/summary.md"
}

@test "no summary without GITHUB_STEP_SUMMARY" {
  make_repo
  pr_write src/new.c "$MISFORMATTED"
  merge_pr
  unset GITHUB_STEP_SUMMARY
  export CLANG_FORMAT_REPORTED="$BATS_TEST_TMPDIR/reported"

  run "$SCRIPTS/changed-lines.sh" check --merge HEAD

  [ "$status" -eq 1 ]
  [ ! -e "$BATS_TEST_TMPDIR/summary.md" ]
  [ ! -e "$BATS_TEST_TMPDIR/reported" ]
}

@test "repo config color.ui=always, diff.renames=true and diff.noprefix=true do not change the result" {
  make_repo
  git config color.ui always
  git config diff.renames true
  git config diff.noprefix true
  pr_write src/new.c "$MISFORMATTED"
  merge_pr

  run_check_merge

  [ "$status" -eq 1 ]
  output_has 'diff --git a/src/new.c'
}

@test "a venv that does not run here is reported" {
  make_repo
  pr_write src/new.c "$MISFORMATTED"
  merge_pr
  stub_venv
  printf '#!/bin/sh\nexit 126\n' > "$stub/bin/clang-format"
  chmod +x "$stub/bin/clang-format"

  run_check_merge

  [ "$status" -eq 2 ]
  output_has 'does not run on this machine'
}

@test "outside a git work tree" {
  isolate_env
  mkdir "$BATS_TEST_TMPDIR/not-a-repo"
  cd "$BATS_TEST_TMPDIR/not-a-repo"
  export GIT_CEILING_DIRECTORIES="$BATS_TEST_TMPDIR"

  run_check_merge

  [ "$status" -eq 2 ]
  output_has 'git does not work here'
}
