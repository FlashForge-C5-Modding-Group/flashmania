#!/bin/sh
# SONIC_MANIA: starts mania.sh in the background on the plugin's data folder,
# where Data.rsdk, the game and its saves are. mania.sh stops the screen, runs
# the game and puts the screen back.
HERE=$(cd "$(dirname "$0")/.." && pwd)
GAME=${OC_PLUGIN_DATA:-/usr/data/opencreator/plugins/.data/sonic-mania}
LOG=/tmp/sonic-mania.log

running() {
    for d in /proc/[0-9]*; do
        case "$({ tr '\0' ' ' < "$d/cmdline"; } 2>/dev/null)" in
            ./RSDKv5U*) return 0 ;;
        esac
    done
    return 1
}

if running; then
    echo "Sonic Mania is already running"
    exit 0
fi
if [ ! -x "$GAME/RSDKv5U" ]; then
    echo "The game isn't installed: run oc-plugin update sonic-mania over SSH"
    exit 1
fi
if [ ! -f "$GAME/Data.rsdk" ]; then
    echo "Data.rsdk is missing: copy it from your copy of the game into $GAME (over SFTP or scp)"
    exit 1
fi

MANIA_DIR=$GAME setsid sh "$HERE/mania.sh" > "$LOG" 2>&1 < /dev/null &
sleep 2
if running; then
    echo "Sonic Mania is starting on the touchscreen. SONIC_MANIA_STOP quits it."
    grep '^Sound:' "$LOG"
else
    cat "$LOG"
    exit 1
fi
