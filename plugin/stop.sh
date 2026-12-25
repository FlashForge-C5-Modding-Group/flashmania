#!/bin/sh
# SONIC_MANIA_STOP: quits the game; mania.sh then puts the screen back.
pids=
for d in /proc/[0-9]*; do
    case "$({ tr '\0' ' ' < "$d/cmdline"; } 2>/dev/null)" in
        ./RSDKv5U*) pids="$pids ${d#/proc/}" ;;
    esac
done
if [ -z "$pids" ]; then
    echo "Sonic Mania isn't running"
    exit 0
fi
kill $pids
echo "Sonic Mania stopped; the touchscreen comes back in a few seconds"
