--TEST--
session_destroy(): after a fatal error in close() of a user handler, generators run their finally blocks and the garbage collector works
--EXTENSIONS--
session
--INI--
session.use_cookies=0
session.cache_limiter=
--FILE--
<?php
/* session_destroy() goes on after the error, and so does the script. */

final class FailsInClose implements SessionHandlerInterface
{
    public function open(string $path, string $name): bool { return true; }
    public function read(string $id): string { return ''; }
    public function write(string $id, string $data): bool { return true; }
    public function destroy(string $id): bool { return true; }
    public function gc(int $max_lifetime): int { return 0; }
    public function create_sid(): string { return 'id'; }
    public function validateId(string $id): bool { return true; }

    public function close(): bool
    {
        eval('class Twice {}');
        eval('class Twice {}');
    }
}

session_set_save_handler(new FailsInClose(), false);
session_start();
session_destroy();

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
?>
--EXPECTF--
Fatal error: Cannot redeclare class Twice (previously declared in %s:1) in %s on line 1
finally
bool(false)
