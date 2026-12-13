--TEST--
Request context: an entry that does not say whose state it is (its scope) is refused when its module starts
--EXTENSIONS--
zend_test
--SKIPIF--
<?php
if (!extension_loaded('zend_test')) die('skip zend_test not loaded');
?>
--FILE--
<?php

/* A new php process loads zend_test with the INI switch that makes it register an entry
 * without .scope; the registry must stop it, in a release build as well as in a debug build
 * (it used to be an assertion that is compiled out of a release build). */
$args = [PHP_BINARY, '-n'];
$dir = ini_get('extension_dir');
if (file_exists("$dir/zend_test." . PHP_SHLIB_SUFFIX)) {
    array_push($args, '-d', "extension_dir=$dir", '-d', 'extension=zend_test');
}
array_push($args, '-d', 'zend_test.register_entry_without_scope=1', '-r', 'echo "started\n";');

$process = proc_open($args, [1 => ['pipe', 'w'], 2 => ['pipe', 'w']], $pipes);
$out = stream_get_contents($pipes[1]) . stream_get_contents($pipes[2]);
$status = proc_close($process);

var_dump($status !== 0);
var_dump(str_contains($out, 'started'));
var_dump(str_contains($out, 'Request state "zend_test.unscoped" has no scope'));
?>
--EXPECT--
bool(true)
bool(false)
bool(true)
