#!/bin/sh
# Boot firmware may set a build-time date before networking is ready.
# Retry NTP in the background so video timestamps become current after Wi-Fi connects.
export TZ=CST-8

while :; do
    if ntpdate -t 3 time.runde.pro; then
        hwclock -w
        date '+time synchronized: %Y-%m-%d %H:%M:%S %Z'
        exit 0
    fi
    sleep 10
done
