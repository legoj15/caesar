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
 * REUSE: the ring is one static object and survives open/close/open across
 * repeated captures. A ring_close that returns 0 has joined the writer thread,
 * so by the next ring_open the previous writer (and its static stack) is dead
 * and reusable; ring_open's memset restores a clean control state. A ring that
 * was abandoned (ring_abandon, or a ring_close that returned 1) is finished
 * and must not be reopened.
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

/* Bytes of the capture that will not be in the file: what the producer could
 * not enqueue (the ring was full), plus what was still in the ring when it was
 * abandoned. Cheap to poll for the run summary. After an abandon whose join
 * timed out (see ring_abandon) the abandoned part may not be counted yet. */
uint64_t ring_drops(const DspTapRing* r);

/* Largest ring fill (bytes) the producer saw at push time — how close the SD
 * drain came to overtaking the sampler. */
uint32_t ring_peak_used(const DspTapRing* r);

/* 1 once the writer thread saw the arm file disappear (poll from the sampler
 * loop; a volatile read, no FS). */
int ring_disarm_seen(const DspTapRing* r);

/* 1 if any FS write/flush on this capture failed (io_error in the run summary). */
int ring_io_error(const DspTapRing* r);

/* Bytes handed to the file so far, file header included. After a close this
 * is the file's size; after an abandon it is what the file holds provided the
 * kernel's close of a dying process's handle commits the unflushed part. */
uint64_t ring_file_bytes(const DspTapRing* r);

/* Signal the writer to drain the remainder and stop, join it, flush + close
 * the file. The archive is NOT closed (main.c owns it). Returns 0 when it did
 * all of that.
 *
 * The drain and the flush run at SD-card speed, so the join is taken in short
 * slices and `give_up` (may be NULL) is asked between them and once more
 * before the flush: once it returns nonzero the close stops there and returns
 * 1. If the writer was still draining it is abandoned as ring_abandon (below)
 * does; if it had finished, nothing was lost and only the flush and the close
 * are left to the kernel. Either way the file may end part-way through a
 * record. A wait on the writer that fails outright is handled the same way.
 * Only a flush already under way cannot be given up. main.c passes the
 * loader's exit test, so a title that starts to exit while an ordinary stop
 * is still draining is not held up by it.
 *
 * The static control struct stays valid (next ring_open memsets it) so the
 * accessors above remain callable on the returned pointer afterwards. */
int ring_close(DspTapRing* r, int (*give_up)(void));

/* The title is exiting: stop the writer NOW. Sets the abandon flag and stop,
 * then joins the writer for at most 300 ms. Returns WITHOUT flushing or
 * closing the file — both are card-speed operations, and on a title exit the
 * game sits parked in its exit call until the plugin answers the loader; what
 * the writer's one-per-second flush already put on the card stays there, and
 * the kernel closes the process's handles when it ends. The bytes still in
 * the ring are counted in drops, so the run summary stays honest.
 *
 * If the join times out the writer is stuck inside a file-system call and
 * nothing more can be done: the handle is left alone, and the writer is still
 * a live plugin thread. The caller goes on to answer the loader regardless
 * (holding the game in its exit call any longer is the worse risk), so if the
 * loader unmaps the plugin before that call returns, the writer faults. That
 * needs a single write or flush to stall for longer than the join plus the
 * loader's wait for the process; it is the one exit the plugin cannot make
 * safe.
 *
 * After ring_abandon (or a ring_close that returned 1) the ring is finished:
 * the writer may still be alive on its static stack, so ring_open must not be
 * called again. The plugin only abandons on its way out. The control struct
 * stays valid, so the stats accessors above are safe to call. */
void ring_abandon(DspTapRing* r);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* DSPTAP_RING_H */
