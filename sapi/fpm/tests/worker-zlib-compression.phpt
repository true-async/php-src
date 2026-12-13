--TEST--
FPM: worker mode - compression follows the Accept-Encoding of each request
--SKIPIF--
<?php include "skipif.inc"; if (!extension_loaded("zlib")) die("skip zlib required"); ?>
--FILE--
<?php

require_once "tester.inc";

$script = __DIR__ . '/worker-zlib-compression.worker.src.php';
file_put_contents($script, <<<'PHP'
<?php
while (php_worker_handle_request(function () {
    echo str_repeat('compress me ', 10);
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
php_admin_value[zlib.output_compression] = On
EOT;

$tester = new FPM\Tester($cfg);
$tester->start();
$tester->expectLogStartNotices();

$request = function (array $headers) use ($tester) {
    $response = $tester->request(headers: $headers);
    $raw = (new ReflectionProperty($response, 'data'))->getValue($response)['response'];
    [$head, $body] = explode("\r\n\r\n", $raw, 2);
    $gzipped = str_contains($head, 'Content-Encoding: gzip');
    echo $gzipped ? 'gzip ' : 'plain ', ($gzipped ? gzdecode($body) : $body) === str_repeat('compress me ', 10) ? "ok\n" : "FAILED\n";
};
$request(['HTTP_ACCEPT_ENCODING' => 'gzip']);
$request([]);
$request(['HTTP_ACCEPT_ENCODING' => 'gzip']);

$tester->terminate();
$tester->close();

?>
Done
--EXPECT--
gzip ok
plain ok
gzip ok
Done
--CLEAN--
<?php
require_once "tester.inc";
FPM\Tester::clean();
@unlink(__DIR__ . '/worker-zlib-compression.worker.src.php');
?>
