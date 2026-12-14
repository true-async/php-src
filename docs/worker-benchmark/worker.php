<?php
define('BENCH_WORKER', true);
require __DIR__ . '/app.php';
while (php_worker_handle_request('bench_handle')) {
}
