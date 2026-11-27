/* tap.h — the DSP-shared-memory sampler. Locates the live audio regions in the
 * game process, picks the correct double-buffer bank by frame parity, and copies
 * a tear-free per-frame snapshot into a caller-provided record buffer.
 *
 * caesar (GPLv3). UNTESTED without devkitARM + a live console.
 */
#ifndef DSPTAP_TAP_H
#define DSPTAP_TAP_H

#include <stdint.h>
#include "dsptap_format.h"

#ifdef __cplusplus
extern "C" {
#endif

/* How long tap_probe_wait polls before giving up. The plugin starts at process
 * entry, BEFORE the game has loaded the DSP firmware, so the wait must cover
 * game boot + firmware load + first frames (default 180 s, Makefile override:
 * -DDSPTAP_PROBE_TIMEOUT_MS=...). */
#ifndef DSPTAP_PROBE_TIMEOUT_MS
#define DSPTAP_PROBE_TIMEOUT_MS 180000u
#endif

/* Probe telemetry, for the breadcrumb log (diag.c): the counters as FIRST read
 * (logged before the wait starts, so a hang mid-wait is visible as such), the
 * last values seen, and how long the wait ran. */
typedef struct TapProbeInfo {
    uint16_t first_c0, first_c1; /* bank counters at the first read */
    uint16_t last_c0, last_c1;   /* bank counters at the end of the wait */
    uint32_t waited_ms;          /* accumulated poll interval (5 ms steps) */
} TapProbeInfo;

/* First read of both banks' frame counters. Call, log "probe wait", then call
 * tap_probe_wait — splitting the read out is what gets the pre-wait breadcrumb
 * onto the card before a potentially minutes-long wait. */
void tap_probe_read(TapProbeInfo* info);

/* Poll every 5 ms until the NEWER bank counter differs from its first value
 * (i.e. the DSP is alive and producing frames), for at most timeout_ms.
 * Fills info->last_* and info->waited_ms. Returns 1 on advance, 0 on timeout,
 * -1 when `should_abort` (may be NULL) returned nonzero: the wait can last
 * minutes, and the title can be told to exit during it. Each poll tests the
 * counter first, so an advance seen in the same poll as an abort returns 1.
 * Never touches the game beyond the shared-memory reads. */
int tap_probe_wait(TapProbeInfo* info, uint32_t timeout_ms, int (*should_abort)(void));

/* The newer bank's frame counter right now. Used to baseline a capture so the
 * first recorded frame is simply the next one the game produces. */
uint16_t tap_current_counter(void);

/* Copy one consistent frame snapshot into `out` (record header + the sections
 * selected by `section_flags`, laid out exactly per dsptap_format.h). `out` must
 * be at least dsptap_record_bytes(section_flags) bytes.
 *
 * Returns:
 *    1  a NEW frame was captured (its counter is in the record header; the
 *       counter itself is not returned, because 0 is a valid counter value
 *       once per 16-bit wrap),
 *    0  no new frame since `last_counter` (caller should sleep and retry),
 *   -1  seqlock retries exhausted (record still written, DSPTAP_REC_TORN set).
 *
 * `frame_index` is stamped into the record header verbatim; caller manages it.
 */
int tap_snapshot(uint8_t* out, uint16_t section_flags,
                 uint32_t frame_index, uint16_t last_counter);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* DSPTAP_TAP_H */
