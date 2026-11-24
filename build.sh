#!/bin/bash
# Builds Sonic Mania (the RSDKModding decompilation) with the C5 render device.
#   build.sh ingenic   for the printer, static, with Ingenic's toolchain
#   build.sh host      for this machine, to try it with C5_FB_RAW
# Output: dist/<mode>/RSDKv5U. See README.md.
set -e
cd "$(dirname "$0")"
HERE=$PWD
MODE=${1:-ingenic}
WORK=${WORK:-$HOME/c5mania-build}
SRC=$WORK/src/Sonic-Mania-Decompilation
PREFIX=$WORK/$MODE/prefix
BUILD=$WORK/$MODE/build
export INGENIC_TOOLCHAIN=${INGENIC_TOOLCHAIN:-/mnt/h/Klipperstuffs/ingenic-mips-toolchain-r6.0.0/mips-xburst2-linux-toolchain-r6.0.0}
export PATH="$HOME/.local/bin:$INGENIC_TOOLCHAIN/bin:/usr/bin:/bin"

MANIA_COMMIT=9dc699428420d752af9767bdb13f585ee0881bc0
OGG=1.3.5
THEORA=1.1.1

case $MODE in
    ingenic)
        HOST=mips-xburst2-linux-gnu
        export CC=$HOST-gcc CXX=$HOST-g++ AR=$HOST-ar RANLIB=$HOST-ranlib STRIP=$HOST-strip
        OPT="-O2 -march=xburst2 -mtune=xburst2"
        CONFIGURE_HOST=--host=$HOST
        # static glibc keeps dlopen (the engine's game-logic loader) in libdl, linked last.
        # libstdc++ only weakly refers to some pthread functions, and a weak reference
        # doesn't pull them out of libpthread.a: std::thread::detach() then calls
        # address 0. -u makes the link take them (all of libpthread clashes with libc)
        PTHREAD_FORCE=$(printf -- '-Wl,-u,%s ' pthread_detach pthread_join pthread_cancel pthread_once \
            pthread_key_create pthread_key_delete pthread_getspecific pthread_setspecific \
            pthread_mutex_lock pthread_mutex_trylock pthread_mutex_unlock pthread_mutex_timedlock \
            pthread_cond_wait pthread_cond_timedwait pthread_cond_signal pthread_cond_broadcast \
            pthread_cond_destroy pthread_mutex_init pthread_mutex_destroy pthread_mutexattr_init \
            pthread_mutexattr_settype pthread_mutexattr_destroy sched_yield)
        CMAKE_EXTRA=(-DCMAKE_TOOLCHAIN_FILE="$HERE/toolchain-ingenic.cmake"
            "-DCMAKE_CXX_STANDARD_LIBRARIES=-ldl $PTHREAD_FORCE -lpthread")
        LINK_EXTRA=-static
        ;;
    host)
        export CC=gcc CXX=g++ STRIP=strip
        OPT="-O2"
        CONFIGURE_HOST=
        CMAKE_EXTRA=()
        LINK_EXTRA=
        ;;
    *) echo "usage: build.sh ingenic|host"; exit 1 ;;
esac

# --- the decompilation, at a known commit, with its RSDKv5 submodule
if [ ! -d "$SRC/.git" ]; then
    mkdir -p "$(dirname "$SRC")"
    git clone -q https://github.com/RSDKModding/Sonic-Mania-Decompilation.git "$SRC"
fi
git -C "$SRC" fetch -q origin "$MANIA_COMMIT" 2>/dev/null || true
git -C "$SRC" checkout -q --force "$MANIA_COMMIT"
git -C "$SRC" submodule update -q --init --recursive --force
python3 "$HERE/patch_rsdk.py" "$SRC/dependencies/RSDKv5"
python3 "$HERE/patch_mania.py" "$SRC"

# --- libogg and libtheora (the engine plays Theora videos), static, built once
fetch() {  # name url sha256
    mkdir -p "$WORK/dl"
    [ -f "$WORK/dl/$1" ] || curl -fsSL -o "$WORK/dl/$1" "$2"
    echo "$3  $WORK/dl/$1" | sha256sum -c --quiet -
}
fetch libogg.tar.gz https://downloads.xiph.org/releases/ogg/libogg-$OGG.tar.gz \
    0eb4b4b9420a0f51db142ba3f9c64b333f826532dc0f48c6410ae51f4799b664
fetch libtheora.tar.bz2 https://downloads.xiph.org/releases/theora/libtheora-$THEORA.tar.bz2 \
    b6ae1ee2fa3d42ac489287d3ec34c5885730b1296f0801ae577a35193d3affbc
# Not -O3: GCC 12 finds undefined behaviour in libtheora's decode.c there, and may
# build it into wrong decoding
DEPS_OPT="$OPT"
if [ "$(cat "$PREFIX/.opt" 2>/dev/null)" != "$DEPS_OPT" ]; then rm -f "$PREFIX/lib/libtheoradec.a"; fi
if [ ! -f "$PREFIX/lib/libtheoradec.a" ]; then
    rm -rf "$WORK/$MODE/deps" "$PREFIX"
    mkdir -p "$WORK/$MODE/deps"
    tar xzf "$WORK/dl/libogg.tar.gz" -C "$WORK/$MODE/deps"
    tar xjf "$WORK/dl/libtheora.tar.bz2" -C "$WORK/$MODE/deps"
    (cd "$WORK/$MODE/deps/libogg-$OGG" && CFLAGS="$DEPS_OPT" ./configure $CONFIGURE_HOST --prefix="$PREFIX" \
        --disable-shared --enable-static >/dev/null && make -j16 >/dev/null && make install >/dev/null)
    (cd "$WORK/$MODE/deps/libtheora-$THEORA" && CFLAGS="$DEPS_OPT" PKG_CONFIG_LIBDIR="$PREFIX/lib/pkgconfig" ./configure $CONFIGURE_HOST \
        --prefix="$PREFIX" --with-ogg="$PREFIX" --disable-shared --enable-static --disable-examples --disable-encode \
        --disable-oggtest --disable-vorbistest --disable-sdltest --disable-spec --disable-asm >/dev/null \
        && make -j16 >/dev/null && make install >/dev/null)
    echo "$DEPS_OPT" > "$PREFIX/.opt"
fi

# --- the game, built into the engine
export PKG_CONFIG_LIBDIR="$PREFIX/lib/pkgconfig" PKG_CONFIG_PATH= C5_PREFIX="$PREFIX"
cmake -S "$SRC" -B "$BUILD" -DCMAKE_BUILD_TYPE=Release -DPLATFORM=Linux -DRETRO_SUBSYSTEM=C5 \
    -DGAME_STATIC=ON -DRETRO_MOD_LOADER=OFF \
    -DCMAKE_C_FLAGS="$OPT" -DCMAKE_CXX_FLAGS="$OPT" "${CMAKE_EXTRA[@]}" \
    -DCMAKE_EXE_LINKER_FLAGS="-L$PREFIX/lib $LINK_EXTRA" >/dev/null
# the engine's Linux.cmake links ogg and theora by name, without their folder
cmake --build "$BUILD" -j16 2>&1 | grep -E "error|Error|undefined reference" | head -30 || true
BIN=$(find "$BUILD" -maxdepth 3 -type f -name 'RSDKv5U' | head -1)
[ -n "$BIN" ] || { echo "build failed"; exit 1; }
mkdir -p "$HERE/dist/$MODE"
$STRIP -o "$HERE/dist/$MODE/RSDKv5U" "$BIN"
ls -l "$HERE/dist/$MODE/RSDKv5U"
