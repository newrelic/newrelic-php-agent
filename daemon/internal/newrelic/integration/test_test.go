//
// Copyright 2020 New Relic Corporation. All rights reserved.
// SPDX-License-Identifier: Apache-2.0
//

package integration

import (
	"bytes"
	"maps"
	"reflect"
	"slices"
	"testing"

	"github.com/newrelic/newrelic-php-agent/daemon/internal/newrelic/sysinfo"
)

func TestGetEnvVarsFromBody_RemovesEnvLinesAndSetsEnv(t *testing.T) {
	test := &Test{Env: make(map[string]string)}
	input := []byte("starting it out\nNR_EXPECT_ENV_VAR[BLUE]=apricot\nrandomoutputpart 1\nNR_EXPECT_ENV_VAR[YELLOW]=kiwi\nsome other random output")
	expectedOutput := []byte("starting it out\nrandomoutputpart 1\nsome other random output")
	expectedEnv := map[string]string{"BLUE": "apricot", "YELLOW": "kiwi"}

	output := test.GetEnvVarsFromBody(input)

	if !bytes.Equal(output, expectedOutput) {
		t.Errorf("Expected output:\n%q\ngot:\n%q", expectedOutput, output)
	}
	if !reflect.DeepEqual(test.Env, expectedEnv) {
		t.Errorf("Expected Env: %+v, got: %+v", expectedEnv, test.Env)
	}
}

func TestGetEnvVarsFromBody_NoEnvLines(t *testing.T) {
	test := &Test{Env: make(map[string]string)}
	input := []byte("starting it out\nand continuing on\neaching the end")
	expectedOutput := []byte("starting it out\nand continuing on\neaching the end")
	expectedEnv := map[string]string{}

	output := test.GetEnvVarsFromBody(input)

	if !bytes.Equal(output, expectedOutput) {
		t.Errorf("Expected output:\n%q\ngot:\n%q", expectedOutput, output)
	}
	if !reflect.DeepEqual(test.Env, expectedEnv) {
		t.Errorf("Expected Env: %+v, got: %+v", expectedEnv, test.Env)
	}
}

func TestGetEnvVarsFromBody_EmptyInput(t *testing.T) {
	test := &Test{Env: make(map[string]string)}
	input := []byte("")
	expectedOutput := []byte("")
	expectedEnv := map[string]string{}

	output := test.GetEnvVarsFromBody(input)

	if !bytes.Equal(output, expectedOutput) {
		t.Errorf("Expected output:\n%q\ngot:\n%q", expectedOutput, output)
	}
	if !reflect.DeepEqual(test.Env, expectedEnv) {
		t.Errorf("Expected Env: %+v, got: %+v", expectedEnv, test.Env)
	}
}

func TestScrubHost(t *testing.T) {
	host, err := sysinfo.Hostname()
	if err != nil {
		t.Fatal(err)
	}

	tests := []struct {
		in   []byte
		want []byte
	}{
		{
			in:   []byte("Datastore/instance/Memcached/" + host + "/11211"),
			want: []byte("Datastore/instance/Memcached/__HOST__/11211"),
		},
		{
			in:   []byte(`"host":"` + host + `"`),
			want: []byte(`"host":"__HOST__"`),
		},
		{
			in:   []byte(`"host":"aaa` + host + `"`),
			want: []byte(`"host":"aaa` + host + `"`),
		},
		{
			in:   []byte(`"host":"` + host + `bbb"`),
			want: []byte(`"host":"` + host + `bbb"`),
		},
		{
			in:   []byte(`"host":"999` + host + `"`),
			want: []byte(`"host":"999` + host + `"`),
		},
		{
			in:   []byte(`"host":"` + host + `999"`),
			want: []byte(`"host":"` + host + `999"`),
		},
		{
			in:   []byte(`"host":"___` + host + `"`),
			want: []byte(`"host":"___` + host + `"`),
		},
		{
			in:   []byte(`"host":"` + host + `___"`),
			want: []byte(`"host":"` + host + `___"`),
		},
	}

	for i, tt := range tests {
		if got := ScrubHost(tt.in); !bytes.Equal(got, tt.want) {
			t.Errorf("%d. ScrubHost(%q) = %q; got %q", i, tt.in, tt.want, got)
		}
	}
}

func TestSubsEnvVar(t *testing.T) {
	k := "TEST_KEY"
	v := "test_value"
	test := NewTest("SubsEnvVar")
	test.Env[k] = v

	tests := []struct {
		in   []byte
		want []byte
	}{
		{
			in:   []byte("External/ENV[" + k + "]/all"),
			want: []byte("External/" + v + "/all"),
		},
		{
			in:   []byte("External/ENV[NON_EXISTING_KEY]/all"),
			want: []byte("External//all"),
		},
	}

	for i, tt := range tests {
		if got := test.subEnvVars(tt.in); !bytes.Equal(got, tt.want) {
			t.Errorf("%d. Test.subsEnvVar(%q) = %q; want %q", i, tt.in, got, tt.want)
		}
	}
}

func makeTestWithEnv(name string, e map[string]string) *Test {
	t := NewTest(name)
	if nil != e {
		maps.Copy(t.Env, e)
	}
	return t
}

func TestMerge(t *testing.T) {
	m1_k := "OS_KEY"
	m1_v := "os_value"
	m2_k := "TEST_KEY"
	m2_v := "test_value"
	m1 := map[string]string{
		m1_k: m1_v,
	}
	m2 := map[string]string{
		m2_k: m2_v,
	}
	same_key_diff_val := map[string]string{
		m1_k: m2_v,
	}
	tests := []struct {
		name string
		m    map[string]string
		k    string
		want string
	}{
		{name: "MergeEmptyMap", m: nil, k: m1_k, want: m1_v},
		{name: "MergeDiffMaps", m: m2, k: m1_k, want: m1_v},
		{name: "MergeMapWithSameKeys", m: same_key_diff_val, k: m1_k, want: m2_v},
	}
	for i, tt := range tests {
		mm := merge(m1, tt.m)
		got := mm[tt.k]
		if got != tt.want {
			t.Errorf("%d. %s - got: %s; want %s", i, tt.name, got, tt.want)
		}
	}
}

func TestParsePHPModulesKeepsEveryLine(t *testing.T) {
	test := NewTest("modules")
	content := []byte("\nextension=pcntl.so\nextension = posix.so\nzend_extension=opcache.so\n")

	if err := parsePHPModules(test, content); err != nil {
		t.Fatal(err)
	}

	want := []string{"extension=pcntl.so", "extension=posix.so", "zend_extension=opcache.so"}
	if !reflect.DeepEqual(test.PhpModules, want) {
		t.Errorf("PhpModules = %q, want %q", test.PhpModules, want)
	}
}

func TestHandlePHPModules(t *testing.T) {
	ctx := &Context{
		PHP: "php",
		CGI: "php-cgi",
		DefaultModules: map[string]map[string]bool{
			"php":     {"posix": true, "zend opcache": true},
			"php-cgi": {},
		},
	}
	test := NewTest("modules")
	test.PhpModules = []string{"zend_extension=opcache.so", "extension=pcntl.so", "extension=/ext/posix.so"}

	// OPcache is left to the runner, and a module loaded by default isn't
	// loaded again.
	if got, want := test.HandlePHPModules("php", ctx), []string{"extension=pcntl.so"}; !reflect.DeepEqual(got, want) {
		t.Errorf("php: got %q, want %q", got, want)
	}
	if got, want := test.HandlePHPModules("php-cgi", ctx), []string{"extension=pcntl.so", "extension=/ext/posix.so"}; !reflect.DeepEqual(got, want) {
		t.Errorf("php-cgi: got %q, want %q", got, want)
	}
}

// phpSettings returns the values of the -d options in args.
func phpSettings(args []string) []string {
	var settings []string
	for i := 0; i+1 < len(args); i++ {
		if args[i] == "-d" {
			settings = append(settings, args[i+1])
		}
	}
	return settings
}

func TestPHPModulesLoadBesidesTheAgentInTheRunOnly(t *testing.T) {
	ctx := NewContext("php", "php-cgi")
	ctx.Settings = map[string]string{"extension": "/agent/newrelic.so"}
	ctx.OPCacheModuleLoaded = map[string]bool{"php": true, "php-cgi": true}
	ctx.UseOPCache = true

	test := NewTest("modules")
	test.Path = "test_modules.php"
	test.rawSkipIf = []byte("<?php\n")
	test.PhpModules = []string{"extension=pcntl.so"}

	run, err := test.MakeRun(ctx)
	if err != nil {
		t.Fatal(err)
	}
	settings := phpSettings(run.(*CLI).Args)
	for _, want := range []string{"extension=/agent/newrelic.so", "extension=pcntl.so"} {
		if !slices.Contains(settings, want) {
			t.Errorf("run settings %q don't include %q", settings, want)
		}
	}

	skipIf, err := test.MakeSkipIf(ctx)
	if err != nil {
		t.Fatal(err)
	}
	settings = phpSettings(skipIf.(*tempFileWrapper).tx.(*CLI).Args)
	if !slices.Contains(settings, "extension=/agent/newrelic.so") {
		t.Errorf("SKIPIF settings %q don't include the agent", settings)
	}
	if slices.Contains(settings, "extension=pcntl.so") {
		t.Errorf("SKIPIF settings %q include a PHPMODULES module", settings)
	}
}
