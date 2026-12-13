--TEST--
FPM: worker mode - sessions do not leak between requests
--SKIPIF--
<?php include "skipif.inc"; if (!extension_loaded("session")) die("skip session required"); ?>
--FILE--
<?php

require_once "tester.inc";

$script = __DIR__ . '/worker-session.worker.src.php';
file_put_contents($script, <<<'PHP'
<?php
class Handler extends SessionHandler {}
if (getenv('USER_HANDLER')) {
    session_set_save_handler(new Handler(), true);
}

while (php_worker_handle_request(function () {
    $before = session_status() === PHP_SESSION_NONE && !isset($_SESSION) && session_id() === '';
    session_start();
    $_SESSION['count'] = ($_SESSION['count'] ?? 0) + 1;
    echo json_encode([$before, session_id(), $_SESSION['count']]);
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
php_admin_value[session.save_path] = /tmp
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

$alice = $get();
$bob = $get();
$cookie = fn (array $r) => ['HTTP_COOKIE' => 'PHPSESSID=' . $r[1]];
$check('clean before start', [true, true], [$alice[0], $bob[0]]);
$check('separate sessions', [true, 1, 1], [$alice[1] !== $bob[1], $alice[2], $bob[2]]);
$check('session resumed', [true, $alice[1], 2], $get('', $cookie($alice)));
$check('other session untouched', [true, $bob[1], 2], $get('', $cookie($bob)));

$tester->terminate();
$tester->close();

?>
Done
--EXPECT--
clean before start: ok
separate sessions: ok
session resumed: ok
other session untouched: ok
Done
--CLEAN--
<?php
require_once "tester.inc";
FPM\Tester::clean();
@unlink(__DIR__ . '/worker-session.worker.src.php');
?>
