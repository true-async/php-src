--TEST--
FPM: worker mode - request bodies are read per request
--SKIPIF--
<?php include "skipif.inc"; ?>
--FILE--
<?php

require_once "tester.inc";

$script = __DIR__ . '/worker-post.worker.src.php';
file_put_contents($script, <<<'PHP'
<?php
while (php_worker_handle_request(function () {
    echo json_encode(['post' => $_POST, 'input' => file_get_contents('php://input')]);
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

$get = function (string $query = '', array $headers = []) use ($tester) {
    $body = $tester->request(query: $query, headers: $headers)->getBody();
    return json_decode($body, true) ?? $body;
};
$check = function (string $what, mixed $expected, mixed $actual) {
    echo $what, ': ', $expected === $actual ? 'ok' : 'FAILED ' . var_export($actual, true), "\n";
};

$post = function (string $body) use ($tester) {
    return json_decode($tester->request(
        headers: ['CONTENT_TYPE' => 'application/x-www-form-urlencoded'],
        stdin: $body,
        method: 'POST',
    )->getBody(), true);
};
$check('first', ['post' => ['a' => '1'], 'input' => 'a=1'], $post('a=1'));
$check('second', ['post' => ['b' => '2'], 'input' => 'b=2'], $post('b=2'));
$check('get after post', ['post' => [], 'input' => ''], $get());

$tester->terminate();
$tester->close();

?>
Done
--EXPECT--
first: ok
second: ok
get after post: ok
Done
--CLEAN--
<?php
require_once "tester.inc";
FPM\Tester::clean();
@unlink(__DIR__ . '/worker-post.worker.src.php');
?>
