--TEST--
fclose() and stream_filter_remove() after filter calls of two Fibers that overlap and end in the order they started
--SKIPIF--
<?php
if (extension_loaded('true_async')) die('skip the second write waits for the first one');
?>
--FILE--
<?php

class Suspending extends php_user_filter
{
    public function filter($in, $out, &$consumed, bool $closing): int
    {
        while ($bucket = stream_bucket_make_writeable($in)) {
            $consumed += $bucket->datalen;
            stream_bucket_append($out, $bucket);
        }

        if (!$closing) {
            Fiber::suspend();
        }

        return PSFS_PASS_ON;
    }
}

stream_filter_register('suspending', 'Suspending');

foreach (['write' => STREAM_FILTER_WRITE, 'read' => STREAM_FILTER_READ] as $side => $mode) {
    echo "$side\n";
    $handle = fopen('php://memory', 'w+');
    fwrite($handle, str_repeat('x', 20000));
    rewind($handle);
    $filter = stream_filter_append($handle, 'suspending', $mode);
    $operation = $side === 'write' ? fn() => fwrite($handle, 'data') : fn() => fread($handle, 10);

    $first = new Fiber($operation);
    $second = new Fiber($operation);
    $first->start();
    $second->start();

    $first->resume();
    var_dump(@stream_filter_remove($filter));
    echo error_get_last()['message'], "\n";
    var_dump(@fclose($handle));
    echo error_get_last()['message'], "\n";

    $second->resume();
    var_dump(stream_filter_remove($filter));
    var_dump(fclose($handle));
}

?>
--EXPECT--
write
bool(false)
stream_filter_remove(): Cannot remove filter while it is being applied
bool(false)
fclose(): cannot close the provided stream, as it must not be manually closed
bool(true)
bool(true)
read
bool(false)
stream_filter_remove(): Cannot remove filter while it is being applied
bool(false)
fclose(): cannot close the provided stream, as it must not be manually closed
bool(true)
bool(true)
