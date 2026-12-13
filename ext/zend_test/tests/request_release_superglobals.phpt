--TEST--
php_worker_release_superglobals(): $_SERVER too, several passes, bool result
--EXTENSIONS--
zend_test
--FILE--
<?php

class Holder {
    public static int $destructed = 0;
    public function __construct(private string $name, private bool $again = false) {}
    public function __destruct() {
        self::$destructed++;
        echo "destruct {$this->name}\n";
        if ($this->again) {
            /* a destructor that puts data back while the arrays are emptied */
            $_GET['back'] = new Holder("from {$this->name}");
        }
    }
}

/* nothing in the arrays: nothing released */
$_GET = $_POST = $_COOKIE = $_FILES = $_REQUEST = [];
$_SERVER = [];
unset($_SESSION);
var_dump(zend_test_release_superglobals());

/* every one of them, $_SERVER and $_SESSION included */
$_GET = ['a' => new Holder('get')];
$_POST = ['a' => new Holder('post')];
$_COOKIE = ['a' => new Holder('cookie')];
$_FILES = ['a' => new Holder('files')];
$_REQUEST = ['a' => new Holder('request')];
$_SERVER = ['a' => new Holder('server'), 'argv' => ['x']];
$_SESSION = ['a' => new Holder('session')];
var_dump(zend_test_release_superglobals());
var_dump($_GET, $_POST, $_COOKIE, $_FILES, $_REQUEST, $_SERVER, isset($_SESSION));
var_dump(Holder::$destructed);

/* nothing left: the next call releases nothing */
var_dump(zend_test_release_superglobals());

/* a destructor that stores new data: released by a further pass */
Holder::$destructed = 0;
$_GET = ['a' => new Holder('first', true)];
var_dump(zend_test_release_superglobals());
var_dump($_GET, Holder::$destructed);

/* bounded: a destructor that always stores something does not hold the thread */
class Forever {
    public static int $n = 0;
    public static bool $stop = false;
    public function __destruct() {
        self::$n++;
        if (!self::$stop) {
            $_SERVER['again'] = new Forever;
        }
    }
}
$_SERVER = ['a' => new Forever];
var_dump(zend_test_release_superglobals());
var_dump(Forever::$n);
Forever::$stop = true;
$_SERVER = [];
?>
--EXPECT--
bool(false)
destruct get
destruct post
destruct cookie
destruct files
destruct request
destruct server
destruct session
bool(true)
array(0) {
}
array(0) {
}
array(0) {
}
array(0) {
}
array(0) {
}
array(0) {
}
bool(false)
int(7)
bool(false)
destruct first
destruct from first
bool(true)
array(0) {
}
int(2)
bool(true)
int(8)
