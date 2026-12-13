--TEST--
FPM: worker mode - requests side by side with the same session wait for its lock in turn
--EXTENSIONS--
true_async
session
--SKIPIF--
<?php include "skipif.inc"; ?>
--FILE--
<?php

require_once "tester.inc";

$script = __DIR__ . '/worker-async-concurrency-session.worker.src.php';
$sessions = __DIR__ . '/worker-async-concurrency-session.sessions';
@mkdir($sessions);
file_put_contents($script, <<<PHP
<?php
ini_set('session.save_path', '$sessions');
ini_set('session.use_strict_mode', '0');
while (php_worker_handle_request(function () {
    session_id('shared');
    session_start();
    \$_SESSION['hits'] = (\$_SESSION['hits'] ?? 0) + 1;
    // holds the lock while it waits: the other request waits for it
    usleep(300000);
    echo \$_GET['id'], ' hit ', \$_SESSION['hits'];
    session_write_close();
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
EOT;

$tester = new FPM\Tester($cfg);
$tester->start();
$tester->expectLogStartNotices();

$responses = $tester->multiRequest([['query' => 'id=a'], ['query' => 'id=b']], readTimeout: 5000);
// the order the lock is taken in is not fixed
$hits = array_map(fn($response) => preg_replace('/^\w hit /', 'hit ', $response->getBody()), $responses);
sort($hits);
echo implode("\n", $hits), "\n";

$tester->terminate();
$tester->expectLogTerminatingNotices();
$tester->close();

?>
Done
--EXPECT--
hit 1
hit 2
Done
--CLEAN--
<?php
require_once "tester.inc";
FPM\Tester::clean();
@unlink(__DIR__ . '/worker-async-concurrency-session.worker.src.php');
$sessions = __DIR__ . '/worker-async-concurrency-session.sessions';
foreach (glob("$sessions/*") ?: [] as $file) {
    @unlink($file);
}
@rmdir($sessions);
?>
