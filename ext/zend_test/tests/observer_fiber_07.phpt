--TEST--
Observer: Fibers that run one after another share a context
--DESCRIPTION--
A Fiber that ends gives its context back to the pool, and the next one takes it: the observer sees one
<init> for both, and <returned> when the pool is closed.
--EXTENSIONS--
zend_test
--INI--
zend_test.observer.enabled=1
zend_test.observer.show_output=1
zend_test.observer.fiber_switch=1
--FILE--
<?php

function work(int $n): void {
    echo "work $n\n";
}

for ($i = 1; $i <= 2; $i++) {
    $fiber = new Fiber(work(...));
    $fiber->start($i);
}

echo "end\n";

?>
--EXPECTF--
<!-- init '%s' -->
<!-- init Fiber::__construct() -->
<!-- init Fiber::start() -->
<!-- switching from fiber %s to %s -->
<init '%s'>
<!-- init work() -->
work 1
<!-- switching from fiber %s to %s -->
<!-- switching from fiber %s to %s -->
work 2
<!-- switching from fiber %s to %s -->
end
<!-- switching from fiber %s to %s -->
<init '%s'>
<!-- switching from fiber %s to %s -->
<!-- switching from fiber %s to %s -->
<returned '%s'>
<!-- switching from fiber %s to %s -->
<returned '%s'>
