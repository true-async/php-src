--TEST--
fclose() after stream_cast() calls of two Fibers that overlap and end in the order they started
--FILE--
<?php

class Wrapper
{
    public $context;
    private $inner;

    public function stream_open($path, $mode, $options, &$opened): bool
    {
        $this->inner = tmpfile();

        return true;
    }

    public function stream_cast($as)
    {
        Fiber::suspend();

        return $this->inner;
    }

    public function stream_close(): void
    {
        echo "stream_close\n";
    }
}

stream_wrapper_register('test', 'Wrapper');
$handle = fopen('test://', 'r');

$select = function () use ($handle) {
    $read = [$handle];
    $write = $except = null;
    stream_select($read, $write, $except, 0);
};

/* One stream_select() casts the stream more than once. */
$first = new Fiber($select);
$second = new Fiber($select);
$first->start();
$second->start();

while (!$first->isTerminated()) {
    $first->resume();
}

echo "first ended\n";
var_dump(fclose($handle));

while (!$second->isTerminated()) {
    $second->resume();
}

echo "second ended\n";
var_dump(fclose($handle));

?>
--EXPECTF--
first ended

Warning: fclose(): cannot close the provided stream, as it must not be manually closed in %s on line %d
bool(false)
second ended
stream_close
bool(true)
