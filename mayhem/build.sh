#!/usr/bin/env bash
# mayhem/build.sh — build mako's fuzz harnesses (sanitized) and its test suite (normal flags).
# Runs as `mayhem` in /mayhem; re-runnable and offline (all deps are apt packages in the image).
set -euo pipefail
[ -n "${SOURCE_DATE_EPOCH:-}" ] || unset SOURCE_DATE_EPOCH

: "${SANITIZER_FLAGS=-fsanitize=address,undefined -fno-sanitize-recover=all -fno-omit-frame-pointer}"
: "${DEBUG_FLAGS:=-g -gdwarf-3}"
: "${CC:=clang}" ; : "${CXX:=clang++}" ; : "${LIB_FUZZING_ENGINE:=-fsanitize=fuzzer}"
: "${MAYHEM_JOBS:=$(nproc)}"
: "${COVERAGE_FLAGS=}"
: "${SRC:=/mayhem}"
export SANITIZER_FLAGS DEBUG_FLAGS CC CXX LIB_FUZZING_ENGINE MAYHEM_JOBS COVERAGE_FLAGS

cd "$SRC"
PKGS="cairo pango pangocairo glib-2.0 gobject-2.0 wayland-client wayland-cursor libsystemd gdk-pixbuf-2.0"
PKG_CFLAGS=$(pkg-config --cflags $PKGS)
PKG_LIBS="$(pkg-config --libs $PKGS) -lrt -lm"
# The daemon's sources minus main.c (the harnesses and the selftest provide main).
LIB_SRCS="config.c event-loop.c dbus/dbus.c dbus/mako.c dbus/xdg.c mode.c notification.c
  pool-buffer.c render.c wayland.c criteria.c types.c surface.c icon.c string-util.c cairo-pixbuf.c"
DEFS="-std=c11 -D_POSIX_C_SOURCE=200809L -DHAVE_LIBSYSTEMD -DHAVE_ICONS -Wno-unused-parameter"

# Wayland protocol code, generated like protocol/meson.build does.
gen_protocols() {
  local out="$1" pdir
  pdir=$(pkg-config --variable=pkgdatadir wayland-protocols)
  mkdir -p "$out"
  for p in "$pdir/stable/xdg-shell/xdg-shell.xml" "$pdir/staging/cursor-shape/cursor-shape-v1.xml" \
           "$pdir/staging/xdg-activation/xdg-activation-v1.xml" \
           "$pdir/unstable/tablet/tablet-unstable-v2.xml" "$SRC/protocol/wlr-layer-shell-unstable-v1.xml"; do
    b=$(basename "$p" .xml)
    wayland-scanner private-code "$p" "$out/$b-protocol.c"
    wayland-scanner client-header "$p" "$out/$b-client-protocol.h"
  done
}

# build_objs <dir> <cflags...>: compile the daemon sources + protocol code into <dir>/*.o
build_objs() {
  local dir="$1"; shift
  gen_protocols "$dir/proto"
  mkdir -p "$dir/obj"
  local objs=() pids=()
  for s in $LIB_SRCS "$dir"/proto/*-protocol.c; do
    o="$dir/obj/$(echo "$s" | tr '/' '_' | sed 's/\.c$/.o/')"
    objs+=("$o")
    "$CC" $DEFS "$@" -I"$SRC/include" -I"$dir/proto" $PKG_CFLAGS -c "$s" -o "$o" &
    pids+=($!)
    if [ "${#pids[@]}" -ge "$MAYHEM_JOBS" ]; then wait "${pids[0]}"; pids=("${pids[@]:1}"); fi
  done
  for p in "${pids[@]}"; do wait "$p"; done
  rm -f "$dir/libmako.a"
  ar rcs "$dir/libmako.a" "${objs[@]}"
}

# 1) Sanitized build of the daemon sources, the harnesses and their standalone reproducers.
# -fsanitize=fuzzer-no-link: SanitizerCoverage on the daemon code itself (not only the harness).
F="$SRC/mayhem/build-fuzz"
COV_FLAGS="-fsanitize=fuzzer-no-link"
build_objs "$F" $SANITIZER_FLAGS $DEBUG_FLAGS $COV_FLAGS
$CXX $SANITIZER_FLAGS $DEBUG_FLAGS -c "$SRC/mayhem/lsan_off.cc" -o "$F/lsan_off.o"
$CC $SANITIZER_FLAGS $DEBUG_FLAGS -c "$STANDALONE_FUZZ_MAIN" -o "$F/standalone_main.o"
for h in fuzz_config fuzz_dbus; do
  $CC $DEFS -D_GNU_SOURCE $SANITIZER_FLAGS $DEBUG_FLAGS $COV_FLAGS -I"$SRC/include" -I"$F/proto" $PKG_CFLAGS \
    -c "$SRC/mayhem/harnesses/$h.c" -o "$F/$h.o"
  $CXX $SANITIZER_FLAGS $DEBUG_FLAGS $LIB_FUZZING_ENGINE "$F/$h.o" "$F/lsan_off.o" \
    "$F/libmako.a" $PKG_LIBS -o "$SRC/$h"
  $CXX $SANITIZER_FLAGS $DEBUG_FLAGS $COV_FLAGS "$F/standalone_main.o" "$F/$h.o" "$F/lsan_off.o" \
    "$F/libmako.a" $PKG_LIBS -o "$SRC/$h-standalone"
done

# 2) Test suite with normal flags: upstream's own meson build of mako/makoctl (proves the
#    project builds as upstream documents) plus the known-answer selftest over the same sources.
T="$SRC/mayhem/build-test"
if [ ! -f "$T/meson/build.ninja" ]; then
  env -u CFLAGS -u LDFLAGS meson setup "$T/meson" "$SRC" -Dman-pages=disabled -Dwerror=false \
    -Dc_args="$COVERAGE_FLAGS" -Dc_link_args="$COVERAGE_FLAGS"
fi
ninja -C "$T/meson" -j"$MAYHEM_JOBS"
build_objs "$T" -O1 $COVERAGE_FLAGS
$CC $DEFS -D_GNU_SOURCE -O1 $COVERAGE_FLAGS -I"$SRC/include" -I"$T/proto" $PKG_CFLAGS \
  "$SRC/mayhem/tests/selftest.c" "$T/libmako.a" $PKG_LIBS $COVERAGE_FLAGS -o "$T/selftest"
