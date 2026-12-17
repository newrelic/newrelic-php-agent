#!/usr/bin/env bash
#
# Copyright 2026 New Relic Corporation. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
#
# Check the C and header lines that a branch adds (a changed line counts as added) against .clang-format, or format
# them, with the clang-format of the venv $CLANG_FORMAT_VENV. <ref> stands for merge-base(<ref>, HEAD).
#
# Usage: changed-lines.sh check --merge <rev>   CI: the lines the merge commit <rev> adds to its first parent
#        changed-lines.sh check <ref>           the lines added since <ref>, in the commits and in the working tree
#        changed-lines.sh fix <ref>             the same lines, reformatted in the working tree
#
# check exits 0 when no C or header line was added or the added lines follow .clang-format, 1 when they do not (the
# diff clang-format wants is on stdout), and 2 when the check could not run, which includes GIT_EXTERNAL_DIFF or
# diff.external being set while C or header lines were added. fix exits 0 when it formatted the lines or found them
# formatted, and 2 when it could not run, which includes git-clang-format refusing files with unstaged changes. Both
# exit 2 when git-clang-format skips a file with added lines, check even when another file has violations. It skips
# names that git quotes (with ", \ or a control character such as tab or newline), files that .clang-format-ignore
# matches, and symlinks.
#
# With GITHUB_STEP_SUMMARY set, it appends the report, or why the check could not run, to that file, then touches
# $CLANG_FORMAT_REPORTED if that is set. GITHUB_BASE_REF names the base branch in the report (default dev), and
# GITHUB_ACTIONS=true turns errors and warnings into annotations.
#
set -Eeuo pipefail
# set -e alone exits with the status of the command that failed, which can be 1, the status for violations.
trap 'exit 2' ERR

usage() {
  cat >&2 <<'EOF'
usage: changed-lines.sh check --merge <rev>
       changed-lines.sh check <ref>
       changed-lines.sh fix <ref>
EOF
  exit 2
}

annotate() {
  if [ "${GITHUB_ACTIONS:-}" = true ]; then
    echo "::$1::$2"
  else
    echo "$1: $2" >&2
  fi
}

reported() {
  if [ -n "${CLANG_FORMAT_REPORTED:-}" ]; then
    touch "$CLANG_FORMAT_REPORTED"
  fi
}

# cannot_run <message> [<reason for the summary, when <message> only makes sense on the console>]
cannot_run() {
  annotate error "$1"
  if [ -n "${GITHUB_STEP_SUMMARY:-}" ]; then
    {
      echo '### The clang-format check could not run'
      echo
      echo "The lines this pull request changes were not checked: ${2:-$1}."
      echo 'This says nothing about the formatting of the pull request.'
    } >> "$GITHUB_STEP_SUMMARY"
    reported
  fi
  exit 2
}

exclude=':!axiom/vendor'

# --binary: never the clang-format on PATH. --style=file:.clang-format: a missing .clang-format is an error (status 2),
# not a silent fall back to LLVM style. axiom/vendor is third-party code we do not format.
git_clang_format() {
  "$venv/bin/git-clang-format" --binary "$venv/bin/clang-format" --style=file:.clang-format --extensions c,h \
    "$@" -- "$exclude"
}

# c_files_with_added_lines <git diff command> <its arguments>...
# numstat prints "<lines added><tab><lines deleted><tab><file>", with "-" for a binary file.
c_files_with_added_lines() {
  local tool="$1"
  shift
  git "$tool" --numstat "$@" -- '*.c' '*.h' "$exclude" | awk -F '\t' '$1 ~ /^[1-9]/ { print $3 }'
}

# A fence one backtick longer than the longest run in the diff (and at least 4), so no line of the diff can close it.
# The diff is cut at 500000 bytes, below the 1 MiB that GitHub allows for the summary of a step. head -c can stop in
# the middle of a line, which would swallow the closing fence: drop that line.
violations_summary() {
  local fence size
  fence="$({ LC_ALL=C grep -oE '`+' "$1" || [ "$?" -eq 1 ]; } |
    awk '{ if (length($0) > n) n = length($0) } END { if (n < 3) n = 3; for (i = 0; i <= n; i++) printf "`" }')"
  size=$(( $(wc -c < "$1") ))
  cat <<'EOF'
### The lines this pull request changes do not follow `.clang-format`

clang-format wants these changes. Only the lines the pull request adds or changes are checked,
except that a file it renames is checked in full. clang-format reformats whole statements, so
the diff can include unchanged lines of a statement you touched.

EOF
  echo "${fence}diff"
  if [ "$size" -gt 500000 ]; then
    head -c 500000 "$1" | sed '$d'
  else
    cat "$1"
  fi
  echo "$fence"
  if [ "$size" -gt 500000 ]; then
    echo
    echo 'The diff is cut at 500000 bytes. The log of the check step has all of it.'
  fi
  cat <<'EOF'

To fix them, format the lines your branch changes, from the repository root, with your changes committed
or staged. `<remote>` is the git remote that points at newrelic/newrelic-php-agent: not `origin` if you
work from a fork.

```sh
EOF
  echo "git fetch <remote> $base"
  echo "make clang-format CLANG_FORMAT_BASE=<remote>/$base"
  echo '```'
}

list_changed() {
  echo "C and header files with added lines, found without git-clang-format:"
  if [ -n "$1" ]; then
    printf '  %s\n' "${1//$'\n'/$'\n'  }"
  else
    echo "  (none)"
  fi
}

# all_checked <C and header files with added lines> <output of git-clang-format -v>
# -v lists the files that git-clang-format checks under a heading, each indented by 4 spaces. Without the heading,
# every file counts as not checked, so a change to that output fails the check instead of passing it.
all_checked() {
  local checked file unchecked='' reason
  if [ -z "$1" ]; then
    return
  fi
  checked="$(awk '$0 == "Running clang-format on the following files:" { listed = 1; next }
    listed && /^    / { print; next } { listed = 0 }' "$2")"
  while IFS= read -r file; do
    if ! grep -Fqx -- "    $file" <<< "$checked"; then
      unchecked="$unchecked"$'\n'"  $file"
    fi
  done <<< "$1"
  if [ -n "$unchecked" ]; then
    reason="git-clang-format did not check some files to which the pull request adds C or header lines"
    cannot_run "git-clang-format did not check these files, which gained C or header lines:$unchecked" \
      "$reason (listed in the log of this step)"
  fi
}

# git-clang-format --diff prints its diff with git diff, which hands it to an external diff driver if one is set. No
# GIT_CONFIG_* value turns diff.external off: an empty one makes git diff fail. fix prints no diff and does not refuse.
refuse_external_diff() {
  local message external
  if [ -n "${GIT_EXTERNAL_DIFF:-}" ]; then
    message="GIT_EXTERNAL_DIFF is set, so git diff would run $GIT_EXTERNAL_DIFF instead of printing the diff of"
    cannot_run "$message git-clang-format: unset GIT_EXTERNAL_DIFF"
  fi
  if external="$(git config --get diff.external)" && [ -n "$external" ]; then
    message="diff.external is set, so git diff would run $external instead of printing the diff of git-clang-format."
    message="$message make clang-format runs no git diff, so the setting does not affect it;"
    message="$message git config --show-origin diff.external shows where it is set"
    cannot_run "$message"
  fi
}

# check <C and header files with added lines> <git-clang-format commits>...
# Status 1 without a diff is a crash (an uncaught Python error exits 1). Status 0 with "no modified files to format"
# while C or header lines were added means git-clang-format skipped every file. The second run, with -v, lists the
# files it checks: -v in the first run would add that list to the diff in the report.
check() {
  local changed="$1" status=0 reason
  shift
  # With no added C or header line, git-clang-format 23.1.5 finds nothing to format and runs no git diff (as read in its
  # source; other versions were not read), so a diff driver does not matter.
  if [ -n "$changed" ]; then
    refuse_external_diff
  fi
  git_clang_format --diff "$@" > "$wanted" || status=$?
  cat "$wanted"
  if [ "$status" -eq 1 ] && ! grep -q '^diff --git ' "$wanted"; then
    cannot_run "git-clang-format exited with status 1 but printed no diff; it probably crashed (see the log)"
  fi
  list_changed "$changed"
  case "$status" in
    0)
      if [ -z "$changed" ]; then
        echo "No C or header lines changed; nothing to check."
        return
      elif grep -qx 'no modified files to format' "$wanted"; then
        reason="git-clang-format checked no file, yet the pull request adds lines to C or header files"
        cannot_run "git-clang-format checked no file, yet C or header lines were added (listed above)" \
          "$reason (listed in the log of this step)"
      fi
      ;;
    1) ;;
    *)
      cannot_run "git-clang-format failed with exit status $status"
      ;;
  esac
  if [ -n "$changed" ]; then
    # Measured with a -v list of 40 files with 200-character names: the first 8170 bytes of the list reached the file
    # before the diff that git diff writes, and the rest after it. With PYTHONUNBUFFERED=1 the list came whole, first.
    PYTHONUNBUFFERED=1 git_clang_format -v --diff "$@" > "$listing" || true
    all_checked "$changed" "$listing"
  fi
  if [ "$status" -eq 0 ]; then
    echo "The changed lines follow .clang-format."
    return
  fi
  if [ -n "${GITHUB_STEP_SUMMARY:-}" ]; then
    annotate warning "The changed lines do not follow .clang-format; see the job summary"
    violations_summary "$wanted" >> "$GITHUB_STEP_SUMMARY"
    reported
  else
    annotate warning "The changed lines do not follow .clang-format"
  fi
  exit 1
}

# fix <C and header files with added lines> <git-clang-format commit>
# Status 1 is success: git-clang-format reformatted the files it lists after "changed files:". Status 1 without that
# list is a crash. Status 0 with "no modified files to format" is as in check. Unlike in check, -v goes in the only
# run, whose output is no diff.
fix() {
  local changed="$1" status=0
  shift
  git_clang_format -v "$@" > "$wanted" || status=$?
  cat "$wanted"
  case "$status" in
    0)
      if [ -n "$changed" ] && grep -qx 'no modified files to format' "$wanted"; then
        list_changed "$changed"
        cannot_run "git-clang-format checked no file, yet C or header lines were added (listed above)"
      fi
      ;;
    1)
      if ! grep -qx 'changed files:' "$wanted"; then
        cannot_run "git-clang-format exited with status 1 but listed no changed files; it probably crashed"
      fi
      ;;
    *)
      cannot_run "git-clang-format failed with exit status $status"
      ;;
  esac
  all_checked "$changed" "$wanted"
}

rev='' ref=''
if [ "$#" -eq 3 ] && [ "$1" = check ] && [ "$2" = --merge ]; then
  rev="$3"
elif [ "$#" -eq 2 ] && { [ "$1" = check ] || [ "$1" = fix ]; } && [ "${2#-}" = "$2" ]; then
  ref="$2"
else
  usage
fi
base="${GITHUB_BASE_REF:-dev}"

if ! git_error="$(git rev-parse --show-toplevel 2>&1 > /dev/null)"; then
  cannot_run "git does not work here: $git_error"
fi
if [ -z "${CLANG_FORMAT_VENV:-}" ]; then
  cannot_run 'set CLANG_FORMAT_VENV to an installed venv (make bin/clang-format-venv/.installed)'
fi
if ! "$CLANG_FORMAT_VENV/bin/clang-format" --version > /dev/null; then
  message="the venv at $CLANG_FORMAT_VENV does not run on this machine (built on another OS?):"
  cannot_run "$message delete it and reinstall it (make bin/clang-format-venv/.installed)"
fi
case "$CLANG_FORMAT_VENV" in
  /*) venv="$CLANG_FORMAT_VENV" ;;
  *) venv="$PWD/$CLANG_FORMAT_VENV" ;;
esac
cd "$(git rev-parse --show-toplevel)"

# git-clang-format prints its diff with git diff, which follows the user's color and prefix settings. It skips a file
# whose name git quotes, which core.quotePath=false keeps git from doing for non-ASCII names.
n="${GIT_CONFIG_COUNT:-0}"
export "GIT_CONFIG_KEY_$n=color.diff" "GIT_CONFIG_VALUE_$n=never"
export "GIT_CONFIG_KEY_$((n + 1))=diff.noprefix" "GIT_CONFIG_VALUE_$((n + 1))=false"
export "GIT_CONFIG_KEY_$((n + 2))=core.quotePath" "GIT_CONFIG_VALUE_$((n + 2))=false"
export GIT_CONFIG_COUNT="$((n + 3))"

wanted="$(mktemp "${TMPDIR:-/tmp}/clang-format.XXXXXX")"
listing="$(mktemp "${TMPDIR:-/tmp}/clang-format.XXXXXX")"
trap 'rm -f "$wanted" "$listing"' EXIT

if [ -n "$rev" ]; then
  if ! git rev-parse --verify --quiet "$rev^2" > /dev/null; then
    message="$rev has no second parent (not a merge commit, or fetch-depth too small),"
    cannot_run "$message so $rev^1 is not the base branch tip"
  fi
  changed="$(c_files_with_added_lines diff-tree -r --no-commit-id "$rev^1" "$rev")"
  check "$changed" "$rev^1" "$rev"
else
  if ! git rev-parse --verify --quiet "$ref^{commit}" > /dev/null; then
    cannot_run "cannot find $ref: fetch it, or set CLANG_FORMAT_BASE"
  fi
  if ! fork_point="$(git merge-base "$ref" HEAD)"; then
    cannot_run "cannot find a commit that $ref and HEAD have in common"
  fi
  # A file that was only touched looks changed to git diff-files, which git-clang-format asks.
  git update-index -q --refresh
  changed="$(c_files_with_added_lines diff-index "$fork_point")"
  if [ "$1" = check ]; then
    check "$changed" "$fork_point"
  else
    fix "$changed" "$fork_point"
  fi
fi
