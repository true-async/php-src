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

/*
 * Worker mode.
 *
 * A pool with "worker.script" set runs that script once per child process. The
 * script boots the application and then calls php_worker_handle_request() in a loop,
 * so the booted state stays in memory. A child still serves one request at a
 * time.
 *
 * The whole life of the worker script is one PHP request as far as the engine
 * is concerned. php_worker_handle_request() resets the per request part of the state
 * around every FastCGI request.
 *
 * Between requests the SAPI and the output layer are kept activated but
 * "unbound": header() and echo are harmless and nothing reaches a client.
 *
 * Serving several requests at once ("worker.concurrency" above 1) is not here
 * yet: the configuration refuses it.
 */

#include "fpm_config.h"

#include "php.h"
#include "php_main.h"
#include "php_variables.h"
#include "php_ini.h"
#include "SAPI.h"
#include "zend_exceptions.h"
#include "zend_smart_str.h"
#include "ext/standard/basic_functions.h"
#include "php_output.h"
#include "php_network.h"
#ifdef HAVE_PHP_SESSION
# include "ext/session/php_session.h"
#endif
#include <fcntl.h>
#include <time.h>
#include <errno.h>

#include "fastcgi.h"

#include "fpm.h"
#include "fpm_php.h"
#include "fpm_request.h"
#include "fpm_log.h"
#include "fpm_status.h"
#include "fpm_stdio.h"
#include "fpm_worker.h"
#include "zlog.h"

ZEND_EXT_TLS bool fpm_worker_idle = false;

/* The state of the worker script and of the request it serves. */
ZEND_TLS struct {
	fcgi_request *request;
	php_worker_counter counter;
	/* the child has to exit */
	bool stop;
	/* the worker script has to be restarted */
	bool restart;
	/* it is restarted to let opcache restart */
	bool opcache_restart;
	bool pending_at_boot;
	int requests_at_boot;
	/* the running script called php_worker_handle_request() */
	bool ready;
	bool in_request;
	/* fpm_worker_accept() is waiting for a request */
	bool accepting;
	/* php_worker_handle_request() returned false: the script has to end */
	bool stop_reported;
} fpm_worker;

/* The child has to exit. */
static void fpm_worker_stop(void)
{
	fpm_worker.stop = true;
}

static bool fpm_worker_requests_exhausted(void)
{
	return php_worker_counter_exhausted(&fpm_worker.counter);
}

/* Enters the state between two requests. */
static void fpm_worker_enter_idle(void)
{
	void *server_context = SG(server_context);

	fpm_worker_idle = true;

	php_output_activate();

	/* No client: keep sapi_activate() from reading a body or cookies. */
	SG(server_context) = NULL;
	SG(request_info).request_method = NULL;
	SG(request_info).query_string = NULL;
	SG(request_info).request_uri = NULL;
	SG(request_info).content_type = NULL;
	SG(request_info).content_length = 0;
	SG(request_info).cookie_data = NULL;
	/* a suspended request keeps its script, which is not looked up for nobody */
	SG(request_info).path_translated = NULL;
	/* what a request that is set aside owns is in its slot: sapi_deactivate() of
	 * the next one would free it, and the request again when it is back */
	SG(request_info).content_type_dup = NULL;
	SG(request_info).auth_user = NULL;
	SG(request_info).auth_password = NULL;
	SG(request_info).auth_digest = NULL;
	sapi_activate();
	SG(request_info).no_headers = 1;
	SG(server_context) = server_context;
}

/* Leaves it, dropping whatever was produced while unbound. */
static void fpm_worker_leave_idle(void)
{
	zend_try {
		php_output_end_all();
	} zend_end_try();
	php_output_deactivate();

	/* sapi_started is not set while unbound, so this does not touch the socket */
	SG(sapi_started) = 0;
	SG(request_info).no_headers = 1;
	sapi_deactivate();

	fpm_worker_idle = false;
}

/* Resets request scoped state, then reads the request into it. */
static void fpm_worker_bind(void)
{
	EG(exit_status) = 0;
	SG(sapi_headers).http_response_code = 200;

	fpm_main_init_request_info(fpm_worker.request);
	/* the script the web server asked for is not executed, so it may not exist */
	SG(sapi_headers).http_response_code = 200;

	fpm_request_info();

	zend_try {
		php_output_activate();

		PG(header_is_being_sent) = 0;
		PG(connection_status) = PHP_CONNECTION_NORMAL;

		/* this also applies the configuration of the request's host and directory */
		php_worker_request_begin();
		sapi_activate();

		if (PG(max_input_time) == -1) {
			zend_set_timeout(EG(timeout_seconds), 1);
		} else {
			zend_set_timeout(PG(max_input_time), 1);
		}

		if (PG(expose_php)) {
			sapi_add_header(SAPI_PHP_VERSION_HEADER, sizeof(SAPI_PHP_VERSION_HEADER) - 1, 1);
		}

		if (PG(output_handler)) {
			zval oh;

			ZVAL_STR(&oh, zend_string_dup(PG(output_handler), false));
			php_output_start_user(&oh, 0, PHP_OUTPUT_HANDLER_STDFLAGS);
			zval_ptr_dtor(&oh);
		} else if (PG(output_buffering)) {
			php_output_start_user(NULL, PG(output_buffering) > 1 ? PG(output_buffering) : 0, PHP_OUTPUT_HANDLER_STDFLAGS);
		} else if (PG(implicit_flush)) {
			php_output_set_implicit_flush(1);
		}
	} zend_end_try();

	SG(sapi_started) = 1;
}

static void fpm_worker_count_request(void)
{
	bool exhausted = php_worker_counter_count(&fpm_worker.counter);

	if (exhausted) {
		fpm_worker_stop();
		fcgi_request_set_keep(fpm_worker.request, 0);
	}
}

static void fpm_worker_end_request(void)
{
	fpm_worker_count_request();

	/* also after requests FPM answered itself: their superglobals were imported */
	php_worker_request_end(false);

	/* a shutdown function or destructor may have run out of memory */
	if (php_worker_ran_out_of_memory()) {
		fpm_worker.restart = true;
		php_worker_clear_out_of_memory();
	}

	zend_try {
		php_output_end_all();
		if (EG(exit_status) == 255) {
			fpm_main_apply_error_header();
		}
	} zend_end_try();

	fpm_main_close_request_body();

	fpm_request_end();
	fpm_log_write(NULL);

	zend_try {
		php_output_deactivate();
	} zend_end_try();

	/* sapi_deactivate() only forgets the body: the engine would free it with
	 * the other resources, which happens when the worker script ends */
	if (SG(request_info).request_body) {
		zend_list_delete(SG(request_info).request_body->res);
		SG(request_info).request_body = NULL;
	}

	/* sends the response and closes the FastCGI request */
	zend_try {
		sapi_deactivate();
	} zend_end_try();

	if (SG(request_info).path_translated) {
		efree(SG(request_info).path_translated);
		SG(request_info).path_translated = NULL;
	}

	zend_unset_timeout();
	php_worker_request_cleanup();

	fpm_stdio_flush_child();

	fpm_worker.in_request = false;
}

/* Opcache can only restart once no process uses its memory, which a worker
 * script does for as long as it runs. A script started while the restart was
 * already pending serves a request before it makes way again. */
static bool fpm_worker_opcache_wants_restart(void)
{
	bool served = fpm_worker.counter.requests > fpm_worker.requests_at_boot;

	if (zend_accel_restart_is_pending()) {
		return !fpm_worker.pending_at_boot || served;
	}

	/* booted during a restart: this script never got to use the cache */
	return served && zend_accel_request_is_uncached();
}

static bool fpm_worker_accept_idle(void)
{
	if (fpm_worker_opcache_wants_restart()) {
		fpm_worker.restart = fpm_worker.opcache_restart = true;
		return false;
	}

	return true;
}

/* Warnings about the request, e.g. a body over post_max_size, must not reach
 * the error handler the application installed while booting. */
static bool fpm_worker_read_request(void)
{
	zval error_handler;
	bool handled = true;

	ZVAL_COPY_VALUE(&error_handler, &EG(user_error_handler));
	ZVAL_UNDEF(&EG(user_error_handler));

	zend_try {
		fpm_worker_bind();
		if (SG(request_info).request_method) {
			php_worker_import_superglobals();
			handled = false;
		}
	} zend_end_try();

	ZVAL_COPY_VALUE(&EG(user_error_handler), &error_handler);

	return !handled;
}

/* Waits for a request the worker script has to handle. Requests FPM answers
 * itself, such as ping and status, are served on the way. */
static bool fpm_worker_accept(bool (*idle)(void))
{
	bool accepted = false;

	fcgi_request_set_idle_hook(fpm_worker.request, idle);

	while (!fpm_worker.stop && !fpm_worker.restart) {
		if (fcgi_accept_request(fpm_worker.request) < 0) {
			/* a cancelled wait is the script's business, not a reason to stop */
			if (!fpm_worker.restart && !EG(exception)) {
				fpm_worker_stop();
			}
			break;
		}

		fpm_worker_leave_idle();
		fpm_worker.in_request = true;
		php_worker_counter_begin(&fpm_worker.counter);
		zend_memory_reset_peak_usage();

		bool read = fpm_worker_read_request();

		/* every request ends with php_worker_request_end(), the ones FPM answers
		 * itself too, and that puts back what is recorded here */
		php_worker_boot_done();

		if (read && !fpm_status_handle_request()) {
			accepted = true;
			break;
		}

		fpm_worker_end_request();
		fpm_worker_enter_idle();
	}

	fcgi_request_set_idle_hook(fpm_worker.request, NULL);

	return accepted;
}

/* The main coroutine, the worker script itself, is over. Coroutines it left
 * running would keep the engine request, and the child, alive: cancel them as
 * Async\graceful_shutdown() does. */
static bool fpm_worker_main_coroutine_switch(zend_coroutine_t *coroutine, bool is_enter, bool is_finishing)
{
	if (!is_finishing) {
		return true;
	}
	ZEND_ASYNC_SHUTDOWN();
	return false;
}

/* {{{ Waits for the next request and passes control to the handler */
PHP_FUNCTION(php_worker_handle_request)
{
	zend_fcall_info fci;
	zend_fcall_info_cache fcc;
	zval retval;

	ZEND_PARSE_PARAMETERS_START(1, 1)
		Z_PARAM_FUNC(fci, fcc)
	ZEND_PARSE_PARAMETERS_END();

	if (!fpm_worker.request) {
		zend_throw_error(NULL, "php_worker_handle_request() can only be called by a worker script, see the \"worker.script\" pool directive");
		RETURN_THROWS();
	}

	if (fpm_worker.in_request || fpm_worker.accepting) {
		zend_throw_error(NULL, "php_worker_handle_request() cannot be called while a request is being handled");
		RETURN_THROWS();
	}

	/* The script did not leave its loop when told to: end it, or the child would
	 * spin here without ever accepting again. */
	if (fpm_worker.stop_reported) {
		zend_throw_unwind_exit();
		RETURN_THROWS();
	}

	if (!fpm_worker.ready) {
		fpm_worker.ready = true;
		php_worker_release_superglobals();
	}

	if (fpm_worker_opcache_wants_restart()) {
		fpm_worker.restart = fpm_worker.opcache_restart = true;
	}

	zend_unset_timeout();

	fpm_worker.accepting = true;
	bool accepted = fpm_worker_accept(fpm_worker_accept_idle);
	fpm_worker.accepting = false;

	if (!accepted) {
		/* the wait was cancelled: the script decides what follows */
		if (EG(exception)) {
			RETURN_THROWS();
		}
		fpm_worker.stop_reported = true;
		RETURN_FALSE;
	}

	/* A client going away must not unwind the worker script. */
	PG(ignore_user_abort) = 1;

	if (PG(max_input_time) != -1) {
		zend_set_timeout(zend_ini_long_literal("max_execution_time"), 0);
	}

	fpm_request_executing();
	EG(exit_status) = 0;

	ZVAL_UNDEF(&retval);
	fci.retval = &retval;
	zend_call_function(&fci, &fcc);
	zval_ptr_dtor(&retval);

	if (php_worker_ran_out_of_memory()) {
		zend_bailout();
	}

	zend_object *exception = php_worker_take_exception();

	if (exception) {
		/* An exception nothing handled may have left the application half way
		 * through something. Report it, then let fpm_worker_run() finish the
		 * request and restart the script. */
		zend_exception_error(exception, E_ERROR);
		zend_bailout();
	}

	fpm_worker_end_request();
	fpm_worker_enter_idle();

	RETURN_TRUE;
}
/* }}} */

static bool fpm_worker_start_script_request(void)
{
	SG(server_context) = (void *) fpm_worker.request;
	SG(request_info).request_method = NULL;
	SG(request_info).path_translated = NULL;
	SG(request_info).query_string = NULL;
	SG(request_info).request_uri = NULL;
	SG(request_info).content_type = NULL;
	SG(request_info).content_length = 0;
	fpm_worker_idle = true;

	if (php_request_startup() == FAILURE) {
		return false;
	}

	fpm_worker.pending_at_boot = zend_accel_restart_is_pending();
	fpm_worker.requests_at_boot = fpm_worker.counter.requests;

	/* $_ENV outlives requests, so fill it now, while there are no request
	 * parameters it could capture */
	zend_is_auto_global(ZSTR_KNOWN(ZEND_STR_AUTOGLOBAL_ENV));

	SG(request_info).no_headers = 1;
	/* this is not a response, sapi_deactivate() must not close anything */
	SG(sapi_started) = 0;

	return true;
}

/* Ends the request the engine knows about: the whole run of the worker script. */
static void fpm_worker_end_script_request(void)
{
	/* a request the script did not get to finish, e.g. after a fatal error */
	bool interrupted = fpm_worker.in_request;

	if (interrupted) {
		fpm_worker_count_request();
		fpm_main_close_request_body();
		if (EG(exit_status) == 255) {
			fpm_main_apply_error_header();
		}
		fpm_request_end();
		fpm_log_write(NULL);
		if (SG(request_info).path_translated) {
			efree(SG(request_info).path_translated);
			SG(request_info).path_translated = NULL;
		}
	}

	/* the engine shutdown restores every directive and resets every module */
	php_worker_request_abort();
	php_request_shutdown((void *) 0);

	if (interrupted) {
		fpm_stdio_flush_child();
		fpm_worker.in_request = false;
	}
	fpm_worker_idle = false;
}

/* The script never asked for a request: answer one with an error instead of
 * restarting the script in a busy loop. */
static void fpm_worker_fail_request(const char *script)
{
	if (!fpm_worker_start_script_request()) {
		fpm_worker_stop();
		return;
	}

	if (fpm_worker_accept(NULL)) {
		zlog(ZLOG_ERROR, "worker script '%s' did not call php_worker_handle_request()", script);
		SG(sapi_headers).http_response_code = 500;
		fpm_worker_end_request();
		fpm_worker_enter_idle();
	}

	fpm_worker_end_script_request();
}

void fpm_worker_run(fcgi_request *request, const char *script, int max_requests)
{
	fpm_worker.request = request;
	fpm_worker.counter.max_requests = max_requests;
	fcgi_request_set_async(request, true);

	/* what a suspended request leaves behind is the state between two requests */
	php_request_context_set_idle(fpm_worker_enter_idle, fpm_worker_leave_idle);

	while (!fpm_worker.stop) {
		zend_file_handle file_handle;

		/* the child is on its way out: do not boot the application for nothing */
		if (fcgi_in_shutdown()) {
			break;
		}

		if (fpm_worker.opcache_restart) {
			/* Booting right away would only block the restart again. Wait until
			 * it happened or there is something to do. */
			while (zend_accel_restart_is_pending() && !fcgi_in_shutdown()
					&& !fcgi_request_wait(request, 500)) {
			}
			fpm_worker.opcache_restart = false;
			if (fcgi_in_shutdown()) {
				break;
			}
		}

		fpm_worker.ready = false;
		fpm_worker.restart = false;
		fpm_worker.stop_reported = false;

		if (!fpm_worker_start_script_request()) {
			zlog(ZLOG_ERROR, "child %d: could not start the request that runs the worker script", (int) getpid());
			break;
		}

		zend_async_add_main_coroutine_start_handler(fpm_worker_main_coroutine_switch);
		zend_stream_init_filename(&file_handle, script);
		EG(exit_status) = 0;
		php_execute_script(&file_handle);
		zend_destroy_file_handle(&file_handle);

		bool ready = fpm_worker.ready;

		fpm_worker_end_script_request();

		if (!ready && !fpm_worker.stop) {
			fpm_worker_fail_request(script);
		}
	}

	if (fpm_worker_requests_exhausted()) {
		fcgi_finish_request(request, 0);
	}

	fpm_worker.request = NULL;
}
