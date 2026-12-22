--TEST--
curl_multi_select() in a coroutine: a transfer that ended before the call ends the wait, a running one does not
--EXTENSIONS--
curl
true_async
--FILE--
<?php

use function Async\spawn;
use function Async\await;
use function Async\delay;

// Each connection is answered after the delay in ms its path names.
$server = stream_socket_server('tcp://127.0.0.1:0');
$address = stream_socket_get_name($server, false);

$acceptor = spawn(function () use ($server) {
    while ($client = @stream_socket_accept($server, 30)) {
        spawn(function () use ($client) {
            $request = fgets($client);
            if ($request === false) {
                return;   // the transfer was dropped before it sent anything
            }
            while (($line = fgets($client)) !== false && $line !== "\r\n");
            delay((int) substr(explode(' ', $request)[1], 1));
            @fwrite($client, "HTTP/1.1 200 OK\r\nContent-Length: 2\r\nConnection: close\r\n\r\nok");
            fclose($client);
        });
    }
});

function transfer(string $address, int $ms): CurlHandle {
    $ch = curl_init("http://$address/$ms");
    curl_setopt($ch, CURLOPT_RETURNTRANSFER, true);
    return $ch;
}

function select_ms(CurlMultiHandle $mh, float $timeout): float {
    $start = hrtime(true);
    curl_multi_select($mh, $timeout);
    return (hrtime(true) - $start) / 1e6;
}

function report(string $label, bool $ok, float $ms): void {
    echo $label, ': ', $ok ? 'yes' : sprintf('NO (%.0f ms)', $ms), "\n";
}

await(spawn(function () use ($address) {
    // The delay() calls are what a coroutine does between exec and select: the
    // event loop finishes the transfers meanwhile.
    $mh = curl_multi_init();
    curl_multi_add_handle($mh, transfer($address, 1));
    curl_multi_exec($mh, $active);
    delay(200);
    $ms = select_ms($mh, 2.0);
    report('all ended, returned at once', $ms < 1000, $ms);
    curl_multi_exec($mh, $active);
    echo "active: $active\n";

    $mh = curl_multi_init();
    curl_multi_add_handle($mh, transfer($address, 1));
    curl_multi_add_handle($mh, transfer($address, 5000));
    curl_multi_exec($mh, $active);
    delay(200);
    $ms = select_ms($mh, 2.0);
    report('one of two ended, returned at once', $ms < 1000, $ms);
    curl_multi_exec($mh, $active);
    echo "active: $active\n";

    // The exec above reported the ended transfer, so there is nothing new.
    $ms = select_ms($mh, 0.3);
    report('the other one runs, waited', $ms > 250, $ms);

    // The new transfer keeps the running count where it was.
    curl_multi_add_handle($mh, transfer($address, 1));
    curl_multi_exec($mh, $active);
    delay(200);
    curl_multi_add_handle($mh, transfer($address, 5000));
    $ms = select_ms($mh, 2.0);
    report('one ended and one added, returned at once', $ms < 1000, $ms);

    $mh = curl_multi_init();
    curl_multi_add_handle($mh, transfer($address, 600));
    $loops = 0;
    $start = hrtime(true);
    do {
        curl_multi_exec($mh, $active);
        if ($active) {
            curl_multi_select($mh, 5.0);
        }
        $loops++;
    } while ($active);
    $ms = (hrtime(true) - $start) / 1e6;
    report('woken by the end of the transfer', $ms > 550 && $ms < 3000, $ms);
    echo 'did not spin: ', $loops < 20 ? 'yes' : "NO ($loops)", "\n";

    // A write callback ends its transfer outside of a socket event.
    $mh = curl_multi_init();
    foreach ([1, 5000] as $delay) {
        $ch = transfer($address, $delay);
        curl_setopt($ch, CURLOPT_WRITEFUNCTION, function ($ch, $data) {
            delay(50);
            return strlen($data);
        });
        curl_multi_add_handle($mh, $ch);
    }
    curl_multi_exec($mh, $active);
    $ms = select_ms($mh, 2.0);
    report('woken by the end of a write callback', $ms < 1000, $ms);
}));

$acceptor->cancel();
echo "Done\n";
?>
--EXPECT--
all ended, returned at once: yes
active: 0
one of two ended, returned at once: yes
active: 1
the other one runs, waited: yes
one ended and one added, returned at once: yes
woken by the end of the transfer: yes
did not spin: yes
woken by the end of a write callback: yes
Done
