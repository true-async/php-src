--TEST--
SQLite3: a fatal error in an aggregate leaves the connection usable, and its callbacks are not called again
--EXTENSIONS--
sqlite3
--FILE--
<?php

$db = new SQLite3(':memory:');
$db->exec('create table t(a)');
$db->exec('insert into t values (1), (2), (3)');

$db->createAggregate('f', function () {
    echo "step\n";
    eval('class T {} class T {}');
}, function () {
    echo "final\n";
});

register_shutdown_function(function () use ($db) {
    var_dump($db->querySingle('select count(*) from t'));
    var_dump($db->close());
});

$db->query('select f(a) from t');
echo "not reached\n";
?>
--EXPECTF--
step

Fatal error: Cannot redeclare class T (previously declared in %s) in %s on line 1
%Aint(3)
bool(true)
