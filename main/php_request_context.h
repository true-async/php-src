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

#ifndef PHP_REQUEST_CONTEXT_H
#define PHP_REQUEST_CONTEXT_H

#include "zend.h"

BEGIN_EXTERN_C()

/*
 * The request context: one place that moves a request in and out of the
 * process.
 *
 * A SAPI that runs several requests in one process (fibers, coroutines, an
 * event loop) sets one aside while another runs. It does not need to know what
 * request state is:
 *
 *   ctx = php_request_context_create();   once per request that can be in flight
 *   php_request_context_suspend(ctx);     the running request moves into ctx
 *   ... run something else ...
 *   php_request_context_resume(ctx);      and comes back
 *   php_request_context_destroy(ctx);
 *
 * Everything that is request state is described by one entry in one registry,
 * for the core and for extensions alike (php_request_state_register()). The
 * context does not depend on thread-local storage or on how the SAPI switches
 * stacks: it copies values. A context belongs to the thread (ZTS) that
 * created it and is only suspended and resumed there.
 */

typedef struct _php_request_context php_request_context;

/* The state is registered, and documented, but not switched: it is shared by
 * the requests of a process on purpose ($_ENV, statics, opcache, persistent
 * connections, the locale ...). Such an entry has no size and no suspend or
 * resume. It may have a reset hook. */
#define PHP_REQUEST_STATE_SHARED (1u << 0)

typedef enum {
	/* the script has booted: record what it set up */
	PHP_REQUEST_RESET_BASELINE,
	/* a request ended: drop what it changed */
	PHP_REQUEST_RESET_END
} php_request_reset_phase;

/* Which owner the state of an entry would have if a request ran as several
 * execution contexts (coroutines, fibers) of its own. Nothing reads it to
 * decide behaviour today: the audit and the conformance test report it, so
 * that a layer that gives a context its own state later knows what to switch
 * per context and what stays with the request. Zero is no answer on purpose: an
 * entry that does not choose is refused at registration. */
typedef enum {
	/* not classified: refused by php_request_state_register() */
	PHP_REQUEST_STATE_SCOPE_UNSET = 0,
	/* the state belongs to the whole request and every context of it shares it:
	 * headers and response code, $_GET and the other superglobals, the session,
	 * the request's own locale, autoloaders, last-error records of the request */
	PHP_REQUEST_STATE_SCOPE_REQUEST,
	/* the state is what one flow of execution owns, so a context could keep it
	 * separately: output buffer stack, error and exception handlers, ini values
	 * set by a flow, static result buffers such as gethostbyname() or a module's
	 * "last error" of the call just made */
	PHP_REQUEST_STATE_SCOPE_CONTEXT,
	PHP_REQUEST_STATE_SCOPE_COUNT
} php_request_state_scope;

/* "request" or "context" ("unset" for an entry that was not classified) */
PHPAPI const char *php_request_state_scope_name(php_request_state_scope scope);

typedef struct _php_request_state_ops {
	/* short stable name for diagnostics and the audit, e.g. "session", "core.ini" */
	const char *name;
	/* what it covers, one line, for diagnostics and the audit */
	const char *description;
	/* bytes needed to keep the state of one suspended request; 0 if the entry
	 * has no suspend and resume */
	size_t size;
	/* moves the state of the running request into state and leaves the module
	 * as it is for a request that has not done anything yet. Must be cheap and
	 * must not allocate persistent memory; it may call the allocator for the
	 * fresh state */
	void (*suspend)(void *state);
	/* drops what the module holds and takes over the state of the request that
	 * was suspended into state */
	void (*resume)(const void *state);
	/* the request-end reset hook, and the recording of the boot state, see
	 * php_request_state_reset() and php_request_state_mark_baseline().
	 * phase says which; others_running is true when other requests of the
	 * process are still in flight (do not touch what they share). Optional */
	void (*reset)(php_request_reset_phase phase, bool others_running);
	/* the request the worker hands to the application has been read and its own
	 * state is current: start what the request asks for by configuration, such as
	 * session.auto_start. Optional */
	void (*ready)(void);
	/* gives up what a suspended request holds when it will never be resumed: the
	 * worker script died under it. Runs no user code: what holds objects is kept
	 * until php_request_state_release(). Optional; an entry without it leaves its
	 * state to the end of the engine request */
	void (*discard)(void *state);
	/* PHP_REQUEST_STATE_* */
	unsigned int flags;
	/* who would own the state in a request made of several contexts; required
	 * (not PHP_REQUEST_STATE_SCOPE_UNSET), reported only, see above */
	php_request_state_scope scope;
} php_request_state_ops;

/* Registers one piece of request state. Core entries are registered by the
 * engine in the order given in php_request_context.c; extensions register in
 * MINIT, so they come after. The order is the order of resume() and of
 * reset(true); suspend() and reset(false) run the other way round, so that
 * what depends on something else is undone first. The ops must outlive the
 * process. Registering the same ops twice is ignored. */
PHPAPI void php_request_state_register(const php_request_state_ops *ops);

/* The registry, in order, for tools: tests and the audit. */
PHPAPI unsigned int php_request_state_count(void);
PHPAPI const php_request_state_ops *php_request_state_get(unsigned int index);

/* The request context ------------------------------------------------------ */

/* After every extension has registered its state (i.e. after startup). */
PHPAPI php_request_context *php_request_context_create(void);
/* A suspended context must be resumed (or its request ended), or discarded, first. */
PHPAPI void php_request_context_destroy(php_request_context *ctx);
/* The suspended request will never run again: each entry releases what it set
 * aside for it (discard). The context is no longer suspended. */
PHPAPI void php_request_context_discard(php_request_context *ctx);

/* The running request moves into ctx and the process is left as if no request
 * had started: every entry that is not shared holds the state of a request
 * that has not done anything. Then the idle hook of the SAPI runs. */
PHPAPI void php_request_context_suspend(php_request_context *ctx);
/* The idle hook of the SAPI runs, then ctx becomes the running request. No
 * other request may be running: it was suspended before. */
PHPAPI void php_request_context_resume(php_request_context *ctx);
PHPAPI bool php_request_context_is_suspended(const php_request_context *ctx);

/* What a SAPI does between its requests: the engine part of "no request is
 * running" that is specific to the SAPI (for FPM, the output layer and
 * sapi_activate() with no client). enter runs at the end of suspend(), leave
 * at the start of resume(). Both optional. Process wide. */
PHPAPI void php_request_context_set_idle(void (*enter)(void), void (*leave)(void));
/* Run the hooks of php_request_context_set_idle() by hand: for a SAPI that puts the
 * thread into, or takes it out of, the state between two requests at a point that
 * is not a suspend or resume (a connection accepted into a slot, a request dropped
 * before it was read). No-ops until the hooks are set. suspend and resume call
 * them, so do not call these around those. */
PHPAPI void php_request_context_enter_idle(void);
PHPAPI void php_request_context_leave_idle(void);

/* Resets ------------------------------------------------------------------- */

/* A script that serves several requests (a worker) records what it set up
 * while booting, and every request ends by dropping what it changed.
 * others_running: other requests of the process are set aside or running, so
 * what they share is not the ending request's to reset. A fatal error in
 * php_request_state_mark_baseline() unwinds to the caller;
 * php_request_state_reset() may be called without a baseline. */
/* Records the boot state: every request starts from it. Entries run in
 * registration order. */
PHPAPI void php_request_state_mark_baseline(bool others_running);
/* The running request ends: its changes are dropped. Entries run in the
 * reverse order, as a request shutdown does. */
PHPAPI void php_request_state_reset(bool others_running);
/* The request about to be handled has been read: entries start what it asks
 * for, in registration order. Requests the SAPI answers itself skip it. */
PHPAPI void php_request_state_ready(void);
/* The worker script dies under the running request: what was set aside for that
 * request alone goes, and the script's own state comes back (the global
 * variables). Before the engine request shuts down. */
PHPAPI void php_request_state_abandon(void);
/* The engine request ends and every destructor has run: what was set aside for
 * requests that never ran again (php_request_state_abandon(),
 * php_request_context_discard()) is freed. Called by php_request_shutdown(). */
PHPAPI void php_request_state_release(void);
/* Set while a request's own ini values are put back: they were valid when it
 * set them, so settings that ini_set() refuses (session.save_handler=user) are
 * accepted */
extern PHPAPI ZEND_EXT_TLS bool php_request_ini_restoring;

/* Per request bookkeeping that php_worker.h (php_worker_request_begin() and
 * the others) calls. Not part of the API: not exported, not for SAPIs or
 * extensions. The state they keep is moved by the "core.*" entries. ----------- */

/* The directives the request changes are recorded from here, so that they can
 * be put back when it ends or is suspended. Call before the request's
 * configuration is applied (before sapi_activate()). */
void php_request_ini_track(void);
/* Undoes what the request changed, and stops recording. */
void php_request_ini_restore(void);
/* Stops recording without touching the directives. */
void php_request_ini_forget(void);

/* register_shutdown_function(): the functions registered while the script
 * booted are set aside, the request registers its own. */
void php_request_shutdown_functions_isolate(void);
bool php_request_shutdown_functions_isolated(void);
/* Runs the request's functions and puts the boot ones back. */
void php_request_shutdown_functions_run(void);
/* The request was interrupted: the boot functions go in front of the
 * request's, so the engine shutdown runs all of them. */
void php_request_shutdown_functions_merge(void);
/* Forgets that the functions were set aside, without moving anything. */
void php_request_shutdown_functions_forget(void);
/* Drops the request's functions without running them and puts the boot ones back. */
void php_request_shutdown_functions_drop(void);

/* The audit ---------------------------------------------------------------- */

/* Calls report() for every loaded module that has an RSHUTDOWN (so something
 * it resets when a request ends) and no entry in the registry. An entry
 * belongs to a module when its name is the module's name, or starts with it
 * and a dot ("session", "standard.ticks"); the case and a leading "Zend " do
 * not count. A module on the list either has state that a SAPI which serves
 * several requests per script does not handle, or has nothing per request
 * that needs it: somebody has to look. Run at startup of a debug build when
 * PHP_REQUEST_STATE_AUDIT is set in the environment. */
PHPAPI void php_request_state_audit(void (*report)(const char *module, void *arg), void *arg);

/* The entry of the output layer, defined by output.c and registered by
 * php_request_context_startup() in its place among the core entries. */
extern const php_request_state_ops php_output_state_ops;

/* Engine startup and shutdown, called from main.c */
void php_request_context_startup(void);
#if ZEND_DEBUG
void php_request_state_audit_at_startup(void);
#endif
void php_request_context_shutdown(void);

END_EXTERN_C()

#endif /* PHP_REQUEST_CONTEXT_H */
