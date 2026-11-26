/* ring.h — a single-producer / single-consumer byte ring that decouples the
 * per-frame DSP snapshot (fast, must fit the ~4.889 ms audio frame) from the
 * SD-card write (slow, bursty, must NEVER block the game's audio thread).
 *
 * Producer = the sampler thread (tap.c): copies one DspTapFrameRecord (~5 KB)
 * into the ring each frame. If the ring is full (SD stalled), it drops the
 * record and flags the NEXT one — it never blocks.
 * Consumer = the writer thread (ring.c): drains batched contiguous chunks to
 * the open dump file, and — because the sampler may make NO FS call while
 * capturing — is also the only place the arm file is watched for disarm.
 *
 * Lock-free SPSC via two atomically-published indices; on ARMv6K a plain
 * volatile head/tail with a DMB is sufficient (documented in ring.c).
 *
 * REUSE: the ring is one static object and now survives open/close/open across
 * repeated captures. ring_close joins the writer thread before returning, so by
 * the next ring_open the previous writer (and its static stack) is dead and
 * reusable; ring_open's memset restores a clean control state.
 *
 * caesar (GPLv3). UNTESTED without devkitARM + a live console.
 */
#ifndef DSPTAP_RING_H
#define DSPTAP_RING_H

#include <stddef.h>
#include <stdint.h>

#include <3ds.h> /* FS_Archive */

#ifdef __cplusplus
extern "C" {
#endif

typedef struct DspTapRing DspTapRing;

/* The ring pool is STATIC (4 MiB of .bss): the plugin links with -nostartfiles
 * (no crt0 -> no heap), so malloc-backed allocation is unavailable and a fixed
 * pool is the honest shape. A request above this is clamped to it. */
#define DSPTAP_RING_CAPACITY_BYTES (4u * 1024u * 1024u)

/* Prepare the static ring (capacity clamped to DSPTAP_RING_CAPACITY_BYTES) and
 * start a writer thread that appends drained bytes to `out_path` on the SD card.
 * `archive` is the plugin-wide sdmc archive main.c owns for the whole run (the
 * ring never opens/closes it — one archive session, no stacking per capture).
 * `arm_watch_path` (or NULL): when given, the writer thread checks this path
 * every >=250 ms between writes and flags disarm once it disappears — this is
 * how a capture is stopped from outside while the sampler stays FS-free. NULL
 * means an autostart capture that stops only on its record cap.
 * `file_header_bytes`/`file_header` are written first (flushed), before any
 * records. `writer_priority` is the kernel priority of the writer thread: the
 * caller passes one BELOW the game's own threads (a higher number), because SD
 * writing must wait for the game, never the other way round. Returns NULL on
 * failure. */
DspTapRing* ring_open(FS_Archive archive,
                      const char* out_path, const char* arm_watch_path,
                      const void* file_header, size_t file_header_bytes,
                      size_t capacity_bytes, int32_t writer_priority);

/* Producer: try to enqueue `n` contiguous bytes. Returns 1 on success, 0 if the
 * ring lacks room (record dropped — caller sets DSPTAP_REC_DROP_BEFORE on the
 * next record). Never blocks. */
int ring_push(DspTapRing* r, const void* bytes, size_t n);

/* How many bytes the producer has failed to enqueue so far (dropped records
 * cause). Cheap to poll for the run summary. */
uint64_t ring_drops(const DspTapRing* r);

/* Largest ring fill (bytes) the producer saw at push time — how close the SD
 * drain came to overtaking the sampler. */
uint32_t ring_peak_used(const DspTapRing* r);

/* 1 once the writer thread saw the arm file disappear (poll from the sampler
 * loop; a volatile read, no FS). */
int ring_disarm_seen(const DspTapRing* r);

/* 1 if any FS write/flush on this capture failed (io_error in the run summary). */
int ring_io_error(const DspTapRing* r);

/* Signal the writer to flush the remainder and stop, join it, flush + close the
 * file. The archive is NOT closed (main.c owns it). The static control struct
 * stays valid (next ring_open memsets it) so the accessors above remain
 * callable on the returned pointer after ring_close. */
void ring_close(DspTapRing* r);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* DSPTAP_RING_H */
