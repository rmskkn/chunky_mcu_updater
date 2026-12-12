# Integrating chunky into your own bootloader and app

This is for someone building a *different* firmware and server than the ones in this repo, who wants
`lib/`'s update session and bootloader apply/verify/trial-boot machinery without the host demo around it.

`lib/` is two independently callable pieces sharing one flash/meta model (`lib/flash.c`):

- **The device-side update session** (`lib/device.c`): runs in your application, fed one message at a
  time from whatever transport you have. It builds the device's manifest, checks and applies an incoming
  plan live, and stages the result for the bootloader.
- **The bootloader's apply/verify/trial-boot/unroll/revert** (`lib/bootloader.c`): `bootloader_boot()`,
  called once per boot before jumping to the app. It shares nothing with the session but flash and the
  meta bank -- no transport, no protocol messages.

Everything under `middleware/`, `platform/` and `src/` is this repo's own host demo (a TCP transport, an
mmap'd-file flash port, two CLIs). None of it is something you link; it's a reference for the shape of
the pieces you still have to write for your own transport and flash driver.

## 1. Describe your flash geometry

Write `device/<yourpart>/device.toml`: flash base/size, erase unit, program rules (one program per
erase unit? is `0x0000` exempt from that limit?), erase/program timing from your datasheet, and the
region map (bootloader, identity, two meta banks, slot A, slot B) in address order. `device/stm32f103cb/
device.toml` is a complete, commented example; copy it and change the numbers.

`tools/gen_device.py device/<yourpart>/device.toml --out build/device` turns it into `geometry.h` (every
value as a literal `#define`, for `lib/flash.h`, which still re-checks the layout itself with
`_Static_assert`s -- a region overlap or a sector that isn't a whole number of erase units is a build
error, not something that reaches silicon) and `memory.ld` (one GNU ld `MEMORY` region per map entry, for
linking your bootloader or app). If you're building with this repo's own `Makefile`, `make DEVICE=yourpart`
runs the generator for you; otherwise call `tools/gen_device.py` from your own build.

`CB_PRODUCT_ID` defaults to an FNV-1a32 hash of `part.name`; set `product_id` explicitly in the TOML if
you want a stable value independent of the name string. It has to be the same on every device of this
product and on whatever plans an update for it -- it's one of the fields a plan's sealed descriptor is
checked against (SPEC.md 4.3).

## 2. Implement the flash port

`lib/flash_port.h` is the whole contract: three functions, an opaque handle, byte offsets from the start
of flash.

```c
void plat_flash_read(plat_flash_t *p, size_t off, void *buf, size_t len);
void plat_flash_write(plat_flash_t *p, size_t off, const void *buf, size_t len);
void plat_flash_erase(plat_flash_t *p, size_t off, size_t len);
```

Drive your real flash controller from these. `lib/flash.c` already enforces the program rules your TOML
declared (bits only clear, at most one program per erase unit unless `zero_exempt` lets `0x0000` through
again) before it ever calls `plat_flash_write()`, so the port itself can be as plain as the register
writes your datasheet asks for. `middleware/flash_file.c` is the host's port (an mmap'd file) -- same
three functions, nothing else.

## 3. Vendor the format 2 reader

`rust/chunky_format/c/chunky_format.h` is self-contained C99: no allocation, no Rust toolchain needed to
build with it, just the header. Copy that one file (and, only if you want to regenerate it yourself
later, the `rust/` Cargo workspace that produces it) alongside your copy of `lib/`.

## 4. Compile `lib/` into your firmware

`make lib` builds everything in steps 1-3 (for the one `device.toml` the `DEVICE=` build variable
names) and packages it: `build/dist/chunky/lib/libchunky.a`, plus every header a caller needs --
`lib/`'s own, the generated `geometry.h`, and the vendored `chunky_format.h` -- flattened into
`build/dist/chunky/include/`. Linking it from a separate project is one `-I`/`-L`/`-l`:

```sh
make DEVICE=yourpart lib
cc ... -I build/dist/chunky/include your_firmware.c -L build/dist/chunky/lib -lchunky
```

Plain `make lib` compiles with the host `gcc` and host `CFLAGS`. For your MCU, pass your cross
toolchain and flags, and give it its own `BUILD=` directory: object rules don't depend on `CC`, so a
shared `build/` would mix host and target objects.

```sh
make DEVICE=yourpart BUILD=build/arm CC=arm-none-eabi-gcc AR=arm-none-eabi-ar \
     CFLAGS="-Os -std=c11 -mcpu=cortex-m3 -mthumb -ffunction-sections -fdata-sections -Wall -Wextra -Wno-unused-parameter" \
     lib
# -> build/arm/dist/chunky/{lib/libchunky.a,include/}
```

Verified end to end for this doc: a standalone program outside this repo, implementing only the three
`plat_flash_*` functions, built and ran against exactly that `-I`/`-L`/`-lchunky` with no other path into
this tree.

If you'd rather compile the sources into your own build system directly instead of linking the archive,
`make lib`'s own rule in the `Makefile` (the `$(LIBCHUNKY)` target) is the authoritative file list; as of
this writing that's:

```
util.c sha256.c flash.c bootloader.c device.c
format2.c format2_geom.c format2_image.c format2_plan.c format2_manifest.c
```

compiled with your generated `geometry.h` and `chunky_format.h` on the include path (this repo's own
rule: `-iquote lib -iquote build/device -iquote rust/chunky_format/c`). Either way, there's no shared
umbrella header; include `flash.h`, `device.h`, `bootloader.h` and `stats.h` for the pieces you call
directly.

`lib/` links nothing from libc but `memcpy`, `memset`, `memcmp` and `vsnprintf`, plus the three
`plat_flash_*` functions from step 2; a Cortex-M3 build of `libchunky.a` leaves exactly those symbols
undefined. It does no floating-point math, so an FPU-less part pulls in no soft-float helpers:
`device_stats_t` times are integer microseconds from your own `clock_us` (a free-running timer that
wraps at 2^32 is fine). No `malloc`, no `printf` family beyond `vsnprintf` into a caller-owned buffer, no exit on error:
every fallible call returns `-1` with the reason in `f->err.msg` or a `cb_err_t` out-parameter, and it's
your call site that decides what a failure means.

## 5. Provision a fresh device

Before any update session makes sense, a device needs: the identity region holding an `identity_t`
(`ID_MAGIC`, a random 16-byte `device_id`, and `dev_key` -- the HMAC key `meta_store()` seals every meta
bank write under, keep it secret), and the factory firmware sealed into slot A with `meta_t` pointing at
it (`active_slot = SLOT_A`, `plan_state = PLAN_COMMITTED`).

`middleware/flash_file.c`'s `install_image2()`/`device_open_or_create()` is the reference sequence:
`format2_image_build()` seals your factory binary into a full slot image (payload, 0xFF padding, a
`CKY2` descriptor at the end), then one `flash_write_app_sector()` per sector into slot A (pass `-1` for
`active_slot`, there's no update in progress yet to protect one from), then `meta_init()` followed by
setting `active_slot`/`plan_state` and `meta_store()`. Your factory test fixture does the equivalent over
SWD/JTAG or your own provisioning protocol.

`identity_t` also has a `root_key` field, written at provisioning and never read anywhere in the current
format2 path (scheme 2 is unsigned, so there's no signature to check it against) -- a known dead field,
not a mistake to fix on your side; it'll matter again once Ed25519 (scheme 1) has an implementation.

## 6. Wire the bootloader entry point

Once per boot, before jumping to the app:

```c
flash_t f;
flash_init(&f, your_plat_flash_handle);
bootloader_boot(&f, your_log_fn, your_log_ctx, your_stats_or_NULL);
/* meta_t.active_slot now names the slot to jump into (or bootloader_boot()
 * already decided neither slot verifies, and you're in recovery). */
```

This one call applies a staged plan if one is waiting, verifies the slot it's about to run, trial-boots a
staged image with its own attempt budget, and unrolls or reverts one that never pans out (DESIGN.md
sections 7-8) -- there's no separate "check if there's a plan" step your bootloader needs to write.
`log_fn`/`device_stats_t` are both optional (pass `NULL`); with no clock given, every timing field just
reads 0.

## 7. Wire the application's update session

```c
device_session_t s;
device_session_start(&s, &f, your_send_fn, send_ctx, log_fn, log_ctx, stats_or_NULL);
/* -> sends MSG2_HELLO then the device's manifest over your transport */

for (;;) {
    int type = /* next message off your transport, or -1 if it closed */;
    int rc = device_session_feed(&s, type, payload, len);
    if (rc != DEV_PENDING) break;
}
/* DEV_STAGED: a plan was armed -- reboot now so bootloader_boot() trial-boots it.
 * DEV_NO_UPDATE: nothing offered, or the manifest was rejected -- nothing to do.
 * DEV_ERROR: see s.error. */
```

After a reboot lands on a trial boot and your app has done whatever it needs to call that boot healthy
(reached its own ready state, talked to a server, whatever your definition is), call `device_confirm(&f,
log_fn, log_ctx)`. That's the one call that promotes `pending_slot` to `active_slot` and raises the
anti-rollback floor to the confirmed image's `security_counter` -- read back from flash, never trusted
from the (by then long gone) session.

## 8. Pick a transport and framing for the session

`lib/protocol.h` is the message set (`MSG2_HELLO`, `MSG2_MANIFEST`/`_END`, `MSG2_PLAN`/`_END`,
`MSG2_STEP_ACK`/`_NAK`, `MSG2_COMMIT`, `MSG2_ABORT`, `MSG2_NO_UPDATE`) and the fixed-layout structs that
ride on it (`msg2_hello_t` and friends) -- transport-agnostic on purpose. `device_session_feed()` only
needs a message type and its payload bytes; how those bytes got there is entirely yours. This repo's own
`middleware/frame.c` (a byte-stream frame: magic, length, type, sequence, CRC-32) over
`platform/platform_posix.c`'s TCP is one working example, not a requirement.

**Mind device_session_t's footprint before you pick this path on a small MCU.** It buffers the whole
plan body before applying any of it (`format2_plan_walk()` needs one contiguous buffer), so it embeds
`plan_buf[DEVICE_PLAN_BUF_CAP]` and `manifest_buf[DEVICE_MANIFEST_BUF_CAP]` -- on this repo's own
STM32F103CB example (52 KB slots), that's tens of KB, more than the part's own 20 KB of RAM. If your part
can't spare that, skip `device.c`'s session entirely and drive the lower-level calls yourself as bytes
arrive: `format2_plan_begin()` on just the 145-byte header, then `format2_plan_walk()` fed one step's
worth of bytes at a time from your own stream instead of a buffer holding the whole plan, with
`format2_apply_step()` (lib/format2_plan.c) as the per-step callback that actually programs flash --
already checking both SPEC.md 6.2.7 rules (destination reads blank, read it back and verify the hash)
so a streaming caller doesn't have to duplicate that part by hand.

## 9. Build the side that plans updates

Diffing a release against a device and building the plan it should receive happens off-device: nothing in
that path needs a `flash_t` or a flash port. You need `format2_image_build()` (seals a raw binary into a
signed-descriptor slot image) and `format2_plan_build()` (lib/format2_plan.c: diffs a target image against
the device's `ACTIVE` bytes, producing `CKP2` bytes directly, no flash involved) plus `format2_geom.c` for
`format2_geometry_id()`, `sha256.c`, `util.c`, and the same `geometry.h`/`chunky_format.h` as the device
build -- geometry id and product id have to match exactly, so this tooling has to be built against the
*same* `device.toml`-generated header the firmware was. This repo's own `cb-server` +
`middleware/server_session.c` is the reference implementation of this role end to end (receive the
manifest, diff, stream the plan, wait for the device's ack, send `COMMIT`) over TCP; swap the transport
for yours and the planning logic carries over unchanged.

## 10. Sanity-check it before you trust any of it

- `make test-format2`: the format-2 decoder against the vendored golden vectors, under ASan/UBSan.
- `integration_tests/case_lib_dist.sh` (`main.c` alongside it): proof, not just description, that
  `make lib`'s bundle actually links and runs outside this tree -- a standalone program implementing only
  the three `plat_flash_*` functions, compiled with `-I`/`-L` pointed at `build/dist/chunky` alone,
  running real `flash_program()`/`meta_store()`/`bootloader_boot()`/`meta_load()` calls through it. Not
  picked up by `tests/run_all.sh` (it's a sibling of `tests/`, not inside it); run it directly. Point it
  at your own `build/dist/<yourpart>` (or extend it) once you're linking your own geometry.
- `tests/auth_test.c`: a template for your own forged-message tests -- it drives `device_session_feed()`
  and `bootloader_boot()` directly, message by message, forging what a real server never would (a bad
  descriptor seal, step reordering, a rollback attempt, a forged trial state) and checking the device
  refuses each one *before* touching flash.
- `tests/case_*.sh`: templates for full end-to-end sessions (provision, update, trial-boot, confirm,
  resume after an interrupted transfer) over an actual two-process session.
- Run the whole suite at your own geometry once you have a `device.toml`:
  `make DEVICE=yourpart && tests/run_all.sh` (or `ERASE_SIZE=`/`SECTOR_SIZE=` overrides, the way
  `tests/run_matrix.sh` exercises several geometries against the one device file already in this repo).
