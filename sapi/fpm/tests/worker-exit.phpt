--TEST--
FPM: worker mode - exit() and fastcgi_finish_request() end a request, not the worker
--SKIPIF--
<?php include "skipif.inc"; ?>
--FILE--
<?php

require_once "tester.inc";

$script = __DIR__ . '/worker-exit.worker.src.php';
file_put_contents($script, <<<'PHP'
<?php
$served = 0;
while (php_worker_handle_request(function () use (&$served) {
    $served++;
    switch ($_GET['a'] ?? '') {
        case 'exit':
            http_response_code(201);
            echo 'before exit';
            exit;
        case 'finish':
            echo 'sent';
            fastcgi_finish_request();
            echo 'discarded';
            return;
    }
    echo $served;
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

$tester->request(query: 'a=exit')->expectStatus('201 Created')->expectBody('before exit');
$check('worker survived exit', 2, $get());
$check('finished early', 'sent', $get('a=finish'));
$check('worker survived finish', 4, $get());

$tester->terminate();
$tester->close();

?>
Done
--EXPECT--
worker survived exit: ok
finished early: ok
worker survived finish: ok
Done
--CLEAN--
<?php
require_once "tester.inc";
FPM\Tester::clean();
@unlink(__DIR__ . '/worker-exit.worker.src.php');
?>
