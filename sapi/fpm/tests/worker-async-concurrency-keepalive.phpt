--TEST--
FPM: worker mode - kept connections are reused with requests side by side
--EXTENSIONS--
true_async
--SKIPIF--
<?php include "skipif.inc"; ?>
--FILE--
<?php

require_once "tester.inc";
require_once "worker-async-raw.inc";

$script = __DIR__ . '/worker-async-concurrency-keepalive.worker.src.php';
file_put_contents($script, <<<'PHP'
<?php
$served = 0;
while (php_worker_handle_request(function () use (&$served) {
    $served++;
    if (isset($_GET['wait'])) {
        Async\delay(300);
    }
    echo $_GET['id'] ?? '', ' ', getmypid();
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
$ask = function ($socket, string $id, bool $wait = false) use ($script) {
    fwrite($socket, worker_async_raw_request($script, "id=$id" . ($wait ? '&wait=1' : ''), keep: true));
};

// two clients, each sends three requests on its own connection, side by side
$a = $connect();
$b = $connect();
$pids = [];
for ($i = 1; $i <= 3; $i++) {
    $ask($a, "a$i", true);
    $ask($b, "b$i", true);
    foreach (['a' => $a, 'b' => $b] as $name => $socket) {
        [$id, $pid] = explode(' ', worker_async_raw_body(worker_async_raw_response($socket)) . ' ');
        echo $id, "\n";
        $pids[] = $pid;
    }
}
echo 'one child: ', count(array_unique($pids)) === 1 ? 'ok' : 'FAILED ' . json_encode($pids), "\n";
echo 'connections kept: ', !worker_async_raw_is_closed($a) && !worker_async_raw_is_closed($b) ? 'ok' : 'FAILED', "\n";

// a body the handler does not read stays behind on the connection: the next
// request on it is served all the same, with and without CONTENT_LENGTH;
// b is used here, so that a stays the connection idle longest
foreach ([true, false] as $contentLength) {
    fwrite($b, worker_async_raw_request($script, 'id=post', keep: true, body: str_repeat('x', 5000),
        contentLength: $contentLength));
    $first = worker_async_raw_body(worker_async_raw_response($b));
    $ask($b, 'after');
    $after = worker_async_raw_body(worker_async_raw_response($b));
    echo 'after an unread body', $contentLength ? '' : ' of no length', ': ',
        [$first, $after] === ["post {$pids[0]}", "after {$pids[0]}"] ? 'ok' : 'FAILED ' . json_encode([$first, $after]), "\n";
}

// both slots hold an idle kept connection: a new client is served all the same,
// and the connection idle longest made room for it
$start = hrtime(true);
echo $tester->request(query: 'id=new')->getBody(), "\n";
$ms = (hrtime(true) - $start) / 1e6;
echo 'new client in time: ', $ms < 3000 ? 'ok' : "FAILED after {$ms} ms", "\n";
echo 'longest idle closed: ', worker_async_raw_is_closed($a, 1) ? 'ok' : 'FAILED', "\n";
$ask($b, 'b4');
echo worker_async_raw_body(worker_async_raw_response($b)) === "b4 {$pids[0]}" ? 'other kept: ok' : 'other kept: FAILED', "\n";
fclose($a);
fclose($b);

$tester->terminate();
$tester->close();

?>
Done
--EXPECTF--
a1
b1
a2
b2
a3
b3
one child: ok
connections kept: ok
after an unread body: ok
after an unread body of no length: ok
new %d
new client in time: ok
longest idle closed: ok
other kept: ok
Done
--CLEAN--
<?php
require_once "tester.inc";
FPM\Tester::clean();
@unlink(__DIR__ . '/worker-async-concurrency-keepalive.worker.src.php');
?>
