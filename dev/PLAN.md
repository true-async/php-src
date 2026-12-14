# PLAN

Updated: 2026-12-14 · Active: none, all stages done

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

## S1 — Worker mode without concurrency  [done]

Goal: a pool with `worker.script` boots the application once per child and serves
requests one after another from it.
Done when: the script boots once, requests run in sequence, each sees its own
`$_GET` and sends its own headers.
Tests: interleaved
Base: 55366bb0cd0

- [x] S1.1 (d2049172ec5) The request state registry and the worker lifecycle API in `main/`
      done: `php_worker_*` and `php_request_context_*` build on the true-async base;
      the registry tests in `ext/zend_test/tests/request_*.phpt` pass; Zend/ and
      ext/standard suites show no failure the base does not have
      tier: T2 · role: Critic
- [x] S1.2 (ea0b3096c74) Pool directives `worker.script`, `worker.concurrency` and the worker loop in FPM
      done: an FPM test with a worker script that counts its requests in a global:
      three requests answer 1, 2, 3, each with its own `$_GET` value and header
      tier: T2 · role: Critic

## S2 — Concurrency on the ABI  [done]

Goal: one child serves several requests at once, each in its own coroutine and Scope.
Done when: 10 requests of `sleep(1)` in one child with `worker.concurrency = 10`
finish in about 1 s, and each gets its own response.
Tests: interleaved

- [x] S2.1 (76aaeab1e77) The scheduler runs in the child; FastCGI reads and writes wait in the reactor
      done: a coroutine the worker script spawns at boot keeps ticking while the
      child waits for and serves requests
      known: every idle child of a worker pool wakes for each connection (poll on
      a shared non-blocking socket); SIGQUIT does not end a script that runs
      coroutines but is not waiting in php_worker_handle_request() (S2.1 critic)
      tier: T2 · role: Critic
- [x] S2.2 (c1da8317474, d02eb4c4917) Acceptor coroutine, one Scope per request, core state swapped when the Scope changes
      done: 10 requests of `sleep(1)` with `worker.concurrency = 10` finish in about
      1 s; each echoes its own `$_GET['id']` and header after the sleep
      tier: T2 · role: Critic
      known: the `streams` entry wipes `FG(stream_error_state)` at END and does not
      move it on suspend (S1.1 critic, finding 5); a fatal error or the memory limit
      in any request ends every request of the child (the engine's fatal path is the
      process's; since S4.1 each gets a 500 and the script boots again); with
      concurrency `php_worker_handle_request()` returns once a request has started,
      not once it is done; coroutines of a request run with no request state when
      spawned in a root `Async\Scope` or `Async\Pool`, and garbage collected
      destructors run in whichever request is current; requests dropped by a dying
      script keep their non-memory resources (session file locks); kept connections
      are not reused; `max_execution_time` is not enforced; a client slow to send
      its FastCGI parameters holds up accepting for up to 5 s (S2.2 critic)

## S3 — Process management  [done]

Goal: an async child behaves under the process manager like a classic one.
Done when: a reload with 10 requests in flight drops none of them.
Tests: interleaved

- [x] S3.1 (25359e2493e, 88e769357e8) `pm.max_requests`, reload and `SIGQUIT` with requests in flight
      done: a reload with 10 requests in flight answers all 10, and a request that
      comes during the reload is answered by the new child
      tier: T2 · role: Critic
      known: a request's slot is held until its client closes the connection, as a
      classic child is held; a script busy outside php_worker_handle_request()
      notices SIGQUIT only when it calls it again (S3.1 critic)
- [x] S3.2 (539e21178d7, 0197631276e, 7e1c579a3e4, a1741fddb44) `request_terminate_timeout` cancels the request's Scope
      done: a request past the limit gets 500, the others in flight finish with 200;
      short requests that overlap for longer than the limit do not get the child
      stopped; a request that never gives way gets it stopped by the master
      FPM_WORKER_TERMINATE_GRACE seconds after the limit
      tier: T2 · role: Critic
      known: a handler that catches the cancellation and keeps running past the
      grace gets the child stopped, the other requests with it; the slow log traces
      whatever runs, not the oldest request; a cancellation while the response is
      sent may leave it at 200; while a request reads its body the scoreboard may
      show its URI with the oldest request's start; `max_execution_time` is still
      not enforced (S3.2 critic, two rounds)
- [x] S3.3 (6c4459da940) Opcache restart, idle accounting in the scoreboard, status page
      done: with `pm = ondemand` and `worker.concurrency > 1` an idle child exits after
      `pm.process_idle_timeout`; `opcache_reset()` restarts the worker script once
      the requests in flight are done; the status page counts every request
      tier: T2 · role: —
      known: the status page shows one request per child, the oldest in flight

## S4 — The author's worker tests as acceptance  [done]

Goal: the behaviour the author's `worker-*.phpt` describe holds on the ABI.
Done when: the ported `worker-*.phpt` run; each failure is fixed or reported with its cause.
Tests: interleaved

- [x] S4.1 Port `sapi/fpm/tests/worker-*.phpt` to the ABI mode (58086749060, ab62d971b23)
      done: `make test TESTS=sapi/fpm/tests/` runs them; the report lists each failure and its cause
      tier: T2 (grew: a registry hook and a fastcgi call) · role: Critic
      run: `TEST_FPM_WORKER_CONCURRENCY=4 make test TESTS=sapi/fpm/tests/` gives every
      worker pool `worker.concurrency = 4`
      known: with concurrency 4 (2026-12-14) 33 of 36 pass; `worker-reload-keepalive`
      fails because kept connections are not reused; `worker-fatal-error` fails
      because the failed request is answered before the script ends, so the boot
      shutdown functions' output goes to no request; `worker-outside-worker-mode`
      fails in this environment in both modes; a warning logged while a request is
      current reaches that client's FastCGI stderr
