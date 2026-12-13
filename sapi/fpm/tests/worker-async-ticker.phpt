--TEST--
FPM: worker mode - a coroutine spawned at boot runs while the child waits for and serves requests
--EXTENSIONS--
true_async
--SKIPIF--
<?php include "skipif.inc"; ?>
--FILE--
<?php

require_once "tester.inc";

$script = __DIR__ . '/worker-async-ticker.worker.src.php';
file_put_contents($script, <<<'PHP'
<?php
use function Async\spawn;
use function Async\delay;

$ticks = 0;
spawn(function () use (&$ticks) {
    while (true) {
        delay(20);
        $ticks++;
    }
});

while (php_worker_handle_request(function () use (&$ticks) {
    $before = $ticks;
    if (isset($_GET['wait'])) {
        delay(300);
    }
    echo json_encode([getmypid(), $before, $ticks]);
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
pm.max_requests = 3
EOT;

$tester = new FPM\Tester($cfg);
$tester->start();
$tester->expectLogStartNotices();

$get = function (string $query = '') use ($tester) {
    $body = $tester->request(query: $query)->getBody();
    return json_decode($body, true) ?? $body;
};
$check = function (string $what, bool $ok, mixed $data) {
    echo $what, ': ', $ok ? 'ok' : 'FAILED ' . json_encode($data), "\n";
};

$first = $get();
usleep(400000);
$second = $get();
$check('ticks while the child waits for a request', $second[1] - $first[2] >= 5, [$first, $second]);

$third = $get('wait');
$check('ticks while a request waits', $third[2] - $third[1] >= 5, $third);

// the third request ended the child's quota: the ticker must not keep it alive
$fourth = $get();
$check('child recycled', is_array($fourth) && $fourth[0] !== $first[0], [$first, $fourth]);

$tester->terminate();
$tester->expectLogTerminatingNotices();
$tester->close();

?>
Done
--EXPECT--
ticks while the child waits for a request: ok
ticks while a request waits: ok
child recycled: ok
Done
--CLEAN--
<?php
require_once "tester.inc";
FPM\Tester::clean();
@unlink(__DIR__ . '/worker-async-ticker.worker.src.php');
?>
