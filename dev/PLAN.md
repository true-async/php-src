# PLAN

Updated: 2026-12-14 · Active: none

Destination: an FPM pool with `worker.script` and `worker.concurrency > 1` serves
overlapping requests in one child over the TrueAsync ABI (`Zend/zend_async_API.h`):
one request is one coroutine in its own Scope, FastCGI IO waits in the reactor.

Sources taken: the request state registry (jwage/php-src PR 2, `topic/request-state`)
and the FPM worker mode (jwage/php-src PR 8, `topic/fpm-worker`), with the author's
scheduler (`main/php_scheduler.c`), IO wait hook and offload pool replaced by the ABI.

Not delivered: isolation of `static` and class static properties per Scope; worker threads (`worker.threads`).

Where: branch `true-async-fpm` of php-src and of php-async, experimental (Edmond,
2026-12-13: free to change anything there). `worker.concurrency > 1` needs PHP built
with `--enable-async-request-switch`: the scheduler reports a change of request Scope
through `zend_async_request_switch_handler` only in that build.

## S5 — Kept connections with requests side by side [done]

Goal: a client that keeps its FastCGI connection open (nginx `fastcgi_keep_conn`)
sends request after request on it with `worker.concurrency > 1`, as with one request
at a time.
Done when: `worker-reload-keepalive.phpt` passes with `TEST_FPM_WORKER_CONCURRENCY=4`
and the steps' tests pass; the FPM suite has no new failures.
Tests: interleaved

- [x] S5.1 A connection reads its own requests, not the dispatcher (9c04027e266, 4a2b332f9bb)
      each accepted connection has a coroutine outside every request Scope that waits
      for its next request and reads the FastCGI parameters with a deadline (5 s, as
      today), then queues the connection as ready; the dispatcher waits for a ready
      connection, or for a free slot and a pending connection on the listen socket;
      one `php_worker_handle_request()` call still starts one request
      done: a client silent for 2 s before its parameters does not delay another
      client's request (new test); the FPM suite has no new failures
      tier: T2 · role: Critic
      known: near `pm.max_requests` a connection that sends nothing holds the last
      free place for up to 5 s; in a pool of one child the next client waits for it
- [x] S5.2 Kept connections are reused (95663f58c21, 1d9d77f7cb1)
      after the response a kept connection goes back to its coroutine for the next
      request; a connection without a request is closed with `force`; once the child
      drains (reload, `pm.max_requests`, opcache restart, SIGQUIT) every request that
      ends drops keep-alive; the script's death closes kept connections; with no free
      slot and a pending connection the longest idle one is closed, after a 0 ms poll
      shows nothing arrived on it; a child with only idle kept connections is Idle on
      the scoreboard
      done: `worker-reload-keepalive.phpt` passes with concurrency 4; a new test: one
      socket, three responses, the server did not close it; with concurrency 2 two
      clients hold idle kept connections and a third client is answered
      tier: T2 · role: Critic
      changed: a script restart keeps idle and unread kept connections for the next
      run; only a connection whose request was being read when the script died is
      closed
      known: idle kept connections are not pending, so a child near
      `pm.max_requests` may take up to `worker.concurrency` more requests; Idle on
      the scoreboard lets ondemand and dynamic reap a child holding kept connections,
      and closing an idle connection races a request the client just sent on it
      (nginx answers 502 to a POST); eviction is per child, so several children may
      close a connection each for one new client; eviction takes about 0.5–1 s

## S6 — A request's own global variables [done]

Goal: what a request writes through `$GLOBALS` or `global` reaches neither the worker
script nor another request, with `worker.concurrency` 1 and above (Edmond, 2026-12-14).
Done when: the step's test passes; the FPM suite and the concurrency 4 run have no
new failures.
Tests: interleaved

- [x] S6.1 A request runs on its own copy of the global symbol table (2bbc5500cd6, 900f06e78f4)
      a core entry `core.globals` before `core.superglobals`: when the request is
      ready it gets a copy of the script's table (CVs and references dereferenced,
      objects shared); suspend and resume swap the tables; at the end the request's
      destructors run on its own table, then the script's table comes back; the
      script's table keeps the superglobal names with empty arrays; whether a
      request has its own table is request state; a registry `discard` releases a
      suspended request when the script dies
      done: a test with concurrency 1 and 2: a write to `$GLOBALS['x']` and to a
      `global $y`, and one from a destructor, reaches neither an overlapping nor the
      next request; `$_REQUEST` is there in the second request; a fatal error with a
      suspended request leaves no leak in a debug build; the script's own globals are
      unchanged after the loop
      tier: T2 · role: Critic
      known: a coroutine that outlives its request writes to the table of whatever
      runs (the script's with concurrency above 1), as with the rest of request state;
      the tables of requests the script died under are freed after the engine's
      destructors, which run their objects' destructors with the script's globals; a
      destructor that writes a global again each time is cut off after 8 rounds and
      its table kept to the script's end

## S7 — Build guide of the branch [done]

Goal: the README of the branch says how to get, build, configure and test it.
Done when: following it in a fresh clone builds `php-fpm`, which answers through
nginx, kept connections included.

- [x] S7.1 README: both repositories and their branches, build order, `configure` (900f06e78f4)
      flags, pool directives, a worker script, nginx with `fastcgi_keep_conn`, the
      tests, known limits
      done: as the stage's Done when
      tier: T1

## S8 — Comparison with a database [done]

Goal: requests per second, latency and memory of classic FPM and of the worker mode
one at a time and side by side, on endpoints that use MySQL or PostgreSQL (Edmond,
2026-12-14).
Done when: every run of the matrix has a result, published with the stand it ran on.

- [x] S8.1 Stand: a release build from a fresh clone with pdo_mysql, pdo_pgsql and (2a0fbda0f93, de69e3c8d53)
      opcache; MySQL and PostgreSQL from apt; nginx; wrk; one application with three
      endpoints: no database, one query of about 5 ms, five primary key selects
      done: each endpoint answers in each of the three modes through nginx
      tier: T1
- [x] S8.2 Runs: classic FPM with 8 children, worker with concurrency 1 and 8 (e75bbd4063f)
      children, worker with concurrency 32 and 2 children; each mode, database and
      endpoint for 30 s with 64 connections; requests per second, p50, p99, FPM memory;
      a database connection per request in every mode, and a second series with
      connections reused: persistent in classic FPM, a PDO pool per worker child
      (Edmond, 2026-12-14)
      done: the table and its conclusions are published
      tier: T1
