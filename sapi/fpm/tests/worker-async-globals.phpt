--TEST--
FPM: worker mode - what a request writes to its global variables reaches neither the script nor another request
--EXTENSIONS--
true_async
--SKIPIF--
<?php include "skipif.inc"; ?>
--FILE--
<?php

require_once "tester.inc";

$script = __DIR__ . '/worker-async-globals.worker.src.php';
$flag = __DIR__ . '/worker-async-globals.stop';
@unlink($flag);
file_put_contents($script, <<<PHP
<?php
\$flag = '$flag';
PHP . <<<'PHP'

class Seen
{
    public function __destruct()
    {
        global $x;

        file_put_contents($GLOBALS['flag'] . '.seen', json_encode([$x, $GLOBALS['fresh'] ?? null]));
    }
}

class Failing
{
    public function __destruct()
    {
        trigger_error('destructor failed', E_USER_ERROR);
    }
}

class Mark
{
    public function __destruct()
    {
        $GLOBALS['mark'] = 'destructor';
    }
}

$x = 'boot';
$y = 'boot';
$target = 'boot';
$alias = &$target;
$mark = 'boot';

$boot = fn() => [$x, $y, $target, $mark, isset($fresh), isset($m)];

while (php_worker_handle_request(function () {
    global $y;

    $seen = [$GLOBALS['x'], $y, $GLOBALS['alias'], $GLOBALS['mark'], $_REQUEST['id'] ?? null,
        isset($GLOBALS['fresh'])];
    $id = $_GET['id'];
    $GLOBALS['x'] = $id;
    $y = $id;
    $GLOBALS['alias'] = $id;
    $GLOBALS['fresh'] = $id;
    $GLOBALS['m'] = new Mark();
    if (isset($_GET['wait'])) {
        usleep(500000);
    }
    if (isset($_GET['fatal'])) {
        ini_set('memory_limit', '16M');
        str_repeat('x', 32 * 1024 * 1024);
    }
    if (isset($_GET['seen'])) {
        // destroyed after Mark: it still sees the request's globals
        $GLOBALS['a_seen'] = new Seen();
    }
    if (isset($_GET['failing'])) {
        $GLOBALS['a_failing'] = new Failing();
    }
    if (isset($_GET['stop'])) {
        touch($GLOBALS['flag']);
    }
    echo json_encode(['seen' => $seen, 'own' => [$GLOBALS['x'], $y, $GLOBALS['alias']]]);
})) {
    if ([$x, $y, $target, $mark, isset($fresh), isset($m)] !== ['boot', 'boot', 'boot', 'boot', false, false]) {
        error_log('script globals changed: ' . json_encode([$x, $y, $target, $mark, $fresh ?? null]));
    }
    if (file_exists($flag)) {
        unlink($flag);
        break;
    }
}
PHP);

$boot = ['boot', 'boot', 'boot', 'boot'];

$run = function (int $concurrency) use ($script, $boot) {
    $cfg = <<<EOT
[global]
error_log = {{FILE:LOG}}
[unconfined]
listen = {{ADDR}}
pm = static
pm.max_children = 1
catch_workers_output = yes
worker.script = $script
worker.concurrency = $concurrency
php_admin_flag[display_errors] = off
EOT;

    $tester = new FPM\Tester($cfg);
    $tester->start();
    $tester->expectLogStartNotices();

    $body = fn($response) => json_decode($response->getBody(), true);
    $check = function (string $what, string $id, ?array $response) use ($boot) {
        $expected = ['seen' => [...$boot, $id, false], 'own' => [$id, $id, $id]];
        echo "$what: ", $response === $expected ? 'ok' : 'FAILED ' . json_encode($response), "\n";
    };

    $check('first request', 'a', $body($tester->request(query: 'id=a')));
    $check('next request', 'b', $body($tester->request(query: 'id=b')));

    // the destructors of a request's globals run on its own table
    @unlink(__DIR__ . '/worker-async-globals.stop.seen');
    $tester->request(query: 'id=s&seen=1');
    echo 'destructor sees the request: ', @file_get_contents(__DIR__ . '/worker-async-globals.stop.seen'), "\n";

    // a destructor that fails does not leave the tables swapped
    $tester->request(query: 'id=t&failing=1');
    $check('after a failing destructor', 'u', $body($tester->request(query: 'id=u')));

    if ($concurrency > 1) {
        $responses = $tester->multiRequest([
            ['query' => 'id=c&wait=1'],
            ['query' => 'id=d&wait=1', 'connectDelay' => 100000],
        ], readTimeout: 5000, closeAfterRead: true);
        $check('overlapping request', 'c', $body($responses[0]));
        $check('other overlapping request', 'd', $body($responses[1]));

        // a fatal error ends the script while a request with its own table waits: it is
        // set aside and dropped with the script
        $responses = $tester->multiRequest([
            ['query' => 'id=e&wait=1'],
            ['query' => 'id=f&fatal=1', 'connectDelay' => 100000],
        ], readTimeout: 5000, closeAfterRead: true);
        echo 'fatal error: ', $responses[0]->getStatus() ?? 'no error', ', ', $responses[1]->getStatus() ?? 'no error', "\n";
        $check('after the fatal error', 'g', $body($tester->request(query: 'id=g')));

        // the script leaves its loop when the request after the stopping one starts,
        // and ends under it; the one that waits meanwhile is served
        $responses = $tester->multiRequest([
            ['query' => 'id=h&wait=1'],
            ['query' => 'id=i&stop=1', 'connectDelay' => 100000],
            ['query' => 'id=j&wait=1', 'connectDelay' => 200000],
        ], readTimeout: 5000, closeAfterRead: true);
        $check('waiting request', 'h', $body($responses[0]));
        $check('stopping request', 'i', $body($responses[1]));
        echo 'request the script ended under: ', $responses[2]->getStatus() ?? 'no error', "\n";
        $check('after the script ended', 'k', $body($tester->request(query: 'id=k')));
    }

    $tester->terminate();
    $tester->expectNoLogPattern('/script globals changed|leak|Freeing 0x/i');
    @unlink(__DIR__ . '/worker-async-globals.stop.seen');
    $tester->close();
};

echo "one at a time\n";
$run(1);
echo "side by side\n";
$run(2);

?>
Done
--EXPECT--
one at a time
first request: ok
next request: ok
destructor sees the request: ["s","s"]
after a failing destructor: ok
side by side
first request: ok
next request: ok
destructor sees the request: ["s","s"]
after a failing destructor: ok
overlapping request: ok
other overlapping request: ok
fatal error: 500 Internal Server Error, 500 Internal Server Error
after the fatal error: ok
waiting request: ok
stopping request: ok
request the script ended under: 500 Internal Server Error
after the script ended: ok
Done
--CLEAN--
<?php
require_once "tester.inc";
FPM\Tester::clean();
@unlink(__DIR__ . '/worker-async-globals.worker.src.php');
@unlink(__DIR__ . '/worker-async-globals.stop');
@unlink(__DIR__ . '/worker-async-globals.stop.seen');
?>
