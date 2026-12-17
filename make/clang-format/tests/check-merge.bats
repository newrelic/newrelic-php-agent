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

@test "a non-conforming file with a non-ASCII name is reported, also with core.quotePath=true" {
  make_repo
  git config core.quotePath true
  pr_write src/ok.c "$(conforming)"
  pr_write 'src/é.c' "$MISFORMATTED"
  merge_pr

  run_check_merge

  [ "$status" -eq 1 ]
  output_has 'diff --git a/src/é.c'
}

@test "a conforming file with a non-ASCII name passes" {
  make_repo
  pr_write 'src/é.c' "$(conforming)"
  merge_pr

  run_check_merge

  [ "$status" -eq 0 ]
  output_has 'follow .clang-format'
}

@test "a file whose name git quotes is not checked, so the check cannot complete" {
  make_repo
  pr_write src/ok.c "$(conforming)"
  pr_write 'src/a"b.c' "$MISFORMATTED"
  merge_pr

  run_check_merge

  [ "$status" -eq 2 ]
  unchecked_are '"src/a\"b.c"'
  summary_has '### The clang-format check could not run'
  [ -e "$BATS_TEST_TMPDIR/reported" ]
}

@test "an unchecked file exits 2 even when another file has violations" {
  make_repo
  pr_write src/new.c "$MISFORMATTED"
  pr_write 'src/a"b.c' "$MISFORMATTED"
  merge_pr

  run_check_merge

  [ "$status" -eq 2 ]
  output_has 'diff --git a/src/new.c'
  unchecked_are '"src/a\"b.c"'
}

# The -v list of these files is over 8 KB, which reached the output of git-clang-format split around its diff.
@test "violations in many files with long names are reported, and no file is taken for unchecked" {
  make_repo
  long="$(printf '%0200d' 0 | tr 0 n)"
  for i in $(seq 1 40); do
    printf '%s\n' "$MISFORMATTED" > "src/${long}_$i.c"
  done
  git add src
  git commit -q -m 'write 40 files'
  merge_pr

  run_check_merge

  [ "$status" -eq 1 ]
  summary_has '### The lines this pull request changes do not follow'
}

# changed-lines.sh reads which files git-clang-format checked from this block of its -v output.
@test "git-clang-format -v lists the files it checks under its heading, on stdout" {
  make_repo
  pr_write src/new.c "$MISFORMATTED"
  merge_pr

  listing="$("$CLANG_FORMAT_VENV/bin/git-clang-format" --binary "$CLANG_FORMAT_VENV/bin/clang-format" \
    -v --diff HEAD^1 HEAD 2> /dev/null)" || [ "$?" -eq 1 ]

  heading='Running clang-format on the following files:'
  [ "$(printf '%s\n' "$listing" | grep -x -A 1 "$heading")" = "$(printf '%s\n    %s' "$heading" src/new.c)" ]
}

@test "a git-clang-format -v without the heading fails the check" {
  make_repo
  pr_write src/ok.c "$(conforming)"
  merge_pr
  real="$CLANG_FORMAT_VENV"
  stub_venv
  ln -s "$real/bin/clang-format" "$stub/bin/clang-format"
  cat > "$stub/bin/git-clang-format" <<EOF
#!/usr/bin/env bash
set -o pipefail
"$real/bin/git-clang-format" "\$@" | { grep -vx 'Running clang-format on the following files:' || true; }
EOF
  chmod +x "$stub/bin/git-clang-format"

  run_check_merge

  [ "$status" -eq 2 ]
  unchecked_are src/ok.c
}

@test "an external diff driver in the git config is refused" {
  make_repo
  git config diff.external true
  pr_write src/new.c "$MISFORMATTED"
  merge_pr

  run_check_merge

  [ "$status" -eq 2 ]
  output_has 'diff.external'
}

@test "an external diff driver in GIT_EXTERNAL_DIFF is refused" {
  make_repo
  pr_write src/new.c "$MISFORMATTED"
  merge_pr
  export GIT_EXTERNAL_DIFF=true

  run_check_merge

  [ "$status" -eq 2 ]
  output_has 'GIT_EXTERNAL_DIFF'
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
