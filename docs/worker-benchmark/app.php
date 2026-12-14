<?php
// One request of the benchmark application: ?e=plain|sleep|pk&db=mysql|pgsql&conn=new|reuse
function bench_dsn(string $db): string
{
    return $db === 'pgsql' ? 'pgsql:host=127.0.0.1;dbname=bench' : 'mysql:host=127.0.0.1;dbname=bench';
}

/* ?conn=new opens a connection for the request; ?conn=reuse takes one that outlives
 * it: a persistent connection in classic FPM, a connection of the child's PDO pool
 * in the worker mode (each coroutine gets its own) */
function bench_connect(string $db, string $conn): PDO
{
    static $pools = [];

    if ($conn !== 'reuse') {
        return new PDO(bench_dsn($db), 'bench', 'bench');
    }

    if (!defined('BENCH_WORKER')) {
        return new PDO(bench_dsn($db), 'bench', 'bench', [PDO::ATTR_PERSISTENT => true]);
    }

    return $pools[$db] ??= new PDO(bench_dsn($db), 'bench', 'bench', [
        PDO::ATTR_POOL_ENABLED => true,
        PDO::ATTR_POOL_MIN => 0,
        PDO::ATTR_POOL_MAX => 32,
    ]);
}

function bench_handle(): void
{
    $endpoint = $_GET['e'] ?? 'plain';
    $db = $_GET['db'] ?? 'mysql';
    $conn = $_GET['conn'] ?? 'new';
    $result = ['endpoint' => $endpoint];

    if ($endpoint === 'sleep') {
        $pdo = bench_connect($db, $conn);
        $sql = $db === 'pgsql' ? 'SELECT pg_sleep(0.005)' : 'SELECT SLEEP(0.005)';
        $result['rows'] = count($pdo->query($sql)->fetchAll());
    } elseif ($endpoint === 'pk') {
        $pdo = bench_connect($db, $conn);
        $statement = $pdo->prepare('SELECT name FROM items WHERE id = ?');
        $names = [];
        for ($i = 0; $i < 5; $i++) {
            $statement->execute([random_int(1, 1000)]);
            $names[] = $statement->fetchColumn();
        }
        $result['names'] = $names;
    } else {
        $result['sum'] = array_sum(range(1, 100));
    }

    header('Content-Type: application/json');
    echo json_encode($result);
}
