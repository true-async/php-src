--TEST--
FPM: worker mode - requests in flight side by side are answered when pm.max_requests is reached
--EXTENSIONS--
true_async
--SKIPIF--
<?php include "skipif.inc"; ?>
--FILE--
<?php

require_once "tester.inc";

$script = __DIR__ . '/worker-async-concurrency-max-requests.worker.src.php';
file_put_contents($script, <<<'PHP'
<?php
$served = 0;
while (php_worker_handle_request(function () use (&$served) {
    $served++;
    sleep(1);
    echo getmypid(), ' ', $_GET['id'];
})) {
}
PHP);

$cfg = <<<EOT
[global]
error_log = {{FILE:LOG}}
pid = {{FILE:PID}}
[unconfined]
listen = {{ADDR}}
pm = static
pm.max_children = 1
catch_workers_output = yes
worker.script = $script
worker.concurrency = 10
pm.max_requests = 3
EOT;

$tester = new FPM\Tester($cfg);
$tester->start();
$tester->expectLogStartNotices();

$requests = [];
for ($i = 0; $i < 10; $i++) {
    $requests[] = ['query' => "id=$i"];
}

$answered = function (array $responses): string {
    $ok = 0;
    foreach ($responses as $i => $response) {
        $ok += explode(' ', $response->getBody() ?? '')[1] === (string) $i;
    }
    return $ok === count($responses) ? 'all answered' : "FAILED $ok answered";
};
// pm.max_requests: the child takes no more than it may serve, the rest wait for the next child
$responses = $tester->multiRequest($requests, readTimeout: 10000, closeAfterRead: true);
echo 'max_requests: ', $answered($responses), "\n";
$pids = array_unique(array_map(fn ($response) => explode(' ', $response->getBody() ?? '')[0], $responses));
echo 'children used: ', count($pids) >= 4 ? 'ok' : 'FAILED ' . count($pids), "\n";

$tester->terminate();
$tester->close();

?>
Done
--EXPECT--
max_requests: all answered
children used: ok
Done
--CLEAN--
<?php
require_once "tester.inc";
FPM\Tester::clean();
@unlink(__DIR__ . '/worker-async-concurrency-max-requests.worker.src.php');
?>
