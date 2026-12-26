/*
  +----------------------------------------------------------------------+
  | Copyright (c) The PHP Group                                          |
  +----------------------------------------------------------------------+
  | This source file is subject to version 3.01 of the PHP license,      |
  | that is bundled with this package in the file LICENSE, and is        |
  | available through the world-wide-web at the following url:           |
  | https://www.php.net/license/3_01.txt                                 |
  | If you did not receive a copy of the PHP license and are unable to   |
  | obtain it through the world-wide-web, please send a note to          |
  | license@php.net so we can mail you a copy immediately.               |
  +----------------------------------------------------------------------+
  | Author: Edmond                                                       |
  +----------------------------------------------------------------------+
*/

#include "php.h"
#include "pdo_pool.h"
#include "php_pdo_driver.h"
#include "php_pdo_int.h"
#include "Zend/zend_async_API.h"

/* Initialize pool subsystem */
void pdo_pool_init(void)
{
}

/* Shutdown pool subsystem */
void pdo_pool_shutdown(void)
{
}

/* Stable hash key for the current execution context. Main flow maps to 0
 * either way: the scheduler launch promotes it into the main coroutine, so
 * any coroutine-derived key would change mid-execution. Handle 0 is reserved
 * by the objects store, so no other coroutine can collide with it. */
static zend_always_inline zend_ulong pdo_pool_current_key(void)
{
	zend_coroutine_t *coro = ZEND_ASYNC_CURRENT_COROUTINE;

	if (coro == NULL || ZEND_COROUTINE_IS_MAIN(coro)) {
		return 0;
	}

	if (ZEND_ASYNC_EVENT_IS_ZEND_OBJ(&coro->event)) {
		return (zend_ulong)ZEND_ASYNC_EVENT_TO_OBJECT(&coro->event)->handle;
	}

	return ((uintptr_t)coro) >> ZEND_MM_ALIGNMENT_LOG2;
}

/*
 * Binding: long-lived association between a pool and one execution context
 * (a coroutine, or the main flow under key 0). Created on first acquire and
 * reused for every later acquire/release in that context. Freed when the
 * coroutine finalizes, or at pool destroy for the main flow.
 */
struct _pdo_pool_binding {
	zend_async_event_callback_t event;  /* Must be first for event callback cast */
	pdo_dbh_t *dbh;                     /* master PDO handle that owns the pool, NULL if pool destroyed */
	pdo_dbh_t *conn;                    /* active connection, NULL if released back to pool */
	zend_ulong coro_key;                /* key in pool_bindings */
	bool has_coro_callback;              /* true if registered with coroutine event */

	pdo_stmt_t  *last_failed_query_stmt;
	zend_object *last_failed_query_stmt_obj;

	pdo_error_type error_code;
};

static void pdo_pool_binding_release_query_stmt(pdo_pool_binding_t *binding)
{
	if (binding->last_failed_query_stmt_obj != NULL) {
		OBJ_RELEASE(binding->last_failed_query_stmt_obj);
		binding->last_failed_query_stmt_obj = NULL;
		binding->last_failed_query_stmt = NULL;
	}
}

static pdo_pool_binding_t *pdo_pool_current_binding(pdo_dbh_t *dbh)
{
	if (dbh->pool == NULL || dbh->pool_bindings == NULL) {
		return NULL;
	}

	return zend_hash_index_find_ptr(dbh->pool_bindings, pdo_pool_current_key());
}

/* Real transaction state: conn->in_txn only tracks beginTransaction(), and
 * drivers answer this from cached status without a round trip. */
static zend_always_inline bool pdo_pool_conn_in_transaction(pdo_dbh_t *conn)
{
	if (conn->methods != NULL && conn->methods->in_transaction != NULL) {
		return conn->methods->in_transaction(conn);
	}

	return conn->in_txn;
}

/* Break the ownership link between a pooled conn and its binding.
 * Must run before either side is freed or handed to someone else. */
static zend_always_inline void pdo_pool_detach_conn(pdo_dbh_t *conn)
{
	if (conn->owner_binding != NULL) {
		conn->owner_binding->conn = NULL;
		conn->owner_binding = NULL;
	}
}

PDO_API void pdo_pool_mark_broken(pdo_dbh_t *conn)
{
	if (conn == NULL || conn->conn_broken) {
		return;
	}

	conn->conn_broken = true;

	if (conn->pool != NULL) {
		pdo_dbh_t *template = (pdo_dbh_t *)conn->pool->user_data;
		if (template != NULL) {
			template->pool_liveness_generation++;
		}
	}
}

/* Return a pooled conn to the pool exactly once. Detaching first is what makes
 * this safe: the binding key can drift between acquire and release, so a
 * key-based lookup alone cannot be trusted to find the current owner. */
static void pdo_pool_release_conn(pdo_dbh_t *conn)
{
	zend_async_pool_t *pool = conn->pool;

	/* Releasing into a closed pool destroys the conn, which drops the slot's
	 * own pool reference — hold one here so the pool survives the call. */
	ZEND_ASYNC_EVENT_ADD_REF(&pool->event);

	pdo_pool_detach_conn(conn);

	zval conn_zval;
	ZVAL_PTR(&conn_zval, conn);
	ZEND_ASYNC_POOL_RELEASE(pool, &conn_zval);

	ZEND_ASYNC_EVENT_RELEASE(&pool->event);
}

PDO_API pdo_stmt_t *pdo_dbh_get_last_failed_query_stmt(pdo_dbh_t *dbh)
{
	if (dbh->pool == NULL) {
		return dbh->last_failed_query_stmt;
	}

	pdo_pool_binding_t *binding = pdo_pool_current_binding(dbh);

	return binding ? binding->last_failed_query_stmt : NULL;
}

PDO_API void pdo_dbh_set_last_failed_query_stmt(pdo_dbh_t *dbh, pdo_stmt_t *stmt, zend_object *obj)
{
	if (dbh->pool == NULL) {
		if (dbh->last_failed_query_stmt_obj != NULL) {
			OBJ_RELEASE(dbh->last_failed_query_stmt_obj);
		}

		dbh->last_failed_query_stmt = stmt;
		dbh->last_failed_query_stmt_obj = obj;

		return;
	}

	/* No binding (shouldn't happen — caller just acquired conn): silently
	 * skip the stash. We do NOT OBJ_RELEASE(obj) — caller still uses stmt. */
	pdo_pool_binding_t *binding = pdo_pool_current_binding(dbh);
	if (UNEXPECTED(binding == NULL)) {
		return;
	}

	if (binding->last_failed_query_stmt_obj != NULL) {
		OBJ_RELEASE(binding->last_failed_query_stmt_obj);
	}

	binding->last_failed_query_stmt = stmt;
	binding->last_failed_query_stmt_obj = obj;
}

PDO_API void pdo_dbh_release_last_failed_query_stmt(pdo_dbh_t *dbh)
{
	if (dbh->pool == NULL) {
		if (dbh->last_failed_query_stmt_obj != NULL) {
			OBJ_RELEASE(dbh->last_failed_query_stmt_obj);
			dbh->last_failed_query_stmt_obj = NULL;
			dbh->last_failed_query_stmt = NULL;
		}

		return;
	}

	pdo_pool_binding_t *binding = pdo_pool_current_binding(dbh);
	if (binding != NULL) {
		pdo_pool_binding_release_query_stmt(binding);
	}
}

PDO_API pdo_error_type *pdo_dbh_error_code(pdo_dbh_t *dbh)
{
	pdo_pool_binding_t *binding = pdo_pool_current_binding(dbh);
	if (binding != NULL) {
		return &binding->error_code;
	}

	return &dbh->error_code;
}

/*
 * Pool internal handlers
 */

/* Close driver connection and free the pooled dbh */
static void pdo_pool_free_conn(pdo_dbh_t *conn)
{
	if (conn->methods && conn->methods->closer) {
		conn->methods->closer(conn);
	}

	/* Drop the slot's reference on the pool (taken in pdo_pool_factory) */
	if (conn->pool != NULL) {
		ZEND_ASYNC_EVENT_RELEASE(&conn->pool->event);
		conn->pool = NULL;
	}

	if (conn->data_source) {
		efree((char *)conn->data_source);
	}
	if (conn->username) {
		efree(conn->username);
	}
	if (conn->password) {
		efree(conn->password);
	}

	efree(conn);
}

/* Replay template attributes onto a slot, which may predate the setAttribute
 * that recorded them. Rejections already reported themselves to userland. */
static void pdo_pool_apply_conn_attributes(const pdo_dbh_t *dbh, pdo_dbh_t *conn)
{
	if (dbh == NULL || dbh->pool_conn_attributes == NULL || conn->methods == NULL
		|| conn->methods->set_attribute == NULL) {
		return;
	}

	zend_ulong attr;
	zval *value;

	ZEND_HASH_FOREACH_NUM_KEY_VAL(dbh->pool_conn_attributes, attr, value) {
		conn->methods->set_attribute(conn, (zend_long)attr, value);
	} ZEND_HASH_FOREACH_END();
}

void pdo_pool_record_conn_attribute(pdo_dbh_t *dbh, zend_long attr, zval *value)
{
	if (dbh->pool == NULL) {
		return;
	}

	if (dbh->pool_conn_attributes == NULL) {
		dbh->pool_conn_attributes = emalloc(sizeof(HashTable));
		zend_hash_init(dbh->pool_conn_attributes, 8, NULL, ZVAL_PTR_DTOR, 0);
	}

	zval copy;
	ZVAL_COPY(&copy, value);
	zend_hash_index_update(dbh->pool_conn_attributes, (zend_ulong)attr, &copy);
}

/* Mark statements that leave session state behind. Coarse on purpose: a false
 * positive costs one reset, a false negative hands over a held lock. */
static bool pdo_pool_is_space(char c)
{
	return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

static bool pdo_pool_word_is(const char *word, size_t len, const char *kw)
{
	const size_t kw_len = strlen(kw);

	return len == kw_len && zend_binary_strncasecmp(word, len, kw, kw_len, kw_len) == 0;
}

/* Whether a CREATE (or, with event_only, an ALTER) defines a stored program,
 * whose body holds statement separators of its own. p is past the keyword.
 * The kind follows OR REPLACE, AGGREGATE and DEFINER = CURRENT_USER; a
 * DEFINER naming an account contains '@' and never gets here. */
static bool pdo_pool_defines_program(const char *p, const char *const end, bool event_only)
{
	while (p < end) {
		while (p < end && pdo_pool_is_space(*p)) {
			p++;
		}

		const char *const word = p;
		while (p < end && !pdo_pool_is_space(*p)) {
			p++;
		}
		const size_t len = (size_t)(p - word);

		if (pdo_pool_word_is(word, len, "EVENT")) {
			return true;
		}

		if (!event_only && (pdo_pool_word_is(word, len, "PROCEDURE") || pdo_pool_word_is(word, len, "FUNCTION")
				|| pdo_pool_word_is(word, len, "TRIGGER"))) {
			return true;
		}

		const bool prefix = pdo_pool_word_is(word, len, "OR") || pdo_pool_word_is(word, len, "REPLACE")
			|| pdo_pool_word_is(word, len, "AGGREGATE") || (len > 0 && word[0] == '=')
			|| (len >= 7 && zend_binary_strncasecmp(word, 7, "DEFINER", 7, 7) == 0)
			|| (len >= 12 && zend_binary_strncasecmp(word, 12, "CURRENT_USER", 12, 12) == 0);
		if (!prefix) {
			return false;
		}
	}

	return false;
}

static bool pdo_pool_has_word(const char *p, const char *const end, const char *kw)
{
	while (p < end) {
		while (p < end && !isalnum((unsigned char)*p) && *p != '_') {
			p++;
		}

		const char *const word = p;
		while (p < end && (isalnum((unsigned char)*p) || *p == '_')) {
			p++;
		}

		if (p > word && pdo_pool_word_is(word, (size_t)(p - word), kw)) {
			return true;
		}
	}

	return false;
}

/* What only PostgreSQL keeps in a session. Literals and comments are searched
 * too: a word found there costs a reconnect. p is at the first keyword. */
static bool pdo_pool_pgsql_is_stateful(const char *p, const char *const end)
{
	const size_t left = (size_t)(end - p);

	if (left >= 6 && zend_binary_strncasecmp(p, 6, "LISTEN", 6, 6) == 0) {
		return true;
	}

	if (left >= 6 && zend_binary_strncasecmp(p, 6, "CREATE", 6, 6) == 0
		&& pdo_pool_has_word(p, end, "TEMP")) {
		return true;
	}

	/* The _xact_ locks are not here: they end with the transaction. DDL is not
	 * exempt, because CREATE TABLE ... AS runs its query. */
	static const char *const functions[] = {
		"set_config",
		"pg_advisory_lock", "pg_advisory_lock_shared",
		"pg_try_advisory_lock", "pg_try_advisory_lock_shared",
	};

	for (size_t i = 0; i < sizeof(functions) / sizeof(functions[0]); i++) {
		if (pdo_pool_has_word(p, end, functions[i])) {
			return true;
		}
	}

	return false;
}

void pdo_pool_note_statement(pdo_dbh_t *conn, const zend_string *sql)
{
	if (conn == NULL || conn->pool == NULL || conn->pool_session_dirty) {
		return;
	}

	const char *p = ZSTR_VAL(sql);
	const char *const end = p + ZSTR_LEN(sql);
	const bool is_pgsql = strcmp(conn->driver->driver_name, "pgsql") == 0;

	/* Skip whitespace and comments so the tests below see the first token. */
	while (p < end) {
		if (*p == ' ' || *p == '\t' || *p == '\n' || *p == '\r') {
			p++;
			continue;
		}

		if (*p == '#' || (*p == '-' && end - p >= 2 && p[1] == '-')) {
			const char *const nl = memchr(p, '\n', (size_t)(end - p));
			if (nl == NULL) {
				return;
			}
			p = nl + 1;
			continue;
		}

		if (*p == '/' && end - p >= 2 && p[1] == '*') {
			/* Versioned comments are executed, both spellings of them. */
			if ((end - p >= 3 && p[2] == '!')
				|| (end - p >= 4 && (p[2] == 'M' || p[2] == 'm') && p[3] == '!')) {
				conn->pool_session_dirty = true;
				return;
			}

			/* PostgreSQL nests block comments, the others end at the first closer. */
			const char *scan = p + 2;
			uint32_t depth = 1;
			while (depth > 0 && scan + 1 < end) {
				if (scan[0] == '*' && scan[1] == '/') {
					depth--;
					scan += 2;
				} else if (is_pgsql && scan[0] == '/' && scan[1] == '*') {
					depth++;
					scan += 2;
				} else {
					scan++;
				}
			}
			if (depth > 0) {
				/* Unterminated: whatever it hides cannot be classified. */
				conn->pool_session_dirty = true;
				return;
			}
			p = scan;
			continue;
		}

		break;
	}

	const size_t left = (size_t)(end - p);

	/* User variables: MySQL has no SET LOCAL, so these carry request context. */
	if (memchr(p, '@', left) != NULL) {
		conn->pool_session_dirty = true;
		return;
	}

	if (is_pgsql && pdo_pool_pgsql_is_stateful(p, end)) {
		conn->pool_session_dirty = true;
		return;
	}

	/* Session settings, schema, locks and named server-side state. A lock is
	 * the worst: a ping still succeeds, so the pool would never evict it. */
	static const struct { const char *kw; size_t len; } stateful[] = {
		{ "SET",       3 }, { "USE",      3 }, { "LOCK",     4 },
		{ "UNLOCK",    6 }, { "FLUSH",    5 }, { "HANDLER",  7 },
		{ "PREPARE",   7 }, { "DEALLOCATE", 10 }, { "XA",     2 },
		/* A stored program's body is not ours to read. */
		{ "CALL",      4 }, { "DO",       2 },
	};

	for (size_t i = 0; i < sizeof(stateful) / sizeof(stateful[0]); i++) {
		if (left >= stateful[i].len
			&& zend_binary_strncasecmp(p, stateful[i].len, stateful[i].kw, stateful[i].len, stateful[i].len) == 0) {
			conn->pool_session_dirty = true;
			return;
		}
	}

	/* Temporary tables are not listed in information_schema. */
	if (left >= 6 && zend_binary_strncasecmp(p, 6, "CREATE", 6, 6) == 0
		&& zend_memnistr(p, "TEMPORARY", sizeof("TEMPORARY") - 1, end) != NULL) {
		conn->pool_session_dirty = true;
		return;
	}

	/* A function call, so it can sit anywhere in an expression -- except in
	 * DDL, which stores the body rather than running it. Marking there would
	 * pin the slot to a CREATE PROCEDURE that merely mentions a lock. */
	static const struct { const char *kw; size_t len; } ddl[] = {
		{ "CREATE", 6 }, { "DROP", 4 }, { "ALTER", 5 },
	};

	bool is_ddl = false;
	for (size_t i = 0; i < sizeof(ddl) / sizeof(ddl[0]); i++) {
		if (left >= ddl[i].len
			&& zend_binary_strncasecmp(p, ddl[i].len, ddl[i].kw, ddl[i].len, ddl[i].len) == 0) {
			/* A stored program's body has its own separators, so where the
			 * statement ends cannot be told: the split below would pin the
			 * slot to every multi-statement CREATE PROCEDURE. */
			if (i != 1 && pdo_pool_defines_program(p + ddl[i].len, end, i == 2)) {
				return;
			}
			is_ddl = true;
			break;
		}
	}

	if (!is_ddl && zend_memnistr(p, "GET_LOCK", sizeof("GET_LOCK") - 1, end) != NULL) {
		conn->pool_session_dirty = true;
		return;
	}

	/* Only the first statement was classified, and multi-statement is on by
	 * default. A ';' in a literal costs a reset that was not needed. */
	const char *const semi = memchr(p, ';', (size_t)(end - p));
	if (semi != NULL) {
		for (const char *rest = semi + 1; rest < end; rest++) {
			if (*rest != ' ' && *rest != '\t' && *rest != '\n' && *rest != '\r') {
				conn->pool_session_dirty = true;
				return;
			}
		}
	}
}

typedef enum {
	PDO_POOL_INIT_SQL_OK,
	PDO_POOL_INIT_SQL_FAILED,       /* the driver's error is on the slot */
	PDO_POOL_INIT_SQL_TXN_LEFT_OPEN,
	PDO_POOL_INIT_SQL_POOL_CLOSED,
} pdo_pool_init_sql_result;

static pdo_pool_init_sql_result pdo_pool_exec_init_sql(pdo_dbh_t *conn)
{
	zend_async_pool_t *const pool = conn->pool;

	if (pool == NULL) {
		return PDO_POOL_INIT_SQL_OK;
	}

	/* The PDO object went while the connect suspended. */
	const pdo_dbh_t *const template_dbh = (const pdo_dbh_t *)pool->user_data;
	if (template_dbh == NULL || ZEND_ASYNC_EVENT_IS_CLOSED(&pool->event)) {
		return PDO_POOL_INIT_SQL_POOL_CLOSED;
	}

	if (template_dbh->pool_init_sql == NULL) {
		return PDO_POOL_INIT_SQL_OK;
	}

	if (UNEXPECTED(conn->methods == NULL || conn->methods->doer == NULL)) {
		return PDO_POOL_INIT_SQL_FAILED;
	}

	/* A statement may suspend, and the PDO object may be destroyed meanwhile:
	 * the list must outlive it, and a closed pool wants no more slots. */
	zend_array *const init_sql = template_dbh->pool_init_sql;
	GC_ADDREF(init_sql);

	pdo_pool_init_sql_result result = PDO_POOL_INIT_SQL_OK;
	zval *sql;

	ZEND_HASH_PACKED_FOREACH_VAL(init_sql, sql) {
		/* The doer, not PDO::exec(): this is the slot's baseline, not a
		 * coroutine's change, so the slot must not be marked dirty. */
		if (conn->methods->doer(conn, Z_STR_P(sql)) < 0) {
			result = PDO_POOL_INIT_SQL_FAILED;
			break;
		}

		/* A cancellation that arrived while the statement ran: the slot is
		 * half configured, and nothing more may run under the exception. */
		if (UNEXPECTED(EG(exception) != NULL)) {
			result = PDO_POOL_INIT_SQL_FAILED;
			break;
		}

		if (ZEND_ASYNC_EVENT_IS_CLOSED(&pool->event)) {
			result = PDO_POOL_INIT_SQL_POOL_CLOSED;
			break;
		}
	} ZEND_HASH_FOREACH_END();

	zend_array_release(init_sql);

	/* Every coroutine handed this slot would run inside that transaction. */
	if (result == PDO_POOL_INIT_SQL_OK && pdo_pool_conn_in_transaction(conn)) {
		result = PDO_POOL_INIT_SQL_TXN_LEFT_OPEN;
	}

	return result;
}

PDO_API bool pdo_pool_run_init_sql(pdo_dbh_t *conn)
{
	return pdo_pool_exec_init_sql(conn) == PDO_POOL_INIT_SQL_OK;
}

/* Raise why a new slot failed its init SQL, before it is discarded, so the
 * acquire that wanted it can report the reason. */
static void pdo_pool_throw_init_sql_error(pdo_dbh_t *conn, pdo_pool_init_sql_result result)
{
	pdo_error_type sqlstate = "HY000";

	if (result == PDO_POOL_INIT_SQL_POOL_CLOSED) {
		return;
	}

	if (result == PDO_POOL_INIT_SQL_TXN_LEFT_OPEN) {
		pdo_throw_exception(0, "PDO::ATTR_POOL_INIT_SQL left a transaction open", &sqlstate);
		return;
	}

	zend_long native_code = 0;
	const char *message = "PDO::ATTR_POOL_INIT_SQL failed";
	zval info;

	/* The layout pdo_handle_error() reads: SQLSTATE, then what the driver appends. */
	array_init(&info);
	add_next_index_string(&info, conn->error_code);

	if (conn->methods != NULL && conn->methods->fetch_err != NULL) {
		conn->methods->fetch_err(conn, NULL, &info);

		const zval *const code = zend_hash_index_find(Z_ARRVAL(info), 1);
		if (code != NULL && Z_TYPE_P(code) == IS_LONG) {
			native_code = Z_LVAL_P(code);
		}

		const zval *const text = zend_hash_index_find(Z_ARRVAL(info), 2);
		if (text != NULL && Z_TYPE_P(text) == IS_STRING) {
			message = Z_STRVAL_P(text);
		}
	}

	pdo_throw_exception((unsigned int)native_code, (char *)message, &conn->error_code);
	zval_ptr_dtor(&info);
}

/* Factory: creates a new driver connection */
static bool pdo_pool_factory(zend_async_pool_t *pool, zval *result)
{
	const pdo_dbh_t *dbh = (const pdo_dbh_t *)pool->user_data;

	if (UNEXPECTED(dbh == NULL || dbh->driver == NULL)) {
		return false;
	}

	const uint64_t generation = dbh->pool_liveness_generation;

	/* Allocate new dbh structure for the pooled connection */
	pdo_dbh_t *conn = ecalloc(1, sizeof(pdo_dbh_t));

	/* Only fields the driver factory actually reads */
	conn->driver = dbh->driver;
	conn->auto_commit = dbh->auto_commit;
	memcpy(conn->error_code, PDO_ERR_NONE, sizeof(pdo_error_type));

	/* Copy template strings — drivers may mutate, reallocate, or overwrite
	 * these fields during factory (e.g. PgSQL replaces ';' with ' ',
	 * MySQL allocates username from DSN, ODBC rebuilds the whole string). */
	conn->data_source = estrdup(dbh->data_source);
	conn->data_source_len = dbh->data_source_len;
	conn->username = dbh->username ? estrdup(dbh->username) : NULL;
	conn->password = dbh->password ? estrdup(dbh->password) : NULL;

	/* Expose owning pool to driver factory so it can recognize pool-slot
	 * context and reach the template via pool->user_data. Drivers that need
	 * per-template auxiliary state (e.g. SQLite UDF registry) read it here.
	 * The slot keeps a reference so statements can release through it even
	 * after the PDO handle is gone; released in pdo_pool_free_conn. */
	conn->pool = pool;
	ZEND_ASYNC_EVENT_ADD_REF(&pool->event);

	/* Configure a pooled connection like a direct one, TLS included. */
	zval *const options = Z_TYPE(dbh->pool_driver_options) == IS_ARRAY
		? (zval *) &dbh->pool_driver_options
		: NULL;

	/* Call driver factory to create actual connection */
	if (UNEXPECTED(!dbh->driver->db_handle_factory(conn, options))) {
		pdo_pool_free_conn(conn);
		return false;
	}

	/* The connect may have suspended, and the PDO object may be gone. */
	dbh = (const pdo_dbh_t *)pool->user_data;
	pdo_pool_apply_conn_attributes(dbh, conn);
	/* Stamped with the generation read before the connect: a failure during
	 * the connect leaves the slot stale and probed once on its next acquire. */
	conn->pool_verified_generation = generation;

	/* After the driver's own init commands, so these win where they overlap. */
	const pdo_pool_init_sql_result init_sql_result = pdo_pool_exec_init_sql(conn);
	if (UNEXPECTED(init_sql_result != PDO_POOL_INIT_SQL_OK)) {
		pdo_pool_throw_init_sql_error(conn, init_sql_result);
		pdo_pool_free_conn(conn);
		return false;
	}

	/* Driver owns driver_data now — free credential copies */
	if (conn->data_source) { efree((char *)conn->data_source); conn->data_source = NULL; }
	if (conn->username) { efree(conn->username); conn->username = NULL; }
	if (conn->password) { efree(conn->password); conn->password = NULL; }

	ZVAL_PTR(result, conn);
	return true;
}

/* Destructor: closes a connection */
static void pdo_pool_destructor(zend_async_pool_t *pool, zval *resource)
{
	pdo_dbh_t *const conn = Z_PTR_P(resource);

	if (UNEXPECTED(conn == NULL)) {
		return;
	}

	/* Drop any binding still pointing here so it cannot reach freed memory */
	pdo_pool_detach_conn(conn);

	pdo_pool_free_conn(conn);
}

/* Healthcheck: verifies connection is still alive */
static bool pdo_pool_healthcheck(zend_async_pool_t *pool, zval *resource)
{
	pdo_dbh_t *const conn = Z_PTR_P(resource);

	if (UNEXPECTED(conn == NULL || conn->methods == NULL)) {
		return false;
	}

	const pdo_dbh_t *const template = (const pdo_dbh_t *)pool->user_data;
	const uint64_t generation = template != NULL ? template->pool_liveness_generation : 0;

	if (conn->methods->check_liveness && conn->methods->check_liveness(conn) != SUCCESS) {
		pdo_pool_mark_broken(conn);
		return false;
	}

	conn->pool_verified_generation = generation;
	return true;
}

/* Before acquire: forwards to driver pool_before_acquire if set. */
static bool pdo_pool_before_acquire(zend_async_pool_t *pool, zval *resource)
{
	pdo_dbh_t *const conn = Z_PTR_P(resource);

	if (UNEXPECTED(conn == NULL || conn->methods == NULL)) {
		return false;
	}

	const pdo_dbh_t *const template = (const pdo_dbh_t *)pool->user_data;
	const uint64_t generation = template != NULL ? template->pool_liveness_generation : 0;
	const bool stale = conn->pool_verified_generation != generation;
	const bool was_dirty = conn->pool_session_dirty;

	if (conn->methods->pool_before_acquire && !conn->methods->pool_before_acquire(conn)) {
		return false;
	}

	/* Drivers with no cleanup hook land here: destroy rather than hand over. */
	if (conn->pool_session_dirty) {
		return false;
	}

	/* A dirty slot was just exercised by its driver's reset: alive, and no
	 * second round trip is needed. Otherwise a stale slot is probed once; the
	 * generation was read before the probe, so a parallel failure leaves it
	 * stale for the next acquire instead of stamping it with an unseen bump. */
	if (stale) {
		if (!was_dirty && conn->methods->check_liveness
			&& conn->methods->check_liveness(conn) != SUCCESS) {
			return false;
		}

		conn->pool_verified_generation = generation;
	}

	/* This slot may predate the setAttribute() calls recorded on the template. */
	pdo_pool_apply_conn_attributes((const pdo_dbh_t *)pool->user_data, conn);

	return true;
}

/* Before release: cleanup connection state.
 * Returns false if connection is broken — pool will destroy it. */
static bool pdo_pool_before_release(zend_async_pool_t *pool, zval *resource)
{
	pdo_dbh_t *const conn = Z_PTR_P(resource);

	if (UNEXPECTED(conn == NULL)) {
		return false;
	}

	/* Broken connection — must not return to pool */
	if (conn->conn_broken) {
		return false;
	}

	/* Ask the driver, not our flag: raw SQL and autocommit=0 open transactions
	 * beginTransaction() never sees. */
	if (conn->methods != NULL) {
		if (pdo_pool_conn_in_transaction(conn)) {
			/* A slot whose transaction cannot be closed is destroyed: closing
			 * the connection makes the server roll it back. A dead connection,
			 * a live one refusing ROLLBACK (2014, XA) and completion_type =
			 * CHAIN, which opens the next transaction, all end here. */
			if (conn->methods->rollback == NULL || !conn->methods->rollback(conn)) {
				return false;
			}

			/* Without a driver hook pdo_pool_conn_in_transaction() reads this flag. */
			conn->in_txn = false;

			if (pdo_pool_conn_in_transaction(conn)) {
				return false;
			}
		}

		conn->in_txn = false;
	}

	/* Driver-specific per-slot cleanup (e.g. de-register personal UDFs).
	 * Runs after rollback so transaction state is consistent. */
	if (conn->methods && conn->methods->pool_before_release) {
		if (!conn->methods->pool_before_release(conn)) {
			return false;
		}
	}

	/* Clear error state so the next coroutine starts clean */
	memcpy(conn->error_code, PDO_ERR_NONE, sizeof(pdo_error_type));

	return true;
}

/*
 * Binding callbacks — registered once per coroutine per pool.
 */

/* Dispose: free the binding when the coroutine event cleans up callbacks */
static void pdo_pool_binding_dispose(
	zend_async_event_callback_t *callback,
	zend_async_event_t *event
) {
	efree(callback);
}

/* Callback: called when the coroutine finalizes.
 * If the connection was not returned to the pool, return it now. */
static void pdo_pool_binding_on_coroutine_finish(
	zend_async_event_t *event,
	zend_async_event_callback_t *callback,
	void *result,
	zend_object *exception
) {
	pdo_pool_binding_t *binding = (pdo_pool_binding_t *)callback;

	/* Pool already destroyed — nothing to do */
	if (binding->dbh == NULL) {
		return;
	}

	pdo_pool_binding_release_query_stmt(binding);

	/* After a fatal error the statements of the calls that it has cut off are never freed, and the
	 * conn may be in the middle of their results. Without this the pool would lose it for good. */
	if (binding->conn != NULL && ZEND_COROUTINE_IS_CUT_OFF((zend_coroutine_t *) event)) {
		pdo_pool_close_statements(binding->conn);
	}

	/* Either way the conn must stop pointing here: the framework efrees this
	 * binding via dispose() as soon as this callback returns. */
	if (binding->conn != NULL) {
		if (binding->conn->pool_slot_refcount == 0) {
			pdo_pool_release_conn(binding->conn);
		} else {
			pdo_pool_detach_conn(binding->conn);
		}
	}

	/* The release above can suspend; the PDO may be gone by now. */
	if (binding->dbh == NULL) {
		return;
	}

	/* Remove binding from pool_bindings */
	if (binding->dbh->pool_bindings != NULL) {
		zend_hash_index_del(binding->dbh->pool_bindings, binding->coro_key);
	}
}

/*
 * Per-conn prepared-statement cache (opt-in LRU)
 */

struct _pdo_pool_stmt_cache {
	HashTable entries;       /* zend_string nsql -> pdo_pool_stmt_cache_entry_t* (no dtor) */
	uint32_t capacity;
};

PDO_API void pdo_pool_stmt_cache_entry_free(pdo_pool_stmt_cache_entry_t *entry)
{
	if (entry == NULL) {
		return;
	}
	if (entry->nsql) {
		zend_string_release(entry->nsql);
	}
	if (entry->server_stmt_name) {
		efree(entry->server_stmt_name);
	}
	if (entry->driver_data && entry->driver_data_dtor) {
		entry->driver_data_dtor(entry->driver_data);
	}
	efree(entry);
}

PDO_API pdo_pool_stmt_cache_t *pdo_pool_stmt_cache_create(uint32_t capacity)
{
	if (capacity == 0) {
		return NULL;
	}
	pdo_pool_stmt_cache_t *cache = emalloc(sizeof(*cache));
	cache->capacity = capacity;
	/* No pDestructor: cache owns entry lifetime explicitly so move-to-MRU
	 * (zend_hash_del + add_new) doesn't free the value. */
	zend_hash_init(&cache->entries, capacity, NULL, NULL, 0);
	return cache;
}

PDO_API void pdo_pool_stmt_cache_destroy(pdo_pool_stmt_cache_t *cache)
{
	if (cache == NULL) {
		return;
	}
	pdo_pool_stmt_cache_entry_t *entry;
	ZEND_HASH_FOREACH_PTR(&cache->entries, entry) {
		pdo_pool_stmt_cache_entry_free(entry);
	} ZEND_HASH_FOREACH_END();
	zend_hash_destroy(&cache->entries);
	efree(cache);
}

PDO_API pdo_pool_stmt_cache_entry_t *pdo_pool_stmt_cache_lookup(pdo_pool_stmt_cache_t *cache, zend_string *nsql)
{
	if (UNEXPECTED(cache == NULL)) {
		return NULL;
	}
	pdo_pool_stmt_cache_entry_t *const entry = zend_hash_find_ptr(&cache->entries, nsql);
	if (UNEXPECTED(entry == NULL)) {
		return NULL;
	}
	/* Move-to-MRU: HashTable preserves insertion order, so reinsert at end.
	 * No dtor on the table, so del does not free entry. Reuse the entry's
	 * own nsql as the key (still alive after del). */
	zend_hash_del(&cache->entries, nsql);
	zend_hash_add_new_ptr(&cache->entries, entry->nsql, entry);
	return entry;
}

PDO_API pdo_pool_stmt_cache_entry_t *pdo_pool_stmt_cache_insert(
	pdo_pool_stmt_cache_t *cache, zend_string *nsql,
	pdo_pool_stmt_cache_entry_t **evicted_out)
{
	*evicted_out = NULL;
	if (UNEXPECTED(cache == NULL)) {
		return NULL;
	}

	/* Two live statements of one SQL both come back here; the first one in
	 * stays, the caller closes the second. */
	if (zend_hash_exists(&cache->entries, nsql)) {
		return NULL;
	}

	if (UNEXPECTED(zend_hash_num_elements(&cache->entries) >= cache->capacity)) {
		/* Evict LRU = first inserted (head of insertion order). */
		Bucket *b = NULL;
		uint32_t i;
		for (i = 0; i < cache->entries.nNumUsed; i++) {
			Bucket *cur = &cache->entries.arData[i];
			if (Z_TYPE(cur->val) != IS_UNDEF) {
				b = cur;
				break;
			}
		}
		if (b != NULL) {
			pdo_pool_stmt_cache_entry_t *evicted = Z_PTR(b->val);
			zend_hash_del_bucket(&cache->entries, b);
			*evicted_out = evicted;
		}
	}

	pdo_pool_stmt_cache_entry_t *entry = ecalloc(1, sizeof(*entry));
	entry->nsql = zend_string_copy(nsql);
	zend_hash_add_new_ptr(&cache->entries, entry->nsql, entry);
	return entry;
}

PDO_API pdo_pool_stmt_cache_entry_t *pdo_pool_stmt_cache_take(pdo_pool_stmt_cache_t *cache, zend_string *nsql)
{
	if (UNEXPECTED(cache == NULL)) {
		return NULL;
	}
	pdo_pool_stmt_cache_entry_t *const entry = zend_hash_find_ptr(&cache->entries, nsql);
	if (UNEXPECTED(entry == NULL)) {
		return NULL;
	}
	zend_hash_del(&cache->entries, nsql);
	return entry;
}

PDO_API uint32_t pdo_pool_stmt_cache_size(const pdo_pool_stmt_cache_t *cache)
{
	return cache ? zend_hash_num_elements(&cache->entries) : 0;
}

PDO_API uint32_t pdo_pool_stmt_cache_capacity(const pdo_pool_stmt_cache_t *cache)
{
	return cache ? cache->capacity : 0;
}

/*
 * Public API
 */

/* Read PDO::ATTR_POOL_INIT_SQL into a list the template owns: one string is
 * one statement. Throws and returns false when the value is malformed. */
static bool pdo_pool_parse_init_sql(zval *options, zend_array **out)
{
	*out = NULL;

	zval *value = options != NULL && Z_TYPE_P(options) == IS_ARRAY
		? zend_hash_index_find(Z_ARRVAL_P(options), PDO_ATTR_POOL_INIT_SQL)
		: NULL;
	if (value == NULL) {
		return true;
	}

	ZVAL_DEREF(value);

	if (Z_TYPE_P(value) == IS_STRING) {
		if (Z_STRLEN_P(value) == 0) {
			zend_argument_value_error(4, "PDO::ATTR_POOL_INIT_SQL element 0 must not be empty");
			return false;
		}

		zend_array *list = zend_new_array(1);
		zend_hash_real_init_packed(list);
		zval copy;
		ZVAL_STR_COPY(&copy, Z_STR_P(value));
		zend_hash_next_index_insert_new(list, &copy);
		*out = list;
		return true;
	}

	if (Z_TYPE_P(value) != IS_ARRAY) {
		zend_argument_type_error(4, "PDO::ATTR_POOL_INIT_SQL must be of type array|string, %s given",
			zend_zval_value_name(value));
		return false;
	}

	if (!zend_array_is_list(Z_ARRVAL_P(value))) {
		zend_argument_value_error(4, "PDO::ATTR_POOL_INIT_SQL must be a list");
		return false;
	}

	/* A copy, element by element: the caller's array may hold references. */
	zend_array *list = zend_new_array(zend_hash_num_elements(Z_ARRVAL_P(value)));
	zend_hash_real_init_packed(list);
	zend_ulong index;
	zval *element;

	ZEND_HASH_FOREACH_NUM_KEY_VAL(Z_ARRVAL_P(value), index, element) {
		ZVAL_DEREF(element);

		if (Z_TYPE_P(element) != IS_STRING) {
			zend_argument_type_error(4, "PDO::ATTR_POOL_INIT_SQL element " ZEND_ULONG_FMT
				" must be of type string, %s given", index, zend_zval_value_name(element));
			zend_array_release(list);
			return false;
		}

		if (Z_STRLEN_P(element) == 0) {
			zend_argument_value_error(4, "PDO::ATTR_POOL_INIT_SQL element " ZEND_ULONG_FMT
				" must not be empty", index);
			zend_array_release(list);
			return false;
		}

		zval copy;
		ZVAL_STR_COPY(&copy, Z_STR_P(element));
		zend_hash_next_index_insert_new(list, &copy);
	} ZEND_HASH_FOREACH_END();

	*out = list;
	return true;
}

/* Create pool for a PDO handle based on options */
bool pdo_pool_create(pdo_dbh_t *dbh, zval *options)
{
	if (!pdo_attr_lval(options, PDO_ATTR_POOL_ENABLED, 0)) {
		return false;
	}

	zend_long min_size = pdo_attr_lval(options, PDO_ATTR_POOL_MIN, 0);
	zend_long max_size = pdo_attr_lval(options, PDO_ATTR_POOL_MAX, 10);
	zend_long healthcheck_interval = pdo_attr_lval(options, PDO_ATTR_POOL_HEALTHCHECK_INTERVAL, 0);
	zend_long stmt_cache_size = pdo_attr_lval(options, PDO_ATTR_POOL_STMT_CACHE_SIZE, 0);

	if (min_size < 0) min_size = 0;
	if (max_size < 1) max_size = 1;
	if (max_size < min_size) max_size = min_size;
	if (healthcheck_interval < 0) healthcheck_interval = 0;
	if (stmt_cache_size < 0) stmt_cache_size = 0;
	if (stmt_cache_size > UINT32_MAX) stmt_cache_size = UINT32_MAX;
	dbh->pool_stmt_cache_size = (uint32_t)stmt_cache_size;

	/* Before the pool exists: the ATTR_POOL_MIN warm-up below already needs it. */
	if (!pdo_pool_parse_init_sql(options, &dbh->pool_init_sql)) {
		return false;
	}

	dbh->pool = ZEND_ASYNC_NEW_POOL(
		pdo_pool_factory,
		pdo_pool_destructor,
		pdo_pool_healthcheck,
		pdo_pool_before_acquire,
		pdo_pool_before_release,
		(uint32_t)min_size,
		(uint32_t)max_size,
		(uint32_t)healthcheck_interval
	);

	if (UNEXPECTED(dbh->pool == NULL)) {
		if (dbh->pool_init_sql != NULL) {
			zend_array_release(dbh->pool_init_sql);
			dbh->pool_init_sql = NULL;
		}
		return false;
	}

	dbh->pool->user_data = dbh;

	/* The factory runs long after the constructor returned. */
	if (options != NULL && Z_TYPE_P(options) == IS_ARRAY) {
		ZVAL_COPY(&dbh->pool_driver_options, options);
	}

	dbh->pool_bindings = emalloc(sizeof(HashTable));
	zend_hash_init(dbh->pool_bindings, 8, NULL, NULL, 0);

	/* The pool pre-warms in its own constructor, before user_data exists, so
	 * warm up here. Hold them all: releasing as we go reuses the same one. */
	if (min_size > 0) {
		zval *warm = safe_emalloc((size_t)min_size, sizeof(zval), 0);
		zend_long warmed = 0;

		while (warmed < min_size && ZEND_ASYNC_POOL_TRY_ACQUIRE(dbh->pool, &warm[warmed])) {
			warmed++;
		}

		while (warmed-- > 0) {
			ZEND_ASYNC_POOL_RELEASE(dbh->pool, &warm[warmed]);
		}

		efree(warm);
	}

	return true;
}

/* Destroy pool for a PDO handle.
 * This is a rare event — the PDO object itself is being destroyed.
 * We can afford O(N) here to cleanly detach from coroutines. */
void pdo_pool_destroy(pdo_dbh_t *dbh)
{
	/* Step 1: Detach all bindings — release active connections, invalidate bindings */
	if (dbh->pool_bindings) {
		pdo_pool_binding_t *binding;
		ZEND_HASH_FOREACH_PTR(dbh->pool_bindings, binding) {
			pdo_pool_binding_release_query_stmt(binding);

			/* By invariant, at dbh destruction all stmts are gone (they
			 * held a ref to dbh), so pool_slot_refcount == 0 on every conn.
			 * Release only when that holds — otherwise leak (visible) is
			 * safer than force-release (UAF). */
			if (binding->conn != NULL && dbh->pool != NULL
				&& binding->conn->pool_slot_refcount == 0) {
				pdo_pool_release_conn(binding->conn);
			} else if (binding->conn != NULL) {
				/* Kept alive by statements — drop the back-pointer, this
				 * binding is freed (here or via dispose) before they are. */
				pdo_pool_detach_conn(binding->conn);
			}

			if (!binding->has_coro_callback) {
				/* No coroutine callback registered — free binding directly */
				efree(binding);
			} else {
				/* Invalidate so coroutine callback becomes a no-op */
				binding->dbh = NULL;
			}
		} ZEND_HASH_FOREACH_END();

		zend_hash_destroy(dbh->pool_bindings);
		efree(dbh->pool_bindings);
		dbh->pool_bindings = NULL;
	}

	/* Step 2: Release wrapper if userland requested it via getPool() */
	if (dbh->pool_wrapper) {
		OBJ_RELEASE(dbh->pool_wrapper);
		dbh->pool_wrapper = NULL;
	}

	/* Step 3: Close and dispose the pool via event lifecycle */
	if (dbh->pool) {
		/* A factory or hook suspended in the driver reads the template
		 * through this when it resumes: past here it is freed. */
		dbh->pool->user_data = NULL;
		ZEND_ASYNC_POOL_CLOSE(dbh->pool);
		ZEND_ASYNC_EVENT_RELEASE(&dbh->pool->event);
		dbh->pool = NULL;
	}

	/* Step 4: no factory or acquire can run any more, drop what they fed on */
	zval_ptr_dtor(&dbh->pool_driver_options);
	ZVAL_UNDEF(&dbh->pool_driver_options);

	if (dbh->pool_conn_attributes != NULL) {
		zend_hash_destroy(dbh->pool_conn_attributes);
		efree(dbh->pool_conn_attributes);
		dbh->pool_conn_attributes = NULL;
	}

	if (dbh->pool_init_sql != NULL) {
		zend_array_release(dbh->pool_init_sql);
		dbh->pool_init_sql = NULL;
	}
}

/*
 * Peek at existing binding connection for current coroutine.
 * Never acquires a new connection from the pool.
 * Returns dbh itself when pool is disabled, NULL if no active connection.
 */
PDO_API pdo_dbh_t *pdo_pool_peek_conn(pdo_dbh_t *dbh)
{
	if (dbh->pool == NULL) {
		return dbh;
	}

	const pdo_pool_binding_t *binding = zend_hash_index_find_ptr(dbh->pool_bindings, pdo_pool_current_key());
	if (binding != NULL && binding->conn != NULL) {
		return binding->conn;
	}

	return NULL;
}

/*
 * Get connection for current coroutine. Reuses existing binding or creates
 * a new one on first access. Returns dbh itself when pool is disabled, NULL on failure.
 */
pdo_dbh_t *pdo_pool_acquire_conn(pdo_dbh_t *dbh)
{
	zend_coroutine_t *coro = ZEND_ASYNC_CURRENT_COROUTINE;
	const zend_ulong coro_key = pdo_pool_current_key();

	if (dbh->pool == NULL) {
		return dbh;
	}

	/* Check existing binding */
	pdo_pool_binding_t *binding = zend_hash_index_find_ptr(dbh->pool_bindings, coro_key);
	if (binding != NULL) {
		/* Created before the scheduler launched, so it never got a callback;
		 * the main coroutine exists now, so attach to its finalize. */
		if (!binding->has_coro_callback && coro != NULL) {
			coro->event.add_callback(&coro->event, &binding->event);
			binding->has_coro_callback = true;
		}

		/* Binding exists — reuse active connection or acquire a new one */
		if (EXPECTED(binding->conn != NULL)) {
			if (EXPECTED(false == binding->conn->conn_broken)) {
				return binding->conn;
			}

			/* Broken: detach so the binding can take a fresh conn below.
			 * If stmts still hold it, the last stmt's free releases it. */
			pdo_dbh_t *old_conn = binding->conn;
			pdo_pool_detach_conn(old_conn);

			if (old_conn->pool_slot_refcount == 0) {
				pdo_pool_release_conn(old_conn);
			}
		}

		pdo_pool_binding_release_query_stmt(binding);
		memcpy(binding->error_code, PDO_ERR_NONE, sizeof(pdo_error_type));

		zval resource;
		if (UNEXPECTED(!ZEND_ASYNC_POOL_ACQUIRE(dbh->pool, &resource, 0))) {
			return NULL;
		}

		binding->conn = Z_PTR(resource);
		binding->conn->owner_binding = binding;

		return binding->conn;
	}

	/* First acquire for this context — create binding */
	zval resource;
	if (UNEXPECTED(!ZEND_ASYNC_POOL_ACQUIRE(dbh->pool, &resource, 0))) {
		return NULL;
	}

	binding = ecalloc(1, sizeof(pdo_pool_binding_t));
	binding->event.callback = pdo_pool_binding_on_coroutine_finish;
	binding->event.dispose = pdo_pool_binding_dispose;
	binding->event.ref_count = 1;
	binding->dbh = dbh;
	binding->conn = Z_PTR(resource);
	binding->conn->owner_binding = binding;
	binding->coro_key = coro_key;
	memcpy(binding->error_code, PDO_ERR_NONE, sizeof(pdo_error_type));

	zend_hash_index_add_new_ptr(dbh->pool_bindings, coro_key, binding);

	/* Register callback on coroutine — once, never removed.
	 * NULL before the scheduler launches; the reuse path attaches it later. */
	if (coro != NULL) {
		coro->event.add_callback(&coro->event, &binding->event);
		binding->has_coro_callback = true;
	}

	return binding->conn;
}

/*
 * Release connection if no transaction is active.
 * The binding stays alive for future reuse within this coroutine.
 */
void pdo_pool_maybe_release(pdo_dbh_t *dbh)
{
	if (dbh->pool == NULL || dbh->pool_bindings == NULL) {
		return;
	}

	pdo_pool_binding_t *binding = zend_hash_index_find_ptr(dbh->pool_bindings, pdo_pool_current_key());
	if (binding == NULL || binding->conn == NULL) {
		return;
	}

	/* A connection in a transaction belongs to whoever opened it. */
	if (binding->conn->pool_slot_refcount > 0 || binding->conn->pool_session_dirty
		|| pdo_pool_conn_in_transaction(binding->conn)) {
		return;
	}

	pdo_pool_release_conn(binding->conn);
}

/* Return a statement's borrowed conn to the pool once the last statement lets
 * go of it. Used instead of a key-based lookup because the statement may be
 * destroyed in a different context than the one that acquired the conn. */
void pdo_pool_release_stmt_conn(pdo_dbh_t *conn)
{
	/* An owning binding releases the conn itself once the txn ends. With no
	 * owner left this statement was the last holder, so release now and let
	 * the pool's before_release roll the transaction back. */
	if (conn->owner_binding != NULL
		&& (conn->pool_session_dirty || pdo_pool_conn_in_transaction(conn))) {
		return;
	}

	/* Goes through conn->pool, never stmt->dbh: the PDO handle may already be
	 * freed (GC order). Releasing into a closed pool destroys the conn. */
	pdo_pool_release_conn(conn);
}

/* Get PHP Pool wrapper object for getPool() method */
zend_object *pdo_pool_get_wrapper(pdo_dbh_t *dbh)
{
	if (!dbh->pool) {
		return NULL;
	}

	if (!dbh->pool_wrapper) {
		dbh->pool_wrapper = ZEND_ASYNC_NEW_POOL_OBJ(dbh->pool);
	}

	return dbh->pool_wrapper;
}
