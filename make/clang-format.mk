#
# Copyright 2026 New Relic Corporation. All rights reserved.
# SPDX-License-Identifier: Apache-2.0
#

#
# Recipes for checking the formatting of the C and header lines a branch changes,
# with the clang-format version pinned in make/clang-format/requirements.txt.
#
# Note: The recipes in this file assume the current working directory is
# the top-level of the project.
#

CLANG_FORMAT_DIR := make/clang-format
CLANG_FORMAT_VENV ?= bin/clang-format-venv
CLANG_FORMAT_BASE ?= origin/dev
BATS ?= bats

# The stamp, not the directory, shows that an install finished: a failed one leaves the directory behind.
$(CLANG_FORMAT_VENV)/.installed: $(CLANG_FORMAT_DIR)/requirements.txt $(CLANG_FORMAT_DIR)/install.sh
	$(CLANG_FORMAT_DIR)/install.sh $(abspath $(CLANG_FORMAT_VENV))
	touch $@

.PHONY: clang-format clang-format-check clang-format-check-merges clang-format-tests

# clang-format rewrites files in the working tree: commit or stage your changes first.
clang-format: $(CLANG_FORMAT_VENV)/.installed
	CLANG_FORMAT_VENV=$(abspath $(CLANG_FORMAT_VENV)) $(CLANG_FORMAT_DIR)/changed-lines.sh fix $(CLANG_FORMAT_BASE)

clang-format-check: $(CLANG_FORMAT_VENV)/.installed
	CLANG_FORMAT_VENV=$(abspath $(CLANG_FORMAT_VENV)) $(CLANG_FORMAT_DIR)/changed-lines.sh check $(CLANG_FORMAT_BASE)

# Checks the last 5 merges into the base with the pinned clang-format, for a version bump, which changes no C file.
# --first-parent skips sync merges, which report false violations.
clang-format-check-merges: $(CLANG_FORMAT_VENV)/.installed
	status=0; \
	for merge in $$(git log --first-parent --merges -n 5 --format=%H $(CLANG_FORMAT_BASE)); do \
	  git log -1 --format='== %h %s' $$merge; \
	  CLANG_FORMAT_VENV=$(abspath $(CLANG_FORMAT_VENV)) $(CLANG_FORMAT_DIR)/changed-lines.sh check --merge $$merge \
	    || status=$$?; \
	done; \
	exit $$status

# Needs bats 1.5 or later (local.bats uses run --separate-stderr).
clang-format-tests: $(CLANG_FORMAT_VENV)/.installed
	CLANG_FORMAT_VENV=$(abspath $(CLANG_FORMAT_VENV)) $(BATS) $(CLANG_FORMAT_DIR)/tests
