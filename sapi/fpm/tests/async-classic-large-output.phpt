--TEST--
FPM: a classic request that ran coroutines sends its whole response
--EXTENSIONS--
true_async
--SKIPIF--
<?php include "skipif.inc"; ?>
--FILE--
<?php

require_once "tester.inc";

$cfg = <<<EOT
[global]
error_log = {{FILE:LOG}}
[unconfined]
listen = {{ADDR}}
pm = static
pm.max_children = 1
EOT;

// waits of the coroutine may leave the connection non-blocking; the last flush
// happens after the scheduler is gone and must still send everything
$code = <<<'PHP'
<?php
Async\spawn(fn() => Async\delay(10));
Async\delay(20);
echo str_repeat('x', 4000000);
PHP;

$tester = new FPM\Tester($cfg, $code);
$tester->start();
$tester->expectLogStartNotices();
for ($i = 0; $i < 3; $i++) {
    $length = strlen($tester->request()->getBody());
    echo $length === 4000000 ? "ok\n" : "FAILED $length\n";
}
$tester->terminate();
$tester->close();

?>
Done
--EXPECT--
ok
ok
ok
Done
--CLEAN--
<?php
require_once "tester.inc";
FPM\Tester::clean();
?>
