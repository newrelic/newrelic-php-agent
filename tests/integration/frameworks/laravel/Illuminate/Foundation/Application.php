<?php
/*
 * Copyright 2026 New Relic Corporation. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Mock of Laravel's application container. The agent detects Laravel by the
 * path of the file that defines this class, which must end with
 * illuminate/foundation/application.php, so the mock lives in a path that
 * mirrors the real one. The integration runner only runs test_*.php files,
 * so this file is not run as a test.
 */

namespace Illuminate\Foundation {
    class Application implements \ArrayAccess {
        const VERSION = '11.0.0';

        private $bindings = array();
        protected $booted = false;

        /*
         * Keys resolved before the application booted. Backs the "nothing
         * resolved before boot" check in test_kernel_handle_boots_application.php.
         */
        public $resolvedBeforeBoot = array();

        /* How many times each key was resolved, whether or not it threw. */
        public $resolveCount = array();

        /* Keys whose resolution throws a RuntimeException. */
        public $throwOnResolve = array();

        /*
         * Keys whose resolution prints a line and calls exit(), as a dd() in a
         * binding does.
         */
        public $exitOnResolve = array();

        public function __construct() {
        }

        public function boot() {
            $this->booted = true;
        }

        public function isBooted() {
            return $this->booted;
        }

        public function bind($key, $value) {
            $this->bindings[$key] = $value;
        }

        public function offsetExists($key): bool {
            return isset($this->bindings[$key]);
        }

        #[\ReturnTypeWillChange]
        public function offsetGet($key) {
            if (!isset($this->resolveCount[$key])) {
                $this->resolveCount[$key] = 0;
            }
            $this->resolveCount[$key]++;

            if (in_array($key, $this->throwOnResolve, true)) {
                throw new \RuntimeException("cannot resolve $key");
            }

            if (in_array($key, $this->exitOnResolve, true)) {
                echo "exit while resolving $key\n";
                exit;
            }

            if (!$this->booted) {
                $this->resolvedBeforeBoot[] = $key;
            }
            return $this->bindings[$key];
        }

        public function offsetSet($key, $value): void {
            $this->bindings[$key] = $value;
        }

        public function offsetUnset($key): void {
            unset($this->bindings[$key]);
        }
    }
}
