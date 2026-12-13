--TEST--
FPM: worker mode - a fatal error fails one request and restarts the script
--SKIPIF--
<?php include "skipif.inc"; ?>
--FILE--
<?php

require_once "tester.inc";

$script = __DIR__ . '/worker-fatal-error.worker.src.php';
file_put_contents($script, <<<'PHP'
<?php
register_shutdown_function(function () { echo ' [boot shutdown]'; });
// what the registry records at boot must not outlive the script it belongs to
spl_autoload_register(function (string $class) {});
$served = 0;
$boot = hrtime(true);
while (php_worker_handle_request(function () use (&$served, $boot) {
    $served++;
    if (($_GET['a'] ?? '') === 'throw') {
        register_shutdown_function(function () { echo ' [request shutdown]'; });
        throw new RuntimeException('boom');
    }
    if (($_GET['a'] ?? '') === 'handled') {
        set_exception_handler(function (Throwable $e) { echo 'handled ', $e->getMessage(); });
        throw new RuntimeException('boom');
    }
    if (($_GET['a'] ?? '') === 'oom') {
        ini_set('memory_limit', '16M');
        str_repeat('x', 32 * 1024 * 1024);
    }
    if (($_GET['a'] ?? '') === 'oom-shutdown') {
        register_shutdown_function(function () {
            ini_set('memory_limit', '16M');
            str_repeat('x', 32 * 1024 * 1024);
        });
        return;
    }
    echo json_encode([getmypid(), $served, $boot]);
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
php_admin_flag[display_errors] = off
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

$first = $get();
$response = $tester->request(query: 'a=throw');
$response->expectStatus('500 Internal Server Error');
$check('shutdown functions of the failed request', '[boot shutdown] [request shutdown]', $response->getBody());
$second = $get();
$check('same process', $first[0], $second[0]);
$check('script restarted', [1, true], [$second[1], $second[2] !== $first[2]]);
$handled = $tester->request(query: 'a=handled');
$check('exception handler of the application', 'handled boom', $handled->getBody());
$check('worker kept', [$first[0], 3, $second[2]], $get());
$tester->request(query: 'a=oom')->expectStatus('500 Internal Server Error');
$third = $get();
$check('recovered from out of memory', [$first[0], 1], [$third[0], $third[1]]);
$tester->request(query: 'a=oom-shutdown');
$fourth = $get();
$check('recovered from out of memory in a shutdown function', [$first[0], 1], [$fourth[0], $fourth[1]]);

$tester->terminate();
$tester->close();

?>
Done
--EXPECT--
shutdown functions of the failed request: ok
same process: ok
script restarted: ok
exception handler of the application: ok
worker kept: ok
recovered from out of memory: ok
recovered from out of memory in a shutdown function: ok
Done
--CLEAN--
<?php
require_once "tester.inc";
FPM\Tester::clean();
@unlink(__DIR__ . '/worker-fatal-error.worker.src.php');
?>
