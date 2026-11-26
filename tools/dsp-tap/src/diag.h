/* diag.h — breadcrumb log for the first on-console run. See diag.c.
 *
 * One plain-text line per event ("<16 hex digits of svcGetSystemTick> <msg>\n")
 * at /luma/plugins/0004001000021800/dsptap.log, recreated at each plugin start,
 * flushed per line — so a silent exit, a hang and a crash are told apart from
 * the PC side by what the log's last line is.
 *
 * caesar (GPLv3). UNTESTED without devkitARM + a live console.
 */
#ifndef DSPTAP_DIAG_H
#define DSPTAP_DIAG_H

#include <stddef.h>
#include <stdint.h>

#include <3ds.h> /* FS_Archive */

#ifdef __cplusplus
extern "C" {
#endif

/* Longest message text (excluding the 16-digit tick prefix). The longest line
 * the plugin emits ("capture stop ... io_error=1" fully expanded) is ~150 B. */
#define DIAG_LINE_MAX 176

/* A partly-built log message. No heap and no stdio exist here (no crt0 ran),
 * so callers hand-build lines with the append helpers into this (stack) struct
 * and emit it with diag_msg. */
typedef struct DiagMsg {
    char   text[DIAG_LINE_MAX];
    size_t len;
} DiagMsg;

/* (Re)create the log file on `archive` (the plugin-wide sdmc archive main.c
 * opened after fsInit). Returns 1 when logging is live. On any failure logging
 * becomes a no-op for the rest of the run — a missing log must never stop the
 * plugin. */
int  diag_open(FS_Archive archive);

/* Line builder: reset, then append pieces. All silently truncate at
 * DIAG_LINE_MAX rather than fail. */
void diag_reset(DiagMsg* m);
void diag_str(DiagMsg* m, const char* s);
void diag_u32(DiagMsg* m, uint32_t v);
void diag_u64(DiagMsg* m, uint64_t v);
void diag_hex32(DiagMsg* m, uint32_t v);

/* Emit "<tick hex> <text>\n" and flush it to the card. No-op when the log is
 * not live. */
void diag_msg(const DiagMsg* m);

/* Convenience for constant lines: build from a plain string and emit. */
void diag_line(const char* s);

/* Close the log file (call before FSUSER_CloseArchive/fsExit). */
void diag_close(void);

#ifdef __cplusplus
} /* extern "C" */
#endif

#endif /* DSPTAP_DIAG_H */
