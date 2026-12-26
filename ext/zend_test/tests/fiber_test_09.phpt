--TEST--
Fiber interaction with custom fiber implementation 9: a Fiber made in a test fiber goes on outside of it
--EXTENSIONS--
zend_test
--FILE--
<?php

$fiber = null;
$test = new _ZendTestFiber(function () use (&$fiber): void {
    $fiber = new Fiber(function () use (&$fiber): void {
        var_dump(Fiber::getCurrent() === $fiber);

        try {
            Fiber::suspend(1);
        } catch (Exception $exception) {
            echo $exception->getMessage(), "\n";
        }

        throw new LogicException('out of the fiber');
    });

    var_dump(Fiber::getCurrent());
    var_dump($fiber->start());
});
$test->start();

var_dump($fiber->isSuspended());

try {
    $fiber->throw(new Exception('into the fiber'));
} catch (LogicException $exception) {
    echo $exception->getMessage(), "\n";
}

var_dump($fiber->isTerminated(), Fiber::getCurrent());

try {
    Fiber::suspend();
} catch (FiberError $error) {
    echo $error->getMessage(), "\n";
}

?>
--EXPECT--
NULL
bool(true)
int(1)
bool(true)
into the fiber
out of the fiber
bool(true)
NULL
Cannot suspend outside of a fiber
