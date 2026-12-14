--TEST--
FPM: worker mode - requests in flight side by side are answered on reload and SIGQUIT
--EXTENSIONS--
true_async
--SKIPIF--
<?php include "skipif.inc"; ?>
--FILE--
<?php

require_once "tester.inc";

$script = __DIR__ . '/worker-async-concurrency-reload.worker.src.php';
file_put_contents($script, <<<'PHP'
<?php
while (php_worker_handle_request(function () {
    sleep(1);
    echo getmypid(), ' ', $_GET['id'];
})) {
}
PHP);

$cfg = <<<EOT
[global]
error_log = {{FILE:LOG}}
pid = {{FILE:PID}}
process_control_timeout = 20s
[unconfined]
listen = {{ADDR}}
pm = static
pm.max_children = 1
catch_workers_output = yes
worker.script = $script
worker.concurrency = 12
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
$pid = fn (?string $body): int => (int) explode(' ', $body ?? '')[0];

// a reload while requests are in flight; a request that comes meanwhile is not
// taken by the child that drains, though it has free slots
$start = microtime(true);
exec(sprintf('(sleep 0.3; kill -USR2 %d) > /dev/null 2>&1 &', $tester->getPid()));
$responses = $tester->multiRequest([...$requests, ['query' => 'id=late', 'connectDelay' => 500000]],
    readTimeout: 10000, closeAfterRead: true);
$late = array_pop($responses)->getBody();
$elapsed = microtime(true) - $start;
echo 'reload: ', $answered($responses), "\n";
echo 'request during the reload: ', match (true) {
    !str_ends_with($late ?? '', ' late') => 'FAILED ' . var_export($late, true),
    $pid($late) === $pid($responses[0]->getBody()) => 'FAILED old child',
    default => 'new child',
}, "\n";
// the old child exits once its requests are done, it is not killed after process_control_timeout
echo 'reload time: ', $elapsed < 10 ? 'ok' : sprintf('FAILED %.1f s', $elapsed), "\n";
$tester->expectLogReloadingNotices();

// SIGQUIT to the child while requests are in flight
$child = (int) $tester->request(query: 'id=0')->getBody();
$responses = $tester->multiRequest($requests, readTimeout: 10000,
    afterSend: function () use ($tester, $child) {
        usleep(300000);
        $tester->signal('QUIT', $child);
    });
echo 'SIGQUIT: ', $answered($responses), "\n";
$after = (int) $tester->request(query: 'id=0')->getBody();
echo 'new child after SIGQUIT: ', $after !== $child ? 'ok' : 'FAILED', "\n";

$tester->terminate();
$tester->close();

?>
Done
--EXPECT--
reload: all answered
request during the reload: new child
reload time: ok
SIGQUIT: all answered
new child after SIGQUIT: ok
Done
--CLEAN--
<?php
require_once "tester.inc";
FPM\Tester::clean();
@unlink(__DIR__ . '/worker-async-concurrency-reload.worker.src.php');
?>
