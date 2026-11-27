/* main.c — Luma 3GX DSP-tap plugin entrypoint.
 *
 * A headless, per-title (MiiPlaza) 3GX plugin. It runs INSIDE the game process,
 * reads the live DSP audio shared memory each ~4.889 ms frame, and streams a
 * tear-free per-voice + DspConfiguration snapshot to an SD ring/file that the
 * PC-side replay reader (route-b) consumes.
 *
 * ABI — VERIFIED against upstream Luma3DS (sysmodules/rosalina/include/plugin/
 * plgldr.h, source/plugin/file_loader.c, source/plugin/pluginLoader.s, master
 * 2026-09), not assumed:
 *   - The loader reserves a 0x07000000-placed memblock (memoryblock.c: requested
 *     base 0x07000000, LINEAR) in the game's address space, writes the
 *     0x100-byte PluginHeader at 0x07000000 and the plugin segments at
 *     0x07000100 (file_loader.c: Read_3gx_LoadSegments(dst = memblock +
 *     sizeof(PluginHeader))), then patches the game's entry instruction to
 *     `blx 0x07000100` (pluginLoader.s: `ldr r5, =0x07000100; blx r5`).
 *     The entry ADDRESS IS HARDCODED — the ELF entry symbol only has to agree
 *     so 3gxtool accepts the file — so `_start` must be the first byte of
 *     .text (pinned via the .text.start section in 3gx.ld).
 *   - The entry call runs on the GAME's main thread BEFORE the game's own
 *     main(): it must start our sampler thread and RETURN immediately, or the
 *     game never boots. (The scaffold's never-returning entry was wrong.)
 *   - Because we share the game's address space and MiiPlaza has DSP access in
 *     its exheader, DSP RAM is mapped at 0x1FF00000 and we read it directly
 *     (dsp_regions.h) — no dsp::DSP session, no dspInit (which would unload the
 *     running firmware and kill audio).
 *
 * NO CRT0: the plugin links with -nostartfiles, so no libctru runtime init
 * runs — in particular there is NO heap. Everything here uses static storage
 * and raw svc calls (svcCreateThread with static stacks, svcSleepThread); the
 * libctru helpers that allocate (threadCreate, malloc) must not be used.
 *
 * CONTROL MODEL (issue #25, first on-console run): capture does NOT start at
 * boot. srv+fs come up first so the breadcrumb log (diag.c) exists before the
 * probe; the probe then WAITS for the game to load the DSP firmware (up to
 * DSPTAP_PROBE_TIMEOUT_MS). Afterwards the sampler idles, starts a capture
 * when /luma/staging/dsptap.arm appears (or immediately, once, when the
 * dsptap.autostart marker exists), and stops it on arm-file removal, the
 * record cap, config[0], or the title exiting (the loader's exit event; see
 * the exit protocol note above loader_wants_out). Every transition leaves a
 * line in dsptap.log. The PC-side validator is dsptap_inspect.py.
 *
 * This is a barebones 3GX (NOT CTRPluginFramework) — see DSP-TAP-DESIGN.md for
 * the license verdict. It links libctru only (permissive, GPL-compatible).
 *
 * caesar (GPLv3).
 */
#include <stdint.h>
#include <string.h>
#include <3ds.h>

#include "dsptap_format.h"
#include "diag.h"
#include "ring.h"
#include "tap.h"

/* ------------------------------------------------------------------------- */
/* Route-a dependency: whether to copy the final stereo mix.                  */
/*                                                                            */
/* The concurrent dsp_oracle commit-2 route-a spike ANSWERED YES (2026-07-16: */
/* the real firmware writes the final mix back to ARM11-visible memory;       */
/* final_region_peak == btdmp_peak at every amplitude). The capture stays     */
/* opt-in so the first bring-up can A/B the tap's own overhead (queue item 5: */
/* dumper-on vs dumper-off analog captures must match). Flip with             */
/* -DDSPTAP_CAPTURE_FINAL_SAMPLES=1.                                          */
/* ------------------------------------------------------------------------- */
#ifndef DSPTAP_CAPTURE_FINAL_SAMPLES
#define DSPTAP_CAPTURE_FINAL_SAMPLES 0
#endif

/* Capture caps and probe patience — Makefile overrides (see README). */
#ifndef DSPTAP_MAX_SECONDS
#define DSPTAP_MAX_SECONDS 90
#endif
#ifndef DSPTAP_AUTOSTART_SECONDS
#define DSPTAP_AUTOSTART_SECONDS 20
#endif

/* PluginHeader as the loader fills it — mapped at a fixed address (verified
 * byte-for-byte against plgldr.h; _Static_assert'd on the size below). */
typedef struct {
    uint32_t magic;            /* '3GX$' == 0x24584733 */
    uint32_t version;
    uint32_t heapVA;           /* loader fills 0x06000000 (its heap, not ours) */
    uint32_t heapSize;
    uint32_t exeSize;
    uint32_t isDefaultPlugin;
    int32_t* plgldrEvent;
    int32_t* plgldrReply;
    uint8_t  notifyHomeEvent;
    uint8_t  padding[7];
    uint64_t waitForReplyTimeout;
    uint32_t reserved[20];
    uint32_t config[32];       /* plugin-config values (via plg:ldr params) */
} PluginHeader;

_Static_assert(sizeof(PluginHeader) == 0x100, "PluginHeader must match the loader's 0x100-byte layout");

#define PLUGIN_HEADER_VADDR 0x07000000u
#define PLUGIN_HEADER_MAGIC 0x24584733u

/* The game main thread's priority, read in _start (which runs on it). The
 * sampler is created above it and the SD writer below it; see _start. */
static s32 g_main_prio = 0x30;
#define LOWEST_THREAD_PRIO 0x3F
/* System ticks per audio frame: 268111856 ticks/s x 160 samples / 32728 Hz. */
#define TICKS_PER_FRAME 1310740ull

/* crt0 normally provides this (the APT-injected service list for 3DSX
 * homebrew); -nostartfiles means we must. NULL makes libctru's envGetHandle
 * resolve nothing, so every service session goes through our own srvInit()
 * below — exactly what an in-game plugin wants. */
void* __service_ptr = NULL;

/* Tuning constants. */
#define DUMP_PATH          "/luma/plugins/0004001000021800/dsptap.bin"
#define AUTOSTART_PATH     "/luma/plugins/0004001000021800/dsptap.autostart"
/* /luma/staging/ is the one folder the n3ds-mcp file service can both write
 * AND delete in — exactly what an arm file needs (create to start, delete to
 * stop), which is why the arm signal does not live next to the plugin. */
#define ARM_PATH           "/luma/staging/dsptap.arm"
#define RING_CAPACITY      DSPTAP_RING_CAPACITY_BYTES /* 4 MiB, see ring.h */
#define POLL_INTERVAL_NS   (1000ull * 1000ull)        /* 1 ms poll; frame is ~4.889 ms */
#define CONTROL_POLL_NS    (250ll * 1000ll * 1000ll)  /* 250 ms idle/release poll */
#define SAMPLER_STACK_BYTES (16u * 1024u)

/* Record cap for a capture of S seconds: frames = S * sample_rate / samples
 * per frame, rounded up (32728/160 frames per second). */
#define CAP_RECORDS(S) \
    ((uint32_t)(((uint64_t)(S) * DSPTAP_NATIVE_SAMPLE_RATE + DSPTAP_SAMPLES_PER_FRAME - 1u) / \
                DSPTAP_SAMPLES_PER_FRAME))

/* The plugin-wide sdmc archive: opened once after fsInit, closed just before
 * fsExit. diag, the dump file and the arm-file probes all share it, so the
 * ring can open/close per capture without stacking archive sessions. */
static FS_Archive g_arch;

/* The loader's exit protocol (Luma3DS rosalina: plgldr.h for the values,
 * plgloader.c PluginLoader__HandleKernelEvent / PLG__WaitForReply /
 * WaitForProcessTerminated for the sequence). When the game calls
 * svcExitProcess, a kernel hook parks that game thread and notifies the
 * loader, which then, on its single service thread:
 *   1. stores PLG_ABOUT_TO_EXIT (4) in *plgldrEvent; no wake-up is sent, the
 *      plugin polls for it (that is loader_wants_out below);
 *   2. stores PLG_WAIT (-1) in *plgldrReply and waits on its own address
 *      arbiter, at the address plgldrReply: if the word is still below
 *      PLG_OK (0) it sleeps until that address is signalled or until
 *      waitForReplyTimeout — read from the plugin's mapped header at that
 *      moment — runs out;
 *   3. starts a background task that polls the game process for up to 2.5 s
 *      and then unmaps the plugin's memory whether or not the process has
 *      ended;
 *   4. releases the parked game thread, whose exit then proceeds.
 *
 * The game is therefore parked INSIDE its own exit call until the plugin
 * answers or the timeout runs out, so the answer must be quick: on a reboot
 * the system's process manager gives every process about 3 s to exit and then
 * force-terminates it, and a force-terminate that lands on a process parked
 * in its exit call hangs the whole console. The answer, sent by
 * plugin_shutdown below as the sampler's last act: write PLG_OK (0) to
 * *plgldrReply, then
 * svcArbitrateAddress(arbiter, (u32)plgldrReply, ARBITRATION_SIGNAL, 1, 0),
 * then exit the thread — once the loader is answered the unmap of step 3 can
 * land at any moment, so nothing may run after the signal but the return to
 * sampler_thread_entry and its svcExitThread.
 *
 * The arbiter handle comes from the loader's `plg:ldr` port, command 9.
 * `plg:ldr` is a kernel NAMED port: it must be opened with svcConnectToPort —
 * srvGetServiceHandle is wrong here, the service manager does not know the
 * name and that call waits forever. The port accepts ONE session at a time
 * and other tools use it, so the connection is closed as soon as its reply is
 * read and only the arbiter handle is kept (g_loader_arbiter). The request is
 * made once at start-up, before any capture.
 *
 * waitForReplyTimeout is set to 500 ms in plugin_main. It is only the
 * fallback for a plugin that could not get the arbiter or cannot answer — the
 * longest the plugin can hold up the game's exit. The unmap comes up to 2.5 s
 * after the answer, or earlier if the process ends first, so the event is a
 * stop condition for every loop and every join the plugin has: the sampler
 * shuts down, answers, and exits, and the unmap then finds no plugin thread
 * running. The one exception is a capture's writer stuck inside a single
 * file-system call for longer than ring_abandon waits: it is left behind and
 * the loader is answered anyway (ring.h says why).
 *
 * PLG_ABOUT_TO_SWAP is deliberately NOT a stop condition: with
 * SwapNotNeeded: true in the plgInfo the loader never posts event 3 to this
 * plugin, and if it ever did, exiting would be wrong — the loader resumes a
 * swapped plugin, it does not restart a thread that exited. EventsSelfManaged
 * must stay false, or the loader posts no events at all (the plgInfo comment
 * has the detail). */
#define PLG_OK            0
#define PLG_ABOUT_TO_EXIT 4
#define LOADER_REPLY_TIMEOUT_NS (500ull * 1000ull * 1000ull)

/* The loader's address arbiter, taken once at start-up (see the protocol
 * above); 0 = none, and the plugin then cannot answer the loader's reply
 * wait. */
static Handle g_loader_arbiter = 0;

static int loader_wants_out(void) {
    const PluginHeader* h = (const PluginHeader*)PLUGIN_HEADER_VADDR;
    if (!h->plgldrEvent) return 0;
    int32_t ev = *(volatile const int32_t*)h->plgldrEvent;
    return ev == PLG_ABOUT_TO_EXIT;
}

/* Stop conditions shared by every loop: config[0] nonzero (set via plg:ldr
 * SetPluginLoadParameters — n3ds-mcp can toggle it without a rebuild), or the
 * loader announcing that the title is going away. */
static int should_stop(const PluginHeader* h) {
    return (h && h->config[0] != 0) || loader_wants_out();
}

/* The idle loops' wait: one control interval (250 ms), slept as ten 25 ms
 * slices so a stop condition is acted on within one slice. An exiting title
 * may be gone a moment after the loader's event, and the plugin has to be out
 * before the unmap. Returns nonzero when a stop condition arrived. */
#define STOP_POLL_NS (25ll * 1000ll * 1000ll)
static int idle_wait(const PluginHeader* h) {
    for (int64_t slept = 0; slept < CONTROL_POLL_NS; slept += STOP_POLL_NS) {
        if (should_stop(h)) return 1;
        svcSleepThread(STOP_POLL_NS);
    }
    return should_stop(h);
}

/* Fill the file header from the compile-time geometry + route-a section set. */
static void build_file_header(DspTapFileHeader* fh, uint16_t section_flags) {
    memset(fh, 0, sizeof(*fh));
    fh->magic[0] = DSPTAP_MAGIC0; fh->magic[1] = DSPTAP_MAGIC1;
    fh->magic[2] = DSPTAP_MAGIC2; fh->magic[3] = DSPTAP_MAGIC3;
    fh->magic[4] = DSPTAP_MAGIC4; fh->magic[5] = DSPTAP_MAGIC5;
    fh->magic[6] = DSPTAP_MAGIC6; fh->magic[7] = DSPTAP_MAGIC7;
    fh->format_version      = (uint16_t)DSPTAP_FORMAT_VERSION;
    fh->header_bytes        = (uint16_t)sizeof(DspTapFileHeader);
    fh->record_bytes        = dsptap_record_bytes(section_flags);
    fh->title_id            = DSPTAP_MIIPLAZA_TITLE_ID;
    fh->firmware_sha_prefix = DSPTAP_MIIPLAZA_DSPFIRM_SHA_PREFIX;
    fh->native_sample_rate  = DSPTAP_NATIVE_SAMPLE_RATE;
    fh->samples_per_frame   = (uint16_t)DSPTAP_SAMPLES_PER_FRAME;
    fh->source_config_stride = (uint16_t)DSPTAP_SOURCE_CONFIG_STRIDE;
    fh->num_sources         = (uint16_t)DSPTAP_NUM_SOURCES;
    fh->dsp_config_bytes    = (uint16_t)DSPTAP_DSP_CONFIG_BYTES;
    fh->source_status_stride = (uint16_t)DSPTAP_SOURCE_STATUS_STRIDE;
    fh->section_flags       = section_flags;
    fh->start_tick          = svcGetSystemTick();
    fh->tap_version         = 0; /* filled by the build with a git hash; 0 for now */
}

/* Exists? A plain open-for-read probe on our own archive/session. Only ever
 * called when the sampler is NOT capturing (idle / wait-release / autostart
 * check / before ring_open) — during a capture the writer thread owns the FS
 * and watches the arm file itself (ring.c). */
static int fs_file_exists(const char* path) {
    Handle fh;
    if (R_FAILED(FSUSER_OpenFile(&fh, g_arch, fsMakePath(PATH_ASCII, path),
                                 FS_OPEN_READ, 0)))
        return 0;
    FSFILE_Close(fh);
    return 1;
}

/* One capture: open the dump, sample until a stop condition, close, log.
 *
 * `watch_arm`: 1 = the writer thread watches ARM_PATH and the sampler stops on
 * its disappearance (an armed capture); 0 = autostart capture, cap only.
 *
 * NO FS or other blocking IPC from the sampling loop itself: disarm arrives as
 * the ring's volatile flag, config[0] and the loader's event word are plain
 * memory reads, and the dump's
 * FS traffic all belongs to the writer thread.
 */
static void run_capture(const PluginHeader* ph, uint16_t section_flags,
                        const char* reason, uint32_t cap_records, int watch_arm) {
    DiagMsg m;

    /* A stop condition already standing (a title exit that landed between
     * captures, or config[0]) must not open a capture: ring_open would delete
     * the previous dump and start a writer only to stop it at once. */
    if (should_stop(ph)) return;

    /* Log the state change BEFORE touching the FS, so even a failed open is
     * bracketed (capture start ... capture stop reason=openfail). */
    diag_reset(&m);
    diag_str(&m, "capture start reason=");
    diag_str(&m, reason);
    diag_msg(&m);

    DspTapFileHeader fh;
    build_file_header(&fh, section_flags);
    /* The writer goes one step below the game's main thread (clamped to the
     * lowest priority there is). */
    s32 writer_prio = g_main_prio + 1;
    if (writer_prio > LOWEST_THREAD_PRIO) writer_prio = LOWEST_THREAD_PRIO;
    DspTapRing* ring = ring_open(g_arch, DUMP_PATH, watch_arm ? ARM_PATH : NULL,
                                 &fh, sizeof(fh), RING_CAPACITY, writer_prio);
    if (!ring) {
        diag_reset(&m);
        diag_str(&m, "capture stop reason=openfail records=0 missed=0 rebases=0 torn=0"
                     " drop_bytes=0 ring_peak=0 io_error=0");
        diag_msg(&m);
        return;
    }

    const uint32_t rec_bytes = fh.record_bytes;
    /* One reusable record staging buffer (max record is ~5.7 KiB). */
    /* aligned(8): the record header is written through a struct pointer and
     * holds a u64. */
    static uint8_t rec[sizeof(DspTapFrameRecord) +
                       DSPTAP_SOURCE_CONFIG_BYTES + DSPTAP_DSP_CONFIG_BYTES +
                       DSPTAP_SOURCE_STATUS_BYTES + DSPTAP_FINAL_SAMPLES_BYTES]
        __attribute__((aligned(8)));

    uint32_t frame_index = 0;      /* every frame seen, queued or not */
    uint32_t queued = 0;           /* frames that reached the ring = file records */
    uint32_t missed = 0, torn = 0, rebases = 0;
    /* Tick of the previous recorded frame; seeded at the baseline read below,
     * so even the first record's counter step is tested against elapsed time. */
    uint64_t last_tick = svcGetSystemTick();
    /* Baseline = the counter as it stands at capture start, so the first
     * recorded frame is simply the next one the game produces (a zero baseline
     * could wait out half the counter's wrap window before looking "newer"). */
    uint16_t last_counter = tap_current_counter();
    int pending_drop = 0;
    int stop_config = 0;
    int stop_title = 0;

    while (frame_index < cap_records) {
        if (should_stop(ph)) {
            /* The title's exit wins when both are set: it bounds the stop. */
            if (loader_wants_out()) stop_title = 1;
            else stop_config = 1;
            break;
        }
        if (watch_arm && ring_disarm_seen(ring)) break;
        int r = tap_snapshot(rec, section_flags, frame_index, last_counter);
        if (r == 0) {
            /* No new frame yet — sleep a sub-frame slice and poll again. */
            svcSleepThread(POLL_INTERVAL_NS);
            continue;
        }
        DspTapFrameRecord* rr = (DspTapFrameRecord*)rec;
        /* 16-bit wrapping delta from the previous RECORDED frame: 1 = adjacent,
         * >1 = the sampler missed (delta - 1) frames in between. A step that
         * goes backwards, or that the elapsed time cannot explain, is the game
         * restarting its counter, not a loss: flag the record and count it on
         * its own (the same rule dsptap_inspect.py applies). */
        uint16_t delta = (uint16_t)(rr->dsp_frame_counter - last_counter);
        if (delta > 1u) {
            uint64_t by_time = (rr->tick - last_tick) / TICKS_PER_FRAME;
            if (delta >= 0x8000u || (uint64_t)delta > 2u * by_time + 8u) {
                rr->status |= DSPTAP_REC_REBASE;
                ++rebases;
            } else {
                missed += (uint32_t)(delta - 1u);
            }
        }
        last_tick = rr->tick;
        last_counter = rr->dsp_frame_counter;
        if (pending_drop) {
            rr->status |= DSPTAP_REC_DROP_BEFORE;
            pending_drop = 0;
        }
        if (r < 0) ++torn; /* seqlock retries exhausted (still recorded) */
        if (ring_push(ring, rec, rec_bytes)) {
            ++queued;
        } else {
            pending_drop = 1; /* mark the NEXT successfully-queued record */
        }
        ++frame_index;
    }

    /* Close first (joins the writer; drains + flushes the tail), then read the
     * final stats off the static control struct and log them. On a title exit
     * ring_abandon replaces the close: no drain, no flush, no close — all
     * card-speed work, and the game is parked in its exit call — so the
     * unflushed tail is lost and counted in drop_bytes. The re-check covers an
     * exit that arrived after the loop's break, and ring_close itself gives up
     * the same way if one arrives while it drains. */
    int abandoned = stop_title || loader_wants_out();
    if (abandoned) ring_abandon(ring);
    else abandoned = ring_close(ring, loader_wants_out);
    const char* stop_reason = abandoned ? "title"
                            : stop_config ? "config"
                            : (frame_index >= cap_records ? "cap" : "disarm");
    /* An abandoned capture's file holds only what the writer had handed over;
     * the rest of what was queued is in drop_bytes. */
    if (abandoned) {
        uint64_t in_file = ring_file_bytes(ring);
        queued = in_file > sizeof(fh) ? (uint32_t)((in_file - sizeof(fh)) / rec_bytes) : 0;
    }

    diag_reset(&m);
    diag_str(&m, "capture stop reason="); diag_str(&m, stop_reason);
    /* records = what is in the file (for reason=title: what was handed to it
     * before the abandon). A frame the ring refused shows up as a frame_index
     * gap in the dump and in drop_bytes, not here. */
    diag_str(&m, " records=");    diag_u32(&m, queued);
    diag_str(&m, " missed=");     diag_u32(&m, missed);
    diag_str(&m, " rebases=");    diag_u32(&m, rebases);
    diag_str(&m, " torn=");       diag_u32(&m, torn);
    diag_str(&m, " drop_bytes="); diag_u64(&m, ring_drops(ring));
    diag_str(&m, " ring_peak=");  diag_u32(&m, ring_peak_used(ring));
    diag_str(&m, " io_error=");   diag_u32(&m, ring_io_error(ring) ? 1u : 0u);
    diag_msg(&m);
}

/* Close everything the plugin opened — unless the title is exiting. On that
 * path nothing may run after the arbiter signal but the return to
 * sampler_thread_entry and its svcExitThread: the loader's unmap can land at
 * any moment once the plugin is answered. */
static void plugin_shutdown(void) {
    const PluginHeader* h = (const PluginHeader*)PLUGIN_HEADER_VADDR;
    if (loader_wants_out()) {
        /* The flushing write is the only evidence of how an exit went; keep
         * it ahead of the answer. No diag_close, FSUSER_CloseArchive, fsExit
         * or srvExit here: each is a blocking request to a service at a time
         * when the game is parked in its exit call waiting for the plugin,
         * and the kernel closes a dying process's handles itself. */
        diag_line("exit reason=title");
        if (h->plgldrReply) {
            *(volatile int32_t*)h->plgldrReply = PLG_OK;
            if (g_loader_arbiter)
                svcArbitrateAddress(g_loader_arbiter, (u32)h->plgldrReply,
                                    ARBITRATION_SIGNAL, 1, 0);
        }
        return;
    }
    diag_line("exit");
    diag_close();
    if (g_loader_arbiter) {
        svcCloseHandle(g_loader_arbiter);
        g_loader_arbiter = 0;
    }
    FSUSER_CloseArchive(g_arch);
    fsExit();
    srvExit();
}

static void plugin_main(void) {
    const PluginHeader* ph = (const PluginHeader*)PLUGIN_HEADER_VADDR;

    /* Shorten the loader's exit wait before anything else can go wrong: the
     * loader reads this from the mapped header at the moment it waits, and it
     * bounds how long the game stays parked in its exit call when the plugin
     * cannot answer (see the exit protocol note above loader_wants_out). */
    ((PluginHeader*)PLUGIN_HEADER_VADDR)->waitForReplyTimeout = LOADER_REPLY_TIMEOUT_NS;

    /* Our own additive service sessions — never touch the game's handles.
     * srvInit gives us the service broker; fsInit opens OUR fs:USER session on
     * top of it (no crt0 ran here, and the game's sessions are its own).
     *
     * BOTH come before the probe now: the breadcrumb log needs the FS session,
     * and the first probe line must already be on the card when the (possibly
     * minutes-long) wait for the game's DSP firmware begins. The loader ABI
     * note stands: srvInit() must precede fsInit() (HISTORY 2026-09-09). */
    if (R_FAILED(srvInit())) return;
    if (R_FAILED(fsInit())) { srvExit(); return; }
    if (R_FAILED(FSUSER_OpenArchive(&g_arch, ARCHIVE_SDMC,
                                    fsMakePath(PATH_EMPTY, "")))) {
        fsExit(); srvExit(); return;
    }

    uint16_t section_flags = (uint16_t)(DSPTAP_SECT_SOURCE_CONFIG |
                                        DSPTAP_SECT_DSP_CONFIG |
                                        DSPTAP_SECT_SOURCE_STATUS);
#if DSPTAP_CAPTURE_FINAL_SAMPLES
    section_flags |= DSPTAP_SECT_FINAL_SAMPLES;
#endif

    /* A failed log open must not stop the plugin: diag becomes a no-op. */
    diag_open(g_arch);

    DiagMsg m;
    diag_reset(&m);
    diag_str(&m, "start fmt=");  diag_u32(&m, DSPTAP_FORMAT_VERSION);
    diag_str(&m, " final=");     diag_u32(&m,
        (section_flags & DSPTAP_SECT_FINAL_SAMPLES) ? 1u : 0u);
    diag_str(&m, " rec_bytes="); diag_u32(&m, dsptap_record_bytes(section_flags));
    diag_msg(&m);

    /* Which priority the kernel actually gave the sampler (see _start). */
    s32 own_prio = -1;
    svcGetThreadPriority(&own_prio, CUR_THREAD_HANDLE);
    diag_reset(&m);
    diag_str(&m, "threads sampler_prio="); diag_u32(&m, (uint32_t)own_prio);
    diag_str(&m, " main_prio=");           diag_u32(&m, (uint32_t)g_main_prio);
    diag_msg(&m);

    /* The loader's address arbiter, for answering the exit protocol (see the
     * note above loader_wants_out). plg:ldr is a kernel named port that
     * accepts one session at a time and other tools use, so the connection is
     * closed as soon as its reply is read; only the arbiter handle is kept.
     * `loader connect` goes to the log first, so a hang inside the request is
     * visible as the log's last line. A failure is not fatal: the plugin
     * carries on without an arbiter, and the loader's wait falls back to its
     * 500 ms timeout. */
    diag_line("loader connect");
    Handle port = 0;
    Result rc = svcConnectToPort(&port, "plg:ldr");
    if (R_SUCCEEDED(rc)) {
        u32* cmdbuf = getThreadCommandBuffer();
        cmdbuf[0] = IPC_MakeHeader(9, 0, 0);
        rc = svcSendSyncRequest(port);
        if (R_SUCCEEDED(rc)) {
            /* cmdbuf[1] = result (0 = ok), cmdbuf[2] = the shared-handle
             * descriptor, cmdbuf[3] = the arbiter handle, valid in this
             * process. */
            if (cmdbuf[1] != 0) rc = (Result)cmdbuf[1];
            else if (cmdbuf[2] != IPC_Desc_SharedHandles(1)) rc = (Result)0xD9001830;
            else g_loader_arbiter = cmdbuf[3];
        }
        svcCloseHandle(port);
    }
    diag_reset(&m);
    if (g_loader_arbiter) {
        diag_str(&m, "loader arbiter=1");
    } else {
        diag_str(&m, "loader arbiter=0 rc=");
        diag_hex32(&m, (uint32_t)rc);
    }
    diag_msg(&m);

    /* Confirm the DSP region really is live before anything else — and WAIT:
     * at process entry the game has not loaded the DSP firmware yet, so the
     * counters stand still for a while (up to DSPTAP_PROBE_TIMEOUT_MS). */
    TapProbeInfo pi;
    tap_probe_read(&pi);
    diag_reset(&m);
    diag_str(&m, "probe wait c0="); diag_hex32(&m, pi.first_c0);
    diag_str(&m, " c1=");           diag_hex32(&m, pi.first_c1);
    diag_msg(&m);
    int probed = tap_probe_wait(&pi, DSPTAP_PROBE_TIMEOUT_MS, loader_wants_out);
    if (probed <= 0) {
        diag_reset(&m);
        diag_str(&m, probed < 0 ? "probe abort c0=" : "probe timeout c0=");
        diag_hex32(&m, pi.last_c0);
        diag_str(&m, " c1=");               diag_hex32(&m, pi.last_c1);
        diag_str(&m, " waited_ms=");        diag_u32(&m, pi.waited_ms);
        diag_msg(&m);
        /* Never touch the game. The thread stays, asleep, until a stop
         * condition, so that every way out goes through plugin_shutdown. */
        while (!idle_wait(ph)) { }
        plugin_shutdown();
        return;
    }
    diag_reset(&m);
    diag_str(&m, "probe ok c0=");    diag_hex32(&m, pi.last_c0);
    diag_str(&m, " c1=");            diag_hex32(&m, pi.last_c1);
    diag_str(&m, " waited_ms=");     diag_u32(&m, pi.waited_ms);
    diag_msg(&m);

    /* One-time autostart, checked once right after the probe and before the
     * first idle: a headless first run (no n3ds-mcp file service yet) starts
     * capturing by just having this marker file present. */
    int ran_autostart = 0;
    if (fs_file_exists(AUTOSTART_PATH)) {
        run_capture(ph, section_flags, "autostart",
                    CAP_RECORDS(DSPTAP_AUTOSTART_SECONDS), 0);
        ran_autostart = 1;
    }

    /* Idle <-> capture <-> wait-release, until a stop condition (config[0] or
     * the title exiting).
     *
     *   idle          not sampling; poll the arm file every 250 ms
     *   wait-release  a capture just ended; wait for the arm file to be gone
     *                 so a cap-ended capture does not restart at once
     *
     * All FS here is fine: nothing is being sampled and no writer is alive. */
    enum { ST_IDLE, ST_WAIT_RELEASE } st = ST_IDLE;
    int announced_idle = 0;
    int release_misses = 0;
    /* An autostart capture ends in wait-release like any other: with the arm
     * file already present, going straight to idle would start an armed
     * capture at once and its ring_open would delete the autostart dump. */
    if (ran_autostart) st = ST_WAIT_RELEASE;
    for (;;) {
        if (should_stop(ph)) break;
        if (st == ST_IDLE) {
            if (!announced_idle) { diag_line("idle"); announced_idle = 1; }
            if (fs_file_exists(ARM_PATH)) {
                run_capture(ph, section_flags, "arm",
                            CAP_RECORDS(DSPTAP_MAX_SECONDS), 1);
                st = ST_WAIT_RELEASE;
                announced_idle = 0;
                continue;
            }
        } else { /* ST_WAIT_RELEASE */
            /* Two misses in a row, the writer's rule (ring.c): one failed open
             * must not read as "gone", or the next poll finds the file again and
             * starts a capture whose ring_open deletes the dump just written. */
            if (fs_file_exists(ARM_PATH)) {
                release_misses = 0;
            } else if (++release_misses >= 2) {
                release_misses = 0;
                st = ST_IDLE;
                continue;
            }
        }
        if (idle_wait(ph)) break;
    }

    plugin_shutdown();
}

/* Sampler thread entry. svcCreateThread targets must exit explicitly — a
 * return would run off the end of the stack. */
static void sampler_thread_entry(void* arg) {
    (void)arg;
    plugin_main();
    svcExitThread();
}

/* ENTRY. The loader blx's 0x07000100 on the game's main thread at process
 * entry (see the ABI note at the top): start the sampler and return.
 * .text.start pins this as the first byte of the image (3gx.ld). */
__attribute__((section(".text.start"), noinline, used))
void _start(void) {
    const PluginHeader* ph = (const PluginHeader*)PLUGIN_HEADER_VADDR;
    /* Defensive: only proceed if we really are a loaded 3GX plugin. */
    if (ph->magic != PLUGIN_HEADER_MAGIC) return;

    static uint8_t sampler_stack[SAMPLER_STACK_BYTES] __attribute__((aligned(8)));

    /* Priority: ABOVE the game's own threads. The first console run
     * (2026-11-26) created the sampler at the main thread's priority and lost
     * about one frame in four while the plaza scene loaded (2,679 single-frame
     * gaps in a minute, each after 10 ms or more without a poll): on the app
     * core a thread is not preempted by its equals, so a busy main thread held
     * the sampler off past a whole audio frame. With nothing loading it lost
     * none in 165 s. The sampler's work is a counter read per millisecond and a
     * 5 KB copy per frame, so running it first costs the game almost nothing.
     * 0x18 is the highest priority an application is allowed to ask for; step
     * down if the kernel refuses, and never end up below the main thread. The
     * kernel keeps the thread alive after we drop the handle. */
    svcGetThreadPriority(&g_main_prio, CUR_THREAD_HANDLE);
    static const s32 kSamplerPrios[] = { 0x18, 0x1C, 0x20, 0x28 };
    u32* stack_top = (u32*)(sampler_stack + sizeof(sampler_stack));
    Handle sampler = 0;
    Result rc = -1;
    for (unsigned i = 0; i < sizeof(kSamplerPrios) / sizeof(kSamplerPrios[0]); ++i) {
        if (kSamplerPrios[i] >= g_main_prio) break;
        rc = svcCreateThread(&sampler, sampler_thread_entry, 0, stack_top,
                             kSamplerPrios[i], -1);
        if (R_SUCCEEDED(rc)) break;
    }
    if (R_FAILED(rc))
        rc = svcCreateThread(&sampler, sampler_thread_entry, 0, stack_top,
                             g_main_prio, -1);
    if (R_FAILED(rc)) return;
    svcCloseHandle(sampler);
}
