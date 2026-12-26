--TEST--
SoapClient: after a SoapFault that was made of a fatal error, generators run their finally blocks and the garbage collector works
--EXTENSIONS--
soap
--FILE--
<?php
/* The fault is made with a bailout, and a bailout prepares PHP for the end of the script. */

function check_the_engine(): void
{
    $generator = (static function () {
        try {
            yield 1;
        } finally {
            echo "finally\n";
        }
    })();
    $generator->current();
    unset($generator);

    var_dump(gc_status()['protected']);
}

try {
    new SoapClient(__DIR__ . '/there_is_no_such.wsdl');
} catch (SoapFault $e) {
    echo get_class($e), "\n";
}

check_the_engine();
?>
--EXPECT--
SoapFault
finally
bool(false)
