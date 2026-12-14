--TEST--
FPM: worker mode - a coroutine failing while the child waits restarts the script instead of spinning
--EXTENSIONS--
true_async
--SKIPIF--
<?php include "skipif.inc"; ?>
--FILE--
<?php

require_once "tester.inc";

$script = __DIR__ . '/worker-async-cancel.worker.src.php';
$failed = __DIR__ . '/worker-async-cancel.failed';
@unlink($failed);
file_put_contents($script, <<<PHP
<?php
\$failed = '$failed';
PHP . <<<'PHP'

use function Async\spawn;
use function Async\delay;

$boot = hrtime(true);
$served = 0;
// only the first run of the script fails: a request that comes while the script
// restarts gets 503, which is not what this test is about
if (!is_file($failed)) {
    spawn(function () use ($failed) {
        delay(200);
        touch($failed);
        // nothing handles it: the scheduler cancels every coroutine, the main one too
        throw new RuntimeException('ticker failed');
    });
}

while (php_worker_handle_request(function () use (&$served, $boot) {
    echo json_encode([getmypid(), $boot, ++$served]);
})) {
}
PHP);

$cfg = <<<EOT
[global]
error_log = {{FILE:LOG}}
[unconfined]
listen = {{ADDR}}
pm = static
pm.max_children = 1
catch_workers_output = yes
worker.script = $script
php_admin_flag[display_errors] = off
EOT;

$tester = new FPM\Tester($cfg);
$tester->start();
$tester->expectLogStartNotices();

$get = fn () => json_decode($tester->request()->getBody(), true);

$first = $get();
// the coroutine fails while the child waits for the next request
usleep(600000);
$second = $get();
echo 'served after the failure: ', is_array($second) ? 'ok' : 'FAILED', "\n";
echo 'same child: ', $second[0] === $first[0] ? 'ok' : 'FAILED', "\n";
echo 'script restarted: ', $second[1] !== $first[1] && $second[2] === 1 ? 'ok' : 'FAILED ' . json_encode([$first, $second]), "\n";

$tester->terminate();
$tester->close();

?>
Done
--EXPECT--
served after the failure: ok
same child: ok
script restarted: ok
Done
--CLEAN--
<?php
require_once "tester.inc";
FPM\Tester::clean();
@unlink(__DIR__ . '/worker-async-cancel.worker.src.php');
@unlink(__DIR__ . '/worker-async-cancel.failed');
?>
