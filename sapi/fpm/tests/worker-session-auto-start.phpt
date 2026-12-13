--TEST--
FPM: worker mode - session.auto_start works from the first request
--SKIPIF--
<?php include "skipif.inc"; if (!extension_loaded("session")) die("skip session required"); ?>
--FILE--
<?php

require_once "tester.inc";

$script = __DIR__ . '/worker-session-auto-start.worker.src.php';
file_put_contents($script, <<<'PHP'
<?php
while (php_worker_handle_request(function () {
    $_SESSION['n'] = ($_SESSION['n'] ?? 0) + 1;
    echo session_id(), ' ', $_SESSION['n'];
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
php_value[session.auto_start] = 1
php_value[session.use_strict_mode] = 0
EOT;

$tester = new FPM\Tester($cfg);
$tester->start();
$tester->expectLogStartNotices();

$get = fn () => $tester->request(headers: ['HTTP_COOKIE' => 'PHPSESSID=workerautostart' . getmypid()])->getBody();

$id = 'workerautostart' . getmypid();
var_dump($get() === "$id 1", $get() === "$id 2");

$tester->terminate();
$tester->close();

?>
Done
--EXPECT--
bool(true)
bool(true)
Done
--CLEAN--
<?php
require_once "tester.inc";
FPM\Tester::clean();
@unlink(__DIR__ . '/worker-session-auto-start.worker.src.php');
?>
