--TEST--
Request context: the options and search state of mb_ereg*() are put back when the last request in flight ends
--EXTENSIONS--
zend_test
mbstring
--SKIPIF--
<?php
if (!function_exists('mb_ereg_search_init')) die('skip no mbregex');
?>
--INI--
error_reporting=E_ALL & ~E_DEPRECATED
--FILE--
<?php

/*
 * The state is one copy for the process: it is not switched when a request waits,
 * so the second request sees what the first one set. A worker does not run
 * RSHUTDOWN(mb_regex) for each request: the entry's reset hook puts the encoding,
 * the options and the search state back, and drops the compiled patterns, once the
 * last request in flight has ended. zend_test_request_context_probe() runs the
 * callbacks as the requests of one script: the second one ends while the first is set
 * aside (another request in flight: nothing is put back), the first one ends last.
 */

mb_regex_set_options('pr');
$state = fn() => [mb_regex_encoding(), mb_regex_set_options(), mb_ereg_search_getpos()];
$boot = $state();

$results = zend_test_request_context_probe(
    function () use ($state) {
        mb_regex_encoding('EUC-JP');
        mb_regex_set_options('i');
        mb_ereg_search_init('abcabc', 'b');
        mb_ereg_search_pos();
        return $state();
    },
    $state,
    $state
);

/* shared: the second request sees what the first one set, and the first one still has it */
var_dump($results[0] === $results[1]);
var_dump($results[1] === $results[2]);
var_dump($results[0] !== $boot);
var_dump($results[0][0]);

/* put back when the first request, the last in flight, ended */
var_dump($state() === $boot);
var_dump(mb_ereg('b', 'abc'));
?>
--EXPECT--
bool(true)
bool(true)
bool(true)
string(6) "EUC-JP"
bool(true)
bool(true)
