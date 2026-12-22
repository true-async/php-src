--TEST--
fclose() after wrapper calls of two Fibers that overlap and end in the order they started
--SKIPIF--
<?php
if (extension_loaded('true_async')) die('skip the second operation waits for the first one');
?>
--FILE--
<?php

class Wrapper
{
    public $context;

    public function stream_open($path, $mode, $options, &$opened): bool
    {
        return true;
    }

    public function stream_read(int $count): string
    {
        Wrapper::suspend();

        return 'data';
    }

    public function stream_write(string $data): int
    {
        Wrapper::suspend();

        return strlen($data);
    }

    public function stream_flush(): bool
    {
        Wrapper::suspend();

        return true;
    }

    public function stream_seek(int $offset, int $whence): bool
    {
        Wrapper::suspend();

        return true;
    }

    public function stream_tell(): int
    {
        return 0;
    }

    public function stream_eof(): bool
    {
        return false;
    }

    private static function suspend(): void
    {
        if (Fiber::getCurrent() !== null) {
            Fiber::suspend();
        }
    }
}

stream_wrapper_register('test', 'Wrapper');

$operations = [
    'read' => fn($handle) => fread($handle, 4),
    'write' => fn($handle) => fwrite($handle, 'data'),
    'flush' => fn($handle) => fflush($handle),
    'seek' => fn($handle) => fseek($handle, 100000),
];

foreach ($operations as $name => $operation) {
    $handle = fopen('test://', 'w+');
    fwrite($handle, 'data');

    $first = new Fiber($operation);
    $second = new Fiber($operation);
    $first->start($handle);
    $second->start($handle);

    foreach ([$first, $second] as $fiber) {
        while (!$fiber->isTerminated()) {
            $fiber->resume();
        }
    }

    echo "$name: ", var_export(fclose($handle), true), "\n";
}

?>
--EXPECT--
read: true
write: true
flush: true
seek: true
