<div align="center">
    <a href="https://www.php.net">
        <img
            alt="PHP"
            src="https://www.php.net/images/logos/new-php-logo.svg"
            width="150">
    </a>
</div>

# This branch: FPM worker mode on TrueAsync (experimental)

Branch `true-async-fpm` adds a worker mode to PHP-FPM: a pool runs one PHP
script, `worker.script`, that boots once and then serves request after request
with `php_worker_handle_request()`. With `worker.concurrency` above 1 a child
serves several requests at once: each request is a coroutine of the
[TrueAsync](https://github.com/true-async/php-async) extension in its own
Scope, and FastCGI input and output wait in its reactor. The worker mode and the
request state registry come from jwage/php-src (PR 2 and PR 8), with their
scheduler replaced by the TrueAsync ABI (`Zend/zend_async_API.h`).

The rest of this file is the upstream README.

## Getting the sources

Both repositories have a branch `true-async-fpm`. The extension goes into
`ext/async` of the PHP tree:

```bash
git clone --branch true-async-fpm https://github.com/true-async/php-src.git
git clone --branch true-async-fpm https://github.com/true-async/php-async.git php-src/ext/async
```

## Building

Besides the usual PHP build dependencies (see [Building PHP source code](#building-php-source-code)
below) the extension needs libuv 1.45 or newer. On Ubuntu or Debian:

```bash
sudo apt install -y pkg-config build-essential autoconf bison re2c libxml2-dev libsqlite3-dev libuv1-dev
```

In order: generate `configure` (the extension is picked up from `ext/async`),
configure, build.

```bash
cd php-src
./buildconf --force
./configure --enable-fpm --enable-async --enable-async-request-switch
make -j"$(nproc)"
```

`--enable-async-request-switch` builds the engine hook that moves a request's
state in and out when coroutines of different requests take turns; without it
`worker.concurrency` above 1 is refused. Add `--enable-debug` for a debug build.
The binaries are `sapi/fpm/php-fpm` and `sapi/cli/php`; `make install` installs
them.

## A worker pool

The script boots once, then hands each request to a callable. The handler sees
the request's superglobals, headers, output and session as in a classic
request:

```php
<?php
// /var/www/app/worker.php
$app = require __DIR__ . '/bootstrap.php';

while (php_worker_handle_request(function () use ($app) {
    $app->handle($_SERVER, $_GET, $_POST);
})) {
}
```

```ini
[app]
listen = 127.0.0.1:9000
pm = static
pm.max_children = 4
pm.max_requests = 10000
worker.script = /var/www/app/worker.php
; requests one child runs at once; 1 serves them one at a time
worker.concurrency = 16
```

With nginx, `fastcgi_keep_conn on` keeps connections to FPM open; a child
reuses them for the next requests:

```nginx
upstream php_workers {
    server 127.0.0.1:9000;
    keepalive 16;
}

server {
    listen 8080;
    location / {
        include fastcgi_params;
        fastcgi_param SCRIPT_FILENAME /var/www/app/worker.php;
        fastcgi_keep_conn on;
        fastcgi_pass php_workers;
    }
}
```

What a request changes and what it shares: superglobals, headers, output
buffers, the session, ini values, error and exception handlers, shutdown
functions and global variables (`$GLOBALS`, `global`) belong to the request and
go when it ends. Objects the script holds, static variables and static
properties, classes and functions, and open connections are shared by every
request of the child, as they are across requests one at a time.

## Tests

```bash
TEST_PHP_EXECUTABLE=sapi/cli/php sapi/cli/php run-tests.php -j4 sapi/fpm/tests
TEST_FPM_WORKER_CONCURRENCY=4 TEST_PHP_EXECUTABLE=sapi/cli/php sapi/cli/php run-tests.php -j4 sapi/fpm/tests/worker-*.phpt
```

The FPM tests talk FastCGI to FPM directly, not through a web server. Run as
root they need `TEST_FPM_RUN_AS_ROOT=1`. `TEST_FPM_WORKER_CONCURRENCY` runs the
worker mode tests with requests side by side; the tests named
`worker-async-*` always do.

## Known limits

- `max_execution_time` is not enforced in worker mode;
  `request_terminate_timeout` is, per request.
- Static variables and static properties are not isolated per request.
- A coroutine that outlives its request runs with no request, or with another
  request's state.
- On a fatal error the output of the script's own shutdown functions does not
  reach the response.
- A child with only idle kept connections shows as Idle on the scoreboard, so
  `ondemand` and `dynamic` may stop it while nginx is about to send on one of
  them.

# The PHP Interpreter

PHP is a popular general-purpose scripting language that is especially suited to
web development. Fast, flexible and pragmatic, PHP powers everything from your
blog to the most popular websites in the world.

PHP is distributed under the [Modified BSD License](LICENSE)
(SPDX-License-Identifier: `BSD-3-Clause`).

[![Test](https://github.com/php/php-src/actions/workflows/test.yml/badge.svg)](https://github.com/php/php-src/actions/workflows/test.yml)
[![Fuzzing Status](https://oss-fuzz-build-logs.storage.googleapis.com/badges/php.svg)](https://issues.oss-fuzz.com/issues?q=project:php)

## Documentation

The PHP manual is available at [php.net/docs](https://www.php.net/docs).

## Installation

### Prebuilt packages and binaries

Prebuilt packages and binaries can be used to get up and running fast with PHP.

For Windows, the PHP binaries can be obtained from
[windows.php.net](https://windows.php.net). After extracting the archive the
`*.exe` files are ready to use.

For other systems, see the [installation chapter](https://www.php.net/install).

### Building PHP source code

*For Windows, see [Build your own PHP on Windows](https://wiki.php.net/internals/windows/stepbystepbuild_sdk_2).*

For a minimal PHP build from Git, you will need autoconf, bison, and re2c. For
a default build, you will additionally need libxml2 and libsqlite3.

On Ubuntu, you can install these using:

```shell
sudo apt install -y pkg-config build-essential autoconf bison re2c libxml2-dev libsqlite3-dev
```

On Fedora, you can install these using:

```shell
sudo dnf install re2c bison autoconf make ccache libxml2-devel sqlite-devel
```

On MacOS, you can install these using `brew`:

```shell
brew install autoconf bison re2c libiconv libxml2 sqlite
```

or with `MacPorts`:

```shell
sudo port install autoconf bison re2c libiconv libxml2 sqlite3
```

Generate configure:

```shell
./buildconf
```

Configure your build. `--enable-debug` is recommended for development, see
`./configure --help` for a full list of options.

```shell
# For development
./configure --enable-debug
# For production
./configure
```

Build PHP. To speed up the build, specify the maximum number of jobs using the
`-j` argument:

```shell
make -j4
```

The number of jobs should usually match the number of available cores, which
can be determined using `nproc`.

## Testing PHP source code

PHP ships with an extensive test suite, the command `make test` is used after
successful compilation of the sources to run this test suite.

Tests run in parallel by default, using up to 10 detected logical processors.
Set `-jN` in `TEST_PHP_ARGS` or `TESTS` to override the worker count:

```shell
make TEST_PHP_ARGS=-j4 test
```

This runs `make test` with a maximum of 4 concurrent jobs. Alternatively,
use `-j1` to run tests sequentially.

Use the `TEST_PHP_ARGS` or `TESTS` variable to test only specific directories:

```shell
make TESTS=tests/lang/ test
```

The [qa.php.net](https://qa.php.net) site provides more detailed info about
testing and quality assurance.

## Installing PHP built from source

After a successful build (and test), PHP may be installed with:

```shell
make install
```

Depending on your permissions and prefix, `make install` may need superuser
permissions.

## PHP extensions

Extensions provide additional functionality on top of PHP. PHP consists of many
essential bundled extensions. Additional extensions can be found on the
[PIE Extensions](https://packagist.org/extensions) list, and installed with
[🥧 PIE, the PHP Installer for Extensions](https://github.com/php/pie) or the
deprecated PHP Extension Community Library - [PECL](https://pecl.php.net).

## Contributing

The PHP source code is located in the Git repository at
[github.com/php/php-src](https://github.com/php/php-src). Contributions are most
welcome by forking the repository and sending a pull request.

Discussions are done on GitHub, but depending on the topic can also be relayed
to the official PHP developer mailing list internals@lists.php.net.

New features require an RFC and must be accepted by the developers. See
[Request for comments - RFC](https://wiki.php.net/rfc) and
[Voting on PHP features](https://wiki.php.net/rfc/voting) for more information
on the process.

Bug fixes don't require an RFC. If the bug has a GitHub issue, reference it in
the commit message using `GH-NNNNNN`. Use `#NNNNNN` for tickets in the old
[bugs.php.net](https://bugs.php.net) bug tracker.

    Fix GH-7815: php_uname doesn't recognise latest Windows versions
    Fix #55371: get_magic_quotes_gpc() throws deprecation warning

See [Git workflow](https://wiki.php.net/vcs/gitworkflow) for details on how pull
requests are merged.

### Guidelines for contributors

See further documents in the repository for more information on how to
contribute:

- [Contributing to PHP](/CONTRIBUTING.md)
- [PHP coding standards](/CODING_STANDARDS.md)
- [Internal documentation](https://php.github.io/php-src/)
- [Mailing list rules](/docs/mailinglist-rules.md)
- [PHP release process](/docs/release-process.md)

## Credits

For the list of people who've put work into PHP, please see the
[PHP credits page](https://www.php.net/credits.php).
