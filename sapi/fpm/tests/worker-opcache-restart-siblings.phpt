--TEST--
FPM: worker mode - an opcache restart with idle workers neither spins nor stalls
--SKIPIF--
<?php include "skipif.inc"; if (!extension_loaded("Zend OPcache")) die("skip opcache required"); if (PHP_OS_FAMILY !== "Linux") die("skip Linux only"); ?>
--FILE--
<?php

require_once "tester.inc";

$script = __DIR__ . '/worker-opcache-restart-siblings.worker.src.php';
file_put_contents($script, <<<'PHP'
<?php
file_put_contents(__DIR__ . '/worker-opcache-restart-siblings.boots', "boot\n", FILE_APPEND);
while (php_worker_handle_request(function () {
    if (($_GET['a'] ?? '') === 'reset') {
        opcache_reset();
    }
    $status = opcache_get_status(false);
    echo json_encode([$status['restart_pending'], $status['opcache_statistics']['manual_restarts']]);
})) {
}
PHP);

$cfg = <<<EOT
[global]
error_log = {{FILE:LOG}}
[unconfined]
listen = {{ADDR}}
pm = static
pm.max_children = 4
catch_workers_output = yes
worker.script = $script
php_admin_value[opcache.enable] = 1
EOT;

$tester = new FPM\Tester($cfg);
$tester->start();
$tester->expectLogStartNotices();

$check = function (string $what, mixed $expected, mixed $actual) {
    echo $what, ': ', $expected === $actual ? 'ok' : 'FAILED ' . var_export($actual, true), "\n";
};

$boots = __DIR__ . '/worker-opcache-restart-siblings.boots';
$get = fn (string $query = '') => json_decode($tester->request(query: $query)->getBody(), true);

$get();
$check('restart scheduled', true, $get('a=reset')[0]);
sleep(2);
$count = count(file($boots));
$check('no restart loop', true, $count <= 8);
$check('restart carried out', [false, 1], $get());
for ($i = 0; $i < 8; $i++) {
    $get();
}
$check('workers back', true, count(file($boots)) <= 12);

$tester->terminate();
$tester->close();

?>
Done
--EXPECT--
restart scheduled: ok
no restart loop: ok
restart carried out: ok
workers back: ok
Done
--CLEAN--
<?php
require_once "tester.inc";
FPM\Tester::clean();
@unlink(__DIR__ . '/worker-opcache-restart-siblings.worker.src.php');
@unlink(__DIR__ . '/worker-opcache-restart-siblings.boots');
?>
