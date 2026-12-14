#!/bin/bash
# Runs the matrix: each mode against each endpoint and database, one FPM at a time,
# through nginx with wrk. Needs nginx, wrk, MySQL and PostgreSQL with the bench
# database (see the README), and FPM in $FPM.
#   FPM=/path/to/php-fpm CONN=new|reuse OUT=results-new.csv ./run.sh
set -u
D=$(cd "$(dirname "$0")" && pwd)
W=${WORK:-$D/work}
FPM=${FPM:?path to php-fpm}
CONN=${CONN:-new}
DURATION=${DURATION:-30s}
CONNECTIONS=${CONNECTIONS:-64}
CASES=${CASES:-"plain: sleep:mysql sleep:pgsql pk:mysql pk:pgsql"}
OUT=${OUT:-$D/results-$CONN.csv}

mkdir -p $W/app $W/tmp
cp $D/app.php $D/classic.php $D/worker.php $W/app/
for f in nginx.conf fpm-classic.conf fpm-w1.conf fpm-w32.conf; do
    sed "s|@DIR@|$W|g" $D/$f.in > $W/$f
done

ms() { # wrk latency like 1.23ms, 450.00us, 1.20s -> ms
    awk -v v="$1" 'BEGIN { n = v + 0; if (v ~ /us$/) n /= 1000; else if (v ~ /ms$/) n = n; else if (v ~ /s$/) n *= 1000; printf "%.2f", n }'
}

echo "mode,endpoint,db,rps,p50_ms,p99_ms,errors,non2xx,fpm_rss_mb" > $OUT
nginx -c $W/nginx.conf
for mode in classic w1 w32; do
    $FPM -R -y $W/fpm-$mode.conf -c $D/php.ini
    sleep 2
    for case in $CASES; do
        endpoint=${case%%:*}; db=${case#*:}
        url="http://127.0.0.1:8090/$mode?e=$endpoint&db=${db:-mysql}&conn=$CONN"
        curl -s "$url" > /dev/null
        wrk -t2 -c$CONNECTIONS -d5s "$url" > /dev/null
        report=$(wrk -t2 -c$CONNECTIONS -d$DURATION --latency "$url")
        rps=$(echo "$report" | awk '/Requests\/sec/ { print $2 }')
        p50=$(ms "$(echo "$report" | awk '$1 == "50%" { print $2 }')")
        p99=$(ms "$(echo "$report" | awk '$1 == "99%" { print $2 }')")
        errors=$(echo "$report" | awk '/Socket errors/ { gsub(",", ""); print $4 + $6 + $8 + $10 }')
        non2xx=$(echo "$report" | awk '/Non-2xx/ { print $5 }')
        rss=$(ps -o rss= -C php-fpm | awk '{ s += $1 } END { printf "%.0f", s / 1024 }')
        echo "$mode,$endpoint,${db:--},$rps,$p50,$p99,${errors:-0},${non2xx:-0},$rss" | tee -a $OUT
    done
    kill $(cat $W/fpm-$mode.pid)
    sleep 2
done
nginx -c $W/nginx.conf -s stop
