--TEST--
FPM: worker mode - one child serves requests side by side with worker.concurrency
--EXTENSIONS--
true_async
--SKIPIF--
<?php include "skipif.inc"; ?>
--FILE--
<?php

require_once "tester.inc";

$script = __DIR__ . '/worker-async-concurrency.worker.src.php';
file_put_contents($script, <<<'PHP'
<?php
while (php_worker_handle_request(function () {
    sleep(1);
    // read after the others ran: each request still sees its own
    header('X-Id: ' . $_GET['id']);
    echo 'id ', $_GET['id'];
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
worker.concurrency = 10
EOT;

$tester = new FPM\Tester($cfg);
$tester->start();
$tester->expectLogStartNotices();

$requests = [];
for ($i = 0; $i < 10; $i++) {
    $requests[] = ['query' => "id=$i"];
}

$start = microtime(true);
$responses = $tester->multiRequest($requests, readTimeout: 10000);
$elapsed = microtime(true) - $start;

foreach ($responses as $i => $response) {
    $response->expectHeader('X-Id', (string) $i);
    echo $response->getBody(), "\n";
}
// one after another they take 10 s
echo 'side by side: ', $elapsed < 3 ? 'ok' : sprintf('FAILED %.1f s', $elapsed), "\n";

$tester->terminate();
$tester->expectLogTerminatingNotices();
$tester->close();

?>
Done
--EXPECT--
id 0
id 1
id 2
id 3
id 4
id 5
id 6
id 7
id 8
id 9
side by side: ok
Done
--CLEAN--
<?php
require_once "tester.inc";
FPM\Tester::clean();
@unlink(__DIR__ . '/worker-async-concurrency.worker.src.php');
?>
