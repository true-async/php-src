--TEST--
Request context: the archives and aliases a request opened are dropped when the last request in flight ends
--EXTENSIONS--
zend_test
phar
--INI--
phar.readonly=0
--FILE--
<?php

/* A worker does not run RSHUTDOWN(phar) for each request. The archives are one set for the process
 * (the second request sees the alias the first one registered); the reset hook drops them when the
 * last request ends, and the next use starts the module again. */

$file = __DIR__ . '/request_state_reset_phar.phar';
$phar = new Phar($file);
$phar['a.txt'] = 'hello';
$phar->setStub('<?php __HALT_COMPILER();');
unset($phar);

$visible = fn() => file_exists('phar://reqstate/a.txt');

for ($round = 0; $round < 2; $round++) {
    var_dump(zend_test_request_context_probe(
        function () use ($file) {
            Phar::loadPhar($file, 'reqstate');
            return file_exists('phar://reqstate/a.txt');
        },
        $visible,
        $visible
    ));
    /* gone when the last request ended, as after RSHUTDOWN */
    var_dump($visible());
}

/* an archive opened after the reset works as before */
var_dump(file_get_contents('phar://' . $file . '/a.txt'));
$phar = new Phar($file);
var_dump($phar['a.txt']->getContent());
?>
--CLEAN--
<?php
@unlink(__DIR__ . '/request_state_reset_phar.phar');
?>
--EXPECT--
array(3) {
  [0]=>
  bool(true)
  [1]=>
  bool(true)
  [2]=>
  bool(true)
}
bool(false)
array(3) {
  [0]=>
  bool(true)
  [1]=>
  bool(true)
  [2]=>
  bool(true)
}
bool(false)
string(5) "hello"
string(5) "hello"
