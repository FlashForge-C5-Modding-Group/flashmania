#!/bin/sh
# Runs Sonic Mania on the printer's touchscreen in place of GrumpyScreen, and puts
# GrumpyScreen back afterwards. Won't start during a print, and quits if one starts.
# Data.rsdk from your copy of the game goes next to this script. See README.md.
cd "$(dirname "$0")" || exit 1
MOONRAKER=http://127.0.0.1:7125

printing() {
    curl -fs -m 3 "$MOONRAKER/printer/objects/query?print_stats=state" 2>/dev/null |
        grep -q -E '"state": *"(printing|paused)"'
}

# Not every printer has pgrep
pids_matching() {
    for dir in /proc/[0-9]*; do
        pid=${dir#/proc/}
        [ "$pid" = "$$" ] && continue
        tr '\0' ' ' 2>/dev/null < "$dir/cmdline" | grep -q -- "$1" && echo "$pid"
    done
}

if printing; then
    echo "A print is running, not starting Sonic Mania" >&2
    exit 1
fi
if [ ! -f Data.rsdk ]; then
    echo "Data.rsdk is missing: copy it from your copy of the game into $PWD" >&2
    exit 1
fi

# Hold whatever restarts GrumpyScreen, then stop GrumpyScreen itself.
# Letting that go again is all it takes to bring the screen back.
RESTARTER=$(pids_matching '40-grumpyscreen.sh'; pids_matching 'supervise-daemon guppyscreen')
WATCHER=
GAME=

# Match the way GrumpyScreen is turned, if it says
if [ -z "$C5_ROTATE" ]; then
    for pid in $RESTARTER; do
        tr '\0' ' ' < "/proc/$pid/cmdline" | grep -q 'DISPLAY_ROTATE=3' && export C5_ROTATE=3
    done
fi

restore() {
    [ -n "$WATCHER" ] && kill "$WATCHER" 2>/dev/null
    if [ -n "$GAME" ] && kill "$GAME" 2>/dev/null; then
        sleep 1
    fi
    [ -n "$RESTARTER" ] && kill -CONT $RESTARTER 2>/dev/null
}
trap restore EXIT
trap 'exit 0' INT TERM

[ -n "$RESTARTER" ] && kill -STOP $RESTARTER
for pid in $(pids_matching '/usr/data/grumpyscreen/grumpyscreen'); do
    case "$(readlink "/proc/$pid/exe")" in
        */grumpyscreen*) kill "$pid" ;;
    esac
done
sleep 1

# The sound goes to a browser: open this page on a phone or PC and tap Start audio
IP=$(ip -4 -o addr show 2>/dev/null | awk '$2 != "lo" { split($4, a, "/"); print a[1]; exit }')
[ "${C5_AUDIO_PORT:-8095}" != 0 ] && echo "Sound: open http://${IP:-<printer>}:${C5_AUDIO_PORT:-8095} and tap Start audio"

# Below Klipper's priority, so the game can't starve the printer
nice -n 10 ./RSDKv5U "$@" &
GAME=$!

( while kill -0 "$GAME" 2>/dev/null; do
      if printing; then kill "$GAME"; break; fi
      sleep 3
  done ) &
WATCHER=$!

wait "$GAME"
