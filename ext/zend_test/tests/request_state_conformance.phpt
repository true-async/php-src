--TEST--
Request context: every registered entry is covered, and a request set aside is isolated from the one that runs meanwhile
--EXTENSIONS--
zend_test
--INI--
precision=14
date.timezone=UTC
--FILE--
<?php

/*
 * zend_test_request_context_probe() plays a SAPI that serves two requests with
 * one script: it runs the first callback as a request, sets that request aside,
 * runs the second callback as another request, brings the first one back and
 * runs the third callback in it. The callbacks must not write
 * output: the probe has no client (the second request starts with no headers
 * and no response code). The start and the end of a request are done
 * the way fpm_worker.c does them (php_request_state_reset(), shutdown functions, ini
 * values put back).
 *
 * Every entry of the registry (php_request_state_register()) must have a case
 * here, or a reason why it has none. A case is isolated when the second request
 * does not see what the first one did, and the first one finds all of it again.
 * A module that is registered and has no case fails this test: write the case
 * (or, if its state cannot be reached from PHP, say where it is covered).
 */

/* kind of every entry: "isolated" is switched, "shared" is not and is documented
 * as shared on purpose, "reset" is only put back when a request ends */
$kinds = [
    'core.sapi' => 'isolated',
    'core.output' => 'isolated',
    'core.ini' => 'isolated',
    'core.handlers' => 'isolated',
    'core.shutdown_functions' => 'isolated',
    'core.globals' => 'isolated',
    'core.superglobals' => 'isolated',
    'core.request' => 'isolated',
    'core.last_error' => 'isolated',
    'core.env' => 'shared',
    'core.statics' => 'shared',
    'core.persistent' => 'shared',
    'streams' => 'isolated',
    'date' => 'isolated',
    'random' => 'isolated',
    'pcre' => 'isolated',
    'zlib' => 'reset',
    'filter' => 'isolated',
    'gettext' => 'shared',
    'intl' => 'isolated',
    'json' => 'isolated',
    'mbstring' => 'isolated',
    'mbstring.regex' => 'shared',
    'session' => 'isolated',
    'standard.ticks' => 'shared',
    'standard.assert' => 'shared',
    'standard.syslog' => 'shared',
    'standard.script_info' => 'shared',
    'standard.environment' => 'shared',
    'standard.request' => 'isolated',
    'spl' => 'isolated',
    'opcache' => 'shared',
    'pgsql' => 'isolated',
    'libxml' => 'isolated',
    'soap' => 'isolated',
    'sockets' => 'isolated',
    'tidy' => 'shared',
    'mysqli' => 'isolated',
    'gmp' => 'isolated',
    'openssl' => 'isolated',
    'odbc' => 'isolated',
    'posix' => 'isolated',
    'pdo_dblib' => 'shared',
    'phar' => 'shared',
    'snmp' => 'shared',
];

/* isolated entries whose state cannot be set or read from PHP in this process,
 * and the test that covers them with real requests */
$elsewhere = [
    'core.request' => 'sapi/fpm/tests/worker-async-client-abort.phpt (connection status, exit status)',
    'filter' => 'sapi/fpm/tests/worker-async-state-overlap.phpt (the raw input of filter_input())',
    'soap' => 'sapi/fpm/tests/worker-async-soap.phpt (a call in progress)',
    'pgsql' => 'sapi/fpm/tests/worker-async-overlap.phpt (needs a server: the default connection)',
];

/* The modules that have an RSHUTDOWN and no entry, known and looked at. A module
 * that shows up here and is not in the list is new: give it an entry. */
$audited = [
    /* pcntl: its RSHUTDOWN puts every signal back to SIG_DFL and frees the table of
     * handlers (php_signal_table) and the queue of pending signals. Those are
     * process wide: a signal disposition is kernel state of the whole process, and
     * a signal is delivered to the process, not to one request. A worker runs
     * RINIT and RSHUTDOWN once for the script (the requests it serves in between
     * do not run them), so this is the teardown of the worker, not an end of
     * request, and there is nothing to switch when requests overlap. Same
     * decision as for posix: do not give it an entry (it would suggest per request
     * handlers); pcntl is process wide, do not use. */
    'pcntl' => 'signal dispositions and pending signals are process wide, RSHUTDOWN is the worker teardown',
    'mysqlnd' => 'statistics of the connections, not request state a script can read',
    'pdo_mysql' => 'nothing per request that is kept across a wait',
    'FFI' => 'process wide native state: callbacks and types are freed by RSHUTDOWN, FFI is not for worker mode',
    'gd' => 'RSHUTDOWN only frees the FreeType font cache, a cache that is rebuilt on use',
    'readline' => 'command line only: RSHUTDOWN frees the completion callback of an interactive shell',
    'zend_test' => 'the test extension',
    /* true_async: RSHUTDOWN only resets the process wide CPU usage sample. The
     * scheduler and the reactor are torn down by the engine shutdown, once per
     * worker script; the requests it serves are coroutines that share them. */
    'true_async' => 'RSHUTDOWN only resets the process wide CPU usage sample',
    /* curl: RSHUTDOWN frees the multi handle and the timer that let curl waits
     * suspend a coroutine. They serve every coroutine of the script, whatever
     * request it belongs to, and hold no value a script can read. */
    'curl' => 'the multi handle of the async curl waits is shared by every coroutine of the script',
];

$cases = [];

$cases['core.sapi'] = [
    function () { http_response_code(404); return http_response_code(); },
    fn() => http_response_code(),
    fn() => http_response_code(),
    [404, false, 404],
];

$cases['core.output'] = [
    function () { ob_start(); echo 'a'; return ob_get_level(); },
    fn() => ob_get_level(),
    function () { $level = ob_get_level(); return [$level, ob_get_clean()]; },
    [1, 0, [1, 'a']],
];

$cases['core.ini'] = [
    function () { ini_set('precision', '5'); return ini_get('precision'); },
    fn() => ini_get('precision'),
    fn() => ini_get('precision'),
    ['5', '14', '5'],
];

$handler = function () { return true; };
$cases['core.handlers'] = [
    function () use ($handler) { set_error_handler($handler); return null; },
    fn() => set_error_handler(null),
    fn() => set_error_handler(null) === $handler,
    [null, null, true],
];

$log = [];
$cases['core.shutdown_functions'] = [
    function () use (&$log) { register_shutdown_function(function () use (&$log) { $log[] = 'first'; }); return null; },
    function () use (&$log) { register_shutdown_function(function () use (&$log) { $log[] = 'second'; }); return null; },
    function () use (&$log) { return $log; },
    [null, null, ['second']],
    /* the second request's functions ran when it ended, the first one's when it did */
    function () use (&$log) { return $log === ['second', 'first']; },
];

$cases['core.globals'] = [
    function () { $GLOBALS['probe_global'] = 'a'; return $GLOBALS['probe_global']; },
    fn() => $GLOBALS['probe_global'] ?? null,
    fn() => $GLOBALS['probe_global'] ?? null,
    ['a', null, 'a'],
    /* the script that served them does not see it either */
    fn() => !isset($GLOBALS['probe_global']),
];

$cases['core.superglobals'] = [
    function () { $_GET['probe'] = 'a'; return isset($_GET['probe']); },
    fn() => isset($_GET['probe']),
    fn() => $_GET['probe'] ?? null,
    [true, false, 'a'],
];

$cases['core.last_error'] = [
    function () { error_clear_last(); @trigger_error('first', E_USER_NOTICE); return error_get_last()['message']; },
    fn() => error_get_last(),
    fn() => error_get_last()['message'] ?? null,
    ['first', null, 'first'],
];

$cases['session'] = [
    function () { session_id('probeid'); return session_id(); },
    fn() => session_id(),
    fn() => session_id(),
    ['probeid', '', 'probeid'],
];

$cases['date'] = [
    function () { date_default_timezone_set('Asia/Tokyo'); return date_default_timezone_get(); },
    fn() => date_default_timezone_get(),
    fn() => date_default_timezone_get(),
    ['Asia/Tokyo', 'UTC', 'Asia/Tokyo'],
];

$cases['json'] = [
    function () { json_decode('{'); return json_last_error(); },
    fn() => json_last_error(),
    fn() => json_last_error(),
    [JSON_ERROR_SYNTAX, JSON_ERROR_NONE, JSON_ERROR_SYNTAX],
];

$cases['libxml'] = [
    function () { libxml_use_internal_errors(true); return libxml_use_internal_errors(); },
    fn() => libxml_use_internal_errors(),
    fn() => libxml_use_internal_errors(),
    [true, false, true],
];

$cases['pcre'] = [
    function () { @preg_match('/./u', "\xff"); return preg_last_error(); },
    fn() => preg_last_error(),
    fn() => preg_last_error(),
    [PREG_BAD_UTF8_ERROR, PREG_NO_ERROR, PREG_BAD_UTF8_ERROR],
];

mt_srand(42);
$following = [mt_rand(), mt_rand()];
$cases['random'] = [
    function () use ($following) { mt_srand(42); return mt_rand() === $following[0]; },
    function () { mt_srand(7); mt_rand(); return true; },
    fn() => mt_rand() === $following[1],
    [true, true, true],
];

$cases['spl'] = [
    function () { spl_autoload_register(function () {}); return count(spl_autoload_functions()); },
    fn() => count(spl_autoload_functions()),
    fn() => count(spl_autoload_functions()),
    [1, 0, 1],
];

$cases['mbstring'] = [
    function () { mb_internal_encoding('ISO-8859-1'); return mb_internal_encoding(); },
    fn() => mb_internal_encoding(),
    fn() => mb_internal_encoding(),
    ['ISO-8859-1', 'UTF-8', 'ISO-8859-1'],
];

class ProbeWrapper {}
$cases['streams'] = [
    function () { stream_wrapper_register('probe', 'ProbeWrapper'); return in_array('probe', stream_get_wrappers(), true); },
    fn() => in_array('probe', stream_get_wrappers(), true),
    fn() => in_array('probe', stream_get_wrappers(), true),
    [true, false, true],
];

$cases['standard.request'] = [
    function () {
        stream_context_set_default(['http' => ['method' => 'PROBE']]);
        return [stream_context_get_options(stream_context_get_default()), strtok('a,b,c', ',')];
    },
    function () {
        return [stream_context_get_options(stream_context_get_default()), strtok('x,y', ',')];
    },
    /* the first request carries on with its own string, not the other's */
    fn() => [stream_context_get_options(stream_context_get_default()), strtok(',')],
    [[['http' => ['method' => 'PROBE']], 'a'], [[], 'x'], [['http' => ['method' => 'PROBE']], 'b']],
];

if (extension_loaded('intl')) {
    $cases['intl'] = [
        function () { @numfmt_create('en_US', 99999); return intl_get_error_code() !== 0; },
        fn() => intl_get_error_code() !== 0,
        fn() => intl_get_error_code() !== 0,
        [true, false, true],
    ];
}

if (extension_loaded('gmp')) {
    gmp_random_seed(5);
    $bits = [gmp_strval(gmp_random_bits(32)), gmp_strval(gmp_random_bits(32))];
    $cases['gmp'] = [
        function () use ($bits) { gmp_random_seed(5); return gmp_strval(gmp_random_bits(32)) === $bits[0]; },
        function () { gmp_random_seed(1); gmp_random_bits(32); return true; },
        fn() => gmp_strval(gmp_random_bits(32)) === $bits[1],
        [true, true, true],
    ];
}

if (extension_loaded('openssl')) {
    /* two errors are queued, the first request reads one: the second must see none and the first still has the other */
    $cases['openssl'] = [
        function () { for ($i = 0; $i < 3; $i++) { @openssl_pkey_get_private('not a key'); } return openssl_error_string() !== false; },
        fn() => openssl_error_string(),
        function () { $left = openssl_error_string() !== false; while (openssl_error_string() !== false); return $left; },
        [true, false, true],
    ];
}

if (extension_loaded('odbc')) {
    $cases['odbc'] = [
        function () { @odbc_connect('no such data source', '', ''); return odbc_error(); },
        fn() => odbc_error(),
        fn() => odbc_error(),
        ['IM002', '', 'IM002'],
    ];
}

if (extension_loaded('posix')) {
    $cases['posix'] = [
        function () { @posix_kill(PHP_INT_MAX >> 40, 0); return posix_get_last_error(); },
        fn() => posix_get_last_error(),
        fn() => posix_get_last_error(),
        [3, 0, 3],
    ];
}

if (extension_loaded('mysqli')) {
    /* nothing listens on port 1: the attempt fails at once and leaves its error and the report mode behind */
    $cases['mysqli'] = [
        function () { mysqli_report(MYSQLI_REPORT_OFF); @mysqli_connect('127.0.0.1', 'u', 'p', 'd', 1); return [mysqli_connect_errno() > 0, (new mysqli_driver)->report_mode]; },
        fn() => [mysqli_connect_errno(), (new mysqli_driver)->report_mode],
        fn() => [mysqli_connect_errno() > 0, (new mysqli_driver)->report_mode],
        [[true, 0], [0, MYSQLI_REPORT_ERROR | MYSQLI_REPORT_STRICT], [true, 0]],
    ];
}

if (extension_loaded('sockets')) {
    $cases['sockets'] = [
        function () {
            $socket = socket_create(AF_INET, SOCK_STREAM, SOL_TCP);
            @socket_connect($socket, '127.0.0.1', 1);
            return socket_last_error() > 0;
        },
        fn() => socket_last_error(),
        fn() => socket_last_error() > 0,
        [true, 0, true],
    ];
}

$problems = [];
$registry = zend_test_request_state_registry();
$names = array_column($registry, 'name');

foreach ($registry as $entry) {
    $name = $entry['name'];

    if (!isset($kinds[$name])) {
        $problems[] = "$name: registered, but this test does not know it (kind {$entry['kind']})";
        continue;
    }
    if ($kinds[$name] !== $entry['kind']) {
        $problems[] = "$name: is {$entry['kind']}, the test says {$kinds[$name]}";
        continue;
    }
    if ($entry['description'] === '') {
        $problems[] = "$name: has no description";
    }
    if (!in_array($entry['scope'], ['request', 'context'], true)) {
        $problems[] = "$name: has no scope (registered as '{$entry['scope']}'): choose request or context";
    }
    if ($entry['kind'] !== 'isolated') {
        continue;
    }
    if (isset($elsewhere[$name])) {
        continue;
    }
    if (!isset($cases[$name])) {
        $problems[] = "$name: isolated and has no conformance case";
        continue;
    }

    [$first, $second, $third, $expected] = $cases[$name];
    $log = [];
    $results = zend_test_request_context_probe($first, $second, $third);

    if ($results !== $expected) {
        $problems[] = "$name: " . json_encode($results) . ' instead of ' . json_encode($expected);
    }
    if (isset($cases[$name][4]) && !$cases[$name][4]()) {
        $problems[] = "$name: the check after the probe failed";
    }

    /* the end of the request puts back what the script had, for every entry that has a reset */
    if ($entry['reset'] && $name !== 'core.shutdown_functions') {
        $after = $second();
        if ($after !== $expected[1]) {
            $problems[] = "$name: " . json_encode($after) . ' after the request ended, the script had ' . json_encode($expected[1]);
        }
    }

    /* what no reset takes away, as the SAPI does when a request ends */
    if ($name === 'core.superglobals') {
        unset($_GET['probe']);
    } elseif ($name === 'core.last_error') {
        error_clear_last();
    } elseif ($name === 'core.sapi') {
        http_response_code(200);
    } elseif ($name === 'core.output') {
        while (ob_get_level()) {
            ob_end_clean();
        }
    }
}

/* a case for something that is not registered is a case for a module that went away */
foreach (array_keys($cases) as $name) {
    /* a case for an extension this build does not have has nothing to check */
    if (!in_array($name, $names, true) && extension_loaded(strtok($name, '.'))) {
        $problems[] = "$name: has a case and is not registered";
    }
}
foreach (array_keys($elsewhere) as $name) {
    if (!in_array($name, $names, true) && !in_array($name, ['filter', 'soap', 'pgsql'], true)) {
        $problems[] = "$name: listed as covered elsewhere and is not registered";
    }
}

/* the registry is in the order the code relies on: the core first, in the order of its dependencies */
$core = array_slice($names, 0, 12);
if ($core !== ['core.sapi', 'core.output', 'core.ini', 'core.handlers', 'core.shutdown_functions',
        'core.globals', 'core.superglobals', 'core.request', 'core.last_error', 'core.env', 'core.statics', 'core.persistent']) {
    $problems[] = 'the core entries are not first, or not in their declared order: ' . implode(', ', $core);
}

/* the audit: modules with an RSHUTDOWN and no entry */
foreach (zend_test_request_state_audit() as $module) {
    if (!isset($audited[$module])) {
        $problems[] = "$module: has an RSHUTDOWN and no entry in the registry, and is not in the audited list";
    }
}

echo $problems ? implode("\n", $problems) . "\n" : "all entries covered\n";
?>
--EXPECT--
all entries covered
