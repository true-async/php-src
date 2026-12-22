--TEST--
pcntl_waitid() with WNOHANG and rusage reports no pid while the child still runs
--EXTENSIONS--
pcntl
posix
--SKIPIF--
<?php
if (!function_exists('pcntl_waitid')) die('skip pcntl_waitid unavailable');
if (!str_contains(PHP_OS, 'Linux') && !str_contains(PHP_OS, 'FreeBSD')) {
    die('skip pcntl_waitid can return rusage only on FreeBSD and Linux');
}
?>
--FILE--
<?php
$pid = pcntl_fork();
if ($pid == -1) {
    die('failed');
}

if ($pid === 0) {
    sleep(30);
    exit(1);
}

var_dump(pcntl_waitid(P_PID, $pid, $siginfo, WEXITED | WNOHANG, $rusage));
var_dump($siginfo['pid'], $siginfo['signo']);

posix_kill($pid, SIGKILL);
var_dump(pcntl_waitid(P_PID, $pid, $siginfo, WEXITED, $rusage));
var_dump($siginfo['pid'] === $pid);
?>
--EXPECT--
bool(true)
int(0)
int(0)
bool(true)
bool(true)
