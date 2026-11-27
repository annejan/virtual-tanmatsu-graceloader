// SPDX-License-Identifier: MIT
// The ESP32-P4 low power core, as this emulator answers it.
//
// WHAT THIS IS. An app like SynthMiner hands a 8x8x8 block map to the P4's
// third core and picks the route up a tick later. There is no third core here,
// so this shim keeps the same mailbox in guest memory and runs the same search
// the blob runs -- src/shims/ulp/pathfind_core.c, a byte-identical copy of the
// file the LP core binary is built from (`make ulp-check` says so if it ever
// stops being true). The app therefore exercises the real ABI, the real struct
// layout, the real request/answer sequence and the real algorithm, and a route
// that is wrong here is wrong on the badge.
//
// WHAT IS NOT SIMULATED, and why that is not a lie. There is no second core
// and no second clock, so a search happens at submit() rather than a few
// milliseconds later on another core. Everything the app can observe -- the
// order of submit and poll, the sequence numbers, the status codes, the
// counters, the fact that one request is in flight at a time -- is the same;
// only the *latency* is different, and the app's own poll-every-tick loop is
// written so that a fast answer and a slow one look the same from here.
// res.cycles is the one number that cannot be honest: it is an estimate
// derived from the blob's own instruction count (see lp_cycles_estimate
// below), printed as such. Real timings need a badge.

#include <inttypes.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "cpu.h"
#include "esp_err.h"
#include "esp_log.h"
#include "fsroot.h"
#include "game/pathfind_core.h"
#include "graceloader_ulp.h"
#include "guest_mem.h"
#include "trap.h"

#define TAG "ulp"

// Must match CONFIG_ULP_COPROC_RESERVE_MEM in
// ../tanmatsu-graceloader/sdkconfigs/tanmatsu. It is written down rather than
// read because this emulator has no sdkconfig, and it is the number an app's
// ULP binary is linked against: get it wrong here and an app that loads fine
// on a badge reports ESP_ERR_INVALID_SIZE here, which is the confusing
// direction for a mistake to go in.
#define ULP_RESERVE_BYTES 16384u

typedef struct {
    // The mailbox, in guest memory: the app writes the request through the
    // pointer graceloader_ulp_path_request() hands back and reads the answer
    // through graceloader_ulp_path_poll(), exactly as it does with LPRAM.
    graceloader_ulp_mbox_t* mbox;

    bool    loaded;
    bool    running;
    uint32_t image_bytes;

    // One request in flight, as on the device: the sequence number published
    // by the last submit(), 0 when there is none.
    uint32_t outstanding_seq;
    uint32_t next_seq;

    uint32_t submits;
    uint32_t polls;
    uint32_t answers;
    uint32_t timeouts;
    uint32_t last_res_seq;
} ulp_state_t;

static ulp_state_t g_ulp;

// res.cycles, faked -- and said out loud to be faked.
//
// The number is not invented: pathfind_core_solve is 1472 bytes of RV32 in the
// built blob (readelf -S build/ulp/pathfind_core.c.o), and the bulk of that is
// the 8 x 5 neighbour loop that runs once per expansion. 300 instructions per
// expansion is that loop plus a heap pop and a heap push, rounded to one
// significant figure, and 4000 covers the per-request setup (cost tables,
// neighbour masks, the 512-cell reset). At the ~17.5 MHz RC_FAST clock the LP
// core runs at, a 256-expansion search comes out at ~4.5 ms, which is the same
// order as the hand count in SynthMiner's claudeplans/pathfinding.md.
//
// It is an estimate of what the badge would report, not a measurement of what
// this host did -- measuring the host would report microseconds and make the
// app's timing log useless.
static uint32_t lp_cycles_estimate(uint32_t expansions) {
    return 4000u + expansions * 300u;
}

// The mailbox is allocated once and stays put, because graceloader_ulp_mailbox()
// promises the pointer stays valid across load/start/stop -- only the bytes
// inside it change. guest_mem_calloc rather than malloc because the pointer is
// handed to the guest as a 32-bit address (see guest_mem.h).
static graceloader_ulp_mbox_t* mailbox(void) {
    if (g_ulp.mbox == NULL) {
        g_ulp.mbox = (graceloader_ulp_mbox_t*)guest_mem_calloc(sizeof(graceloader_ulp_mbox_t), 8);
    }
    return g_ulp.mbox;
}

// What ulp_lp_core_load_binary() does on the device: stop the core, zero the
// whole reserved slice, copy the image in. The image itself is not modelled --
// there is no core to run it -- but its size is checked, because that check is
// the one an app can actually get wrong (a blob built against a different
// reserve size) and an app that never hits it here can still hit it on a badge.
static esp_err_t load_image(uint8_t const* image, size_t len, char const* where) {
    if (image == NULL || len == 0) return ESP_ERR_INVALID_ARG;
    if (len > ULP_RESERVE_BYTES) {
        ESP_LOGE(TAG, "ULP image is %zu bytes, the reserved LPRAM is %u: %s", len, ULP_RESERVE_BYTES, where);
        return ESP_ERR_INVALID_SIZE;
    }

    graceloader_ulp_mbox_t* mbox = mailbox();
    if (mbox == NULL) return ESP_ERR_NO_MEM;

    memset(mbox, 0, sizeof(*mbox));
    g_ulp.loaded        = true;
    g_ulp.running       = false;
    g_ulp.image_bytes   = (uint32_t)len;
    g_ulp.outstanding_seq = 0;

    ESP_LOGI(TAG, "loaded ULP program from %s: %zu bytes into a %u byte reserve", where, len, ULP_RESERVE_BYTES);
    return ESP_OK;
}

// --- Lifecycle ------------------------------------------------------------

void trap_graceloader_ulp_load_file(cpu_t* cpu) {
    char const* guest_path = (char const*)arg_ptr(cpu, 0);
    if (guest_path == NULL) {
        ret_u32(cpu, ESP_ERR_INVALID_ARG);
        return;
    }

    char pathbuf[1024];
    char const* host_path = fsroot_translate(guest_path, pathbuf, sizeof(pathbuf));

    FILE* f = fopen(host_path, "rb");
    if (f == NULL) {
        // The message names the guest path as well as the host one, because
        // the app asked for the guest one and that is the path the app's own
        // install step has to get right.
        ESP_LOGE(TAG, "no ULP program at %s (%s)", guest_path, host_path);
        ret_u32(cpu, ESP_ERR_NOT_FOUND);
        return;
    }

    // The blob is 16 KiB at most, so reading it in one go is not a risk.
    static uint8_t image[ULP_RESERVE_BYTES];
    size_t const n = fread(image, 1, sizeof(image), f);
    bool const too_big = (fgetc(f) != EOF);  // longer than the reserve at all
    fclose(f);

    esp_err_t const err = too_big ? ESP_ERR_INVALID_SIZE : load_image(image, n, guest_path);
    ret_u32(cpu, (uint32_t)err);
}

void trap_graceloader_ulp_load_binary(cpu_t* cpu) {
    esp_err_t const err = load_image((uint8_t const*)arg_ptr(cpu, 0), (size_t)arg_u32(cpu, 1), "memory");
    ret_u32(cpu, (uint32_t)err);
}

void trap_graceloader_ulp_start(cpu_t* cpu) {
    (void)arg_u32(cpu, 0);  // timeout_ms: nothing here waits

    if (!g_ulp.loaded) {
        ret_u32(cpu, ESP_ERR_INVALID_STATE);
        return;
    }
    if (g_ulp.running) {
        ret_u32(cpu, ESP_OK);
        return;
    }

    graceloader_ulp_mbox_t* mbox = mailbox();
    mbox->ctl.magic        = GRACELOADER_ULP_ABI_MAGIC;
    mbox->ctl.version      = GRACELOADER_ULP_ABI_VERSION;
    mbox->ctl.busy         = 0;
    mbox->ctl.last_exception = 0;
    // Not mcycle -- there is no LP core to read a cycle counter from. It is a
    // monotonically increasing marker, which is the only use the app has for
    // it: spotting that the blob booted more than once.
    mbox->ctl.boot_cycles += 1;

    g_ulp.running = true;
    ESP_LOGI(TAG, "ULP core started (magic=0x%08" PRIx32 " v%" PRIu32 ")", mbox->ctl.magic, mbox->ctl.version);
    ret_u32(cpu, ESP_OK);
}

void trap_graceloader_ulp_stop(cpu_t* cpu) {
    if (!g_ulp.running) {
        ret_u32(cpu, ESP_OK);
        return;
    }
    if (g_ulp.outstanding_seq != 0) {
        g_ulp.timeouts++;
        g_ulp.outstanding_seq = 0;
    }
    g_ulp.running = false;
    if (g_ulp.mbox != NULL) g_ulp.mbox->ctl.busy = 0;
    ESP_LOGI(TAG, "ULP core stopped");
    ret_u32(cpu, ESP_OK);
}

void trap_graceloader_ulp_is_running(cpu_t* cpu) {
    ret_u32(cpu, g_ulp.running ? 1u : 0u);
}

void trap_graceloader_ulp_is_loaded(cpu_t* cpu) {
    ret_u32(cpu, g_ulp.loaded ? 1u : 0u);
}

void trap_graceloader_ulp_reserve_bytes(cpu_t* cpu) {
    ret_u32(cpu, ULP_RESERVE_BYTES);
}

void trap_graceloader_ulp_mailbox(cpu_t* cpu) {
    ret_ptr(cpu, mailbox());
}

// --- Pathfinding ----------------------------------------------------------

void trap_graceloader_ulp_path_request(cpu_t* cpu) {
    graceloader_ulp_mbox_t* mbox = mailbox();
    ret_ptr(cpu, (g_ulp.loaded && mbox != NULL) ? &mbox->req : NULL);
}

void trap_graceloader_ulp_path_submit(cpu_t* cpu) {
    graceloader_ulp_mbox_t* mbox = mailbox();

    if (!g_ulp.loaded || !g_ulp.running || mbox == NULL) {
        ret_u32(cpu, ESP_ERR_INVALID_STATE);
        return;
    }
    // Same rule as graceloader: one request in flight, and an unanswered one
    // has to be polled or aborted first. An app that gets this wrong on a
    // badge overwrites a map being searched; here it gets the same refusal.
    if (g_ulp.outstanding_seq != 0 && mbox->res.res_seq != g_ulp.outstanding_seq) {
        ret_u32(cpu, ESP_ERR_INVALID_STATE);
        return;
    }

    if (g_ulp.next_seq == 0) g_ulp.next_seq = 1;  // 0 means "no request", see ulp_state_t
    g_ulp.outstanding_seq = g_ulp.next_seq++;

    mbox->req.req_seq = g_ulp.outstanding_seq;
    mbox->ctl.busy    = 1;
    g_ulp.submits++;
    mbox->ctl.wakeups++;

    // The blob's main loop, in one line: solve, stamp the cycle count, publish.
    // pathfind_core_solve clears res_seq on the way in and publish() is the
    // only thing that sets it, so the app can poll between the two -- it just
    // never has to here.
    pathfind_core_solve(&mbox->req, &mbox->res);
    mbox->res.cycles = lp_cycles_estimate(mbox->res.expansions);
    mbox->ctl.solves++;
    if (mbox->res.status != GRACELOADER_ULP_PATH_FOUND) mbox->ctl.errors++;
    pathfind_core_publish(&mbox->req, &mbox->res);
    mbox->ctl.busy = 0;

    ESP_LOGD(TAG, "solved seq=%" PRIu32 " status=%" PRIu16 " waypoints=%" PRIu16 " expansions=%" PRIu16
                 " cost=%" PRIu16 " cycles=%" PRIu32,
             g_ulp.outstanding_seq, mbox->res.status, mbox->res.path_len, mbox->res.expansions, mbox->res.path_cost,
             mbox->res.cycles);
    ret_u32(cpu, ESP_OK);
}

void trap_graceloader_ulp_path_poll(cpu_t* cpu) {
    graceloader_ulp_path_res_t* out = (graceloader_ulp_path_res_t*)arg_ptr(cpu, 0);
    graceloader_ulp_mbox_t*    mbox = mailbox();

    g_ulp.polls++;

    if (out == NULL) {
        ret_u32(cpu, 0u);
        return;
    }
    memset(out, 0, sizeof(*out));

    if (g_ulp.outstanding_seq == 0 || mbox == NULL || mbox->res.res_seq != g_ulp.outstanding_seq) {
        // Still working, or nothing was asked. The app looks again next tick.
        ret_u32(cpu, 0u);
        return;
    }

    *out              = mbox->res;
    g_ulp.last_res_seq = mbox->res.res_seq;
    g_ulp.outstanding_seq = 0;
    g_ulp.answers++;
    ret_u32(cpu, 1u);
}

void trap_graceloader_ulp_path_abort(cpu_t* cpu) {
    (void)cpu;
    if (g_ulp.outstanding_seq != 0) g_ulp.timeouts++;
    g_ulp.outstanding_seq = 0;
    if (g_ulp.mbox != NULL) {
        g_ulp.mbox->res.res_seq = 0;
        g_ulp.mbox->ctl.busy    = 0;
    }
}

void trap_graceloader_ulp_get_stats(cpu_t* cpu) {
    graceloader_ulp_stats_t* out = (graceloader_ulp_stats_t*)arg_ptr(cpu, 0);
    if (out == NULL) return;

    out->loaded        = g_ulp.loaded;
    out->running       = g_ulp.running;
    out->reserve_bytes = ULP_RESERVE_BYTES;
    out->submits       = g_ulp.submits;
    out->polls         = g_ulp.polls;
    out->answers       = g_ulp.answers;
    out->timeouts      = g_ulp.timeouts;
    out->last_res_seq  = g_ulp.last_res_seq;
    out->ctl           = g_ulp.mbox != NULL ? g_ulp.mbox->ctl : (graceloader_ulp_ctl_t){0};
}
