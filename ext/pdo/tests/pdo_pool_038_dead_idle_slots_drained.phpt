--TEST--
PDO Pool: after one dead idle slot is found, the other stale slots are probed and dropped
--EXTENSIONS--
pdo
pdo_mysql
true_async
--SKIPIF--
<?php
$pdo_pool_inc_dir = getenv('REDIR_TEST_DIR');
if (false === $pdo_pool_inc_dir) $pdo_pool_inc_dir = __DIR__ . '/';
require_once $pdo_pool_inc_dir . 'inc/pdo_pool_test.inc';
PDOPoolTest::skip();
?>
--FILE--
<?php
$pdo_pool_inc_dir = getenv('REDIR_TEST_DIR');
if (false === $pdo_pool_inc_dir) $pdo_pool_inc_dir = __DIR__ . '/';
require_once $pdo_pool_inc_dir . 'inc/pdo_pool_test.inc';

use function Async\spawn;
use function Async\await;

$admin = PDOPoolTest::factory();

function warm_dead_pool(PDO $admin, int $size): array {
    $pdo = PDOPoolTest::factory([
        PDO::ATTR_POOL_ENABLED => true,
        PDO::ATTR_POOL_MIN => $size,
        PDO::ATTR_POOL_MAX => $size,
        PDO::ATTR_POOL_HEALTHCHECK_INTERVAL => 0,
    ]);

    $futures = [];
    for ($i = 0; $i < $size; $i++) {
        $futures[] = spawn(function () use ($pdo) {
            return (int)$pdo->query("SELECT SLEEP(0.1), CONNECTION_ID()")->fetch(PDO::FETCH_NUM)[1];
        });
    }

    $ids = [];
    foreach ($futures as $future) {
        $ids[] = await($future);
    }

    foreach (array_unique($ids) as $id) {
        $admin->exec("KILL CONNECTION $id");
    }

    return [$pdo, array_unique($ids)];
}

echo "-- a failed query bumps the generation and the next acquire drains the rest\n";
[$pdo, $ids] = warm_dead_pool($admin, 3);
echo "warm slots: ", count($ids), "\n";

$failures = 0;
try {
    $pdo->query("SELECT 1");
} catch (PDOException) {
    $failures++;
}
$value = $pdo->query("SELECT 42")->fetchColumn();
echo "failed first: $failures, next value: $value\n";

echo "-- a broken slot held by a statement still bumps the generation\n";
[$pdo, $ids] = warm_dead_pool($admin, 3);
$stmt = $pdo->prepare("SELECT 1");
try {
    $stmt->execute();
} catch (PDOException) {
    echo "prepare failed\n";
}
$value = $pdo->query("SELECT 42")->fetchColumn();
echo "held stmt next value: $value\n";
unset($stmt);

echo "Done\n";
?>
--EXPECT--
-- a failed query bumps the generation and the next acquire drains the rest
warm slots: 3
failed first: 1, next value: 42
-- a broken slot held by a statement still bumps the generation
prepare failed
held stmt next value: 42
Done
