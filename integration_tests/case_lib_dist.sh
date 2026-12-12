#!/usr/bin/env bash
# docs/INTEGRATION.md's whole premise, proven rather than just described:
# `make lib` packages lib/ as a standalone archive + headers (build/dist/
# chunky), and a foreign project should be able to link against exactly
# that and nothing else in this tree. main.c (this directory) implements
# only the three plat_flash_* functions; this script compiles it with
# -I/-L pointed at build/dist/chunky alone (no -I into lib/ or anywhere
# else in this repo) and runs it -- real flash_program()/meta_store()/
# bootloader_boot()/meta_load() calls through the linked library, not a
# symbol-presence check.
#
# Not picked up by tests/run_all.sh's case_*.sh glob (this directory is a
# sibling of tests/, not inside it): run directly,
# `bash integration_tests/case_lib_dist.sh`.
source "$(dirname "$0")/../tests/common.sh"
need_build
make -C "$POC" lib >/dev/null
test_init lib_dist

DIST="$POC/build/dist/chunky"
[ -f "$DIST/lib/libchunky.a" ] || fail "lib_dist" "make lib did not produce $DIST/lib/libchunky.a"
[ -f "$DIST/include/flash.h" ] || fail "lib_dist" "make lib did not populate $DIST/include"

cc -std=c11 -Wall -Wextra -I "$DIST/include" -o "$RUN/smoke" "$(dirname "$0")/main.c" \
    -L "$DIST/lib" -lchunky \
    || fail "lib_dist" "integration_tests/main.c did not compile against $DIST alone"

out="$("$RUN/smoke" 2>&1)"; rc=$?
assert_contains "$out" "bootloader_boot()=0" "the linked library ran bootloader_boot() and it returned 0"
assert_contains "$out" "active_slot=0" "a fresh device's active_slot is SLOT_A (0)"
[ "$rc" -eq 0 ] || fail "lib_dist" "the standalone program exited $rc:\n$out"

ok "lib_dist"
