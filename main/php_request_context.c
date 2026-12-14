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
 * The request context and the registry of request state.
 *
 * See php_request_context.h for the contract.
 */

#include "php.h"
#include "php_main.h"
#include "php_globals.h"
#include "php_ini.h"
#include "php_output.h"
#include "php_variables.h"
#include "SAPI.h"
#include "zend_ini.h"
#include "zend_stack.h"
#include "ext/standard/basic_functions.h"

PHPAPI ZEND_EXT_TLS bool php_request_ini_restoring = false;

/* The registry ------------------------------------------------------------- */

/* Registered at module startup and kept until the engine shuts down. Read only
 * afterwards, so threads share it. */
typedef struct {
	const php_request_state_ops *ops;
	/* where the state of the entry is in a context */
	size_t offset;
} php_request_entry;

static php_request_entry *php_request_entries = NULL;
static unsigned int php_request_entry_count = 0;
static unsigned int php_request_entry_capacity = 0;
static size_t php_request_state_bytes = 0;

static void (*php_request_idle_enter)(void) = NULL;
static void (*php_request_idle_leave)(void) = NULL;

/* every state starts on a boundary that suits whatever it holds */
#define PHP_REQUEST_ALIGN(n) (((n) + 15) & ~(size_t) 15)

PHPAPI void php_request_state_register(const php_request_state_ops *ops)
{
	ZEND_ASSERT(ops && ops->name);
	ZEND_ASSERT(!ops->size || (ops->suspend && ops->resume));
	ZEND_ASSERT(!(ops->flags & PHP_REQUEST_STATE_SHARED) || !ops->size);
	/* an entry says which scope its state has; zero would silently mean one. A
	 * mistake of whoever writes the entry, found the first time the module loads,
	 * in a release build too */
	if (ops->scope <= PHP_REQUEST_STATE_SCOPE_UNSET || ops->scope >= PHP_REQUEST_STATE_SCOPE_COUNT) {
		zend_error_noreturn(E_CORE_ERROR, "Request state \"%s\" has no scope: set .scope to "
			"PHP_REQUEST_STATE_SCOPE_REQUEST or PHP_REQUEST_STATE_SCOPE_CONTEXT", ops->name);
	}

	for (unsigned int i = 0; i < php_request_entry_count; i++) {
		if (php_request_entries[i].ops == ops) {
			return;
		}
	}
	if (php_request_entry_count == php_request_entry_capacity) {
		php_request_entry_capacity = php_request_entry_capacity ? php_request_entry_capacity * 2 : 64;
		php_request_entries = perealloc(php_request_entries,
			php_request_entry_capacity * sizeof(*php_request_entries), 1);
	}
	php_request_entries[php_request_entry_count].ops = ops;
	php_request_entries[php_request_entry_count].offset = php_request_state_bytes;
	php_request_entry_count++;
	php_request_state_bytes += PHP_REQUEST_ALIGN(ops->size);
}

PHPAPI const char *php_request_state_scope_name(php_request_state_scope scope)
{
	switch (scope) {
		case PHP_REQUEST_STATE_SCOPE_REQUEST:
			return "request";
		case PHP_REQUEST_STATE_SCOPE_CONTEXT:
			return "context";
		default:
			return "unset";
	}
}

PHPAPI unsigned int php_request_state_count(void)
{
	return php_request_entry_count;
}

PHPAPI const php_request_state_ops *php_request_state_get(unsigned int index)
{
	return index < php_request_entry_count ? php_request_entries[index].ops : NULL;
}

/* The audit ------------------------------------------------------------------- */

static bool php_request_module_has_entry(const char *module)
{
	size_t length;

	if (!strncasecmp(module, "zend ", sizeof("zend ") - 1)) {
		module += sizeof("zend ") - 1;
	}
	length = strlen(module);

	for (unsigned int i = 0; i < php_request_entry_count; i++) {
		const char *name = php_request_entries[i].ops->name;

		if (!strncasecmp(name, module, length) && (name[length] == '\0' || name[length] == '.')) {
			return true;
		}
	}
	return false;
}

PHPAPI void php_request_state_audit(void (*report)(const char *module, void *arg), void *arg)
{
	zend_module_entry *module;

	ZEND_HASH_MAP_FOREACH_PTR(&module_registry, module) {
		if (module->request_shutdown_func && !php_request_module_has_entry(module->name)) {
			report(module->name, arg);
		}
	} ZEND_HASH_FOREACH_END();
}

#if ZEND_DEBUG
static void php_request_state_audit_warn(const char *module, void *arg)
{
	fprintf(stderr, "Warning: module \"%s\" has an RSHUTDOWN but no request state entry "
		"(php_request_state_register()); it is not isolated when requests overlap\n", module);
}

void php_request_state_audit_at_startup(void)
{
	if (getenv("PHP_REQUEST_STATE_AUDIT")) {
		/* the registry with the scope of every entry, then what is missing from it */
		for (unsigned int i = 0; i < php_request_entry_count; i++) {
			const php_request_state_ops *ops = php_request_entries[i].ops;

			fprintf(stderr, "Request state: %-24s scope=%s\n", ops->name,
				php_request_state_scope_name(ops->scope));
		}
		php_request_state_audit(php_request_state_audit_warn, NULL);
	}
}
#endif

/* The context ---------------------------------------------------------------- */

struct _php_request_context {
	/* the size of the registry when it was made: a module that registers later
	 * would have no room */
	unsigned int entries;
	bool suspended;
	char *state;
};

PHPAPI php_request_context *php_request_context_create(void)
{
	php_request_context *ctx = pemalloc(sizeof(*ctx), 1);

	ctx->entries = php_request_entry_count;
	ctx->suspended = false;
	ctx->state = pecalloc(1, php_request_state_bytes ? php_request_state_bytes : 1, 1);
	return ctx;
}

PHPAPI void php_request_context_destroy(php_request_context *ctx)
{
	/* what a suspended request holds is not released here: only resuming it
	 * knows how, so resume it and end it first */
	ZEND_ASSERT(!ctx->suspended);
	pefree(ctx->state, 1);
	pefree(ctx, 1);
}

PHPAPI bool php_request_context_is_suspended(const php_request_context *ctx)
{
	return ctx->suspended;
}

PHPAPI void php_request_context_set_idle(void (*enter)(void), void (*leave)(void))
{
	php_request_idle_enter = enter;
	php_request_idle_leave = leave;
}

PHPAPI void php_request_context_enter_idle(void)
{
	if (php_request_idle_enter) {
		php_request_idle_enter();
	}
}

PHPAPI void php_request_context_leave_idle(void)
{
	if (php_request_idle_leave) {
		php_request_idle_leave();
	}
}

PHPAPI void php_request_context_suspend(php_request_context *ctx)
{
	ZEND_ASSERT(!ctx->suspended);
	ZEND_ASSERT(ctx->entries == php_request_entry_count);

	/* the other way round than resume: what depends on something is set aside
	 * before it */
	for (unsigned int i = php_request_entry_count; i-- > 0;) {
		const php_request_entry *entry = &php_request_entries[i];

		if (entry->ops->suspend) {
			entry->ops->suspend(ctx->state + entry->offset);
		}
	}
	ctx->suspended = true;

	php_request_context_enter_idle();
}

PHPAPI void php_request_context_resume(php_request_context *ctx)
{
	ZEND_ASSERT(ctx->suspended);
	ZEND_ASSERT(ctx->entries == php_request_entry_count);

	php_request_context_leave_idle();

	for (unsigned int i = 0; i < php_request_entry_count; i++) {
		const php_request_entry *entry = &php_request_entries[i];

		if (entry->ops->resume) {
			entry->ops->resume(ctx->state + entry->offset);
		}
	}
	ctx->suspended = false;
}

PHPAPI void php_request_context_discard(php_request_context *ctx)
{
	ZEND_ASSERT(ctx->suspended);
	ZEND_ASSERT(ctx->entries == php_request_entry_count);

	for (unsigned int i = php_request_entry_count; i-- > 0;) {
		const php_request_entry *entry = &php_request_entries[i];

		if (entry->ops->discard) {
			entry->ops->discard(ctx->state + entry->offset);
		}
	}
	ctx->suspended = false;
}

PHPAPI void php_request_state_mark_baseline(bool others_running)
{
	for (unsigned int i = 0; i < php_request_entry_count; i++) {
		const php_request_state_ops *ops = php_request_entries[i].ops;

		if (ops->reset) {
			ops->reset(PHP_REQUEST_RESET_BASELINE, others_running);
		}
	}
}

PHPAPI void php_request_state_reset(bool others_running)
{
	for (unsigned int i = 0; i < php_request_entry_count; i++) {
		const php_request_state_ops *ops = php_request_entries[php_request_entry_count - 1 - i].ops;

		if (ops->reset) {
			zend_try {
				ops->reset(PHP_REQUEST_RESET_END, others_running);
			} zend_end_try();
		}
	}
}

PHPAPI void php_request_state_ready(void)
{
	for (unsigned int i = 0; i < php_request_entry_count; i++) {
		const php_request_state_ops *ops = php_request_entries[i].ops;

		if (ops->ready) {
			ops->ready();
		}
	}
}

/* Per request bookkeeping ------------------------------------------------------ */

/* What the running request has been given by its SAPI and has to be put back:
 * the boot copies that every request starts from. Per thread. */
typedef struct {
	zval error_handler;
	zval exception_handler;
	int error_handler_reporting;
	zend_stack error_reporting_stack;
	zend_stack error_handlers;
	zend_stack exception_handlers;
} php_request_handlers;

typedef struct {
	/* the error and exception handlers the script installed while booting */
	php_request_handlers boot_handlers;
	bool has_boot_handlers;
	/* the shutdown functions registered while booting, set aside during a request */
	HashTable *boot_shutdown_functions;
	bool shutdown_functions_isolated;
	/* the directives changed before the request, with their values */
	zend_ini_snapshot *ini_before;
} php_request_baseline;

ZEND_TLS php_request_baseline php_request_boot;

/* ini ------------------------------------------------------------------------ */

void php_request_ini_track(void)
{
	php_request_boot.ini_before = zend_ini_snapshot_create();
}

void php_request_ini_forget(void)
{
	if (php_request_boot.ini_before) {
		zend_ini_snapshot_free(php_request_boot.ini_before);
		php_request_boot.ini_before = NULL;
	}
}

/* Undoes every change of the request, see zend_ini_snapshot_restore(). Changes
 * made while booting stay. */
void php_request_ini_restore(void)
{
	if (php_request_boot.ini_before) {
		zend_ini_snapshot_restore(php_request_boot.ini_before);
	}
	php_request_ini_forget();
}

/* shutdown functions ----------------------------------------------------------- */

void php_request_shutdown_functions_isolate(void)
{
	php_request_boot.boot_shutdown_functions = BG(user_shutdown_function_names);
	BG(user_shutdown_function_names) = NULL;
	php_request_boot.shutdown_functions_isolated = true;
}

bool php_request_shutdown_functions_isolated(void)
{
	return php_request_boot.shutdown_functions_isolated;
}

void php_request_shutdown_functions_run(void)
{
	php_call_shutdown_functions();
	php_free_shutdown_functions();

	BG(user_shutdown_function_names) = php_request_boot.boot_shutdown_functions;
	php_request_boot.shutdown_functions_isolated = false;
}

void php_request_shutdown_functions_forget(void)
{
	php_request_boot.shutdown_functions_isolated = false;
}

void php_request_shutdown_functions_drop(void)
{
	if (!php_request_boot.shutdown_functions_isolated) {
		return;
	}

	php_free_shutdown_functions();
	BG(user_shutdown_function_names) = php_request_boot.boot_shutdown_functions;
	php_request_boot.shutdown_functions_isolated = false;
}

void php_request_shutdown_functions_merge(void)
{
	HashTable *boot = php_request_boot.boot_shutdown_functions;
	HashTable *request = BG(user_shutdown_function_names);
	zend_string *key;
	zval *entry;

	if (!php_request_boot.shutdown_functions_isolated) {
		return;
	}
	php_request_boot.shutdown_functions_isolated = false;

	if (!boot) {
		return;
	}

	if (request) {
		ZEND_HASH_FOREACH_STR_KEY_VAL(request, key, entry) {
			if (key) {
				zend_hash_add(boot, key, entry);
			} else {
				zend_hash_next_index_insert(boot, entry);
			}
		} ZEND_HASH_FOREACH_END();

		/* the entries belong to "boot" now */
		request->pDestructor = NULL;
		zend_hash_destroy(request);
		FREE_HASHTABLE(request);
	}

	BG(user_shutdown_function_names) = boot;
}

/* Core entries ------------------------------------------------------------------
 *
 * The order is the order of resume() and of reset(true); suspend() and
 * reset(false) go the other way round. Each entry is placed after what it
 * needs to find in place:
 *
 *  1. core.sapi          SG(): everything below reads it (headers_sent,
 *                        request_info, the server context)
 *  2. core.output        OG(): the output handlers of the session and zlib
 *                        modules are in it
 *  3. core.ini           the directives go back after SG() and OG() are the
 *                        request's, because the handlers of some of them read
 *                        both, and while every module below is still idle: a
 *                        session ini setting cannot change once a session is
 *                        active. SG(headers_sent) is cleared while they are
 *                        applied, those settings cannot change after headers
 *  4. core.handlers      error and exception handlers
 *  5. core.shutdown_functions
 *  6. core.globals       the table of global variables: the superglobals of the
 *                        request are put into the request's own table
 *  7. core.superglobals  $_GET, $_POST, $_COOKIE, $_SERVER, $_FILES, $_REQUEST,
 *                        $_SESSION and PG(http_globals)
 *  8. core.request       connection status and the exit status
 *  9. core.last_error    error_get_last()
 * 10. the shared core entries, listed so that "forgotten" and "chosen" can be
 *     told apart
 *
 * Extensions come after: they find the core in the state of the request.
 */

/* 1. SG() ------------------------------------------------------------------------ */

#ifdef ZTS
# define PHP_REQUEST_SAPI_GLOBALS TSRMG_FAST_BULK(sapi_globals_offset, sapi_globals_struct *)
#else
# define PHP_REQUEST_SAPI_GLOBALS (&sapi_globals)
#endif

static void php_request_sapi_suspend(void *state)
{
	*(sapi_globals_struct *) state = *PHP_REQUEST_SAPI_GLOBALS;
}

static void php_request_sapi_resume(const void *state)
{
	*PHP_REQUEST_SAPI_GLOBALS = *(const sapi_globals_struct *) state;
}

/* 2. OG(): described by the output layer itself, php_output_state_ops (output.c) */

/* 3. ini ------------------------------------------------------------------------- */

typedef struct {
	/* the directives the request changed, with the values it gave them */
	HashTable changed;
	zend_ini_snapshot *before;
} php_request_ini_state;

static void php_request_ini_value_dtor(zval *value)
{
	if (Z_TYPE_P(value) == IS_STRING) {
		zend_string_release(Z_STR_P(value));
	}
}

/* The directives the request changed are put back to what the script
 * configured, which is what other requests start from. */
static void php_request_ini_suspend(void *state)
{
	php_request_ini_state *saved = state;
	zend_string *name;
	zend_ini_entry *entry;

	zend_hash_init(&saved->changed, 0, NULL, php_request_ini_value_dtor, 0);

	if (EG(modified_ini_directives)) {
		ZEND_HASH_MAP_FOREACH_STR_KEY_PTR(EG(modified_ini_directives), name, entry) {
			zval value;

			if (!entry->value || (php_request_boot.ini_before
					&& zend_ini_snapshot_is_unchanged(php_request_boot.ini_before, name, entry))) {
				continue;
			}
			ZVAL_STR_COPY(&value, entry->value);
			zend_hash_add_new(&saved->changed, name, &value);
		} ZEND_HASH_FOREACH_END();
	}

	if (php_request_boot.ini_before) {
		zend_ini_snapshot_restore(php_request_boot.ini_before);
	}
	saved->before = php_request_boot.ini_before;
	php_request_boot.ini_before = NULL;
}

static void php_request_ini_resume(const void *state)
{
	php_request_ini_state *saved = (php_request_ini_state *) state;
	zend_string *name;
	zval *value;
	bool headers_sent = SG(headers_sent);

	SG(headers_sent) = 0;
	php_request_ini_restoring = true;
	ZEND_HASH_MAP_FOREACH_STR_KEY_VAL(&saved->changed, name, value) {
		zend_try {
			zend_alter_ini_entry_ex(name, Z_STR_P(value), PHP_INI_SYSTEM, PHP_INI_STAGE_RUNTIME, /* force_change */ true);
		} zend_end_try();
	} ZEND_HASH_FOREACH_END();
	php_request_ini_restoring = false;
	SG(headers_sent) = headers_sent;

	zend_hash_destroy(&saved->changed);
	php_request_boot.ini_before = saved->before;
}

/* 4. handlers ---------------------------------------------------------------------- */

static void php_request_handlers_copy_stack(zend_stack *to, const zend_stack *from, int size, bool zvals)
{
	char *elements = zend_stack_base(from);

	zend_stack_init(to, size);
	for (int i = 0; i < zend_stack_count(from); i++) {
		if (zvals) {
			zval copy;

			ZVAL_COPY(&copy, (zval *) (elements + i * size));
			zend_stack_push(to, &copy);
		} else {
			zend_stack_push(to, elements + i * size);
		}
	}
}

static void php_request_handlers_copy(php_request_handlers *to, const php_request_handlers *from)
{
	ZVAL_COPY(&to->error_handler, &from->error_handler);
	ZVAL_COPY(&to->exception_handler, &from->exception_handler);
	to->error_handler_reporting = from->error_handler_reporting;
	php_request_handlers_copy_stack(&to->error_reporting_stack, &from->error_reporting_stack, sizeof(int), false);
	php_request_handlers_copy_stack(&to->error_handlers, &from->error_handlers, sizeof(zval), true);
	php_request_handlers_copy_stack(&to->exception_handlers, &from->exception_handlers, sizeof(zval), true);
}

/* what the engine has before the script installs anything */
static void php_request_handlers_none(php_request_handlers *h)
{
	ZVAL_UNDEF(&h->error_handler);
	ZVAL_UNDEF(&h->exception_handler);
	h->error_handler_reporting = 0;
	zend_stack_init(&h->error_reporting_stack, sizeof(int));
	zend_stack_init(&h->error_handlers, sizeof(zval));
	zend_stack_init(&h->exception_handlers, sizeof(zval));
}

static void php_request_handlers_destroy(php_request_handlers *h)
{
	zval_ptr_dtor(&h->error_handler);
	zval_ptr_dtor(&h->exception_handler);
	zend_stack_clean(&h->error_reporting_stack, NULL, 1);
	zend_stack_clean(&h->error_handlers, (void (*)(void *)) ZVAL_PTR_DTOR, 1);
	zend_stack_clean(&h->exception_handlers, (void (*)(void *)) ZVAL_PTR_DTOR, 1);
	zend_stack_destroy(&h->error_reporting_stack);
	zend_stack_destroy(&h->error_handlers);
	zend_stack_destroy(&h->exception_handlers);
}

/* The handlers of the running request, the engine's own copy moved out */
static void php_request_handlers_take(php_request_handlers *h)
{
	h->error_handler = EG(user_error_handler);
	h->exception_handler = EG(user_exception_handler);
	h->error_handler_reporting = EG(user_error_handler_error_reporting);
	h->error_reporting_stack = EG(user_error_handlers_error_reporting);
	h->error_handlers = EG(user_error_handlers);
	h->exception_handlers = EG(user_exception_handlers);
}

static void php_request_handlers_put(const php_request_handlers *h)
{
	EG(user_error_handler) = h->error_handler;
	EG(user_exception_handler) = h->exception_handler;
	EG(user_error_handler_error_reporting) = h->error_handler_reporting;
	EG(user_error_handlers_error_reporting) = h->error_reporting_stack;
	EG(user_error_handlers) = h->error_handlers;
	EG(user_exception_handlers) = h->exception_handlers;
}

/* Gives the engine the boot handlers, in place of the ones it has */
static void php_request_handlers_install_boot(void)
{
	php_request_handlers fresh;

	if (php_request_boot.has_boot_handlers) {
		php_request_handlers_copy(&fresh, &php_request_boot.boot_handlers);
	} else {
		php_request_handlers_none(&fresh);
	}
	php_request_handlers_put(&fresh);
}

static void php_request_handlers_suspend(void *state)
{
	php_request_handlers_take(state);
	php_request_handlers_install_boot();
}

static void php_request_handlers_resume(const void *state)
{
	php_request_handlers boot;

	php_request_handlers_take(&boot);
	php_request_handlers_destroy(&boot);
	php_request_handlers_put(state);
}

/* What the script installed while booting stays, what a request installed does
 * not outlive it. */
static void php_request_handlers_reset(php_request_reset_phase phase, bool others_running)
{
	if (phase == PHP_REQUEST_RESET_BASELINE) {
		php_request_handlers current;

		if (php_request_boot.has_boot_handlers) {
			php_request_handlers_destroy(&php_request_boot.boot_handlers);
		}
		php_request_handlers_take(&current);
		php_request_handlers_copy(&php_request_boot.boot_handlers, &current);
		php_request_boot.has_boot_handlers = true;
		return;
	}

	if (php_request_boot.has_boot_handlers) {
		php_request_handlers current;

		php_request_handlers_take(&current);
		php_request_handlers_destroy(&current);
		php_request_handlers_install_boot();
		php_request_handlers_destroy(&php_request_boot.boot_handlers);
		php_request_boot.has_boot_handlers = false;
	}
}

/* 5. shutdown functions ---------------------------------------------------------------- */

typedef struct {
	/* the request's own functions, while set aside */
	HashTable *functions;
	bool isolated;
} php_request_shutdown_state;

static void php_request_shutdown_suspend(void *state)
{
	php_request_shutdown_state *saved = state;

	saved->isolated = php_request_boot.shutdown_functions_isolated;
	saved->functions = NULL;
	if (saved->isolated) {
		saved->functions = BG(user_shutdown_function_names);
		BG(user_shutdown_function_names) = php_request_boot.boot_shutdown_functions;
		php_request_boot.shutdown_functions_isolated = false;
	}
}

static void php_request_shutdown_resume(const void *state)
{
	const php_request_shutdown_state *saved = state;

	if (saved->isolated) {
		php_request_boot.boot_shutdown_functions = BG(user_shutdown_function_names);
		BG(user_shutdown_function_names) = saved->functions;
		php_request_boot.shutdown_functions_isolated = true;
	}
}

/* 7. superglobals ------------------------------------------------------------------------ */

/* $_ENV is shared: applications fill it while booting */
static const char *const php_request_superglobals[] = {"_GET", "_POST", "_COOKIE", "_SERVER", "_FILES", "_REQUEST", "_SESSION"};

#define PHP_REQUEST_SUPERGLOBALS (sizeof(php_request_superglobals) / sizeof(php_request_superglobals[0]))

typedef struct {
	zval superglobals[PHP_REQUEST_SUPERGLOBALS];
	zval http_globals[NUM_TRACK_VARS];
} php_request_superglobals_state;

static void php_request_superglobals_suspend(void *state)
{
	php_request_superglobals_state *saved = state;

	for (size_t i = 0; i < PHP_REQUEST_SUPERGLOBALS; i++) {
		const char *name = php_request_superglobals[i];
		zval *value = zend_hash_str_find(&EG(symbol_table), name, strlen(name));

		ZVAL_UNDEF(&saved->superglobals[i]);
		if (value) {
			ZVAL_COPY(&saved->superglobals[i], value);
			zend_hash_str_del(&EG(symbol_table), name, strlen(name));
		}
	}
	for (int i = 0; i < NUM_TRACK_VARS; i++) {
		ZVAL_UNDEF(&saved->http_globals[i]);
		if (i != TRACK_VARS_ENV) {
			ZVAL_COPY_VALUE(&saved->http_globals[i], &PG(http_globals)[i]);
			ZVAL_UNDEF(&PG(http_globals)[i]);
		}
	}
}

static void php_request_superglobals_resume(const void *state)
{
	php_request_superglobals_state *saved = (php_request_superglobals_state *) state;

	for (size_t i = 0; i < PHP_REQUEST_SUPERGLOBALS; i++) {
		if (!Z_ISUNDEF(saved->superglobals[i])) {
			zend_hash_str_update(&EG(symbol_table), php_request_superglobals[i],
				strlen(php_request_superglobals[i]), &saved->superglobals[i]);
		}
	}
	for (int i = 0; i < NUM_TRACK_VARS; i++) {
		if (i != TRACK_VARS_ENV) {
			zval_ptr_dtor_nogc(&PG(http_globals)[i]);
			ZVAL_COPY_VALUE(&PG(http_globals)[i], &saved->http_globals[i]);
		}
	}
}

/* 6. global variables ----------------------------------------------------------------------
 *
 * A request that is ready gets its own table of global variables: a copy of the
 * worker script's, so it reads what the script set up while booting, and what it
 * writes through $GLOBALS or `global` reaches neither the script nor another
 * request. EG(symbol_table) is embedded in the executor globals and its address is
 * kept by the script's top-level frame, so the tables are moved in and out of it
 * by value. */

/* The worker script's own table while a request that has a table of its own runs;
 * NULL while EG(symbol_table) is the script's. Per thread. */
ZEND_TLS HashTable *php_request_script_globals = NULL;

typedef struct {
	/* the request's own table, NULL if the request had none yet */
	HashTable *globals;
} php_request_globals_state;

static HashTable *php_request_globals_take(void)
{
	HashTable *table = emalloc(sizeof(HashTable));

	memcpy(table, &EG(symbol_table), sizeof(HashTable));
	return table;
}

static void php_request_globals_put(HashTable *table)
{
	memcpy(&EG(symbol_table), table, sizeof(HashTable));
	efree(table);
}

static void php_request_globals_init_empty(uint32_t size)
{
	zend_hash_init(&EG(symbol_table), size, NULL, ZVAL_PTR_DTOR, 0);
	zend_hash_real_init_mixed(&EG(symbol_table));
}

static void php_request_globals_ready(void)
{
	if (php_request_script_globals != NULL) {
		return;
	}

	HashTable *script = php_request_globals_take();
	zend_string *key;
	zend_ulong index;
	zval *value;

	php_request_globals_init_empty(zend_hash_num_elements(script));
	/* the variables of the script's top-level code are its CVs (IS_INDIRECT), and a
	 * reference would let a write through it reach the script: the copy holds
	 * values. Objects stay shared, as everything the script holds is. */
	ZEND_HASH_FOREACH_KEY_VAL(script, index, key, value) {
		if (Z_TYPE_P(value) == IS_INDIRECT) {
			value = Z_INDIRECT_P(value);
			if (Z_TYPE_P(value) == IS_UNDEF) {
				continue;
			}
		}

		ZVAL_DEREF(value);
		Z_TRY_ADDREF_P(value);
		if (key) {
			zend_hash_add_new(&EG(symbol_table), key, value);
		} else {
			zend_hash_index_add_new(&EG(symbol_table), index, value);
		}
	} ZEND_HASH_FOREACH_END();

	/* The superglobals imported for the request are the request's. The script keeps
	 * their names: php_worker_import_superglobals() builds a superglobal that is
	 * compiled on first use ($_REQUEST) only when its name is in the table. */
	for (size_t i = 0; i < PHP_REQUEST_SUPERGLOBALS; i++) {
		zval *superglobal = zend_hash_str_find(script, php_request_superglobals[i],
			strlen(php_request_superglobals[i]));

		if (superglobal) {
			zval_ptr_dtor(superglobal);
			ZVAL_EMPTY_ARRAY(superglobal);
		}
	}

	php_request_script_globals = script;
}

static void php_request_globals_suspend(void *state)
{
	php_request_globals_state *saved = state;

	saved->globals = NULL;
	if (php_request_script_globals != NULL) {
		saved->globals = php_request_globals_take();
		php_request_globals_put(php_request_script_globals);
		php_request_script_globals = NULL;
	}
}

static void php_request_globals_resume(const void *state)
{
	const php_request_globals_state *saved = state;

	if (saved->globals != NULL) {
		php_request_script_globals = php_request_globals_take();
		php_request_globals_put(saved->globals);
	}
}

/* Tables of requests that will never run again, freed by php_request_state_release()
 * once the engine shutdown has run every destructor: no user code runs while the
 * worker script dies or after. Per thread, in the memory of the engine request. */
ZEND_TLS HashTable **php_request_dropped_globals = NULL;
ZEND_TLS uint32_t php_request_dropped_count = 0;

static void php_request_globals_drop(HashTable *table)
{
	php_request_dropped_globals = erealloc(php_request_dropped_globals,
		(php_request_dropped_count + 1) * sizeof(HashTable *));
	php_request_dropped_globals[php_request_dropped_count++] = table;
}

PHPAPI void php_request_state_release(void)
{
	for (uint32_t i = 0; i < php_request_dropped_count; i++) {
		zend_hash_destroy(php_request_dropped_globals[i]);
		efree(php_request_dropped_globals[i]);
	}

	if (php_request_dropped_globals != NULL) {
		efree(php_request_dropped_globals);
	}
	php_request_dropped_globals = NULL;
	php_request_dropped_count = 0;
}

static int php_request_globals_call_destructor(zval *value)
{
	if (Z_TYPE_P(value) == IS_INDIRECT) {
		value = Z_INDIRECT_P(value);
	}

	return Z_TYPE_P(value) == IS_OBJECT && Z_REFCOUNT_P(value) == 1 ? ZEND_HASH_APPLY_REMOVE : ZEND_HASH_APPLY_KEEP;
}

/* Empties the request's table while it is EG(symbol_table), as the engine shutdown
 * does: the objects only the table holds first, last added first, then the rest.
 * A destructor sees the request's globals, and what it writes is the request's
 * too. A destructor may give way to another request: the tables are swapped by
 * value, and this one is back in place when it goes on. */
static bool php_request_globals_empty_in_place(void)
{
	uint32_t symbols;

	do {
		symbols = zend_hash_num_elements(&EG(symbol_table));
		zend_hash_reverse_apply(&EG(symbol_table), php_request_globals_call_destructor);
	} while (symbols != zend_hash_num_elements(&EG(symbol_table)));

	/* a destructor that writes a global again, round after round, is cut off */
	for (int round = 0; round < 8 && zend_hash_num_elements(&EG(symbol_table)) > 0; round++) {
		/* the table is read again after each delete: a destructor may have grown it */
		for (uint32_t idx = EG(symbol_table).nNumUsed; idx-- > 0;) {
			if (idx < EG(symbol_table).nNumUsed && Z_TYPE(EG(symbol_table).arData[idx].val) != IS_UNDEF) {
				zend_hash_del_bucket(&EG(symbol_table), EG(symbol_table).arData + idx);
			}
		}
	}

	return zend_hash_num_elements(&EG(symbol_table)) == 0;
}

static void php_request_globals_reset(php_request_reset_phase phase, bool others_running)
{
	(void) others_running;

	if (phase != PHP_REQUEST_RESET_END || php_request_script_globals == NULL) {
		return;
	}

	bool emptied = false;

	zend_try {
		emptied = php_request_globals_empty_in_place();
	} zend_end_try();

	/* the script's table comes back whatever a destructor did; what is left of the
	 * request's goes with the script, without running more of its code */
	HashTable *request = php_request_globals_take();

	php_request_globals_put(php_request_script_globals);
	php_request_script_globals = NULL;
	if (emptied) {
		zend_hash_destroy(request);
		efree(request);
	} else {
		php_request_globals_drop(request);
	}
}

static void php_request_globals_discard(void *state)
{
	php_request_globals_state *saved = state;

	if (saved->globals != NULL) {
		php_request_globals_drop(saved->globals);
		saved->globals = NULL;
	}
}

PHPAPI void php_request_state_abandon(void)
{
	if (php_request_script_globals == NULL) {
		return;
	}

	php_request_globals_drop(php_request_globals_take());
	php_request_globals_put(php_request_script_globals);
	php_request_script_globals = NULL;
}

/* 8. connection status and exit status ------------------------------------------------------- */

typedef struct {
	int connection_status;
	int header_is_being_sent;
	int exit_status;
} php_request_fields_state;

static void php_request_fields_suspend(void *state)
{
	php_request_fields_state *saved = state;

	saved->connection_status = PG(connection_status);
	saved->header_is_being_sent = PG(header_is_being_sent);
	saved->exit_status = EG(exit_status);
	PG(connection_status) = PHP_CONNECTION_NORMAL;
	PG(header_is_being_sent) = 0;
	EG(exit_status) = 0;
}

static void php_request_fields_resume(const void *state)
{
	const php_request_fields_state *saved = state;

	PG(connection_status) = saved->connection_status;
	PG(header_is_being_sent) = saved->header_is_being_sent;
	EG(exit_status) = saved->exit_status;
}

/* 9. error_get_last() ----------------------------------------------------------------------- */

typedef struct {
	zend_string *message;
	zend_string *file;
	int type;
	int lineno;
} php_request_last_error_state;

static void php_request_last_error_suspend(void *state)
{
	php_request_last_error_state *saved = state;

	saved->message = PG(last_error_message);
	saved->file = PG(last_error_file);
	saved->type = PG(last_error_type);
	saved->lineno = PG(last_error_lineno);
	PG(last_error_message) = NULL;
	PG(last_error_file) = NULL;
	PG(last_error_type) = 0;
	PG(last_error_lineno) = 0;
}

static void php_request_last_error_resume(const void *state)
{
	const php_request_last_error_state *saved = state;

	if (PG(last_error_message)) {
		zend_string_release(PG(last_error_message));
	}
	if (PG(last_error_file)) {
		zend_string_release(PG(last_error_file));
	}
	PG(last_error_message) = saved->message;
	PG(last_error_file) = saved->file;
	PG(last_error_type) = saved->type;
	PG(last_error_lineno) = saved->lineno;
}

static const php_request_state_ops php_request_core_ops[] = {
	{
		.name = "core.sapi",
		/* scope: headers, response code and request info describe the one response of the request */
		.scope = PHP_REQUEST_STATE_SCOPE_REQUEST,
		.description = "SAPI globals: request info, headers sent and to send, response code, the server context",
		.size = sizeof(sapi_globals_struct),
		.suspend = php_request_sapi_suspend,
		.resume = php_request_sapi_resume,
	},
	{
		.name = "core.ini",
		/* scope: ini_set() overrides are made by a flow and could be seen by that flow only */
		.scope = PHP_REQUEST_STATE_SCOPE_CONTEXT,
		.description = "ini_set() values, with what depends on them (mbstring.language, intl.default_locale, session.*)",
		.size = sizeof(php_request_ini_state),
		.suspend = php_request_ini_suspend,
		.resume = php_request_ini_resume,
	},
	{
		.name = "core.handlers",
		/* scope: error and exception handlers are installed by one flow and wrap its calls */
		.scope = PHP_REQUEST_STATE_SCOPE_CONTEXT,
		.description = "set_error_handler() and set_exception_handler(), and their stacks",
		.size = sizeof(php_request_handlers),
		.suspend = php_request_handlers_suspend,
		.resume = php_request_handlers_resume,
		.reset = php_request_handlers_reset,
	},
	{
		.name = "core.shutdown_functions",
		/* scope: they run when the whole request ends, not when a flow does */
		.scope = PHP_REQUEST_STATE_SCOPE_REQUEST,
		.description = "register_shutdown_function()",
		.size = sizeof(php_request_shutdown_state),
		.suspend = php_request_shutdown_suspend,
		.resume = php_request_shutdown_resume,
	},
	{
		.name = "core.globals",
		/* scope: global variables are shared by every flow of the request */
		.scope = PHP_REQUEST_STATE_SCOPE_REQUEST,
		.description = "global variables: $GLOBALS and `global`, a copy of the worker script's per request",
		.size = sizeof(php_request_globals_state),
		.suspend = php_request_globals_suspend,
		.resume = php_request_globals_resume,
		.reset = php_request_globals_reset,
		.ready = php_request_globals_ready,
		.discard = php_request_globals_discard,
	},
	{
		.name = "core.superglobals",
		/* scope: $_GET, $_POST, $_SERVER, $_SESSION and the body are the input of the whole request */
		.scope = PHP_REQUEST_STATE_SCOPE_REQUEST,
		.description = "$_GET, $_POST, $_COOKIE, $_FILES, $_SERVER, $_REQUEST, $_SESSION, the php://input body",
		.size = sizeof(php_request_superglobals_state),
		.suspend = php_request_superglobals_suspend,
		.resume = php_request_superglobals_resume,
	},
	{
		.name = "core.request",
		/* scope: connection status and exit status are those of the whole request */
		.scope = PHP_REQUEST_STATE_SCOPE_REQUEST,
		.description = "connection status, headers being sent, exit status",
		.size = sizeof(php_request_fields_state),
		.suspend = php_request_fields_suspend,
		.resume = php_request_fields_resume,
	},
	{
		.name = "core.last_error",
		/* scope: error_get_last() is the error of what a flow just did */
		.scope = PHP_REQUEST_STATE_SCOPE_CONTEXT,
		.description = "error_get_last()",
		.size = sizeof(php_request_last_error_state),
		.suspend = php_request_last_error_suspend,
		.resume = php_request_last_error_resume,
	},
	{
		.name = "core.env",
		/* scope: $_ENV is the same for every flow of the request */
		.scope = PHP_REQUEST_STATE_SCOPE_REQUEST,
		.description = "$_ENV: filled while the script boots, then shared",
		.flags = PHP_REQUEST_STATE_SHARED,
	},
	{
		.name = "core.statics",
		/* scope: classes, constants and statics are one program shared by every flow */
		.scope = PHP_REQUEST_STATE_SCOPE_REQUEST,
		.description = "functions, classes, interfaces, enums, define()/const constants, static properties and variables, include_once tracking, objects held by the script",
		.flags = PHP_REQUEST_STATE_SHARED,
	},
	{
		.name = "core.persistent",
		/* scope: persistent resources belong to the process and are shared by every flow */
		.scope = PHP_REQUEST_STATE_SCOPE_REQUEST,
		.description = "persistent connections and other persistent resources",
		.flags = PHP_REQUEST_STATE_SHARED,
	},
};

void php_request_context_startup(void)
{
	for (size_t i = 0; i < sizeof(php_request_core_ops) / sizeof(php_request_core_ops[0]); i++) {
		php_request_state_register(&php_request_core_ops[i]);
		if (i == 0) {
			/* second, after the SAPI globals: see the order above */
			php_request_state_register(&php_output_state_ops);
		}
	}
}

void php_request_context_shutdown(void)
{
	php_request_entry_count = 0;
	php_request_entry_capacity = 0;
	php_request_state_bytes = 0;
	free(php_request_entries);
	php_request_entries = NULL;
}
