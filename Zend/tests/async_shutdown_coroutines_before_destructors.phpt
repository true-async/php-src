--TEST--
Coroutines of the shutdown functions, and of each destructor, run to the end before the next destructor
--EXTENSIONS--
true_async
--FILE--
<?php

use Async\CompositeException;
use Async\Scope;
use Async\TaskGroup;
use function Async\spawn;
use function Async\suspend;

// Refers to itself, so that only the end of the request destroys it.
final class Guard
{
    private object $self;

    public function __construct(private Closure $destructor)
    {
        $this->self = $this;
    }

    public function __destruct()
    {
        ($this->destructor)();
    }
}

function group(string $name, ?Scope $scope = null): TaskGroup
{
    $group = new TaskGroup(concurrency: 1, scope: $scope);
    $group->finally(static function (TaskGroup $group) use ($name): void {
        echo $name, ': over, ', $group->count(), " tasks\n";
    });

    foreach (['first', 'second'] as $task) {
        $group->spawn(static function () use ($name, $task): void {
            suspend();
            echo $name, ': ', $task, " task\n";
        });
    }

    return $group;
}

$scope = new Scope();
$scope->setExceptionHandler(static function (Scope $scope, $coroutine, CompositeException $e): void {
    echo 'reported: ', $e->getExceptions()[0]->getMessage(), "\n";
});

new Guard(static function (): void {
    echo "first destructor\n";
    group('of a destructor');
});
new Guard(static function (): void {
    echo "second destructor\n";
});

register_shutdown_function(static function (): void {
    group('dropped');
});
register_shutdown_function(static function (): void {
    $GLOBALS['group'] = group('kept');
});
register_shutdown_function(static function (): void {
    group('lent scope', new Scope());
});
register_shutdown_function(static function (): void {
    // Idle while a coroutine that uses it waits.
    spawn(static function (): void {
        $group = new TaskGroup();
        $group->finally(static function (): void {
            echo "used later: over\n";
        });
        for ($i = 0; $i < 20; $i++) {
            suspend();
        }
        $group->spawn(static function (): void {
            echo "used later: task\n";
        });
    });
});
register_shutdown_function(static function () use ($scope): void {
    $GLOBALS['failed'] = new TaskGroup(scope: $scope);
    $GLOBALS['failed']->spawn(static fn() => throw new RuntimeException('unread error'));
});

echo "script\n";
?>
--EXPECT--
script
dropped: first task
kept: first task
lent scope: first task
dropped: second task
kept: second task
lent scope: second task
dropped: over, 2 tasks
kept: over, 2 tasks
lent scope: over, 2 tasks
used later: task
used later: over
reported: unread error
first destructor
of a destructor: first task
of a destructor: second task
of a destructor: over, 2 tasks
second destructor
