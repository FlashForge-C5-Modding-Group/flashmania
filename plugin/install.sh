#!/bin/sh
# Install and update: puts the game (RSDKv5U) in the plugin's data folder, which
# is kept across updates and reinstalls, along with Data.rsdk and the saves.
# From a local checkout with a build (dist/ingenic) that build is used,
# otherwise the release pinned here, checked against its SHA-256.
set -eu
GAME=${OC_PLUGIN_DATA:?}
HERE=${OC_PLUGIN_DIR:-$(cd "$(dirname "$0")/.." && pwd)}
RELEASE_URL=https://github.com/FlashForge-C5-Modding-Group/flashmania/releases/download/v1.1.0/RSDKv5U
RELEASE_SHA256=4b78d0874c1628f88c70fdba09a6c166427ed64cfa47753c4d4fccd90985bfca

sha256_of() { sha256sum "$1" 2>/dev/null | cut -c1-64; }

mkdir -p "$GAME"
if [ -f "$HERE/dist/ingenic/RSDKv5U" ]; then
    cp "$HERE/dist/ingenic/RSDKv5U" "$GAME/RSDKv5U.part"
    echo "Game: the build in dist/ingenic"
elif [ "$(sha256_of "$GAME/RSDKv5U")" = "$RELEASE_SHA256" ]; then
    echo "Game: already up to date"
else
    # the stock curl has no CA certificates, so it can't reach GitHub: Entware's can
    CURL=curl
    [ -x /opt/bin/curl ] && CURL=/opt/bin/curl
    echo "Game: downloading $RELEASE_URL"
    $CURL -fsSL -m 300 -o "$GAME/RSDKv5U.part" "$RELEASE_URL"
    if [ "$(sha256_of "$GAME/RSDKv5U.part")" != "$RELEASE_SHA256" ]; then
        rm -f "$GAME/RSDKv5U.part"
        echo "The download doesn't match its SHA-256"
        exit 1
    fi
fi
if [ -f "$GAME/RSDKv5U.part" ]; then
    chmod 755 "$GAME/RSDKv5U.part"
    mv -f "$GAME/RSDKv5U.part" "$GAME/RSDKv5U"
fi

# A copy of the game already on the printer: Data.rsdk is linked, not copied
# (same file system, 200 MB), and its settings and saves come along once.
if [ ! -f "$GAME/Data.rsdk" ]; then
    found=$(find /usr/data -maxdepth 5 -name Data.rsdk -type f ! -path "$GAME/*" 2>/dev/null | head -n 1)
    if [ -n "$found" ]; then
        old=$(dirname "$found")
        ln "$found" "$GAME/Data.rsdk" 2>/dev/null || cp "$found" "$GAME/Data.rsdk"
        for f in Settings.ini SaveData.bin Achievements.bin; do
            [ -f "$old/$f" ] && [ ! -f "$GAME/$f" ] && cp "$old/$f" "$GAME/$f"
        done
        echo "Data.rsdk: using the copy in $old (its settings and saves were copied)"
    fi
fi
if [ -f "$GAME/Data.rsdk" ]; then
    echo "Ready: run SONIC_MANIA from Fluidd, Mainsail or GrumpyScreen's Macros"
else
    echo "Copy Data.rsdk from your copy of the game into $GAME (over SFTP or scp), then run SONIC_MANIA"
fi
