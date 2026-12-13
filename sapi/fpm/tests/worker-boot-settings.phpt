--TEST--
FPM: worker mode - what boot configured survives requests that undo it
--SKIPIF--
<?php include "skipif.inc"; if (!extension_loaded("session")) die("skip session required"); ?>
--FILE--
<?php

require_once "tester.inc";

$script = __DIR__ . '/worker-boot-settings.worker.src.php';
file_put_contents($script, <<<'PHP'
<?php
ini_set('precision', '5');
class Handler extends SessionHandler {}
session_set_save_handler(new Handler(), true);
$boot = hrtime(true);
while (php_worker_handle_request(function () use ($boot) {
    if (($_GET['a'] ?? '') === 'undo') {
        ini_restore('precision');
        ini_set('session.save_handler', 'files');
    }
    if (($_GET['a'] ?? '') === 'mem') {
        echo memory_get_usage();
        return;
    }
    echo $boot, ' ', ini_get('precision'), ' ', ini_get('session.save_handler');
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
ping.path = /ping
EOT;

$tester = new FPM\Tester($cfg);
$tester->start();
$tester->expectLogStartNotices();

$get = fn (string $query = '') => $tester->request(query: $query)->getBody();

$before = $get();
$get('a=undo');
var_dump(str_ends_with($before, ' 5 user'), $get() === $before);

$ping = fn () => $tester->request(uri: '/ping', query: 'q=' . str_repeat('a', 2000))->getBody('text/plain');
$ping();
$memory = $get('a=mem');
for ($i = 0; $i < 50; $i++) {
    $ping();
}
var_dump($get('a=mem') === $memory);

$tester->terminate();
$tester->close();

?>
Done
--EXPECT--
bool(true)
bool(true)
bool(true)
Done
--CLEAN--
<?php
require_once "tester.inc";
FPM\Tester::clean();
@unlink(__DIR__ . '/worker-boot-settings.worker.src.php');
?>
