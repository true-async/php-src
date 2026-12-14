--TEST--
FPM: worker mode - request_terminate_timeout cancels the request side by side that runs too long
--EXTENSIONS--
true_async
--SKIPIF--
<?php include "skipif.inc"; ?>
--FILE--
<?php

require_once "tester.inc";

$script = __DIR__ . '/worker-async-concurrency-terminate-timeout.worker.src.php';
$marker = __DIR__ . '/worker-async-concurrency-terminate-timeout.marker';
@unlink($marker);
file_put_contents($script, <<<PHP
<?php
\$marker = '$marker';
PHP . <<<'PHP'

$boot = hrtime(true);
set_exception_handler(function (Throwable $e) use ($marker) {
    file_put_contents($marker, 'exception handler: ' . get_class($e) . "\n", FILE_APPEND);
});
while (php_worker_handle_request(function () use ($boot) {
    $id = $_GET['id'];
    switch ($id) {
        case 'busy':
            // never gives way: only the process manager can stop it
            $end = microtime(true) + 30;
            while (microtime(true) < $end) {
            }
            break;
        case 'slow':
            sleep(10);
            break;
        case 'late':
            // taken a second after the request past the limit, done after it is cancelled
            Async\delay(1500);
            break;
        case 'catch':
            try {
                sleep(10);
            } catch (Async\AsyncCancellation) {
                echo 'caught ';
            }
            break;
        case 'shutdown':
            register_shutdown_function(fn () => Async\delay(10000));
            break;
        case 'dropped':
            register_shutdown_function(function () use ($marker) {
                file_put_contents($marker, "shutdown function ran\n", FILE_APPEND);
            });
            sleep(10);
            break;
        default:
            sleep(1);
    }
    echo getmypid(), ' ', $boot, ' ', $id;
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
catch_workers_output = yes
request_terminate_timeout = 2s
access.log = {{FILE:LOG:ACC}}
access.format = "%m %r%Q%q %s"
worker.script = $script
worker.concurrency = 10
; a 500 is possible until the output is sent
php_admin_value[output_buffering] = 4096
EOT;

$tester = new FPM\Tester($cfg);
$tester->start();
$tester->expectLogStartNotices();

$parse = fn (?string $body): array => array_pad(explode(' ', $body ?? ''), 3, '');
[$child, $boot] = $parse($tester->request(query: 'id=first')->getBody());
$answered = function (array $responses, array $ids) use ($parse, &$child): string {
    $ok = 0;
    foreach ($ids as $i => $id) {
        [$pid, , $echoed] = $parse($responses[$i]->getBody());
        $ok += $responses[$i]->getStatus() === null && $pid === $child && $echoed === $id;
    }
    return $ok === count($ids) ? 'answered by the same child' : 'FAILED ' . $ok;
};
$restarted = function () use ($tester, $parse, $child, &$boot): string {
    [$pid, $now] = $parse($tester->request(query: 'id=next')->getBody());
    $result = $pid === $child && $now !== $boot ? 'ok' : "FAILED $pid $now";
    $boot = $now;
    return $result;
};
$status = fn ($response): string => $response->getStatus() ?? 'no status';

// only the request past the limit is cancelled: one that is still running finishes
$start = microtime(true);
$responses = $tester->multiRequest([['query' => 'id=slow'], ['query' => 'id=0'], ['query' => 'id=1'],
    ['query' => 'id=late', 'connectDelay' => 1000000]], readTimeout: 10000, closeAfterRead: true);
$elapsed = microtime(true) - $start;
echo 'slow: ', $status($responses[0]), "\n";
echo 'cancelled in time: ', $elapsed < 5 ? 'ok' : sprintf('FAILED %.1f s', $elapsed), "\n";
echo 'others: ', $answered(array_slice($responses, 1), ['0', '1', 'late']), "\n";
// each line of the access log names its own request, not another one in flight
$log = $tester->getAccessLog();
$lines = 0;
foreach (['slow' => 500, '0' => 200, '1' => 200, 'late' => 200] as $id => $code) {
    $lines += preg_match('/^GET \\S+\\?id=' . $id . ' ' . $code . '$/m', $log);
}
echo 'access log: ', $lines === 4 ? 'ok' : "FAILED\n$log", "\n";
$tester->expectLogPattern('/child \\d+, request "GET \\/\\S*\\?id=slow" execution timed out \\(2 sec\\), cancelled/');
echo 'script restarted: ', $restarted(), "\n";

// a handler that catches the cancellation went through it half way all the same
$responses = $tester->multiRequest([['query' => 'id=catch'], ['query' => 'id=late', 'connectDelay' => 1000000]],
    readTimeout: 10000, closeAfterRead: true);
echo 'catch: ', $status($responses[0]), "\n";
echo 'other: ', $answered([$responses[1]], ['late']), "\n";
echo 'script restarted: ', $restarted(), "\n";

// the limit holds until the request is sent, shutdown functions included
$responses = $tester->multiRequest([['query' => 'id=shutdown'], ['query' => 'id=late', 'connectDelay' => 1000000]],
    readTimeout: 10000, closeAfterRead: true);
echo 'shutdown function: ', $status($responses[0]), "\n";
echo 'other: ', $answered([$responses[1]], ['late']), "\n";
echo 'script restarted: ', $restarted(), "\n";

// a request stopped past the limit does not run its shutdown functions; neither
// that request nor one cancelled before its handler hands the cancellation to the
// application's exception handler
@unlink($marker);
$responses = $tester->multiRequest([['query' => 'id=dropped']], readTimeout: 10000, closeAfterRead: true);
echo 'dropped: ', $status($responses[0]), "\n";
echo 'script restarted: ', $restarted(), "\n";

// a request cancelled while its body is read: the application never saw it
$responses = $tester->multiRequest([['query' => 'id=body', 'method' => 'POST', 'stdin' => 'a=',
    'contentLength' => 100, 'stdinOpen' => true,
    'headers' => ['CONTENT_TYPE' => 'application/x-www-form-urlencoded']]], readTimeout: 10000,
    closeAfterRead: true);
echo 'body: ', $status($responses[0]), "\n";
[, $now] = $parse($tester->request(query: 'id=next')->getBody());
echo 'script kept: ', $now === $boot ? 'ok' : 'FAILED', "\n";
echo 'application code after the cancellation: ', is_file($marker) ? 'FAILED ' . file_get_contents($marker) : 'none', "\n";

// requests that overlap for longer than the limit, each of them short: the child is
// busy all the time, which is no reason to stop it
$requests = $ids = [];
for ($i = 0; $i < 10; $i++) {
    $requests[] = ['query' => "id=$i", 'connectDelay' => 400000];
    $ids[] = (string) $i;
}
$responses = $tester->multiRequest($requests, readTimeout: 10000, closeAfterRead: true);
echo 'overlapping: ', $answered($responses, $ids), "\n";

// a request that never gives way stops the child
$start = microtime(true);
$tester->multiRequest([['query' => 'id=busy']], readTimeout: 20000, errorMessage: 'busy: no response');
$elapsed = microtime(true) - $start;
echo 'busy stopped in time: ', $elapsed < 15 ? 'ok' : sprintf('FAILED %.1f s', $elapsed), "\n";
[$after] = $parse($tester->request(query: 'id=after')->getBody());
echo 'new child: ', $after !== $child && $after !== '' ? 'ok' : 'FAILED', "\n";

$tester->terminate();
$tester->close();

?>
Done
--EXPECT--
slow: 500 Internal Server Error
cancelled in time: ok
others: answered by the same child
access log: ok
script restarted: ok
catch: 500 Internal Server Error
other: answered by the same child
script restarted: ok
shutdown function: 500 Internal Server Error
other: answered by the same child
script restarted: ok
dropped: 500 Internal Server Error
script restarted: ok
body: 500 Internal Server Error
script kept: ok
application code after the cancellation: none
overlapping: answered by the same child
busy: no response
busy stopped in time: ok
new child: ok
Done
--CLEAN--
<?php
require_once "tester.inc";
FPM\Tester::clean();
@unlink(__DIR__ . '/worker-async-concurrency-terminate-timeout.worker.src.php');
@unlink(__DIR__ . '/worker-async-concurrency-terminate-timeout.marker');
?>
