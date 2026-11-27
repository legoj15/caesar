/* tap.c — DSP shared-memory sampler. See tap.h and DSP-TAP-DESIGN.md.
 *
 * THE FRAME-PARITY RULE (the trap the roadmap warns about):
 * The application-visible region is DOUBLE-BANKED (region 0 / region 1). Each
 * frame the game writes next-frame config into the bank it is about to make
 * current, then bumps THAT bank's frame counter. The DSP reads whichever bank
 * has the HIGHER counter (the "current" bank — config finished, stable) and
 * writes its outputs (source_status, final_mix) into the OTHER (lower) bank.
 *
 * So a tear-free snapshot must:
 *   1. read both banks' frame counters, pick the higher = the CURRENT bank,
 *   2. copy SourceConfiguration + DspConfiguration from the current bank
 *      (that is what the DSP is acting on this frame),
 *   3. copy the DSP-written outputs (source_status, and final_mix if enabled)
 *      from the OTHER bank (the DSP's most recent results),
 *   4. re-read the current bank's counter; if it changed mid-copy, the game
 *      came back around and started overwriting it — discard and retry (seqlock).
 * In practice the game does not rewrite a bank until ~2 frames later (~9.8 ms),
 * while the copy is a few microseconds, so retries are essentially never needed;
 * the seqlock is belt-and-suspenders correctness.
 *
 * BUILD SCOPE: needs <3ds.h> (svcSleepThread, svcGetSystemTick). Built with
 * devkitARM and run on a New 3DS since 2026-11-26; what is still unconfirmed
 * on a console is marked VERIFY.
 *
 * caesar (GPLv3).
 */
#include "tap.h"
#include "dsp_regions.h"

#include <string.h>
#include <3ds.h>

/* Read the little-endian u16 frame counter of a bank (region1 == 1 selects the
 * second bank). The counter is a PLAIN u16, written directly (not u32_dsp). */
static inline uint16_t read_counter(int region1) {
    uint32_t w = region1 ? dsp_region1_word(DSP_WORD_FRAME_COUNTER) : DSP_WORD_FRAME_COUNTER;
    /* One 16-bit load: two byte loads could straddle a bump across a 256
     * boundary and read a counter that never existed. */
    volatile uint16_t* p = (volatile uint16_t*)(void*)dsp_word_ptr(w);
    return *p;
}

/* Signed-wrap "is a strictly newer than b" for a 16-bit frame counter. */
static inline int counter_newer(uint16_t a, uint16_t b) {
    return (int16_t)(a - b) > 0;
}

/* memcpy from a fixed DSP data word address (byte-exact, endianness preserved). */
static void copy_region(uint8_t* dst, uint32_t region0_word, int region1, uint32_t nbytes) {
    uint32_t w = region1 ? dsp_region1_word(region0_word) : region0_word;
    /* The region is word-addressed and every section is an even number of
     * bytes at an even offset, so copy 16 bits at a time: half the accesses of
     * a byte loop, on a thread that runs above the game. Little-endian on both
     * sides, so the bytes land exactly as they are in the shared memory. */
    volatile uint16_t* src = (volatile uint16_t*)(void*)dsp_word_ptr(w);
    for (uint32_t i = 0; i < nbytes / 2u; ++i) {
        uint16_t v = src[i];
        dst[2u * i]      = (uint8_t)(v & 0xFFu);
        dst[2u * i + 1u] = (uint8_t)(v >> 8);
    }
}

void tap_probe_read(TapProbeInfo* info) {
    info->first_c0 = read_counter(0);
    info->first_c1 = read_counter(1);
    info->last_c0  = info->first_c0;
    info->last_c1  = info->first_c1;
    info->waited_ms = 0;
}

int tap_probe_wait(TapProbeInfo* info, uint32_t timeout_ms, int (*should_abort)(void)) {
    /* The plugin starts at process entry, before the game has loaded the DSP
     * firmware — the counters legitimately stand still for seconds. Wait for
     * the NEWER counter to move from its first value instead of the old 30 ms
     * give-up, up to timeout_ms (default 180 s), polling every 5 ms. */
    uint16_t start_hi = counter_newer(info->first_c0, info->first_c1)
                            ? info->first_c0 : info->first_c1;
    const uint64_t t0 = svcGetSystemTick();
    uint32_t waited = 0;
    for (;;) {
        svcSleepThread(5 * 1000 * 1000LL); /* 5 ms */
        /* Measured, not counted: a sleep can overrun. 268111856 ticks/s. */
        waited = (uint32_t)((svcGetSystemTick() - t0) / 268112ull);
        info->last_c0 = read_counter(0);
        info->last_c1 = read_counter(1);
        uint16_t hi = counter_newer(info->last_c0, info->last_c1)
                          ? info->last_c0 : info->last_c1;
        if (hi != start_hi) { info->waited_ms = waited; return 1; }
        if (should_abort && should_abort()) { info->waited_ms = waited; return -1; }
        if (waited >= timeout_ms) { info->waited_ms = waited; return 0; }
    }
}

uint16_t tap_current_counter(void) {
    uint16_t c0 = read_counter(0), c1 = read_counter(1);
    return counter_newer(c1, c0) ? c1 : c0;
}

int tap_snapshot(uint8_t* out, uint16_t section_flags,
                 uint32_t frame_index, uint16_t last_counter) {
    /* Which bank is current (higher counter)? */
    uint16_t c0 = read_counter(0), c1 = read_counter(1);
    int cur = counter_newer(c1, c0) ? 1 : 0;      /* current (config) bank */
    int other = cur ^ 1;                            /* DSP-output bank */
    uint16_t cur_counter = cur ? c1 : c0;

    /* Any CHANGE is a new frame. Not "newer than": the game restarts its
     * counter when it re-initialises sound, and when the old value is in the
     * lower half of the range (2991 -> 0 on the console) a signed compare sees
     * the new one as "older" and would record nothing until the new counter
     * climbed back past the old. */
    if (cur_counter == last_counter) {
        return 0; /* nothing new since the caller last recorded */
    }

    DspTapFrameRecord* hdr = (DspTapFrameRecord*)out;
    uint8_t* body = out + sizeof(DspTapFrameRecord);
    uint8_t status = 0;

    /* What the bytes in `out` actually are: the bank and counter of the copy
     * just made, which is what the header must name even when the retries run
     * out (the re-pick after the last copy describes a bank never read). */
    int copied_bank = cur;
    uint16_t copied_counter = cur_counter;

    int attempt;
    for (attempt = 0; attempt < 4; ++attempt) {
        uint32_t off = 0;
        copied_bank = cur;
        copied_counter = cur_counter;

        if (section_flags & DSPTAP_SECT_SOURCE_CONFIG) {
            copy_region(body + off, DSP_WORD_SOURCE_CONFIG, cur, DSPTAP_SOURCE_CONFIG_BYTES);
            off += DSPTAP_SOURCE_CONFIG_BYTES;
        }
        if (section_flags & DSPTAP_SECT_DSP_CONFIG) {
            copy_region(body + off, DSP_WORD_DSP_CONFIG, cur, DSPTAP_DSP_CONFIG_BYTES);
            off += DSPTAP_DSP_CONFIG_BYTES;
        }
        if (section_flags & DSPTAP_SECT_SOURCE_STATUS) {
            /* DSP-written: read the bank the DSP wrote (the non-current one). */
            copy_region(body + off, DSP_WORD_SOURCE_STATUS, other, DSPTAP_SOURCE_STATUS_BYTES);
            off += DSPTAP_SOURCE_STATUS_BYTES;
        }
        if (section_flags & DSPTAP_SECT_FINAL_SAMPLES) {
            /* ROUTE-A GATED. final_mix is DSP-written -> the non-current bank.
             * Off by default until route-a confirms the firmware populates it. */
            copy_region(body + off, DSP_WORD_FINAL_MIX, other, DSPTAP_FINAL_SAMPLES_BYTES);
            off += DSPTAP_FINAL_SAMPLES_BYTES;
        }

        /* Seqlock check: did the game start overwriting the current bank? */
        uint16_t recheck = read_counter(cur);
        if (recheck == cur_counter) break; /* consistent */
        /* Bank flipped under us: re-pick the current bank and retry. */
        c0 = read_counter(0);
        c1 = read_counter(1);
        cur = counter_newer(c1, c0) ? 1 : 0;
        other = cur ^ 1;
        cur_counter = cur ? c1 : c0;
    }
    if (attempt == 4) status |= DSPTAP_REC_TORN;

    hdr->frame_index = frame_index;
    hdr->dsp_frame_counter = copied_counter;
    hdr->region_parity = (uint8_t)copied_bank;
    hdr->status = status;
    hdr->tick = svcGetSystemTick();

    return (status & DSPTAP_REC_TORN) ? -1 : 1;
}
