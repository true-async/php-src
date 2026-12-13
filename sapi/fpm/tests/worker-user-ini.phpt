--TEST--
FPM: worker mode - .user.ini applies to its own requests only
--SKIPIF--
<?php include "skipif.inc"; ?>
--FILE--
<?php

require_once "tester.inc";

$script = __DIR__ . '/worker-user-ini.worker.src.php';
file_put_contents($script, <<<'PHP'
<?php
while (php_worker_handle_request(function () {
    echo ini_get('date.timezone'), '|', ini_get('include_path');
})) {
}
PHP);

$dir = __DIR__ . '/worker-user-ini.dir';
@mkdir($dir);
file_put_contents("$dir/.user.ini", "date.timezone=Europe/Paris\ninclude_path=/tmp\n");
file_put_contents("$dir/index.php", '');

$cfg = <<<EOT
[global]
error_log = {{FILE:LOG}}
[unconfined]
listen = {{ADDR}}
pm = static
pm.max_children = 1
worker.script = $script
php_value[date.timezone] = UTC
EOT;

$tester = new FPM\Tester($cfg);
$tester->start();
$tester->expectLogStartNotices();
$plain = $tester->request()->getBody();
$tester->request(
    headers: ['DOCUMENT_ROOT' => $dir],
    scriptFilename: "$dir/index.php",
)->expectBody('Europe/Paris|/tmp');
$tester->request()->expectBody($plain);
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
@unlink(__DIR__ . '/worker-user-ini.worker.src.php');
@unlink(__DIR__ . '/worker-user-ini.dir/.user.ini');
@unlink(__DIR__ . '/worker-user-ini.dir/index.php');
@rmdir(__DIR__ . '/worker-user-ini.dir');
?>
