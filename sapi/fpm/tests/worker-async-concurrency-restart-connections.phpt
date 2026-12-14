--TEST--
FPM: worker mode - connections taken before the script restarts are served by its next run
--EXTENSIONS--
true_async
--SKIPIF--
<?php include "skipif.inc"; ?>
--FILE--
<?php

require_once "tester.inc";
require_once "worker-async-raw.inc";

$script = __DIR__ . '/worker-async-concurrency-restart-connections.worker.src.php';
file_put_contents($script, <<<'PHP'
<?php
$served = 0;
while (php_worker_handle_request(function () use (&$served) {
    $served++;
    if (($_GET['a'] ?? '') === 'throw') {
        throw new RuntimeException('restart');
    }
    echo getmypid(), ' ', $served;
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
worker.concurrency = 2
php_admin_flag[display_errors] = off
EOT;

$tester = new FPM\Tester($cfg);
$tester->start();
$tester->expectLogStartNotices();

$pid = explode(' ', $tester->request()->getBody())[0];

// taken by the child, but its request comes only after the script restarted
$waiting = stream_socket_client('tcp://' . $tester->getAddr(), $errno, $errstr, 5);
usleep(200000);
$tester->request(query: 'a=throw')->expectStatus('500 Internal Server Error');
usleep(300000);
fwrite($waiting, worker_async_raw_request($script, ''));
$response = worker_async_raw_response($waiting);
fclose($waiting);
$body = $response === null ? 'no response' : substr($response, strpos($response, "\r\n\r\n") + 4);
echo 'served by the next run: ', $body === "$pid 1" ? 'ok' : "FAILED $body", "\n";

$tester->terminate();
$tester->close();

?>
Done
--EXPECT--
served by the next run: ok
Done
--CLEAN--
<?php
require_once "tester.inc";
FPM\Tester::clean();
@unlink(__DIR__ . '/worker-async-concurrency-restart-connections.worker.src.php');
?>
