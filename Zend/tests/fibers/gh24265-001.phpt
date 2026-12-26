--TEST--
GH-24265 (exit() in a finally block of a destroyed fiber is discarded)
--CREDITS--
iluuu1994
--SKIPIF--
<?php
if (!function_exists("Async\\spawn")) die("skip TrueAsync runtime required");
?>
--FILE--
<?php

$fiber = new Fiber(function () {
    try {
        Fiber::suspend();
    } finally {
        exit(1);
    }
});

$fiber->start();
echo "Before destroy", PHP_EOL;
unset($fiber);
echo "After destroy", PHP_EOL;

Async\suspend();
echo "Not reached", PHP_EOL;

?>
--EXPECT--
Before destroy
After destroy
