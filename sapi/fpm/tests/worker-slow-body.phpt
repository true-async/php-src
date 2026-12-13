--TEST--
FPM: worker mode - a slow request body arrives whole, also after a reload to classic mode
--SKIPIF--
<?php include "skipif.inc"; ?>
--FILE--
<?php

require_once "tester.inc";

$script = __DIR__ . '/worker-slow-body.worker.src.php';
file_put_contents($script, <<<'PHP'
<?php
while (php_worker_handle_request(function () {
    echo file_get_contents('php://input');
})) {
}
PHP);

$cfg = <<<EOT
[global]
error_log = {{FILE:LOG}}
pid = {{FILE:PID}}
[unconfined]
listen = {{ADDR}}
pm = static
pm.max_children = 1
worker.script = $script
EOT;

$classic = <<<EOT
[global]
error_log = {{FILE:LOG}}
pid = {{FILE:PID}}
[unconfined]
listen = {{ADDR}}
pm = static
pm.max_children = 1
EOT;

$input = __DIR__ . '/worker-slow-body.input.src.php';
file_put_contents($input, '<?php echo file_get_contents("php://input");');

$tester = new FPM\Tester($cfg);
$tester->start();
$tester->expectLogStartNotices();

/* sends the headers, then pauses before the body */
$post = function (string $file) use ($tester): string {
    $record = fn (int $type, string $data) => pack('CCnnCC', 1, $type, 1, strlen($data), 0, 0) . $data;
    $params = '';
    foreach ([
        'SCRIPT_FILENAME' => $file,
        'SCRIPT_NAME' => '/index.php',
        'REQUEST_METHOD' => 'POST',
        'CONTENT_TYPE' => 'text/plain',
        'CONTENT_LENGTH' => '4',
    ] as $name => $value) {
        $params .= chr(strlen($name)) . chr(strlen($value)) . $name . $value;
    }

    $socket = stream_socket_client('tcp://' . $tester->getAddr());
    fwrite($socket, $record(1, pack('nCx5', 1, 0)) . $record(4, $params) . $record(4, ''));
    usleep(1_200_000);
    fwrite($socket, $record(5, 'body') . $record(5, ''));
    $response = stream_get_contents($socket);
    fclose($socket);

    return preg_match('/\r\n\r\n(\w*)/', $response, $match) ? $match[1] : $response;
};

var_dump($post($input));

$tester->reload($classic);
$tester->expectLogReloadingNotices();
var_dump($post($input));

$tester->terminate();
$tester->close();

?>
Done
--EXPECT--
string(4) "body"
string(4) "body"
Done
--CLEAN--
<?php
require_once "tester.inc";
FPM\Tester::clean();
@unlink(__DIR__ . '/worker-slow-body.worker.src.php');
@unlink(__DIR__ . '/worker-slow-body.input.src.php');
?>
