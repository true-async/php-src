--TEST--
stream_filter_remove() does not free a filter that a coroutine has entered during the closing call
--EXTENSIONS--
true_async
--FILE--
<?php

use function Async\await;
use function Async\spawn;
use function Async\suspend;

/* The main script removes the filter before any coroutine exists, so that does
 * not keep the coroutine's write out of it. */
final class Sync
{
    public static bool $entered = false;
    public static bool $removed = false;
    public static $writer;
}

class Suspending extends php_user_filter
{
    public function filter($in, $out, &$consumed, bool $closing): int
    {
        while ($bucket = stream_bucket_make_writeable($in)) {
            $consumed += $bucket->datalen;
            stream_bucket_append($out, $bucket);
        }

        if ($closing && Sync::$writer === null) {
            Sync::$writer = spawn(fn() => fwrite($GLOBALS['handle'], 'data'));

            while (!Sync::$entered) {
                suspend();
            }
        } elseif (!$closing) {
            Sync::$entered = true;

            while (!Sync::$removed) {
                suspend();
            }
        }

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

var_dump(stream_filter_remove($filter));
Sync::$removed = true;
var_dump(await(Sync::$writer));
var_dump(stream_filter_remove($filter));
var_dump(fclose($handle));

?>
--EXPECTF--
Warning: stream_filter_remove(): Cannot remove filter while it is being applied in %s on line %d
bool(false)
int(4)
onClose
bool(true)
bool(true)
