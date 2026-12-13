--TEST--
FPM: worker mode - request bodies are freed when their request ends
--SKIPIF--
<?php include "skipif.inc"; if (!is_dir("/proc/self/fd")) die("skip needs /proc"); ?>
--FILE--
<?php

require_once "tester.inc";

$script = __DIR__ . '/worker-request-body.worker.src.php';
file_put_contents($script, <<<'PHP'
<?php
$kept = null;
while (php_worker_handle_request(function () use (&$kept) {
    if (($_GET['a'] ?? '') === 'keep') {
        $kept = fopen('php://input', 'r');
        echo strlen(stream_get_contents($kept));
        return;
    }
    if (($_GET['a'] ?? '') === 'read-kept') {
        rewind($kept);
        echo strlen(stream_get_contents($kept));
        return;
    }
    $length = strlen(file_get_contents('php://input'));
    echo json_encode([$length, count(get_resources()), count(glob('/proc/self/fd/*'))]);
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
EOT;

$tester = new FPM\Tester($cfg);
$tester->start();
$tester->expectLogStartNotices();

$check = function (string $what, mixed $expected, mixed $actual) {
    echo $what, ': ', $expected === $actual ? 'ok' : 'FAILED ' . var_export($actual, true), "\n";
};

$post = function (string $query, int $size) use ($tester) {
    $body = 'a=' . str_repeat('x', $size - 2);
    return $tester->request(
        query: $query,
        headers: ['CONTENT_TYPE' => 'application/x-www-form-urlencoded', 'CONTENT_LENGTH' => (string) $size],
        stdin: $body,
        method: 'POST',
    )->getBody();
};

$first = json_decode($post('', 40000), true);
for ($i = 0; $i < 5; $i++) {
    $last = json_decode($post('', 40000), true);
}
$check('body read', 40000, $last[0]);
$check('no stream or descriptor left behind', [$first[1], $first[2]], [$last[1], $last[2]]);
$check('a handle can be opened', '100', $post('a=keep', 100));
$check('and stays usable in a later request', '100', $tester->request(query: 'a=read-kept')->getBody());

$tester->terminate();
$tester->close();

?>
Done
--EXPECT--
body read: ok
no stream or descriptor left behind: ok
a handle can be opened: ok
and stays usable in a later request: ok
Done
--CLEAN--
<?php
require_once "tester.inc";
FPM\Tester::clean();
@unlink(__DIR__ . '/worker-request-body.worker.src.php');
?>
