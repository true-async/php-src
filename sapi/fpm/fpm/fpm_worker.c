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
 * so the booted state stays in memory.
 *
 * The whole life of the worker script is one PHP request as far as the engine
 * is concerned. php_worker_handle_request() resets the per request part of the state
 * around every FastCGI request.
 *
 * Between requests the SAPI and the output layer are kept activated but
 * "unbound": header() and echo are harmless and nothing reaches a client.
 *
 * With "worker.concurrency" above 1 a child serves several requests at once, see
 * "Requests side by side" below.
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
#include "fpm_clock.h"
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

#ifdef ZEND_ASYNC_REQUEST_SWITCH
static bool fpm_worker_side_by_side(void);
static void fpm_worker_scoreboard_end(void);
static void fpm_worker_scoreboard_logged(void);
#else
# define fpm_worker_side_by_side() false
# define fpm_worker_scoreboard_end() fpm_request_end()
# define fpm_worker_scoreboard_logged()
#endif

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

		/* the timer is the process's: with requests side by side it would stop
		 * whichever request happens to run when it fires */
		if (!fpm_worker_side_by_side()) {
			if (PG(max_input_time) == -1) {
				zend_set_timeout(EG(timeout_seconds), 1);
			} else {
				zend_set_timeout(PG(max_input_time), 1);
			}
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

/* others_running: requests other than this one are in flight */
static void fpm_worker_end_request(bool others_running)
{
	fpm_worker_count_request();

	/* also after requests FPM answered itself: their superglobals were imported */
	php_worker_request_end(others_running);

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

	fpm_worker_scoreboard_end();
	fpm_log_write(NULL);
	fpm_worker_scoreboard_logged();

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

/* The child is about to exit: what it accepted is served or closed, not kept. */
static bool fpm_worker_leaving(void)
{
	return fpm_worker.stop || fcgi_in_shutdown() || fpm_worker_requests_exhausted();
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

		/* The wait was cancelled after the connection was taken, e.g. by the
		 * graceful shutdown that ends the script: fcgi_request_wait() reports
		 * that as readiness and the request is read anyway. The script is on its
		 * way out, so the request is answered here and the cancellation goes on
		 * to the script, as when the wait for a connection is cancelled. */
		zend_object *cancellation = EG(exception);
		EG(exception) = NULL;

		fpm_worker_leave_idle();
		fpm_worker.in_request = true;
		php_worker_counter_begin(&fpm_worker.counter);
		zend_memory_reset_peak_usage();

		bool read = fpm_worker_read_request();

		/* every request ends with php_worker_request_end(), the ones FPM answers
		 * itself too, and that puts back what is recorded here */
		php_worker_boot_done();

		if (cancellation) {
			if (read) {
				SG(sapi_headers).http_response_code = 503;
			}
			fpm_worker_end_request(false);
			fpm_worker_enter_idle();
			zend_throw_exception_internal(cancellation);
			break;
		}

		if (read && !fpm_status_handle_request()) {
			accepted = true;
			break;
		}

		fpm_worker_end_request(false);
		fpm_worker_enter_idle();
	}

	fcgi_request_set_idle_hook(fpm_worker.request, NULL);

	return accepted;
}

#ifdef ZEND_ASYNC_REQUEST_SWITCH
/* Requests side by side --------------------------------------------------------
 *
 * With "worker.concurrency" above 1, php_worker_handle_request() accepts a
 * connection into a free slot, starts its request in a coroutine of a Scope of
 * its own and returns: the worker script's loop accepts the next connection while
 * the first request runs. The Scope is the request, the coroutines it spawns
 * belong to it.
 *
 * The engine globals hold the state of one request at a time. When the scheduler
 * moves to a coroutine of another request, fpm_worker_request_switch() sets the
 * state of the request that ran aside in its slot (php_request_context) and
 * brings back the state of the other one. Coroutines outside of any request, the
 * worker script itself among them, run in the state between two requests.
 *
 * Kept connections are not reused: a free slot waits on the listen socket only.
 */

typedef enum {
	FPM_WORKER_TERMINATE_NONE,
	/* the timer fired, the request is about to be cancelled */
	FPM_WORKER_TERMINATE_FIRED,
	FPM_WORKER_TERMINATE_CANCELLED,
	/* the time out is logged and answered */
	FPM_WORKER_TERMINATE_REPORTED,
} fpm_worker_terminate_state;

/* Where the connection of a slot is. A slot is a connection: it is read by a
 * coroutine of its own, outside every request, and served in the request's Scope. */
typedef enum {
	/* no connection: the acceptor may take one into the slot */
	FPM_WORKER_CONNECTION_NONE,
	/* accepted, its coroutine waits for the request or reads it */
	FPM_WORKER_CONNECTION_READING,
	/* the request is read and waits for php_worker_handle_request() */
	FPM_WORKER_CONNECTION_READY,
	/* the request runs in its Scope */
	FPM_WORKER_CONNECTION_SERVING,
} fpm_worker_connection;

typedef struct {
	fcgi_request *request;
	fpm_worker_connection connection;
	/* the request is being read or waits: the child is busy with it */
	bool taken;
	/* the coroutine of the connection runs: it ends with the script that spawned it */
	bool reader_running;
	/* the script ended while the request was half read: closed once the reactor is gone */
	bool close_after_script;
	/* the connection was kept open after a request: it may stay silent for long */
	bool kept;
	/* the order connections were kept in: the one idle longest goes first */
	uint64_t kept_order;
	/* a new connection needs the slot: the coroutine closes it unless a request arrived */
	bool evict;
	/* the order requests became ready in, which is the order they start in */
	uint64_t ready_order;
	/* the request's Scope; NULL unless the request runs */
	zend_async_scope_t *scope;
	/* the handler the worker script passed */
	zend_fcall_info_cache handler;
	/* the state of the request while another one runs */
	php_request_context *context;
	/* the request left the state between two requests: its state is either
	 * in the engine or in context */
	bool bound;
	/* what fpm_worker keeps of the request, while it is set aside */
	bool counted;
	int request_body_fd;
	/* what the scoreboard shows of the request while another one is shown */
	struct fpm_request_shown shown;
	/* request_terminate_timeout, from when the request is taken until it is sent */
	zend_async_event_t *terminate_timer;
	fpm_worker_terminate_state terminate;
	/* the handler was called: code of the application runs for the request */
	bool application_ran;
} fpm_worker_slot;

ZEND_TLS struct {
	fpm_worker_slot *slots;
	int size;
	int in_flight;
	/* the scoreboard counts the child as idle */
	bool idle_reported;
	/* slots whose request is being read, waits or runs */
	int taken;
	uint64_t ready_order;
	uint64_t kept_order;
	/* the worker script waits for a request that is ready or for the last one to end */
	zend_coroutine_t *waiter;
	/* the coroutine that takes connections from the listen socket while a slot is free */
	bool acceptor_running;
	/* it waits for a slot */
	zend_coroutine_t *acceptor_waiter;
} fpm_worker_async;

static bool fpm_worker_side_by_side(void)
{
	return fpm_worker_async.slots != NULL;
}

static fpm_worker_slot *fpm_worker_slot_of(const zend_async_scope_t *scope)
{
	if (scope == NULL) {
		return NULL;
	}

	for (int i = 0; i < fpm_worker_async.size; i++) {
		if (fpm_worker_async.slots[i].scope == scope) {
			return &fpm_worker_async.slots[i];
		}
	}

	return NULL;
}

/* zend_async_request_switch_handler. A Scope that is in no slot is a request
 * that ended: its coroutines that are still alive run with no request. */
static void fpm_worker_request_switch(zend_async_scope_t *from, zend_async_scope_t *to)
{
	fpm_worker_slot *leaving = fpm_worker_slot_of(from);
	fpm_worker_slot *entering = fpm_worker_slot_of(to);

	if (leaving == entering) {
		return;
	}

	/* The coroutine about to run may have output buffers of its own, which
	 * php_output_activate() and the others would reach through ASYNC_OG():
	 * the state that moves here is the process's (OG). */
	zend_coroutine_t *coroutine = ZEND_ASYNC_CURRENT_COROUTINE;

	ZEND_ASYNC_CURRENT_COROUTINE = NULL;

	if (leaving != NULL && leaving->bound) {
		leaving->counted = fpm_worker.counter.counted;
		leaving->request_body_fd = fpm_main_swap_request_body_fd(-1);
		fpm_worker.in_request = false;
		php_request_context_suspend(leaving->context);
	}

	if (entering != NULL && entering->bound) {
		php_request_context_resume(entering->context);
		fpm_worker.counter.counted = entering->counted;
		fpm_main_swap_request_body_fd(entering->request_body_fd);
		/* the fd is the engine's now: it closes it when the request ends */
		entering->request_body_fd = -1;
		fpm_worker.request = entering->request;
		fpm_worker.in_request = true;
	}

	ZEND_ASYNC_CURRENT_COROUTINE = coroutine;
}

/* The scoreboard sees the child busy while any request is in flight, and idle
 * only when none is: the process manager stops idle children. */
static void fpm_worker_report_idle(void)
{
	if (fpm_worker_async.taken == 0 && !fpm_worker_async.idle_reported) {
		fpm_request_accepting();
		fpm_worker_async.idle_reported = true;
	}
}

static void fpm_worker_report_busy(void)
{
	if (fpm_worker_async.idle_reported) {
		fpm_request_reading_headers();
		fpm_worker_async.idle_reported = false;
	} else {
		fpm_request_accepted_beside();
	}
}

/* The scoreboard has one entry for the child: while requests are in flight it
 * shows the oldest one as executing, whichever request wrote to it last.
 * request_terminate_timeout is measured from it by the master. */
static void fpm_worker_report_oldest(const fpm_worker_slot *ended)
{
	const fpm_worker_slot *oldest = NULL;

	for (int i = 0; i < fpm_worker_async.size; i++) {
		const fpm_worker_slot *slot = &fpm_worker_async.slots[i];

		if (slot != ended && slot->scope != NULL
				&& (oldest == NULL || timercmp(&slot->shown.accepted, &oldest->shown.accepted, <))) {
			oldest = slot;
		}
	}

	if (oldest != NULL) {
		fpm_request_show(&oldest->shown);
	}
}

/* The request's duration and its access log line are its own: it is shown until
 * it is logged (fpm_worker_scoreboard_logged()). */
static void fpm_worker_scoreboard_end(void)
{
	fpm_worker_slot *slot = NULL;

	for (int i = 0; fpm_worker_side_by_side() && i < fpm_worker_async.size; i++) {
		if (fpm_worker_async.slots[i].request == fpm_worker.request) {
			slot = &fpm_worker_async.slots[i];
		}
	}

	if (slot == NULL) {
		fpm_request_end();
		return;
	}

	fpm_request_show(&slot->shown);
	fpm_request_end();
}

/* The request is in flight until it is sent, so the child stays busy. */
static void fpm_worker_scoreboard_logged(void)
{
	if (fpm_worker_side_by_side()) {
		fpm_worker_report_oldest(NULL);
	}
}

/* A request is counted towards pm.max_requests when it is taken (fpm_worker_start()),
 * so that requests dropped by a dying script count too. */
static bool fpm_worker_draining(void)
{
	return fpm_worker.stop || fpm_worker.restart || fcgi_in_shutdown() || fpm_worker_requests_exhausted();
}

/* The current coroutine waits until woken through *waiter, at most the idle
 * interval, after which the caller looks at the state again. */
static void fpm_worker_wait_in(zend_coroutine_t **waiter)
{
	zend_coroutine_t *coroutine = ZEND_ASYNC_CURRENT_COROUTINE;

	zend_async_waker_new_with_timeout(coroutine, 500, NULL);
	if (EG(exception)) {
		return;
	}

	*waiter = coroutine;
	ZEND_ASYNC_SUSPEND();
	*waiter = NULL;
	zend_async_waker_clean(coroutine);
}

static void fpm_worker_wake(zend_coroutine_t **waiter)
{
	zend_coroutine_t *coroutine = *waiter;

	if (coroutine != NULL) {
		*waiter = NULL;
		ZEND_ASYNC_RESUME(coroutine);
	}
}

/* The worker script waits until a request is ready or ends. */
static void fpm_worker_wait_for_request_end(void)
{
	fpm_worker_wait_in(&fpm_worker_async.waiter);
}

static void fpm_worker_wake_waiter(void)
{
	fpm_worker_wake(&fpm_worker_async.waiter);
}

/* The slot has no connection any more: the acceptor may fill it. */
static void fpm_worker_release_slot(fpm_worker_slot *slot)
{
	if (slot->taken) {
		slot->taken = false;
		fpm_worker_async.taken--;
	}
	slot->connection = FPM_WORKER_CONNECTION_NONE;
	slot->kept = false;
	slot->evict = false;
	fpm_worker_wake(&fpm_worker_async.acceptor_waiter);
}

static bool fpm_worker_spawn_reader(fpm_worker_slot *slot);

/* The request ended and its client keeps the connection: it waits for the next
 * one, without counting as busy, in a coroutine of its own. While the script
 * ends, the next run starts that coroutine. */
static void fpm_worker_keep_connection(fpm_worker_slot *slot)
{
	if (slot->taken) {
		slot->taken = false;
		fpm_worker_async.taken--;
	}
	slot->connection = FPM_WORKER_CONNECTION_READING;
	slot->reader_running = false;
	slot->kept = true;
	slot->evict = false;
	slot->kept_order = ++fpm_worker_async.kept_order;

	if (!ZEND_ASYNC_GRACEFUL_SHUTDOWN && !fpm_worker_spawn_reader(slot)) {
		fcgi_close(slot->request, 1, 0);
		fpm_worker_release_slot(slot);
	}
}

static void fpm_worker_stop_terminate_timer(fpm_worker_slot *slot)
{
	zend_async_event_t *timer = slot->terminate_timer;

	if (timer == NULL) {
		return;
	}

	slot->terminate_timer = NULL;
	timer->stop(timer);
	timer->dispose(timer);
}

/* A coroutine of its own cancels the request: the timer fires in the scheduler. */
static void fpm_worker_terminate(void)
{
	fpm_worker_slot *slot = ZEND_ASYNC_CURRENT_COROUTINE->extended_data;

	/* the request may have ended meanwhile, and the slot taken by another one */
	if (slot->terminate != FPM_WORKER_TERMINATE_FIRED || slot->scope == NULL) {
		return;
	}

	slot->terminate = FPM_WORKER_TERMINATE_CANCELLED;

	zend_object *exception = zend_async_new_exception(ZEND_ASYNC_EXCEPTION_CANCELLATION,
		"The request has run longer than request_terminate_timeout (%d s)", fpm_php_request_terminate_timeout());

	ZEND_ASYNC_SCOPE_CANCEL(slot->scope, exception, true, false);

	/* e.g. from a handler of the Scope: left here it would cancel the worker script */
	if (EG(exception)) {
		zlog(ZLOG_WARNING, "child %d: cancelling a request past request_terminate_timeout threw %s",
			(int) getpid(), ZSTR_VAL(EG(exception)->ce->name));
		zend_clear_exception();
	}
}

typedef struct {
	zend_async_event_callback_t base;
	fpm_worker_slot *slot;
} fpm_worker_terminate_callback;

static void fpm_worker_terminate_timer_fired(zend_async_event_t *event, zend_async_event_callback_t *callback,
	void *result, zend_object *exception)
{
	fpm_worker_slot *slot = ((fpm_worker_terminate_callback *) callback)->slot;

	fpm_worker_stop_terminate_timer(slot);
	slot->terminate = FPM_WORKER_TERMINATE_FIRED;

	/* in its graceful shutdown the script cancels its requests itself */
	if (ZEND_ASYNC_GRACEFUL_SHUTDOWN || ZEND_ASYNC_MAIN_SCOPE == NULL) {
		return;
	}

	zend_coroutine_t *coroutine = ZEND_ASYNC_SPAWN_WITH(ZEND_ASYNC_MAIN_SCOPE);

	if (coroutine == NULL) {
		zlog(ZLOG_WARNING, "child %d: could not cancel a request past request_terminate_timeout", (int) getpid());
		zend_clear_exception();
		return;
	}

	coroutine->internal_entry = fpm_worker_terminate;
	coroutine->extended_data = slot;
}

/* Without the timer the master still stops the child, FPM_WORKER_TERMINATE_GRACE later. */
static void fpm_worker_start_terminate_timer(fpm_worker_slot *slot)
{
	int timeout = fpm_php_request_terminate_timeout();

	slot->terminate = FPM_WORKER_TERMINATE_NONE;
	if (timeout <= 0) {
		return;
	}

	zend_async_timer_event_t *timer = ZEND_ASYNC_NEW_TIMER_EVENT((zend_ulong) timeout * 1000, false);

	if (timer == NULL) {
		zlog(ZLOG_WARNING, "child %d: no timer for request_terminate_timeout", (int) getpid());
		zend_clear_exception();
		return;
	}

	fpm_worker_terminate_callback *callback = (fpm_worker_terminate_callback *) ZEND_ASYNC_EVENT_CALLBACK_EX(
		fpm_worker_terminate_timer_fired, sizeof(fpm_worker_terminate_callback));

	callback->slot = slot;
	if (!timer->base.add_callback(&timer->base, &callback->base)) {
		ZEND_ASYNC_EVENT_CALLBACK_RELEASE(&callback->base);
		timer->base.dispose(&timer->base);
		zlog(ZLOG_WARNING, "child %d: no timer for request_terminate_timeout", (int) getpid());
		zend_clear_exception();
		return;
	}

	/* the loop's clock is as old as the last time the reactor ran */
	ZEND_ASYNC_TIMER_SET_REFRESH_CLOCK(timer);
	if (!timer->base.start(&timer->base)) {
		timer->base.dispose(&timer->base);
		zlog(ZLOG_WARNING, "child %d: no timer for request_terminate_timeout", (int) getpid());
		zend_clear_exception();
		return;
	}

	slot->terminate_timer = &timer->base;
}

/* A cancellation that reached code of FPM, e.g. reading the body, is not the
 * application's: its exception handler must not see it. */
static void fpm_worker_drop_cancellation(const fpm_worker_slot *slot)
{
	if (slot->terminate >= FPM_WORKER_TERMINATE_CANCELLED && EG(exception)
			&& instanceof_function(EG(exception)->ce, ZEND_ASYNC_GET_CE(ZEND_ASYNC_EXCEPTION_CANCELLATION))) {
		zend_clear_exception();
	}
}

/* The request was cancelled past request_terminate_timeout: it gets 500, as when
 * the master stops a child that serves one request at a time. Code of the
 * application stopped half way through, wherever it was: the script is restarted
 * once the other requests are done. */
static void fpm_worker_report_timed_out(fpm_worker_slot *slot)
{
	if (slot->terminate != FPM_WORKER_TERMINATE_CANCELLED) {
		return;
	}

	slot->terminate = FPM_WORKER_TERMINATE_REPORTED;

	zlog(ZLOG_WARNING, "child %d, request \"%s %s%s%s\" execution timed out (%d sec), cancelled",
		(int) getpid(), slot->shown.request_method, slot->shown.request_uri, *slot->shown.query_string ? "?" : "",
		slot->shown.query_string, fpm_php_request_terminate_timeout());

	if (!SG(headers_sent)) {
		SG(sapi_headers).http_response_code = 500;
	}

	if (slot->application_ran) {
		fpm_worker.restart = true;
	}

	fpm_worker_drop_cancellation(slot);
}

/* Calls the handler of the worker script. An exception it did not handle may
 * have left the application half way through something: it is reported, the
 * request gets 500 and the script is restarted once the others are done. A fatal
 * error is not caught: what it leaves (objects marked destructed, an unclean
 * shutdown, the memory limit) is the process's, so it ends every request of the
 * child, as it ends the script without concurrency. */
static void fpm_worker_call_handler(fpm_worker_slot *slot)
{
	zval retval;

	slot->application_ran = true;
	ZVAL_UNDEF(&retval);
	zend_call_known_fcc(&slot->handler, &retval, 0, NULL, NULL);
	zval_ptr_dtor(&retval);

	if (php_worker_ran_out_of_memory()) {
		zend_bailout();
	}

	/* answered by fpm_worker_report_timed_out() */
	fpm_worker_drop_cancellation(slot);

	zend_object *exception = php_worker_take_exception();

	if (exception == NULL) {
		return;
	}

	if (ZEND_ASYNC_GRACEFUL_SHUTDOWN
			&& instanceof_function(exception->ce, ZEND_ASYNC_GET_CE(ZEND_ASYNC_EXCEPTION_CANCELLATION))) {
		/* the script ends and cancelled the request: nothing went wrong in it */
		OBJ_RELEASE(exception);
		if (!SG(headers_sent)) {
			SG(sapi_headers).http_response_code = 503;
		}
		return;
	}

	zend_exception_error(exception, E_ERROR);
	if (!SG(headers_sent)) {
		SG(sapi_headers).http_response_code = 500;
	}
	fpm_worker.restart = true;
}

/* fpm_worker_enter_idle() for the process: a coroutine that has output buffers
 * of its own would get the output layer activated in them instead (ASYNC_OG). */
static void fpm_worker_enter_idle_outside_coroutine(void)
{
	zend_coroutine_t *coroutine = ZEND_ASYNC_CURRENT_COROUTINE;

	ZEND_ASYNC_CURRENT_COROUTINE = NULL;
	fpm_worker_enter_idle();
	ZEND_ASYNC_CURRENT_COROUTINE = coroutine;
}

/* The coroutine of one request: reads it, runs the handler, sends the response. */
static void fpm_worker_serve(void)
{
	fpm_worker_slot *slot = ZEND_ASYNC_CURRENT_COROUTINE->extended_data;

	fpm_worker.request = slot->request;
	fpm_worker_leave_idle();
	slot->bound = true;
	fpm_worker.in_request = true;
	/* by fpm_worker_start() */
	fpm_worker.counter.counted = true;

	/* Recorded before the request can give way: a request that is set aside
	 * leaves the engine in the recorded state for the next one. A request that
	 * ended while others ran left a record for the next one. */
	if (!php_worker_has_baseline()) {
		php_worker_boot_done();
	}

	bool read = fpm_worker_read_request();

	fpm_worker_drop_cancellation(slot);
	fpm_request_shown_fill(&slot->shown);
	fpm_worker_report_oldest(NULL);

	if (read && slot->terminate != FPM_WORKER_TERMINATE_CANCELLED && !fpm_status_handle_request()) {
		PG(ignore_user_abort) = 1;
		EG(exit_status) = 0;
		php_worker_request_ready();
		fpm_worker_call_handler(slot);
	}

	/* Shutdown functions and output handlers may give way, and other requests
	 * start or end meanwhile: who else runs is known only once they are done. */
	/* a request stopped past the limit does not run them, as when the master stops it */
	if (slot->terminate >= FPM_WORKER_TERMINATE_CANCELLED) {
		php_worker_request_drop_shutdown_functions();
	} else {
		php_worker_request_run_shutdown_functions();
	}
	fpm_worker_report_timed_out(slot);
	php_worker_request_complete();
	/* a cancellation from here on stops no code of the application */
	slot->application_ran = false;
	/* a child that drains takes no further request on the connection */
	if (fpm_worker_draining()) {
		fcgi_request_set_keep(slot->request, 0);
	}
	fpm_worker_end_request(fpm_worker_async.in_flight > 1);
	fpm_worker_stop_terminate_timer(slot);
	/* cancelled while the response was sent */
	fpm_worker_report_timed_out(slot);
	fpm_worker_report_oldest(slot);
	fpm_worker_enter_idle_outside_coroutine();

	slot->bound = false;
	zend_async_request_scope_forget(slot->scope);
	slot->scope = NULL;
	zend_fcc_dtor(&slot->handler);

	fpm_worker_async.in_flight--;
	if (fcgi_is_closed(slot->request)) {
		fpm_worker_release_slot(slot);
	} else {
		fpm_worker_keep_connection(slot);
	}
	fpm_worker_report_idle();
	fpm_worker_wake_waiter();
}

static fpm_worker_slot *fpm_worker_slot_in(fpm_worker_connection connection)
{
	fpm_worker_slot *found = NULL;

	for (int i = 0; i < fpm_worker_async.size; i++) {
		fpm_worker_slot *slot = &fpm_worker_async.slots[i];

		if (slot->connection == connection && (found == NULL || slot->ready_order < found->ready_order)) {
			found = slot;
		}
	}

	return found;
}

/* Connections taken that are to start a request: a kept connection that waits
 * for its next one is not, it may stay silent until its client closes it. */
static int fpm_worker_connections_pending(void)
{
	int pending = 0;

	for (int i = 0; i < fpm_worker_async.size; i++) {
		const fpm_worker_slot *slot = &fpm_worker_async.slots[i];

		if (slot->connection == FPM_WORKER_CONNECTION_READY
				|| (slot->connection == FPM_WORKER_CONNECTION_READING && (slot->taken || !slot->kept))) {
			pending++;
		}
	}

	return pending;
}

/* A connection's request is being read: the read is bounded, but cutting it
 * would lose the request. */
static bool fpm_worker_reading_taken(void)
{
	for (int i = 0; i < fpm_worker_async.size; i++) {
		const fpm_worker_slot *slot = &fpm_worker_async.slots[i];

		if (slot->connection == FPM_WORKER_CONNECTION_READING && slot->taken) {
			return true;
		}
	}

	return false;
}

/* A connection taken now could start a request: the child is not draining and
 * the connections already taken do not use up pm.max_requests. */
static bool fpm_worker_may_accept(void)
{
	if (fpm_worker_draining()) {
		return false;
	}

	return fpm_worker.counter.max_requests <= 0
		|| fpm_worker.counter.requests + fpm_worker_connections_pending() < fpm_worker.counter.max_requests;
}

static bool fpm_worker_accept_connection_idle(void)
{
	return fpm_worker_may_accept() && fpm_worker_accept_idle();
}

/* The idle hook of a connection's coroutine, the only one that may close the
 * connection while it waits in the reactor. */
static bool fpm_worker_reading_idle(void)
{
	const fpm_worker_slot *slot = ZEND_ASYNC_CURRENT_COROUTINE->extended_data;

	return !fpm_worker_leaving() && !slot->evict;
}

/* The coroutine of a connection: waits for its request and reads the FastCGI
 * parameters, so that a slow client holds up no one else. */
static void fpm_worker_read_connection(void)
{
	fpm_worker_slot *slot = ZEND_ASYNC_CURRENT_COROUTINE->extended_data;

	fcgi_request_set_idle_hook(slot->request, fpm_worker_reading_idle);
	bool arrived = fcgi_wait_next_request(slot->request, slot->kept);
	fcgi_request_set_idle_hook(slot->request, NULL);

	if (arrived) {
		slot->taken = true;
		fpm_worker_async.taken++;
		slot->kept = false;
		slot->evict = false;
		if (fcgi_read_next_request(slot->request) >= 0) {
			slot->connection = FPM_WORKER_CONNECTION_READY;
			slot->ready_order = ++fpm_worker_async.ready_order;
			slot->reader_running = false;
			fpm_worker_wake_waiter();
			return;
		}
	}

	slot->reader_running = false;

	/* the script ends: fpm_worker_side_by_side_abandon() keeps the connection
	 * for the next run of the script, or closes it if it was half read */
	if (EG(exception)) {
		return;
	}

	fpm_worker_release_slot(slot);
	fpm_worker_report_idle();
	fpm_worker_wake_waiter();
}

/* The coroutine runs in the worker script's Scope, whoever spawns it: a request
 * that keeps its connection spawns it as it ends. */
static bool fpm_worker_spawn_reader(fpm_worker_slot *slot)
{
	zend_coroutine_t *reader = ZEND_ASYNC_SPAWN_WITH(ZEND_ASYNC_MAIN_SCOPE);

	if (reader == NULL) {
		zlog(ZLOG_ERROR, "child %d: could not start a coroutine for a connection", (int) getpid());
		return false;
	}

	reader->internal_entry = fpm_worker_read_connection;
	reader->extended_data = slot;
	slot->connection = FPM_WORKER_CONNECTION_READING;
	slot->reader_running = true;

	return true;
}

/* Every slot holds a connection and a new one waits on the listen socket, still
 * there after the last wait, so no other child took it: the connection kept
 * idle longest makes room. Its coroutine closes it, unless a request arrived. */
static void fpm_worker_evict_for_new_connection(void)
{
	fpm_worker_slot *oldest = NULL;

	for (int i = 0; i < fpm_worker_async.size; i++) {
		fpm_worker_slot *slot = &fpm_worker_async.slots[i];

		if (slot->evict) {
			return;
		}
		if (slot->connection == FPM_WORKER_CONNECTION_READING && slot->kept && slot->reader_running
				&& (oldest == NULL || slot->kept_order < oldest->kept_order)) {
			oldest = slot;
		}
	}

	if (oldest != NULL
			&& php_pollfd_for_ms(fcgi_request_get_listen_socket(oldest->request), POLLIN, 0) > 0) {
		oldest->evict = true;
	}
}

/* The coroutine that takes connections from the listen socket while a slot is
 * free and a request may still start. It runs in the worker script's Scope:
 * the end of the script cancels it. */
static void fpm_worker_accept_connections(void)
{
	while (fpm_worker_may_accept()) {
		fpm_worker_slot *slot = fpm_worker_slot_in(FPM_WORKER_CONNECTION_NONE);

		if (slot == NULL) {
			fpm_worker_evict_for_new_connection();
			fpm_worker_wait_in(&fpm_worker_async.acceptor_waiter);
			if (EG(exception)) {
				break;
			}
			continue;
		}

		fcgi_request_set_idle_hook(slot->request, fpm_worker_accept_connection_idle);
		int accepted = fcgi_accept_connection(slot->request);
		fcgi_request_set_idle_hook(slot->request, NULL);

		if (accepted < 0) {
			if (EG(exception)) {
				break;
			}
			/* the idle hook gave up: the loop sees why */
			if (fpm_worker_draining() || fpm_worker_opcache_wants_restart() || !fpm_worker_may_accept()) {
				continue;
			}
			fpm_worker_stop();
			break;
		}

		if (!fpm_worker_spawn_reader(slot)) {
			fcgi_close(slot->request, 1, 0);
			break;
		}
	}

	fpm_worker_async.acceptor_running = false;
	fpm_worker_wake_waiter();
}

static void fpm_worker_start_acceptor(void)
{
	zend_coroutine_t *acceptor = ZEND_ASYNC_SPAWN_WITH(ZEND_ASYNC_MAIN_SCOPE);

	if (acceptor == NULL) {
		zlog(ZLOG_ERROR, "child %d: could not start the coroutine that accepts connections", (int) getpid());
		fpm_worker_stop();
		return;
	}

	acceptor->internal_entry = fpm_worker_accept_connections;
	fpm_worker_async.acceptor_running = true;
}

static bool fpm_worker_start(fpm_worker_slot *slot, zend_fcall_info_cache *handler)
{
	zend_async_scope_t *scope = ZEND_ASYNC_NEW_SCOPE(ZEND_ASYNC_CURRENT_SCOPE);

	if (scope == NULL) {
		return false;
	}

	scope->request_scope = scope;

	zend_coroutine_t *coroutine = ZEND_ASYNC_SPAWN_WITH(scope);

	if (coroutine == NULL) {
		return false;
	}

	coroutine->internal_entry = fpm_worker_serve;
	coroutine->extended_data = slot;
	slot->connection = FPM_WORKER_CONNECTION_SERVING;
	slot->scope = scope;
	slot->application_ran = false;
	fpm_request_shown_begin(&slot->shown);
	fpm_worker_start_terminate_timer(slot);
	zend_fcc_dup(&slot->handler, handler);
	fpm_worker_async.in_flight++;
	fpm_worker.counter.requests++;

	return true;
}

/* php_worker_handle_request() with requests side by side: true once a request
 * has started, false when the script has to end and no request is left. The
 * requests come from the connections' coroutines, in the order they were read. */
static bool fpm_worker_dispatch(zend_fcall_info_cache *handler)
{
	while (true) {
		if (fpm_worker_opcache_wants_restart()) {
			fpm_worker.restart = fpm_worker.opcache_restart = true;
		}

		if (!fpm_worker_async.acceptor_running && fpm_worker_may_accept()) {
			fpm_worker_start_acceptor();
		}

		/* connections the last run of the script kept */
		for (int i = 0; i < fpm_worker_async.size; i++) {
			fpm_worker_slot *kept = &fpm_worker_async.slots[i];

			if (kept->connection == FPM_WORKER_CONNECTION_READING && !kept->reader_running
					&& !fpm_worker_spawn_reader(kept)) {
				fcgi_close(kept->request, 1, 0);
				fpm_worker_release_slot(kept);
			}
		}

		/* The script is to be restarted while the child stays: what is read waits
		 * for the next run, which starts from a clean application. */
		bool carry_over = fpm_worker.restart && !fpm_worker_leaving();
		fpm_worker_slot *slot = carry_over ? NULL : fpm_worker_slot_in(FPM_WORKER_CONNECTION_READY);

		if (slot == NULL) {
			bool settled = carry_over ? !fpm_worker_reading_taken() : fpm_worker_connections_pending() == 0;

			if (fpm_worker_draining() && fpm_worker_async.in_flight == 0 && settled) {
				if (fpm_worker_requests_exhausted()) {
					fpm_worker_stop();
				}
				return false;
			}
			fpm_worker_wait_for_request_end();
			if (EG(exception)) {
				return false;
			}
			continue;
		}

		if (!fpm_worker_start(slot, handler)) {
			zlog(ZLOG_ERROR, "child %d: could not start a coroutine for a request", (int) getpid());
			fcgi_finish_request(slot->request, 1);
			fpm_worker_release_slot(slot);
			fpm_worker_report_idle();
			if (EG(exception)) {
				return false;
			}
			continue;
		}

		return true;
	}
}

static void fpm_worker_side_by_side_init(int concurrency)
{
	fpm_worker_async.size = concurrency;
	fpm_worker_async.slots = pecalloc(concurrency, sizeof(fpm_worker_slot), 1);

	for (int i = 0; i < concurrency; i++) {
		fpm_worker_slot *slot = &fpm_worker_async.slots[i];

		/* the scoreboard is kept for the child as a whole, see fpm_worker_report_idle() */
		slot->request = fcgi_init_request(fcgi_request_get_listen_socket(fpm_worker.request),
			fpm_worker_report_idle, fpm_worker_report_busy, NULL);
		fcgi_request_set_async(slot->request, true);
		slot->context = php_request_context_create();
		slot->request_body_fd = -1;
	}

	zend_async_request_switch_handler = fpm_worker_request_switch;
}

/* A request whose state died with the script gets an error, as a classic
 * request does on a fatal error. Output it already wrote cannot be taken back:
 * then the response only ends. */
static void fpm_worker_answer_abandoned(fcgi_request *request)
{
	static const char response[] = "Status: 500 Internal Server Error\r\n"
		"Content-type: text/html; charset=UTF-8\r\n\r\n";

	/* A coroutine that died while it wrote left part of a record on the wire,
	 * and the reactor may be gone with the script: no waiting for the client. */
	if (!fcgi_request_can_end_now(request)) {
		fcgi_close(request, 1, 0);
		return;
	}

	fcgi_request_set_async(request, false);
	if (!fcgi_request_wrote(request)) {
		fcgi_write(request, FCGI_STDOUT, response, sizeof(response) - 1);
	}
	fcgi_finish_request(request, 1);
	fcgi_request_set_async(request, true);
}

/* The engine request of the worker script ends. A request still in a slot
 * (the script died under it) is dropped: its state was freed with the engine
 * request. The one the engine still holds is answered by the request shutdown. */
static void fpm_worker_side_by_side_abandon(void)
{
	if (!fpm_worker_side_by_side()) {
		return;
	}

	fpm_worker_async.waiter = NULL;
	fpm_worker_async.acceptor_waiter = NULL;
	fpm_worker_async.acceptor_running = false;

	for (int i = 0; i < fpm_worker_async.size; i++) {
		fpm_worker_slot *slot = &fpm_worker_async.slots[i];

		/* The coroutines of the connections end with the script. A request that
		 * waits, or that has not arrived, is served by the next run; one half read
		 * cannot be resumed. */
		slot->reader_running = false;
		if (slot->connection == FPM_WORKER_CONNECTION_READING && slot->taken) {
			slot->close_after_script = true;
		}
		if (slot->scope == NULL) {
			continue;
		}

		fpm_worker_stop_terminate_timer(slot);
		if (fpm_worker.in_request && slot->request == fpm_worker.request) {
			/* fpm_worker_end_script_request() already closed its body */
			slot->request_body_fd = -1;
		} else {
			zlog(ZLOG_WARNING, "child %d: the worker script ended under a request in flight, it is answered with an error",
				(int) getpid());
			fpm_worker_answer_abandoned(slot->request);
		}
		if (slot->request_body_fd >= 0) {
			close(slot->request_body_fd);
		}
		/* the request never runs again: what it set aside goes with the script */
		if (php_request_context_is_suspended(slot->context)) {
			php_request_context_discard(slot->context);
		}
		php_request_context_destroy(slot->context);
		slot->context = php_request_context_create();
		memset(&slot->handler, 0, sizeof(slot->handler));
		slot->scope = NULL;
		slot->bound = false;
		slot->request_body_fd = -1;
		fpm_worker_release_slot(slot);
	}

	fpm_worker_async.in_flight = 0;
	fpm_worker_report_idle();
}

/* The reactor the script ran is gone: no wait watches the connections any more. */
static void fpm_worker_side_by_side_after_script(void)
{
	if (!fpm_worker_side_by_side()) {
		return;
	}

	for (int i = 0; i < fpm_worker_async.size; i++) {
		fpm_worker_slot *slot = &fpm_worker_async.slots[i];

		if (slot->close_after_script) {
			slot->close_after_script = false;
			fcgi_close(slot->request, 1, 0);
			fpm_worker_release_slot(slot);
		}
	}

	fpm_worker_report_idle();
}

static void fpm_worker_side_by_side_shutdown(void)
{
	zend_async_request_switch_handler = NULL;

	for (int i = 0; i < fpm_worker_async.size; i++) {
		fpm_worker_slot *slot = &fpm_worker_async.slots[i];

		fcgi_destroy_request(slot->request);
		php_request_context_destroy(slot->context);
	}

	pefree(fpm_worker_async.slots, 1);
	fpm_worker_async.slots = NULL;
	fpm_worker_async.size = 0;
}
#endif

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

#ifdef ZEND_ASYNC_REQUEST_SWITCH
	if (fpm_worker_side_by_side()) {
		fpm_worker.accepting = true;
		bool started = fpm_worker_dispatch(&fcc);
		fpm_worker.accepting = false;

		if (started) {
			RETURN_TRUE;
		}
		if (EG(exception)) {
			RETURN_THROWS();
		}
		fpm_worker.stop_reported = true;
		RETURN_FALSE;
	}
#endif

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

	php_worker_request_ready();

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

	if (exception && ZEND_ASYNC_GRACEFUL_SHUTDOWN
			&& instanceof_function(exception->ce, ZEND_ASYNC_GET_CE(ZEND_ASYNC_EXCEPTION_CANCELLATION))) {
		/* the script ends and cancelled the request: nothing went wrong in it */
		if (!SG(headers_sent)) {
			SG(sapi_headers).http_response_code = 503;
		}
		fpm_worker_end_request(false);
		fpm_worker_enter_idle();
		zend_throw_exception_internal(exception);
		RETURN_THROWS();
	}

	if (exception) {
		/* An exception nothing handled may have left the application half way
		 * through something. Report it, then let fpm_worker_run() finish the
		 * request and restart the script. */
		zend_exception_error(exception, E_ERROR);
		zend_bailout();
	}

	fpm_worker_end_request(false);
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
		/* With requests side by side the one the engine holds now may be another
		 * than the one that failed, with an exit status of its own: the bailout
		 * cut it short all the same. */
		if (EG(exit_status) == 255 || CG(unclean_shutdown)) {
			if (!SG(headers_sent)) {
				SG(sapi_headers).http_response_code = 500;
			}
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
#ifdef ZEND_ASYNC_REQUEST_SWITCH
	fpm_worker_side_by_side_abandon();
#endif
	php_request_shutdown((void *) 0);
#ifdef ZEND_ASYNC_REQUEST_SWITCH
	fpm_worker_side_by_side_after_script();
#endif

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
		/* A kept connection would hold the child at its next failed boot, while the
		 * web server's other connections wait for it: each failure answers one. */
		fcgi_request_set_keep(fpm_worker.request, 0);
		fpm_worker_end_request(false);
		fpm_worker_enter_idle();
	}

	fpm_worker_end_script_request();
}

void fpm_worker_run(fcgi_request *request, const char *script, int max_requests, int concurrency)
{
	fpm_worker.request = request;
	fpm_worker.counter.max_requests = max_requests;
	fcgi_request_set_async(request, true);

	if (concurrency > 1) {
#ifdef ZEND_ASYNC_REQUEST_SWITCH
		if (ZEND_ASYNC_IS_ENABLED()) {
			fpm_worker_side_by_side_init(concurrency);
		} else {
			zlog(ZLOG_WARNING, "child %d: worker.concurrency needs the async extension, requests are served one at a time",
				(int) getpid());
		}
#endif
	}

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

		/* requests side by side left the last slot's here */
		fpm_worker.request = request;
		fpm_worker.ready = false;
		fpm_worker.restart = false;
		fpm_worker.stop_reported = false;
		/* a fatal error unwinds php_worker_handle_request() past its own reset */
		fpm_worker.accepting = false;

		if (!fpm_worker_start_script_request()) {
			zlog(ZLOG_ERROR, "child %d: could not start the request that runs the worker script", (int) getpid());
			break;
		}

		zend_async_add_main_coroutine_start_handler(fpm_worker_main_coroutine_switch);
		zend_stream_init_filename(&file_handle, script);
		EG(exit_status) = 0;
		/* With coroutines left, php_execute_script() runs the scheduler's
		 * bailout pass after a fatal error and then bails out again: that ends
		 * this run of the script, as the fatal error does without coroutines. */
		zend_try {
			php_execute_script(&file_handle);
		} zend_end_try();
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

#ifdef ZEND_ASYNC_REQUEST_SWITCH
	if (fpm_worker_side_by_side()) {
		fpm_worker_side_by_side_shutdown();
	}
#endif

	fpm_worker.request = NULL;
}
