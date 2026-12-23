--TEST--
Waiting for the same pending event several times: all its callbacks leave the event when the wait ends
--EXTENSIONS--
true_async
--FILE--
<?php

use Async\Future;
use Async\FutureState;
use function Async\await;
use function Async\await_any_or_fail;
use function Async\delay;
use function Async\spawn;

function pending(): array
{
    $state = new FutureState();

    return [$state, (new Future($state))->ignore()];
}

// A callback left on the event would wake the coroutine out of the wait that comes next.
foreach ([2, 3, 4, 5, 9, 17] as $times) {
    [$state, $future] = pending();
    $items = array_fill(0, $times, $future);
    $items[] = Future::completed('ready');

    $result = await_any_or_fail($items);

    spawn(static function () use ($state): void {
        $state->complete('late');
    });

    $start = hrtime(true);
    delay(20);
    $slept = hrtime(true) - $start >= 15_000_000;
    echo $times, ' times: ', $result, ', the next wait is ', $slept ? 'whole' : 'cut short', "\n";
}

// The coroutine that waited is gone when the event ends.
[$state, $future] = pending();
$waiter = spawn(static fn() => await_any_or_fail([$future, $future, $future, Future::completed('ready')]));
echo await($waiter), "\n";
unset($waiter);
gc_collect_cycles();
$state->error(new RuntimeException('late'));
delay(1);

// All the callbacks are in place when the event does end.
[$state, $future] = pending();
$waiter = spawn(static fn() => Async\await_all_or_fail(array_fill(0, 5, $future)));
delay(1);
$state->complete('value');
echo implode(', ', await($waiter)), "\n";

// The error of a cancellation token goes on as the previous exception: it is handled, item of the wait or not.
$fail = static fn() => throw new RuntimeException('token failed');

foreach (['item too' => true, 'token only' => false] as $name => $isItem) {
    $scope = new Async\Scope();
    await($scope->spawn(static function () use ($name, $isItem, $fail): void {
        $token = spawn($fail);
        $never = (new Future(new FutureState()))->ignore();

        try {
            Async\await_all($isItem ? [$never, $token] : [$never], $token);
        } catch (Async\OperationCanceledException $e) {
            unset($token);
            delay(1);
            echo $name, ': ', $e->getPrevious()->getMessage(), "\n";
        }
    }));
}

?>
--EXPECT--
2 times: ready, the next wait is whole
3 times: ready, the next wait is whole
4 times: ready, the next wait is whole
5 times: ready, the next wait is whole
9 times: ready, the next wait is whole
17 times: ready, the next wait is whole
ready
value, value, value, value, value
item too: token failed
token only: token failed
