--TEST--
Fiber interaction with custom fiber implementation 8: unfinished fibers of both kinds
--EXTENSIONS--
zend_test
--FILE--
<?php

$test = new _ZendTestFiber(function (): void {
    $fiber = new Fiber(function (): void {
        try {
            _ZendTestFiber::suspend(1);
            echo "unreachable\n";
        } finally {
            echo "Fiber in the test fiber\n";
        }
    });

    try {
        $fiber->start();
        echo "unreachable\n";
    } finally {
        echo "test fiber\n";
    }
});
var_dump($test->start());

$fiber = new Fiber(function (): void {
    $test = new _ZendTestFiber(function (): void {
        try {
            Fiber::suspend(2);
            echo "unreachable\n";
        } finally {
            echo "test fiber in the Fiber\n";
        }
    });

    try {
        $test->start();
        echo "unreachable\n";
    } finally {
        echo "Fiber\n";
    }
});
var_dump($fiber->start());

echo "end of the script\n";

?>
--EXPECT--
int(1)
int(2)
end of the script
test fiber in the Fiber
Fiber
Fiber in the test fiber
test fiber
