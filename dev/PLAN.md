# PLAN

Updated: 2026-12-14 · Active: none

Destination: an FPM pool with `worker.script` and `worker.concurrency > 1` serves
overlapping requests in one child over the TrueAsync ABI (`Zend/zend_async_API.h`):
one request is one coroutine in its own Scope, FastCGI IO waits in the reactor.

Sources taken: the request state registry (jwage/php-src PR 2, `topic/request-state`)
and the FPM worker mode (jwage/php-src PR 8, `topic/fpm-worker`), with the author's
scheduler (`main/php_scheduler.c`), IO wait hook and offload pool replaced by the ABI.

Not delivered: isolation of `$GLOBALS`, `static` and class static properties per
Scope; worker threads (`worker.threads`).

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
