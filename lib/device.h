#ifndef CB_DEVICE_H
#define CB_DEVICE_H
#include <stdint.h>
#include <stddef.h>
#include "flash.h"
#include "format2.h"
#include "format2_geom.h"
#include "format2_manifest.h"
#include "format2_plan.h"
#include "protocol.h"
#include "stats.h"
#include "util.h"

/* Sends one message to the server. Returns 0, or -1 if the link failed. */
typedef int (*device_send_fn)(void *ctx, uint8_t type, const void *payload, size_t len);

/* What a session call returns. */
enum {
    DEV_PENDING = 0,  /* feed the next message */
    DEV_STAGED,       /* a plan was persisted; armed iff the server sent COMMIT */
    DEV_NO_UPDATE,    /* nothing offered, or the manifest was rejected */
    DEV_ERROR         /* protocol or input fault; the reason is in error */
};

/* The device's update session (SPEC.md): fed one message at a time. It takes the plan as a stream
 * (SPEC.md 5.3, 8.1): the 145-byte header is checked as soon as it is in, before any flash write,
 * then each step is checked and applied as soon as its last byte arrives. RAM is one step, never
 * the whole plan, so the bootloader has nothing left to apply. */

/* Worst-case plan size: header plus every sector ERASEd/WRITE-fragmented (COPY is smaller). The
 * session does not buffer a plan; this sizes a sender's buffer (the server, tests/auth_test.c). */
#define DEVICE_PLAN_BUF_CAP \
    (CHUNKY_PLAN_HEADER_LEN + (size_t)FORMAT2_BLOCKS * 16u + (size_t)SLOT_SIZE)

/* format2_manifest_build()'s stated bound (lib/format2_manifest.h): 13 B header plus up to 2*FORMAT2_CHUNKS entries of 9 B each. */
#define DEVICE_MANIFEST_BUF_CAP (13u + 2u * (size_t)FORMAT2_CHUNKS * 9u)

/* The longest step: a WRITE's 13-byte op and head, then one chunk (SPEC.md 5.3). */
#define DEVICE_STEP_BUF_CAP (13u + (size_t)FORMAT2_CHUNK_LEN)

typedef struct {
    char error[96];   /* why the last call returned DEV_ERROR */

    /* Everything below is the core's own. */
    flash_t        *f;
    device_send_fn  send;
    void           *send_ctx;
    log_fn          log;
    void           *log_ctx;
    device_stats_t *stats;
    device_stats_t  no_stats;
    int             state;
    uint8_t         device_id[16];
    int             active_slot;      /* loaded at session start; never changes mid-session */
    int             pending_slot;     /* OTHER_SLOT(active_slot) once a plan starts arriving */
    uint32_t        security_floor;   /* meta_t.security_floor at session start; this plan's anti-rollback gate */
    uint8_t         plan_state;       /* meta_t.plan_state at session start; never changes mid-session; gates NotConfirmed (SPEC.md 6.1.5) */
    meta_t          np;               /* the plan being staged */

    /* The plan stream. */
    uint8_t         refused;          /* 0, or the STEP_NAK code once the plan is refused; the NAK goes out at PLAN_END */
    uint32_t        plan_got;         /* plan bytes received so far, header included */
    uint8_t         hdr[CHUNKY_PLAN_HEADER_LEN];
    chunky_descriptor_body_view_t body; /* the header's sealed descriptor body: a view into hdr, so the session must not move once started */
    uint32_t        step_count;       /* from the header */
    uint32_t        body_len;         /* from the header */
    uint32_t        steps_done;
    long long       last_pos;         /* format2_step_check()'s order state */
    format2_apply_ctx_t actx;
    size_t          step_got;         /* bytes of the current step in step[] */
    size_t          step_need;        /* bytes the current step needs, as far as its head tells yet */
    uint8_t         step[DEVICE_STEP_BUF_CAP];
    uint8_t         scratch[FORMAT2_CHUNK_LEN];  /* format2_step_check()'s COPY-source scratch */
    uint8_t         manifest_buf[DEVICE_MANIFEST_BUF_CAP];
} device_session_t;

/* Starts a session: reads device state, sends HELLO then MANIFEST; no challenge round trip and no key parameters (format2 scheme 2 is unsigned). stats may be NULL. Returns DEV_PENDING, or DEV_ERROR. */
int device_session_start(device_session_t *s, flash_t *f,
                          device_send_fn send, void *send_ctx,
                          log_fn log, void *log_ctx, device_stats_t *stats);

/* Feeds the next message from the server; type < 0 means the link closed.
 * len is the payload length as received, and is checked. Returns
 * DEV_PENDING while the session wants another message, then one of the
 * other DEV_* codes once it is over. */
int device_session_feed(device_session_t *s, int type, const uint8_t *payload, size_t len);

/* The application's "I reached a working state and talked to the server" call (docs/DESIGN.md 7): promotes pending_slot to active_slot, clears the attempt log, and raises meta_t.security_floor to the confirmed image's security_counter read back from flash (never trusted from the now-gone session; SPEC.md 12.4: the floor only rises). 0, or -1 (reason in f->err), including a caller mistake like "no trial in progress." */
int device_confirm(flash_t *f, log_fn log, void *log_ctx);

#endif
