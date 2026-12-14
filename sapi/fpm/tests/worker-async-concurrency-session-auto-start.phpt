--TEST--
FPM: worker mode - session.auto_start with requests side by side starts each request's own session
--EXTENSIONS--
true_async
session
--SKIPIF--
<?php include "skipif.inc"; ?>
--FILE--
<?php

require_once "tester.inc";

$script = __DIR__ . '/worker-async-concurrency-session-auto-start.worker.src.php';
$sessions = __DIR__ . '/worker-async-concurrency-session-auto-start.sessions';
@mkdir($sessions);
file_put_contents($script, <<<'PHP'
<?php
while (php_worker_handle_request(function () {
    $_SESSION['n'] = ($_SESSION['n'] ?? 0) + 1;
    // the other request starts its session meanwhile
    usleep(300000);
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
worker.concurrency = 4
php_value[session.auto_start] = 1
php_value[session.use_strict_mode] = 0
php_value[session.save_path] = $sessions
EOT;

$tester = new FPM\Tester($cfg);
$tester->start();
$tester->expectLogStartNotices();

$cookie = fn (string $id) => ['headers' => ['HTTP_COOKIE' => "PHPSESSID=$id"]];
$responses = $tester->multiRequest([$cookie('first'), $cookie('second')], readTimeout: 5000, closeAfterRead: true);
echo $responses[0]->getBody(), "\n", $responses[1]->getBody(), "\n";
echo $tester->request(headers: ['HTTP_COOKIE' => 'PHPSESSID=first'])->getBody(), "\n";

$tester->terminate();
$tester->close();

?>
Done
--EXPECT--
first 1
second 1
first 2
Done
--CLEAN--
<?php
require_once "tester.inc";
FPM\Tester::clean();
@unlink(__DIR__ . '/worker-async-concurrency-session-auto-start.worker.src.php');
$sessions = __DIR__ . '/worker-async-concurrency-session-auto-start.sessions';
foreach (glob("$sessions/*") ?: [] as $file) {
    @unlink($file);
}
@rmdir($sessions);
?>
