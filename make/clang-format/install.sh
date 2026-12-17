#!/usr/bin/env bash
#
# Copyright 2026 New Relic Corporation. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
#
# Install the clang-format and git-clang-format pinned in requirements.txt into the virtual environment <venv-dir>.
# CI and "make bin/clang-format-venv/.installed" both run this script.
#
# Usage: install.sh <venv-dir>
#
# Exits 2 when it refuses to touch <venv-dir> or when python3 cannot create a virtual environment.
# When pip fails, it exits with pip's own status and leaves <venv-dir> behind.
#
set -euo pipefail

if [ "$#" -ne 1 ] || [ -z "$1" ]; then
  echo "usage: install.sh <venv-dir>" >&2
  exit 2
fi
venv="$1"
here="$(CDPATH='' cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"

# python3 -m venv --clear empties the directory first.
if [ -e "$venv" ] && { [ ! -d "$venv" ] || [ -n "$(ls -A "$venv")" ]; } && [ ! -f "$venv/pyvenv.cfg" ]; then
  echo "$venv exists and is not a virtual environment; refusing to replace it" >&2
  exit 2
fi

# By now $venv was absent, empty or a virtual environment, so removing what a failed attempt left is safe.
if ! python3 -m venv --clear "$venv"; then
  rm -rf "$venv"
  echo "python3 -m venv failed: on Debian or Ubuntu install python3-venv;" \
    "in make dev-shell, run this on the host" >&2
  exit 2
fi

# requirements.txt has the hashes of every file PyPI published for the pinned version when it was generated, so a file
# that changes on PyPI later fails the install. --only-binary makes a machine without a matching wheel fail, instead of
# building clang-format from a source distribution.
"$venv/bin/pip" install --quiet --disable-pip-version-check --only-binary=:all: --require-hashes \
  -r "$here/requirements.txt"
"$venv/bin/clang-format" --version
