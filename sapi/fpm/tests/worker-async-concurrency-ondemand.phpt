--TEST--
FPM: worker mode - a child serving requests side by side is counted per request and stops when idle
--EXTENSIONS--
true_async
--SKIPIF--
<?php include "skipif.inc"; ?>
--FILE--
<?php

require_once "tester.inc";

$script = __DIR__ . '/worker-async-concurrency-ondemand.worker.src.php';
file_put_contents($script, <<<'PHP'
<?php
while (php_worker_handle_request(function () {
    sleep(1);
    echo getmypid();
})) {
}
PHP);

$cfg = <<<EOT
[global]
error_log = {{FILE:LOG}}
[unconfined]
listen = {{ADDR}}
pm = ondemand
pm.max_children = 1
pm.process_idle_timeout = 1s
pm.status_path = /status
catch_workers_output = yes
worker.script = $script
worker.concurrency = 10
EOT;

$tester = new FPM\Tester($cfg);
$tester->start();
$tester->expectLogStartNotices();

$responses = $tester->multiRequest(10, readTimeout: 10000, closeAfterRead: true);
$pids = array_unique(array_map(fn ($response) => $response->getBody(), $responses));
echo 'one child: ', count($pids) === 1 && reset($pids) !== '' ? 'ok' : 'FAILED ' . json_encode($pids), "\n";
$child = reset($pids);

// every request is counted, not only the first one after the child was idle
$status = json_decode($tester->request(uri: '/status', query: 'json&full')->getBody('application/json'), true);
echo 'accepted conn: ', $status['accepted conn'] ?? 'none', "\n";
echo 'requests of the child: ', $status['processes'][0]['requests'] ?? 'none', "\n";

// the child is idle once no request is in flight, and stops after process_idle_timeout
usleep(2500000);
$after = $tester->request()->getBody();
echo 'idle child stopped: ', $after !== $child && $after !== '' ? 'ok' : "FAILED $child $after", "\n";

$tester->terminate();
$tester->close();

?>
Done
--EXPECT--
one child: ok
accepted conn: 11
requests of the child: 11
idle child stopped: ok
Done
--CLEAN--
<?php
require_once "tester.inc";
FPM\Tester::clean();
@unlink(__DIR__ . '/worker-async-concurrency-ondemand.worker.src.php');
?>
