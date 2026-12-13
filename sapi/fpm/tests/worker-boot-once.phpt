--TEST--
FPM: worker mode - script boots once and request state is reset
--SKIPIF--
<?php include "skipif.inc"; ?>
--FILE--
<?php

require_once "tester.inc";

$script = __DIR__ . '/worker-boot-once.worker.src.php';
file_put_contents($script, <<<'PHP'
<?php
$_ENV['SET_AT_BOOT'] = 'boot';
$boot = hrtime(true);
$served = 0;
$bootScript = $_SERVER['SCRIPT_FILENAME'] === __FILE__;
$bootFlag = $_SERVER['FPM_WORKER'] ?? null;
echo "output while booting\n";
header('X-Boot: ignored');

$handler = function () use ($boot, &$served, $bootScript, $bootFlag) {
    $served++;
    if (($_GET['a'] ?? '') === 'dirty') {
        http_response_code(403);
        header('X-Leak: 1');
        $_GET['leak'] = $_SERVER['LEAK'] = 'x';
        ob_start();
        ob_start();
    }
    if (($_GET['a'] ?? '') === 'dirty') {
        echo json_encode(['dirty' => true]);
        return;
    }
    echo json_encode([
        'boot' => $boot,
        'served' => $served,
        'pid' => getmypid(),
        'bootScript' => $bootScript,
        'bootFlag' => $bootFlag,
        'flag' => $_SERVER['FPM_WORKER'] ?? null,
        'get' => $_GET,
        'cookie' => $_COOKIE,
        'request' => $_REQUEST,
        'header' => $_SERVER['HTTP_X_CUSTOM'] ?? null,
        'getenv' => getenv('HTTP_X_CUSTOM'),
        'leak' => $_SERVER['LEAK'] ?? null,
        'env' => $_ENV['SET_AT_BOOT'] ?? null,
        'envLeak' => $_ENV['HTTP_X_CUSTOM'] ?? null,
        'status' => http_response_code(),
        'user' => $_SERVER['PHP_AUTH_USER'] ?? null,
        'ob' => ob_get_level(),
    ]);
};

while (php_worker_handle_request($handler)) {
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

$first = $get('n=1', ['HTTP_X_CUSTOM' => 'one', 'HTTP_COOKIE' => 'c=1', 'HTTP_AUTHORIZATION' => 'Basic ' . base64_encode('alice:secret')]);
$dirty = $tester->request(query: 'a=dirty')->expectStatus('403 Forbidden')->expectHeader('X-Leak', '1');
$last = $tester->request(query: 'n=3');
$last->expectStatus(null)->expectNoHeader('X-Leak')->expectNoHeader('X-Boot');
$last = json_decode($last->getBody(), true);

$check('SCRIPT_FILENAME while booting', true, $last['bootScript']);
$check('FPM_WORKER at boot and per request', ['1', '1'], [$last['bootFlag'], $last['flag']]);
$check('same process', $first['pid'], $last['pid']);
$check('booted once', $first['boot'], $last['boot']);
$check('state kept', [1, 3], [$first['served'], $last['served']]);
$check('first request data', [['n' => '1'], ['c' => '1'], 'one', 'one'], [$first['get'], $first['cookie'], $first['header'], $first['getenv']]);
$check('no leaked request data', [['n' => '3'], [], ['n' => '3'], null, false, null], [$last['get'], $last['cookie'], $last['request'], $last['header'], $last['getenv'], $last['leak']]);
$check('credentials not carried over', ['alice', null], [$first['user'], $last['user']]);
$check('boot env kept', 'boot', $last['env']);
$check('request parameters stay out of $_ENV', [null, null], [$first['envLeak'], $last['envLeak']]);
$check('response reset', [200, $first['ob']], [$last['status'], $last['ob']]);

$tester->terminate();
$tester->close();

?>
Done
--EXPECT--
SCRIPT_FILENAME while booting: ok
FPM_WORKER at boot and per request: ok
same process: ok
booted once: ok
state kept: ok
first request data: ok
no leaked request data: ok
credentials not carried over: ok
boot env kept: ok
request parameters stay out of $_ENV: ok
response reset: ok
Done
--CLEAN--
<?php
require_once "tester.inc";
FPM\Tester::clean();
@unlink(__DIR__ . '/worker-boot-once.worker.src.php');
?>
