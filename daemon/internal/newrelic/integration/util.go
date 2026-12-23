//
// Copyright 2020 New Relic Corporation. All rights reserved.
// SPDX-License-Identifier: Apache-2.0
//

package integration

import (
	"bytes"
	"fmt"
	"os"
	"os/exec"
	"path/filepath"
	"strings"
)

func GetPHPVersion() string {
	cmd := exec.Command("php", "-d", "newrelic.daemon.dont_launch=3", "-r", "echo PHP_VERSION;")

	output, err := cmd.Output()
	if err != nil {
		fmt.Printf("Failed to get PHP version: %v\n", err)
		return "failed"
	}

	return string(output)
}

func GetAgentVersion(agent_extension string) string {
	cmd := exec.Command("php", "-d", "newrelic.daemon.dont_launch=3", "-d", "extension="+agent_extension, "-r", "echo phpversion('newrelic');")

	output, err := cmd.Output()
	if err != nil {
		return fmt.Errorf("Failed to get agent version: %v", err).Error()
	}
	return string(output)
}

func IsOPcacheLoaded(php_executable string) bool {
	fmt.Printf("Checking if OPcache is loaded using %s\n", php_executable)
	cmd := exec.Command(php_executable, "-d", "newrelic.daemon.dont_launch=3", "-m")

	output, err := cmd.Output()

	if err != nil {
		fmt.Printf("Failed to check if OPcache is loaded: %v\n", err)
		os.Exit(1)
	}

	// Check if "Zend OPcache" is in the output
	return bytes.Contains(output, []byte("Zend OPcache"))
}

// ModuleName returns the name that `php -m` lists, in lower case, for the
// module in file: "/path/to/pcntl.so" gives "pcntl". It doesn't hold for
// OPcache, which `php -m` lists as "Zend OPcache".
func ModuleName(file string) string {
	return strings.ToLower(strings.TrimSuffix(filepath.Base(strings.TrimSpace(file)), ".so"))
}

// defaultModules returns the names of the modules that php_executable loads
// by default, in lower case.
func defaultModules(php_executable string) map[string]bool {
	cmd := exec.Command(php_executable, "-d", "newrelic.daemon.dont_launch=3", "-m")

	output, err := cmd.Output()
	if err != nil {
		fmt.Printf("Failed to list the modules of %s: %v\n", php_executable, err)
		os.Exit(1)
	}

	modules := make(map[string]bool)
	for _, line := range strings.Split(string(output), "\n") {
		name := strings.TrimSpace(line)
		if name == "" || strings.HasPrefix(name, "[") {
			continue
		}
		modules[strings.ToLower(name)] = true
	}
	return modules
}

func GetDefaultModules(php, cgi string) map[string]map[string]bool {
	return map[string]map[string]bool{
		php: defaultModules(php),
		cgi: defaultModules(cgi),
	}
}

func GetOPCacheModuleLoaded(php, cgi string) map[string]bool {
	result := make(map[string]bool)

	result[php] = IsOPcacheLoaded(php)
	result[cgi] = IsOPcacheLoaded(cgi)

	fmt.Printf("OPcache default loaded status: %+v\n", result)

	return result
}
