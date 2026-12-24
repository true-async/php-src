--TEST--
One anonymous class declared by two coroutines while an autoloader waits for its parent or a type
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
$flaky_failed = false;
$classes = [
    'Wide' => 'class Wide { }',
    'Narrow' => 'class Narrow extends Wide { }',
    'Base' => 'class Base { public int $base = 1; function get(): Wide { return new Wide(); } }',
    'Flaky' => 'class Flaky { }',
];

spl_autoload_register(static function (string $class) use (&$second, &$flaky_failed, $classes): void {
    // Until the second coroutine waits, or is over.
    while ($second === null || !($second->isCompleted()
            || $second->isStarted() && $second->isSuspended() && !$second->isQueued())) {
        suspend();
    }

    if ($class === 'Flaky' && !$flaky_failed) {
        $flaky_failed = true;
        throw new LogicException('not now');
    }

    eval($classes[$class]);
});

function make(): Base
{
    return new class extends Base {
        public int $own = 2;
        function get(): Narrow { return new Narrow(); }
    };
}

$first = spawn(make(...));
$second = spawn(make(...));
$one = await($first);
$two = await($second);

var_dump($one::class === $two::class, $one->base + $two->own, get_class($two->get()));

// The declaration fails in the first of three.
$second = null;
$make = static fn(): Flaky => new class extends Flaky { };
$coroutines = [spawn($make), spawn($make), spawn($make)];
$second = $coroutines[2];

foreach ($coroutines as $coroutine) {
    try {
        echo get_parent_class(await($coroutine)), "\n";
    } catch (LogicException $e) {
        echo $e->getMessage(), "\n";
    }
}

?>
--EXPECT--
bool(true)
int(3)
string(6) "Narrow"
not now
Flaky
Flaky
