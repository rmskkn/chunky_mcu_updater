# Chunky Bootloader — Remote MCU Updater

Sector-delta firmware update for small microcontrollers, with an A/B partition
layout and a bootloader that can unroll an incomplete update. Reference
platform: **STM32F103CB** (128 KB flash, 20 KB RAM, 1 KB flash page, 72 MHz
Cortex-M3). The wire format is [`SPEC.md`](SPEC.md) ("format 2"); this
document is everything built on top of it -- flash layout, the state machine,
the security model, and what each delivery mode costs.

---

## 1. Goals and non-goals

### Goals

* The device reports a manifest of *every* flash chunk it holds, in both
  slots (`chunk, hash`).
* The server computes the difference against the target image and sends only
  the chunks the device does not already have.
* Received chunks are written straight into the inactive slot as they arrive
  (SPEC.md section 8.1, "A/B, applied live"). The bootloader re-verifies the
  result on the next boot and switches slots.
* The bootloader can **unroll** a plan at any point before it boots and
  return to the slot that was running before the update started.
* A new image that boots but does not work is reverted automatically; the
  device then retries the update into the now-inactive slot.
* Interrupted transfers resume without re-sending chunks already correct --
  by re-diffing against reality, not by replaying a journal (SPEC.md 9.1).

### Non-goals

* No in-place single-partition update. The A/B layout is what makes unroll cheap.
* No binary diff inside a chunk, and no chunk compression. A chunk is sent
  whole, raw. SPEC.md is a layer-0 format; a compressed layer would sit
  above it, and none exists in this tree.
* No multi-generation rollback. Exactly one previous image is recoverable.
* No bootloader networking. The bootloader has no transport stack at all.
* No OTA of the bootloader itself in v1.

---

## 2. Memory map (STM32F103CB, 1 KB pages)

Sections 2 to 8 describe the A/B layout, which is what the host PoC
implements.

| Region       | Pages   | Address range             | Size  | Purpose |
|--------------|---------|---------------------------|-------|---------|
| Bootloader   | 0–14    | `0x08000000`–`0x08003BFF` | 15 KB | Apply engine, SHA-256, ECDSA sign/verify, flash driver, root public key |
| Device identity | 15   | `0x08003C00`–`0x08003FFF` | 1 KB  | Device id, device keypair, factory certificate (Section 10.2) |
| Meta bank 0  | 16–19   | `0x08004000`–`0x08004FFF` | 4 KB  | Boot state + plan (ping-pong copy A) |
| Meta bank 1  | 20–23   | `0x08005000`–`0x08005FFF` | 4 KB  | Boot state + plan (ping-pong copy B) |
| Slot A       | 24–75   | `0x08006000`–`0x08012FFF` | 52 KB | Application image |
| Slot B       | 76–127  | `0x08013000`–`0x0801FFFF` | 52 KB | Application image |

The **erase unit** (`ERASE_SIZE`) is what the part can erase: 1 KB on
medium-density F103, 2 KB on high-density parts. The **sector** (`SECTOR_SIZE`)
is the delta unit: what the manifest hashes, the planner diffs, and the wire
carries (format 2 calls it a **chunk**, SPEC.md section 2; this document kept
its own name where the two are the same thing). Both are build-time constants,
powers of two, and a sector is a whole number of erase units. A smaller one
would need read-modify-write of its neighbours in the same unit. They default
to equal; a larger sector shrinks the manifest and plan at the cost of a
coarser diff. `SECTOR_SIZE` is capped at 32 KB (`lib/flash.h`'s
`_Static_assert`), and a geometry mismatch is rejected at `HELLO`.

The layout is derived from the two sizes, in erase units, and only the
application is rounded up to a sector boundary:

```
BL_UNITS       = ceil(15 KB / ERASE_SIZE)
ID_UNIT        = BL_UNITS
META_HDR_UNITS = ceil(4 KB / ERASE_SIZE)     meta_t area
META_UNITS     = META_HDR_UNITS + 1          + the journal's own unit
META0_UNIT     = ID_UNIT + 1,  META1_UNIT = META0_UNIT + META_UNITS
APP_BASE       = round_up((META1_UNIT + META_UNITS) * ERASE_SIZE, SECTOR_SIZE)
```

The PoC's device catalog (`device/<part>/device.toml`) declares this
layout per part; `tools/gen_device.py` generates the header compiled in
at build time and a linker `MEMORY` block from it, and splits the space after the
meta banks 50/50 into slot A and slot B, each rounded down to a sector. Its
meta banks carry the journal in a page of their own, so at 1 KB / 1 KB the
slots are 51 KB each (pages 26-76 and 77-127) rather than the 52 KB of the
table above. The PoC updates whichever slot is currently inactive and
trial-boots the result (Sections 7-8); a fresh device starts with slot A
active and slot B blank, which is what the PoC's first-ever update to a
device looks like, below.
Sector indices are **slot-relative** and always travel with a slot id.

The bootloader is never erased by the update path. It is the only code that can
modify the meta banks or the inactive slot during apply.

Pages 0–15 are covered by the flash option-byte write protection (`WRP`), set at
provisioning, so neither the application nor a staged image can rewrite the
bootloader, the root public key, or the device identity.

### Meta bank layout (4 pages)

| Page | Contents |
|------|----------|
| 0    | `MetaHeader`: magic, generation, `mac`, `active_slot`, `pending_slot`, `plan_state`, `target_version`, `image_len` |
| 1    | Reserved for a stored plan table, for a delivery mode that needs one (SPEC.md 8.2). A/B applies live (SPEC.md 8.1), so this page is unused in that mode |
| 2    | Progress journal: one 16-bit word per chunk, advanced by clearing bits (no erase). A/B keeps only its single-bit "plan armed" flag live; the rest of the unit is unused in that mode |
| 3    | Boot attempt log: 16-bit tokens cleared one per trial boot, plus the last 8 boot outcomes |

Every chunk the server sends is applied and hash-checked as it arrives
(Section 6), so the bootloader has nothing left to apply, only to verify:
the plan's own hashes and signed descriptor travel on the wire (SPEC.md
sections 4-7) and never need to be re-stored in the meta bank.

Two banks ping-pong. The valid bank is the one whose `mac` verifies and that has
the higher `generation`. A torn write therefore never loses the previous
consistent state. The `mac` is an HMAC under `dev_key` (the identity page's)
over the whole header with the field zeroed. It replaced a CRC-32, which catches
a torn write but is linear and unkeyed: anyone able to write the bank directly
could set `plan_state` and the plan's hashes and recompute it. The MAC closes
that case (a write that bypasses the code). It does not close a compromised
application, which holds `dev_key` too (Section 10); keeping the
security-relevant fields under a key only the bootloader holds is accepted
risk.

The reference part, STM32F103CB, programs flash in 16-bit half-words and
erases per page. Two rules bound what a field written incrementally (journal
state, attempt tokens) can encode on it, both from PM0075: bits only ever go
from 1 to 0, and a half-word may be programmed only once after an erase,
unless the value is `0x0000`, which the part always accepts. The second rule
is the tighter one -- clearing bits in two steps obeys the first and still
raises `PGERR` -- so an unerased half-word has three states, not four:

```
0xFFFF  empty
0xFF00  sector written and hash-verified
0x0000  step complete (for COPY: source read and destination verified)
```

Neither rule is universal; they are F103CB as the worked example, not a law
of flash in general. `CB_FLASH_PROGRAM_ONCE` and `CB_FLASH_ZERO_EXEMPT`
(`lib/flash.h`) make both a build-time choice, and `flash_program()` enforces
whichever pair a port sets. Parts with ECC (G0, H7) allow one program per
word with no zero exception (`CB_FLASH_ZERO_EXEMPT=0`), so a port there
spends one journal word per state rather than one word per sector; a part
allowing several programs per word before erase turns the limit off
(`CB_FLASH_PROGRAM_ONCE=0`) and loses nothing by it.

---

## 3. Roles

| Component | Runs in | Responsibility |
|-----------|---------|----------------|
| **Server** | Cloud/LAN host | Holds every released image, its per-slot sector manifest, and a content-addressed blob store. Diffs a device manifest against a target and emits a step list. |
| **Update client** | Application firmware | Owns the transport. Computes the device manifest, receives steps, writes blob sectors into the inactive slot, fills the meta bank, reboots. |
| **Bootloader** | Pages 0–15 | Executes COPY steps, verifies the whole image, flips slots, runs trial boots, reverts, unrolls. No network. |

The host PoC in this repository implements exactly this split: `lib/device.c`
and `middleware/client_session.c` are the update client, `middleware/server_session.c`
is the server, and `lib/bootloader.c` is the bootloader. [`SPEC.md`](SPEC.md)
is the wire format all three speak.

The transport lives in the application because that is where the UART/CAN/
Ethernet/modem driver already is. Keeping it out of the bootloader is the single
biggest reliability decision in this design: the bootloader's job is small,
offline, and provable, and a bad application can never brick the device because
the recovery path does not depend on application code.

If the application is too damaged to connect, the bootloader falls back to the
previous slot (Section 7). If both slots are unusable, the bootloader stops in a
minimal recovery loop that only blinks a fault code and accepts a serial
`XMODEM`-style full-image load — no delta logic, no manifest.

---

## 4. The manifest

The device hashes **both** slots and reports all of it, as requested. The
wire layout is SPEC.md's: a 13-byte header (magic, format, backend, scheme,
geometry id, chunk count) followed by `2 × chunks` entries, active slot's
chunks first, then the inactive slot's, each either a tag plus an 8-byte
chunk hash, or a 1-byte `BLANK`/`UNREADABLE` tag with no hash at all (SPEC.md
section 7). `lib/format2_manifest.c` builds it; `lib/format2.c`'s
`format2_manifest_begin`/`_walk` decode it.

**Order is implicit.** No index: chunk `i` of a slot is the `i`-th entry for
that slot, so a manifest that repeats or omits a chunk cannot be expressed.

**The hash is a truncated SHA-256.** The first 8 bytes of SHA-256
(`format2_chunk_hash()`, SPEC.md section 2), fixed for every device. It
answers one question -- "does this chunk already hold the bytes the target
needs" -- and is not a trust boundary: a collision (about 2^32 work for an
attacker who controls both images, SPEC.md 6.3) makes the planner skip or
`COPY` a wrong chunk, which the per-chunk check in Section 6 below catches
at write time, not a reason flash ends up wrong.

**The manifest carries no nonce and no signature.** SPEC.md 7.2: "a wrong
one only wastes a transfer, because every COPY and WRITE is checked on the
device." There is nothing here for a device to sign and nothing for a
server to verify before planning.

An erased chunk gets the explicit `BLANK` tag (SPEC.md 7.2), with no hash
bytes at all -- a chunk either reads blank or it has a hash, never both.

The manifest is cheap enough to send in full on every session (SPEC.md
7.2): `tests/case_noop_rerun.sh` sends one on a request that changes
nothing and still costs roughly a manifest's worth of `tx`, not a
near-empty handshake.

---

## 5. Diff and plan generation (server)

The server keeps, for each released version and each slot, a precomputed
manifest and the content behind every chunk hash. SPEC.md section 7.3 gives
the same three rules below as its own planner guidance for A/B ("informative",
not binding on every implementation); `lib/format2_plan.c`'s
`format2_plan_build()` is this repository's planner.

**Baseline for the diff.** The comparison is per destination chunk, against
what the device reports *in the destination slot* -- not against the running
image. The destination slot is the inactive one, so it holds whatever image
was there before (typically version `N-2`, or a partially staged `V` from an
interrupted attempt). Comparing against the destination is the only correct
baseline, because the destination is what has to end up byte-identical to `V`.

**Transfer rule.** The server sends a chunk's data only when the
device-reported hash at the destination differs from the hash the update
requires. Equal hash, no bytes on the wire. That is rule 1 below, and it is
the whole saving.

For target version `V` into destination slot `D`, for each destination chunk
`i` with required hash `H`:

1. If the device already reports `H` at `(D, i)` → **no step**. The chunk is
   already correct, which is what makes a resumed or partially-applied update
   nearly free. A chunk the target itself leaves blank is also skipped this
   way with no hash lookup at all (SPEC.md 7.3): shrinking a release costs
   nothing extra, it is just more chunks landing in this case.
2. Else if the device reports `H` anywhere -- any slot, any index → emit
   **`COPY(dst=i, src)`**. Zero bytes on the wire; the receiver copies within
   its own flash (SPEC.md section 5.2, 6.2).
3. Else → emit **`WRITE(dst=i, data, hash=H)`**.

Rules 2 and 3 split the *differing* chunks by where the correct bytes can be
found. Rule 2 is a content-addressed local lookup, not a positional one: the
chunk differs at the destination, but the exact bytes already sit somewhere
else in the device's flash, so the server names that location instead of
spending a chunk's worth of airtime. It also catches chunks that moved
between versions. Removing rule 2 would not reduce traffic -- those chunks
would simply become `WRITE` and be sent over the wire.

**This host PoC's server does not realize rules 1 or 2.**
`middleware/server_session.c` has no live `flash_t` for a remote device --
only the manifest it reported -- so it diffs the target against an
all-blank scratch buffer standing in for the device's active slot instead.
Every non-blank chunk of the target comes back a plain `WRITE`; `COPY`
never fires. This is safe (SPEC.md allows planning against a conservative
baseline; it never manufactures a bogus `COPY`). Closing it needs the
server to either use the device's manifest for planning or hold its own
record of each device's flash. Until then the worked example below is what
the *rules* make possible, not what a session against this server measures
-- see Section 17 for what it actually measures.

So the wire cost of a plan, when rules 1 and 2 are both realized, is exactly:

```
bytes = CHUNK_LEN * |{ i : target_hash(V, D, i) != device_hash(D, i)
                        and target_hash(V, D, i) not present anywhere on device }|
```

Worked example, `0x1A` → `0x1B`, 52 KB image, 10 chunks of code changed, 3 of
them pure read-only data that also exists in the active slot:

| | Chunks | Wire bytes |
|---|---|---|
| Full image | 52 | 53 248 |
| Rule 1 skip (already equal at destination) | 42 | 0 |
| Rule 2 copy (differ, found locally) | 3 | 0 |
| Rule 3 write | 7 | 7 168 |
| **Total sent** | | **7 168** (13 %) |

A retry after an interrupted attempt is cheaper still: the chunks already
staged now satisfy rule 1, so only the gap is re-sent.

The plan is bound to the target's sealed descriptor (SPEC.md section 4): a
fixed `image_len` (the device geometry's, not the release's -- see below),
`image_sha256` over the whole image, and the scheme 1 (Ed25519) or scheme 2
(unsigned) seal over that body. There is no separately-hashed "plan table"
to bind: each step carries its own chunk hash, checked independently
(Section 6 below; SPEC.md section 6.2).

**Image size is fixed by geometry, not variable per release.** `image_len`
is the device geometry's own constant (`FORMAT2_IMAGE_LEN`, slot size minus
the 128-byte descriptor), checked against every descriptor regardless of
how big the actual firmware is (SPEC.md 4.1, 4.3 stage 1). A smaller binary
is not a smaller image; it is the same fixed-size image with `0xFF` padding
filling the rest, and rule 1 above skips every blank padding chunk with no
hash lookup at all (SPEC.md 7.3), so a smaller release costs only the
chunks that actually hold something (`tests/case_variable_len.sh`).

The commit-marker property comes from the finish check (SPEC.md 6.3): the
slot is not considered staged until it re-verifies as a *whole* -- the image
hash under the seal, and the descriptor byte for byte the one the plan header
announced -- so a transfer that stops partway always fails that check.
Unmistakably unstaged, never plausibly bootable and wrong. The descriptor
itself lives in the slot's *last* sector (`lib/bootloader.c`'s
`erase_format2_descriptor()`).

Section 17 quantifies what this saves and where the break-even against
sending a whole image lies.

---

## 6. Protocol

The protocol is defined once, as messages. How those messages reach the device
is a **link adapter** (Section 16), and the message layer does not care which
one is in use.

The default adapter is a thin framing layer over a byte stream (UART, RS-485,
TCP, MQTT payloads), unchanged by format 2:

```
| 0xA5 0x5A | len:u16 | type:u8 | seq:u8 | payload | crc32:u32 |
```

Payload is capped at `FRAME_MAX_PAYLOAD` (288 B, `lib/protocol.h`), so a chunk
arrives in a small number of fragments at most. The message set below is
format 2's (`lib/protocol.h`'s `MSG2_*`): no challenge nonce, no per-step
acknowledgement, no separate reject message for a bad manifest.

| Direction | Message | Payload |
|-----------|---------|---------|
| → server | `HELLO` | device id, geometry id, product id, active slot, last result, running version, running image hash |
| → server | `MANIFEST` / `MANIFEST_END` | the manifest body (Section 4), fragmented |
| → device | `PLAN` / `PLAN_END` | the plan -- a 145-byte header (the sealed target descriptor plus step count) then its body, fragmented |
| → device | `NO_UPDATE` | sent instead of a plan when the device's reported image hash already matches the target |
| → server | `STEP_ACK` / `STEP_NAK` | one reply, sent once after the *whole* plan has been applied (or refused), not per step: a `format2_err_t` code on NAK |
| → device | `COMMIT` | arm the plan (clears one journal bit); the device reboots into it on its own, there is no explicit reboot message |
| → device | `ABORT` | test-only: end the session without arming; the bootloader finds the plan staged and unarmed next boot and unrolls it |
| → server | `STATUS` | plan state, booted version, trial result (`lib/protocol.h`'s `msg2_status_t`; not sent by the current session, reserved) |

**No per-step wire exchange.** A step is never acknowledged individually and
the device never NAKs mid-plan. The device takes the plan as a byte stream
(SPEC.md 5.3): it checks the 145-byte header as soon as it is in, then checks
and applies each step as soon as the step's last byte arrives
(`format2_step_check()`, then `format2_apply_step()`), so it holds one step in
RAM, never the whole plan. A refusal stops the applying but is held until
`PLAN_END`; only the *result* -- every step applied and the finished image
re-verified, or the exact refusal -- goes back as one `STEP_ACK`/`STEP_NAK`.
The checks happen in the order SPEC.md section 6 specifies.

**Authenticating a plan before the first byte is written.** `format2_plan_begin_stream()`
(SPEC.md 4.3, 6.1) checks the header before any flash write, in three stages:
refusals that need no key (magic, format, geometry id, step count and body
length bounds, the raw descriptor body's own fields), then the seal over the
exact 64 sealed body bytes, then -- only once the seal has passed -- product
id, geometry id again from the now-sealed copy, and the security counter
against the device's own anti-rollback floor. A caller never gets a product
id or security counter it has not paid a seal check for. `format2_step_check()`
then checks each step in turn (SPEC.md 6.2): op known and in range, position
strictly increasing, a WRITE's data against its own carried hash, a COPY's
source (read from the active slot) against its own carried hash. There is no
separately-hashed table to fold a whole plan's worth of entries into first --
each step is self-certifying.

A plan whose header does not check out is refused before any flash write.
The whole-image check -- `image_sha256` under the seal, and the descriptor
byte for byte what the header announced -- runs at finish (SPEC.md 6.3),
after every step has already landed live in the pending slot (Section 7).
The bootloader's own check on the next boot (Section 7) is the same check
run again from scratch.

[`SPEC.md`](SPEC.md) section 6 has the receiver's checks for this exchange,
in the order they run.

**Resume.** There is no stored journal or bitmap to resend. On reconnect
the device sends a fresh manifest of both slots as they actually are --
including whatever an interrupted attempt left in the inactive slot -- and
the server re-diffs against that (SPEC.md section 9.1). A chunk already
correct satisfies rule 1 and is not re-sent; nothing already in flash is
sent twice, and because every chunk carries its own hash the device never
has to trust that a resumed stream is consistent with an earlier one
(`tests/case_resume_two_slots.sh`).

Section 16 defines the link adapters — byte stream, Modbus, CAN with ISO-TP,
and UDS — and what each one has to provide.

---

## 7. State machine

`plan_state` in the meta header. The actual enum (`lib/flash.h`) is
`PLAN_NONE`, `PLAN_STAGING`, `PLAN_APPLYING`, `PLAN_TRIAL`, `PLAN_COMMITTED`,
`PLAN_BAD` -- `PLAN_APPLYING` and `PLAN_BAD` are transient within one boot
call and never themselves persisted; there is no separate `READY` state,
because under format 2 nothing is deferred for the bootloader to run (Section
6: every step already landed live, during the session):

```
NONE ──plan staged, live──> STAGING ──unarmed (no COMMIT)──> UNROLL ──> NONE (boot active)
                               │
                            armed (COMMIT); next boot re-verifies
                               ├─ verify fails ──────────> UNROLL ──> NONE (boot active)
                               └─ verify passes ──────────> TRIAL (1st attempt already spent)
TRIAL ── confirm() ──> COMMITTED
TRIAL ── re-verify fails (forged meta) ──> UNROLL ──> NONE (boot active)
TRIAL ── attempts exhausted, no confirm ──> REVERT ──> NONE (boot active, active_slot unchanged)
```

### Boot sequence

1. Select the valid meta bank (`mac` under `dev_key` + highest generation). If
   neither is valid, assume `active_slot = A`, `plan_state = NONE`.
2. **`plan_state == STAGING`, unarmed** (no `COMMIT` reached the device --
   a dropped link, or the `ABORT` test hook) → **unroll** immediately,
   before any check: the pending slot has real bytes in it from the session
   that wrote them live, but with no commit there is nothing to verify
   against, so it is abandoned exactly as if it had never shipped.
   **`plan_state == STAGING`, armed** → there is nothing left to *apply*:
   format 2 already wrote and hash-checked every chunk live during the
   session (Section 6), so this step is a re-verify of what is already
   there, not a replay of a journal.
3. Verify the full pending image (`format2_image_verify_flash()`, SPEC.md
   4.3): the image hash under the seal, the seal itself (scheme 1 Ed25519 or
   scheme 2 unsigned), and the sealed security counter at or above the
   device's own stored floor. format 2 has no `revoked` field and no
   separate downgrade flag to check here -- the floor check is the whole of
   anti-rollback. Failure → **unroll**. (Cited directly in `lib/bootloader.c`
   as "DESIGN.md 7.3": this is the one real gate the STAGING→TRIAL
   transition makes, now that there is no apply loop left to gate.)
4. Set `pending_slot` to trial: write the attempt log with `MAX_TRIES = 3`
   tokens, set `plan_state = TRIAL`.
5. **`plan_state == TRIAL`** → repeat step 3's verify, unless this same boot
   call just ran it (the STAGING→TRIAL transition and the first trial
   attempt happen together, in one `bootloader_boot()` call, exactly like a
   real bootloader's apply-then-jump). A `TRIAL` meta may be forged straight
   into that state, so the bootloader never jumps to a slot it has not
   verified on this boot. Failure → **unroll**. Then clear one attempt
   token. If none remain → **revert** (Section 8). Otherwise boot the
   pending slot on trial.
6. **`plan_state` otherwise** (`NONE` or `COMMITTED`) → re-verify
   `active_slot` the same way, every boot, not only at commit. Match → boot.
   Mismatch → the slot has rotted; **fall back** to the other slot if *its*
   descriptor verifies, otherwise enter the recovery loop.

### Application duties on a trial boot

The new image must reach a working state — transport up, peripherals probed,
server reachable — and then call `device_confirm()`, which sets
`active_slot = pending_slot`, `plan_state = COMMITTED`, clears the attempt
log, and raises the persisted anti-rollback floor to the confirmed image's
security counter if it is higher (read back from flash, never trusted from
the now-gone session -- SPEC.md 12.4: the floor only ever rises). A hang, a
crash, or a hard fault instead produces a watchdog or fault reset, which
costs one attempt token. Three bad attempts revert.

The old slot is left untouched and becomes the inactive slot — and therefore the
destination of the *next* update.

---

## 8. Unroll and revert

Two distinct operations. Both are cheap because of one invariant:

> **Apply invariant.** From the first byte the session writes until
> `device_confirm()`, nothing outside the pending slot, the meta banks, and
> the journal is ever written. The active slot is read-only for the entire
> update.

**Unroll** — abandon a plan that has not booted yet (never armed, or the
pending slot's own re-verify fails):

1. Erase the pending slot's trailing descriptor (its *last* sector --
   `lib/bootloader.c`'s `erase_format2_descriptor()`). The descriptor
   disappears, so the slot fails the cheap magic check and is unambiguously
   invalid.
2. Write a new meta generation: `plan_state = NONE`, `pending_slot = NONE`,
   attempt log cleared, `active_slot` unchanged, and a `last_result` code the
   server will read in `HELLO`.
3. Boot `active_slot`.

No inverse journal is needed; because of the invariant there is nothing to
inverse. Unroll is O(1) — one erase and one meta write — and it is itself
idempotent, so a power cut during unroll just means unroll runs again.

**Revert** — a committed-but-broken image, after `MAX_TRIES` failed trial boots:

1. Erase the pending slot's trailing descriptor, the same mechanism unroll
   uses (format 2's descriptor has no `revoked` field, SPEC.md section 4.1).
   Only the inactive slot's descriptor is ever erased this way: a meta
   whose `pending_slot` names the active slot is a forged plan and is
   dropped without erasing anything.
2. Write a new meta generation: `active_slot` unchanged (it was never moved),
   `plan_state = NONE`, `last_result = RES_TRIAL_FAILED`.
3. Boot the active slot, which is the image that was running before the update.
4. The application reports `RES_TRIAL_FAILED` in `HELLO`. The server can mark
   that version bad for this device class and plan a different target into
   the slot, which is now simply the inactive slot again.

---

## 9. Failure matrix

| Failure point | Result |
|---|---|
| Power loss mid-download | Whatever landed live stays, hash-checked as it went (Section 6); the next session re-manifests both slots and the server re-diffs -- there is no journal to survive or resume from (SPEC.md 9.1) |
| Power loss mid flash program | That chunk ends up neither blank nor matching anything; the next manifest reports it `UNREADABLE` or with a wrong hash, and the next plan erases and rewrites it |
| Power loss right after `COMMIT`, before reboot | `plan_state` is still `STAGING`, armed; the next boot's verify (Section 7 step 3) runs exactly as if the reboot had happened on schedule |
| Power loss during meta write | The other bank with the lower generation is still consistent |
| A `WRITE`'s data (or a `COPY`'s source) doesn't match its own carried hash | `format2_step_check()` stops the plan there and the session NAKs it at `PLAN_END`; whatever earlier steps in the *same* plan already landed stays in the pending slot -- same situation as any interrupted transfer, picked up by the next session's re-diff |
| Server sends a wrong target | The finished image's own `image_sha256` (under the seal) won't match → unroll |
| A plan whose seal doesn't check out, or whose geometry/product id/security floor is wrong | Refused at `format2_plan_begin_stream()`, before any flash write |
| The finished image's descriptor isn't byte for byte what the plan header announced (SPEC.md 6.3, `WrongImage`) | `STEP_NAK`; never marked staged |
| Meta bank written without `dev_key` | Its `mac` fails; the previous generation is used |
| A `TRIAL` or `STAGING` meta forged to name the *active* slot as pending | Dropped without touching either slot's descriptor (`lib/bootloader.c` checks this explicitly before unroll/revert) |
| TLS handshake fails or the pin does not match | No session; link fault reported, retry with backoff (target design -- the current transport is a plain socket, Section 10.3) |
| The device's manifest is stale, wrong, or outright fabricated | No consequence to safety: it is an untrusted planning hint (SPEC.md 7.2), not a check. A wrong manifest can only make the server plan a worse transfer (an unnecessary `WRITE`, a missed `COPY`); every byte is still hash-checked as it lands (Section 6) |
| Device identity page blank | `identity_get()` fails; the session cannot compute the meta bank's `mac` and refuses |
| New image hard-faults immediately | Fault handler resets; attempt tokens run out; revert |
| New image hangs | Watchdog resets; attempt tokens run out; revert |
| New image works but cannot reach the server | No `device_confirm()` → revert. Deliberate: unreachable is indistinguishable from broken |
| Both slots invalid | Bootloader recovery loop, serial full-image load |
| Flash wears out on a chunk | Program/erase verify fails → `NAK2_FLASH_FAIL` → unroll, reported to the server |

---

## 10. Security

The truncated SHA-256 (see below) is used **only** for per-chunk
equality and transport integrity. It is not a trust boundary: a collision
would let an attacker who already controls the server substitute a chunk,
and a wider digest does not change that — what gates the result is
the whole-image hash under the seal (Section 10.1).

**Authenticity, as actually built today, is an open gap, not a feature.**
This document originally specified one signature per image, checked by the
bootloader before the slot is ever made bootable. format 2 offers exactly
that as scheme 1 (Ed25519, SPEC.md 4.2) -- but there is no Ed25519
implementation anywhere in this tree (`lib/format2.c` recognises a
scheme-1 descriptor and refuses it outright, `FORMAT2_ESCHEME_UNSUPPORTED`,
rather than treating it as checked). The scheme that is actually wired up,
scheme 2, is unsigned: its "seal" is `SHA-256(message)` with no key at all
(SPEC.md 4.2). So on the one scheme this tree can verify, there is currently
no cryptographic authenticity gate between "a plan arrived" and "the device
applied it" -- anyone who can reach the device (the real server, or
something impersonating it) can get it to apply a plan, provided the plan's own hashes are internally consistent. What format 2
*does* still gate is integrity and liveness: a tampered chunk, or an image
whose hash does not match what its own descriptor claims, is caught and
unrolled (Section 7) -- it just is not caught because of *who* produced it.
Closing this gap is implementing scheme 1. Everything below this point that
assumed a signature describes the target this gap leaves open, not current
behavior; each place it matters is called out as it comes up.

* The public key, when scheme 1 is implemented, lives in the bootloader
  region, which the update path cannot write.
* format 2 picked Ed25519 over the ECDSA P-256 this document originally
  specified, which incidentally removes a problem below: Ed25519 signing is
  deterministic by construction (RFC 8032), so the "no hardware RNG" issue
  that motivated RFC 6979 deterministic-`k` ECDSA does not arise in the
  first place.
* The anti-rollback mechanism that *is* live today does not depend on
  signing at all: `security_floor` (`meta_t`, raised only by
  `device_confirm()`, SPEC.md 12.4) refuses a sealed descriptor whose
  security counter is below it, in `format2_plan_begin_stream()`'s stage-3 checks
  (Section 6) and again at every boot and trial boot (Section 7) -- so a
  forged meta cannot stage or trial-boot an image below the floor, the same
  property this document's original monotonic-`version` check was for,
  just gated on a counter the device itself only ever raises, not on trusting
  whatever version number a plan claims.

### 10.1 Image descriptor and hash domain

A whole-image hash cannot be stored naively inside the image it covers, so the
domain is defined with a hole -- the same problem this document's original
design solved, but format 2 solves it with a different layout.

**The descriptor sits at the end of the slot, not the start.** format 2 has
no fixed vector-table-then-descriptor offset; the last 128 bytes of every
slot are the descriptor, a 64-byte **body** and a 64-byte **seal** (SPEC.md
section 4):

| Offset | Size | Field | Rule |
|---|---|---|---|
| 0 | 4 | magic | `CKY2` |
| 4 | 1 | format | `2` |
| 5 | 1 | scheme | `1` Ed25519, `2` unsigned (Section 10) |
| 6 | 2 | reserved | zero |
| 8 | 4 | product id | equal to the device's |
| 12 | 4 | version | informational: the server compares it, the device reports it |
| 16 | 4 | security counter | at or above the device's floor |
| 20 | 4 | image length | equal to `image_len` of the device's geometry (fixed, Section 5) |
| 24 | 4 | geometry id | equal to the device's |
| 28 | 32 | image SHA-256 | over the whole image, descriptor excluded |
| 60 | 4 | reserved | zero |

The seal (bytes 64-127) is over the 26-byte ASCII domain `"chunky image
descriptor v2"` followed by the 64 body bytes exactly as received (SPEC.md
4.2) -- domain separation, so a seal made for one message type can never be
replayed as another. Scheme 1's seal is the real Ed25519 signature; scheme
2's is `SHA-256(domain || body)` followed by 32 zero bytes, which is why
Section 10 above calls scheme 2 unsigned rather than weakly signed: there is
no key anywhere in that computation.

**`image_len` is fixed per build, not computed per release** (unlike this
document's original design): `FORMAT2_IMAGE_LEN` is the device geometry's
own constant (`SLOT_SIZE - 128`), and every descriptor must equal it exactly
(SPEC.md 4.1, 4.3 stage 1). A smaller firmware is `0xFF` padding to that same
fixed length, not a shorter hash domain.

**`image_sha256` domain:** the whole slot before the descriptor,
`[0, image_len)`, `0xFF` padding included -- nothing in the slot is unsealed.
Unlike this document's original design there is no separate per-chunk table
hash folded into the descriptor: each chunk carries its own hash on the wire
(Section 5), checked independently as it lands (Section 6), and
`image_sha256` alone is what the finish check and every boot compare against.

**A receiver checks a descriptor in three stages, always in this order**
(SPEC.md 4.3), and the fields that decide whether an image is acceptable are
read only after the seal has passed:

1. Refusals that need no key, on the raw body bytes as received: magic,
   format, scheme, both reserved fields zero, image length. These can only
   refuse -- passing them is never a reason to accept a descriptor or skip
   the seal, so junk never costs a signature verification.
2. The seal, over the exact 64 body bytes as received.
3. Decode and decide, from those same bytes: product id, geometry id again
   from the now-sealed copy, and the security counter against the device's
   own floor.

| When | Check | Cost (scheme 2, as built; scheme 1 would add a seal verify) |
|---|---|---|
| Update session, on `PLAN` (`format2_plan_begin_stream`) | stages 1-3 above, over the plan header's copy of the descriptor; before any flash write | stage 1 + a SHA-256 of 64 bytes |
| Update session, per step (`format2_step_check`) | each `WRITE`'s data, each `COPY`'s source, against its own carried chunk hash | one 8-byte-truncated SHA-256 per step |
| Update session, at finish | the written image's `image_sha256`; its descriptor byte for byte the one the plan header announced | one hash of the whole image (≈18 ms at 72 MHz for a 52 KB slot) |
| Bootloader, before trial (Section 7 step 3) | stages 1-3 again, over the pending slot's own flashed descriptor, plus the full `image_sha256` | ≈18 ms |
| Bootloader, on every normal boot | the same whole check, again, not a cheaper shortcut (Section 7 step 6) | ≈18 ms |

Re-checking the whole image on every boot, not only at commit, is unchanged
from this document's original reasoning: it is cheap enough to pay every
time, and it turns flash bit rot in a long-deployed image into a clean
fallback instead of an undefined crash.

**It does not replace the per-chunk hashes.** The whole-image hash is a
pass/fail gate; it cannot say *which* chunk differs, so there is no delta
without the manifest and the plan's own per-chunk hashes. The two answer
different questions: the chunk hash answers "what must I transfer",
`image_sha256` answers "is the result exactly the released image." Both are
still needed.

**Per-chunk hashes reuse SHA-256, but are no longer a build-time width
choice.** Each is the first 8 bytes of SHA-256 (`format2_chunk_hash()`,
SPEC.md section 2), fixed for every device -- not the 8-to-32-byte
`SECTOR_HASH_LEN` range this document originally specified, which is still
used elsewhere in this tree's own `meta_t`/`flash_sector_hash()` but no
longer drives anything format 2 checks on the wire.

### 10.2 Manifest authentication

**There is none, by design, and it is not a gap the way scheme 1 (Section
10) is.** This document originally specified that every manifest be signed
by the device and verified by the server before planning. SPEC.md section
7.2 deliberately drops that: the manifest is unsigned and untrusted on the
server, because "a wrong one only wastes a transfer, [since] every COPY and
WRITE is checked on the device" (Section 6). format 2 made manifest
authentication out of scope, not merely unimplemented -- there is no scheme
field, no nonce, no signature slot for one anywhere in the manifest's wire
layout (SPEC.md section 7.1) to eventually fill in. Implementing scheme 1
for the *image* descriptor (Section 10) would not add this back.

What that trade gives up is the one thing a manifest signature was for that
image authenticity alone cannot cover: **proof of which device is
reporting.** TLS authenticates the connection; a device manifest signature
would have authenticated the statement inside it, so that a compromised
network module, a terminating proxy, or a logging gateway sitting in the
transport path (Section 10.3) could read and reorder the stream but not
forge what a device claims to already have. Under format 2 as specified,
nothing stops that forgery at the manifest layer -- the server simply never
needs to trust the manifest for correctness, only for planning efficiency,
so a forged one costs the server a worse plan, never a wrong flash write on
the device that receives it.

**What the server actually checks before planning, as built, is HELLO's
own fields** (`middleware/server_session.c`): the device-reported
`geometry_id` and `product_id` match the server's build, and `active_slot`
is one of the two valid slots. None of that is an identity check -- it
refuses an obviously mismatched device, not an untrusted one. The manifest
itself (Section 4) is decoded far enough to log that it is well-formed and
then is not used to decide what to send at all, per Section 5's own gap.

**Device identity**, as this document originally specified it for a
production build, still lives in a write-protected page, provisioned at
manufacture:

```c
typedef struct {                  /* 0x08003C00, 1 KB page            */
    uint32_t magic;               /* 'CBID'                           */
    uint8_t  device_id[16];
    uint8_t  priv_key[32];        /* ECDSA P-256 private scalar       */
    uint8_t  pub_key[64];         /* uncompressed, X || Y             */
    uint8_t  factory_cert[64];    /* factory CA signature over
                                     device_id || pub_key             */
    uint8_t  reserved[...];       /* 0xFF                             */
} DeviceIdentity;                 /* target design, unbuilt           */
```

This is still unbuilt for the same reason it always was -- there is nothing
on the wire for `priv_key` to sign. What the host build's `identity_t`
(`lib/flash.h`) actually carries is narrower and serves a different,
strictly local purpose: `device_id[16]`, `dev_key[32]` (an HMAC key, not an
ECDSA scalar), and `root_key[32]`. `dev_key` MACs the meta bank on flash
(Section 2) -- it authenticates "this bank was written by code that holds
the key," not anything that reaches the wire. `root_key` is provisioned and
otherwise unused by anything this tree currently checks; under the original
design it would have verified a release signature, which format 2's scheme
2 has no equivalent of (Section 10).

**Key compromise.** Flash readout protection on the F103 (`RDP` level 1, or
level 2 in production, which permanently disables the debug port) raises the
cost of extracting `dev_key` but does not defeat a determined attacker with
physical access. That is accepted: `dev_key`'s only remaining job is the
meta bank's own tamper check, so the blast radius of one extracted key is
exactly one device's meta bank becoming forgeable from outside the code --
not, as this document's original design intended, a forged network report
from that device.

**Application reads the key.** The code that computes `mac` runs in the
application (`lib/flash.c`), so a sufficiently broken application could leak
`dev_key`. `WRP` stops it being *modified*, not read. Accepted for the same
reason as above; moving that computation into the bootloader would require
the bootloader to be resident and own the transport, which is the one thing
Section 3 deliberately refuses.

### 10.3 Transport

**TLS is mandatory on every IP hop.** No plaintext fallback exists in the
protocol; a device or gateway that cannot establish TLS reports a link fault and
retries with backoff. Where the device sits behind a gateway on a field bus
(Section 16), TLS covers server-to-gateway; the bus segment would be covered
end to end by the release-key signature under this document's original
design (Section 10.1) -- today, on scheme 2, that boundary is open (Section
10), so a field bus deployment should not rely on it until scheme 1 is
implemented. If a bus segment also needs confidentiality, wrap the
message payloads in an AEAD under a per-device pre-shared key; the device
already has a provisioned identity to derive it from. That is the only case
where the design adds a second cipher, and it is not needed for integrity or
authenticity, only for secrecy on the wire.

* TLS 1.3, ECDHE with AES-128-GCM or ChaCha20-Poly1305.
* The server is authenticated against a **pinned** root public key held in the
  bootloader region, not against a device trust store. Hostname verification on.
* Client certificates are *not* required under the original design's
  reasoning -- a device manifest signature would have authenticated the
  device end to end, making mTLS redundant with it. That signature does not
  exist today (Section 10.2), so this is presently an open question rather
  than a settled trade: enable mTLS wherever a network policy demands
  device authentication at the connection layer, until Section 10.2's gap
  closes some other way.

**The F103 does not terminate TLS itself.** This is a hard platform limit, not a
preference. A minimal mbedTLS TLS 1.3 client with one cipher suite and P-256 is
roughly 30–45 KB of flash; with `MBEDTLS_SSL_MAX_FRAGMENT_LENGTH` cut to 512
and tuned I/O buffers it still wants 8–10 KB of RAM. The budget here is a 52 KB
application slot and 20 KB of RAM total, shared with the update client, the
sector buffer, and the actual product firmware. It does not fit, and pretending
otherwise would be the kind of thing that fits in a spreadsheet and not in the
part.

So on the reference platform TLS is **offloaded to the network module** — an
ESP32 running ESP-AT, or an LTE modem such as a BG95/SIM7600 with its built-in
SSL stack. Requirements on that module, whatever the AT syntax:

* The CA or pinned key is provisioned into the module, certificate **and**
  hostname verification are enabled, and any "insecure" or "verify none" mode is
  disabled.
* Plaintext fallback is disabled, so a downgrade attempt fails closed.
* The module's own firmware is updated through its vendor path; it is in the
  trust path for confidentiality, which is exactly why this document's
  original design put a device manifest signature in Section 10.2 -- a
  mitigation that section no longer has, since format 2 as specified leaves
  the manifest unsigned (Section 10.2's gap, not a transport one).

The MCU-to-module hop is a plain UART and is **not** covered by TLS. That is why
the framing layer keeps its `crc32` (Section 6) — it protects the local hop,
where TLS does not reach.

**If TLS must terminate on the MCU**, the F103CB is the wrong part. Use an
STM32L4/F4 with ≥ 256 KB flash and ≥ 64 KB RAM, or an STM32L5/H5 with on-die
AES and PKA, where the handshake is both affordable and faster. Nothing else in
this design changes: the partition layout, journal, and plan format are
independent of the transport.

**What stops what.**

| Attack | Stopped by |
|---|---|
| Passive capture of the session | TLS |
| Active MITM on the network | TLS with a pinned root key |
| Plaintext or cipher downgrade | No fallback path in the protocol or module config |
| Forged manifest from a compromised gateway, module, or server | **Not currently stopped** (Section 10.2's gap). SPEC.md 7.2 limits the damage to a worse plan, never a wrong flash write, but does not close it |
| Forged or substituted firmware image | **Not currently stopped** on scheme 2, the only scheme this tree implements (Section 10). Scheme 1 (Ed25519) would close it; it is refused outright, not silently accepted, until it is implemented |
| Substituted chunk streamed into the pending slot | Its own carried hash, checked as it lands (Section 6) -- a liveness check, not an authenticity one: it catches corruption and benign mismatch, not a server that is lying on purpose |
| Meta bank written directly, bypassing the code | `mac` under `dev_key` (Section 2) |
| Rollback to an old vulnerable image | The security floor, raised only on confirm (Section 10) |
| Corruption on the MCU-to-module UART | `crc32` in the framing layer |

---

## 11. Decisions and tradeoffs

**Sector-granular delta, not byte-granular.** The flash page is the smallest
unit that can be erased and rewritten, so a byte-level diff would still force a
full page rewrite, and it would need a scratch buffer to hold the old page while
reconstructing the new one. Page-granular delta needs no reconstruction state at
all: a sector is either correct or it is overwritten. The cost is that a one-byte
code change still transfers 1 KB. For a 52 KB image a typical change touches
15–30 % of sectors, so the saving over a full image is already 3–6×.

**Blobs are written straight to their final address.** There is no separate
staging region, because the inactive slot *is* scratch space by definition. This
is what makes 52 KB slots possible in 128 KB of flash. Crash safety comes from
re-diffing against reality on the next session (SPEC.md 9.1), not from a
journal.

**Two per-slot builds, not one position-independent build.** The application is
linked twice, once per slot base, and the server holds a manifest for each. GCC's
ROPI/RWPI support for Cortex-M3 is too weak to rely on, and relocating at boot
would double the flash writes. The cost is that code sectors differ between
slots, so cross-slot `COPY` only hits sectors without absolute references —
constants, tables, and read-only data. Those copies are still free, and the
in-slot rule 1 ("already correct") is where most of the saving comes from on a
resume or a re-update.

**Both step types run live, in the application, not split between it and the
bootloader.** SPEC.md section 8.1, "A/B, applied live," has the application
apply *everything* -- `ERASE`, `COPY`, `WRITE` alike -- as the plan
arrives, with `COPY`'s source read from the still-untouched active slot.
The bootloader's job is to re-verify the result and run the trial/revert
state machine (Section 7); there is no apply phase for it to resume,
because nothing is deferred to it. A link that drops mid-session leaves a
partially-written, unarmed pending slot, picked up by the next session's
re-diff (Section 6).

**TLS is offloaded; the manifest was meant to be signed anyway.** Terminating
TLS in the network module is the only option that fits a 52 KB application
slot, but it puts the module inside the transport trust path. This
document's original plan was for the device to sign its manifest with its
own key, so the strongest claim the module could make — "this is what the
device reports" — would be one it could not forge. format 2 as specified
does not offer a way to do that: the manifest is unsigned and untrusted by
design (Section 10.2), not merely unsigned in this implementation. The
alternative, trusting the module, means a single compromised radio firmware
can make the server plan updates against fiction; that alternative is,
today, what is actually running.

**Confirm is explicit, and silence means revert.** A device that boots but
cannot talk to the server is operationally identical to a bricked one, so it is
treated as a failed trial. This makes "cannot reach the server after an update"
self-healing rather than a field visit.

---

## 12. Resource budget

| Item | Size |
|---|---|
| Bootloader code (flash driver, SHA-256, Ed25519 verify once scheme 1 is built, apply) | ~11–14 KB of the 15 KB region |
| Device identity page | 1 KB (page 15, `WRP` protected) |
| Update client in the application | ~3–4 KB, plus an Ed25519 verify library once scheme 1 is built, plus the AT driver |
| TLS stack on the MCU | 0 — terminated in the network module |
| Application RAM: chunk buffer | `FORMAT2_CHUNK_LEN` (1024 B at the reference geometry) |
| Application RAM: frame buffer | `FRAME_MAX_PAYLOAD` (288 B, `lib/protocol.h`) |
| SHA-256 context (shared: manifest hashing, chunk hashes, image hash) | 108 B |
| Manifest on the wire | `13 + 2 * chunks * 9` bytes (`MANIFEST_BUF_CAP`; 851 B at the reference geometry) |

Manifest signing's line item from this document's original budget is gone,
not merely zeroed: there is nothing to sign (Section 10.2).

---

## 13. Server side

* **Image registry.** For each released version: the raw binary, re-wrapped
  into a format 2 image on demand (`format2_image_build()`, Section 10.1) --
  not a precomputed per-slot manifest and signature the way this document
  originally specified, since format 2's image descriptor is cheap to build
  fresh and there is no signature to precompute on scheme 2.
* **Blob store.** Content-addressed by chunk hash, one object per unique
  chunk -- not yet built in this host PoC's server, which has no record of
  any device's actual flash to address into (Section 5).
* **Device table.** Per device: last `HELLO`, running version, active slot,
  current plan, last result, and the set of versions known bad for that
  device.
* **Planner.** Stateless given a manifest and a target: the three rules of
  Section 5, which this host PoC's server does not fully realize.
* **Rollout control.** Target version per device group, a cap on concurrent
  updates, and automatic suspension of a rollout once `RES_TRIAL_FAILED`
  crosses a threshold — a bad image reverts on each device by itself, but it
  should stop reaching new ones.

---

## 14. Build order

1. Flash driver with a RAM-resident program/erase routine; SHA-256; the meta
   bank ping-pong with a MAC and generation.
2. Bootloader boot path: bank selection, slot descriptor validation (SPEC.md
   4.3), `VTOR` jump. No plans yet.
3. The format 2 decoder (`lib/format2.c`) and a host-side planner
   (`lib/format2_plan.c`) that stands in for the device.
4. Framing layer, `HELLO`/`MANIFEST`, and live `WRITE` application on the
   device (SPEC.md 8.1).
5. Live `COPY` application and the whole-image finish check (SPEC.md 6.3).
6. Trial boot, attempt tokens, `device_confirm()`, revert.
7. Provisioning: identity page writer, `WRP`/`RDP` option bytes.
8. TLS in the network module with a pinned root key, plaintext fallback removed.
9. Ed25519 (scheme 1) signing at release time and verification on the device
   -- closing Section 10's open gap, the one build step this list has that
   does not yet exist anywhere in this tree.
10. The anti-rollback security floor (SPEC.md 12.4), raised only on confirm.
11. Fault injection: cut power during download, during apply, and during the
    meta write; corrupt a staged chunk; ship an image that hard-faults, and one
    that hangs; serve a forged or stale plan once step 9 exists to tell the
    difference; present a bad server certificate; flip a bit on the
    MCU-to-module UART.

---

## 16. Transport

A device on a field bus is reached through a **gateway**: the server speaks TLS
to the gateway over IP, and the gateway relays the same messages onto the bus.
This is not a new trust model — Section 10.3 already accepts a non-TLS last hop,
because on the reference platform TLS terminates in the network module and the
MCU-to-module UART is unprotected. A Modbus or CAN segment is the same shape
with a longer last hop: a gateway on it can read and reorder traffic exactly
as a compromised network module could (Section 10.2's gap), no better and no
worse for being further from the server.

An adapter must provide four things, and nothing more:

1. Deliver one message, in order, to one addressed device.
2. Declare its maximum payload per transaction.
3. Declare whether it already provides per-transaction integrity and
   sequencing.
4. Declare which side initiates.

Point 3 earns its place: on a link that already checksums and sequences every
transaction, the framing `crc32` is redundant and is omitted, saving 4 B per
frame. Reassembly errors are still caught, because the per-chunk hash is the
only end-to-end integrity check that actually matters.

Point 4 matters more than it looks. The message layer is request/response in
both directions, but a polled bus has no device-initiated path at all, so on
those adapters the gateway drives every exchange and the device only answers.

| Adapter | Max payload | Frames per 1 KB chunk | Integrity | Initiator |
|---|---|---|---|---|
| TCP + TLS | `FRAME_MAX_PAYLOAD`, 288 B (RAM-bound, not link-bound) | 4 | TLS AEAD | either |
| UART / RS-485 | 288 B | 4 | framing `crc32` | either |
| Modbus RTU / TCP | 246 B (FC 16, 123 registers) | 5 | Modbus CRC16 / TCP | master only |
| CAN 2.0 + ISO-TP | 4095 B per message | 147 CAN frames | CAN CRC + ISO-TP sequence | either |
| CAN FD + ISO-TP | 4095 B per message | 18 CAN FD frames | CAN CRC + ISO-TP sequence | either |

### 16.1 Modbus

The device is a slave and exposes a mailbox in its holding-register space: a
data window, a command register, and a status register. The master writes a
chunk with `Write Multiple Registers` (FC 16, 123 registers = 246 B maximum per
transaction), then writes the command register to commit it. A 1 KB chunk is
five transactions, roughly 5 % ADU overhead — cheaper than the byte-stream
framing it replaces.

The flow inverts. Modbus has no server push, so the device cannot announce
itself; instead it raises an "update wanted" bit in its status register, the
master polls for it, and the master then **reads** the manifest out of the
device with `Read Holding Registers` rather than receiving it. At the
reference geometry the manifest is at most 931 B (`13 + 2 * chunks * 9`, SPEC.md
section 7.1, less when chunks are `BLANK`), about 4 reads at 246 B each.
Everything else is unchanged, because the message layer was already
request/response.

Modbus is also where the round-trip cost bites hardest: it is strictly one
transaction at a time, so a 1 KB chunk is five round trips. At 19200 baud a
chunk takes about 1.5 s, which makes a 7-chunk delta ~11 s against ~80 s for
a full image. This is the transport where delta pays for itself most
obviously.

`Read/Write File Record` (FC 20/21) is the more semantically honest mapping and
is a reasonable alternative, but register mailboxes are what field tooling and
existing Modbus masters actually support without special cases.

### 16.2 CAN

Use **ISO-TP (ISO 15765-2)** for segmentation: a 1 KB chunk is one multi-frame
message, with a per-device RX/TX identifier pair for addressing. On classic CAN
at 500 kbit/s a chunk is 147 frames and about 33 ms; CAN FD cuts that to 18
frames. Bandwidth is not the constraint on CAN — **coexistence is**.

Two rules keep an update from disturbing the machine it is running on:

* Give update traffic a **high numeric CAN identifier**, so arbitration makes
  control and safety frames win automatically. This is free and it is the whole
  reason CAN prioritisation exists.
* Cap bus utilisation with ISO-TP `STmin`, sized so update traffic stays under a
  budget (20 % is a reasonable default) rather than filling whatever is idle.

**If the product already speaks UDS, reuse it.** `RequestDownload` (0x34),
`TransferData` (0x36) and `RequestTransferExit` (0x37) carry a delta plan
directly: the chunk index goes in the address field of `RequestDownload`, one
`TransferData` sequence per chunk. The manifest is read with `ReadDataByIdentifier`
(0x22) against a dedicated DID, or `ReadMemoryByAddress` (0x23). That reuses an
audited, already-certified stack instead of adding a second protocol to the same
bus, and it keeps diagnostic tooling working. The planner and the manifest are
unaffected — only the framing changes.

### 16.3 Very low rate links

On LoRaWAN or a similar sub-kbit/s link the manifest alone is minutes of
airtime, and format 2 sends it in full every session (Section 4). This is a
real, currently-open cost on a link this slow, not something this tree has
a mitigation for. The ACK window should still be the whole plan: one ACK at
`PLAN_END`, never per chunk, which this tree's bulk-delivery session
already does (Section 6).

---

## 17. Overhead analysis

Delta is not free. It adds a manifest and at least one round trip to every
session, and those costs are paid whether one chunk changed or all of them
did.

Framing costs `FRAME_OVERHEAD` (10 B per frame: 2 magic + 2 length + 1 type +
1 sequence + 4 CRC, `lib/protocol.h`) plus `PLAN2_FRAG_HDR` (4 B) per
fragment of a manifest or plan body.

The numbers below are **measured**, not modelled: `scripts/run_demo.sh` and
`tests/run_all.sh` run the real protocol over a real socket against emulated
flash, at this repository's default geometry (`DEVICE=stm32f103cb
ERASE_SIZE=1024 SECTOR_SIZE=1024`, 51 chunks per slot, 52 224 B raw image).

**What a single update actually costs, measured.** Patching 4 of `klipper.bin`'s
runs and requesting an update:

```
device: plan v2, 97 steps, applied into slot B      (51 erase, 46 write, 0 copy)
device: wire tx=606 rx=50400 bytes (framing overhead tx=50 rx=1720 B over 5/172 frames)
```

50 400 of 52 224 raw bytes — **96.5 %** of a full image. Patching 12 runs of
the same binary measures the same 46-of-51 `WRITE` count: Section 5's gap
means the server plans against an all-blank scratch buffer, so almost every
non-blank chunk of the target is sent regardless of how many chunks
actually *changed* between versions.

**Across a mixed run of this repository's own test suite** (`tests/run_all.sh`,
13 cases exercising writes, trial boot/confirm/revert, resume, and a no-op
re-request): 11 update requests, `tx = 5665 B` (530 B framing, 9.4 %),
`rx = 309 161 B` (10 620 B framing, 3.4 %) — **53.8 %** of the
11 × 52 224 B raw-image-equivalent traffic those 11 requests would have cost
at 100 %. The lower aggregate figure than the single-update case above comes
from the no-op case (`NO_UPDATE`, no manifest or plan body at all) and the
resume case (a second, smaller plan after most chunks already landed)
pulling the average down.

**What the rules promise, once Section 5's gap closes.** The three-rule
model (Section 5) still holds as a target: a chunk already correct at the
destination costs nothing (rule 1), a chunk found elsewhere on the device
costs nothing but a reference (rule 2), and only a chunk found nowhere costs
its full size (rule 3). Realizing it needs the server to use the device's
manifest for planning -- safe to do, because SPEC.md 7.2 means a wrong hint
only costs a worse plan, never a wrong flash write. Until then, read every
ratio in this section as aspirational except the two measured figures above.

**Chunk-delta efficiency is hostage to code layout**, when the rules are
realized: inserting one function near the start of the image shifts every
byte after it, so every following chunk's hash changes and a one-line fix
turns into a near-full transfer. Mitigations, in order of value:

* Build reproducibly — same toolchain, same flags, sorted link order, no
  timestamps or paths baked into the binary. Without this the whole scheme
  degrades toward full transfers for reasons unrelated to the actual change.
* Compile with `-ffunction-sections -fdata-sections` and keep an explicit,
  stable symbol order in the linker script, so unrelated edits do not permute
  layout.
* Place volatile, frequently-tuned data (calibration tables, strings, limits)
  in their own chunk-aligned section at the **end** of the image, so changing
  them cannot shift code.
* Accept the rest. Code churn genuinely spread across the image is a genuinely
  large update, and no chunk-granular scheme can fix that.

**Round trips, not just bytes.** On a high-latency link — NB-IoT with a 1–2 s
RTT, or a polled field bus — a per-chunk acknowledgement pattern would
dominate the transfer time. format 2's own session (Section 6) avoids this:
the whole plan is sent and applied in one pass, with a single
`STEP_ACK`/`STEP_NAK` at the end, not one per chunk.

**Cryptography is cheap; flash programming is not.** On scheme 2, as built,
the cryptography really is just hashing: chunk hashing and manifest
generation together, plus one `image_sha256` at finish (≈18 ms at 72 MHz for
a 52 KB slot). There is no signature cost to add, because nothing is signed
(Section 10).

Writing the flash is the part that is easy to forget. Datasheet DS5319
Table 23, "Flash memory characteristics", gives for this part:

| Symbol | Parameter | Min | Max | Unit |
|---|---|---|---|---|
| `tprog` | Word programming time | 20 | 40 | µs |
| `tERASE` | Page (1 kB) erase time | 20 | 40 | ms |
| `tME` | Mass erase time | 20 | 40 | ms |

The **Typ column of that table is empty**: ST publishes a minimum and a
maximum and no typical, so every device-time figure here is a range, and a
schedule should be built on the maximum. The part programs 16 bits per
operation, so one 1 KB page is one erase plus 512 programming operations:

* one chunk: **30.2 ms best case, 60.5 ms worst case**
* a full 51 KB slot: **1.54 s to 3.09 s**

Endurance is the other half of the same budget: 1 kcycle minimum in DS5319
Rev 1, 10 kcycles in later revisions. Anything rewritten on every boot must
therefore clear bits rather than erase a page, which is what the
attempt-token log in Section 2 is for.

Measured from the PoC's own per-call device-time report (`cb-client`'s
`time:` lines; `scripts/run_demo.sh`'s 4-patched-run update above):

```
time: manifest   host     1.17 ms   F103 model     36.3 ms  (102 sectors hashed)
time: stage      host   139.93 ms   F103   1598.5 - 3196.9 ms  (receive, verify, program)
time: persist    host     8.89 ms
time: session    host   203.99 ms   F103   1651.4 - 3249.9 ms  (flash 1598.5 - 3196.9 ms: 56 erase, 47846 B prog)
...
time: verify     host     1.18 ms   F103     18.1 ms  (image_sha256)
```

`stage`'s 56 erase / 47 846 B of programming is 51 chunks' worth of erase
plus 46 `WRITE`s, exactly what the plan above reported, and the ≈18 ms
`verify` figure matches this section's own datasheet-derived estimate for
one slot's `image_sha256`. **Not reused here:** `time: sign` and `time:
apply`. `g_stats.t_auth` is never set under format 2 (there is nothing to
sign); `time: apply`'s flash count is the boot-time meta bank write, not
step application.

### Savings, both currencies

Wire savings today are small (3.5 % of the raw image), and flash time is
*not* saved at all regardless -- the device erases and programs 46 of 51
chunks either way, because almost the whole non-blank image needs a
`WRITE`.

**Copies would save bytes but never flash time.** A `COPY` still erases and
programs the destination chunk (SPEC.md 6.2), so it costs the device
exactly what a `WRITE` costs -- the only thing it would save is airtime.
That means:

* On a slow or metered link, rule 2 (once realized) is close to free money.
* On a fast link, rule 2 buys almost nothing, because flash programming is
  the floor. What matters there is rule 1 — the chunk that is **already
  correct** and so is neither sent nor written, which is the only rule that
  saves both currencies, and the one this host PoC's server does not use at
  all.
