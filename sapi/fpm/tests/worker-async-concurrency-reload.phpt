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
process_control_timeout = 5s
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

$answered = function (array $responses): string {
    $ok = 0;
    foreach ($responses as $i => $response) {
        $ok += explode(' ', $response->getBody() ?? '')[1] === (string) $i;
    }
    return $ok === count($responses) ? 'all answered' : "FAILED $ok answered";
};
$pid = fn (array $responses): string => explode(' ', $responses[0]->getBody() ?? '')[0];

// a reload while requests are in flight
$responses = $tester->multiRequest(array_slice($requests, 0, 3), readTimeout: 10000,
    afterSend: function () use ($tester) {
        usleep(300000);
        $tester->signal('USR2');
    });
echo 'reload: ', $answered($responses), "\n";
$tester->expectLogReloadingNotices();

// SIGQUIT to the child while requests are in flight
$child = (int) $tester->request(query: 'id=0')->getBody();
$responses = $tester->multiRequest(array_slice($requests, 0, 3), readTimeout: 10000,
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
SIGQUIT: all answered
new child after SIGQUIT: ok
Done
--CLEAN--
<?php
require_once "tester.inc";
FPM\Tester::clean();
@unlink(__DIR__ . '/worker-async-concurrency-reload.worker.src.php');
?>
