--TEST--
SQLite3: an index is not created when its collation ends with a fatal error
--EXTENSIONS--
sqlite3
--FILE--
<?php

$db = new SQLite3(':memory:');
$fail = false;
$db->createCollation('c', function ($a, $b) use (&$fail) {
    if ($fail) {
        eval('class T {} class T {}');
    }
    return $a <=> $b;
});
$db->exec('create table t(a text)');
$db->exec("insert into t values ('c'), ('a'), ('b')");

register_shutdown_function(function () use ($db, &$fail) {
    $fail = false;
    var_dump($db->querySingle('select group_concat(name) from sqlite_master'));
    var_dump($db->querySingle('pragma integrity_check'));
    var_dump($db->exec('drop table t'));
});

$fail = true;
$db->exec('create index i on t(a collate c)');
echo "not reached\n";
?>
--EXPECTF--

Fatal error: Cannot redeclare class T (previously declared in %s) in %s on line 1
%Astring(1) "t"
string(2) "ok"
bool(true)
