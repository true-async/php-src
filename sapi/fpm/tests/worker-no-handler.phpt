--TEST--
FPM: worker mode - a script that never asks for a request answers with 500
--SKIPIF--
<?php include "skipif.inc"; ?>
--FILE--
<?php

require_once "tester.inc";

$script = __DIR__ . '/worker-no-handler.worker.src.php';
file_put_contents($script, <<<'PHP'
<?php
undefined_function_while_booting();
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
php_admin_flag[log_errors] = on
EOT;

$tester = new FPM\Tester($cfg);
$tester->start();
$tester->expectLogStartNotices();

$tester->request()->expectStatus('500 Internal Server Error');
$tester->expectLogPattern('/undefined function undefined_function_while_booting/');
$tester->request()->expectStatus('500 Internal Server Error');

$tester->terminate();
$tester->close();

?>
Done
--EXPECT--
Done
--CLEAN--
<?php
require_once "tester.inc";
FPM\Tester::clean();
@unlink(__DIR__ . '/worker-no-handler.worker.src.php');
?>
