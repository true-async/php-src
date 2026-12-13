--TEST--
FPM: worker mode - php_worker_handle_request() requires a worker script
--SKIPIF--
<?php include "skipif.inc"; ?>
--FILE--
<?php

require_once "tester.inc";

$cfg = <<<EOT
[global]
error_log = {{FILE:LOG}}
[unconfined]
listen = {{ADDR}}
pm = static
pm.max_children = 1
EOT;

$code = <<<'PHP'
<?php
try {
    php_worker_handle_request(function () {});
} catch (Error $e) {
    echo $e->getMessage();
}
PHP;

$tester = new FPM\Tester($cfg, $code);
$tester->start();
$tester->expectLogStartNotices();
$tester->request()->expectBody('php_worker_handle_request() can only be called by a worker script, see the "worker.script" pool directive');
$tester->terminate();
$tester->close();

$tester = new FPM\Tester($cfg . "\nworker.script = /does/not/exist.php\n", $code);
$tester->testConfig(expectedPattern: [
    '/unable to read worker.script \'\/does\/not\/exist.php\'/',
    '/FPM initialization failed/',
], silent: true, dumpConfig: false);

?>
Done
--EXPECT--
Done
--CLEAN--
<?php
require_once "tester.inc";
FPM\Tester::clean();
?>
