--TEST--
FPM: worker mode - status and ping are answered by FPM
--SKIPIF--
<?php include "skipif.inc"; ?>
--FILE--
<?php

require_once "tester.inc";

$script = __DIR__ . '/worker-status-ping.worker.src.php';
file_put_contents($script, <<<'PHP'
<?php
// registered while booting: FPM answering a status or ping request must not drop it
spl_autoload_register(function (string $class) {});
$served = 0;
while (php_worker_handle_request(function () use (&$served) {
    echo ++$served, ':', count(spl_autoload_functions());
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
pm.status_path = /status
ping.path = /ping
ping.response = pong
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

// a ping before the first request the script handles
$tester->ping();
$check('first request after a ping', '1:1', $get());
$tester->ping();
$status = $tester->request(uri: '/status', query: 'json')->getBody('application/json');
$check('status served', 'unconfined', json_decode($status, true)['pool'] ?? null);
$check('handler not called for them', '2:1', $get());

$tester->terminate();
$tester->close();

?>
Done
--EXPECT--
first request after a ping: ok
status served: ok
handler not called for them: ok
Done
--CLEAN--
<?php
require_once "tester.inc";
FPM\Tester::clean();
@unlink(__DIR__ . '/worker-status-ping.worker.src.php');
?>
