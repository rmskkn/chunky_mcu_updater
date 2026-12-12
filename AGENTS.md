# Agent entry point

Read these two files in full before touching anything else in this repo:

1. [`README.md`](README.md) — what this project is, the idea, the status.
2. [`docs/DESIGN.md`](docs/DESIGN.md) — the specification: wire protocol, flash layout,
   security model, failure matrix, decisions and tradeoffs. Section numbers
   referenced elsewhere in the repo (code comments, commit messages) point
   into this file.

Do not start implementation, review, or design work from assumptions about
sector hashing, the manifest format, flash geometry, or the protocol state
machine without checking the relevant docs/DESIGN.md section first — those
invariants are specified there, not rederivable from skimming the code.

## Where the code lives

The implementation is at the repository root ([`SPEC.md`](SPEC.md) is the wire
format in octets that `lib/format2*.c` implements):

- `lib/` — the core, free of platform, host and app code. It is built
  seeing only itself and the generated geometry, and links nothing but
  `memcpy`/`memset`/`memcmp`/`vsnprintf` plus the three `plat_flash_*`
  functions of its own port contract; it does no floating-point math.
  `flash.c/h` (flash model, meta/journal layout),
  `flash_port.h` (the opaque flash port lib/ needs; a port implements it),
  `format2.c/h` (format 2's wire contract: the length-checked views over
  `chunky_format.h`, SPEC.md), `format2_geom.c/h` (device geometry mapped to
  format 2's constants, plus `format2_geometry_id()`), `format2_image.c/h`
  (slot image layout, descriptor/hash verify), `format2_plan.c/h`
  (server-side plan build: ERASE/COPY/WRITE per chunk), `format2_manifest.c/h`
  (the device's unsigned manifest: per-chunk `flash_sector_hash` truncated to
  `SECTOR_HASH_LEN`), `device.c/h` (the update session, fed one message at a
  time, plus the application's confirm; no threads, transport or clock),
  `bootloader.c/h` (the bootloader's apply/verify/trial boot/unroll/revert;
  includes no session or protocol code), `stats.h` (`device_stats_t`, shared
  by both; `clock_us` is the caller's), `protocol.h` (the pure wire
  protocol), `sha256.c/h`, `util.c/h` (CRC-32, `cb_err_t`, log sink).
- `middleware/` — everything between the core and a host program:
  `frame.c/h` and `platform_io.h` (framing over the transport seam),
  `client_session.c/h` and `server_session.c/h` (each side's session over a
  framed link), `flash_file.c/h` (the mmap'd-file flash port: create,
  provision, install the factory image, open by path), `host.c/h` (files,
  randomness, clock, environment).
- `platform/` — the POSIX transport: TCP behind `plat_io_t`.
- `device/` — device catalog, one dir per part: `<part>/device.toml`
  (flash size, erase unit, map of bootloader/identity/meta/slot A/slot B,
  program rules, timing). `tools/gen_device.py` turns it into
  `build/device/geometry.h` (included by `lib/flash.h`, which re-checks it)
  and `build/device/memory.ld`. Picked with `make DEVICE=...`; edit the
  TOML, never the generated files.
- `src/` — the CLIs: `server.c`, `client.c`, `cbflash.c` (the
  `cb-flash` inspection tool), `cli.h` (`cli_fail()`, how a CLI command
  reports an error).

Errors: nothing exits on an error. Fallible calls return `-1` (or a
negative/`DEV_*` code) with the reason in a `cb_err_t` (`lib/util.h`),
`flash_t.err`, or a `why` string; only a CLI's `main()` turns a failure into
an exit status. There is no `die()`; don't add one.
- `tests/` — `case_*.sh` integration cases plus `auth_test.c` (drives the
  session and the bootloader with forged messages; run by `case_auth.sh`);
  `run_all.sh` /
  `run_matrix.sh` drive them.
- `SPEC.md`, `rust/` — format 2 in octets, and its Rust types: `rust/chunky_format` (the types, the golden
  `vectors/`, the generated C reader `c/chunky_format.h` with its stamp, `c/test.c` and the example
  `c/read_plan.c`) and `rust/chunky_format_gen` (writes and checks the header). Never edit
  `chunky_format.h` by hand: change the types, `make regen`, commit header and stamp; `make check-regen` and
  `make rust-test` say when it is stale.
- `scripts/` — `lab.sh` (manual two-process demo), `run_demo.sh`
  (scripted walkthrough).
- `integration_tests/` — `main.c` plus `case_lib_dist.sh`: a standalone
  program and the script that compiles and runs it, proving `make lib`'s
  `build/dist/chunky` bundle (docs/INTEGRATION.md) actually links and runs
  outside this tree, with no `-I` into `lib/` or anywhere else here. A
  sibling of `tests/`, not inside it, so it is not picked up by
  `tests/run_all.sh`'s `case_*.sh` glob; run it directly.

Build/run/test commands: see the `build` skill
(`.claude/skills/build/SKILL.md`).
