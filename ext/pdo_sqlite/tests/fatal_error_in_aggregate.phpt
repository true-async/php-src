--TEST--
Pdo\Sqlite: a fatal error in an aggregate leaves the connection usable, and its callbacks are not called again
--EXTENSIONS--
pdo_sqlite
--FILE--
<?php

$db = new Pdo\Sqlite('sqlite::memory:');
$db->exec('create table t(a)');
$db->exec('insert into t values (1), (2), (3)');

$db->createAggregate('f', function () {
    echo "step\n";
    eval('class T {} class T {}');
}, function () {
    echo "final\n";
});

register_shutdown_function(function () use ($db) {
    var_dump($db->query('select count(*) from t')->fetchColumn());
});

$db->query('select f(a) from t');
echo "not reached\n";
?>
--EXPECTF--
step

Fatal error: Cannot redeclare class T (previously declared in %s) in %s on line 1
%Aint(3)
