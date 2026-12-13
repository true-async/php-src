--TEST--
FPM: worker mode - an opcache restart restarts the worker script
--SKIPIF--
<?php include "skipif.inc"; if (!extension_loaded("Zend OPcache")) die("skip opcache required"); ?>
--FILE--
<?php

require_once "tester.inc";

$script = __DIR__ . '/worker-opcache-restart.worker.src.php';
file_put_contents($script, <<<'PHP'
<?php
$boot = hrtime(true);
while (php_worker_handle_request(function () use ($boot) {
    if (($_GET['a'] ?? '') === 'reset') {
        opcache_reset();
    }
    $status = opcache_get_status(false);
    echo json_encode([getmypid(), $boot, $status['restart_pending'], $status['opcache_statistics']['manual_restarts']]);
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
php_admin_value[opcache.enable] = 1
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

$first = $get();
$reset = $get('a=reset');
$check('restart scheduled', [true, $first[1]], [$reset[2], $reset[1]]);
$after = $get();
$check('same process', $first[0], $after[0]);
$check('script restarted', true, $after[1] !== $first[1]);
$check('restart carried out', [false, 1], [$after[2], $after[3]]);
$check('stays up', $after[1], $get()[1]);

$tester->terminate();
$tester->close();

?>
Done
--EXPECT--
restart scheduled: ok
same process: ok
script restarted: ok
restart carried out: ok
stays up: ok
Done
--CLEAN--
<?php
require_once "tester.inc";
FPM\Tester::clean();
@unlink(__DIR__ . '/worker-opcache-restart.worker.src.php');
?>
