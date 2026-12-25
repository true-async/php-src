--TEST--
Constant expressions that two coroutines evaluate while an autoloader waits have one result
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

spl_autoload_register(static function (string $class) use (&$second): void {
    // Until the second coroutine waits, or is over.
    while ($second === null || !($second->isCompleted()
            || $second->isStarted() && $second->isSuspended() && !$second->isQueued())) {
        suspend();
    }

    eval("class $class { const VALUE = 1; }");
});

enum Plain: int
{
    case One = Backing::VALUE;
    case Two = 2;
}

class Typed
{
    public static int $value = OfTyped::VALUE;
}

class Untyped
{
    public static $value = OfUntyped::VALUE;
}

class Rest
{
    const int TYPED = OfConstant::VALUE;
    public int $property = OfProperty::VALUE;
}

function both(Closure $code): array
{
    global $second;
    $second = null;
    $first = spawn($code);
    $second = spawn($code);

    return [await($first), await($second)];
}

[$one, $two] = both(static fn(): Plain => Plain::One);
var_dump($one === $two, $one === Plain::One, Plain::from(1) === $one);

// The first one writes before the second one has evaluated the initial value.
echo implode(' ', both(static fn(): int => ++Typed::$value)), "\n";
echo implode(' ', both(static fn(): int => ++Untyped::$value)), "\n";
echo implode(' ', both(static fn(): int => (new Rest())->property + Rest::TYPED)), "\n";

?>
--EXPECT--
bool(true)
bool(true)
bool(true)
2 3
2 3
2 2
