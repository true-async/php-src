--TEST--
FPM: worker mode - a client slow to send its request holds up no other with requests side by side
--EXTENSIONS--
true_async
--SKIPIF--
<?php include "skipif.inc"; ?>
--FILE--
<?php

require_once "tester.inc";
require_once "worker-async-raw.inc";

$script = __DIR__ . '/worker-async-concurrency-slow-client.worker.src.php';
file_put_contents($script, <<<'PHP'
<?php
while (php_worker_handle_request(function () {
    echo 'served ', $_GET['id'] ?? '';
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
EOT;

$tester = new FPM\Tester($cfg);
$tester->start();
$tester->expectLogStartNotices();

$connect = fn () => stream_socket_client('tcp://' . $tester->getAddr(), $errno, $errstr, 5);
$timed = function (string $id) use ($tester) {
    $start = hrtime(true);
    $body = $tester->request(query: "id=$id")->getBody();
    $ms = (hrtime(true) - $start) / 1e6;
    echo $body, $ms < 1000 ? '' : " FAILED after {$ms} ms", "\n";
};

// connects and stays silent: the child has taken the connection by now
$silent = $connect();
usleep(200000);
$timed('beside a silent client');

// the client went away: its slot takes the next one, the other is still free
fclose($silent);
usleep(200000);
$silent = $connect();
usleep(200000);
$timed('beside the next silent client');
fclose($silent);
usleep(200000);

// a client that stops in the middle of its parameters is closed in time
$partial = $connect();
$request = worker_async_raw_request($script, 'id=partial');
fwrite($partial, substr($request, 0, 30));
usleep(200000);
$timed('beside a half sent request');
$closed = worker_async_raw_closed_after($partial, 8);
echo 'half sent request closed: ', $closed > 3.5 && $closed < 7 ? 'ok' : "FAILED after {$closed} s", "\n";
fclose($partial);

// a client that sends a second after connecting is served
$late = $connect();
usleep(1000000);
fwrite($late, worker_async_raw_request($script, 'id=late'));
echo worker_async_raw_response($late) ?? 'no response', "\n";
fclose($late);

$tester->terminate();
$tester->close();

?>
Done
--EXPECTF--
served beside a silent client
served beside the next silent client
served beside a half sent request
half sent request closed: ok
%Aserved late
Done
--CLEAN--
<?php
require_once "tester.inc";
FPM\Tester::clean();
@unlink(__DIR__ . '/worker-async-concurrency-slow-client.worker.src.php');
?>
