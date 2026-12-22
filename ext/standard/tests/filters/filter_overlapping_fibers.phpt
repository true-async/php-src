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
$handle = fopen('php://memory', 'w+');
$filter = stream_filter_append($handle, 'suspending', STREAM_FILTER_WRITE);

$first = new Fiber(fn() => fwrite($handle, 'first'));
$second = new Fiber(fn() => fwrite($handle, 'second'));
$first->start();
$second->start();

$first->resume();
var_dump(stream_filter_remove($filter));
var_dump(fclose($handle));

$second->resume();
var_dump(stream_filter_remove($filter));
var_dump(fclose($handle));

?>
--EXPECTF--
Warning: stream_filter_remove(): Cannot remove filter while it is being applied in %s on line %d
bool(false)

Warning: fclose(): cannot close the provided stream, as it must not be manually closed in %s on line %d
bool(false)
bool(true)
bool(true)
