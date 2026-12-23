--TEST--
A closure without state is freed with the closure that declares it, when that one has a runtime cache of its own
--INI--
opcache.enable=1
opcache.enable_cli=1
--FILE--
<?php

class Outer {
    public static function create(int $captured): Closure {
        return static function () use ($captured) {
            return static fn () => 42;
        };
    }
}

class Other {}

// The handle of a new object grows by one for each closure that is kept.
function kept(Closure $call): int {
    for ($i = 0; $i < 10; $i++) {
        $call($i);
    }
    $before = spl_object_id(new stdClass);
    for ($i = 0; $i < 1000; $i++) {
        $call($i);
    }
    return spl_object_id(new stdClass) - $before;
}

echo "made on each call: ", kept(static fn ($i) => Outer::create($i)()()), "\n";

echo "rebound on each call: ", kept(static fn ($i) => Closure::bind(Outer::create($i), null, Other::class)()()), "\n";

echo "called again: ";
$outer = Outer::create(1);
echo kept(static fn ($i) => $outer()()), "\n";

function declaring() {
    return static fn () => 42;
}
echo "still cached in a function: ";
var_dump(declaring() === declaring());

?>
--EXPECT--
made on each call: 0
rebound on each call: 0
called again: 0
still cached in a function: bool(true)
