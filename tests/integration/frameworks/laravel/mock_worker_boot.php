<?php
/*
 * Copyright 2026 New Relic Corporation. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

/*
 * Minimal Laravel mocks reproducing a long-running worker (e.g. Octane on
 * FrankenPHP): the application is constructed and booted once, then the HTTP
 * kernel handles requests. Tests decide whether the boot happens inside or
 * outside a transaction.
 */

namespace {
    /*
     * The mock Application lives in a path ending with
     * illuminate/foundation/application.php, which is how the agent detects
     * Laravel.
     */
    require_once __DIR__ . '/Illuminate/Foundation/Application.php';
}

namespace Illuminate\Http {
    class Request {
    }
}

namespace Illuminate\Routing {
    class Route {
        private $name;

        public function __construct($name) {
            $this->name = $name;
        }

        public function getName() {
            return $this->name;
        }
    }

    class Router {
        private $current;

        public function __construct($routeName) {
            $this->current = new Route($routeName);
        }

        public function current() {
            return $this->current;
        }

        public function prepareResponse($request, $response) {
            return $response;
        }
    }
}

namespace Illuminate\Foundation\Http {
    class Kernel {
        protected $app;
        protected $router;
        protected $middleware = array('App\Http\Middleware\MockMiddleware');

        public function __construct($app, $router, $middleware = 'App\Http\Middleware\MockMiddleware') {
            $this->app = $app;
            $this->router = $router;
            $this->middleware = array($middleware);
        }

        public function handle($request, $action) {
            /*
             * A regular request boots the application from within handle().
             * A test may give the kernel something that is not an application.
             */
            if ($this->app instanceof \Illuminate\Foundation\Application && !$this->app->isBooted()) {
                $this->app->boot();
            }

            try {
                /*
                 * As in Laravel, the router prepares the response inside the
                 * pipeline, so a middleware that returns early skips it.
                 */
                $terminal = function ($request) use ($action) {
                    return $this->router->prepareResponse($request, $action($request));
                };
                $class = $this->middleware[0];
                $middleware = new $class;
                return $middleware->handle($request, $terminal);
            } catch (\Throwable $e) {
                $handler = $this->app['Illuminate\Contracts\Debug\ExceptionHandler'];
                $handler->report($e);
                return $handler->render($request, $e);
            }
        }
    }
}

namespace App\Http\Middleware {
    class MockMiddleware {
        public function handle($request, $next) {
            return $next($request);
        }
    }

    class ReturnsEarlyMiddleware {
        public function handle($request, $next) {
            return 'early';
        }
    }
}

namespace App\Exceptions {
    class Handler {
        public function shouldReport($e) {
            return true;
        }

        public function report($e) {
        }

        public function render($request, $e) {
            return 'rendered';
        }
    }
}

namespace {
    /*
     * Build the application and its HTTP kernel. A worker also boots the
     * application once, at worker boot; a regular request leaves booting to
     * Kernel::handle(). $middleware is the class the kernel lists in its
     * $middleware array, and the one handle() runs.
     */
    function mock_kernel($routeName, $boot, $middleware = 'App\Http\Middleware\MockMiddleware') {
        $app = new Illuminate\Foundation\Application;
        $router = new Illuminate\Routing\Router($routeName);
        $kernel = new Illuminate\Foundation\Http\Kernel($app, $router, $middleware);
        $app->bind('Illuminate\Contracts\Http\Kernel', $kernel);
        $app->bind('Illuminate\Contracts\Debug\ExceptionHandler', new App\Exceptions\Handler);
        if ($boot) {
            $app->boot();
        }

        return array($app, $kernel);
    }

    function mock_worker_boot($routeName) {
        list(, $kernel) = mock_kernel($routeName, true);

        return $kernel;
    }
}
