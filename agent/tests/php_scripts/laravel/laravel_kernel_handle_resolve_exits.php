<?php

/*
 * Copyright 2026 New Relic Corporation. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

namespace Illuminate\Foundation\Http {
    class Kernel
    {
        protected $app;

        public function __construct($app)
        {
            $this->app = $app;
        }

        public function handle($request)
        {
            return 'response';
        }
    }
}

namespace {
    require __DIR__ . '/Illuminate/Foundation/Application.php';

    /*
     * An application booted before the request, as in a long-running worker,
     * whose exception handler exits with status 1 when it is resolved, as a
     * dd() in its constructor does.
     */
    class booted_application extends \Illuminate\Foundation\Application
    {
        protected $booted = true;

        public $exits = 0;

        public function offsetGet($key): mixed
        {
            if ('Illuminate\Contracts\Debug\ExceptionHandler' === $key) {
                $this->exits++;
                exit(1);
            }
            return parent::offsetGet($key);
        }
    }

    $app = new booted_application();
    $kernel = new \Illuminate\Foundation\Http\Kernel($app);
    $response = $kernel->handle(null);
}
