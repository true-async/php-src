--TEST--
Fiber whose coroutine is cancelled before it runs: start() neither waits forever nor crashes
--EXTENSIONS--
true_async
--FILE--
<?php

use function Async\await;
use function Async\spawn;
use function Async\suspend;

function attempt(string $name, callable $call): void
{
    try {
        $result = var_export($call(), true);
        echo $name, ': ', $result, "\n";
    } catch (Throwable $e) {
        echo $name, ': ', get_class($e), ': ', $e->getMessage(), "\n";
    }
}

$body = static function (): void {
    echo "must not run\n";
};

echo "Cancelled, still in the queue\n";
$fiber = new Fiber($body);
$fiber->getCoroutine()->cancel();
attempt('start', static fn() => $fiber->start(str_repeat('a', 20), named: str_repeat('b', 20)));

echo "Cancelled, ended by the scheduler\n";
suspend();
attempt('start', static fn() => $fiber->start());
attempt('isStarted', $fiber->isStarted(...));
attempt('isTerminated', $fiber->isTerminated(...));
attempt('getReturn', $fiber->getReturn(...));

echo "Cancelled while start() waits\n";
$fiber = new Fiber($body);
$starter = spawn(static function () use ($fiber): void {
    attempt('start', static fn() => $fiber->start(str_repeat('a', 20)));
});
$canceller = spawn(static fn() => $fiber->getCoroutine()->cancel());
await($starter);
attempt('start again', static fn() => $fiber->start());

echo "A destructor that throws goes to the caller of start()\n";
final class Guard
{
    public function __destruct()
    {
        throw new Exception('cleanup failed');
    }
}
function guarded(): Fiber
{
    $guard = new Guard();
    return new Fiber(static function () use ($guard): void {});
}
$fiber = guarded();
$starter = spawn(static fn() => attempt('start', static fn() => $fiber->start()));
$canceller = spawn(static fn() => $fiber->getCoroutine()->cancel());
await($starter);

echo "The fiber goes while its coroutine is awaited\n";
$fiber = new Fiber($body);
$coroutine = $fiber->getCoroutine();
$waiter = spawn(static fn() => attempt('await', static fn() => await($coroutine)));
$dropper = spawn(static function () use (&$fiber): void {
    $fiber = null;
});
await($waiter);

echo "Started twice before it ran\n";
$fiber = new Fiber(static function (): void {
    echo "runs once\n";
});
$first = spawn(static fn() => attempt('first', static fn() => $fiber->start()));
$second = spawn(static fn() => attempt('second', static fn() => $fiber->start()));
await($first);
await($second);

$fiber = new Fiber(static fn() => 'ran');
register_shutdown_function(static function () use ($fiber): void {
    $fiber->start();
    echo 'Started in a shutdown function: ', $fiber->getReturn(), "\n";
});

?>
--EXPECT--
Cancelled, still in the queue
start: FiberError: Cannot start a fiber that has been cancelled
Cancelled, ended by the scheduler
start: FiberError: Cannot start a fiber that has been cancelled
isStarted: false
isTerminated: true
getReturn: FiberError: Cannot get fiber return value: The fiber has not been started
Cancelled while start() waits
start: Async\AsyncCancellation: Coroutine cancelled
start again: FiberError: Cannot start a fiber that has been cancelled
A destructor that throws goes to the caller of start()
start: Exception: cleanup failed
The fiber goes while its coroutine is awaited
await: Async\AsyncCancellation: Coroutine cancelled
Started twice before it ran
second: FiberError: Cannot start a fiber that has already been started
runs once
first: NULL
Started in a shutdown function: ran
