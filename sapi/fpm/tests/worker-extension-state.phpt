--TEST--
FPM: worker mode - extension state of one request does not reach the next
--SKIPIF--
<?php include "skipif.inc"; foreach (["mbstring", "libxml", "SimpleXML"] as $e) if (!extension_loaded($e)) die("skip $e required"); ?>
--FILE--
<?php

require_once "tester.inc";

$script = __DIR__ . '/worker-extension-state.worker.src.php';
file_put_contents($script, <<<'PHP'
<?php
mb_internal_encoding('ISO-8859-15');
date_default_timezone_set('Europe/Paris');
libxml_use_internal_errors(true);
putenv('FPM_TEST_BOOT=boot');

while (php_worker_handle_request(function () {
    if (($_GET['a'] ?? '') === 'dirty') {
        mt_srand(1234);
        strtok('secret-token rest', ' ');
        json_decode('{');
        simplexml_load_string('<secret');
        mb_internal_encoding('UTF-16');
        mb_substitute_character(0x41);
        date_default_timezone_set('Asia/Tokyo');
        putenv('FPM_TEST_BOOT=request');
        putenv('FPM_TEST_REQUEST=1');
        setlocale(LC_ALL, 'C.UTF-8');
        umask(0);
        ini_set('precision', '3');
        set_include_path('/request');
        output_add_rewrite_var('token', 'secret');
        echo 'dirty';
        return;
    }
    mt_srand();
    echo json_encode([
        'strtok' => @strtok(' '),
        'json' => json_last_error(),
        'libxml' => count(libxml_get_errors()),
        'mbstring' => [mb_internal_encoding(), mb_substitute_character()],
        'timezone' => date_default_timezone_get(),
        'env' => [getenv('FPM_TEST_BOOT'), getenv('FPM_TEST_REQUEST')],
        'locale' => setlocale(LC_ALL, '0'),
        'umask' => umask(),
        'ini' => [ini_get('precision'), get_include_path()],
        'link' => '<a href="page">',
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

$check = function (string $what, mixed $expected, mixed $actual) {
    echo $what, ': ', $expected === $actual ? 'ok' : 'FAILED ' . var_export($actual, true), "\n";
};

$get = fn (string $query = '') => $tester->request(query: $query)->getBody();

$clean = $get();
$get('a=dirty');
$after = json_decode($get(), true);
foreach (json_decode($clean, true) as $key => $value) {
    $check($key, $value, $after[$key]);
}

$get('a=dirty');
$seeded = $tester->request(query: '')->getBody();
$check('stays clean', $clean, $seeded);

$tester->terminate();
$tester->close();

?>
Done
--EXPECT--
strtok: ok
json: ok
libxml: ok
mbstring: ok
timezone: ok
env: ok
locale: ok
umask: ok
ini: ok
link: ok
stays clean: ok
Done
--CLEAN--
<?php
require_once "tester.inc";
FPM\Tester::clean();
@unlink(__DIR__ . '/worker-extension-state.worker.src.php');
?>
