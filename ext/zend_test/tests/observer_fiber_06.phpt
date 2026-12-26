--TEST--
Observer: Throwing fiber
--EXTENSIONS--
zend_test
--INI--
zend_test.observer.enabled=1
zend_test.observer.show_output=1
zend_test.observer.observe_all=1
zend_test.observer.fiber_switch=1
--FILE--
<?php

$fiber = new Fiber(function (): void {
    Fiber::suspend();
});

$fiber->start();

try {
    $fiber->throw(new Exception);
} catch (Exception $exception) {

}

?>
--EXPECTF--
<!-- init '%s' -->
<file '%s'>
  <!-- init Fiber::__construct() -->
  <Fiber::__construct>
  </Fiber::__construct>
  <!-- init Fiber::start() -->
  <Fiber::start>
<!-- switching from fiber %s to %s -->
<init '%s'>
    <!-- init {closure:%s:%d}() -->
    <{closure:%s:%d}>
      <!-- init Fiber::suspend() -->
      <Fiber::suspend>
<!-- switching from fiber %s to %s -->
      </Fiber::start>
      <!-- init Exception::__construct() -->
      <Exception::__construct>
      </Exception::__construct>
      <!-- init Fiber::throw() -->
      <Fiber::throw>
<!-- switching from fiber %s to %s -->
        <!-- Exception: Exception -->
      </Fiber::suspend>
      <!-- Exception: Exception -->
    </{closure:%s:%d}>
<!-- switching from fiber %s to %s -->
    <!-- Exception: Exception -->
  </Fiber::throw>
</file '%s'>
<!-- switching from fiber %s to %s -->
<init '%s'>
<!-- switching from fiber %s to %s -->
<!-- switching from fiber %s to %s -->
<returned '%s'>
<!-- switching from fiber %s to %s -->
<returned '%s'>
