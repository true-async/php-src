--TEST--
Pdo\Sqlite: what a statement has written is undone when its collation throws
--EXTENSIONS--
pdo_sqlite
--FILE--
<?php

$db = new Pdo\Sqlite('sqlite::memory:');
$throw = false;
$db->createCollation('c', function ($a, $b) use (&$throw) {
    if ($throw) {
        throw new Exception('from the collation');
    }
    return $a <=> $b;
});
$db->exec('create table t(a text)');
$db->exec("insert into t values ('c'), ('a'), ('b')");

function show(string $what) {
    global $db;
    echo "$what:";
    foreach (['select group_concat(name) from sqlite_master', 'select count(*) from t', 'pragma integrity_check'] as $sql) {
        echo ' ', $db->query($sql)->fetchColumn();
    }
    echo "\n";
}

function fail(string $sql, bool $prepare = false) {
    global $db, $throw;
    $throw = true;
    try {
        $prepare ? $db->prepare($sql)->execute() : $db->exec($sql);
        echo "no exception\n";
    } catch (Exception $e) {
        echo get_class($e), ': ', $e->getMessage(), "\n";
    }
    $throw = false;
}

fail('create index i on t(a collate c)');
show('index');

$db->exec('create index i on t(a collate c)');
fail("insert into t values ('d')");
fail("insert into t values ('d')", true);
fail("insert into t values ('d') returning a", true);
show('insert');

$db->exec('begin');
$db->exec('create table u(a)');
fail('/* */ ; select a from t order by a || \'\' collate c; ', false);
fail('select a from t order by a || \'\' collate c', true);
$db->exec('commit');
show('select in a transaction');

$db->exec('begin');
$db->exec("insert into t values ('e')");
fail("insert into t values ('d')");
show('insert in a transaction');
$db->exec('begin');
$db->exec("insert into t values ('e')");
$db->exec('commit');
show('the next transaction');
?>
--EXPECT--
Exception: from the collation
index: t 3 ok
Exception: from the collation
Exception: from the collation
Exception: from the collation
insert: t,i 3 ok
Exception: from the collation
Exception: from the collation
select in a transaction: t,i,u 3 ok
Exception: from the collation
insert in a transaction: t,i,u 3 ok
the next transaction: t,i,u 4 ok
