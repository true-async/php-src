--TEST--
Request context: the output options of the SNMP library and the value retrieval method are put back when the last request in flight ends
--EXTENSIONS--
zend_test
snmp
--FILE--
<?php

/* One copy for the process (the library's own options), put back when the last request ends:
 * what RSHUTDOWN(snmp) does for a script that serves one request. */

$state = fn() => [snmp_get_quick_print(), snmp_get_valueretrieval()];
$boot = $state();

$results = zend_test_request_context_probe(
    function () use ($state) {
        snmp_set_quick_print(true);
        snmp_set_valueretrieval(SNMP_VALUE_PLAIN);
        return $state();
    },
    $state,
    $state
);

var_dump($results[0] === $results[1]);
var_dump($results[1] === $results[2]);
var_dump($results[0] !== $boot);
var_dump($state() === $boot);
?>
--EXPECT--
bool(true)
bool(true)
bool(true)
bool(true)
