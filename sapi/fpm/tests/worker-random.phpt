--TEST--
FPM: worker mode - a request cannot seed the numbers of the next one
--SKIPIF--
<?php include "skipif.inc"; ?>
--FILE--
<?php

require_once "tester.inc";

$script = __DIR__ . '/worker-random.worker.src.php';
file_put_contents($script, <<<'PHP'
<?php
while (php_worker_handle_request(function () {
    if (($_GET['a'] ?? '') === 'seed') {
        mt_srand(1234);
    }
    echo mt_rand(), ' ', rand();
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

$get = fn (string $query = '') => $tester->request(query: $query)->getBody();

$get('a=seed');
$first = $get();
$get('a=seed');
$check('reseeded', true, $first !== $get());

$tester->terminate();
$tester->close();

?>
Done
--EXPECT--
reseeded: ok
Done
--CLEAN--
<?php
require_once "tester.inc";
FPM\Tester::clean();
@unlink(__DIR__ . '/worker-random.worker.src.php');
?>
