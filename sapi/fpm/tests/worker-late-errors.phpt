--TEST--
FPM: worker mode - errors around the handler do not restart the script
--SKIPIF--
<?php include "skipif.inc"; ?>
--FILE--
<?php

require_once "tester.inc";

$script = __DIR__ . '/worker-late-errors.worker.src.php';
file_put_contents($script, <<<'PHP'
<?php
$boot = hrtime(true);
set_error_handler(function (int $level, string $message) {
    throw new ErrorException($message, 0, $level);
});
class Boom {
    public function __destruct() { throw new RuntimeException('from destructor'); }
}
while (php_worker_handle_request(function () use ($boot) {
    switch ($_GET['a'] ?? '') {
        case 'shutdown-exit':
            register_shutdown_function(fn () => exit());
            break;
        case 'shutdown-throw':
            register_shutdown_function(fn () => throw new RuntimeException('from shutdown'));
            break;
        case 'output-exit':
            ob_start(function (string $buffer) { exit(); });
            break;
        case 'destructor-throw':
            $_GET['object'] = new Boom();
            break;
        case 'status':
            exit(255);
    }
    echo $boot;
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
php_value[fastcgi.error_header] = "HTTP/1.1 550 Custom"
ping.path = /ping
php_value[post_max_size] = 1k
EOT;

$tester = new FPM\Tester($cfg);
$tester->start();
$tester->expectLogStartNotices();

$check = function (string $what, mixed $expected, mixed $actual) {
    echo $what, ': ', $expected === $actual ? 'ok' : 'FAILED ' . var_export($actual, true), "\n";
};

$get = fn (string $query = '') => $tester->request(query: $query)->getBody();

$boot = $get();
foreach (['shutdown-exit', 'shutdown-throw', 'output-exit', 'destructor-throw'] as $case) {
    $get("a=$case");
    $check($case, $boot, $get());
}

$tester->request(
    headers: ['CONTENT_TYPE' => 'application/x-www-form-urlencoded', 'CONTENT_LENGTH' => '2000'],
    stdin: 'a=' . str_repeat('x', 1998),
    method: 'POST',
);
$check('oversized body', $boot, $get());

$get('a=status');
$ping = $tester->request(uri: '/ping');
$check('ping after an error status', 'pong', $ping->getBody('text/plain'));
$ping->expectNoHeader('Status');

$tester->terminate();
$tester->close();

?>
Done
--EXPECT--
shutdown-exit: ok
shutdown-throw: ok
output-exit: ok
destructor-throw: ok
oversized body: ok
ping after an error status: ok
Done
--CLEAN--
<?php
require_once "tester.inc";
FPM\Tester::clean();
@unlink(__DIR__ . '/worker-late-errors.worker.src.php');
?>
