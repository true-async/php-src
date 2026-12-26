--TEST--
Observer: the calls that a fatal error has cut have ended when the script goes on after it
--EXTENSIONS--
zend_test
session
--INI--
zend_test.observer.enabled=1
zend_test.observer.show_output=1
zend_test.observer.observe_all=1
session.use_cookies=0
session.cache_limiter=
display_errors=0
output_buffering=65536
--FILE--
<?php
/* session_destroy() goes on after a fatal error in close(). */

final class FailsInClose extends SessionHandler
{
    public function open(string $path, string $name): bool { return true; }
    public function read(string $id): string { return ''; }
    public function write(string $id, string $data): bool { return true; }
    public function destroy(string $id): bool { return true; }
    public function close(): bool { fail(); }
}

function fail() { eval('class Twice {} class Twice {}'); }

function destroy()
{
    session_destroy();
    after();
}

function after() {}

session_set_save_handler(new FailsInClose(), false);
session_start();
destroy();
echo "done\n";
?>
--EXPECTF--
<!-- init '%s' -->
<file '%s'>
  <!-- init session_set_save_handler() -->
  <session_set_save_handler>
  </session_set_save_handler>
  <!-- init session_start() -->
  <session_start>
    <!-- init FailsInClose::open() -->
    <FailsInClose::open>
    </FailsInClose::open>
    <!-- init SessionHandler::create_sid() -->
    <SessionHandler::create_sid>
    </SessionHandler::create_sid>
    <!-- init FailsInClose::read() -->
    <FailsInClose::read>
    </FailsInClose::read>
  </session_start>
  <!-- init destroy() -->
  <destroy>
    <!-- init session_destroy() -->
    <session_destroy>
      <!-- init FailsInClose::destroy() -->
      <FailsInClose::destroy>
      </FailsInClose::destroy>
      <!-- init FailsInClose::close() -->
      <FailsInClose::close>
        <!-- init fail() -->
        <fail>
          <!-- init '%s(%d) : eval()'d code' -->
          <file '%s(%d) : eval()'d code'>
          </file '%s(%d) : eval()'d code'>
        </fail>
      </FailsInClose::close>
    </session_destroy>
    <!-- init after() -->
    <after>
    </after>
  </destroy>
done
</file '%s'>
