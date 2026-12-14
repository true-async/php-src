--TEST--
FPM: worker mode - request_terminate_timeout cancels the request side by side that runs too long
--EXTENSIONS--
true_async
--SKIPIF--
<?php include "skipif.inc"; ?>
--FILE--
<?php

require_once "tester.inc";

$script = __DIR__ . '/worker-async-concurrency-terminate-timeout.worker.src.php';
file_put_contents($script, <<<'PHP'
<?php
while (php_worker_handle_request(function () {
    if ($_GET['id'] === 'busy') {
        // never gives way: only the process manager can stop it
        $end = microtime(true) + 30;
        while (microtime(true) < $end) {
        }
    }
    sleep($_GET['id'] === 'slow' ? 10 : 1);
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
request_terminate_timeout = 2s
worker.script = $script
worker.concurrency = 10
EOT;

$tester = new FPM\Tester($cfg);
$tester->start();
$tester->expectLogStartNotices();

$pid = fn (?string $body): int => (int) explode(' ', $body ?? '')[0];
$child = $pid($tester->request(query: 'id=first')->getBody());

// a request past the limit is cancelled, the others in flight finish
$start = microtime(true);
$responses = $tester->multiRequest([['query' => 'id=slow'], ['query' => 'id=0'], ['query' => 'id=1'],
    ['query' => 'id=2']], readTimeout: 10000, closeAfterRead: true);
$elapsed = microtime(true) - $start;
$slow = array_shift($responses);
echo 'slow: ', $slow->getStatus() ?? 'no status', "\n";
echo 'slow cancelled in time: ', $elapsed < 5 ? 'ok' : sprintf('FAILED %.1f s', $elapsed), "\n";
$ok = 0;
foreach ($responses as $i => $response) {
    $ok += $response->getStatus() === null && $response->getBody() === "$child $i";
}
echo 'others: ', $ok === 3 ? 'all answered by the same child' : "FAILED $ok", "\n";
$tester->expectLogPattern('/child \\d+, request "GET \\/\\S*\\?id=slow" execution timed out \\(2 sec\\), cancelled/');

// requests that overlap for longer than the limit, each of them short: the child is
// busy all the time, which is no reason to stop it
$requests = [];
for ($i = 0; $i < 10; $i++) {
    $requests[] = ['query' => "id=$i", 'connectDelay' => 400000];
}
$responses = $tester->multiRequest($requests, readTimeout: 10000, closeAfterRead: true);
$ok = 0;
foreach ($responses as $i => $response) {
    $ok += $response->getBody() === "$child $i";
}
echo 'overlapping: ', $ok === 10 ? 'all answered by the same child' : "FAILED $ok", "\n";

// a request that never gives way stops the child
$start = microtime(true);
$tester->multiRequest([['query' => 'id=busy']], readTimeout: 20000, errorMessage: 'busy: no response');
$elapsed = microtime(true) - $start;
echo 'busy stopped in time: ', $elapsed < 15 ? 'ok' : sprintf('FAILED %.1f s', $elapsed), "\n";
$after = $pid($tester->request(query: 'id=after')->getBody());
echo 'new child: ', $after !== $child && $after !== 0 ? 'ok' : 'FAILED', "\n";

$tester->terminate();
$tester->close();

?>
Done
--EXPECT--
slow: 500 Internal Server Error
slow cancelled in time: ok
others: all answered by the same child
overlapping: all answered by the same child
busy: no response
busy stopped in time: ok
new child: ok
Done
--CLEAN--
<?php
require_once "tester.inc";
FPM\Tester::clean();
@unlink(__DIR__ . '/worker-async-concurrency-terminate-timeout.worker.src.php');
?>
