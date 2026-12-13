--TEST--
FPM: worker mode - a script that ignores false from php_worker_handle_request() still ends
--SKIPIF--
<?php include "skipif.inc"; ?>
--FILE--
<?php

require_once "tester.inc";

$script = __DIR__ . '/worker-ignores-false.worker.src.php';
file_put_contents($script, <<<'PHP'
<?php
$served = 0;
// does not leave the loop when told to: the next call ends the script
while (true) {
    php_worker_handle_request(function () use (&$served) {
        echo json_encode([getmypid(), ++$served]);
    });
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
pm.max_requests = 2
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

[$a, $b, $c] = [$get(), $get(), $get()];
$check('two requests per child', [1, 2, 1], [$a[1], $b[1], $c[1]]);
$check('new child', [true, true], [$a[0] === $b[0], $b[0] !== $c[0]]);

$tester->terminate();
$tester->close();

?>
Done
--EXPECT--
two requests per child: ok
new child: ok
Done
--CLEAN--
<?php
require_once "tester.inc";
FPM\Tester::clean();
@unlink(__DIR__ . '/worker-ignores-false.worker.src.php');
?>
