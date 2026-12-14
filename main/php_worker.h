/*
   +----------------------------------------------------------------------+
   | Copyright © The PHP Group and Contributors.                          |
   +----------------------------------------------------------------------+
   | This source file is subject to the Modified BSD License that is      |
   | bundled with this package in the file LICENSE, and is available      |
   | through the World Wide Web at <https://www.php.net/license/>.        |
   |                                                                      |
   | SPDX-License-Identifier: BSD-3-Clause                                |
   +----------------------------------------------------------------------+
 */

#ifndef PHP_WORKER_H
#define PHP_WORKER_H

#include "php.h"
#include "php_request_context.h"

BEGIN_EXTERN_C()

/*
 * What a SAPI that runs a worker script and serves many requests with it needs
 * around each request, without knowing the engine's internals. Nothing here
 * depends on FastCGI, on how requests are switched (fibers, threads, an event
 * loop) or on a process manager. The SAPI keeps its protocol, its slots and its
 * scheduler; it calls these where it starts and ends a request. One request, in
 * the order a SAPI uses these:
 *
 *   php_worker_boot_done();                  before each request, the ones the SAPI
 *                                            answers itself too: records what the
 *                                            script set up, which the next
 *                                            php_worker_request_end() puts back
 *   php_worker_request_begin();              before the request's configuration is applied
 *   ... sapi_activate(), output, timeouts (the SAPI's own: it reads its protocol)
 *   php_worker_import_superglobals();        $_GET, $_POST, $_COOKIE, $_FILES, $_SERVER
 *   php_worker_request_ready();              only for a request the handler gets
 *   ... run the handler; an exception it leaves is php_worker_take_exception()
 *   php_worker_request_complete();           optional, earlier: shutdown functions and output
 *   php_worker_request_end(others_running);  shutdown functions, output, module resets, request data
 *   ... send the response, sapi_deactivate()
 *   php_worker_request_cleanup();            what the request changed in the engine is put back
 *
 *   php_worker_request_abort();              instead, when the script ends in the middle of a request
 *
 * With several requests in flight, php_request_context_suspend() and _resume()
 * (php_request_context.h) set one aside and bring it back between these.
 */

/* A request is about to start: what the worker script set up is recorded, and
 * the next php_worker_request_end() puts it back. Call it exactly once before
 * each request: php_worker_request_end() consumes the record. */
PHPAPI void php_worker_boot_done(void);
/* A record of php_worker_boot_done() is pending: a request that starts now must
 * not record another one. With requests side by side, one that ends while others
 * run leaves its record to the next. */
PHPAPI bool php_worker_has_baseline(void);

/* A request starts. Call before its configuration is applied (before
 * sapi_activate()): the directives it changes are recorded from here and the
 * shutdown functions the script registered while booting are set aside. */
PHPAPI void php_worker_request_begin(void);

/* $_GET, $_POST, $_COOKIE, $_FILES and $_SERVER are rebuilt from the request
 * in SG(request_info). $_ENV is left alone: applications fill it while booting. */
PHPAPI void php_worker_import_superglobals(void);

/* The request the handler gets has been read: modules start what the
 * configuration asks for on each request, such as session.auto_start. */
PHPAPI void php_worker_request_ready(void);

/* Drops the request data ($_GET, $_POST, $_COOKIE, $_FILES, $_REQUEST, $_SERVER, $_SESSION),
 * so the destructors of objects held by it run now (php_worker_request_end() does it
 * too). Repeats while a destructor puts new data into them, at most 8 passes.
 * Returns whether anything was released. */
PHPAPI bool php_worker_release_superglobals(void);

/* The first half of the end: the functions the request registered with
 * register_shutdown_function() run and the output buffers end, while the
 * request can still wait (a SAPI may do this early, to send the response from
 * the request's own stack). Safe to call twice. What they throw is only reported. */
PHPAPI void php_worker_request_complete(void);

/* Only the shutdown functions of php_worker_request_complete(): the response
 * status can still change after them. Safe to call twice. */
PHPAPI void php_worker_request_run_shutdown_functions(void);

/* The request was stopped: the functions it registered with
 * register_shutdown_function() are dropped without running. */
PHPAPI void php_worker_request_drop_shutdown_functions(void);

/* The request ends in the engine: php_worker_request_complete(), then the
 * modules put back what the request changed, and the request data ($_GET and
 * the like) is dropped so that the destructors of what it held run now.
 * others_running: other requests are set aside, so the state is recorded again
 * for the request that starts next and what they share is left alone. */
PHPAPI void php_worker_request_end(bool others_running);

/* After the response is sent: the directives the request changed, the memory
 * limit and error_get_last() are put back. */
PHPAPI void php_worker_request_cleanup(void);

/* The script ends in the middle of a request (a fatal error, a restart): what
 * the request registered is merged back so that the engine shutdown runs it,
 * and the directive record is dropped (the engine shutdown restores them). */
PHPAPI void php_worker_request_abort(void);

/* Deals with what a part of the request left in EG(exception): exit() ends
 * just that part, a user exception handler gets the exception first, and
 * anything else is returned (a reference the caller owns) to the caller. */
PHPAPI zend_object *php_worker_take_exception(void);
/* For shutdown functions, output handlers and destructors: the response is
 * over, so what they throw is only reported (as a warning). */
PHPAPI void php_worker_report_late_exception(void);
/* Running out of memory is reported at the next safe point and unwinds like
 * exit() does, but it is a fatal error: the script must not carry on. True when
 * one happened; see php_worker_clear_out_of_memory(). */
PHPAPI bool php_worker_ran_out_of_memory(void);
PHPAPI void php_worker_clear_out_of_memory(void);

/* The bookkeeping for "this child stops after max_requests": one request is
 * counted once, wherever it ends (it may be counted early, when its response
 * is sent). A SAPI keeps one per worker. */
typedef struct _php_worker_counter {
	int max_requests;   /* 0: no limit */
	int requests;       /* counted so far */
	bool counted;       /* the request in progress has been counted */
} php_worker_counter;

/* A new request starts: it is not counted yet. */
PHPAPI void php_worker_counter_begin(php_worker_counter *counter);
/* Counts the request in progress, once. True when that reaches the limit: the
 * SAPI stops serving after this request. */
PHPAPI bool php_worker_counter_count(php_worker_counter *counter);
/* The limit is reached. */
PHPAPI bool php_worker_counter_exhausted(const php_worker_counter *counter);

END_EXTERN_C()

#endif /* PHP_WORKER_H */
