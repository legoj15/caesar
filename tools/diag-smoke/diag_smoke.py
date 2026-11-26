#!/usr/bin/env python3
"""diag-smoke: corpus-free smoke check of caesar's malformed-input diagnostics.

Writes small synthetic .bcsar files from scratch (no committed bytes, no game
data), runs the built `caesar` on each, and asserts only two things per file:
the process exited with the expected code (1 for every malformed input, never a
crash) and its output carries that mechanism's diagnostic family marker.

Nothing here pins prose beyond those markers. For the byte-exact diagnostic
goldens against private corpus fixtures see tools/diag-goldens; this check runs
anywhere, including the public three-OS CI.

Usage:
    python tools/diag-smoke/diag_smoke.py --caesar <caesar binary> [--keep <dir>] [-v]

Exit codes: 0 every fixture passed, 1 at least one failed, 2 harness problem
(binary missing, cannot write the work directory, binary cannot be launched).
"""

import argparse
import collections
import os
import re
import shutil
import struct
import subprocess
import sys
import tempfile

# One caesar run on a few-hundred-byte file takes milliseconds; this only bounds
# a hang (a fixture that sent the parser into a loop is a failure, not a stall).
TIMEOUT_SECONDS = 30


class HarnessError(Exception):
    """The check itself could not run (distinct from a fixture failing)."""


def u32(value):
    return struct.pack("<I", value)


def u16(value):
    return struct.pack("<H", value)


def pad32(buf):
    """Zero-pad a block to a 0x20 boundary, as the real archives lay blocks out."""
    buf.extend(b"\0" * (-len(buf) % 0x20))


# ---------------------------------------------------------------------------
# The synthetic archive. The layout mirrors what Csar::Parse reads, in file
# order: the 0x40-byte header, then STRG, INFO and FILE blocks. Every fixture is
# this well-formed archive plus ONE mutation, so a fixture can only fail for the
# reason its builder names (the control fixture proves the base itself parses).
# ---------------------------------------------------------------------------

# The seven INFO sub-tables in the order the corpus lays them out; the eighth
# reference (0x220B) points at the trailing block just past them.
INFO_TABLE_IDS = (0x2100, 0x2101, 0x2102, 0x2103, 0x2104, 0x2105, 0x2106)
INFO_END_ID = 0x220B
INFO_CBNK_ID = 0x2101
INFO_FILE_ID = 0x2106

# Size of the 8 (id, offset) reference pairs after the INFO magic and length.
INFO_REFS_SIZE = 8 * 8


def build_archive(bank=False, file_with_embedded=False):
    """Return (bytearray, layout) for a minimal archive Csar::Parse accepts.

    All seven INFO tables are empty (a lone zero count word) unless asked:
    `file_with_embedded` adds one internal file record plus a 16-byte embedded
    file header in the FILE block; `bank` adds one bank record that points at
    that file (it needs `file_with_embedded`). `layout` carries the absolute
    offsets the builders below patch.
    """
    layout = {}

    # STRG block: one 2-byte string ("A\0"). Parse reads, after the magic and
    # block length, two (id, offset) refs (0x2400 string table, 0x2401 lookup
    # tree), then the table: a count word, one (0x1F01, offset, length) entry
    # per string, then the string bytes. Entry offsets are relative to the table
    # start (STRG + 0x18).
    strg = bytearray(b"STRG")
    strg += u32(0)  # block length, patched after padding
    strg += u32(0x2400) + u32(0x10)
    strg += u32(0x2401) + u32(0x24)
    strg += u32(1)
    strg += u32(0x1F01) + u32(0x10) + u32(2)
    strg += b"A\0"
    pad32(strg)
    strg[4:8] = u32(len(strg))

    strg_off = 0x40
    layout["strg_entry_length"] = strg_off + 0x24

    info_off = strg_off + len(strg)
    layout["info"] = info_off

    # INFO sub-tables. A table is its count word, then one (record id, offset)
    # entry per record with the offset relative to the table start, then the
    # records themselves. With one record that record sits at table + 12.
    tables = dict((table_id, u32(0)) for table_id in INFO_TABLE_IDS)

    if bank:
        # Bank record: file id, three words, then the symbol index (a string
        # table exists, so Parse reads it); file id 0 is the file record below.
        tables[INFO_CBNK_ID] = (
            u32(1) + u32(0x2206) + u32(12)
            + u32(0) + u32(0) + u32(0) + u32(0) + u32(0)
        )

    # FILE block layout (decided before INFO is assembled because the file
    # record carries the embedded file's offset relative to FILE + 8).
    embedded_rel = 0x18
    if file_with_embedded:
        # File record 0x220C: type, 0xC, 0, one reserved word, offset relative
        # to FILE + 8, length. The embedded file lands at FILE + 0x20.
        tables[INFO_FILE_ID] = (
            u32(1) + u32(0x220A) + u32(12)
            + u32(0x220C) + u32(0xC) + u32(0) + u32(0) + u32(embedded_rel) + u32(16)
        )

    refs = bytearray()
    body = bytearray()
    cursor = INFO_REFS_SIZE  # sub-table offsets are relative to INFO + 8
    for table_id in INFO_TABLE_IDS:
        if table_id == INFO_FILE_ID:
            layout["file_record"] = info_off + 8 + cursor + 12
        if table_id == INFO_CBNK_ID:
            layout["bank_record"] = info_off + 8 + cursor + 12
        refs += u32(table_id) + u32(cursor)
        body += tables[table_id]
        cursor += len(tables[table_id])
    refs += u32(INFO_END_ID) + u32(cursor)

    info = bytearray(b"INFO")
    info += u32(0)  # block length, patched after padding
    info += refs + body
    pad32(info)
    info[4:8] = u32(len(info))

    file_off = info_off + len(info)

    # FILE block: magic, length, padding up to the first file at +0x20.
    file_block = bytearray(b"FILE")
    file_block += u32(0)
    file_block += b"\0" * 24
    if file_with_embedded:
        embedded_off = file_off + len(file_block)
        layout["embedded"] = embedded_off
        # 16 bytes of a bank-file header: magic, byte-order mark, header
        # length, version, then the file's own length (the field Csar::Export
        # reads at +12 before slicing the file out).
        file_block += b"CBNK" + b"\xFF\xFE" + u16(0x40) + u32(0x02010000) + u32(16)
    pad32(file_block)
    file_block[4:8] = u32(len(file_block))

    total = 0x40 + len(strg) + len(info) + len(file_block)

    # Header. Version 0x02030100 is deliberate: Parse compares the declared
    # length with the real size for every version except 0x02000000.
    header = bytearray(0x40)
    header[0:4] = b"CSAR"
    header[4:6] = b"\xFF\xFE"
    header[6:8] = u16(0x40)
    struct.pack_into("<I", header, 8, 0x02030100)
    struct.pack_into("<I", header, 12, total)
    struct.pack_into("<I", header, 16, 3)
    struct.pack_into("<III", header, 20, 0x2000, strg_off, len(strg))
    struct.pack_into("<III", header, 32, 0x2001, info_off, len(info))
    struct.pack_into("<III", header, 44, 0x2002, file_off, len(file_block))

    return bytearray(header + strg + info + file_block), layout


def put32(data, offset, value):
    struct.pack_into("<I", data, offset, value)


# ---------------------------------------------------------------------------
# Fixture builders. Each says which landmark of Csar::Parse / Csar::Export it
# is aimed at; line numbers are deliberately not cited (they go stale).
# ---------------------------------------------------------------------------

def build_control():
    # Not a failure fixture: the unmutated base, so a failing fixture below is
    # attributable to its mutation and not to the base layout being wrong.
    return build_archive()[0]


def build_bad_magic():
    # Csar::Parse, the first Assert (the four bytes read big-endian must be
    # 0x43534152, "CSAR").
    data, _ = build_archive()
    data[0:4] = b"XSAR"
    return data


def build_bad_bom():
    # Csar::Parse, the byte-order-mark Assert (expects 0xFEFF read little-endian;
    # the swapped pair reads 0xFFFE).
    data, _ = build_archive()
    data[4:6] = b"\xFE\xFF"
    return data


def build_wrong_declared_length():
    # Csar::Parse, the declared-file-length Assert. It is skipped for version
    # 0x02000000, so the base uses a different version. Declare 16 bytes more
    # than the file holds.
    data, _ = build_archive()
    put32(data, 12, len(data) + 0x10)
    return data


def build_info_length_overrun():
    # Csar::Parse, the INFO block's own-length Assert: the header declares INFO
    # runs past the end of the file, the block itself says otherwise. (No code
    # path compares a section length with the file size, so this surfaces as an
    # Assert block, not as an "archive damaged" bounds error.)
    data, _ = build_archive()
    put32(data, 40, len(data) + 0x1000)
    return data


def build_info_offset_outside():
    # Csar::Parse, the jump to the INFO block: an offset far past the end of the
    # file makes the first read there fail ParseContext::CheckBounds ("a file
    # offset points outside the loaded data").
    data, _ = build_archive()
    put32(data, 36, 0x10000000)
    return data


def build_truncated_header():
    # Csar::Parse, the header read: the file ends two bytes into the declared
    # length word, so ParseContext::CheckBounds fails with a read that runs past
    # the end of the loaded data (the other CheckBounds branch).
    data, _ = build_archive()
    return data[:14]


def build_strg_string_overrun():
    # Csar::Parse, the STRG string loop: the first string's length is 0xFFFFFF00,
    # so the bounds check on reading that string fails.
    data, layout = build_archive()
    put32(data, layout["strg_entry_length"], 0xFFFFFF00)
    return data


def build_embedded_file_overrun():
    # Csar::Export, the bank-file slice: the embedded file's own length word
    # (read at +12 of the file) is 1 MiB in a file of a few hundred bytes, so
    # the CheckBounds before the slice fails.
    data, layout = build_archive(bank=True, file_with_embedded=True)
    put32(data, layout["embedded"] + 12, 0x00100000)
    return data


def build_unknown_info_chunk_id():
    # Csar::Parse, the switch over the eight INFO reference ids: the first id is
    # none of 0x2100-0x2106 / 0x220B, so the default arm (ParseContext::Error,
    # "A valid chunk type") fires.
    data, layout = build_archive()
    put32(data, layout["info"] + 8, 0x9999)
    return data


def build_unknown_file_record_type():
    # Csar::Parse, the switch over file-record types: the record's type word is
    # none of 0x220C / 0x220D / 0, so the default arm (ParseContext::Error,
    # "A valid file type") fires.
    data, layout = build_archive(file_with_embedded=True)
    put32(data, layout["file_record"], 0x9999)
    return data


def build_bank_file_id_out_of_range():
    # Csar::Parse, the bank-record loop: the record's file id (its first word)
    # is past the one-entry file table, so the file-index check fires
    # (ParseContext::Error, "A file index below the file count"). Until that
    # check existed the id was an unchecked vector subscript: an access
    # violation, found while this harness was being written.
    data, layout = build_archive(bank=True, file_with_embedded=True)
    put32(data, layout["bank_record"], 999)
    return data


def build_bank_symbol_index_out_of_range():
    # Csar::Parse, the bank-record loop: the record's symbol index (its fifth
    # word, read because the archive has a string table) is past the one-entry
    # string table, so the string-index check fires (ParseContext::Error,
    # "A string index below the string count"). Same history as above.
    data, layout = build_archive(bank=True, file_with_embedded=True)
    put32(data, layout["bank_record"] + 16, 999)
    return data


def build_empty_file():
    # The Csar constructor: ParseContext::RequireOpen rejects a zero-length file
    # (the other half is the missing-file case below).
    return b""


def build_missing_file():
    # The Csar constructor: ParseContext::RequireOpen rejects a path that cannot
    # be opened. Returning None tells the runner to write nothing at all.
    return None


# ---------------------------------------------------------------------------
# The fixture table. `marker` is a regex searched in stdout + stderr; `forbid`
# (control only) must NOT appear. Markers are the family markers the code
# prints, not whole messages:
#   INSTEAD GOT         ParseContext::Assert block
#   archive damaged     ParseContext::CheckBounds throw
#   EXPECTED A valid X  ParseContext::Error block (X names the enum that fell
#                       through to its default arm)
#   could not open ...  ParseContext::RequireOpen throw
# ---------------------------------------------------------------------------

Case = collections.namedtuple(
    "Case", "name mechanism build expect_exit marker forbid"
)

CASES = [
    Case("control", "well-formed minimal archive (every INFO table empty)",
         build_control, 0, r"\S", r"ERROR IN"),
    Case("bad-magic", "first four bytes are not CSAR",
         build_bad_magic, 1, r"INSTEAD GOT", None),
    Case("bad-bom", "byte-order mark is not 0xFEFF",
         build_bad_bom, 1, r"INSTEAD GOT", None),
    Case("wrong-declared-length", "header file length disagrees with the real size",
         build_wrong_declared_length, 1, r"INSTEAD GOT", None),
    Case("info-length-overrun", "header INFO length disagrees with the INFO block's own",
         build_info_length_overrun, 1, r"INSTEAD GOT", None),
    Case("info-offset-outside", "INFO offset points far past the end of the file",
         build_info_offset_outside, 1, r"archive damaged", None),
    Case("truncated-header", "file ends inside the header",
         build_truncated_header, 1, r"archive damaged", None),
    Case("strg-string-overrun", "STRG string length runs past the end of the file",
         build_strg_string_overrun, 1, r"archive damaged", None),
    Case("embedded-file-overrun", "embedded bank file declares a length past the end",
         build_embedded_file_overrun, 1, r"archive damaged", None),
    Case("unknown-info-chunk-id", "INFO reference id no case handles",
         build_unknown_info_chunk_id, 1, r"EXPECTED\s+A valid chunk type", None),
    Case("unknown-file-record-type", "file record type no case handles",
         build_unknown_file_record_type, 1, r"EXPECTED\s+A valid file type", None),
    Case("bank-file-id-out-of-range", "bank record names a file past the file table",
         build_bank_file_id_out_of_range, 1, r"EXPECTED\s+A file index", None),
    Case("bank-symbol-index-out-of-range", "bank record names a string past the string table",
         build_bank_symbol_index_out_of_range, 1, r"EXPECTED\s+A string index", None),
    Case("empty-file", "zero-byte file",
         build_empty_file, 1, r"could not open or read file", None),
    Case("missing-file", "path does not exist",
         build_missing_file, 1, r"could not open or read file", None),
]


def ascii_safe(text):
    """Make captured output printable on any console encoding (cp1252 etc.)."""
    return text.encode("ascii", "replace").decode("ascii")


def run_case(case, caesar, work, out_dir):
    """Run one fixture; return (passed, summary line, combined output)."""
    path = os.path.join(work, "fixtures", case.name + ".bcsar")
    data = case.build()
    if data is not None:
        with open(path, "wb") as handle:
            handle.write(bytes(data))

    # cwd is the work directory so any stray relative output lands there, never
    # in the caller's checkout.
    try:
        proc = subprocess.run(
            [caesar, "-o", out_dir, path],
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            cwd=work,
            timeout=TIMEOUT_SECONDS,
        )
    except subprocess.TimeoutExpired:
        line = "FAIL %-26s exit=timeout(%ds)  marker=n/a  %s" % (
            case.name, TIMEOUT_SECONDS, case.mechanism)
        return False, line, ""
    except OSError as exc:
        raise HarnessError("cannot launch %s: %s" % (caesar, exc))

    combined = (proc.stdout.decode("utf-8", errors="replace") + "\n"
                + proc.stderr.decode("utf-8", errors="replace"))

    exit_ok = proc.returncode == case.expect_exit
    marker_found = re.search(case.marker, combined) is not None
    forbidden = case.forbid is not None and re.search(case.forbid, combined) is not None

    # A negative code is a POSIX signal (SIGSEGV, SIGABRT...); on Windows a crash
    # shows up as a large NTSTATUS code. Neither equals the expected code, so a
    # crash is a failure, and the label says so.
    if proc.returncode < 0:
        exit_label = "signal %d (crash)" % -proc.returncode
    elif proc.returncode not in (0, 1):
        exit_label = "0x%X (crash?)" % (proc.returncode & 0xFFFFFFFF)
    else:
        exit_label = "%d" % proc.returncode

    passed = exit_ok and marker_found and not forbidden
    marker_label = "found" if marker_found else "MISSING"
    if forbidden:
        marker_label += ",forbidden-text-present"
    line = "%s %-26s exit=%s (want %d)  marker=%s  %s" % (
        "PASS" if passed else "FAIL", case.name, exit_label,
        case.expect_exit, marker_label, case.mechanism)
    return passed, line, combined


def main(argv):
    parser = argparse.ArgumentParser(
        description="Corpus-free smoke check of caesar's malformed-input diagnostics.")
    parser.add_argument("--caesar", required=True, help="path to the caesar binary")
    parser.add_argument("--keep", metavar="DIR",
                        help="write fixtures and output into DIR and keep it (debugging)")
    parser.add_argument("-v", "--verbose", action="store_true",
                        help="print each fixture's captured output")
    args = parser.parse_args(argv)

    caesar = os.path.abspath(args.caesar)
    if not os.path.isfile(caesar):
        print("diag-smoke: caesar binary not found: %s" % ascii_safe(caesar), file=sys.stderr)
        return 2

    created_temp = None
    try:
        if args.keep:
            work = os.path.abspath(args.keep)
            os.makedirs(work, exist_ok=True)
        else:
            work = created_temp = tempfile.mkdtemp(prefix="caesar-diag-smoke-")
        os.makedirs(os.path.join(work, "fixtures"), exist_ok=True)
        out_dir = os.path.join(work, "out")
        os.makedirs(out_dir, exist_ok=True)
    except OSError as exc:
        print("diag-smoke: cannot create the work directory: %s" % ascii_safe(str(exc)),
              file=sys.stderr)
        if created_temp:
            shutil.rmtree(created_temp, ignore_errors=True)
        return 2

    passed_count = 0
    try:
        for case in CASES:
            passed, line, combined = run_case(case, caesar, work, out_dir)
            print(ascii_safe(line))
            if args.verbose or not passed:
                # A failing fixture always shows its output: that is the evidence.
                for text in combined.strip().splitlines():
                    print("    | " + ascii_safe(text))
            if passed:
                passed_count += 1
    except (HarnessError, OSError) as exc:
        print("diag-smoke: harness problem: %s" % ascii_safe(str(exc)), file=sys.stderr)
        return 2
    finally:
        if created_temp is not None:
            shutil.rmtree(created_temp, ignore_errors=True)

    print("diag-smoke: %d/%d passed" % (passed_count, len(CASES)))
    if args.keep:
        print("diag-smoke: fixtures and output kept in %s" % ascii_safe(work))
    return 0 if passed_count == len(CASES) else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
