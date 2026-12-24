--TEST--
A class that another coroutine declares while the autoloader of its parent waits
--SKIPIF--
<?php
if (!function_exists('Async\spawn')) die('skip needs the async extension');
?>
--FILE--
<?php

use function Async\await;
use function Async\spawn;
use function Async\suspend;

$second = null;
$calls = [];

spl_autoload_register(static function (string $class) use (&$second, &$calls): void {
    $calls[] = $class;

    // Until the second coroutine waits, or is over.
    while ($second === null || !($second->isCompleted()
            || $second->isStarted() && $second->isSuspended() && !$second->isQueued())) {
        suspend();
    }

    eval("class $class { }");
});

function declare_child(): void
{
    class Child extends ParentOfChild { }
}

// Not through the autoloader: Child is in the class table, but not linked yet.
$first = spawn(declare_child(...));
$second = spawn(static function (): void {
    suspend();
    echo get_class(new Child()), ' ', get_parent_class('Child'), "\n";
});

await($first);
await($second);
echo implode(' ', $calls), "\n";

?>
--EXPECT--
Child ParentOfChild
ParentOfChild
