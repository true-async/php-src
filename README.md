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

## Benchmark: classic FPM and the worker mode with MySQL and PostgreSQL

Measured on 2026-12-14 on one machine with 4 cores and 15 GB of memory (Ubuntu
24.04): nginx 1.24, MySQL 8.0, PostgreSQL 16, `wrk` and FPM all ran on it, so the
numbers compare the modes with each other and are not absolute. A release build
of this branch (opcache on), one run of 30 s per cell with 64 connections from
`wrk` through nginx, after a warm-up of 5 s. Each cell was run once: there is no
estimate of the spread between runs.

Three modes, the same application (`docs/worker-benchmark/app.php`):

- **classic FPM**, `pm = static`, 8 children: at most 8 requests at once;
- **worker, concurrency 1**, 8 children: the script boots once per child, requests
  one at a time;
- **worker, concurrency 32**, 2 children: up to 64 requests at once, nginx keeps
  its connections to FPM open (`fastcgi_keep_conn`).

Endpoints: no database; one query that takes 5 ms on the server (`SLEEP(0.005)`,
`pg_sleep(0.005)`), standing for a slow query; five selects by primary key. Two
series: a database connection opened for every request, and connections that
outlive the request (`PDO::ATTR_PERSISTENT` in classic FPM, one PDO with
`PDO::ATTR_POOL_ENABLED` per worker child, up to 32 connections).

### Connections reused

![Throughput with connections reused](docs/worker-benchmark/rps-reuse.svg)

![Latency p99 with connections reused](docs/worker-benchmark/p99-reuse.svg)

### A connection per request

![Throughput with a connection per request](docs/worker-benchmark/rps-new.svg)

![Latency p99 with a connection per request](docs/worker-benchmark/p99-new.svg)

![Memory of the FPM processes](docs/worker-benchmark/memory.svg)

### What the numbers say

- **Where requests wait on the database, requests side by side win most.** With a
  query of 5 ms and pooled connections, 2 children with concurrency 32 serve
  11,105 requests/s on MySQL and 8,975 on PostgreSQL, against 1,435 and 1,391 for
  classic FPM with 8 children: 7.7 and 6.5 times as many. Classic FPM is capped by
  its children: 8 requests at once, each about 5 ms.
- **Fast queries gain less:** five key selects give 10,631 requests/s on MySQL
  against 6,034 (1.8 times) and 6,049 on PostgreSQL against 4,446 (1.4 times).
- **Without a database** the worker mode gains from not booting the script:
  36,345 requests/s one at a time and 46,746 side by side, against 34,113.
- **Memory:** 2 worker children took 40-64 MB, 8 classic children 98-160 MB.
- **The pool matters.** With a connection per request, MySQL with a slow query
  still gains 3.5 times (4,773 against 1,352 requests/s), but the selects by key
  are bound by the cost of connecting and all modes are even (about 4,150).
- **PostgreSQL with a connection per request is slower side by side** (208 against
  347 requests/s): `pdo_pgsql` connects with `PQconnectdb()`
  (`ext/pdo_pgsql/pgsql_driver.c`), which blocks the whole child, so 2 children
  connect one at a time each; its queries do not block. With the pool this does not
  happen.
- **The tail is longer side by side:** while the median is lower, p99 is higher
  in several cells (47.5 ms without a database, 89 ms for PostgreSQL with a slow
  query, 40 ms for MySQL selects, pooled). Not investigated yet.

### The numbers

Connections reused:

| endpoint | mode | requests/s | p50, ms | p99, ms | FPM memory, MB |
|---|---|--:|--:|--:|--:|
| MySQL, 1 query of 5 ms | classic FPM, 8 children | 1,435 | 44.29 | 48.06 | 106 |
| MySQL, 1 query of 5 ms | worker, concurrency 1, 8 children | 1,470 | 43.35 | 45.58 | 115 |
| MySQL, 1 query of 5 ms | worker, concurrency 32, 2 children | 11,105 | 5.59 | 8.01 | 44 |
| PostgreSQL, 1 query of 5 ms | classic FPM, 8 children | 1,391 | 45.75 | 49.91 | 159 |
| PostgreSQL, 1 query of 5 ms | worker, concurrency 1, 8 children | 1,415 | 45.02 | 48.12 | 167 |
| PostgreSQL, 1 query of 5 ms | worker, concurrency 32, 2 children | 8,975 | 6.78 | 89.08 | 61 |
| MySQL, 5 key selects | classic FPM, 8 children | 6,034 | 10.44 | 14.70 | 159 |
| MySQL, 5 key selects | worker, concurrency 1, 8 children | 6,763 | 9.38 | 13.13 | 167 |
| MySQL, 5 key selects | worker, concurrency 32, 2 children | 10,631 | 5.53 | 39.98 | 62 |
| PostgreSQL, 5 key selects | classic FPM, 8 children | 4,446 | 14.32 | 19.05 | 160 |
| PostgreSQL, 5 key selects | worker, concurrency 1, 8 children | 5,802 | 11.05 | 16.29 | 167 |
| PostgreSQL, 5 key selects | worker, concurrency 32, 2 children | 6,049 | 10.32 | 19.11 | 60 |

A connection per request:

| endpoint | mode | requests/s | p50, ms | p99, ms | FPM memory, MB |
|---|---|--:|--:|--:|--:|
| no database | classic FPM, 8 children | 34,113 | 1.79 | 3.40 | 98 |
| no database | worker, concurrency 1, 8 children | 36,345 | 1.71 | 2.92 | 108 |
| no database | worker, concurrency 32, 2 children | 46,746 | 1.18 | 47.53 | 40 |
| MySQL, 1 query of 5 ms | classic FPM, 8 children | 1,352 | 47.02 | 51.42 | 106 |
| MySQL, 1 query of 5 ms | worker, concurrency 1, 8 children | 1,373 | 46.34 | 50.00 | 114 |
| MySQL, 1 query of 5 ms | worker, concurrency 32, 2 children | 4,773 | 13.05 | 75.56 | 44 |
| PostgreSQL, 1 query of 5 ms | classic FPM, 8 children | 347 | 181.89 | 226.72 | 159 |
| PostgreSQL, 1 query of 5 ms | worker, concurrency 1, 8 children | 344 | 184.70 | 209.26 | 167 |
| PostgreSQL, 1 query of 5 ms | worker, concurrency 32, 2 children | 208 | 298.42 | 436.31 | 63 |
| MySQL, 5 key selects | classic FPM, 8 children | 4,154 | 15.11 | 23.02 | 159 |
| MySQL, 5 key selects | worker, concurrency 1, 8 children | 4,142 | 15.28 | 19.85 | 167 |
| MySQL, 5 key selects | worker, concurrency 32, 2 children | 4,201 | 14.44 | 37.17 | 61 |
| PostgreSQL, 5 key selects | classic FPM, 8 children | 363 | 173.47 | 227.45 | 159 |
| PostgreSQL, 5 key selects | worker, concurrency 1, 8 children | 375 | 168.88 | 200.40 | 167 |
| PostgreSQL, 5 key selects | worker, concurrency 32, 2 children | 200 | 316.04 | 425.17 | 64 |

No run had socket errors or non-2xx responses, except one socket error in the
PostgreSQL key selects, concurrency 32, connection per request.

### Running it again

`docs/worker-benchmark/run.sh` runs a series; `charts.py` draws the charts from
`results-new.csv` and `results-reuse.csv` (needs matplotlib). The databases need a
`bench` user and database with a table `items (id INT PRIMARY KEY, name
VARCHAR(64))` of 1000 rows; for MySQL 8 without OpenSSL in PHP the user takes
`mysql_native_password`.

```bash
cd docs/worker-benchmark
FPM=/path/to/sapi/fpm/php-fpm CONN=new ./run.sh
FPM=/path/to/sapi/fpm/php-fpm CONN=reuse CASES="sleep:mysql sleep:pgsql pk:mysql pk:pgsql" ./run.sh
python3 charts.py
```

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
