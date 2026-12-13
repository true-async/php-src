--TEST--
FPM: worker mode - shutdown functions, destructors, INI limits and last error are per request
--SKIPIF--
<?php include "skipif.inc"; ?>
--FILE--
<?php

require_once "tester.inc";

$script = __DIR__ . '/worker-request-cleanup.worker.src.php';
file_put_contents($script, <<<'PHP'
<?php
register_shutdown_function(function () { error_log('boot shutdown function ran'); });
$log = [];
class Temp {
    public function __construct(private array &$log) {}
    public function __destruct() { $this->log[] = 'destruct'; }
}

while (php_worker_handle_request(function () use (&$log) {
    if (($_GET['a'] ?? '') === 'dirty') {
        $_GET['object'] = new Temp($log);
        register_shutdown_function(function () use (&$log) {
            $log[] = 'shutdown';
            echo ' from shutdown';
        });
        ini_set('memory_limit', '777M');
        ini_set('error_reporting', '0');
        ini_set('display_errors', '0');
        set_time_limit(7);
        @trigger_error('leftover');
        echo 'dirty';
        return;
    }
    echo json_encode([
        'log' => $log,
        'ini' => [ini_get('memory_limit'), ini_get('error_reporting'), ini_get('display_errors'), ini_get('max_execution_time')],
        'error' => error_get_last(),
    ]);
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

$get = function (string $query = '', array $headers = []) use ($tester) {
    $body = $tester->request(query: $query, headers: $headers)->getBody();
    return json_decode($body, true) ?? $body;
};
$check = function (string $what, mixed $expected, mixed $actual) {
    echo $what, ': ', $expected === $actual ? 'ok' : 'FAILED ' . var_export($actual, true), "\n";
};

$clean = $get();
$check('shutdown output reaches its request', 'dirty from shutdown', $get('a=dirty'));
$after = $get();
$check('ran once, at the end of the request', ['shutdown', 'destruct'], $after['log']);
$check('ini restored', $clean['ini'], $after['ini']);
$check('last error cleared', null, $after['error']);
$check('not run again', ['shutdown', 'destruct'], $get()['log']);

$tester->terminate();
$tester->close();

?>
Done
--EXPECT--
shutdown output reaches its request: ok
ran once, at the end of the request: ok
ini restored: ok
last error cleared: ok
not run again: ok
Done
--CLEAN--
<?php
require_once "tester.inc";
FPM\Tester::clean();
@unlink(__DIR__ . '/worker-request-cleanup.worker.src.php');
?>
