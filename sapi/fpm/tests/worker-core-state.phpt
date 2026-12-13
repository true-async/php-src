--TEST--
FPM: worker mode - tick functions, stream defaults, wrappers, filters, autoloaders and the working directory do not reach the next request
--SKIPIF--
<?php include "skipif.inc"; ?>
--FILE--
<?php

require_once "tester.inc";

$script = __DIR__ . '/worker-core-state.worker.src.php';
file_put_contents($script, <<<'PHP'
<?php
class DirtyWrapper {
    public $context;
    public function stream_open($path, $mode, $options, &$opened) { return false; }
}
class DirtyFilter extends php_user_filter {
}

$GLOBALS['ticks'] = 0;
function dirty_tick() { $GLOBALS['ticks']++; }

while (php_worker_handle_request(function () {
    if (($_GET['a'] ?? '') === 'dirty') {
        register_tick_function('dirty_tick');
        stream_context_set_default(['http' => ['header' => 'Authorization: secret']]);
        spl_autoload_register(function ($class) {});
        stream_wrapper_register('dirtywrap', 'DirtyWrapper');
        stream_wrapper_unregister('data');
        stream_filter_register('dirty.*', 'DirtyFilter');
        @assert_options(ASSERT_CALLBACK, 'strlen');
        if (function_exists('textdomain')) { textdomain('dirty'); }
        opendir('/');
        chdir('/');
        putenv('TMPDIR=/request-tmp');
        sys_get_temp_dir();
        echo 'dirty';
        return;
    }
    $GLOBALS['ticks'] = 0;
    eval('declare(ticks=1); $a = 1; $b = 2; $c = 3;');
    try {
        $dir = @readdir() === false ? 'closed' : 'open';
    } catch (Throwable $e) {
        $dir = 'none';
    }
    echo json_encode([
        'ticks' => $GLOBALS['ticks'],
        'context' => stream_context_get_options(stream_context_get_default()),
        'autoload' => count(spl_autoload_functions()),
        'wrapper' => in_array('dirtywrap', stream_get_wrappers(), true),
        'data wrapper' => in_array('data', stream_get_wrappers(), true),
        'filter' => in_array('dirty.*', stream_get_filters(), true),
        'dir' => $dir,
        'cwd' => getcwd(),
        'tmp' => sys_get_temp_dir(),
        'assert' => @assert_options(ASSERT_CALLBACK),
        'textdomain' => function_exists('textdomain') ? textdomain(null) : null,
    ]);
})) {
}
PHP);

$cfg = <<<EOT
[global]
error_log = {{FILE:LOG}}
[unconfined]
listen = {{ADDR}}
pm = static
pm.max_children = 1
catch_workers_output = yes
worker.script = $script
EOT;

$tester = new FPM\Tester($cfg);
$tester->start();
$tester->expectLogStartNotices();

$check = function (string $what, mixed $expected, mixed $actual) {
    echo $what, ': ', $expected === $actual ? 'ok' : 'FAILED ' . var_export($actual, true), "\n";
};

$get = fn (string $query = '') => $tester->request(query: $query)->getBody();

$clean = json_decode($get(), true);
$get('a=dirty');
$after = json_decode($get(), true);
foreach ($clean as $key => $value) {
    $check($key, $value, $after[$key]);
}

$tester->terminate();
$tester->close();

?>
Done
--EXPECT--
ticks: ok
context: ok
autoload: ok
wrapper: ok
data wrapper: ok
filter: ok
dir: ok
cwd: ok
tmp: ok
assert: ok
textdomain: ok
Done
--CLEAN--
<?php
require_once "tester.inc";
FPM\Tester::clean();
@unlink(__DIR__ . '/worker-core-state.worker.src.php');
?>
