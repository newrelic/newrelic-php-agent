/*
 * Copyright 2020 New Relic Corporation. All rights reserved.
 * SPDX-License-Identifier: Apache-2.0
 */

#include "nr_php_packages.h"
#include "nr_txn.h"
#include "php_agent.h"
#include "php_call.h"
#include "php_user_instrument.h"
#include "php_error.h"
#include "php_execute.h"
#include "php_globals.h"
#include "php_wrapper.h"
#include "fw_hooks.h"
#include "php_hash.h"
#include "fw_laravel_queue.h"
#include "fw_support.h"
#include "util_logging.h"
#include "util_memory.h"
#include "util_strings.h"

#include "ext/standard/php_versioning.h"
#include "Zend/zend_exceptions.h"

#define PHP_PACKAGE_NAME "laravel/framework"

/*
 * Forward declarations of useful static functions.
 */

/*
 * Purpose : Given a router service that looks at least a little like Laravel's
 *           default and a request object, attempt to name the transction.
 *
 * Params  : 1. The router service.
 *           2. The request object.
 */
static void nr_laravel_name_transaction(zval* router, zval* request TSRMLS_DC);

/*
 * Purpose : Given a transaction, decides if it's OK to go ahead and assign
 *           the $METHOD/index.php name **or** if we should skip assigning
 *           that name because a previous call to nr_laravel_name_transaction
 *           has already assigned a better name.
 *
 * Params  : 1. The router service.
 *           2. The request object.
 */
static nr_status_t nr_laravel_should_assign_generic_path(const nrtxn_t* txn,
                                                         zval* request
                                                             TSRMLS_DC);

static void nr_laravel_name_transaction_from_zval(const zval* name TSRMLS_DC) {
  char* name_terminated = nr_alloca(Z_STRLEN_P(name) + 1);

  nr_strxcpy(name_terminated, Z_STRVAL_P(name), Z_STRLEN_P(name));
  nr_txn_set_path("Laravel", NRPRG(txn), name_terminated, NR_PATH_TYPE_ACTION,
                  NR_OK_TO_OVERWRITE);
}

static nr_status_t nr_laravel_name_transaction_from_route_action(
    const zval* action TSRMLS_DC) {
  nr_php_zval_unwrap(action);

  if (nr_php_is_zval_valid_array(action)) {
    const zval* controller
        = nr_php_zend_hash_find(Z_ARRVAL_P(action), "controller");

    if (NULL == controller) {
      nrl_verbosedebug(NRL_FRAMEWORK,
                       "%s: no controller element in the action array",
                       __func__);
    } else if (!nr_php_is_zval_valid_string(controller)) {
      nrl_debug(NRL_FRAMEWORK,
                "%s: controller element in the action array is malformed",
                __func__);
    } else {
      nrl_debug(NRL_FRAMEWORK,
                "%s: using Route::getAction() for transaction naming",
                __func__);
      nr_laravel_name_transaction_from_zval(controller TSRMLS_CC);

      return NR_SUCCESS;
    }
  } else {
    nrl_debug(NRL_FRAMEWORK,
              "%s: unexpected type %d returned from Route::getAction()",
              __func__, Z_TYPE_P(action));
  }

  return NR_FAILURE;
}

/*
 * Convenience function: given a Route object and a method name, if that method
 * exists and returns a string, use that to name the transaction.
 */
static nr_status_t nr_laravel_name_transaction_from_route_method(
    zval* route,
    const char* method TSRMLS_DC) {
  if (nr_php_object_has_method(route, method TSRMLS_CC)) {
    zval* route_path_zv = NULL;

    route_path_zv = nr_php_call(route, method);
    if (nr_php_is_zval_valid_string(route_path_zv)) {
      nrl_debug(NRL_FRAMEWORK, "%s: using Route::%s() for transaction naming",
                __func__, method);
      nr_laravel_name_transaction_from_zval(route_path_zv TSRMLS_CC);

      nr_php_zval_free(&route_path_zv);
      return NR_SUCCESS;
    }
    nrl_verbosedebug(
        NRL_FRAMEWORK,
        "%s: Route::%s() returned an unexpected value/type, skipping. ",
        __func__, method);
    nr_php_zval_free(&route_path_zv);
  }

  return NR_FAILURE;
}

static void nr_laravel_name_transaction(zval* router, zval* request TSRMLS_DC) {
  zval* route = NULL;

  /*
   * We intentionally don't check if the router or request implement the
   * relevant interfaces. Laravel mostly doesn't type hint
   * its internal method calls, which means that it's possible to replace these
   * services with something that exposes the same methods without implementing
   * the interfaces. As a result, we just check if they're an object and rely
   * on whether specific methods exist below.
   */
  if (!nr_php_is_zval_valid_object(router)) {
    nrl_debug(NRL_FRAMEWORK, "%s: router is not an object", __func__);
    return;
  }

  if (!nr_php_is_zval_valid_object(request)) {
    nrl_debug(NRL_FRAMEWORK, "%s: request is not an object", __func__);
    return;
  }

  /*
   * Most of the better names that are available are accessed through the Route
   * object, so let's grab that. Earlier versions of this code called
   * Router::currentRouteName() and Router::currentRouteAction(), which are
   * convenience methods that are less likely to be reimplemented in an
   * alternative implementation of the router than the current() methods
   * they depend upon.
   */
  if (nr_php_object_has_method(router, "current" TSRMLS_CC)) {
    route = nr_php_call(router, "current");
  } else {
    nrl_debug(NRL_FRAMEWORK, "%s: router does not provide a current() method",
              __func__);
  }

  if (nr_php_is_zval_valid_object(route)) {
    /*
     * If the Route object has a getName() method (added in Laravel 4.1.0),
     * then we'll prefer that over everything else.
     */
    if (nr_php_object_has_method(route, "getName" TSRMLS_CC)) {
      zval* route_name_zv = NULL;

      route_name_zv = nr_php_call(route, "getName");
      if (nr_php_is_zval_valid_string(route_name_zv)) {
        const char generated_prefix[] = "generated::";
        nr_string_len_t generated_prefix_len = sizeof(generated_prefix) - 1;

        if (nr_strncmp(generated_prefix, Z_STRVAL_P(route_name_zv),
                       generated_prefix_len)
            != 0) {
          char* route_name = nr_strndup(Z_STRVAL_P(route_name_zv),
                                        Z_STRLEN_P(route_name_zv));

          nrl_debug(NRL_FRAMEWORK,
                    "%s: using Route::getName() for transaction naming",
                    __func__);
          nr_txn_set_path("Laravel", NRPRG(txn), route_name,
                          NR_PATH_TYPE_ACTION, NR_OK_TO_OVERWRITE);

          nr_php_zval_free(&route_name_zv);
          nr_free(route_name);
          goto leave;
        } else {
          nrl_verbosedebug(NRL_FRAMEWORK,
                           "%s: Route::getName() returned a randomly generated "
                           "route name, skipping. ",
                           __func__);
          nr_php_zval_free(&route_name_zv);
        }
      } else {
        nrl_verbosedebug(NRL_FRAMEWORK,
                         "%s: Route::getName() returned an unexpected "
                         "value/type, skipping. ",
                         __func__);
        nr_php_zval_free(&route_name_zv);
      }
    }

    /*
     * The next option is to get the action from Route::getAction().
     */
    if (nr_php_object_has_method(route, "getAction" TSRMLS_CC)) {
      zval* route_action = NULL;

      route_action = nr_php_call(route, "getAction");
      if (route_action) {
        nr_status_t named;

        named = nr_laravel_name_transaction_from_route_action(
            route_action TSRMLS_CC);
        nr_php_zval_free(&route_action);

        if (NR_SUCCESS == named) {
          goto leave;
        }
      }
      nrl_verbosedebug(NRL_FRAMEWORK,
                       "%s: Route::getAction() returned an unexpected "
                       "value/type, skipping. ",
                       __func__);
    }

    /*
     * The next route-related option is to grab the route pattern from
     * Route::uri()
     */
    if (NR_SUCCESS
        == nr_laravel_name_transaction_from_route_method(route,
                                                         "uri" TSRMLS_CC)) {
      goto leave;
    }
  } else if (route) {
    nrl_verbosedebug(NRL_FRAMEWORK, "%s: Route is an unexpected type: %d",
                     __func__, Z_TYPE_P(route));
  } else {
    nrl_verbosedebug(NRL_FRAMEWORK, "%s: Route is null", __func__);
  }

  /*
   * We were unable to get the route. The final fallback is
   * to use "$METHOD/index.php". This is used instead of getting the URL from
   * the request object in order to reduce the chance of creating an MGI.
   */
  if (NR_SUCCESS
      == nr_laravel_should_assign_generic_path(NRPRG(txn), request TSRMLS_CC)) {
    zval* method_zv = NULL;

    method_zv = nr_php_call(request, "getMethod");
    if (nr_php_is_zval_valid_string(method_zv)) {
      char* name
          = nr_formatf("%.*s/index.php", NRSAFELEN(Z_STRLEN_P(method_zv)),
                       Z_STRVAL_P(method_zv));

      nrl_debug(NRL_FRAMEWORK,
                "%s: using Request::getMethod() fallback for transaction "
                "naming due to invalid Route object",
                __func__);
      nr_txn_set_path("Laravel", NRPRG(txn), name, NR_PATH_TYPE_ACTION,
                      NR_OK_TO_OVERWRITE);

      nr_php_zval_free(&method_zv);
      nr_free(name);
      goto leave;
    }

    nr_php_zval_free(&method_zv);
  }

  /*
   * Log the failure.
   */
  nrl_info(NRL_FRAMEWORK,
           "%s: unable to name Laravel transaction based on routing or request "
           "information",
           __func__);

leave:
  nr_php_zval_free(&route);
}

/*
 * We hook the application's exception handler to name transactions
 * when unhandled exceptions occur during request processing. Such
 * exceptions are caught by the framework's
 * Illuminate\Foundation\Http\Kernel::handle() method. In turn, a catch
 * block within handle() passes the exception to the exception handler's
 * render() method.
 *
 * See: http://laravel.com/docs/5.0/errors#handling-errors
 *
 */
NR_PHP_WRAPPER(nr_laravel_exception_render) {
  const char* class_name = NULL;
  const char* ignored = NULL;

  char* name = NULL;

  NR_UNUSED_SPECIALFN;
  (void)wraprec;

  /*
   * When the exception handler renders the response, name the transaction
   * after the exception handler using the same format used for controller
   * actions. e.g. Controller@action.
   */
  class_name = get_active_class_name(&ignored TSRMLS_CC);
  name = nr_formatf("%s@%s", class_name, get_active_function_name(TSRMLS_C));
  nr_txn_set_path("Laravel", NRPRG(txn), name, NR_PATH_TYPE_ACTION,
                  NR_OK_TO_OVERWRITE);
  nr_free(name);

  NR_PHP_WRAPPER_CALL;
}
NR_PHP_WRAPPER_END

/*
 * We hook the application's exception handler to report traced errors
 * for unhandled exceptions during request processing. Such exceptions
 * are caught by the framework's Illuminate\Foundation\Http\Kernel::handle()
 * method. In turn, a catch block within handle() passes the exception to
 * the exception handler's report() method.
 *
 * See: http://laravel.com/docs/5.0/errors#handling-errors
 */
NR_PHP_WRAPPER(nr_laravel_exception_report) {
  zval* exception = NULL;
  int priority;
  zval* this_var = NULL;

  NR_UNUSED_SPECIALFN;
  (void)wraprec;

  /*
   * PHP treats uncaught exceptions as E_ERROR, so we shall too.
   */
  priority = nr_php_error_get_priority(E_ERROR);
  if (NR_SUCCESS != nr_txn_record_error_worthy(NRPRG(txn), priority)) {
    nrl_verbosedebug(NRL_FRAMEWORK, "%s: not error worthy", __func__);
    NR_PHP_WRAPPER_LEAVE;
  }

  exception = nr_php_arg_get(1, NR_EXECUTE_ORIG_ARGS TSRMLS_CC);
  if (NULL == exception) {
    nrl_verbosedebug(NRL_FRAMEWORK, "%s: $e is NULL", __func__);
    goto leave;
  }

  this_var = nr_php_scope_get(NR_EXECUTE_ORIG_ARGS TSRMLS_CC);

  /*
   * Laravel's default exception handler is an instance of
   * Illuminate\Foundation\Exceptions\Handler, which includes a shouldReport()
   * method that returns false if the exception should be ignored.
   * Unfortunately, this isn't on the contract that Laravel exception handlers
   * are required to implement, but we'll see if the method exists, and if so,
   * we'll use that to determine whether we should record the exception.
   *
   * If the user has completely replaced the handler and hasn't implemented
   * this method, then we'll always report. Oversharing is likely better than
   * undersharing.
   */
  if (nr_php_object_has_method(this_var, "shouldReport" TSRMLS_CC)) {
    zval* retval;

    retval = nr_php_call(this_var, "shouldReport", exception);

    if (nr_php_is_zval_true(retval)) {
      nr_status_t st;

      st = nr_php_error_record_exception(
          NRPRG(txn), exception, priority, true /* add to segment */,
          NULL /* use default prefix */,
          &NRPRG_SHARED(exception_filters) TSRMLS_CC);

      if (NR_FAILURE == st) {
        nrl_verbosedebug(NRL_FRAMEWORK, "%s: unable to record exception",
                         __func__);
      }
    } else {
      nrl_verbosedebug(
          NRL_FRAMEWORK,
          "%s: ignoring exception due to shouldReport returning false",
          __func__);
    }

    nr_php_zval_free(&retval);

  leave:
    NR_PHP_WRAPPER_CALL;
    nr_php_scope_release(&this_var);
    nr_php_arg_release(&exception);
  }
}
NR_PHP_WRAPPER_END

/*
 * Purpose : Wrap implementations of the Middleware interface, and update
 *           the transaction name. This ensures the transaction is named if
 *           the middleware short-circuits request processing by returning
 *           a response instead of invoking its successor.
 *
 * txn naming scheme:
 * In this case, `nr_txn_set_path` is called before `NR_PHP_WRAPPER_CALL` with
 * `NR_OK_TO_OVERWRITE` and as this corresponds to calling the wrapped function
 * in func_begin it needs to be explicitly set as a before_callback to ensure
 * OAPI compatibility. This entails that the last wrapped call gets to name the
 * txn (as detailed in the purpose above).
 */
NR_PHP_WRAPPER(nr_laravel_middleware_handle) {
  NR_UNUSED_SPECIALFN;

  if (wraprec->classname) {
    char* name = NULL;

    name = nr_formatf("%s::%s", wraprec->classname, wraprec->funcname);
    nr_txn_set_path("Laravel", NRPRG(txn), name, NR_PATH_TYPE_ACTION,
                    NR_OK_TO_OVERWRITE);
    nr_free(name);
  } else {
    nr_txn_set_path("Laravel", NRPRG(txn), wraprec->funcname,
                    NR_PATH_TYPE_ACTION, NR_OK_TO_OVERWRITE);
  }

  NR_PHP_WRAPPER_CALL;
}
NR_PHP_WRAPPER_END

/*
 * Purpose : Resolve a key from the Application container, catching any
 *           exception the container throws, except exit().
 *
 * Params  : 1. The Application instance.
 *           2. The key to resolve.
 *           3. Set to true if resolving the key threw an exception other than
 *              exit(). Left alone if it exited.
 *
 * Returns : The resolved value, which the caller must free with
 *           nr_php_zval_free(), or NULL if resolving it threw or exited, or
 *           offsetGet() couldn't be called.
 *
 * Note    : Resolving a key can throw, for example when a binding's
 *           dependency cannot reach its backend. nr_laravel_kernel_handle()
 *           resolves the exception handler before Kernel::handle() runs,
 *           outside Laravel's own exception handling, so the exception must
 *           not be left pending.
 *
 *           exit() is the exception: a binding that exits (a dd() in a
 *           constructor while debugging) must still end the request, as it
 *           would without the agent, so it is left pending, and *threw isn't
 *           set: an exit isn't a failure to retry. The caller must not run
 *           any more PHP code while it is pending. To run PHP code, the
 *           caller must cancel the exit, as nr_laravel_kernel_handle() does:
 *           clear it with zend_clear_exception(), and restore
 *           EG(exit_status) to its value from before the lookup, since
 *           exit(N) sets it before it throws.
 */
static zval* nr_laravel_resolve(zval* app, const char* key, bool* threw) {
  zval* retval = NULL;
  zval exception;
  zval* message = NULL;
  bool has_message = false;
  zend_object* prior_exception = EG(exception);

  retval = nr_php_call_offsetGet(app, key);

  if ((NULL == EG(exception)) || (EG(exception) == prior_exception)) {
    return retval;
  }

  nr_php_zval_free(&retval);

  if (nr_php_is_exit_exception(EG(exception))) {
    nrl_debug(NRL_FRAMEWORK, "%s: resolving %s exited", __func__, key);
    return NULL;
  }

  *threw = true;

  ZVAL_OBJ(&exception, EG(exception));
  Z_ADDREF(exception);
  zend_clear_exception();

  message = nr_php_get_zval_base_exception_property(&exception, "message");
  has_message = nr_php_is_zval_valid_string(message);
  nrl_debug(NRL_FRAMEWORK, "%s: resolving %s threw %.*s: %.*s", __func__, key,
            NRSAFELEN(nr_php_class_entry_name_length(Z_OBJCE(exception))),
            nr_php_class_entry_name(Z_OBJCE(exception)),
            has_message ? NRSAFELEN(Z_STRLEN_P(message)) : 0,
            has_message ? Z_STRVAL_P(message) : "");

  zval_ptr_dtor(&exception);
  return NULL;
}

/*
 * Params  : 1. The Application instance.
 *           2. The HTTP kernel, or NULL to resolve it from the Application.
 *
 * Returns : false if resolving the HTTP kernel threw an exception other than
 *           exit(), true otherwise.
 */
static bool nr_laravel_wrap_middleware(zval* app, zval* http_kernel) {
  zval* kernel = NULL;
  zval* resolved = NULL;
  zval* middleware = NULL;
  zval* classname = NULL;
  bool threw = false;

  if (NULL == http_kernel) {
    resolved = nr_laravel_resolve(app, "Illuminate\\Contracts\\Http\\Kernel",
                                  &threw);
    kernel = resolved;
  } else {
    kernel = http_kernel;
  }
  if (0 == nr_php_is_zval_valid_object(kernel)) {
    if (!threw && !nr_php_is_exit_exception(EG(exception))) {
      nrl_debug(NRL_FRAMEWORK, "%s: cannot get HTTP kernel", __func__);
    }
    goto leave;
  }

  /*
   * Wrap each global middleware so the transaction will be named
   * after the last middleware to execute in the event one of them
   * terminates request processing.
   */
  middleware = nr_php_get_zval_object_property(kernel, "middleware" TSRMLS_CC);
  if (0 == nr_php_is_zval_valid_array(middleware)) {
    if (NULL == middleware) {
      nrl_verbosedebug(NRL_FRAMEWORK, "%s: cannot get HTTP middleware",
                       __func__);
      goto leave;
    }

    if (nr_php_is_zval_valid_object(middleware)) {
      nrl_verbosedebug(
          NRL_FRAMEWORK, "%s: HTTP middleware is an unexpected object: %*s.",
          __func__,
          NRSAFELEN(nr_php_class_entry_name_length(Z_OBJCE_P(middleware))),
          nr_php_class_entry_name(Z_OBJCE_P(middleware)));
    } else {
      nrl_verbosedebug(NRL_FRAMEWORK,
                       "%s: HTTP middleware is an unexpected type: %d",
                       __func__, Z_TYPE_P(middleware));
    }

    goto leave;
  }

  ZEND_HASH_FOREACH_VAL(Z_ARRVAL_P(middleware), classname) {
    if (nr_php_is_zval_valid_string(classname)) {
      char* name = NULL;

      name = nr_formatf("%.*s::handle", (int)Z_STRLEN_P(classname),
                        Z_STRVAL_P(classname));
#if ZEND_MODULE_API_NO >= ZEND_8_0_X_API_NO \
    && !defined OVERWRITE_ZEND_EXECUTE_DATA
      nr_php_wrap_user_function_before_after_clean(
          name, nr_strlen(name), nr_laravel_middleware_handle, NULL, NULL);
#else
      nr_php_wrap_user_function(name, nr_strlen(name),
                                nr_laravel_middleware_handle TSRMLS_CC);
#endif
      nr_free(name);
    }
  }
  ZEND_HASH_FOREACH_END();

leave:
  nr_php_zval_free(&resolved);
  return !threw;
}

/*
 * Purpose : Convenience function to handle adding a callback to a method,
 *           given a class entry and a method name. This will check the
 *           fn_flags to see if the zend_function has previously been
 *           instrumented, thereby circumventing the need to walk over the
 *           linked list of wraprecs if so.
 *
 * Params  : 1. The class entry.
 *           2. The method name.
 *           3. The length of the method name.
 *           4. The post callback.
 *
 * Note: In this case, all functions utilized this execute before calling
 * `NR_PHP_WRAPPER_CALL` and as this corresponds to calling the wrapped function
 * in func_begin it needs to be explicitly set as a before_callback to ensure
 * OAPI compatibility.
 */
static void nr_laravel_add_callback_method(const zend_class_entry* ce,
                                           const char* method,
                                           size_t method_len,
                                           nrspecialfn_t callback TSRMLS_DC) {
  zend_function* function = NULL;

  if (NULL == ce) {
    nrl_verbosedebug(NRL_FRAMEWORK, "%s: class entry is NULL", __func__);
    return;
  }

  function = nr_php_find_class_method(ce, method);
  if (NULL == function) {
    nrl_verbosedebug(NRL_FRAMEWORK, "cannot get function entry for %.*s::%.*s",
                     NRSAFELEN(nr_php_class_entry_name_length(ce)),
                     NRSAFESTR(nr_php_class_entry_name(ce)),
                     NRSAFELEN(method_len), NRSAFESTR(method));
    return;
  }

#if ZEND_MODULE_API_NO >= ZEND_8_0_X_API_NO \
    && !defined OVERWRITE_ZEND_EXECUTE_DATA
  nr_php_wrap_callable_before_after_clean(function, callback, NULL, NULL);
#else
  nr_php_wrap_callable(function, callback);
#endif
}

/*
 * Wrap the global middleware and the exception handler, which requires a
 * booted Application instance.
 *
 * Params  : 1. The Application instance.
 *           2. The HTTP kernel, or NULL to resolve it from the Application.
 *
 * Sets laravel_app_instrumented before wrapping anything, and
 * nr_laravel_kernel_handle() skips the application while it is set. The flag
 * is cleared again only if a container lookup threw an exception other than
 * exit() (below). So any other wrap that fails, and a lookup that exits, isn't
 * retried by the Kernel::handle() fallback until the flag is reset at the end
 * of the request, which in worker mode means the end of the worker run.
 * nr_laravel_application_boot() doesn't check the flag, so a later
 * Application::boot() in the same request still runs this again.
 */
static void nr_laravel_instrument_application(zval* app, zval* http_kernel) {
  zval* exception_handler = NULL;
  bool kernel_threw = false;
  bool handler_threw = false;

  /*
   * The flag lasts for the request, or for the worker run. On PHP < 7.4 the
   * reset at each transaction start only clears is_wrapped, and the op_array
   * keeps pointing at the transient render and report wraprecs, so they still
   * fire in later transactions.
   */
  NRPRG_SHARED(laravel_app_instrumented) = true;

  kernel_threw = !nr_laravel_wrap_middleware(app, http_kernel);

  /*
   * Laravel has a known interface applications can implement to supplement or
   * replace the default error handling. This is convenient because it allows us
   * to sensibly name transactions when an exception is thrown during routing
   * and also to record the error.
   *
   * If resolving the kernel exited, the exit is still pending, so no more PHP
   * code may run here.
   */
  if (!NRINI(ignore_framework_error_exception_handler)
      && !nr_php_is_exit_exception(EG(exception))) {
    exception_handler = nr_laravel_resolve(
        app, "Illuminate\\Contracts\\Debug\\ExceptionHandler", &handler_threw);
    if (nr_php_is_zval_valid_object(exception_handler)) {
      nr_laravel_add_callback_method(Z_OBJCE_P(exception_handler),
                                     NR_PSTR("render"),
                                     nr_laravel_exception_render);

      nr_laravel_add_callback_method(Z_OBJCE_P(exception_handler),
                                     NR_PSTR("report"),
                                     nr_laravel_exception_report);
    } else if (!handler_threw && !nr_php_is_exit_exception(EG(exception))) {
      nrl_debug(NRL_FRAMEWORK, "%s: cannot get exception handler", __func__);
    }
  }

  nr_php_zval_free(&exception_handler);

  /*
   * A lookup that threw may succeed later, e.g. once a backend outage is
   * over, so let the next recorded request retry. A lookup that exited isn't
   * retried: after Application::boot() the exit ends the request, and in
   * nr_laravel_kernel_handle() it is cancelled, so a retry would run the
   * exiting binding, and print its output, on every request. In a
   * long-running worker the flag otherwise stays set for the rest of the
   * worker's run.
   */
  if (kernel_threw || handler_threw) {
    NRPRG_SHARED(laravel_app_instrumented) = false;
  }
}

NR_PHP_WRAPPER(nr_laravel_application_boot) {
  zval* this_var = NULL;

  NR_UNUSED_SPECIALFN;
  (void)wraprec;

  this_var = nr_php_scope_get(NR_EXECUTE_ORIG_ARGS);
  if (0 == nr_php_is_zval_valid_object(this_var)) {
    nrl_verbosedebug(NRL_FRAMEWORK, "%s: Application object is invalid",
                     __func__);
    NR_PHP_WRAPPER_CALL;
    goto end;
  }

  NR_PHP_WRAPPER_CALL;

  nr_laravel_instrument_application(this_var, NULL);

end:
  nr_php_scope_release(&this_var);
}
NR_PHP_WRAPPER_END

/*
 * Fallback for an application already booted before this request (long-running
 * workers that boot while no transaction is recording). Regular requests aren't
 * booted yet here; nr_laravel_application_boot() wraps them.
 *
 * Order of events on a regular request: this before-callback runs before
 * handle() boots anything, finds $booted still unset and leaves the flag
 * alone. handle() then boots the application, which runs
 * nr_laravel_application_boot() and sets the flag.
 */
NR_PHP_WRAPPER(nr_laravel_kernel_handle) {
  zval* this_var = NULL;
  zval* app = NULL;
  zval* booted = NULL;

  NR_UNUSED_SPECIALFN;
  (void)wraprec;

  NR_PHP_WRAPPER_REQUIRE_FRAMEWORK(NR_FW_LARAVEL);

  if (NRPRG_SHARED(laravel_app_instrumented)) {
    NR_PHP_WRAPPER_LEAVE;
  }

  /*
   * Read Application::$booted (a protected property in every Laravel with
   * Http\Kernel, i.e. 5.0+) rather than call isBooted(), to avoid a call into
   * PHP code on every request. On a regular request $booted is still false
   * here, because handle() hasn't booted the application yet.
   */
  this_var = nr_php_scope_get(NR_EXECUTE_ORIG_ARGS);
  if (!nr_php_is_zval_valid_object(this_var)) {
    nrl_verbosedebug(NRL_FRAMEWORK, "%s: Kernel object is invalid", __func__);
    goto end;
  }

  /*
   * Kernel::$app can hold anything a subclass assigns. Check that it is an
   * object before Z_OBJCE_P() below dereferences it as one, and before
   * nr_php_get_zval_object_property(), which would read a "booted" key from
   * an array.
   */
  app = nr_php_get_zval_object_property(this_var, "app");
  if (!nr_php_is_zval_valid_object(app)) {
    nrl_verbosedebug(NRL_FRAMEWORK, "%s: Kernel::$app is not an object",
                     __func__);
    goto end;
  }

  /*
   * Reading a property the class doesn't declare calls its __get(), which is
   * the call into PHP code this avoids, and which can throw: Laravel's
   * Container::__get() throws for an unbound key.
   */
  if (NULL
      == zend_hash_str_find_ptr(&Z_OBJCE_P(app)->properties_info,
                                NR_PSTR("booted"))) {
    nrl_verbosedebug(NRL_FRAMEWORK, "%s: %.*s does not declare $booted",
                     __func__,
                     NRSAFELEN(nr_php_class_entry_name_length(Z_OBJCE_P(app))),
                     nr_php_class_entry_name(Z_OBJCE_P(app)));
    goto end;
  }

  booted = nr_php_get_zval_object_property(app, "booted");
  if (nr_php_is_zval_true(booted)) {
    /*
     * app points into the kernel's property table. Hold a reference of our
     * own, as the exception handler's lookup runs PHP code that could
     * reassign Kernel::$app.
     */
    zval* app_ref = nr_php_zval_alloc();
    /*
     * exit() sets the exit status before it throws, and cancelling the exit
     * leaves it set. Restored below with the cancel.
     */
    int exit_status = EG(exit_status);

    ZVAL_COPY(app_ref, app);
    nrl_verbosedebug(NRL_FRAMEWORK, "%s: wrapping booted application",
                     __func__);
    /*
     * Wrap the middleware of the kernel serving this request, rather than
     * resolve the kernel from the container: that lookup could run user code,
     * throw or exit, and could return a different kernel.
     */
    nr_laravel_instrument_application(app_ref, this_var);
    nr_php_zval_free(&app_ref);

    /*
     * The original handle() runs after this callback, and with an exit()
     * pending it never returned in testing (the process busy-looped). Unlike
     * after Application::boot(), where the exit ends the request, here it has
     * to be cancelled, and handle() serves the request. The flag stays set,
     * so later requests don't run the exiting lookup again.
     *
     * The exit's status goes with it. A dd() exits with 1, and FrankenPHP
     * reads the status when the worker script ends: left set, it would count
     * the worker's next clean stop as a crash. Under the CLI SAPI it would
     * be the process's exit code.
     */
    if (nr_php_is_exit_exception(EG(exception))) {
      nrl_debug(NRL_FRAMEWORK, "%s: cancelling exit() from a container lookup",
                __func__);
      zend_clear_exception();
      EG(exit_status) = exit_status;
    }
  }

end:
  nr_php_scope_release(&this_var);

  NR_PHP_WRAPPER_CALL;
}
NR_PHP_WRAPPER_END

/*
 * This is a generic callback for any post hook on an Illuminate\Routing\Router
 * method where the method receives a request object as its first parameter.
 *
 * txn naming scheme:
 * In this case, `nr_txn_set_path` is called after `NR_PHP_WRAPPER_CALL` with
 * `NR_OK_TO_OVERWRITE` and as this corresponds to the OAPI default of calling
 * the wrapped function callback in func_end, there are no changes required to
 * ensure OAPI compatibility. This entails that the last call to this function
 * to finish gets to name the txn.
 */
NR_PHP_WRAPPER(nr_laravel_router_method_with_request) {
  zval* request = NULL;
  zval* router_object = NULL;
  zval* router_app_key = NULL;

  (void)wraprec;

  NR_PHP_WRAPPER_REQUIRE_FRAMEWORK(NR_FW_LARAVEL);

  /*
   * Laravel 5.5 turned prepareResponse into a static method.  So, if we're
   * here, and the current function is a static function, we'll use Laravel's
   * userland `app` function to grab an instance of the main router object
   * instead
   */
  zend_function* func = NULL;
  func = nr_php_execute_function(NR_EXECUTE_ORIG_ARGS TSRMLS_CC);
  if (nr_php_function_is_static_method(func)) {
    router_app_key = nr_php_zval_alloc();
    nr_php_zval_str(router_app_key, "router");
    router_object = nr_php_call(NULL, "app", router_app_key);
  } else {
    router_object = nr_php_scope_get(NR_EXECUTE_ORIG_ARGS TSRMLS_CC);
  }

  request = nr_php_arg_get(1, NR_EXECUTE_ORIG_ARGS TSRMLS_CC);

  NR_PHP_WRAPPER_CALL;

  nr_laravel_name_transaction(router_object, request TSRMLS_CC);

  nr_php_arg_release(&request);
  nr_php_zval_free(&router_object);
  nr_php_zval_free(&router_app_key);
}
NR_PHP_WRAPPER_END

/*
 * Illuminate\Foundation\Application::__construct() is the earliest chance
 * to detect the Laravel version. Report the laravel/framework package and its
 * version, and wrap Application::boot(), which wraps the middleware and the
 * exception handler. The version number is only available via the
 * Application::VERSION constant, which we cannot access until after the class
 * has been parsed.
 */
NR_PHP_WRAPPER(nr_laravel_application_construct) {
  zval* this_var = nr_php_scope_get(NR_EXECUTE_ORIG_ARGS TSRMLS_CC);
  ;
  char* version = NULL;

  NR_UNUSED_SPECIALFN;
  (void)wraprec;

  version = nr_php_get_object_constant(this_var, "VERSION");
  if (NRINI(vulnerability_management_package_detection_enabled)) {
    // Add php package to transaction
    nr_txn_add_php_package(NRPRG(txn), PHP_PACKAGE_NAME, version);
  }

  nr_txn_suggest_package_supportability_metric(NRPRG(txn), PHP_PACKAGE_NAME,
                                               version);
  nr_free(version);

  nr_php_wrap_user_function(
      NR_PSTR("Illuminate\\Foundation\\Application::boot"),
      nr_laravel_application_boot TSRMLS_CC);

  NR_PHP_WRAPPER_CALL;

  nr_php_scope_release(&this_var);
}
NR_PHP_WRAPPER_END

/*
 * * txn naming scheme:
 * In this case, `nr_txn_set_path` is called before `NR_PHP_WRAPPER_CALL` with
 * `NR_OK_TO_OVERWRITE` and as this corresponds to calling the wrapped function
 * in func_begin it needs to be explicitly set as a before_callback to ensure
 * OAPI compatibility.
 * This entails that the last wrapped call gets to name the txn.
 */
NR_PHP_WRAPPER(nr_laravel_console_application_dorun) {
  zval* command = NULL;
  zval* input = NULL;

  NR_UNUSED_SPECIALFN;
  (void)wraprec;

  NR_PHP_WRAPPER_REQUIRE_FRAMEWORK(NR_FW_LARAVEL);

  /*
   * The first parameter to this method should be an instance of an
   * InputInterface, which defines a method called getFirstArgument which will
   * return the command name, or an empty string if no command name was given.
   * We can then use that with an appropriate prefix to name the transaction.
   */
  input = nr_php_arg_get(1, NR_EXECUTE_ORIG_ARGS TSRMLS_CC);
  if (!nr_php_object_instanceof_class(
          input,
          "Symfony\\Component\\Console\\Input\\InputInterface" TSRMLS_CC)) {
    goto leave;
  }

  command = nr_php_call(input, "getFirstArgument");
  if (nr_php_is_zval_non_empty_string(command)) {
    char* name = nr_formatf("Artisan/%.*s", NRSAFELEN(Z_STRLEN_P(command)),
                            Z_STRVAL_P(command));

    nr_txn_set_path("Laravel", NRPRG(txn), name, NR_PATH_TYPE_ACTION,
                    NR_OK_TO_OVERWRITE);

    nr_free(name);
  } else {
    /*
     * Not having any arguments will result in the same behaviour as
     * "artisan list", so we'll name the transaction accordingly.
     */
    nr_txn_set_path("Laravel", NRPRG(txn), "Artisan/list", NR_PATH_TYPE_ACTION,
                    NR_OK_TO_OVERWRITE);
  }

leave:
  NR_PHP_WRAPPER_CALL;
  nr_php_arg_release(&input);
  nr_php_zval_free(&command);
}
NR_PHP_WRAPPER_END

/*
 * txn naming scheme:
 * In this case, `nr_txn_set_path` is called after `NR_PHP_WRAPPER_CALL` with
 * `NR_OK_TO_OVERWRITE` and as this corresponds the OAPI default of calling the
 * wrapped function callback in func_end, there are no changes required to
 * ensure OAPI compatibility. This entails that the first call to this function
 * gets to name the txn.
 */
NR_PHP_WRAPPER(nr_laravel_routes_get_route_for_methods) {
  zval* arg_request = NULL;
  zval* http_method = NULL;
  zval* new_name = NULL;
  zval* route_name = NULL;
  zval** route = NULL;

  NR_UNUSED_SPECIALFN;
  (void)wraprec;

  /*
   * Start by calling the original method, and if it doesn't return a
   * route then we don't need to do any extra work.
   */
  route = NR_GET_RETURN_VALUE_PTR;
  NR_PHP_WRAPPER_CALL;

  /* If the method did not return a route, then end gracefully. */
  if (NULL == route || !nr_php_is_zval_valid_object(*route)) {
    goto end;
  }

  /* Grab the first argument, which should be a request. */
  arg_request = nr_php_arg_get(1, NR_EXECUTE_ORIG_ARGS TSRMLS_CC);
  if (!nr_php_is_zval_valid_object(arg_request)) {
    goto end;
  }

  /*
   * Call the ->method() method on the request and marshall the
   * string to something we can compare.
   */
  http_method = nr_php_call(arg_request, "method");
  if (NULL == http_method || !nr_php_is_zval_valid_string(http_method)) {
    goto end;
  }

  /* Now that we have a response from ->method, check if this is an HTTP OPTIONS
   * request and gracefully end if it isn't.
   */
  if (0
      != nr_strnicmp("OPTIONS", Z_STRVAL_P(http_method),
                     Z_STRLEN_P(http_method))) {
    goto end;
  }

  /*
   * If the route name is NOT a null php value, that means some future Laravel
   * version or user customizations has started naming these CORS HTTP OPTIONS
   * requests. This means there's no risk and we should respect their naming.
   */
  route_name = nr_php_call(*route, "getName");
  if (!nr_php_is_zval_null(route_name)) {
    goto end;
  }

  /* this is an CORS HTTP OPTIONS request
   * that will generate an MGI unless we do something to name the transaction.
   * To prevent the MGI, we name the route _CORS_OPTIONS, which will result in
   * a transaction with the same name.
   */
  new_name = nr_php_zval_alloc();
  nr_php_zval_str(new_name, "_CORS_OPTIONS");

  nr_php_call(*route, "name", new_name);

end:
  nr_php_arg_release(&arg_request);
  nr_php_zval_free(&http_method);
  nr_php_zval_free(&new_name);
  nr_php_zval_free(&route_name);
}
NR_PHP_WRAPPER_END

static nr_status_t nr_laravel_should_assign_generic_path(const nrtxn_t* txn,
                                                         zval* request
                                                             TSRMLS_DC) {
  /*
   * If the request object doesn't have a getMethod method then
   * exit gracefully.
   */
  if (!nr_php_object_has_method(request, "getMethod" TSRMLS_CC)) {
    nrl_verbosedebug(NRL_FRAMEWORK,
                     "%s: Request object has no getMethod method. Bailing.",
                     __func__);
    return NR_FAILURE;
  }

  /*
   * If the transaction has a path name that is "unknown", its always better
   * to replace it with the generic path.
   */
  if (nr_txn_is_current_path_named(txn, "unknown")) {
    return NR_SUCCESS;
  }

  /*
   * If the transaction has a name other than "unknown", but its path_type is
   * less than the NR_PATH_TYPE_ACTION set in `nr_laravel_enable` (i.e. the name
   * is coming from outside this library), then we should assign the
   * $METHOD/index.php name.
   */
  if (txn->status.path_type < NR_PATH_TYPE_ACTION) {
    return NR_SUCCESS;
  }

  nrl_verbosedebug(NRL_FRAMEWORK,
                   "%s: No condition met, so will not assign generic laravel "
                   "path. path=%s, path_type=%i",
                   __func__, txn->path, (int)txn->status.path_type);
  return NR_FAILURE;
}

/*
 * Ensure that the transaction is properly stopped when Laravel Horizon is being
 * used by wrapping the handle method of the HorizonCommand and
 * SupervisorCommand class.
 */
NR_PHP_WRAPPER(nr_laravel_horizon_end_txn) {
  NR_UNUSED_SPECIALFN;
  (void)wraprec;

  nr_php_txn_end(1, 0 TSRMLS_CC);

  nrl_verbosedebug(NRL_FRAMEWORK, "Ending Laravel Horizon Transaction");
}
NR_PHP_WRAPPER_END

/*
 * End transaction for idle laravel queue workers and then start
 * a new transaction.
 */
NR_PHP_WRAPPER(nr_laravel_queue_restart_transaction) {
  NR_UNUSED_SPECIALFN;
  (void)wraprec;

  nr_php_txn_end(1, 0 TSRMLS_CC);
  nr_php_txn_begin(NULL, NULL TSRMLS_CC);
}
NR_PHP_WRAPPER_END

/*
 * Set global flag that checks if Laravel Horizon is being used to true.
 */
NR_PHP_WRAPPER(nr_laravel_horizon_is_used) {
  NR_UNUSED_SPECIALFN;
  (void)wraprec;

  NR_PHP_PROCESS_GLOBALS(laravel_horizon_worker_used) = true;
}
NR_PHP_WRAPPER_END

void nr_laravel_enable(TSRMLS_D) {
  /*
   * We set the path to 'unknown' to prevent having to name routing errors.
   * This follows what is done in symfony2.
   */
  nr_txn_set_path("Laravel", NRPRG(txn), "unknown", NR_PATH_TYPE_ACTION,
                  NR_NOT_OK_TO_OVERWRITE);

  /*
   * Wait until the Application class has been loaded to detect the Laravel
   * version. The callback only reports the laravel/framework package and its
   * version, and wraps Application::boot(), which wraps the middleware and the
   * exception handler.
   */
  nr_php_wrap_user_function(
      NR_PSTR("Illuminate\\Foundation\\Application::__construct"),
      nr_laravel_application_construct TSRMLS_CC);

  /**
   * The getRouteForMethods method can end up generating a laravel route
   * for an OPTIONS request on a URL that has a handler for another HTTP
   * verb.  We need to detect this condition and generate a reasonable
   * name for these OPTIONS routes, as the default naming will often
   * end up creating an MGI.
   */
  nr_php_wrap_user_function(
      NR_PSTR("Illuminate\\Routing\\RouteCollection::getRouteForMethods"),
      nr_laravel_routes_get_route_for_methods TSRMLS_CC);

  /*
   * Name the transaction after the matched route. The callback doesn't depend
   * on the Application::__construct or Application::boot callbacks having run,
   * which is why it is installed here, on detection. It won't cover the
   * (currently unsupported) case where the router service has been replaced and
   * the normal Illuminate\Routing\Router methods aren't called.
   *
   * Other Laravel callbacks may also name the transaction. This isn't
   * considered to be an issue, as the last one will win, and that's almost
   * certain to be the correct one.
   */
  nr_php_wrap_user_function(
      NR_PSTR("Illuminate\\Routing\\Router::prepareResponse"),
      nr_laravel_router_method_with_request);

  /*
   * Wrap an application that was already booted before the request, which
   * nr_laravel_application_boot() can't see, and listen for Artisan commands
   * so we can name those appropriately.
   */
#if ZEND_MODULE_API_NO >= ZEND_8_0_X_API_NO \
    && !defined OVERWRITE_ZEND_EXECUTE_DATA
  nr_php_wrap_user_function_before_after_clean(
      NR_PSTR("Illuminate\\Foundation\\Http\\Kernel::handle"),
      nr_laravel_kernel_handle, NULL, NULL);
  nr_php_wrap_user_function_before_after_clean(
      NR_PSTR("Symfony\\Component\\Console\\Application::doRun"),
      nr_laravel_console_application_dorun, NULL, NULL);

  /*
   * The following functions have been added to ensure that the transaction
   * is properly stopped when Laravel Horizon is being used. This is
   * accomplished by wrapping the handle method of the HorizonCommand class and
   * the SupervisorCommand class.
   */
  nr_php_wrap_user_function_before_after_clean(
      NR_PSTR("Laravel\\Horizon\\Console\\HorizonCommand::handle"),
      nr_laravel_horizon_end_txn, NULL, NULL);
  nr_php_wrap_user_function_before_after_clean(
      NR_PSTR("Laravel\\Horizon\\Console\\SupervisorCommand::handle"),
      nr_laravel_horizon_end_txn, NULL, NULL);
  /*
   * Check if Laravel Horizon is being used.
   */
  nr_php_wrap_user_function_before_after_clean(
      NR_PSTR("Laravel\\Horizon\\Console\\WorkCommand::handle"),
      nr_laravel_horizon_is_used, NULL, NULL);
  /*
   * The following function has been added to ensure idle laravel queue workers
   * are properly handled by ending the current transaction and starting a new
   * one.
   */
  nr_php_wrap_user_function_before_after_clean(
      NR_PSTR("Illuminate\\Queue\\Worker::daemonShouldRun"),
      nr_laravel_queue_restart_transaction, NULL, NULL);
#else
  nr_php_wrap_user_function(
      NR_PSTR("Illuminate\\Foundation\\Http\\Kernel::handle"),
      nr_laravel_kernel_handle);
  nr_php_wrap_user_function(
      NR_PSTR("Symfony\\Component\\Console\\Application::doRun"),
      nr_laravel_console_application_dorun TSRMLS_CC);
#endif
  /*
   * Start Laravel queue instrumentation, provided it's not disabled.
   */
  if (0 == NR_PHP_PROCESS_GLOBALS(special_flags).disable_laravel_queue) {
    nr_laravel_queue_enable(TSRMLS_C);
  }
}
