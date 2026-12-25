#!/bin/sh
# Runs Sonic Mania on the printer's touchscreen in place of GrumpyScreen,
# HelixScreen or HappyScreen, and puts the screen back afterwards. Won't start
# during a print, and quits if one starts. Data.rsdk from your copy of the game
# goes next to this script. See README.md.
# MANIA_DIR: the folder with Data.rsdk, RSDKv5U and the saves, by default this
# script's own (the plugin's start.sh sets its data folder)
cd "${MANIA_DIR:-$(dirname "$0")}" || exit 1
MOONRAKER=http://127.0.0.1:7125

printing() {
    curl -fs -m 3 "$MOONRAKER/printer/objects/query?print_stats=state" 2>/dev/null |
        grep -q -E '"state": *"(printing|paused)"'
}

# PIDs whose command line matches one of the shell patterns. Not every printer
# has pgrep, and a grep would match its own command line.
pids_matching() {
    for dir in /proc/[0-9]*; do
        pid=${dir#/proc/}
        [ "$pid" = "$$" ] && continue
        cmd=$({ tr '\0' ' ' < "$dir/cmdline"; } 2>/dev/null) || continue
        for pattern in "$@"; do
            case "$cmd" in
                $pattern) echo "$pid"; break ;;
            esac
        done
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

# Hold whatever restarts the screen, then stop the screen itself.
# Letting that go again is all it takes to bring the screen back.
RESTARTER=$(pids_matching '*40-grumpyscreen.sh*' '*supervise-daemon guppyscreen*' '*41-helixscreen.sh*' \
    '*42-happyscreen.sh*')
HELIX=$(pids_matching '*/helixscreen/bin/helix-launcher.sh*' '*/helixscreen/bin/helix-watchdog*' \
    '*/helixscreen/bin/helix-screen*' '*/helixscreen/bin/helix-splash*')
HAPPY=$(pids_matching '*/happyscreen/happyscreen*')
WATCHER=
GAME=

# Match the way the screen is turned, if it says
if [ -z "$C5_ROTATE" ]; then
    for pid in $RESTARTER; do
        tr '\0' ' ' < "/proc/$pid/cmdline" | grep -q 'DISPLAY_ROTATE=3' && export C5_ROTATE=3
    done
    # HelixScreen's 90 is GrumpyScreen's display_rotate: 1, the game's default
    for pid in $HELIX; do
        tr '\0' '\n' < "/proc/$pid/environ" 2>/dev/null | grep -q '^HELIX_DISPLAY_ROTATION=270$' && export C5_ROTATE=3
    done
    # HappyScreen reads DISPLAY_ROTATE from its environment, else display_rotate
    # from its config: the config folder's copy wins, as in 42-happyscreen.sh
    if [ -n "$HAPPY" ]; then
        HAPPY_ROT=
        for pid in $HAPPY; do
            HAPPY_ROT=$(tr '\0' '\n' < "/proc/$pid/environ" 2>/dev/null |
                sed -n 's/^DISPLAY_ROTATE=\([0-9][0-9]*\)$/\1/p' | head -n 1)
            [ -n "$HAPPY_ROT" ] && break
        done
        if [ -z "$HAPPY_ROT" ]; then
            HAPPY_CFG=/usr/data/opencreator/klipper/config/happyscreen.cfg
            [ -f "$HAPPY_CFG" ] || HAPPY_CFG=/usr/data/happyscreen/happyscreen.cfg
            HAPPY_ROT=$(sed -n 's/^ *display_rotate: *\([0-9][0-9]*\).*/\1/p' "$HAPPY_CFG" 2>/dev/null | head -n 1)
        fi
        [ "$HAPPY_ROT" = 3 ] && export C5_ROTATE=3
    fi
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
for pid in $(pids_matching '*/usr/data/grumpyscreen/grumpyscreen*'); do
    case "$(readlink "/proc/$pid/exe")" in
        */grumpyscreen*) kill "$pid" ;;
    esac
done
[ -n "$HELIX" ] && kill $HELIX 2>/dev/null
for pid in $HAPPY; do
    case "$(readlink "/proc/$pid/exe")" in
        */happyscreen*) kill "$pid" ;;
    esac
done
sleep 1

# The sound goes to a browser: open this page on a phone or PC and tap Start audio
IP=$(ip -4 -o addr show 2>/dev/null | awk '$2 != "lo" { split($4, a, "/"); print a[1]; exit }')
[ "${C5_AUDIO_PORT:-8095}" != 0 ] && echo "Sound: open http://${IP:-<printer>}:${C5_AUDIO_PORT:-8095} and tap Start audio"

# Niceness 10, below Klipper, so the game can't starve the printer. Absolute:
# started from a Klipper macro, it would otherwise inherit Klipper's priority.
nice -n $((10 - $(awk '{print $19}' /proc/$$/stat))) ./RSDKv5U "$@" &
GAME=$!

( while kill -0 "$GAME" 2>/dev/null; do
      if printing; then kill "$GAME"; break; fi
      sleep 3
  done ) &
WATCHER=$!

wait "$GAME"
