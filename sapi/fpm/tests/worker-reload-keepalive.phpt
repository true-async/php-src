--TEST--
FPM: worker mode - keep-alive connections and graceful reload
--SKIPIF--
<?php include "skipif.inc"; ?>
--FILE--
<?php

require_once "tester.inc";

$script = __DIR__ . '/worker-reload-keepalive.worker.src.php';
file_put_contents($script, <<<'PHP'
<?php
$served = 0;
while (php_worker_handle_request(function () use (&$served) {
    echo getmypid(), ' ', ++$served;
})) {
}
PHP);

$cfg = <<<EOT
[global]
error_log = {{FILE:LOG}}
pid = {{FILE:PID}}
[unconfined]
listen = {{ADDR}}
pm = static
pm.max_children = 1
catch_workers_output = yes
worker.script = $script
pm.status_path = /status
EOT;

$tester = new FPM\Tester($cfg);
$tester->start();
$tester->expectLogStartNotices();

$get = fn (bool $keep = false) => explode(' ', $tester->request(connKeepAlive: $keep)->getBody());
$check = function (string $what, mixed $expected, mixed $actual) {
    echo $what, ': ', $expected === $actual ? 'ok' : 'FAILED ' . var_export($actual, true), "\n";
};

$first = $get(true);
$second = $get(true);
$check('same connection, same worker', [$first[0], '2'], $second);

$tester->signal('USR2');
$tester->expectLogReloadingNotices();
$after = $get();
$check('reload boots a new worker', [true, '1'], [$after[0] !== $first[0], $after[1]]);

$tester->terminate();
$tester->close();

?>
Done
--EXPECT--
same connection, same worker: ok
reload boots a new worker: ok
Done
--CLEAN--
<?php
require_once "tester.inc";
FPM\Tester::clean();
@unlink(__DIR__ . '/worker-reload-keepalive.worker.src.php');
?>
