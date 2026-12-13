--TEST--
Request context: enter_idle() and leave_idle() run the idle hooks by hand, and suspend/resume go through them
--EXTENSIONS--
zend_test
--FILE--
<?php

/* "unset": no hooks are installed, the calls do nothing (and do not crash).
 * "manual": enter twice and leave once call the hooks that often.
 * "suspend_resume": one suspend and one resume call each hook once. */
var_dump(zend_test_request_idle_pair());
?>
--EXPECT--
array(3) {
  ["unset"]=>
  array(2) {
    [0]=>
    int(0)
    [1]=>
    int(0)
  }
  ["manual"]=>
  array(2) {
    [0]=>
    int(2)
    [1]=>
    int(1)
  }
  ["suspend_resume"]=>
  array(2) {
    [0]=>
    int(1)
    [1]=>
    int(1)
  }
}
