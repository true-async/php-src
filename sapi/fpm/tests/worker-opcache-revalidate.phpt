--TEST--
FPM: worker mode - opcache revalidates files for later requests
--SKIPIF--
<?php include "skipif.inc"; if (!extension_loaded("Zend OPcache")) die("skip opcache required"); ?>
--FILE--
<?php

require_once "tester.inc";

$script = __DIR__ . '/worker-opcache-revalidate.worker.src.php';
$included = __DIR__ . '/worker-opcache-revalidate.included.src.php';
file_put_contents($included, '<?php return "one";');
file_put_contents($script, <<<PHP
<?php
while (php_worker_handle_request(function () {
    echo include '$included';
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
php_admin_value[opcache.validate_timestamps] = 1
php_admin_value[opcache.revalidate_freq] = 1
php_admin_value[opcache.file_update_protection] = 0
EOT;

$tester = new FPM\Tester($cfg);
$tester->start();
$tester->expectLogStartNotices();

echo $tester->request()->getBody(), "\n";
file_put_contents($included, '<?php return "two";');
touch($included, time() + 5);
sleep(2);
echo $tester->request()->getBody(), "\n";

$tester->terminate();
$tester->expectLogTerminatingNotices();
$tester->close();

?>
Done
--EXPECT--
one
two
Done
--CLEAN--
<?php
require_once "tester.inc";
FPM\Tester::clean();
@unlink(__DIR__ . '/worker-opcache-revalidate.worker.src.php');
@unlink(__DIR__ . '/worker-opcache-revalidate.included.src.php');
?>
