--TEST--
Observer: Nested fibers with unfinished fiber
--DESCRIPTION--
A Fiber runs in a pooled context: <returned> is the end of that context, not of the Fiber.
--EXTENSIONS--
zend_test
--INI--
zend_test.observer.enabled=1
zend_test.observer.show_output=1
zend_test.observer.fiber_switch=1
--FILE--
<?php

$fiber = new Fiber(function (): void {
    Fiber::suspend();

    $fiber = new Fiber(function (): void {
        Fiber::suspend();
    });

    $fiber->start();

    Fiber::suspend();
});

$fiber->start();
$fiber->resume();
$fiber->resume();

?>
--EXPECTF--
<!-- init '%s' -->
<!-- init Fiber::__construct() -->
<!-- init Fiber::start() -->
<!-- switching from fiber %s to %s -->
<init '%s'>
<!-- init {closure:%s:%d}() -->
<!-- init Fiber::suspend() -->
<!-- switching from fiber %s to %s -->
<!-- init Fiber::resume() -->
<!-- switching from fiber %s to %s -->
<!-- switching from fiber %s to %s -->
<init '%s'>
<!-- init {closure:%s:%d}() -->
<!-- switching from fiber %s to %s -->
<!-- switching from fiber %s to %s -->
<!-- switching from fiber %s to %s -->
<!-- switching from fiber %s to %s -->
<!-- switching from fiber %s to %s -->
<!-- switching from fiber %s to %s -->
<init '%s'>
<!-- switching from fiber %s to %s -->
<!-- switching from fiber %s to %s -->
<returned '%s'>
<!-- switching from fiber %s to %s -->
<!-- switching from fiber %s to %s -->
<returned '%s'>
<!-- switching from fiber %s to %s -->
<returned '%s'>
