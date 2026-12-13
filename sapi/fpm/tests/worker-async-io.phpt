--TEST--
FPM: worker mode - coroutines run while FastCGI waits, and share the request's connection
--EXTENSIONS--
true_async
--SKIPIF--
<?php include "skipif.inc"; ?>
--FILE--
<?php

require_once "tester.inc";

$script = __DIR__ . '/worker-async-io.worker.src.php';
file_put_contents($script, <<<'PHP'
<?php
use function Async\spawn;
use function Async\delay;
use function Async\await;

$ticks = 0;
spawn(function () use (&$ticks) {
    while (true) {
        delay(20);
        $ticks++;
    }
});

$last = 0;
while (php_worker_handle_request(function () use (&$ticks, &$last) {
    if (isset($_GET['two'])) {
        // both write more than a socket buffer holds: their records must not mix
        $a = spawn(fn() => print(str_repeat('a', 300000)));
        $b = spawn(fn() => print(str_repeat('b', 300000)));
        await($a);
        await($b);
        return;
    }
    echo $ticks - $last;
    $last = $ticks;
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
EOT;

$tester = new FPM\Tester($cfg);
$tester->start();
$tester->expectLogStartNotices();

$tester->request()->getBody();
// the request arrives 400 ms after the connection: the child waits to read it
$since = (int) $tester->request(writeDelay: 400)->getBody();
echo 'ticks while the request is read: ', $since >= 5 ? 'ok' : "FAILED $since", "\n";

$body = $tester->request(query: 'two')->getBody();
$a = str_repeat('a', 300000);
$b = str_repeat('b', 300000);
echo 'records of two coroutines do not mix: ', $body === $a . $b || $body === $b . $a ? 'ok' : 'FAILED ' . strlen($body), "\n";

$tester->terminate();
$tester->expectLogTerminatingNotices();
$tester->close();

?>
Done
--EXPECT--
ticks while the request is read: ok
records of two coroutines do not mix: ok
Done
--CLEAN--
<?php
require_once "tester.inc";
FPM\Tester::clean();
@unlink(__DIR__ . '/worker-async-io.worker.src.php');
?>
