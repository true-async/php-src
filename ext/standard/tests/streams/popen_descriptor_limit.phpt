--TEST--
popen() that runs out of descriptors for the reactor does not wait for its child forever
--EXTENSIONS--
true_async
posix
--SKIPIF--
<?php
if (PHP_OS_FAMILY !== 'Linux') die('skip needs /proc/self/fd');
if (!function_exists('posix_setrlimit')) die('skip posix_setrlimit() is not available');
?>
--FILE--
<?php

/* popen() copies the descriptor of the pipe, and the reactor copies it again.
 * With one of these numbers of free descriptors only the second copy fails, and
 * the child, which reads until its last writer is gone, must still see the end
 * of the file. */
$hard = posix_getrlimit(POSIX_RLIMIT_NOFILE)[1];
$last = max(array_map(intval(...), scandir('/proc/self/fd')));
posix_setrlimit(POSIX_RLIMIT_NOFILE, $last + 10, $hard === 'unlimited' ? POSIX_RLIMIT_INFINITY : $hard);

$files = [];
$errors = [];

while ($file = @fopen('/dev/null', 'r')) {
    $files[] = $file;
}

for ($free = 1; $free <= 6; $free++) {
    fclose(array_pop($files));

    try {
        $pipe = @popen('exec cat > /dev/null', 'w');

        if ($pipe !== false) {
            pclose($pipe);
        }
    } catch (Async\AsyncException $e) {
        $errors[] = $e->getMessage();
    }
}

echo implode("\n", $errors), "\n";
var_dump(pclose(popen('exec cat > /dev/null', 'w')));

?>
--EXPECTF--
Failed to copy descriptor %d for the IO handle: Too many open files
int(0)
