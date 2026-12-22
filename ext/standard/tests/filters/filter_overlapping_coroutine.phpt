--TEST--
fclose() and stream_filter_remove() after a coroutine's filter call that outlives the overlapping one of the main script
--EXTENSIONS--
true_async
--FILE--
<?php

use function Async\await;
use function Async\spawn;
use function Async\suspend;

/* The main script writes before any coroutine exists, so its write does not
 * keep the coroutine's write out of the filter. */
final class Sync
{
    public static int $calls = 0;
    public static bool $mainEnded = false;
    public static $second;
}

class Suspending extends php_user_filter
{
    public function filter($in, $out, &$consumed, bool $closing): int
    {
        while ($bucket = stream_bucket_make_writeable($in)) {
            $consumed += $bucket->datalen;
            stream_bucket_append($out, $bucket);
        }

        if (!$closing) {
            if (++Sync::$calls === 1) {
                Sync::$second = spawn(fn() => fwrite($GLOBALS['handle'], 'second'));

                while (Sync::$calls < 2) {
                    suspend();
                }
            } else {
                while (!Sync::$mainEnded) {
                    suspend();
                }
            }
        }

        return PSFS_PASS_ON;
    }
}

stream_filter_register('suspending', 'Suspending');
$handle = fopen('php://memory', 'w+');
$filter = stream_filter_append($handle, 'suspending', STREAM_FILTER_WRITE);

fwrite($handle, 'first');
var_dump(fclose($handle));

Sync::$mainEnded = true;
await(Sync::$second);
var_dump(stream_filter_remove($filter));
var_dump(fclose($handle));

?>
--EXPECTF--
Warning: fclose(): cannot close the provided stream, as it must not be manually closed in %s on line %d
bool(false)
bool(true)
bool(true)
