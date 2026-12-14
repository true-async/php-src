--TEST--
FPM: worker mode - an opcache restart with requests side by side waits for the ones in flight
--EXTENSIONS--
true_async
--SKIPIF--
<?php include "skipif.inc"; if (!extension_loaded("Zend OPcache")) die("skip opcache required"); ?>
--FILE--
<?php

require_once "tester.inc";

$script = __DIR__ . '/worker-async-concurrency-opcache.worker.src.php';
file_put_contents($script, <<<'PHP'
<?php
$boot = hrtime(true);
while (php_worker_handle_request(function () use ($boot) {
    if ($_GET['id'] === 'reset') {
        opcache_reset();
    } elseif ($_GET['id'] === 'slow') {
        sleep(1);
    }
    $status = opcache_get_status(false);
    echo json_encode([getmypid(), $boot, $_GET['id'], $status['restart_pending'],
        $status['opcache_statistics']['manual_restarts']]);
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
php_admin_value[opcache.enable] = 1
EOT;

$tester = new FPM\Tester($cfg);
$tester->start();
$tester->expectLogStartNotices();

$get = fn (string $id) => json_decode($tester->request(query: "id=$id")->getBody() ?? '', true);
$first = $get('first');

// a request in flight while another one resets the cache
$responses = $tester->multiRequest([['query' => 'id=slow'], ['query' => 'id=reset', 'connectDelay' => 200000]],
    readTimeout: 10000, closeAfterRead: true);
[$slow, $reset] = array_map(fn ($response) => json_decode($response->getBody() ?? '', true), $responses);
echo 'in flight answered: ', ($slow[2] ?? '') === 'slow' && $slow[1] === $first[1] ? 'ok' : 'FAILED', "\n";
echo 'restart scheduled: ', ($reset[3] ?? null) === true ? 'ok' : 'FAILED', "\n";

$after = $get('after');
echo 'same process: ', $after[0] === $first[0] ? 'ok' : 'FAILED', "\n";
echo 'script restarted: ', $after[1] !== $first[1] ? 'ok' : 'FAILED', "\n";
echo 'restart carried out: ', [$after[3], $after[4]] === [false, 1] ? 'ok' : 'FAILED ' . json_encode($after), "\n";

$tester->terminate();
$tester->close();

?>
Done
--EXPECT--
in flight answered: ok
restart scheduled: ok
same process: ok
script restarted: ok
restart carried out: ok
Done
--CLEAN--
<?php
require_once "tester.inc";
FPM\Tester::clean();
@unlink(__DIR__ . '/worker-async-concurrency-opcache.worker.src.php');
?>
