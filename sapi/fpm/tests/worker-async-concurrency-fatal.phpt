--TEST--
FPM: worker mode - a fatal error with requests side by side
--EXTENSIONS--
true_async
--SKIPIF--
<?php include "skipif.inc"; ?>
--FILE--
<?php

require_once "tester.inc";

$script = __DIR__ . '/worker-async-concurrency-fatal.worker.src.php';
file_put_contents($script, <<<'PHP'
<?php
$served = 0;
while (php_worker_handle_request(function () use (&$served) {
    $served++;
    if (($_GET['a'] ?? '') === 'slow') {
        usleep(1000000);
    }
    if (($_GET['a'] ?? '') === 'oom') {
        usleep(200000);
        ini_set('memory_limit', '16M');
        str_repeat('x', 32 * 1024 * 1024);
    }
    echo json_encode([getmypid(), $served]);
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
worker.concurrency = 4
php_admin_flag[display_errors] = off
EOT;

$tester = new FPM\Tester($cfg);
$tester->start();
$tester->expectLogStartNotices();

$first = json_decode($tester->request()->getBody(), true);

// the fatal error ends the script under both requests: each gets an error
$responses = $tester->multiRequest([
    ['query' => 'a=slow'],
    ['query' => 'a=oom', 'connectDelay' => 100000],
], readTimeout: 5000, closeAfterRead: true);
echo 'request in flight: ', $responses[0]->getStatus() ?? 'no response', "\n";
echo 'failed request: ', $responses[1]->getStatus() ?? 'no response', "\n";

// the script is booted again in the same child and accepts requests
$after = json_decode($tester->request()->getBody(), true);
echo 'recovered: ', $after === [$first[0], 1] ? 'ok' : 'FAILED ' . json_encode([$first, $after]), "\n";

$tester->terminate();
$tester->close();

?>
Done
--EXPECT--
request in flight: 500 Internal Server Error
failed request: 500 Internal Server Error
recovered: ok
Done
--CLEAN--
<?php
require_once "tester.inc";
FPM\Tester::clean();
@unlink(__DIR__ . '/worker-async-concurrency-fatal.worker.src.php');
?>
