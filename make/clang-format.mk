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
