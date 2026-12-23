//
// Copyright 2020 New Relic Corporation. All rights reserved.
// SPDX-License-Identifier: Apache-2.0
//

package main

import (
	"testing"

	"github.com/newrelic/newrelic-php-agent/daemon/internal/newrelic/integration"
)

func TestStoppedBySkipIf(t *testing.T) {
	tests := []struct {
		name       string
		body       string
		warnIsFail bool
		stopped    bool
		skipped    bool
		warned     bool
		reason     string
	}{
		{name: "no output", body: ""},
		{name: "other output", body: "ok\n"},
		{name: "skip", body: "skip: not supported\n", stopped: true, skipped: true, reason: "skip: not supported"},
		{name: "warn", body: "warn: pcntl extension required\n", stopped: true, warned: true, reason: "warn: pcntl extension required"},
		{name: "warn with -warnisfail", body: "warn: pcntl extension required\n", warnIsFail: true, stopped: true, warned: true, reason: "warn: pcntl extension required"},
		{name: "warn without a colon", body: "warning\n"},
	}

	saved := *flagWarnIsFail
	defer func() { *flagWarnIsFail = saved }()

	for _, tc := range tests {
		*flagWarnIsFail = tc.warnIsFail
		test := &integration.Test{}

		stopped := stoppedBySkipIf(test, []byte(tc.body))

		if stopped != tc.stopped || test.Skipped != tc.skipped || test.Warned != tc.warned {
			t.Errorf("%s: stopped=%v skipped=%v warned=%v, want stopped=%v skipped=%v warned=%v",
				tc.name, stopped, test.Skipped, test.Warned, tc.stopped, tc.skipped, tc.warned)
		}

		reason := ""
		if test.Err != nil {
			reason = test.Err.Error()
		}
		if reason != tc.reason {
			t.Errorf("%s: reason=%q, want %q", tc.name, reason, tc.reason)
		}
	}
}
