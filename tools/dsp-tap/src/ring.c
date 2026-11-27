/* ring.c — SPSC byte ring + SD writer thread. See ring.h.
 *
 * NO HEAP: the plugin links -nostartfiles (no crt0), so malloc/threadCreate
 * are unavailable — the ring buffer, control struct and the writer's stack are
 * all static (.bss), and the writer is a raw svcCreateThread thread (which
 * must call svcExitThread, never return). libctru's allocating helpers are
 * deliberately not used.
 *
 * FS discipline: while a capture runs, the WRITER thread is the only thread
 * touching the fs:USER session (record writes, periodic flushes, the arm-file
 * watch). The sampler must make no FS or other blocking IPC call while
 * sampling — a blocked sampler loses frames — so disarm is published as a
 * volatile flag it can poll for free.
 *
 * caesar (GPLv3).
 */
#include "ring.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include <3ds.h> /* svc*, FS_Archive, FSFILE_* */

/* The static pool. 4 MiB of .bss is free at load time: the loader zero-fills
 * the whole memblock (file_loader.c clears it once after allocation) and
 * bssSize is accounted into the plugin's exeSize, leaving ~0.9 MiB of the 5 MiB
 * region for code/rodata/data + the loader's own heap (which we don't use). */
static DspTapRing           g_ring;
static uint8_t              g_ring_buf[DSPTAP_RING_CAPACITY_BYTES] __attribute__((aligned(32)));
#define RING_STACK_BYTES    (32u * 1024u)
static uint8_t              g_writer_stack[RING_STACK_BYTES] __attribute__((aligned(8)));

/* ARM11 tick rate (libctru os.h SYSCLOCK_ARM11). svcGetSystemTick() runs at
 * exactly this; all writer timing below derives from it. */
#define TICKS_PER_SEC       268111856ull

/* Writer batching (issue #25): one flushed SD write per 2 ms drain was ~200
 * flushes/s. Now a write goes out only when >=64 KiB is readable, or when data
 * has been aging for 100 ms, and the card is flushed about once a second. */
#define WRITER_BATCH_BYTES  (64u * 1024u)
#define WRITER_MAX_CHUNK    (256u * 1024u)
#define WRITER_COALESCE_MS  100u
#define WRITER_FLUSH_SEC    1u
/* Arm-file watch cadence (also runs on the writer thread; see FS discipline). */
#define ARM_POLL_MS         250u
/* Sleep when there is nothing to do yet — keeps the tick-driven rules
 * above responsive without spinning. */
#define WRITER_WAKE_NS      (2ll * 1000ll * 1000ll)
/* ring_abandon's join bound: how long the writer may take to notice `stop`
 * before it is presumed stuck inside a file-system call (see ring.h). */
#define RING_ABANDON_JOIN_NS (300ll * 1000ll * 1000ll)
/* ring_close's join slice: how soon a close that is draining notices that the
 * title has started to exit. */
#define RING_CLOSE_SLICE_NS  (25ll * 1000ll * 1000ll)

static inline uint64_t ms_to_ticks(uint64_t ms) {
    return ms * TICKS_PER_SEC / 1000u;
}

struct DspTapRing {
    uint8_t*  buf;
    size_t    cap;      /* power of two */
    size_t    mask;     /* cap - 1 */

    /* Published indices. head = producer write position, tail = consumer read
     * position. Both are free-running (never wrapped); index into buf via &mask.
     * SPSC: producer owns head, consumer owns tail. */
    volatile uint32_t head;
    volatile uint32_t tail;

    volatile uint64_t drops;      /* bytes the producer could not enqueue */
    volatile uint32_t peak_used;  /* largest fill (bytes) seen at push time */
    volatile int      stop;       /* writer exits after draining when set */
    volatile int      abandon;    /* title exit: skip the drain, the tail is
                                   * lost and counted in drops (ring_abandon) */
    volatile int      disarm;     /* writer saw the arm file disappear */

    Handle     writer;            /* raw kernel thread (not libctru Thread) */

    /* SD file handle (libctru FS). */
    FS_Archive archive;           /* owned by main.c for the whole run */
    Handle     file;
    uint64_t   file_off;          /* next write offset in the file */
    volatile int io_error;        /* set by the writer, read by the sampler */

    const char* arm_watch;        /* NULL => autostart capture: never disarm */
};

/* DMB — make prior stores visible before publishing an index. On ARMv6K a
 * data memory barrier orders the buffer writes ahead of the head/tail store. */
static inline void dsptap_dmb(void) {
    __asm__ __volatile__("mcr p15, 0, %0, c7, c10, 5" : : "r"(0) : "memory");
}

/* Consumer side: how many contiguous bytes are available to read right now. */
static size_t ring_readable(DspTapRing* r) {
    uint32_t h = r->head;
    dsptap_dmb();
    return (size_t)(h - r->tail);
}

/* Exists? A plain open-for-read probe; the caller closes on success. VERIFY on
 * console: FSUSER_OpenFile on a missing path must return an error promptly. */
static int path_exists(FS_Archive archive, const char* path) {
    Handle fh;
    if (R_FAILED(FSUSER_OpenFile(&fh, archive, fsMakePath(PATH_ASCII, path),
                                 FS_OPEN_READ, 0)))
        return 0;
    FSFILE_Close(fh);
    return 1;
}

static int ring_file_write(DspTapRing* r, const void* p, size_t n, u32 fs_flags) {
    /* After a failed write nothing more is written: the next chunk would land
     * at the failed offset and shift every later record. The ring is still
     * drained by the callers so the producer never wedges. */
    if (r->io_error) return 0;
    u32 written = 0;
    Result rc = FSFILE_Write(r->file, &written, r->file_off, p, (u32)n, fs_flags);
    if (R_FAILED(rc) || written != n) {
        r->io_error = 1;
        return 0;
    }
    r->file_off += n;
    return 1;
}

static void writer_main(DspTapRing* r) {
    uint64_t last_write = svcGetSystemTick();
    uint64_t last_flush = last_write;
    uint64_t last_arm   = last_write;
    int      arm_misses = 0; /* consecutive polls that could not open the arm file */

    for (;;) {
        if (r->stop) break;

        uint64_t now = svcGetSystemTick();
        size_t avail = ring_readable(r);

        /* Batch: write on a full 64 KiB burst, or on any data older than the
         * 100 ms coalesce window. Chunk stays capped at 256 KiB and at the
         * contiguous run to the buffer end, and is written WITHOUT
         * FS_WRITE_FLUSH — the ~1/s FSFILE_Flush below replaces the old
         * per-chunk flush (~200 flushes/s at the 2 ms cadence). */
        if (avail >= WRITER_BATCH_BYTES ||
            (avail != 0 && now - last_write >= ms_to_ticks(WRITER_COALESCE_MS))) {
            uint32_t t = r->tail;
            size_t idx = (size_t)(t & r->mask);
            size_t contiguous = r->cap - idx;
            size_t chunk = avail;
            if (chunk > contiguous) chunk = contiguous;
            if (chunk > WRITER_MAX_CHUNK) chunk = WRITER_MAX_CHUNK;
            ring_file_write(r, r->buf + idx, chunk, 0);
            dsptap_dmb();
            r->tail = t + (uint32_t)chunk; /* on I/O error keep draining (see below) */
            /* A stop that arrived during the write: start no flush and no
             * arm-file poll, go straight to the stop handling below. */
            if (r->stop) break;
            now = svcGetSystemTick(); /* the write blocked: time the windows from its end */
            last_write = now;
            if (now - last_flush >= WRITER_FLUSH_SEC * TICKS_PER_SEC) {
                if (R_FAILED(FSFILE_Flush(r->file))) r->io_error = 1;
                last_flush = svcGetSystemTick();
            }
        } else {
            /* Nothing worth a write yet — wait for the producer, waking
             * periodically so the tick-driven rules above stay live. */
            svcSleepThread(WRITER_WAKE_NS);
        }

        /* Arm-file watchdog. The sampler may make NO FS call while capturing,
         * so this thread — already the FS owner during a capture — is the only
         * place the arm file can be watched; disappearance publishes r->disarm
         * for the sampler's per-frame poll. */
        if (r->arm_watch && now - last_arm >= ms_to_ticks(ARM_POLL_MS)) {
            last_arm = now;
            /* Two misses in a row (half a second) before calling it gone: an
             * open can fail for a transient reason, and a false disarm ends
             * the capture and parks the plugin in wait-release. */
            if (path_exists(r->archive, r->arm_watch)) arm_misses = 0;
            else if (++arm_misses >= 2) r->disarm = 1;
        }
    }

    /* Stop requested. On a title exit (abandon) the drain is skipped, or cut
     * short at the next chunk if it had begun — it is card-speed work and the
     * game sits parked in its exit call — and the bytes still in the ring are
     * counted as dropped so the run summary stays honest; nobody flushes or
     * closes the file after an abandon (see ring.h). On every other stop,
     * drain everything left (the final FSFILE_Flush happens in
     * ring_close, just before FSFILE_Close). On I/O error, keep draining the
     * ring so the producer never wedges, but stop writing; the run summary
     * reports io_error. */
    for (;;) {
        /* Tested before every chunk: an abandon can arrive while a normal
         * stop is already draining (ring_close gives up when the title starts
         * to exit). */
        dsptap_dmb();      /* pairs with the barriers around the flag stores */
        if (r->abandon) {
            r->drops += (uint64_t)ring_readable(r);
            break;
        }
        size_t avail = ring_readable(r);
        if (avail == 0) break;
        uint32_t t = r->tail;
        size_t idx = (size_t)(t & r->mask);
        size_t contiguous = r->cap - idx;
        size_t chunk = avail < contiguous ? avail : contiguous;
        if (chunk > WRITER_MAX_CHUNK) chunk = WRITER_MAX_CHUNK;
        ring_file_write(r, r->buf + idx, chunk, 0);
        dsptap_dmb();
        r->tail = t + (uint32_t)chunk;
    }
}

/* svcCreateThread targets must exit explicitly — a return would run off the
 * end of the stack. */
static void writer_thread_entry(void* arg) {
    (void)arg;
    writer_main(&g_ring);
    svcExitThread();
}

DspTapRing* ring_open(FS_Archive archive,
                      const char* out_path, const char* arm_watch_path,
                      const void* file_header, size_t file_header_bytes,
                      size_t capacity_bytes, int32_t writer_priority) {
    DspTapRing* r = &g_ring;
    /* Fresh control state every capture: indices, drops, peak, flags.
     * Safe because a ring_close that returned 0 joined the previous writer,
     * so nothing references the old state (and the writer's static stack is
     * dead and reusable). After a ring_close that returned 1, or a
     * ring_abandon, the ring is never reopened. */
    memset(r, 0, sizeof(*r));

    if (capacity_bytes > DSPTAP_RING_CAPACITY_BYTES) capacity_bytes = DSPTAP_RING_CAPACITY_BYTES;
    size_t cap = 4096;
    while (cap < capacity_bytes) cap <<= 1; /* the pool itself is a power of two */

    r->cap  = cap;
    r->mask = cap - 1;
    r->buf  = g_ring_buf;
    r->archive  = archive;      /* main.c owns its lifetime (whole run) */
    r->arm_watch = arm_watch_path; /* NULL => autostart: stop on cap only */

    /* (Re)create the dump file — one file per capture. This runs on the sampler
     * thread BEFORE the writer is spawned, so the FS session is still used by
     * one thread at a time. */
    FS_Path path = fsMakePath(PATH_ASCII, out_path);
    FSUSER_DeleteFile(r->archive, path); /* truncate any prior dump; ignore "missing" */
    /* FS_OPEN_CREATE makes the file if absent; the delete above guarantees a fresh
     * zero-length file. The parent dir /luma/plugins/<TitleID>/ exists (the loader
     * created it to find the .3gx), so no directory creation needed. */
    if (R_FAILED(FSUSER_OpenFile(&r->file, r->archive, path, FS_OPEN_WRITE | FS_OPEN_CREATE, 0))) {
        return NULL;
    }
    /* FS_OPEN_CREATE does not truncate, and the delete above may have failed
     * (its result is ignored on purpose: "missing" is the normal case). Cut
     * the file to zero so an older, longer dump cannot leave its tail behind.
     * A failure here is not fatal; the header below still starts at 0. */
    FSFILE_SetSize(r->file, 0);
    r->file_off = 0;
    if (!ring_file_write(r, file_header, file_header_bytes, FS_WRITE_FLUSH)) {
        FSFILE_Close(r->file);
        r->file = 0;
        return NULL;
    }

    /* Writer thread at the priority the caller chose (see ring.h): below the
     * game's threads, so a slow SD card costs the ring some fill and never the
     * game any time. It is NOT derived from the calling thread any more: the
     * sampler that calls this now runs above the game (main.c). */
    if (R_FAILED(svcCreateThread(&r->writer, writer_thread_entry, 0,
                                 (u32*)(g_writer_stack + sizeof(g_writer_stack)),
                                 writer_priority, -1))) {
        FSFILE_Close(r->file);
        r->file = 0;
        return NULL;
    }
    return r;
}

int ring_push(DspTapRing* r, const void* bytes, size_t n) {
    uint32_t h = r->head;
    uint32_t t = r->tail;
    dsptap_dmb();
    size_t used = (size_t)(h - t);
    if (used + n > r->cap) {
        r->drops += n; /* record dropped — never block the audio-critical thread */
        return 0;
    }
    uint32_t fill = (uint32_t)(used + n);
    if (fill > r->peak_used) r->peak_used = fill; /* producer-owned stat */
    size_t idx = (size_t)(h & r->mask);
    size_t contiguous = r->cap - idx;
    if (n <= contiguous) {
        memcpy(r->buf + idx, bytes, n);
    } else {
        memcpy(r->buf + idx, bytes, contiguous);
        memcpy(r->buf, (const uint8_t*)bytes + contiguous, n - contiguous);
    }
    dsptap_dmb();
    r->head = h + (uint32_t)n;
    return 1;
}

uint64_t ring_drops(const DspTapRing* r)      { return r->drops; }
uint32_t ring_peak_used(const DspTapRing* r)  { return r->peak_used; }
int      ring_disarm_seen(const DspTapRing* r){ return r->disarm; }
int      ring_io_error(const DspTapRing* r)   { return r->io_error; }
uint64_t ring_file_bytes(const DspTapRing* r) { return r->file_off; }

/* The abandon half shared by ring_abandon and a ring_close that gave up: tell
 * the writer to drop what it holds and wait a bounded time for it to leave.
 * The writer starts no further file-system call once it sees the stop; one
 * already under way cannot be recalled. */
static void abandon_and_join(DspTapRing* r) {
    r->abandon = 1;
    dsptap_dmb();          /* the writer must not see stop without abandon */
    r->stop = 1;
    dsptap_dmb();
    /* Compare with 0, not R_SUCCEEDED: the kernel's timeout result is a
     * non-negative code, so a timed-out join would pass for a finished one. */
    if (svcWaitSynchronization(r->writer, RING_ABANDON_JOIN_NS) == 0) {
        svcCloseHandle(r->writer);
        r->writer = 0;
    }
    /* On a join timeout the writer is inside a file-system call and nothing
     * more can be done here: its handle and the file are left to the kernel,
     * which closes them with the process. That writer is still a plugin
     * thread; see ring.h for what that means. */
}

int ring_close(DspTapRing* r, int (*give_up)(void)) {
    if (!r) return 0;
    r->stop = 1;
    /* Join in short slices so a title exit that arrives while the writer
     * drains is acted on within one slice instead of after the whole drain. */
    for (;;) {
        Result rc = svcWaitSynchronization(r->writer, RING_CLOSE_SLICE_NS);
        if (rc == 0) break;            /* the writer has exited */
        /* A non-negative result is the kernel's timeout code: still draining.
         * A negative one is a wait that failed outright, which leaves no way
         * to know the writer is gone: treat the ring as abandoned rather than
         * report a join that did not happen. */
        if (R_FAILED(rc) || (give_up && give_up())) {
            abandon_and_join(r);
            return 1;
        }
    }
    svcCloseHandle(r->writer);
    r->writer = 0;
    /* The flush is card-speed work too: skip it, and the close, if the title
     * started to exit as the drain finished. Nothing was dropped on this path
     * (the writer drained everything); the file is simply left to the kernel
     * like an abandoned one. */
    if (give_up && give_up()) return 1;
    /* One flush before close so everything the writer drained is on the card
     * even if the process dies right after. */
    if (R_FAILED(FSFILE_Flush(r->file))) r->io_error = 1;
    FSFILE_Close(r->file);
    r->file = 0;
    /* The archive is deliberately NOT closed: main.c owns it for the whole
     * run, so the next ring_open reuses it without stacking sessions. */
    return 0;
}

/* The title is exiting: stop NOW, with none of ring_close's card-speed work
 * (the whole contract is in ring.h). */
void ring_abandon(DspTapRing* r) {
    if (!r) return;
    abandon_and_join(r);
}
