--TEST--
FPM: worker mode - a client slow to send its request holds up no other with requests side by side
--EXTENSIONS--
true_async
--SKIPIF--
<?php include "skipif.inc"; ?>
--FILE--
<?php

require_once "tester.inc";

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
worker.concurrency = 4
EOT;

$tester = new FPM\Tester($cfg);
$tester->start();
$tester->expectLogStartNotices();

// connects and stays silent: the child has taken the connection by now
$silent = stream_socket_client('tcp://' . $tester->getAddr(), $errno, $errstr, 5);
usleep(200000);

$start = hrtime(true);
$body = $tester->request(query: 'id=fast')->getBody();
$ms = (hrtime(true) - $start) / 1e6;
echo $body, "\n";
echo 'not held up: ', $ms < 1000 ? 'ok' : "FAILED {$ms} ms", "\n";

fclose($silent);
// the slow client went away: its slot serves the next ones
for ($i = 0; $i < 5; $i++) {
    $tester->request(query: "id=$i")->expectBody("served $i");
}

$tester->terminate();
$tester->close();

?>
Done
--EXPECT--
served fast
not held up: ok
Done
--CLEAN--
<?php
require_once "tester.inc";
FPM\Tester::clean();
@unlink(__DIR__ . '/worker-async-concurrency-slow-client.worker.src.php');
?>
