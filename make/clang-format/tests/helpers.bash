#
# Copyright 2026 New Relic Corporation. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
#
# Shared by the bats tests in this directory. The root comes from the location of the tests, not from git, so the
# suite also runs where git does not work.
#

REPO_ROOT="$(cd "$BATS_TEST_DIRNAME/../../.." && pwd)"
SCRIPTS="$REPO_ROOT/make/clang-format"
MISFORMATTED='int f(void){return 1;}'

# MISFORMATTED as clang-format writes it.
conforming() {
  printf '%s\n' "$MISFORMATTED" |
    "$CLANG_FORMAT_VENV/bin/clang-format" --style=file:.clang-format --assume-filename=src/new.c
}

setup_file_venv() {
  if [ ! -x "${CLANG_FORMAT_VENV:-}/bin/git-clang-format" ]; then
    echo 'set CLANG_FORMAT_VENV to an installed venv (make bin/clang-format-venv/.installed)' >&2
    return 1
  fi
  CLANG_FORMAT_VENV="$(CDPATH='' cd -- "$CLANG_FORMAT_VENV" && pwd)"
  export CLANG_FORMAT_VENV
}

# Neither the developer's git config nor the CI job that runs the suite may change a result, and a test must not
# write annotations or a summary into that job.
isolate_env() {
  export GIT_CONFIG_GLOBAL=/dev/null GIT_CONFIG_NOSYSTEM=1
  export GIT_AUTHOR_NAME=test GIT_AUTHOR_EMAIL=test@example.com
  export GIT_COMMITTER_NAME=test GIT_COMMITTER_EMAIL=test@example.com
  unset GITHUB_ACTIONS GITHUB_BASE_REF GITHUB_STEP_SUMMARY CLANG_FORMAT_REPORTED
  unset GIT_DIR GIT_INDEX_FILE GIT_WORK_TREE GIT_CONFIG_COUNT GIT_CONFIG_PARAMETERS GIT_EXTERNAL_DIFF
}

# A repository whose branch dev has a conforming src/base.c, with branch pr checked out.
make_repo() {
  isolate_env
  git init -q -b dev "$BATS_TEST_TMPDIR/repo"
  cd "$BATS_TEST_TMPDIR/repo"
  cp "$REPO_ROOT/.clang-format" .
  mkdir src
  printf '%s\n' 'int base_one(void) { return 1; }' '' 'int base_two(void) { return 2; }' > src/base.c
  "$CLANG_FORMAT_VENV/bin/clang-format" -i --style=file:.clang-format src/base.c
  git add .
  git commit -q -m base
  git checkout -q -b pr
}

pr_write() {
  mkdir -p "$(dirname "$1")"
  printf '%s\n' "$2" > "$1"
  git add -- "$1"
  git commit -q -m "write $1"
}

merge_pr() {
  git checkout -q dev && git merge -q --no-ff pr -m merge
}

run_check_merge() {
  export GITHUB_STEP_SUMMARY="$BATS_TEST_TMPDIR/summary.md" CLANG_FORMAT_REPORTED="$BATS_TEST_TMPDIR/reported"
  run "$SCRIPTS/changed-lines.sh" check --merge HEAD
}

# Under bash 3.2 a failing [[ ]] fails a test only as its last command, so the tests assert with these.
output_has() {
  if [[ "$output" != *"$1"* ]]; then
    printf 'the output lacks "%s"; it is:\n%s\n' "$1" "$output" >&2
    return 1
  fi
}

output_lacks() {
  if [[ "$output" == *"$1"* ]]; then
    printf 'the output has "%s"; it is:\n%s\n' "$1" "$output" >&2
    return 1
  fi
}

summary_has() {
  if ! grep -qF -- "$1" "$BATS_TEST_TMPDIR/summary.md"; then
    echo "the summary lacks \"$1\"" >&2
    return 1
  fi
}

# A venv in $stub whose bin/ holds only what a test puts there. CLANG_FORMAT_VENV is changed for the rest of the test.
stub_venv() {
  stub="$BATS_TEST_TMPDIR/stub-venv"
  mkdir -p "$stub/bin"
  CLANG_FORMAT_VENV="$stub"
}

# unchecked_are <file>...: the output ends with the error that lists exactly these files as not checked.
unchecked_are() {
  local expected actual
  expected="$(echo 'error: git-clang-format did not check these files, which gained C or header lines:'
    printf '  %s\n' "$@")"
  actual="$(printf '%s\n' "$output" | sed -n '/did not check these files/,$p')"
  if [ "$actual" != "$expected" ]; then
    printf 'the output does not end with:\n%s\nit is:\n%s\n' "$expected" "$output" >&2
    return 1
  fi
}

run_local() {
  unset GITHUB_STEP_SUMMARY CLANG_FORMAT_REPORTED
  run "$SCRIPTS/changed-lines.sh" "$1" "$2"
}
