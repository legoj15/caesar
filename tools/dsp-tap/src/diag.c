/* diag.c — breadcrumb log implementation. See diag.h.
 *
 * WHY: before this existed, a probe timeout at process entry made the plugin
 * exit silently — indistinguishable from a crash, and nothing on the PC side
 * could say how far a run got. Every state transition now leaves one line.
 *
 * The log is RECREATED (delete, then create) each plugin start, so it always
 * describes THIS run, and every line is flushed (FS_WRITE_FLUSH) so even a hard
 * hang or power loss leaves the breadcrumbs already on the SD card.
 *
 * NO HEAP / NO STDIO: the plugin links -nostartfiles (no crt0 ran — see
 * main.c), so nothing set up newlib's reentrancy or the heap and snprintf &
 * friends are off limits. The append helpers below hand-roll digits into the
 * caller's DiagMsg instead.
 *
 * FS discipline: diag is only ever called from the sampler thread while it is
 * NOT capturing (start/probe/idle/capture-start/stop/exit) — the sampler must
 * make no blocking IPC call while sampling frames, so run_capture's per-frame
 * loop never logs. VERIFY on console: FSUSER_OpenFile on a missing path
 * returns an error promptly (it is assumed to, and must not hang).
 *
 * caesar (GPLv3).
 */
#include "diag.h"

#define LOG_PATH "/luma/plugins/0004001000021800/dsptap.log"

static FS_Archive g_arch;
static Handle     g_log;
static uint64_t   g_off;
static int        g_live;

static const char HEX[] = "0123456789abcdef";

int diag_open(FS_Archive archive) {
    g_arch = archive;
    g_log  = 0;
    g_off  = 0;
    g_live = 0;

    FS_Path p = fsMakePath(PATH_ASCII, LOG_PATH);
    FSUSER_DeleteFile(g_arch, p); /* ignore "missing": recreate per run */
    if (R_FAILED(FSUSER_OpenFile(&g_log, g_arch, p, FS_OPEN_WRITE | FS_OPEN_CREATE, 0)))
        return 0; /* logging stays a no-op; the run must continue */
    g_live = 1;
    return 1;
}

/* All appends funnel through here: truncate, never fail. */
static void app_char(DiagMsg* m, char c) {
    if (m->len + 1 < DIAG_LINE_MAX) m->text[m->len++] = c;
}

void diag_reset(DiagMsg* m) { m->len = 0; }

void diag_str(DiagMsg* m, const char* s) {
    while (*s) app_char(m, *s++);
}

void diag_u32(DiagMsg* m, uint32_t v) {
    char tmp[10];
    int  n = 0;
    do { tmp[n++] = (char)('0' + (v % 10u)); v /= 10u; } while (v);
    while (n) app_char(m, tmp[--n]);
}

void diag_u64(DiagMsg* m, uint64_t v) {
    char   tmp[20];
    int    n = 0;
    do { tmp[n++] = (char)('0' + (v % 10u)); v /= 10u; } while (v);
    while (n) app_char(m, tmp[--n]);
}

void diag_hex32(DiagMsg* m, uint32_t v) {
    for (int i = 7; i >= 0; --i) app_char(m, HEX[(v >> (i * 4)) & 0xFu]);
}

void diag_msg(const DiagMsg* m) {
    if (!g_live) return;

    char   line[16 + 1 + DIAG_LINE_MAX + 1]; /* tick + ' ' + text + '\n' */
    size_t k = 0;
    uint64_t t = svcGetSystemTick();
    for (int i = 15; i >= 0; --i) line[k++] = HEX[(uint32_t)((t >> (i * 4)) & 0xFu)];
    line[k++] = ' ';
    for (size_t i = 0; i < m->len; ++i) line[k++] = m->text[i];
    line[k++] = '\n';

    u32 written = 0;
    if (R_FAILED(FSFILE_Write(g_log, &written, g_off, line, (u32)k, FS_WRITE_FLUSH)) ||
        written != (u32)k) {
        /* Card full/pulled: stop trying, never block or kill the plugin. */
        FSFILE_Close(g_log);
        g_log  = 0;
        g_live = 0;
        return;
    }
    g_off += k;
}

void diag_line(const char* s) {
    DiagMsg m;
    m.len = 0;
    diag_str(&m, s);
    diag_msg(&m);
}

void diag_close(void) {
    if (g_live) FSFILE_Close(g_log);
    g_live = 0;
    g_log  = 0;
}
