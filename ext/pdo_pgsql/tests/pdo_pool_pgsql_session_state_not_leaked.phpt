--TEST--
PDO Pool PgSQL: session state must not reach the next coroutine through a reused connection
--EXTENSIONS--
pdo
pdo_pgsql
true_async
--SKIPIF--
<?php
$dsn = getenv('PDOTEST_PGSQL') ?: 'pgsql:host=localhost;port=5433;dbname=test';
$user = getenv('PDOTEST_PGSQL_USER') ?: 'root';
$pass = getenv('PDOTEST_PGSQL_PASS') ?: 'root';
try {
    $pdo = new PDO($dsn, $user, $pass);
    $pdo->query("SELECT 1");
} catch (Exception $e) {
    die('skip PostgreSQL not available: ' . $e->getMessage());
}
?>
--FILE--
<?php

use function Async\spawn;
use function Async\await;

$dsn = getenv('PDOTEST_PGSQL') ?: 'pgsql:host=localhost;port=5433;dbname=test';
$user = getenv('PDOTEST_PGSQL_USER') ?: 'root';
$pass = getenv('PDOTEST_PGSQL_PASS') ?: 'root';

// PostgreSQL changes the session through ordinary function calls as well as
// through keywords, so the first word of a statement is not enough.

$tenant = "SELECT coalesce(current_setting('pdo_pool.tenant', true), '') = ''";
$timezone = "SELECT current_setting('TimeZone') <> 'Asia/Karachi'";
$locks = "SELECT count(*) = 0 FROM pg_locks WHERE locktype = 'advisory' AND pid = pg_backend_pid()";
$temp = "SELECT to_regclass('pg_temp.pdo_pool_tmp') IS NULL";
$channels = "SELECT count(*) = 0 FROM pg_listening_channels()";

$cases = [
    'set_config'           => ["SELECT set_config('pdo_pool.tenant', 'A', false)", $tenant],
    'qualified, upper'     => ["SELECT PG_CATALOG.SET_CONFIG ('pdo_pool.tenant', 'A', false)", $tenant],
    'inside WITH'          => ["WITH s AS (SELECT set_config('pdo_pool.tenant', 'A', false) v) SELECT v FROM s", $tenant],
    'before a comment'     => ["SELECT set_config/* tenant */('pdo_pool.tenant', 'A', false)", $tenant],
    'CREATE TABLE AS'      => ["CREATE TABLE pdo_pool_ctas AS SELECT set_config('pdo_pool.tenant', 'A', false) AS v", $tenant],
    'after nested comment' => ["/* a /* b */ c */ SET TimeZone = 'Asia/Karachi'", $timezone],
    'lock'                 => ["SELECT pg_advisory_lock(7101)", $locks],
    'lock shared'          => ["SELECT pg_advisory_lock_shared(7101)", $locks],
    'try lock'             => ["SELECT pg_try_advisory_lock(7101)", $locks],
    'try lock shared'      => ["SELECT pg_try_advisory_lock_shared(7101)", $locks],
    'CREATE TEMP TABLE'    => ["CREATE TEMP TABLE pdo_pool_tmp (v int)", $temp],
    'TEMP after a comment' => ["create /* scratch */ local\ntemp table pdo_pool_tmp (v int)", $temp],
    'LISTEN'               => ["LISTEN pdo_pool_channel", $channels],
];

$connect = static fn() => new PDO($dsn, $user, $pass, [
    PDO::ATTR_ERRMODE => PDO::ERRMODE_EXCEPTION,
    PDO::ATTR_POOL_ENABLED => true,
    PDO::ATTR_POOL_MAX => 1,   // one slot, so reuse is guaranteed
]);

$check = static function (string $label, Closure $dirty, string $probe) use ($connect) {
    $pdo = $connect();
    await(spawn(static fn() => $dirty($pdo)));
    await(spawn(static function () use ($pdo, $label, $probe) {
        printf("%-21s %s\n", $label, $pdo->query($probe)->fetchColumn() ? 'clean' : 'LEAKED');
    }));
};

$admin = new PDO($dsn, $user, $pass, [PDO::ATTR_ERRMODE => PDO::ERRMODE_EXCEPTION]);
$admin->exec("DROP TABLE IF EXISTS pdo_pool_ctas");

foreach ($cases as $label => [$sql, $probe]) {
    $check($label, static function (PDO $pdo) use ($sql) { $pdo->exec($sql); }, $probe);
}

$check('prepared', static function (PDO $pdo) {
    $stmt = $pdo->prepare("SELECT set_config(?, ?, false)");
    $stmt->execute(['pdo_pool.tenant', 'A']);
}, $tenant);

$admin->exec("DROP TABLE pdo_pool_ctas");

// Statements that leave nothing behind must not cost a connection.
$harmless = [
    'plain SELECT'  => "SELECT 1",
    'xact lock'     => "SELECT pg_advisory_xact_lock(7102)",
    'try xact lock' => "SELECT pg_try_advisory_xact_lock_shared(7102)",
    'current_setting' => "SELECT current_setting('TimeZone')",
    'temp column'   => "SELECT temp FROM (SELECT 20 AS temp) t",
];

foreach ($harmless as $label => $sql) {
    $pdo = $connect();
    $pid = await(spawn(static function () use ($pdo, $sql) {
        $pdo->query($sql)->fetchAll();
        return $pdo->query("SELECT pg_backend_pid()")->fetchColumn();
    }));
    await(spawn(static function () use ($pdo, $pid, $label) {
        printf("%-21s %s\n", $label,
            $pdo->query("SELECT pg_backend_pid()")->fetchColumn() === $pid ? 'same connection' : 'RECONNECTED');
    }));
}

echo "Done\n";
?>
--EXPECT--
set_config            clean
qualified, upper      clean
inside WITH           clean
before a comment      clean
CREATE TABLE AS       clean
after nested comment  clean
lock                  clean
lock shared           clean
try lock              clean
try lock shared       clean
CREATE TEMP TABLE     clean
TEMP after a comment  clean
LISTEN                clean
prepared              clean
plain SELECT          same connection
xact lock             same connection
try xact lock         same connection
current_setting       same connection
temp column           same connection
Done
