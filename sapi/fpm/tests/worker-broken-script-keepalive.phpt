--TEST--
FPM: worker mode - a script that never asks for a request answers each client, also on kept connections
--SKIPIF--
<?php include "skipif.inc"; ?>
--FILE--
<?php

require_once "tester.inc";
require_once "worker-async-raw.inc";

$script = __DIR__ . '/worker-broken-script-keepalive.worker.src.php';
file_put_contents($script, "<?php\necho 'no loop';\n");

$cfg = <<<EOT
[global]
error_log = {{FILE:LOG}}
[unconfined]
listen = {{ADDR}}
pm = static
pm.max_children = 1
worker.script = $script
EOT;

$tester = new FPM\Tester($cfg);
$tester->start();
$tester->expectLogStartNotices();

// a web server keeps its connections to FPM open and sends on another one meanwhile
$connect = fn () => stream_socket_client('tcp://' . $tester->getAddr(), $errno, $errstr, 5);
$a = $connect();
fwrite($a, worker_async_raw_request($script, 'id=a', keep: true));
$first = worker_async_raw_response($a);
echo 'first client: ', $first !== null && str_contains($first, 'Status: 500') ? 'ok' : 'FAILED', "\n";
// the server closes the connection; a web server closes its side then, as nginx does
echo 'first connection closed: ', worker_async_raw_is_closed($a, 1) ? 'ok' : 'FAILED', "\n";
fclose($a);

$b = $connect();
$start = hrtime(true);
fwrite($b, worker_async_raw_request($script, 'id=b', keep: true));
$second = worker_async_raw_response($b, 3);
$ms = (hrtime(true) - $start) / 1e6;
echo 'other client answered: ', $second !== null && str_contains($second, 'Status: 500') && $ms < 2000
    ? 'ok' : "FAILED after {$ms} ms", "\n";

fclose($b);
$tester->terminate();
$tester->close();

?>
Done
--EXPECT--
first client: ok
first connection closed: ok
other client answered: ok
Done
--CLEAN--
<?php
require_once "tester.inc";
FPM\Tester::clean();
@unlink(__DIR__ . '/worker-broken-script-keepalive.worker.src.php');
?>
