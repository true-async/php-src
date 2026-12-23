--TEST--
Fiber started by a destructor at the end of the request runs to its end
--FILE--
<?php

class Starter
{
    public function __destruct()
    {
        echo "destructor\n";
        $fiber = new Fiber(static function (): string {
            $value = Fiber::suspend('suspended');
            echo "fiber: ", $value, "\n";

            return 'returned';
        });
        echo $fiber->start(), "\n";
        $fiber->resume('resumed');
        echo $fiber->getReturn(), "\n";
    }
}

$starter = new Starter();
echo "script\n";
?>
--EXPECT--
script
destructor
suspended
fiber: resumed
returned
