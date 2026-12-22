--TEST--
stream_filter_remove() does not free a filter that another Fiber has entered during the closing call
--SKIPIF--
<?php
if (extension_loaded('true_async')) die('skip the second operation waits for the first one');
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

        Fiber::suspend();

        return PSFS_PASS_ON;
    }

    public function onClose(): void
    {
        echo "onClose\n";
    }
}

stream_filter_register('suspending', 'Suspending');
$handle = fopen('php://memory', 'w+');
$filter = stream_filter_append($handle, 'suspending', STREAM_FILTER_WRITE);

$remover = new Fiber(fn() => stream_filter_remove($filter));
$writer = new Fiber(fn() => fwrite($handle, 'data'));
$remover->start();
$writer->start();

$remover->resume();
var_dump($remover->getReturn());
$writer->resume();
var_dump($writer->getReturn());

$remover = new Fiber(fn() => stream_filter_remove($filter));
$remover->start();
$remover->resume();
var_dump($remover->getReturn());
var_dump(fclose($handle));

?>
--EXPECTF--
Warning: stream_filter_remove(): Cannot remove filter while it is being applied in %s on line %d
bool(false)
int(4)
onClose
bool(true)
bool(true)
