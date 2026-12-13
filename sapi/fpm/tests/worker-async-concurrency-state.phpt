--TEST--
FPM: worker mode - requests side by side keep their own output buffers, coroutines and failures
--EXTENSIONS--
true_async
--SKIPIF--
<?php include "skipif.inc"; ?>
--FILE--
<?php

require_once "tester.inc";

$script = __DIR__ . '/worker-async-concurrency-state.worker.src.php';
file_put_contents($script, <<<'PHP'
<?php
use function Async\spawn;
use function Async\await;

$served = 0;
while (php_worker_handle_request(function () use (&$served) {
    $served++;
    $id = $_GET['id'];
    if ($id === 'fail') {
        usleep(200000);
        throw new RuntimeException('request failed');
    }
    ob_start();
    echo "buffered $id;";
    // a coroutine of the request runs in the request's state
    $child = spawn(function () {
        usleep(300000);
        return $_GET['id'];
    });
    $seen = await($child);
    $buffer = ob_get_clean();
    header("X-Id: $id");
    echo $buffer, " child saw $seen; level ", ob_get_level();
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

$responses = $tester->multiRequest([
    ['query' => 'id=a'],
    ['query' => 'id=fail'],
    ['query' => 'id=b'],
    ['query' => 'id=c'],
], readTimeout: 5000);

foreach ([0 => 'a', 2 => 'b', 3 => 'c'] as $i => $id) {
    $responses[$i]->expectHeader('X-Id', $id);
    echo $responses[$i]->getBody(), "\n";
}
// display_errors is on: the error is the response
echo 'failed request: ', str_contains($responses[1]->getBody() ?? '', 'Uncaught RuntimeException: request failed') ? 'reported' : 'FAILED', "\n";

// the child serves again after the failure
echo $tester->request(query: 'id=d')->getBody(), "\n";

$tester->terminate();
$tester->close();

?>
Done
--EXPECT--
buffered a; child saw a; level 0
buffered b; child saw b; level 0
buffered c; child saw c; level 0
failed request: reported
buffered d; child saw d; level 0
Done
--CLEAN--
<?php
require_once "tester.inc";
FPM\Tester::clean();
@unlink(__DIR__ . '/worker-async-concurrency-state.worker.src.php');
?>
