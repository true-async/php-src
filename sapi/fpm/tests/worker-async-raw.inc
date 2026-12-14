<?php

/* A FastCGI client on a plain socket, for what the tester's client cannot do:
 * connect now and send the request later, or only part of it. */

function worker_async_raw_record(int $type, string $content): string
{
    $length = strlen($content);
    return chr(1) . chr($type) . "\0\1" . chr($length >> 8) . chr($length & 0xff) . "\0\0" . $content;
}

function worker_async_raw_length(int $length): string
{
    return $length < 128 ? chr($length) : pack('N', $length | 0x80000000);
}

function worker_async_raw_params(array $params): string
{
    $out = '';
    foreach ($params as $name => $value) {
        $out .= worker_async_raw_length(strlen($name)) . worker_async_raw_length(strlen($value)) . $name . $value;
    }
    return $out;
}

/* BEGIN_REQUEST, PARAMS and STDIN for a GET of script with query, or a POST
 * when there is a body; keep asks the server to keep the connection open
 * (FCGI_KEEP_CONN); a body sent without CONTENT_LENGTH is sent as a stream is */
function worker_async_raw_request(string $script, string $query, bool $keep = false, ?string $body = null,
    bool $contentLength = true): string
{
    $params = [
        'GATEWAY_INTERFACE' => 'FastCGI/1.0',
        'REQUEST_METHOD' => $body === null ? 'GET' : 'POST',
        'SCRIPT_FILENAME' => $script,
        'SCRIPT_NAME' => '/' . basename($script),
        'QUERY_STRING' => $query,
        'REQUEST_URI' => '/' . basename($script) . '?' . $query,
        'SERVER_PROTOCOL' => 'HTTP/1.1',
    ];
    if ($body !== null) {
        $params['CONTENT_TYPE'] = 'application/octet-stream';
        if ($contentLength) {
            $params['CONTENT_LENGTH'] = (string) strlen($body);
        }
    }
    $stdin = '';
    foreach (str_split($body ?? '', 1000) as $chunk) {
        if ($chunk !== '') {
            $stdin .= worker_async_raw_record(5, $chunk);
        }
    }
    return worker_async_raw_record(1, "\0\1" . ($keep ? "\1" : "\0") . "\0\0\0\0\0")
        . worker_async_raw_record(4, worker_async_raw_params($params)) . worker_async_raw_record(4, '')
        . $stdin . worker_async_raw_record(5, '');
}

/* The STDOUT of the response, or null when the server closed the connection
 * without ending a response; waits at most $seconds. */
function worker_async_raw_response($socket, float $seconds = 5): ?string
{
    $deadline = microtime(true) + $seconds;
    $data = '';
    $out = '';
    stream_set_blocking($socket, false);
    while (microtime(true) < $deadline) {
        $read = [$socket];
        $write = $except = null;
        if (stream_select($read, $write, $except, 0, 100000) === 0) {
            continue;
        }
        $chunk = fread($socket, 65536);
        if ($chunk === '' || $chunk === false) {
            return null;
        }
        $data .= $chunk;
        while (strlen($data) >= 8) {
            $length = (ord($data[4]) << 8) | ord($data[5]);
            $total = 8 + $length + ord($data[6]);
            if (strlen($data) < $total) {
                break;
            }
            $type = ord($data[1]);
            if ($type === 6) {
                $out .= substr($data, 8, $length);
            } elseif ($type === 3) {
                return $out;
            }
            $data = substr($data, $total);
        }
    }
    return null;
}

/* Seconds until the server closes the connection, at most $seconds */
function worker_async_raw_closed_after($socket, float $seconds): float
{
    $start = microtime(true);
    stream_set_blocking($socket, false);
    while (microtime(true) - $start < $seconds) {
        $read = [$socket];
        $write = $except = null;
        if (stream_select($read, $write, $except, 0, 100000) > 0) {
            $chunk = fread($socket, 65536);
            if ($chunk === '' || $chunk === false) {
                break;
            }
        }
    }
    return microtime(true) - $start;
}

/* The body of a response worker_async_raw_response() returned, or what went wrong */
function worker_async_raw_body(?string $response): string
{
    if ($response === null) {
        return 'no response';
    }
    $end = strpos($response, "\r\n\r\n");
    return $end === false ? "no headers: $response" : substr($response, $end + 4);
}

/* The server closed the connection: it is readable and reads nothing */
function worker_async_raw_is_closed($socket, float $seconds = 0.3): bool
{
    return worker_async_raw_closed_after($socket, $seconds) < $seconds;
}
