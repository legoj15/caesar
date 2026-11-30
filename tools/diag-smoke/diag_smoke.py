#!/usr/bin/env python3
"""diag-smoke: corpus-free smoke check of caesar's malformed-input diagnostics.

Writes small synthetic .bcsar files from scratch (no committed bytes, no game
data), runs the built `caesar` on each, and asserts only two things per file:
the process exited with the expected code (1 for every malformed input, never a
crash) and its output carries that mechanism's diagnostic family marker.

Nothing here pins prose beyond those markers. For the byte-exact diagnostic
goldens against private corpus fixtures see tools/diag-goldens; this check runs
anywhere, including the public three-OS CI.

With --roundtrip and --play it also runs `caesar-roundtrip --verify` and
`caesar-play --list` on every fixture written and fails any run that crashes (a
signal, a Windows NTSTATUS exit, or a hang); their output is not asserted,
except where a fixture names one marker for `--verify` (a refusal that must be
reported instead of acted on).

Usage:
    python tools/diag-smoke/diag_smoke.py --caesar <caesar binary>
        [--roundtrip <caesar-roundtrip binary>] [--play <caesar-play binary>]
        [--keep <dir>] [-v]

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
INFO_CSEQ_ID = 0x2100
INFO_CBNK_ID = 0x2101
INFO_CWAR_ID = 0x2103
INFO_CGRP_ID = 0x2105
INFO_FILE_ID = 0x2106

# Size of the 8 (id, offset) reference pairs after the INFO magic and length.
INFO_REFS_SIZE = 8 * 8

# The file id a sequence carries inside a group. Not a sequence the archive's own
# INFO lists, so the group converts it (Cgrp::Export skips the ids Csar did), and
# a name that is no symbol, so the output is named SEQ_7.
GROUP_SEQUENCE_FILE_ID = 7


# ---------------------------------------------------------------------------
# The synthetic group's contents, innermost first. Each builder says which
# reader consumes its bytes: Cwav::Parse for the wave, Cwar::Parse/Export for
# the wave archive, Cgrp::Parse/Export for the group file itself.
# ---------------------------------------------------------------------------


def build_cwav_pcm8(samples=b"\x20\x60\xA0\xE0", sample_rate=16384, looped=False):
    # Cwav::Parse: a header whose fields end at 0x2C (magic, BOM, 0x40 header
    # length, version, the whole-file length Assert'ed against the span, block
    # count 2, the 0x7000 INFO and 0x7001 DATA placements), then INFO, then
    # DATA. Inside INFO the channel table hangs off infoOffset + 28 -- four
    # bytes before the table itself -- and each channel record's sample offset
    # is relative to DATA + 8. Codec 0 is PCM8: Parse reads loopEnd bytes, one
    # per sample, so the decode reads exactly the bytes written here.
    info_off = 0x40
    data_off = 0x78
    data_len = 8 + len(samples)

    # INFO: magic, own length (Assert'ed against the header word), codec 0,
    # the sample mode (1 = looped over [loopStart 0, loopEnd), 0 = one-shot),
    # a reserved half-word, the rate, the loop points (loopEnd is the sample
    # count), one channel, a reserved half-word, one (0x7100, offset) channel
    # entry, then the 16-byte channel record it names.
    info = bytearray(b"INFO")
    info += u32(0x38)
    info += bytes([0, 1 if looped else 0]) + u16(0)
    info += u32(sample_rate) + u32(0) + u32(len(samples)) + u32(0)
    info += u16(1) + u16(0)
    info += u32(0x7100) + u32(0xC)
    info += u32(0x1F00) + u32(0) + u32(0) + u32(0)

    wav = bytearray(b"CWAV")
    wav += b"\xFF\xFE" + u16(0x40)
    wav += u32(0x02010000) + u32(data_off + data_len) + u32(2)
    wav += u32(0x7000) + u32(info_off) + u32(0x38)
    wav += u32(0x7001) + u32(data_off) + u32(data_len)
    wav += b"\0" * (info_off - len(wav))
    wav += info
    wav += b"DATA" + u32(data_len) + samples

    return bytes(wav)


# Where the first wave of a one-wave build_bcwar archive starts inside it: the
# 0x40-byte header, the 0x20-byte INFO chunk (a 24-byte one-record chunk padded
# to the block boundary), then the 8-byte FILE head.
BCWAR_FIRST_WAVE = 0x40 + 0x20 + 8

# The two DSP-ADPCM frames behind the 16-sample wave below, as the codec lays
# them out: one header byte (predictor in the high nibble, scale in the low one)
# and seven data bytes (two 4-bit samples each, high nibble first) cover 14
# samples; the last frame here holds two samples, so one header and one data byte.
ADPCM_FRAMES = bytes([0x01, 0x12, 0x34, 0x56, 0x78, 0x9A, 0xBC, 0xDE]) + bytes([0x01, 0x1F])


def build_cwav_dsp_adpcm(sample_count, frames=ADPCM_FRAMES, sample_rate=16384, container_lead=BCWAR_FIRST_WAVE):
    # Cwav::Parse, codec 2 (DSP-ADPCM). The header, the INFO prefix and the channel
    # table are the PCM8 wave's; what differs is the channel record, which is four
    # words (the 0x1F00 marker, the sample offset relative to DATA + 8, the ADPCM
    # type, and the offset of the coefficient block relative to the record itself),
    # and the 44-byte block that offset names: 16 signed coefficient half-words,
    # then twice (initial, loop) a predictor/scale byte, a zero byte, and two
    # history half-words. DATA holds `frames` verbatim, which Parse decodes 14
    # samples to the frame until `sample_count` (the loopEnd word) is reached.
    #
    # The wave is last in whatever holds it, with nothing after its final byte:
    # `container_lead` is where it starts inside that container, and the INFO block
    # carries zero padding (the block's own length word and the header's both
    # count it, as the real files' do) so the wave ends on a 0x20 boundary of the
    # container. Padding after the samples would be part of the wave, and the byte
    # a too-large sample count reaches for would no longer be missing.
    info_off = 0x40

    info = bytearray(b"INFO")
    info += u32(0)  # block length, patched once the padding is known
    info += bytes([2, 0]) + u16(0)
    info += u32(sample_rate) + u32(0) + u32(sample_count) + u32(0)
    info += u16(1) + u16(0)
    info += u32(0x7100) + u32(0xC)
    info += u32(0x1F00) + u32(0) + u32(0) + u32(16)
    info += b"".join(u16(value) for value in [0x0800] + [0] * 15)
    info += bytes([0x01, 0x00]) + u16(0) + u16(0)
    info += bytes([0x01, 0x00]) + u16(0) + u16(0)

    data_len = 8 + len(frames)
    pad = -(container_lead + info_off + len(info) + data_len) % 0x20
    info += b"\0" * pad
    info[4:8] = u32(len(info))

    data_off = info_off + len(info)

    wav = bytearray(b"CWAV")
    wav += b"\xFF\xFE" + u16(0x40)
    wav += u32(0x02010000) + u32(data_off + data_len) + u32(2)
    wav += u32(0x7000) + u32(info_off) + u32(len(info))
    wav += u32(0x7001) + u32(data_off) + u32(data_len)
    wav += b"\0" * (info_off - len(wav))
    wav += info
    wav += b"DATA" + u32(data_len) + frames

    return bytes(wav)


def build_cwav_ima(codes, start_predictor=0, start_step_index=88, sample_rate=16000):
    # Cwav::Parse, codec 3 (IMA-ADPCM), mono, one-shot. The header and INFO prefix
    # are the DSP-ADPCM wave's with the codec byte 3; the channel record is the
    # same four words with the ADPCM type 0x0301, and the 8-byte block its offset
    # names holds twice (starting context, loop context) a signed predictor
    # half-word, a step-index byte and a padding byte. DATA holds the 4-bit codes
    # two to a byte, the FIRST code in the LOW nibble. `codes` is one code (0-15)
    # per sample; it must be even in length so no byte carries an unused nibble.
    if len(codes) % 2 != 0 or any(not 0 <= code <= 15 for code in codes):
        raise HarnessError("IMA codes must be an even-length list of 4-bit values")

    info_off = 0x40
    data = bytes(codes[i] | (codes[i + 1] << 4) for i in range(0, len(codes), 2))

    info = bytearray(b"INFO")
    info += u32(0)  # block length, patched once the padding is known
    info += bytes([3, 0]) + u16(0)
    info += u32(sample_rate) + u32(0) + u32(len(codes)) + u32(0)
    info += u16(1) + u16(0)
    info += u32(0x7100) + u32(0xC)
    info += u32(0x1F00) + u32(0) + u32(0x0301) + u32(16)
    info += struct.pack("<h", start_predictor) + bytes([start_step_index, 0])
    info += struct.pack("<h", 0) + bytes([0, 0])
    pad32(info)
    info[4:8] = u32(len(info))

    data_off = info_off + len(info)
    data_len = 8 + len(data)

    wav = bytearray(b"CWAV")
    wav += b"\xFF\xFE" + u16(0x40)
    wav += u32(0x02010000) + u32(data_off + data_len) + u32(2)
    wav += u32(0x7000) + u32(info_off) + u32(len(info))
    wav += u32(0x7001) + u32(data_off) + u32(data_len)
    wav += b"\0" * (info_off - len(wav))
    wav += info
    wav += b"DATA" + u32(data_len) + data

    return bytes(wav)


def ima_descent(count, phase=0):
    # Codes 0-3 and their sign-bit twins 8-11 in turn. Every one of them moves the
    # step index DOWN by one, so `count` of them walk the index down `count` places
    # while the predictor swings by a different mix of the step's shifted copies.
    cycle = [0, 8, 1, 9, 2, 10, 3, 11]
    return [cycle[(i + phase) % 8] for i in range(count)]


# The codes of the IMA wave below, chosen so that one decode touches every entry
# of both decoder tables and both kinds of clamp. It starts at step index 88 (the
# largest step) with a predictor of 0, and walks:
#   1. 89 codes down from index 88 to 0: every step size is decoded once, by the
#      small codes (step/8 plus shifted copies), and the index sits at 0 after.
#   2. the three-fold climb 15,7,14,6,13,5,12,4 (index moves +8,+8,+6,+6,+4,+4,
#      +2,+2): every adjustment entry above 3, the index clamped at 88 early in
#      the last pass.
#   3. 88 codes down to index 0 again.
#   4. 22 pairs of 4,12 (each moves the index up by two): from index 0 these decode
#      every EVEN step size with the code that adds the whole step; the index ends
#      at 88. Then four codes (5,13,6,14) that stay clamped at 88.
#   5. 87 codes down to index 1, then 22 more pairs of 4,12: every ODD step size,
#      decoded with the whole-step code.
#   6. eight codes of 7 then eight of 15: the predictor driven into +32767 and
#      then -32768, each clamped.
#   7. ten codes of 0 as a tail.
# The sign-bit codes keep the predictor near the middle of its range for steps 1-5,
# which is what lets a change of one in any step size show in the output: a
# predictor stuck on a rail would hide it. Checked offline against a reference
# decoder with each of the 89 step sizes and 16 adjustments changed by one, either
# way: every change moves the decode.
IMA_CODES = (
    ima_descent(89)
    + [15, 7, 14, 6, 13, 5, 12, 4] * 3
    + ima_descent(88, 3)
    + [4, 12] * 22
    + [5, 13, 6, 14]
    + ima_descent(87)
    + [4, 12] * 22
    + [7] * 8 + [15] * 8
    + [0] * 10
)

# The int16 samples that wave decodes to, little-endian, as written by
# `vgmstream-cli -i` (r2023, the decoder this one was checked against) on the
# file build_cwav_ima(IMA_CODES) produces: not caesar's own output, so a decoder
# change cannot move it. 406 samples.
IMA_EXPECTED_PCM = bytes.fromhex(
    "ff0f73011f290f05b53b070a4249c70f3e177510f6222412a22b7614f4312517"
    "a01a761717203f18222453191527931a321cb81abe1e161ba220971b01222d1c"
    "ef1c3f1c1f1e6b1c011fa81ca61fee1c481df61cd51d091d3d1e251d8a1e471d"
    "711d4b1db21d541de31d611d061e701d831d721da21d771db91d7d1dca1d841d"
    "8d1d851d9b1d881da71d8c1daf1d901d941d911d9b1d921d9f1d931da21d941d"
    "961d951d991d951d9b1d951d9c1d951d951d8a1da81d711dd21d401d171e151d"
    "4e1ed71b24214a17bc28940ee234ff06853e8bceff7f02b0ff7f02d0ff7f01f0"
    "ff7f0150ff7fdf3dff7f7d336c3d6434064da1368f58b739f860483dea41b43d"
    "3149bf3e934e30407f52db4104440d4269478b42ed493843c14bfd43ff441544"
    "94464e44bf479e449948fa44724505452f462045bb46464522477345ab457845"
    "02468445434696457246aa45c445ad45ed45b3450b46ba452046c445d045c545"
    "e345c845f145cc45fa45cf45d445cf45dc45d045e245d145e645d445d645d445"
    "da45d445dc45d545df45d745d845d745da45e145d745e345d545e745d245eb45"
    "cc45f245c445fc45b9450b46a84520468e453e4669456b463245ad46e2440d47"
    "6d449b47c2436a48c8429a495a41564b423fe04d2f3c9651b03707571b31fe5e"
    "7827a86a5c19bb7bb404ff7f02d0ff7f02b001c075b121d911b5b7eb09ba44f9"
    "c9bf40c777c0f8d226c2a4db78c4f6e127c7a2ca78c719d041c824d455c917d7"
    "95ca34ccbacac0ce18cba4d099cb03d22fccf1cc41cc21ce6dcc03cfaacca8cf"
    "f0cc4acdf8ccd7cd0bcd3fce27cd8cce49cd73cd4dcdb4cd56cde5cd63cd08ce"
    "72cd85cd74cda4cd79cdbbcd7fcdcccd86cd8fcd87cd9dcd8acda9cd8ecdb1cd"
    "92cd96cd93cd9dcd94cda1cd95cda4cd96cd98cd97cd9bcd97cd9dcd97cd9ecd"
    "a7cd9ccda9cd9acdadcd96cdb2cd90cdb9cd87cdc4cd7acdd4cd67cdebcd4bcd"
    "0dce22cd3ecee5cc86ce8dccf1ce0dcc8ccf51cb70d03dcabdd1a9c8a4d35ac6"
    "6fd6fac285da07be80e0c9b643e92fac17f6aa9cde08f085ec75ff7fff7fff7f"
    "ff7fff7fff7fff7f03900080008000800080008000800080ff8f8b9ec4abc9b7"
    "b7c2a6ccaed5e4dd5be524ec"
)


# The commands of a synthetic sequence, in the plain command map Cseq::Parse reads:
# a note is a key, a velocity and a variable-length note length; 0x80 is a rest
# (one variable-length argument); 0xB1 is the envelope-hold override with one
# byte argument, which Cseq::Export cannot render and reports as a -w warning;
# 0xFF is the Fin that ends the track. Every list is nine bytes: the DATA block
# is padded to 0x20, and Parse reads that zero padding as three-byte notes, so a
# multiple of three padding bytes keeps the last of them from reaching into LABL.
CSEQ_CLEAN = bytes([0x3C, 0x64, 0x18, 0x3E, 0x64, 0x18, 0x80, 0x18, 0xFF])
CSEQ_WITH_HOLD = bytes([0x3C, 0x64, 0x18, 0x3E, 0x64, 0x18, 0xB1, 0x00, 0xFF])

# A two-entry shared bank: the first entry (offset 0) plays key 60 and ends at
# its Fin, the second (offset 4, where its label points) plays key 65 and ends
# at its own. Nine bytes, so the DATA block's zero padding parses as whole
# three-byte phantom notes.
CSEQ_TWO_ENTRIES = bytes([0x3C, 0x64, 0x18, 0xFF, 0x41, 0x64, 0x18, 0xFF, 0xFF])


def build_cseq(commands=CSEQ_CLEAN, labl_length=None, label_entries=1, labels=None):
    # Cseq::Parse: a 0x40-byte header (magic, BOM, header length, version, the
    # whole-file length Assert'ed against the span, block count 2, the 0x5000
    # DATA and 0x5001 LABL placements), the DATA section, then the LABL section.
    # Both sections carry their own length word, which Parse Assert's against the
    # header's. `labl_length` replaces the declared LABL length in the header AND
    # in the section's own word, so the two agree and the Assert holds: the bytes
    # on disk stay the real ones, only what the file claims about them changes.
    # `label_entries` is the number of entries in the label table; they all point
    # at the one record. `labels` (when given) replaces that shape: a list of
    # (name, target) pairs, one record and one entry each, the target a
    # DATA+8-relative command offset.
    if len(commands) % 3 != 0:
        raise HarnessError("a sequence's command list must be a multiple of three bytes")

    # The DATA section is the smallest 0x20 multiple that holds the commands with
    # a multiple of three padding bytes after them (0x20 for the nine-byte lists).
    data_off = 0x40
    data_real = 0x20
    while data_real - 8 < len(commands) or (data_real - 8 - len(commands)) % 3 != 0:
        data_real += 0x20

    data = bytearray(b"DATA")
    data += u32(data_real)
    data += commands
    data += b"\0" * (data_real - len(data))

    # LABL: the label count, one (0x5100, offset) entry per label with the
    # offset relative to LABL + 8, then the 0x1F00 records (the target, relative
    # to DATA + 8, the name length, the name and zero fill to a 4-byte boundary).
    labl = bytearray(b"LABL")
    labl += u32(0)  # block length, patched after padding

    if labels is None:
        # The shared-record shape: every entry points at the one "main" record.
        labl += u32(label_entries)

        for _ in range(label_entries):
            labl += u32(0x5100) + u32(4 + 8 * label_entries)

        labl += u32(0x1F00) + u32(0) + u32(4) + b"main" + b"\0" * 4
    else:
        labl += u32(len(labels))

        # The records first, so each entry's offset is known: the count word,
        # then eight bytes of entry, then the records in the order listed.
        records = bytearray()
        record_at = []

        for name, target in labels:
            name = name.encode("ascii") if isinstance(name, str) else bytes(name)
            record_at.append(4 + 8 * len(labels) + len(records))
            records += u32(0x1F00) + u32(target) + u32(len(name)) + name
            records += b"\0" * (4 - len(name) % 4)

        for offset in record_at:
            labl += u32(0x5100) + u32(offset)

        labl += records

    pad32(labl)
    labl_real = len(labl)
    labl[4:8] = u32(labl_real if labl_length is None else labl_length)

    labl_off = data_off + len(data)
    total = labl_off + labl_real

    seq = bytearray(b"CSEQ")
    seq += b"\xFF\xFE" + u16(0x40)
    seq += u32(0x02010000) + u32(total) + u32(2)
    seq += u32(0x5000) + u32(data_off) + data[4:8]
    seq += u32(0x5001) + u32(labl_off) + labl[4:8]
    seq += b"\0" * (data_off - len(seq))
    seq += data
    seq += labl

    return bytes(seq)


def build_bcwar(wav_blobs):
    # Cwar::Parse: the same 0x2C-byte header shape as the wave (block count 2,
    # the 0x6800 INFO and 0x6801 FILE placements), an INFO chunk whose
    # (0x1F00, offset, length) records point at the waves relative to FILE + 8,
    # and a FILE chunk whose own length word must match the header's.
    # Cwar::Export CheckBounds'es each record's span inside the archive before
    # handing it to a Cwav.
    info_off = 0x40
    info_len = 12 + 12 * len(wav_blobs)     # magic, length, count, then 12 bytes a record
    file_off = info_off + (info_len + 0x1F) // 0x20 * 0x20
    file_len = 8 + sum(len(blob) for blob in wav_blobs)

    info = bytearray(b"INFO")
    info += u32(info_len) + u32(len(wav_blobs))

    rel = 0

    for blob in wav_blobs:
        info += u32(0x1F00) + u32(rel) + u32(len(blob))

        rel += len(blob)

    war = bytearray(b"CWAR")
    war += b"\xFF\xFE" + u16(0x40)
    war += u32(0x02010000) + u32(file_off + file_len) + u32(2)
    war += u32(0x6800) + u32(info_off) + u32(info_len)
    war += u32(0x6801) + u32(file_off) + u32(file_len)
    war += b"\0" * (info_off - len(war))
    war += info
    war += b"\0" * (file_off - len(war))
    war += b"FILE" + u32(file_len)

    for blob in wav_blobs:
        war += blob

    return bytes(war)


def build_bcgrp(files):
    # Cgrp::Parse: a 0x40-byte header (magic, BOM, header length, version, the
    # whole-file length Assert'ed against the span, a chunk count) followed by
    # that many (id, offset, length) chunk entries -- 0x7800 INFO and 0x7801
    # FILE here, and no 0x7802 INFX, so Cgrp::Export's INFX warning never
    # fires. The INFO chunk holds one 16-byte record per sub-file: the file id,
    # a 0x1F00 presence marker, the offset relative to FILE + 8, and the
    # length. Export switches on each blob's own magic and recurses; a CWAR
    # blob is dumped and stored in the archive's shared Cwars map. `layout`
    # carries the offset of each wave archive's whole-file length word (the one
    # Export reads at blob + 12), relative to the group.
    info_off = 0x40
    info_len = 12 + 24 * len(files)
    file_off = info_off + (info_len + 0x1F) // 0x20 * 0x20
    file_len = 8 + sum(len(blob) for _, blob in files)

    layout = {"war_length_words": []}

    info = bytearray(b"INFO")
    info += u32(info_len) + u32(len(files))

    # The record offsets are relative to INFO + 8, and the records follow the
    # entry array (count word + one 8-byte entry per file).
    rel = 4 + 8 * len(files)

    for file_id, _ in files:
        info += u32(0x7900) + u32(rel)

        rel += 16

    blob_rel = 0

    for file_id, blob in files:
        info += u32(file_id) + u32(0x1F00) + u32(blob_rel) + u32(len(blob))

        if blob[:4] == b"CWAR":
            layout["war_length_words"].append(file_off + 8 + blob_rel + 12)

        blob_rel += len(blob)

    grp = bytearray(b"CGRP")
    grp += b"\xFF\xFE" + u16(0x40)
    grp += u32(0x02010000) + u32(file_off + file_len) + u32(2)
    grp += u32(0x7800) + u32(info_off) + u32(info_len)
    grp += u32(0x7801) + u32(file_off) + u32(file_len)
    grp += b"\0" * (info_off - len(grp))
    grp += info
    grp += b"\0" * (file_off - len(grp))
    grp += b"FILE" + u32(file_len)

    for _, blob in files:
        grp += blob

    return bytes(grp), layout


def build_cbnk_empty(info_offset=0x20, table_offsets=(16, 20)):
    # Cbnk::Parse: a 0x20-byte header (magic, byte-order mark, header length,
    # version, the file's own length, one block, the 0x5800 INFO placement and
    # length), then the INFO chunk, which Parse reads at the fixed position
    # right after the header: its magic and length, then the 0x100 wave table
    # and 0x101 instrument table offsets, relative to INFO + 8. Both tables are
    # a lone zero count here. `info_offset` is the placement word in the header:
    # Parse reaches the two tables through it (at placement + 8 + table offset),
    # and Cbnk::Serialize writes the whole 24-byte INFO header back at it.
    bank = bytearray(b"CBNK")
    bank += b"\xFF\xFE" + u16(0x20) + u32(0x01000100) + u32(0x40) + u32(1)
    bank += u32(0x5800) + u32(info_offset) + u32(0x20)
    bank += b"INFO" + u32(0x20) + u32(0x100) + u32(table_offsets[0]) + u32(0x101) + u32(table_offsets[1])
    bank += u32(0) + u32(0)
    return bytes(bank)


def velocity_region(wave, flags=0x21F, key=60, volume=127, pan=64, adshr=(127, 127, 127, 0, 127)):
    # One velocity region as the engine reads it: the wave-table index, the flags
    # word, then one 32-bit slot per set flag bit in bit order -- bit 0 the
    # original key, 1 the volume, 2 the pan, 3 the f32 pitch ratio (1.0 here), 4
    # the note parameters (ignore-note-off, key group, interpolation, a zero pad;
    # all zero here), 9 the envelope: an offset from the region's start to a
    # reference (type 0, offset 8 relative to itself) right after the slots, and
    # the five ADSHR bytes and three zero pad bytes it names. With flags 0x21F the
    # reference lands at region + 0x20 and the curve at + 0x28, the layout of
    # every observed region.
    slots = bytearray()
    if flags & 0x1:
        slots += u32(key)
    if flags & 0x2:
        slots += u32(volume)
    if flags & 0x4:
        slots += u32(pan)
    if flags & 0x8:
        slots += struct.pack("<f", 1.0)
    if flags & 0x10:
        slots += u32(0)
    region = bytearray(u32(wave) + u32(flags) + slots)
    if flags & 0x200:
        region += u32(len(region) + 4)                      # the envelope slot: where the reference sits
        region += u32(0) + u32(8)                           # the reference: type 0, curve 8 bytes on
        region += bytes(adshr) + bytes(3)
    return bytes(region)


def direct_note_body(region):
    # A note body whose velocity table is direct: the reference to the table (type
    # 0x6000, 8 bytes on), the table's one reference (0x5902, 8 bytes on), then the
    # region, zero-padded to the 64 bytes every observed direct note takes.
    body = u32(0x6000) + u32(0x8) + u32(0x5902) + u32(0x8) + region
    return body + bytes(-len(body) % 0x40)


def build_cbnk_instruments(wave_count, wave_indices=None, kit_keys=None, note_bodies=None):
    # Cbnk::Parse, for a bank the player can sound: instrument i is a single-zone
    # instrument (type 0x6000, one zone over keys 0..127) playing wave i of the
    # first wave archive (wave wave_indices[i] of it, when given) at its own rate
    # at key 60 (root key 60, tune 1.0), at
    # full volume, centred, with an instant attack and release and full sustain.
    # kit_keys, a dict {instrument index: key count, or (first key, key count)},
    # makes those instruments drum kits instead (type 0x6002, one zone a key over
    # keys first..first+count-1, first 0 unless given, every zone playing the
    # instrument's wave). note_bodies, a dict {instrument index:
    # bytes}, gives a single-zone instrument that note body instead.
    # The layout is the 0x20-byte header, the 24-byte INFO header at 0x20 (its
    # table offsets relative to INFO + 8), the wave table (a count, then one
    # (0x5000000 + wave-archive position, wave index) pair a wave), the
    # instrument table (a count, then one (0x5900, offset) entry an instrument,
    # the offset relative to the end of the INFO header), then each instrument:
    # its type, the 0x8 word, its note-table entries (0x5901, offset) -- a kit
    # first has its first and last key (a byte each) and a zero half-word --
    # and, past the entries, the 64-byte note bodies: a reference
    # (0x6000 direct table, 8 bytes on) to a velocity table that is one reference
    # (0x5902, 8 bytes on) to one velocity region (velocity_region).
    kit_keys = kit_keys or {}
    note_bodies = note_bodies or {}
    tables = bytearray()
    wave_table_off = len(tables) + 16          # relative to INFO + 8
    tables += u32(wave_count)

    for i in range(wave_count):
        tables += u32(0x5000000) + u32(i if wave_indices is None else wave_indices[i])

    inst_table_off = 16 + len(tables)
    tables += u32(wave_count)
    body_rel = len(tables) + 8 * wave_count         # bodies follow the table; relative to INFO + 24
    bodies = bytearray()

    def note_body(i):
        return direct_note_body(velocity_region(i))

    for i in range(wave_count):
        tables += u32(0x5900) + u32(body_rel + len(bodies))

        if i in kit_keys:
            first, keys = kit_keys[i] if isinstance(kit_keys[i], tuple) else (0, kit_keys[i])
            bodies += u32(0x6002) + u32(0x8) + bytes([first, first + keys - 1]) + u16(0)
            for j in range(keys):
                bodies += u32(0x5901) + u32(4 + 8 * keys + 0x40 * j)
            for j in range(keys):
                bodies += note_body(i)
        else:
            bodies += u32(0x6000) + u32(0x8) + u32(0x5901) + u32(8)
            bodies += note_bodies.get(i) or note_body(i)

    info = bytearray(b"INFO")
    info += u32(0)                                  # chunk length, patched below
    info += u32(0x100) + u32(wave_table_off) + u32(0x101) + u32(inst_table_off)
    info += tables + bodies
    pad32(info)
    info[4:8] = u32(len(info))

    bank = bytearray(b"CBNK")
    bank += b"\xFF\xFE" + u16(0x20) + u32(0x01000100) + u32(0x20 + len(info)) + u32(1)
    bank += u32(0x5800) + u32(0x20) + u32(len(info))
    bank += info
    return bytes(bank)


def info_table(entry_id, records):
    # An INFO sub-table: the record count, one (entry id, offset) entry per record
    # with the offset relative to the table's start, then the records themselves.
    # One record lands at table + 12, as the hand-built one-record tables below do.
    table = bytearray(u32(len(records)))
    cursor = 4 + 8 * len(records)

    for record in records:
        table += u32(entry_id) + u32(cursor)

        cursor += len(record)

    for record in records:
        table += record

    return bytes(table)


def build_archive(bank=False, file_with_embedded=False, group_wars=None, direct_war=False,
                  war_wave=None, war_sibling=True, bank_file=None, sequence=None,
                  group_sequence=None):
    """Return (bytearray, layout) for a minimal archive Csar::Parse accepts.

    All seven INFO tables are empty (a lone zero count word) unless asked:
    `file_with_embedded` adds one internal file record plus a 16-byte embedded
    file header in the FILE block; `bank` adds one bank record that points at
    that file (it needs `file_with_embedded`); `group_wars` adds a group
    instead -- one internal file record whose embedded file is a .bcgrp
    (build_bcgrp) holding one wave archive per listed file id, plus the INFO
    group record that makes Csar::Export recurse into it; `direct_war` adds a
    wave archive that belongs to the archive itself -- one internal file record
    whose embedded file is a .bcwar holding one wave, plus the INFO wave-archive
    record that makes Csar::Export build a Cwar over that file's bytes -- and a
    second, complete wave file laid out after it in the FILE block, so there
    are bytes past the wave archive's end that still belong to the archive;
    `war_wave` replaces the archive's PCM8 wave with another wave file, and
    `war_sibling=False` leaves out the second wave file, so the wave archive is
    the last thing in the .bcsar (its end is the file's end when it ends on the
    block boundary, which `layout["war_end"]` lets a fixture assert);
    `sequence` adds a sequence of the archive's own (build_cseq bytes) -- one
    internal file record holding the .bcseq, an INFO sequence record that makes
    Csar::Export convert it, and the bank record that record must name (its file
    is an absent one, so no bank file is parsed); `group_sequence` puts a
    sequence (build_cseq bytes) in the group, ahead of the group's wave archives
    (it needs `group_wars`), where Cgrp::Export converts it after the wave
    archives have been built.
    `layout` carries the absolute offsets the builders below patch.
    """
    layout = {}

    # The group file is built before INFO because the file record carries its
    # length; one wave archive per id, each holding one tiny PCM8 wave.
    group = None
    group_layout = None
    if group_wars is not None:
        group_files = [(file_id, build_bcwar([build_cwav_pcm8()])) for file_id in group_wars]
        if group_sequence is not None:
            group_files.insert(0, (GROUP_SEQUENCE_FILE_ID, group_sequence))
        group, group_layout = build_bcgrp(group_files)

    # The direct wave archive and the wave file that follows it. The sibling has
    # the same length as the archive's own wave and different samples, so a read
    # that lands on it is complete (a whole valid wave) and distinguishable.
    war = None
    sibling = None
    if direct_war:
        war = build_bcwar([war_wave if war_wave is not None else build_cwav_pcm8()])
        if war_sibling:
            sibling = build_cwav_pcm8(samples=b"\x11\x55\x99\xDD")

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

    if group_wars is not None:
        # Group record: file id 0 (the group blob is the archive's one internal
        # file), the Assert'ed 1, then the symbol index (a string table exists,
        # so Parse reads it); index 0 is "A", the group's output name.
        tables[INFO_CGRP_ID] = (
            u32(1) + u32(0x2208) + u32(12)
            + u32(0) + u32(0x1) + u32(0)
        )

    if direct_war:
        # Wave-archive record: file id 0 (the .bcwar is the archive's one
        # internal file), a reserved word, and a zero has-name word, so no
        # symbol index follows and the output name is the numeric WARC_0.
        tables[INFO_CWAR_ID] = (
            u32(1) + u32(0x2207) + u32(12)
            + u32(0) + u32(0) + u32(0)
        )

    # FILE block layout (decided before INFO is assembled because the file
    # record carries the embedded file's offset relative to FILE + 8).
    embedded_rel = 0x18
    if sequence is not None:
        # The sequence is file 0, internal, and the only embedded file. Csar::Parse
        # reads a sequence record as: the file id, two words, the type (0x2203, a
        # sequence), the offset of the bank reference, one word and the symbol
        # index (index 0 is "A"); then, at the bank-reference offset 0x44, the
        # track mask 8 bytes in and the start offset 0x10 in (both zero). The
        # bank's index into the bank table is a half-word read at that same
        # offset counted from the END of the record's seven words (record +
        # 0x1C + 0x44 = record + 0x60), zero here. The bank record names file 1, an absent one (a
        # record of type 0), so Csar::Export makes the bank's directory and parses
        # nothing for it.
        seq_record = bytearray(0x64)
        seq_record[0:28] = (u32(0) + u32(0) + u32(0x7F) + u32(0x2203)
                            + u32(0x44) + u32(0) + u32(0))

        tables[INFO_CSEQ_ID] = info_table(0x2200, [bytes(seq_record)])
        tables[INFO_CBNK_ID] = info_table(
            0x2206, [u32(1) + u32(0) + u32(0) + u32(0) + u32(0)])
        tables[INFO_FILE_ID] = info_table(0x220A, [
            u32(0x220C) + u32(0xC) + u32(0) + u32(0) + u32(embedded_rel) + u32(len(sequence)),
            u32(0),
        ])
    elif file_with_embedded or group_wars is not None or direct_war:
        # File record 0x220C: type, 0xC, 0, one reserved word, offset relative
        # to FILE + 8, length. The embedded file lands at FILE + 0x20.
        if group is not None:
            embedded_len = len(group)
        elif war is not None:
            embedded_len = len(war)
        else:
            embedded_len = 16 if bank_file is None else len(bank_file)

        tables[INFO_FILE_ID] = (
            u32(1) + u32(0x220A) + u32(12)
            + u32(0x220C) + u32(0xC) + u32(0) + u32(0) + u32(embedded_rel)
            + u32(embedded_len)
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
    if group is not None:
        embedded_off = file_off + len(file_block)
        layout["embedded"] = embedded_off
        # The whole .bcgrp, whose own header carries its length (the field
        # Csar::Export reads at +12 before slicing the group out). Lift the
        # group-relative wave-archive length words into absolute offsets for
        # the overrun fixture below.
        file_block += group
        layout["group_war_lengths"] = [
            embedded_off + rel for rel in group_layout["war_length_words"]
        ]
    elif war is not None:
        embedded_off = file_off + len(file_block)
        layout["embedded"] = embedded_off
        file_block += war
        pad32(file_block)

        layout["war_end"] = embedded_off + len(war)

        # The sibling wave file starts on the next 0x20 boundary, after the wave
        # archive's last byte. Two values the fixture patches: where the wave
        # archive's one INFO wave record keeps its offset word (the record's
        # fields are the 0x1F00 marker, the offset relative to the archive's
        # FILE + 8, and the length; the INFO chunk sits at 0x40, behind a 12-byte
        # head), and the value of that word which names the sibling instead of
        # the archive's own wave.
        if sibling is not None:
            sibling_off = file_off + len(file_block)
            war_file_off = struct.unpack_from("<I", war, 36)[0]
            layout["war_record_offset"] = embedded_off + 0x40 + 12 + 4
            layout["war_sibling_record_offset"] = (sibling_off - embedded_off) - (war_file_off + 8)
            file_block += sibling
    elif sequence is not None:
        layout["embedded"] = file_off + len(file_block)
        file_block += sequence
    elif file_with_embedded:
        embedded_off = file_off + len(file_block)
        layout["embedded"] = embedded_off
        # 16 bytes of a bank-file header: magic, byte-order mark, header
        # length, version, then the file's own length (the field Csar::Export
        # reads at +12 before slicing the file out).
        if bank_file is None:
            file_block += b"CBNK" + b"\xFF\xFE" + u16(0x40) + u32(0x02010000) + u32(16)
        else:
            file_block += bank_file     # a whole bank instead of the header stub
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


def build_playable_archive(sequence, bank, war, track_mask=0xFFFF, more_banks=(), slots=None):
    """An archive both caesar and caesar-play take the whole way: one sequence
    (build_cseq bytes) bound to one bank (build_cbnk_instruments) whose waves sit
    in one wave archive (build_bcwar), each an internal file of the archive (file
    ids 0, 1 and 2). The sequence record is the one build_archive writes, with the
    sound's track allocation mask set; the bank and the sequence are both named
    "A" and the wave archive WARC_2.

    more_banks adds banks to the bank table after `bank` (file ids 3 and up; the
    k-th bank of the table is named "A", "B", "C"...). slots is the sequence's own
    bank-slot table, one bank-table index per slot (the record's counted table of
    bank ItemIds); left out, the record carries the count word 0 and the one
    bank 0, as it always did."""
    banks = [bank] + list(more_banks)
    files = [sequence, bank, war] + list(more_banks)
    bank_file_ids = [1] + [3 + k for k in range(len(more_banks))]
    names = [b"A", b"B", b"C", b"D", b"E"][:len(banks)]

    strg = bytearray(b"STRG")
    strg += u32(0)
    strg += u32(0x2400) + u32(0x10)
    strg += u32(0x2401) + u32(0x24)
    strg += u32(len(names))
    name_rel = 4 + 12 * len(names)
    for name in names:
        strg += u32(0x1F01) + u32(name_rel) + u32(len(name) + 1)
        name_rel += len(name) + 1
    for name in names:
        strg += name + b"\0"
    pad32(strg)
    strg[4:8] = u32(len(strg))

    strg_off = 0x40
    info_off = strg_off + len(strg)

    # Each file starts on a 0x20 boundary after the FILE block's 0x20-byte head;
    # the file records carry offsets relative to FILE + 8.
    rel_offsets = []
    cursor = 0x18
    for blob in files:
        rel_offsets.append(cursor)
        cursor += len(blob) + (-len(blob) % 0x20)

    # The sequence record (see build_archive): the bank reference at 0x44, the
    # track mask at 0x4C, the start offset at 0x54, the bank's index at 0x60.
    seq_record = bytearray(0x64 if slots is None else 0x60 + 4 * len(slots))
    seq_record[0:28] = (u32(0) + u32(0) + u32(0x7F) + u32(0x2203)
                        + u32(0x44) + u32(0) + u32(0))
    seq_record[0x4C:0x50] = u32(track_mask)

    if slots is not None:
        seq_record[0x5C:0x60] = u32(len(slots))
        for k, bank_index in enumerate(slots):
            seq_record[0x60 + 4 * k:0x64 + 4 * k] = u32(0x3000000 + bank_index)

    tables = dict((table_id, u32(0)) for table_id in INFO_TABLE_IDS)
    tables[INFO_CSEQ_ID] = info_table(0x2200, [bytes(seq_record)])
    tables[INFO_CBNK_ID] = info_table(0x2206, [
        u32(file_id) + u32(0) + u32(0) + u32(0) + u32(k)
        for k, file_id in enumerate(bank_file_ids)])
    tables[INFO_CWAR_ID] = info_table(0x2207, [u32(2) + u32(0) + u32(0)])
    tables[INFO_FILE_ID] = info_table(0x220A, [
        u32(0x220C) + u32(0xC) + u32(0) + u32(0) + u32(rel) + u32(len(blob))
        for rel, blob in zip(rel_offsets, files)])

    refs = bytearray()
    body = bytearray()
    cursor = INFO_REFS_SIZE
    for table_id in INFO_TABLE_IDS:
        refs += u32(table_id) + u32(cursor)
        body += tables[table_id]
        cursor += len(tables[table_id])
    refs += u32(INFO_END_ID) + u32(cursor)

    info = bytearray(b"INFO")
    info += u32(0)
    info += refs + body
    pad32(info)
    info[4:8] = u32(len(info))

    file_off = info_off + len(info)
    file_block = bytearray(b"FILE") + u32(0) + b"\0" * 24
    for blob in files:
        file_block += blob
        pad32(file_block)
    file_block[4:8] = u32(len(file_block))

    total = 0x40 + len(strg) + len(info) + len(file_block)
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

    return bytes(header + strg + info + file_block)


def build_cwsd(wave_ids=((0x05000000, 0),), info_flags=0x303, pad_byte=0, note_fields=False):
    """A wave sound file (Cwsd::Parse) holding one wave sound, laid out the way the
    corpus lays one out: a 0x20-byte header with a one-entry block table, the INFO
    block (the wave-id table, then the wave sound table), and the sound's own
    structures one after another -- its info (flags 0x303: pan, pitch, an offset to
    four send bytes, an offset to an ADSHR reference), one track holding one note
    event at position 0 with length 0, and one note info (wave index 0, no flags).
    The four bytes after the event are alignment padding; `pad_byte` writes into
    them, which no field accounts for.

    Returns (bytes, layout) where layout holds the absolute offsets the mutations
    patch.
    """
    layout = {}

    waveids_at = 0x38
    sounds_at = waveids_at + 4 + 8 * len(wave_ids)
    item_at = sounds_at + 12
    info_at = item_at + 0x18
    tracks_at = info_at + 0x2C
    notes_at = tracks_at + 0x30

    layout["waveids"] = waveids_at
    layout["info"] = info_at
    layout["pad"] = tracks_at + 0x2C

    body = bytearray()

    # INFO body: the two table references, offsets relative to the first byte
    # after the INFO header (0x28).
    body += u16(0x0100) + u16(0) + u32(waveids_at - 0x28)
    body += u16(0x0101) + u16(0) + u32(sounds_at - 0x28)

    body += u32(len(wave_ids))
    for item_id, wave in wave_ids:
        body += u32(item_id) + u32(wave)

    # The wave sound table: one reference to the item, relative to the table.
    body += u32(1) + u16(0x4900) + u16(0) + u32(12)

    # The item: its info, its track table and its note table, relative to the item.
    body += u16(0x4901) + u16(0) + u32(info_at - item_at)
    body += u16(0x0101) + u16(0) + u32(tracks_at - item_at)
    body += u16(0x0101) + u16(0) + u32(notes_at - item_at)

    # The info: flags, pan (centre), pitch (1.0), the offsets of the four send
    # bytes and of the ADSHR reference (from the info), then those: the sends
    # (main 127, one small effect send) padded to 8, the reference (type 0, offset
    # 8 from itself) and the five ADSHR bytes padded to 8.
    body += u32(info_flags) + u32(0x40) + struct.pack("<f", 1.0) + u32(0x14) + u32(0x1C)
    body += bytes([127, 2, 0, 0]) + b"\0" * 4
    body += u16(0) + u16(0) + u32(8)
    body += bytes([127, 127, 127, 127, 127]) + b"\0" * 3

    # The track table (one track), the track's reference to its event table, the
    # event table (one event) and the event: position 0, length 0, note 0. The
    # offsets are relative to each table.
    body += u32(1) + u16(0x4903) + u16(0) + u32(12)
    body += u16(0) + u16(0) + u32(8)
    body += u32(1) + u16(0x4904) + u16(0) + u32(12)
    body += struct.pack("<f", 0.0) + struct.pack("<f", 0.0) + u32(0)
    body += bytes([pad_byte]) * 4

    # The note table (one note) and the note info: wave 0 of the wave-id table,
    # and either no optional fields (every note in the corpus) or all five: the
    # original key, the volume, the pan, a pitch ratio and an ADSHR reference
    # (an offset from the note info to a reference, whose offset from itself
    # leads to the five bytes).
    body += u32(1) + u16(0x4902) + u16(0) + u32(12)

    if note_fields:
        body += u32(0) + u32(0x20F)
        body += u32(64) + u32(100) + u32(0x2020) + struct.pack("<f", 2.0) + u32(0x1C)
        body += u16(0) + u16(0) + u32(8)
        body += bytes([10, 20, 30, 40, 50]) + b"\0" * 3
    else:
        body += u32(0) + u32(0)

    info_length = 8 + len(body)
    total = 0x20 + info_length

    cwsd = bytearray(b"CWSD")
    cwsd += b"\xFF\xFE" + u16(0x20) + u32(0x01000100) + u32(total)
    cwsd += u16(1) + u16(0)
    cwsd += u16(0x6800) + u16(0) + u32(0x20) + u32(info_length)
    cwsd += b"INFO" + u32(info_length)
    cwsd += body

    return cwsd, layout


def build_wsd_archive(internal_files, groups, war_ids, sound_file):
    """An archive with wave sounds in it. `internal_files` are blobs the archive embeds
    directly (file ids 0..k-1, in order); `groups` are group blobs (build_bcgrp), also
    embedded directly (ids k..k+g-1) and each given its group record; `war_ids` are
    the file ids the INFO wave archive records name, in record order (a record's
    position is what a wave sound's wave-id table refers to); `sound_file` is the file
    id the one sound record names, which is called "A" (the one string) and plays wave
    sound 0 of that file. File records of type 0 (absent) fill the file table up to the
    highest id used, so the ids that live only inside a group are in range."""
    files = [bytes(b) for b in internal_files] + [bytes(g) for g in groups]
    first_group = len(internal_files)

    strg = bytearray(b"STRG")
    strg += u32(0)
    strg += u32(0x2400) + u32(0x10)
    strg += u32(0x2401) + u32(0x24)
    strg += u32(1)
    strg += u32(0x1F01) + u32(0x10) + u32(2)
    strg += b"A\0"
    pad32(strg)
    strg[4:8] = u32(len(strg))

    strg_off = 0x40
    info_off = strg_off + len(strg)

    rel_offsets = []
    cursor = 0x18
    for blob in files:
        rel_offsets.append(cursor)
        cursor += len(blob) + (-len(blob) % 0x20)

    # The sound record (Csar::Parse): the file id, a player id, the volume word, the
    # type 0x2202 (a wave sound), the offset of its detail from the record, a flags
    # word and the symbol index; then the detail, whose first word names the wave
    # sound (an index into the file's wave sound table).
    sound = bytearray(0x28)
    sound[0:28] = u32(sound_file) + u32(0) + u32(0x7F) + u32(0x2202) + u32(0x1C) + u32(0) + u32(0)
    sound[0x1C:0x28] = u32(0) + u32(1) + u32(1)

    tables = dict((table_id, u32(0)) for table_id in INFO_TABLE_IDS)
    tables[INFO_CSEQ_ID] = info_table(0x2200, [bytes(sound)])
    tables[INFO_CWAR_ID] = info_table(0x2207, [u32(war_id) + u32(0) + u32(0) for war_id in war_ids])
    file_records = [
        u32(0x220C) + u32(0xC) + u32(0) + u32(0) + u32(rel) + u32(len(blob))
        for rel, blob in zip(rel_offsets, files)]

    if groups:
        # A group record (its file id, the Assert'ed 1, symbol index 0) per group.
        tables[INFO_CGRP_ID] = info_table(0x2208, [
            u32(first_group + i) + u32(0x1) + u32(0) for i in range(len(groups))])

    while len(file_records) <= max(list(war_ids) + [sound_file]):
        file_records.append(u32(0))

    tables[INFO_FILE_ID] = info_table(0x220A, file_records)

    refs = bytearray()
    body = bytearray()
    cursor = INFO_REFS_SIZE
    for table_id in INFO_TABLE_IDS:
        refs += u32(table_id) + u32(cursor)
        body += tables[table_id]
        cursor += len(tables[table_id])
    refs += u32(INFO_END_ID) + u32(cursor)

    info = bytearray(b"INFO")
    info += u32(0)
    info += refs + body
    pad32(info)
    info[4:8] = u32(len(info))

    file_off = info_off + len(info)
    file_block = bytearray(b"FILE") + u32(0) + b"\0" * 24
    for blob in files:
        file_block += blob
        pad32(file_block)
    file_block[4:8] = u32(len(file_block))

    total = 0x40 + len(strg) + len(info) + len(file_block)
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

    return bytearray(header + strg + info + file_block)


def build_wave_sound_archive(cwsd, in_group=False, group_repeats=(), extra_files=(), sound_file=None):
    """The common shapes of build_wsd_archive: a wave archive (one PCM8 wave, named
    WARC_0 or WARC_1 by its record) and a wave sound file (`cwsd`), plus the one sound
    record that names the CWSD's wave sound 0: Csar::Export finds the file from the
    record and writes WSD_<id>/A.wav.

    By default both are internal files of the archive (wave archive file 0, CWSD
    file 1). With `in_group` both sit inside one group instead, the CWSD (file 2)
    listed BEFORE the wave archive (file 1) it plays: the group's walk must find the
    CWSD and convert it after the wave archive is stored. `group_repeats` lists
    further files the group holds under the CWSD's own file id (the same sound file
    repeated, or a different copy of it). `extra_files` are more blobs the archive
    embeds directly after the others (no record names them); `sound_file` overrides
    the file id the sound record names.
    """
    war = build_bcwar([build_cwav_pcm8()])

    if in_group:
        group, _ = build_bcgrp([(2, bytes(cwsd))] + [(2, bytes(r)) for r in group_repeats] + [(1, war)])

        return build_wsd_archive(list(extra_files), [group], [1], 2 if sound_file is None else sound_file)

    return build_wsd_archive([war, bytes(cwsd)] + list(extra_files), [], [0], 1 if sound_file is None else sound_file)


def build_named_archive(wars=(), banks=(), absent_banks=(), groups=(), absent_wars=(), seqs=(),
                        direct_seqs=()):
    """An archive whose INFO records carry the given symbols, so a name the archive
    format lets a record choose can be chosen: Csar::Parse reads each record's symbol
    index into the STRG table, and every output directory and file is named from it.

    `wars` are (symbol, samples) pairs, each a wave archive of the archive's own (one
    PCM8 wave of those samples); `absent_wars` are symbols of wave-archive records
    whose file is not in the archive's FILE table, listed AHEAD of `wars` so the
    external record is the first claimant of a symbol an internal one shares (it
    keeps the bare name; whether anything is written under it depends on a group
    holding its file); `banks` are symbols of
    banks of its own (an empty bank, converted to a .sf2); `absent_banks` are symbols
    of bank records whose file is not in the archive's FILE table, the bank itself
    living in an extra group (called "G") under the record's file id, as a real
    archive's group-resident banks do; `seqs` are (symbol, commands) pairs, the same
    shape for sequences (a minimal CSEQ of those commands, so the group converts it
    and writes a .mid); `direct_seqs` are (symbol, commands) pairs for sequences the
    archive holds itself (Csar::Export's own pass converts them, against bank record 0,
    so pass at least one bank with them); `groups` are (symbol, [(file id, blob)]) pairs,
    each an embedded group. File ids follow the file table: absent wave archives, wave
    archives, banks, absent banks, sequences, direct sequences, then groups.
    """
    files = []          # blobs, None for an absent file
    war_records = []
    bank_records = []
    seq_records = []
    group_records = []
    symbols = []

    def symbol_index(symbol):
        if symbol not in symbols:
            symbols.append(symbol)
        return symbols.index(symbol)

    for symbol in absent_wars:
        war_records.append(u32(len(files)) + u32(0) + u32(1) + u32(symbol_index(symbol)))
        files.append(None)

    for symbol, samples in wars:
        war_records.append(u32(len(files)) + u32(0) + u32(1) + u32(symbol_index(symbol)))
        files.append(build_bcwar([build_cwav_pcm8(samples=samples)]))

    for symbol in banks:
        bank_records.append(u32(len(files)) + u32(0) + u32(0) + u32(0) + u32(symbol_index(symbol)))
        files.append(build_cbnk_empty())

    absent_ids = []
    for symbol in absent_banks:
        absent_ids.append(len(files))
        bank_records.append(u32(len(files)) + u32(0) + u32(0) + u32(0) + u32(symbol_index(symbol)))
        files.append(None)

    # A sequence record whose file is absent: Csar::Parse reads the record's seven
    # words (the type 0x2203 and the bank-reference offset 0x44 among them) and
    # reads nothing through the bank reference, because the file is not there, so
    # no bank tail is needed. The sequence itself lives in the extra group below,
    # under the record's file id, and Cgrp::Export converts it (Csar's own pass
    # skips a file it does not hold).
    seq_group_files = []
    for symbol, commands in seqs:
        file_id = len(files)
        seq_group_files.append((file_id, build_cseq(commands)))
        seq_records.append(u32(file_id) + u32(0) + u32(0x7F) + u32(0x2203)
                           + u32(0x44) + u32(0) + u32(symbol_index(symbol)))
        files.append(None)

    # A sequence the archive holds: the record build_archive describes (the bank
    # reference at 0x44, track mask and start offset zero, bank index 0 at 0x60).
    for symbol, commands in direct_seqs:
        record = bytearray(0x64)
        record[0:28] = (u32(len(files)) + u32(0) + u32(0x7F) + u32(0x2203)
                        + u32(0x44) + u32(0) + u32(symbol_index(symbol)))
        seq_records.append(bytes(record))
        files.append(build_cseq(commands))

    group_blobs = [(symbol, build_bcgrp(group_files)[0]) for symbol, group_files in groups]
    if absent_ids:
        group_blobs.append(("G", build_bcgrp([(file_id, build_cbnk_empty()) for file_id in absent_ids])[0]))
    if seq_group_files:
        group_blobs.append(("G", build_bcgrp(seq_group_files)[0]))

    for symbol, blob in group_blobs:
        group_records.append(u32(len(files)) + u32(0x1) + u32(symbol_index(symbol)))
        files.append(blob)

    # STRG: the symbols as one string table. Entry offsets are relative to the table
    # (STRG + 0x18); the lookup tree Parse keeps as an opaque span starts after the
    # strings, on a word boundary.
    table = bytearray(u32(len(symbols)))
    strings = bytearray()
    for symbol in symbols:
        # A symbol is text (written as UTF-8) or, to name bytes that are not text,
        # the bytes themselves.
        raw = (symbol.encode("utf-8") if isinstance(symbol, str) else bytes(symbol)) + b"\0"
        table += u32(0x1F01) + u32(4 + 12 * len(symbols) + len(strings)) + u32(len(raw))
        strings += raw

    tree = (0x10 + len(table) + len(strings) + 3) // 4 * 4
    strg = bytearray(b"STRG")
    strg += u32(0)
    strg += u32(0x2400) + u32(0x10)
    strg += u32(0x2401) + u32(tree)
    strg += table + strings
    pad32(strg)
    strg[4:8] = u32(len(strg))

    strg_off = 0x40
    info_off = strg_off + len(strg)

    rel_offsets = []
    cursor = 0x18
    for blob in files:
        rel_offsets.append(cursor)
        if blob is not None:
            cursor += len(blob) + (-len(blob) % 0x20)

    file_records = [
        u32(0) if blob is None else
        u32(0x220C) + u32(0xC) + u32(0) + u32(0) + u32(rel) + u32(len(blob))
        for rel, blob in zip(rel_offsets, files)]

    tables = dict((table_id, u32(0)) for table_id in INFO_TABLE_IDS)
    if war_records:
        tables[INFO_CWAR_ID] = info_table(0x2207, war_records)
    if bank_records:
        tables[INFO_CBNK_ID] = info_table(0x2206, bank_records)
    if seq_records:
        tables[INFO_CSEQ_ID] = info_table(0x2200, seq_records)
    if group_records:
        tables[INFO_CGRP_ID] = info_table(0x2208, group_records)
    tables[INFO_FILE_ID] = info_table(0x220A, file_records)

    refs = bytearray()
    body = bytearray()
    cursor = INFO_REFS_SIZE
    for table_id in INFO_TABLE_IDS:
        refs += u32(table_id) + u32(cursor)
        body += tables[table_id]
        cursor += len(tables[table_id])
    refs += u32(INFO_END_ID) + u32(cursor)

    info = bytearray(b"INFO")
    info += u32(0)
    info += refs + body
    pad32(info)
    info[4:8] = u32(len(info))

    file_off = info_off + len(info)
    file_block = bytearray(b"FILE") + u32(0) + b"\0" * 24
    for blob in files:
        if blob is not None:
            file_block += blob
            pad32(file_block)
    file_block[4:8] = u32(len(file_block))

    total = 0x40 + len(strg) + len(info) + len(file_block)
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

    return bytearray(header + strg + info + file_block)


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


def build_strg_first_offset_outside():
    # Csar::Parse, the STRG record loop: each record carries the string's
    # placement, and the first string is read from where the records end, not
    # from that placement. Its offset word is 0x100000 here, far outside the
    # file; Csar::Serialize writes every string back at its placement, so a
    # placement nobody validated is a write past the output buffer.
    data, layout = build_archive()
    put32(data, layout["strg_entry_length"] - 4, 0x100000)
    return data


def build_file_offset_outside():
    # Csar::Parse, the header: the 0x2002 reference's offset word places the
    # FILE block. Parse reaches embedded files through it only when a record
    # needs one, and this archive has none, so nothing read there; but
    # Csar::Serialize writes the FILE block's header back at that placement.
    data, layout = build_archive()
    put32(data, 0x30, 0x100000)
    return data


def build_bank_control():
    # A whole (empty) bank in place of the header stub: it parses, converts and
    # re-serialises, which the stub never could.
    return build_archive(bank=True, file_with_embedded=True, bank_file=build_cbnk_empty())[0]


def build_bank_info_placement_past_end():
    # Cbnk::Parse reads the INFO chunk right after the header whatever the
    # placement word says, and uses the word only to reach the two tables. With
    # the placement at 44 and both table offsets 0 the two count words are read
    # at 52, inside the 64-byte bank (a zero there), so the tables look fine;
    # the 24-byte INFO header Cbnk::Serialize writes back at 44 does not fit.
    bank = build_cbnk_empty(info_offset=44, table_offsets=(0, 0))
    return build_archive(bank=True, file_with_embedded=True, bank_file=bank)[0]


def build_bank_war_index_past_table():
    # Cbnk::Parse, the wave table: the one wave names wave-archive position
    # 0xFFFF (item id 0x500FFFF) in an archive with no wave-archive records, so
    # the index check fires at parse (ParseContext::Error, "A wave archive index
    # below the wave-archive count"). Before #42 item B the index was only
    # resolved at export, which failed there with a missing-file error instead.
    bank = bytearray(build_cbnk_instruments(1))
    put32(bank, 0x3C, 0x500FFFF)      # header 0x20 + INFO header 8 + table offset 16 + count 4
    return build_archive(bank=True, file_with_embedded=True, bank_file=bytes(bank))[0]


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


def build_group_control():
    # Not a failure fixture: Csar::Export's group loop recurses into a .bcgrp
    # holding two wave archives with distinct file ids, so both are stored in
    # the archive's shared Cwars map, dumped as .bcwar, and decoded (one tiny
    # PCM8 wave each). This is the base the two fixtures below mutate, and it
    # proves the synthetic group itself converts completely.
    return build_archive(group_wars=(1, 2))[0]


def build_group_warc_id_collision():
    # Cgrp::Export's wave-archive store: the second archive reuses the first's
    # file id, so the store into the shared Cwars map displaces the Cwar
    # already sitting there. A third archive with its own id follows, so the
    # group must still be able to read its own bytes after the collision --
    # and the displaced object is freed rather than leaked.
    return build_archive(group_wars=(1, 1, 2))[0]


def build_group_file_overrun():
    # The collision archive with the last wave archive's whole-file length word
    # (the one Cgrp::Export reads at blob + 12, then CheckBounds'es against the
    # group's own span) set to 1 MiB in a group of a few hundred bytes: bounds
    # are still enforced against the group after the collision.
    data, layout = build_archive(group_wars=(1, 1, 2))
    put32(data, layout["group_war_lengths"][-1], 0x00100000)
    return data


def build_direct_war_control():
    # Not a failure fixture: Csar::Export builds a Cwar over the archive's one
    # internal file (a wave archive holding one wave) and decodes that wave. A
    # second, complete wave file follows the wave archive in the FILE block, as a
    # neighbouring file would in a real archive. This is the base the fixture
    # below mutates; it proves the synthetic archive converts completely.
    return build_archive(direct_war=True)[0]


def build_direct_war_wave_past_end():
    # Cwar::Export, the wave-record CheckBounds: the wave archive's one wave
    # record is re-pointed at the neighbouring wave file, so the span it names
    # starts past the wave archive's own end while still lying inside the .bcsar
    # the archive borrows its bytes from. Nothing else changes. A read is held to
    # the buffer of the object making it, so the wave archive may not read its
    # neighbour's bytes as its own wave.
    data, layout = build_archive(direct_war=True)
    put32(data, layout["war_record_offset"], layout["war_sibling_record_offset"])
    return data


def build_group_length_past_end():
    # Csar::Export, the group slice: the group's own length word (read at +12 of
    # the file) is 256 MiB in a file of under a kilobyte, so the CheckBounds
    # before the slice fails. The group's INFO chunk offset is also moved to
    # 128 MiB, inside the declared length and far outside the archive: a reader
    # that trusts the declared length as the group's extent follows that offset
    # into memory the archive does not own, which is what caesar-roundtrip does
    # when it walks the group's file table.
    data, layout = build_archive(group_wars=(1, 2))
    put32(data, layout["embedded"] + 12, 0x10000000)
    put32(data, layout["embedded"] + 24, 0x08000000)
    return data


def build_adpcm_wave_archive(sample_count):
    # The direct wave archive base with its one wave swapped for a DSP-ADPCM wave
    # of `sample_count` samples and no neighbouring file: the wave is the last
    # thing in the wave archive and the wave archive the last thing in the .bcsar,
    # so the wave's final byte is the file's final byte. The same ten bytes of
    # frames back every count; only the loopEnd word differs between fixtures.
    data, layout = build_archive(
        direct_war=True, war_wave=build_cwav_dsp_adpcm(sample_count), war_sibling=False)

    if layout["war_end"] != len(data):
        raise HarnessError("the wave archive does not end where the .bcsar does")

    return data


def build_direct_adpcm_control():
    # Not a failure fixture: Cwav::Parse decodes 16 DSP-ADPCM samples, a full
    # 14-sample frame and a frame of two, which takes exactly the ten bytes the
    # wave holds (exit 0, one decoded wave). This is the base the fixture below
    # mutates.
    return build_adpcm_wave_archive(16)


def build_direct_adpcm_odd_sample_past_end():
    # Cwav::Parse, the DSP-ADPCM decode: the wave declares 17 samples, so its
    # last frame holds three. The first sample of each pair reads its byte, the
    # second reads the same byte again and moves on, so the third sample reads a
    # byte of its own -- the eleventh, one past the wave's last byte, which is
    # also the .bcsar's last byte. That third sample is the first of its pair, the
    # read that does not advance. Nothing else changes from the control.
    return build_adpcm_wave_archive(17)


def build_direct_seq_control():
    # Not a failure fixture: Csar::Export converts the archive's one sequence
    # (three commands and a Fin, one label) into a .bcseq and a .mid, exit 0 with
    # nothing reported. This is the base the two fixtures below mutate; it proves
    # the synthetic sequence itself converts and round-trips.
    return build_archive(sequence=build_cseq())[0]


def build_direct_seq_labl_length_past_end():
    # Cseq::Parse, the LABL section: the header and the section's own length word
    # agree on 0xFFFFFF00 (nearly 4 GiB) in a file of 160 bytes, so the Assert
    # that the two match holds and nothing else in Parse reads the length.
    # Cseq::Serialize pads the section out to it, which is what makes
    # caesar-roundtrip allocate gigabytes; the converter itself never uses it and
    # used to convert the sequence without a word. The sequence's own bytes are
    # the control's. A DATA section declared that long has no fixture of its own:
    # Parse's command walk runs off the end of the buffer for it and fails the
    # bounds check whether or not the length is checked, so it passes either way.
    return build_archive(sequence=build_cseq(labl_length=0xFFFFFF00))[0]


def build_direct_seq_labels_share_a_record():
    # Cseq::Parse, the label table: three entries that all point at the one
    # record. Parse keeps a name per entry and Cseq::Serialize writes a record
    # per entry, so the labels it would write no longer fit the section they
    # came from; with thousands of entries and a large name, caesar-roundtrip's
    # output grew to hundreds of megabytes from a file of a few kilobytes. Every
    # read stays inside the file, so no bounds check sees it.
    return build_archive(sequence=build_cseq(label_entries=3))[0]


def build_group_seq_control():
    # Not a failure fixture: a group whose first file is a sequence and whose next
    # two are wave archives. Cgrp::Export builds the sequence (its frame goes onto
    # the parse context) and then both wave archives (their frames sit above it);
    # the sequence is parsed and converted last. Exit 0 with nothing reported.
    return build_archive(group_wars=(1, 2), group_sequence=build_cseq())[0]


def build_group_seq_warning():
    # Cseq::Export's -w warnings, by position, for a sequence that sits below its
    # group's wave archives on the parse context's frame list: the sequence carries
    # a command Export cannot render (0xB1), so under -w it prints one warning,
    # and the line that says which file it is in has to name the sequence, not the
    # wave archive that was pushed last.
    return build_archive(group_wars=(1, 2), group_sequence=build_cseq(CSEQ_WITH_HOLD))[0]


def build_kit_program_change():
    # Not a failure fixture: a bank of two instruments, 0 a melodic sound and 1 a
    # drum kit (type 0x6002, four keys), and a sequence whose track 0 -- MIDI
    # channel 0, not the GM drum channel -- selects instrument 1 with a program
    # change and plays one note. The .mid's program change must land on a preset
    # of the .sf2 that plays the kit (see check_kit_reachable).
    waves = [build_cwav_pcm8(bytes([0x40, 0xC0]) * 32, sample_rate=32728, looped=True),
             build_cwav_pcm8(bytes([0x40, 0xC0]) * 8, sample_rate=32728, looped=True)]
    program_1 = bytes([0x81, 0x01])
    note = bytes([0x3C, 0x64, 0x18])
    return build_playable_archive(build_cseq(program_1 + note + bytes([0xFF])),
                                  build_cbnk_instruments(2, kit_keys={1: 4}),
                                  build_bcwar(waves), track_mask=0x1)


def build_kit_first_key():
    # Not a failure fixture: a bank whose instrument 1 is a drum kit over keys
    # 36..39 (type 0x6002, first key 36, last key 39). The kit's zones must sit on
    # those keys (check_kit_keys). A reader of the two key bytes as one big-endian
    # count (36 * 256 + 39, plus one) walks thousands of notes past the bank.
    waves = [build_cwav_pcm8(bytes([0x40, 0xC0]) * 32, sample_rate=32728, looped=True),
             build_cwav_pcm8(bytes([0x40, 0xC0]) * 8, sample_rate=32728, looped=True)]
    return build_playable_archive(build_cseq(bytes([0x81, 0x01, 0x24, 0x64, 0x18, 0xFF])),
                                  build_cbnk_instruments(2, kit_keys={1: (36, 4)}),
                                  build_bcwar(waves), track_mask=0x1)


def build_bank_note_flags_without_volume():
    # Not a failure fixture: a bank of two instruments playing the same wave with
    # the same parameters (root key 62, pan 30, a distinctive envelope). Instrument
    # 0's region writes every parameter (flags 0x21F, the only flags word the
    # corpus holds) with volume 127; instrument 1's leaves the volume out (flags
    # 0x21D), so the engine plays its default, 127, and every later parameter sits
    # one slot earlier -- the envelope reference at region + 0x1C, the curve at
    # + 0x24, not the + 0x28 the 0x21F layout fixes. Both instruments must convert
    # to the same SF2 zone (check_same_zones). The zero tail keeps a reader of the
    # fixed 0x21F layout inside the bank, so it misreads instead of refusing.
    adshr = (100, 90, 80, 10, 70)
    full = velocity_region(0, flags=0x21F, key=62, volume=127, pan=30, adshr=adshr)
    no_volume = velocity_region(0, flags=0x21D, key=62, pan=30, adshr=adshr)
    waves = [build_cwav_pcm8(bytes([0x40, 0xC0]) * 32, sample_rate=32728, looped=True)]
    bank = build_cbnk_instruments(2, wave_indices=[0, 0],
                                  note_bodies={0: direct_note_body(full), 1: direct_note_body(no_volume)})
    return build_playable_archive(build_cseq(bytes([0x81, 0x00, 0x3C, 0x64, 0x18, 0xFF])), bank,
                                  build_bcwar(waves), track_mask=0x1)


def build_direct_wsd_control():
    # Not a failure fixture: a wave sound file of the archive's own, one wave
    # sound that plays wave 0 of the archive's wave archive, named by one sound
    # record. Csar::Export finds the file from the record, converts it after the
    # walk, and writes the wave sound as A.wav (the record's symbol), which the
    # control's marker looks for in the echo. Exit 0.
    return build_wave_sound_archive(build_cwsd()[0])


def build_group_wsd_control():
    # Not a failure fixture: the wave sound file lives in a group, listed ahead of
    # the wave archive it plays. Cgrp::Export registers the file (it cannot convert
    # it yet: the wave archive is stored later in the same walk), and Csar::Export
    # converts it once the walk is over, so the wave resolves and A.wav is written.
    # A converter that converted at the point the group met the file would find no
    # wave archive and write nothing.
    return build_wave_sound_archive(build_cwsd(wave_ids=((0x05000000, 0),))[0], in_group=True)


def build_group_wsd_variants():
    # CwsdSet::Convert: the group holds two different files under one file id (here
    # they differ in a padding byte; in the corpus, a game's groups each carry their
    # own copy of a shared wave sound file, naming their own wave archive). Both are
    # converted, the second into WSD_2_2, so A.wav is written in both folders.
    return build_wave_sound_archive(build_cwsd()[0], in_group=True,
                                    group_repeats=[build_cwsd(pad_byte=0xAB)[0]])


def build_group_wsd_identical_repeat():
    # The same group, with the second file a byte-for-byte repeat of the first: it
    # is converted once, so there is a WSD_2 and no WSD_2_2.
    return build_wave_sound_archive(build_cwsd()[0], in_group=True,
                                    group_repeats=[build_cwsd()[0]])


def build_direct_wsd_gap_roundtrip():
    # Cwsd::Parse keeps a run of bytes no field accounts for if any of them is
    # non-zero, and Cwsd::Serialize lays it back: the alignment padding after the
    # note event holds four 0xAB bytes. The converter is not bothered by them (exit
    # 0); the round-trip must reproduce the file byte for byte, which it can only do
    # if the gap span survives the parse and the poisoned source.
    return build_wave_sound_archive(build_cwsd(pad_byte=0xAB)[0])


def build_direct_wsd_note_fields_roundtrip():
    # Cwsd::Parse, the note info's optional fields: no note in the corpus sets a
    # flag (the sound's own info carries every parameter), so nothing real reaches
    # these branches. The note here sets all five -- original key, volume, pan,
    # pitch and an ADSHR reference -- and the round-trip must reproduce them in the
    # order Parse read them. The converter writes the wave sound too (volume and
    # pitch applied, the note pan counted as not applied).
    return build_wave_sound_archive(build_cwsd(note_fields=True)[0])


def build_direct_wsd_unknown_flags():
    # Cwsd::Parse, the wave sound info's flags: a bit the parser has no field for
    # would put an unknown number of words in the way of the ones after it, so the
    # flag word is refused rather than read past. The refusal is one file's notice
    # ("could not be read"): its raw .bcwsd dump stays, its wave sounds are not
    # converted, and the rest of the archive (here the wave archive's wave and the
    # .log) is written as usual with exit 0.
    return build_wave_sound_archive(build_cwsd(info_flags=0x303 | 0x1000)[0])


def build_direct_wsd_table_count_past_end():
    # Cwsd::Parse, the wave-id table: a count of 0x7FFFFFFF entries (16 GiB of
    # table) in a file of a few hundred bytes. The table is checked against the
    # file before any entry is read (the reader's "archive damaged", thrown), not
    # walked until a read runs off the end; Convert turns the throw into the same
    # notice as a refusal, with the raw dump kept and the rest of the archive written.
    cwsd, layout = build_cwsd()
    put32(cwsd, layout["waveids"], 0x7FFFFFFF)
    return build_wave_sound_archive(cwsd)


def build_direct_wsd_orphan_past_end():
    # Csar::Export, a FILE-table entry no sound record names that starts with CWSD
    # and whose own length word (at +0xC) runs 256 MiB past the archive: a notice
    # ("runs past the end"), not converted and not dumped (its bytes are not all in
    # the archive), with the archive's other output (the real wave sound beside it,
    # the wave archive's wave, the .log) written as usual with exit 0.
    orphan = bytearray(b"CWSD" + b"\xFF\xFE" + u16(0x20) + u32(0x01000100) + u32(0x10000000) + b"\0" * 16)
    return build_wave_sound_archive(build_cwsd()[0], extra_files=[orphan])


def build_direct_wsd_record_names_other_file():
    # Csar::Export, a 0x2202 record whose file is not a wave sound file: it names the
    # archive's wave archive (a CWAR, file 0), which used to be handed to the CWSD
    # reader and refused as an error. Now it is a notice, the wave archive converts as
    # usual, and the CWSD that no record names is still converted (under its index).
    return build_wave_sound_archive(build_cwsd()[0], sound_file=0)


def build_group_wsd_past_end():
    # Cgrp::Export, a wave sound file whose own length word runs 256 MiB past its
    # group: a notice, not converted and not dumped, while the group's other CWSD (a
    # sound file ahead of it, under the same file id) and its wave archive convert.
    # Exit 0, WSD_2/A.wav written, no WSD_2_2.
    oversize = bytearray(build_cwsd(pad_byte=0xAB)[0])
    put32(oversize, 0x0C, 0x10000000)
    return build_wave_sound_archive(build_cwsd()[0], in_group=True, group_repeats=[oversize])


# PCM8 samples of the two wave archives below, as the wave sound's .wav carries them
# (each byte is the high byte of a 16-bit little-endian sample).
FIRST_SAMPLES = b"\x20\x60\xA0\xE0"
SECOND_SAMPLES = b"\x11\x55\x99\xDD"
FIRST_PCM = b"\x00\x20\x00\x60\x00\xA0\x00\xE0"
SECOND_PCM = b"\x00\x11\x00\x55\x00\x99\x00\xDD"


def build_two_groups_own_wars():
    # Two groups, each holding the SAME wave sound file (file 4) and its own wave
    # archive under the SAME file id (3) with different samples. A wave sound
    # resolves against the wave archives of the group it came from: the first group's
    # sound plays its own samples (WSD_4/A.wav) and the second's plays the second
    # group's (WSD_4_2/A.wav). Converted after the whole walk against the last
    # group's copy, both would have played the second's.
    cwsd = bytes(build_cwsd()[0])
    first, _ = build_bcgrp([(4, cwsd), (3, build_bcwar([build_cwav_pcm8(samples=FIRST_SAMPLES)]))])
    second, _ = build_bcgrp([(4, cwsd), (3, build_bcwar([build_cwav_pcm8(samples=SECOND_SAMPLES)]))])
    return build_wsd_archive([], [first, second], [3], 4)


def build_group_wsd_war_in_later_group():
    # A group's wave sound file plays a wave archive (file id 3) that only a LATER
    # group stores: the first group's table cannot resolve it when that group ends,
    # so the wave sound waits for the last pass and resolves against the finished
    # table. (Without the wait it is reported as a wave the run does not hold and
    # nothing is written.)
    first, _ = build_bcgrp([(4, bytes(build_cwsd()[0]))])
    second, _ = build_bcgrp([(3, build_bcwar([build_cwav_pcm8(samples=SECOND_SAMPLES)]))])
    return build_wsd_archive([], [first, second], [3], 4)


def build_direct_wsd_copy_beside_group_copy():
    # The archive embeds a wave sound file (file 0) and a group holds a byte-identical
    # copy of it (also file id 0) with the wave archive both play (id 3). They are
    # different files resolving against different tables -- the group's against its
    # own, the archive's against the finished one -- so each is converted: the group's
    # at the end of its walk (WSD_0), the archive's in the last pass (WSD_0_2).
    cwsd = bytes(build_cwsd()[0])
    group, _ = build_bcgrp([(0, cwsd), (3, build_bcwar([build_cwav_pcm8()]))])
    return build_wsd_archive([cwsd], [group], [3], 0)


def build_direct_wsd_war_in_later_group():
    # The archive's own wave sound file (file 0) plays a wave archive (file id 3)
    # that only a group, listed after it, holds: the archive's own files are converted
    # once every group has stored its wave archives, so the wave resolves.
    group, _ = build_bcgrp([(3, build_bcwar([build_cwav_pcm8(samples=SECOND_SAMPLES)]))])
    return build_wsd_archive([build_cwsd()[0]], [group], [3], 0)


THIRD_SAMPLES = b"\x30\x70\xB0\xF0"


def build_warc_symbol_dotdot():
    # Csar::Export, the direct wave archive's folder: composed as <archive folder> /
    # <symbol>, so a symbol of ".." made it the folder above the archive's own and the
    # wave archive's dump and waves landed beside the archive folder.
    return build_named_archive(wars=[("..", FIRST_SAMPLES)])


def build_bank_symbol_dotdot():
    # The same for a bank of the archive's own: its folder, .bcbnk and .sf2.
    return build_named_archive(banks=[".."])


def build_group_bank_symbol_dotdot():
    # Cgrp::Export, a group-resident bank: the group has only the file id, so it takes
    # the name the INFO record gave that id (Csar's name table). The record's symbol is
    # "..", so the group's bank folder was the folder above the archive's.
    return build_named_archive(absent_banks=[".."])


def build_warc_symbol_collision():
    # Three wave archives of different waves whose symbols are one name (twice, and once
    # in another case, which a case-insensitive file system folds onto it): each is a
    # different record with its own file id, so each must keep its folder and its wave.
    return build_named_archive(wars=[("W", FIRST_SAMPLES), ("W", SECOND_SAMPLES), ("w", THIRD_SAMPLES)])


def build_bank_symbol_collision():
    # The same three names for banks of the archive's own: each keeps its .bcbnk and .sf2.
    return build_named_archive(banks=["B", "B", "b"])


def build_group_bank_symbol_collision():
    # The same three names for banks that live in a group: the group's walk names each
    # from Csar's name table, which must hold three different names for three files.
    return build_named_archive(absent_banks=["B", "B", "b"])


def build_group_symbol_collision():
    # Two groups with one symbol: each is dumped as <symbol>.bcgrp, so the second
    # overwrote the first's file. Each holds a wave archive of its own (ids 100 and 101).
    return build_named_archive(groups=[
        ("G", [(100, build_bcwar([build_cwav_pcm8(samples=FIRST_SAMPLES)]))]),
        ("G", [(101, build_bcwar([build_cwav_pcm8(samples=SECOND_SAMPLES)]))]),
    ])


def build_warc_fallback_collision():
    # Cgrp::Export's nameFor: a direct wave archive whose symbol is literally "WARC_5"
    # and a group holding an UNNAMED wave archive of file id 5. The group's numeric
    # fallback name (TypedName of the id) never took part in Csar::Parse's UniqueNames
    # pass, so it came out "WARC_5" too: both wrote WARC_5/WARC_5.bcwar and the group's
    # later write replaced the archive's. The fallback is checked against the names the
    # pass settled on for the kind and suffixed apart, so both wave archives survive.
    return build_named_archive(
        wars=[("WARC_5", FIRST_SAMPLES)],
        groups=[("G", [(5, build_bcwar([build_cwav_pcm8(samples=SECOND_SAMPLES)]))])],
    )


def build_group_warc_symbol_collision():
    # Csar::Parse's makeNamesUnique: a wave archive that lives in a group has no
    # file of its own in the archive's FILE table, yet the group writes it under the
    # name its record got. Here it (file id 0, held by group G) and a direct wave
    # archive share the symbol "W": both must take part in the collision pass, or the
    # two write one W/W.bcwar and one wave archive is lost.
    return build_named_archive(
        absent_wars=["W"], wars=[("W", FIRST_SAMPLES)],
        groups=[("G", [(0, build_bcwar([build_cwav_pcm8(samples=SECOND_SAMPLES)]))])],
    )


def build_group_warc_takes_bank_symbol():
    # Cgrp::Export's nameFor, the kind half of the lookup: a bank record of file
    # id 1 carries the symbol "X" and a group holds a wave archive under that same
    # file id, while the direct wave archive of symbol "X" is file 0. The name
    # table Csar hands a group was keyed by file id alone and the bank table is
    # filled after the wave-archive one, so the group's wave archive was handed
    # the bank's "X" and wrote X/X.bcwar over the direct wave archive's. Keyed by
    # kind, the group finds no WARC record for the id, falls back to WARC_1, and
    # both wave archives survive (the group-resident bank of the second group
    # still takes "X", the name its own kind's record chose).
    return build_named_archive(
        wars=[("X", FIRST_SAMPLES)],
        absent_banks=["X"],
        groups=[("G", [(1, build_bcwar([build_cwav_pcm8(samples=SECOND_SAMPLES)]))])],
    )


# The commands of the two group sequences below: the same shape (two notes, a
# rest, a Fin) whose FIRST notes differ, key 60 against key 64, so the two .mid
# files they convert to are told apart by read_first_midi_note.
SEQ_LOW = bytes([0x3C, 0x64, 0x18, 0x3E, 0x64, 0x18, 0x80, 0x18, 0xFF])
SEQ_HIGH = bytes([0x40, 0x64, 0x18, 0x41, 0x64, 0x18, 0x80, 0x18, 0xFF])


def build_group_seq_symbol_collision():
    # Cgrp::Export's sequence path: two group-resident sequences whose INFO
    # records share the symbol "S". A group sequence writes <name>.bcseq straight
    # into the archive's folder and its .mid beside it, and nothing claimed the
    # name -- the claimed-name suffixing lived in Csar::Export's own sequence
    # pass, and SEQ is not one of the kinds the group's fallback check knows --
    # so the second sequence's files replaced the first's. The claim table is
    # shared with the archive's own pass now, so the second keeps its own files.
    return build_named_archive(seqs=[("S", SEQ_LOW), ("S", SEQ_HIGH)])


def build_direct_seq_case_collision():
    # Csar::Export's own sequence pass claimed output paths by exact string, so two
    # sequences the archive holds whose symbols differ only in case ("Bgm", "bgm")
    # wrote one Bgm.mid on Windows and macOS (the second replacing the first) while
    # Linux kept two. The claim keys are case-folded now, as the other passes' are,
    # so the second is suffixed apart on every system (#81).
    return build_named_archive(banks=["B"], direct_seqs=[("Bgm", SEQ_LOW), ("bgm", SEQ_HIGH)])


def build_bank_symbol_reserved_device():
    # Windows reads CON, NUL, COM1 (and the same with any extension) as devices, not as
    # names a folder or file can have: a bank so named was not written where it is
    # expected, or not at all.
    return build_named_archive(banks=["CON", "NUL", "COM1", "aux.x"])


def build_bank_symbol_trailing_dot_space():
    # Windows drops a name's trailing dots and spaces, so "dot." and "dot" would be one
    # folder there (and two on a file system that keeps them): the banks must come out
    # as four separate folders on both.
    return build_named_archive(banks=["dot.", "dot", "space ", "space"])


def build_bank_symbol_empty():
    # Two banks whose symbol is the empty string: a name of nothing made the bank's
    # folder the archive's own, so both banks wrote the same loose .bcbnk and .sf2.
    return build_named_archive(banks=["", ""])


def build_empty_file():
    # The Csar constructor: ParseContext::RequireOpen rejects a zero-length file
    # (the other half is the missing-file case below).
    return b""


def build_missing_file():
    # The Csar constructor: ParseContext::RequireOpen rejects a path that cannot
    # be opened. Returning None tells the runner to write nothing at all.
    return None


# ---------------------------------------------------------------------------
# Standalone child files: a .bcwav, .bcwar, .bcbnk, .bcseq or .bcgrp given to
# caesar on its own, with no archive around it. main sniffs the magic (never the
# name) and ExtractChild converts it. Each fixture's `ext` is the file's name
# suffix and its `check` looks at what was written under -o.
# ---------------------------------------------------------------------------


def build_standalone_cwav_ima():
    # ExtractChild -> Cwav::Parse/ExportWav on a codec-3 wave. The one fixture whose
    # output bytes are pinned: the 16-bit PCM must equal IMA_EXPECTED_PCM, which came
    # from vgmstream, not from caesar (see IMA_CODES).
    return build_cwav_ima(IMA_CODES)


def build_standalone_cwav_adpcm_offset_outside():
    # The channel record's ADPCM-block offset (0x74: the record sits at 0x68, the
    # word is its fourth) names a place far outside the file. Cwav::Parse reads the
    # block through its own buffer's bounds check, reached through ExtractChild.
    data = bytearray(build_cwav_ima(IMA_CODES))
    put32(data, 0x74, 0x10000000)
    return bytes(data)


def build_standalone_cwar():
    # ExtractChild -> Cwar::Parse/Export: a wave archive of one PCM8 wave.
    return build_bcwar([build_cwav_pcm8()])


def build_standalone_cseq():
    # ExtractChild -> Cseq::Parse once, Export per label: this bank's one label
    # names offset 0, so the one .mid goes under the folder named for the input
    # and is named for the label.
    return build_cseq()


def build_standalone_cseq_no_labels():
    # The same single-entry sequence with an empty label table: no label names an
    # entry point, so the file keeps the one <stem>.mid from the top of the data.
    # An empty `labels` (rather than label_entries=0) leaves the section zero
    # filled past its count word, which is what Cseq::Serialize writes back.
    return build_cseq(labels=[])


def build_standalone_cseq_two_entries():
    # A shared bank of two entries, its two labels naming two offsets that play
    # different notes (key 60 at offset 0, key 65 at offset 4). Each entry
    # converts from its own label's offset into its own .mid, named for the
    # label, under the folder named for the input.
    return build_cseq(CSEQ_TWO_ENTRIES, labels=[("first", 0), ("second", 4)])


def build_standalone_cseq_case_collision():
    # Two entries whose labels differ only in case: on a case-insensitive file
    # system they would name one file, so the later one is suffixed apart and
    # both entries are written (the fold is applied on every platform).
    return build_cseq(CSEQ_TWO_ENTRIES, labels=[("Main", 0), ("main", 4)])


def build_standalone_cseq_label_refused():
    # A label longer than any file system allows in one name: the .mid cannot be
    # created, and that must be the input's error, not a silent success.
    return build_cseq(labels=[("A" * 300, 0)])


def cseq_note(key, velocity, length):
    # A note command: the key, a velocity byte and a one-byte variable-length length.
    assert length < 0x80
    return bytes([key, velocity, length])


def cseq_rest(ticks):
    assert ticks < 0x80
    return bytes([0x80, ticks])


def cseq_padded(commands):
    # build_cseq wants a multiple of three bytes; extra Fins after the real one are
    # parsed and never reached.
    return commands + b"\xFF" * (-len(commands) % 3)


def build_velocity_range_sequence():
    # Velocity range (0xB3) scales each later note-on velocity by range/127 (the
    # engine's SeqTrack NoteOn): a range of 64 takes 100 to 50 and 127 to 64, and
    # 127 puts the next note back as written. One note comes before the command.
    return build_cseq(cseq_padded(
        cseq_note(58, 100, 12) + bytes([0xB3, 64])
        + cseq_note(60, 100, 12) + cseq_note(62, 127, 12)
        + bytes([0xB3, 127]) + cseq_note(65, 100, 12) + b"\xFF"), labels=[])


def build_mute_sequence(mode):
    # Track mute (0xDD) with the track's note-wait off, so a note goes on sounding
    # while the track moves on. A (key 60) starts at tick 0 and is written to 48;
    # the mute command with `mode` runs at tick 12, then B (62, ticks 12..36); the
    # unmute at 24 and C (64, 24..48) and D (66, 24..84) after it; the Fin at 54.
    return build_cseq(cseq_padded(
        bytes([0xC7, 0]) + cseq_note(60, 100, 48) + cseq_rest(12)
        + bytes([0xDD, mode]) + cseq_note(62, 100, 24) + cseq_rest(12)
        + bytes([0xDD, 0]) + cseq_note(64, 100, 24) + cseq_note(66, 100, 60) + cseq_rest(30)
        + b"\xFF"), labels=[])


def build_mute_release_tie_sequence():
    # A tie region's one voice is a sounding note too: the tie (0xC8) holds key 60
    # from tick 0, the track waits out its length (24), and the mute with mode 2
    # (release) at tick 24 ends the voice there, 24 ticks before the Fin.
    return build_cseq(cseq_padded(
        bytes([0xC8, 1]) + cseq_note(60, 100, 24) + bytes([0xDD, 2])
        + cseq_rest(24) + b"\xFF"), labels=[])


def build_mute_stop_after_release_sequence():
    # Mute mode 3 stops only the channels still on the track's channel list, and
    # mode 2 empties that list. So: A (key 60, ticks 0..48) is released by mode 2 at
    # tick 12; mode 3 at tick 20 has nothing on the list, so the console leaves the
    # release tail alone and no All Sound Off is written; the unmute at 20 and a new
    # note B (62) start a voice, and mode 3 at tick 30 stops it: All Sound Off then.
    return build_cseq(cseq_padded(
        bytes([0xC7, 0]) + cseq_note(60, 100, 48) + cseq_rest(12)
        + bytes([0xDD, 2]) + cseq_rest(8)
        + bytes([0xDD, 3, 0xDD, 0]) + cseq_note(62, 100, 48) + cseq_rest(10)
        + bytes([0xDD, 3]) + cseq_rest(4) + b"\xFF"), labels=[])


def build_mute_stop_after_detach_sequence():
    # A tie edge (0xC8) and mono on (0xB2) release the track's notes and empty its
    # channel list, so mode 3 after either finds nothing to stop and writes no All
    # Sound Off. A (key 60) starts at 0 and the tie edge at 6 releases it (it is
    # written 0..6), mode 3 at 12; B (62) starts at 12 and mono on at 18 releases it
    # (12..18), mode 3 at 24.
    return build_cseq(cseq_padded(
        bytes([0xC7, 0]) + cseq_note(60, 100, 48) + cseq_rest(6)
        + bytes([0xC8, 0]) + cseq_rest(6)
        + bytes([0xDD, 3, 0xDD, 0]) + cseq_note(62, 100, 48) + cseq_rest(6)
        + bytes([0xB2, 1]) + cseq_rest(6)
        + bytes([0xDD, 3]) + cseq_rest(4) + b"\xFF"), labels=[])


def build_release_at_tie_edge_sequence():
    # Both edges of the tie command (0xC8) release every note the track is sounding,
    # and so does a command that changes nothing (a tie off while it is already off).
    # A (key 60, written to 48) is released by the tie on at tick 12; B (62, written
    # to 66) starts at 18, after the tie off, and is released by a second tie off at
    # tick 24.
    return build_cseq(cseq_padded(
        bytes([0xC7, 0]) + cseq_note(60, 100, 48) + cseq_rest(12)
        + bytes([0xC8, 1]) + cseq_rest(6)
        + bytes([0xC8, 0]) + cseq_note(62, 100, 48) + cseq_rest(6)
        + bytes([0xC8, 0]) + cseq_rest(4) + b"\xFF"), labels=[])


def build_release_at_mono_on_sequence():
    # Mono on (0xB2) releases every note the track is sounding; mono off releases
    # nothing. A (key 60, written to 48) is released by mono on at tick 12; B (62,
    # ticks 18..48) is left alone by mono off at tick 24 and ends at 48 by its own
    # length.
    return build_cseq(cseq_padded(
        bytes([0xC7, 0]) + cseq_note(60, 100, 48) + cseq_rest(12)
        + bytes([0xB2, 1]) + cseq_rest(6)
        + bytes([0xB2, 0]) + cseq_note(62, 100, 30) + cseq_rest(6)
        + bytes([0xB2, 0]) + cseq_rest(30) + b"\xFF"), labels=[])


def build_release_at_mono_on_tie_sequence():
    # Mono on closes a held tie like any release: the tie holds key 60 from tick 0,
    # the track waits out its length (24), mono on at tick 24 ends the voice there,
    # 24 ticks before the Fin.
    return build_cseq(cseq_padded(
        bytes([0xC8, 1]) + cseq_note(60, 100, 24) + bytes([0xB2, 1])
        + cseq_rest(24) + b"\xFF"), labels=[])


def build_tie_velocity_range_sequence():
    # A velocity range that changes under a tie does not split it: the player's tie
    # ignores velocity, so the second note (same key, same velocity as written)
    # continues the one segment, written with the velocity its first note got.
    return build_cseq(cseq_padded(
        bytes([0xC8, 1]) + cseq_note(60, 100, 12) + bytes([0xB3, 64])
        + cseq_note(60, 100, 12) + b"\xFF"), labels=[])


def build_fin_release_sequence():
    # Note-wait off: the note is not waited for, so it is still sounding when its
    # track reaches Fin at tick 12, where the console releases it.
    return build_cseq(cseq_padded(
        bytes([0xC7, 0]) + cseq_note(60, 100, 48) + cseq_rest(12) + b"\xFF"), labels=[])


def build_envelope_reset_sequence():
    # The envelope reset (0xFB) at tick 12 sends a controller back to 64, the value
    # that means the instrument's own envelope, when its override had put the
    # controller somewhere else. The wire value is (arg / 2) + 64, so the argument
    # does not say: attack (0xD0 -> CC73) with an argument of 64 sits at 96 and is
    # reset; decay (0xD1 -> CC75) with an argument of 0 sits at 64 already and is
    # not sent again; release (0xD3 -> CC72) with 16 sits at 72 and is reset.
    return build_cseq(cseq_padded(
        bytes([0xD0, 64, 0xD1, 0, 0xD3, 16]) + cseq_note(60, 100, 12) + b"\xFB"
        + cseq_note(62, 100, 12) + b"\xFF"), labels=[])


def build_mute_stop_track9_sequence():
    # Track 9 is moved off the GM drum channel, to the first channel no track of the
    # entry uses (1, with only tracks 0 and 9 in use), so its notes and its All Sound
    # Off (mute mode 3 at tick 12) belong on channel 1, not on 9 and not on 0. Track
    # 0 opens track 9 (whose commands start at offset 6) and ends.
    track0 = bytes([0x88, 9, 0, 0, 6]) + b"\xFF"
    track9 = (bytes([0xC7, 0]) + cseq_note(60, 100, 48) + cseq_rest(12)
              + bytes([0xDD, 3]) + cseq_rest(4) + b"\xFF")
    return build_cseq(cseq_padded(track0 + track9), labels=[])


def build_velocity_range_to_zero_sequence():
    # A range of 1 takes velocity 100 to 0, which MIDI cannot write as a note (a
    # note-on of velocity 0 is a note-off); 127 takes it to 1, which is written.
    return build_cseq(cseq_padded(
        bytes([0xB3, 1]) + cseq_note(60, 100, 12) + cseq_note(62, 127, 12) + b"\xFF"), labels=[])


def build_counted_loop_sequence(count):
    # A counted loop (0xD4 loop start, 0xFC loop end) round one note, with the
    # note after the 0xFC that a shared bank's next entry would sit at. A count
    # of 0 never ends on hardware -- the 0xFC is the track's whole-song loop
    # point -- so the converter ends the track there (note 60 written 0..12,
    # note 64 not written, the .mid's first track ending at the 0xFC's tick)
    # while the loop commands still come out as the EMIDI pair (CC116 carrying
    # the count, CC117 at the loop end). A finite count is unchanged: the loop
    # is written once with its markers and the code after it plays.
    return build_cseq(cseq_padded(
        bytes([0xD4, count]) + cseq_note(60, 100, 12) + bytes([0xFC])
        + cseq_note(64, 100, 12) + b"\xFF"), labels=[])


def build_counted_loop_gated_jump_sequence(shape):
    # A loop that never ends (count 0) holding a conditional jump the walk does
    # not take: variable 0 is set to 0, and the jump is gated on it being 1.
    # Where the jump goes decides what the converter does with it at the loop end.
    #
    # "exit": the jump goes to the code after the 0xFC, which runs to a Fin. That
    # is the loop's exit, which the console takes once the condition comes true,
    # so the converter takes it once instead of ending the track: note 60
    # (0..12) in the loop, then note 64 (12..24) after it, and the track ends at
    # its Fin.
    #
    # "branch": the jump goes to a later command of the same loop (it skips note
    # 62). That is a branch inside the body, not a way out; the track ends at
    # the 0xFC with the body written once (60, 62, 65) and note 64, after the
    # loop, never written.
    #
    # "variant": the jump goes past the 0xFC to a second variant of the body
    # (note 62) that ends in a 0xFC of its own, which closes the same loop: the
    # sound plays one variant or the other each pass. Not a way out either; the
    # track ends at the first 0xFC with one variant written (60).
    setvar = bytes([0xF0, 0x80, 0, 0, 0])
    compare = bytes([0xF0, 0x90, 0, 0, 1])

    def gated_jump(target):
        return bytes([0xA2, 0x89, 0, 0, target])

    if shape == "exit":
        head = setvar + bytes([0xD4, 0]) + cseq_note(60, 100, 12) + compare
        body = head + gated_jump(len(head) + 5 + 1) + bytes([0xFC])
    elif shape == "branch":
        head = setvar + bytes([0xD4, 0]) + cseq_note(60, 100, 12) + compare
        body = (head + gated_jump(len(head) + 5 + 3) + cseq_note(62, 100, 12)
                + cseq_note(65, 100, 12) + bytes([0xFC]))
    else:
        head = setvar + bytes([0xD4, 0]) + compare
        body = (head + gated_jump(len(head) + 5 + 3 + 1) + cseq_note(60, 100, 12) + bytes([0xFC])
                + cseq_note(62, 100, 12) + bytes([0xFC]))

    return build_cseq(cseq_padded(body + cseq_note(64, 100, 12) + bytes([0xFF])), labels=[])


def build_counted_loop_idle_sequence():
    # A track that plays its part (note 60, 0..12) and then waits in a loop that
    # never ends and holds nothing but a rest: how a track of a song sits out the
    # rest of it. The track ends at the 0xFC like any count-0 loop (note 64, after
    # it, is not written) and the loop commands still come out as CC116/CC117, but
    # the span is not marked: there is nothing in it to repeat, and a second
    # loopStart/loopEnd pair beside the song's real one makes players loop the
    # wrong stretch or none.
    return build_cseq(cseq_padded(
        cseq_note(60, 100, 12) + bytes([0xD4, 0]) + cseq_rest(12) + bytes([0xFC])
        + cseq_note(64, 100, 12) + bytes([0xFF])), labels=[])


def build_standalone_cbnk_empty():
    # A bank that names no sample needs no wave archive, so ExtractChild converts it.
    return build_cbnk_empty()


def build_standalone_cbnk_samples():
    # A bank whose two samples are named by index into an archive's wave-archive
    # table, which a lone file does not have: ExtractChild refuses it.
    return build_cbnk_instruments(2)


# The file ids of the two banks in the loose group below, and so the names they are
# extracted under (BANK_<id>).
GROUP_SAMPLE_BANK_ID = 2
GROUP_EMPTY_BANK_ID = 3


def build_standalone_cgrp():
    # ExtractChild -> Cgrp::Parse/Export in standalone mode: a wave archive, a bank
    # that names a sample, a bank that names none, and a sequence. The wave archive,
    # the sequence and the sample-free bank convert; the bank that names a sample is
    # written out and parsed but not converted (no wave-archive table to resolve it).
    return build_bcgrp([
        (1, build_bcwar([build_cwav_pcm8()])),
        (GROUP_SAMPLE_BANK_ID, build_cbnk_instruments(1)),
        (GROUP_EMPTY_BANK_ID, build_cbnk_empty()),
        (GROUP_SEQUENCE_FILE_ID, build_cseq()),
    ])[0]


# Two different four-sample PCM8 waves, so two loose inputs can be told apart by
# what they decode to. The decoder widens each byte to the high byte of a 16-bit
# sample, so a wave's PCM is a zero byte then the sample byte, per sample.
PCM8_A = b"\x20\x60\xA0\xE0"
PCM8_B = b"\x10\x50\x90\xD0"


def pcm8_decoded(samples):
    return b"".join(b"\x00" + bytes([byte]) for byte in samples)


# The multi-input fixtures: each returns the files to write, as (path relative to
# the case's own directory, bytes). The case runs `caesar -o <case>/out <files>`, so
# a path under out/ puts an input inside the output folder.


def inputs_cwar_over_its_own_wave():
    # The wave archive is named 0.bcwav and sits in out/0/, the folder its waves go
    # to, where wave 0 is written as 0.bcwav: over the input itself.
    return [("out/0/0.bcwav", build_bcwar([build_cwav_pcm8()]))]


def inputs_cgrp_over_its_own_sequence():
    # The group is named SEQ_7.bcseq and sits in out/SEQ_7/, the folder its files go
    # to, where its sequence with file id 7 is written as SEQ_7.bcseq: over the input.
    return [("out/SEQ_%d/SEQ_%d.bcseq" % (GROUP_SEQUENCE_FILE_ID, GROUP_SEQUENCE_FILE_ID),
             build_standalone_cgrp())]


def inputs_wave_name_collision():
    # Two waves from different folders both named 0.bcwav want out/0.wav; a third,
    # with its own name, has no quarrel with either.
    return [("in/a/0.bcwav", build_cwav_pcm8(PCM8_A)),
            ("in/b/0.bcwav", build_cwav_pcm8(PCM8_B)),
            ("in/c/other.bcwav", build_cwav_pcm8(PCM8_A))]


def inputs_war_name_collision():
    # Two wave archives from different folders both named W.bcwar want out/W/.
    return [("in/a/W.bcwar", build_bcwar([build_cwav_pcm8(PCM8_A)])),
            ("in/b/W.bcwar", build_bcwar([build_cwav_pcm8(PCM8_B)]))]


def inputs_output_is_another_input():
    # The first wave's output, out/0.wav, is the second input: a wave file that
    # happens to be named .wav.
    return [("in/0.bcwav", build_cwav_pcm8(PCM8_A)),
            ("out/0.wav", build_cwav_pcm8(PCM8_B))]


class SkipCase(Exception):
    """A fixture that cannot be made on this machine: not a failure of caesar."""


# An entry of a case's `inputs` that is not written but linked: a hard link to a
# file listed before it (relative to the case directory). It is created, not given
# to caesar. A file system that cannot link skips the case.
HardLink = collections.namedtuple("HardLink", "target")

# An entry of a case's `inputs` that is a directory made where the run has to write a
# file (the path is relative to the case directory, like any other). No file system
# lets a file be created over a directory, on Windows and POSIX alike, so the write
# is refused, which is how a case makes a write fail without a platform-specific
# trick. It is created, not given to caesar.
Obstacle = collections.namedtuple("Obstacle", "")


def inputs_output_is_a_hard_link_of_the_input():
    # out/0.wav is a second name for the input in/0.bcwav (one file, two paths), so
    # converting the input would rewrite the input. The paths differ in every
    # component, so only the file's identity gives it away.
    return [("in/0.bcwav", build_cwav_pcm8(PCM8_A)),
            ("out/0.wav", HardLink("in/0.bcwav"))]


def inputs_folder_is_an_input():
    # A wave archive with no extension, named G, in the output folder: the folder
    # its waves go to is out/G, which is the input file itself.
    return [("out/G", build_bcwar([build_cwav_pcm8()]))]


def inputs_archive_then_a_loose_input_in_its_folder():
    # game.bcsar extracts into out/game/, where it dumps its wave archive's wave 0
    # as WARC_0/0.bcwav; the second input is a wave sitting at exactly that path.
    return [("in/game.bcsar", build_archive(direct_war=True)[0]),
            ("out/game/WARC_0/0.bcwav", build_cwav_pcm8(PCM8_B))]


def inputs_a_loose_input_in_an_archives_folder_then_the_archive():
    # The same two inputs, the other way round.
    return list(reversed(inputs_archive_then_a_loose_input_in_its_folder()))


def inputs_archive_in_its_own_folder():
    # game.bcsar already lies in out/game/, the folder it extracts into: it writes
    # nothing that is a .bcsar beside itself, so the run must go ahead.
    return [("out/game/game.bcsar", build_archive(direct_war=True)[0])]


def inputs_archive_in_its_own_folder_with_another_input():
    # The archive's own exemption covers the archive only: a second input in the
    # same folder still refuses the extraction.
    return [("out/game/game.bcsar", build_archive(direct_war=True)[0]),
            ("out/game/other.bcwav", build_cwav_pcm8(PCM8_B))]


def inputs_non_bcsar_archive_in_its_own_folder():
    # An archive named game.bcgrp in out/game/: an archive's group dumps land
    # directly in its folder under .bcgrp names, so only a .bcsar is exempt and
    # this refuses (a policy pin: this archive has no group of that name).
    return [("out/game/game.bcgrp", build_archive(direct_war=True)[0])]


def check_both(*checks):
    """A check that passes when every one of `checks` does."""
    def check(out_dir, stem):
        for one in checks:
            problem = one(out_dir, stem)
            if problem:
                return problem
        return None
    return check


def read_wav_pcm(path):
    """(channels, rate, sample width, PCM bytes) of a RIFF/WAVE file."""
    import wave

    with wave.open(path, "rb") as handle:
        return (handle.getnchannels(), handle.getframerate(), handle.getsampwidth(),
                handle.readframes(handle.getnframes()))


def read_first_midi_note(path):
    """The key of the first note-on in a .mid, or None when it holds no note.

    Walks the MTrk chunks of a standard MIDI file, delta times and running
    status included, so no third-party reader is needed: enough of the format to
    tell whether two .mid files start on different notes.
    """
    with open(path, "rb") as handle:
        data = handle.read()

    if len(data) < 14 or data[:4] != b"MThd":
        return None

    def varlen(at, end):
        value = 0
        while at < end:
            byte = data[at]
            at += 1
            value = (value << 7) | (byte & 0x7F)
            if not byte & 0x80:
                break
        return value, at

    pos = 14   # the header chunk is always six bytes of content

    while pos + 8 <= len(data) and data[pos:pos + 4] == b"MTrk":
        length = int.from_bytes(data[pos + 4:pos + 8], "big")
        at, end = pos + 8, min(pos + 8 + length, len(data))
        running = 0

        while at < end:
            _, at = varlen(at, end)                       # the delta time
            if at >= end:
                break

            status = data[at]
            if status < 0x80:
                if running == 0:
                    break                                  # no status to reuse
                status = running
            else:
                at += 1
                if status < 0xF0:
                    running = status

            if status in (0xFF, 0xF0, 0xF7):              # meta and sysex
                if status == 0xFF:
                    at += 1                                # the meta type byte
                payload, at = varlen(at, end)
                at += payload
                continue

            size = 1 if (status & 0xF0) in (0xC0, 0xD0) else 2

            if (status & 0xF0) == 0x90 and at + 1 < end and data[at + 1] > 0:
                return data[at]

            at += size

        pos = end

    return None


def read_sf2_presets(path):
    """{(bank, program): (preset name, name of the instrument its zone plays)} of a
    SoundFont, from the pdta lists only (the sample data is seeked past).

    A preset's instrument is the target of the first instrument generator (41) in
    any of its zones; None when it has no such zone. Two presets at one (bank,
    program) keep the later, as a player's lookup would keep one of them."""
    with open(path, "rb") as handle:
        head = handle.read(12)
        if head[:4] != b"RIFF" or head[8:12] != b"sfbk":
            raise ValueError("not a SoundFont")
        lists = {}
        while True:
            chunk = handle.read(8)
            if len(chunk) < 8:
                break
            tag, size = chunk[:4], struct.unpack("<I", chunk[4:])[0]
            if tag == b"LIST":
                kind = handle.read(4)
                if kind == b"pdta":
                    end = handle.tell() + size - 4
                    while handle.tell() < end:
                        sub = handle.read(8)
                        name, length = sub[:4], struct.unpack("<I", sub[4:])[0]
                        lists[name] = handle.read(length)
                    break
                handle.seek(size - 4 + (size & 1), os.SEEK_CUR)
            else:
                handle.seek(size + (size & 1), os.SEEK_CUR)

    def records(name, width):
        blob = lists[name]
        return [blob[i:i + width] for i in range(0, len(blob) - width + 1, width)]

    def text(raw):
        return raw.split(b"\0", 1)[0].decode("latin-1")

    headers = records(b"phdr", 38)
    bags = [struct.unpack("<HH", raw) for raw in records(b"pbag", 4)]
    gens = [struct.unpack("<HH", raw) for raw in records(b"pgen", 4)]
    instruments = [text(raw[:20]) for raw in records(b"inst", 22)]
    presets = {}
    for k in range(len(headers) - 1):                       # the last record is EOP
        program, bank, bag = struct.unpack("<HHH", headers[k][20:26])
        next_bag = struct.unpack("<H", headers[k + 1][24:26])[0]
        name = text(headers[k][:20])
        played = None
        for z in range(bag, next_bag):
            first = bags[z][0]
            last = bags[z + 1][0] if z + 1 < len(bags) else len(gens)
            for oper, amount in gens[first:last]:
                if oper == 41 and played is None and amount < len(instruments):
                    played = instruments[amount]
        presets[(bank, program)] = (name, played)
    return presets


def read_midi_program_changes(path):
    """Every program change of a .mid, as (SMF track, tick, channel, bank MSB,
    program): the bank is the channel's last control 0 on that track (0 when
    none came before; the converter writes it right before the program change)."""
    with open(path, "rb") as handle:
        data = handle.read()

    def vlq(body, i):
        value = 0
        while True:
            byte = body[i]
            i += 1
            value = (value << 7) | (byte & 0x7F)
            if not byte & 0x80:
                return value, i

    changes, pos, chunk = [], 14, -1
    while pos + 8 <= len(data):
        tag, length = data[pos:pos + 4], struct.unpack(">I", data[pos + 4:pos + 8])[0]
        body = data[pos + 8:pos + 8 + length]
        pos += 8 + length
        if tag != b"MTrk":
            continue
        chunk += 1
        tick = i = 0
        running = None
        bank = {}
        while i < len(body):
            delta, i = vlq(body, i)
            tick += delta
            if body[i] & 0x80:
                status = body[i]
                i += 1
                running = status if status < 0xF0 else None
            else:
                status = running
            kind, channel = status & 0xF0, status & 0x0F
            if status == 0xFF:
                meta = body[i]
                size, i = vlq(body, i + 1)
                i += size
                if meta == 0x2F:
                    break
            elif status in (0xF0, 0xF7):
                size, i = vlq(body, i)
                i += size
            elif kind == 0xB0:
                if body[i] == 0:
                    bank[channel] = body[i + 1]
                i += 2
            elif kind == 0xC0:
                changes.append((chunk, tick, channel, bank.get(channel, 0), body[i]))
                i += 1
            elif kind in (0x80, 0x90, 0xA0, 0xE0):
                i += 2
            else:
                i += 1
    return changes


def read_midi_events(path):
    """The notes and controls of a .mid: (notes, controls).

    notes is a list of (SMF track, channel, key, velocity, start tick, end tick),
    each note-on paired with the next note-off (or velocity-0 note-on) of the same
    track, channel and key; a note never ended has an end of None. controls is a
    list of (SMF track, tick, channel, controller, value), in file order.
    """
    with open(path, "rb") as handle:
        data = handle.read()

    def vlq(body, i):
        value = 0
        while True:
            byte = body[i]
            i += 1
            value = (value << 7) | (byte & 0x7F)
            if not byte & 0x80:
                return value, i

    notes, controls, pos, chunk = [], [], 14, -1
    while pos + 8 <= len(data):
        tag, length = data[pos:pos + 4], struct.unpack(">I", data[pos + 4:pos + 8])[0]
        body = data[pos + 8:pos + 8 + length]
        pos += 8 + length
        if tag != b"MTrk":
            continue
        chunk += 1
        tick = i = 0
        running = None
        open_notes = {}
        while i < len(body):
            delta, i = vlq(body, i)
            tick += delta
            if body[i] & 0x80:
                status = body[i]
                i += 1
                running = status if status < 0xF0 else None
            else:
                status = running
            kind, channel = status & 0xF0, status & 0x0F
            if status == 0xFF:
                meta = body[i]
                size, i = vlq(body, i + 1)
                i += size
                if meta == 0x2F:
                    break
            elif status in (0xF0, 0xF7):
                size, i = vlq(body, i)
                i += size
            elif kind in (0x80, 0x90):
                key, velocity = body[i], body[i + 1]
                i += 2
                if kind == 0x90 and velocity > 0:
                    note = [chunk, channel, key, velocity, tick, None]
                    notes.append(note)
                    open_notes.setdefault((channel, key), []).append(note)
                else:
                    pending = open_notes.get((channel, key))
                    if pending:
                        pending.pop(0)[5] = tick
            elif kind == 0xB0:
                controls.append((chunk, tick, channel, body[i], body[i + 1]))
                i += 2
            elif kind in (0xA0, 0xE0):
                i += 2
            else:
                i += 1
    return [tuple(note) for note in notes], controls


def read_midi_track_ends(path):
    """The end-of-track tick of every MTrk chunk of a .mid, in chunk order.

    The same walk as read_midi_events, kept to the end-of-track meta event: it
    says where the converter ended a track's timing, which the notes alone do
    not (a track can stop before its last note would have ended).
    """
    return [metas[-1][0] for metas in read_midi_metas(path) if metas and metas[-1][1] == 0x2F]


def read_midi_metas(path):
    """The meta events of every MTrk chunk of a .mid, in chunk order: per chunk a
    list of (tick, meta type, data bytes), up to and including the end of track."""
    with open(path, "rb") as handle:
        data = handle.read()

    def vlq(body, i):
        value = 0
        while True:
            byte = body[i]
            i += 1
            value = (value << 7) | (byte & 0x7F)
            if not byte & 0x80:
                return value, i

    chunks, pos = [], 14
    while pos + 8 <= len(data):
        tag, length = data[pos:pos + 4], struct.unpack(">I", data[pos + 4:pos + 8])[0]
        body = data[pos + 8:pos + 8 + length]
        pos += 8 + length
        if tag != b"MTrk":
            continue
        tick = i = 0
        running = None
        metas = []
        chunks.append(metas)
        while i < len(body):
            delta, i = vlq(body, i)
            tick += delta
            if body[i] & 0x80:
                status = body[i]
                i += 1
                running = status if status < 0xF0 else None
            else:
                status = running
            if status == 0xFF:
                meta = body[i]
                size, i = vlq(body, i + 1)
                metas.append((tick, meta, bytes(body[i:i + size])))
                i += size
                if meta == 0x2F:
                    break
            elif status in (0xF0, 0xF7):
                size, i = vlq(body, i)
                i += size
            elif (status & 0xF0) in (0xC0, 0xD0):
                i += 1
            else:
                i += 2
    return chunks


def check_midi_markers(relative, expected):
    """A check that a written .mid's first track chunk carries exactly the marker
    meta events (type 6) `expected`, a list of (tick, text): the loopStart/loopEnd
    pair that marks a whole-song loop span."""
    def check(out_dir, stem):
        path = os.path.join(out_dir, relative.format(stem=stem))
        if not os.path.isfile(path):
            return "%s was not written" % relative.format(stem=stem)
        chunks = read_midi_metas(path)
        if not chunks:
            return "%s holds no track chunk" % relative.format(stem=stem)
        got = [(tick, data.decode("latin-1")) for tick, meta, data in chunks[0] if meta == 6]
        if got != list(expected):
            return "markers %s, expected %s" % (got, list(expected))
        return None
    return check


def check_midi_track_end(relative, low, high):
    """A check that a written .mid's first track chunk ends (its end-of-track
    meta event) between `low` and `high` ticks: the conversion stopped the
    track there rather than running on."""
    def check(out_dir, stem):
        path = os.path.join(out_dir, relative.format(stem=stem))
        if not os.path.isfile(path):
            return "%s was not written" % relative.format(stem=stem)
        ends = read_midi_track_ends(path)
        if not ends:
            return "%s holds no track chunk" % relative.format(stem=stem)
        if not low <= ends[0] <= high:
            return "the first track ends at tick %d, expected %d..%d" % (ends[0], low, high)
        return None
    return check


def check_midi_events(relative, notes, controls=None):
    """A check that a written .mid (relative to -o; {stem} is the fixture's name)
    holds exactly `notes`, as (channel, key, velocity, start, end) tuples in any
    order, and, for each controller named in `controls` ({controller number:
    [(channel, tick, value), ...]}), exactly those events of it, in time order,
    each on the channel named. Other controllers are not looked at."""
    def check(out_dir, stem):
        path = os.path.join(out_dir, relative.format(stem=stem))
        if not os.path.isfile(path):
            return "%s was not written" % relative.format(stem=stem)
        found_notes, found_controls = read_midi_events(path)
        got = sorted((n[1], n[2], n[3], n[4], n[5]) for n in found_notes)
        want = sorted(notes)
        if got != want:
            return "notes (channel, key, velocity, start, end) are %s, expected %s" % (got, want)
        for number, wanted in (controls or {}).items():
            got_events = [(c[2], c[1], c[4]) for c in found_controls if c[3] == number]
            if got_events != list(wanted):
                return "controller %d events (channel, tick, value) are %s, expected %s" % (number, got_events, list(wanted))
        return None
    return check


def check_ima_pcm(out_dir, stem):
    wav = os.path.join(out_dir, stem + ".wav")
    if not os.path.isfile(wav):
        return "no %s.wav was written" % stem
    channels, rate, width, pcm = read_wav_pcm(wav)
    if (channels, rate, width) != (1, 16000, 2):
        return "wrong format: %d channel(s), %d Hz, %d-byte samples" % (channels, rate, width)
    if pcm != IMA_EXPECTED_PCM:
        first = next((i for i in range(min(len(pcm), len(IMA_EXPECTED_PCM)))
                      if pcm[i] != IMA_EXPECTED_PCM[i]), min(len(pcm), len(IMA_EXPECTED_PCM)))
        return "PCM differs from the pinned decode (%d vs %d bytes, first difference at byte %d)" % (
            len(pcm), len(IMA_EXPECTED_PCM), first)
    return None


def check_written(*relative):
    """A check that every path (relative to -o, with {stem} filled in) exists."""
    def check(out_dir, stem):
        missing = [rel for rel in relative
                   if not os.path.isfile(os.path.join(out_dir, rel.format(stem=stem)))]
        return "not written: " + ", ".join(missing) if missing else None
    return check


def check_not_written(*relative):
    """A check that none of the paths exists (a refusal must leave no output)."""
    def check(out_dir, stem):
        present = [rel for rel in relative
                   if os.path.exists(os.path.join(out_dir, rel.format(stem=stem)))]
        return "written despite the refusal: " + ", ".join(present) if present else None
    return check


def check_has_types(*extensions):
    """A check that the folder named for the input holds a file of each type.

    The folder's own name is the stem (the route's contract); what is inside it is
    named by the archive format, so only the types are looked for.
    """
    def check(out_dir, stem):
        found = set()
        for _, _, files in os.walk(os.path.join(out_dir, stem)):
            found.update(os.path.splitext(name)[1].lower() for name in files)
        missing = [ext for ext in extensions if ext not in found]
        return "no %s file written" % ", ".join(missing) if missing else None
    return check


def check_unchanged(relative, expected):
    """A check that a file (relative to -o) still holds exactly `expected`."""
    def check(out_dir, stem):
        path = os.path.join(out_dir, relative)
        if not os.path.isfile(path):
            return "%s is gone" % relative
        with open(path, "rb") as handle:
            if handle.read() != bytes(expected):
                return "%s was overwritten" % relative
        return None
    return check


KIT_INSTRUMENT = "1"        # the kit's index in build_kit_program_change's bank, as the SF2 names it
GM_DRUM_CHANNEL = 9
GM_DRUM_BANK = 128


def check_kit_reachable(out_dir, stem):
    """build_kit_program_change's .mid selects the kit on a channel that is not the
    drum channel; the program change's (bank, program) must be a preset of the .sf2
    that plays the kit, and the kit must also be at the GM percussion bank (where
    a player that forces the drum channel looks)."""
    folder = os.path.join(out_dir, stem, "A")
    mid, sf2 = os.path.join(folder, "A.mid"), os.path.join(folder, "A.sf2")
    for path in (mid, sf2):
        if not os.path.isfile(path):
            return "%s was not written" % os.path.relpath(path, out_dir)
    presets = read_sf2_presets(sf2)
    changes = [c for c in read_midi_program_changes(mid) if c[2] != GM_DRUM_CHANNEL]
    if not changes:
        return "the .mid has no program change off the drum channel"
    for _, _, channel, bank, program in changes:
        played = presets.get((bank, program), (None, None))[1]
        if played != KIT_INSTRUMENT:
            return ("channel %d selects bank %d program %d, which plays %s, not the kit (instrument %s)"
                    % (channel, bank, program, "nothing" if played is None else "instrument " + played,
                       KIT_INSTRUMENT))
    played = presets.get((GM_DRUM_BANK, int(KIT_INSTRUMENT)), (None, None))[1]
    if played != KIT_INSTRUMENT:
        return "the kit is not at the GM percussion bank (%d), where a drum channel looks" % GM_DRUM_BANK
    return None


def read_sf2_instrument_zones(path):
    """{instrument name: [zone generators, each a sorted list of (operator, amount)]}
    of a SoundFont, from the pdta inst/ibag/igen lists."""
    with open(path, "rb") as handle:
        data = handle.read()
    if data[:4] != b"RIFF" or data[8:12] != b"sfbk":
        raise ValueError("not a SoundFont")
    lists, pos = {}, 12
    while pos + 8 <= len(data):
        tag, size = data[pos:pos + 4], struct.unpack("<I", data[pos + 4:pos + 8])[0]
        if tag == b"LIST" and data[pos + 8:pos + 12] == b"pdta":
            at, end = pos + 12, pos + 8 + size
            while at + 8 <= end:
                name, length = data[at:at + 4], struct.unpack("<I", data[at + 4:at + 8])[0]
                lists[name] = data[at + 8:at + 8 + length]
                at += 8 + length + (length & 1)
        pos += 8 + size + (size & 1)

    def records(name, width):
        blob = lists[name]
        return [blob[i:i + width] for i in range(0, len(blob) - width + 1, width)]

    insts = records(b"inst", 22)
    bags = [struct.unpack("<HH", raw)[0] for raw in records(b"ibag", 4)]
    gens = [struct.unpack("<Hh", raw) for raw in records(b"igen", 4)]
    zones = {}
    for k in range(len(insts) - 1):                         # the last record is EOI
        name = insts[k][:20].split(b"\0", 1)[0].decode("latin-1")
        first, last = struct.unpack("<H", insts[k][20:22])[0], struct.unpack("<H", insts[k + 1][20:22])[0]
        zones[name] = [sorted(gens[bags[z]:bags[z + 1] if z + 1 < len(bags) else len(gens)])
                       for z in range(first, last)]
    return zones


def check_same_zones(out_dir, stem):
    """build_bank_note_flags_without_volume's two instruments carry the same zone
    generators: the region that leaves the volume out converts like the one that
    writes the engine's default for it."""
    sf2 = os.path.join(out_dir, stem, "A", "A.sf2")
    if not os.path.isfile(sf2):
        return "%s was not written" % os.path.relpath(sf2, out_dir)
    zones = read_sf2_instrument_zones(sf2)
    full, no_volume = zones.get("0"), zones.get("1")
    if not full or not no_volume:
        return "the .sf2 lacks instrument 0 or 1 (has %s)" % sorted(zones)
    if full != no_volume:
        return "instrument 1 (flags 0x21D) converts to %s, instrument 0 (flags 0x21F) to %s" % (no_volume, full)
    return None


def check_kit_keys(out_dir, stem):
    """build_kit_first_key's drum kit converts to one zone a key over keys 36..39."""
    sf2 = os.path.join(out_dir, stem, "A", "A.sf2")
    if not os.path.isfile(sf2):
        return "%s was not written" % os.path.relpath(sf2, out_dir)
    zones = read_sf2_instrument_zones(sf2).get("1")
    if not zones:
        return "the .sf2 lacks instrument 1"
    ranges = sorted((amount & 0xFF, (amount >> 8) & 0xFF) for zone in zones for op, amount in zone if op == 43)
    if ranges != [(k, k) for k in range(36, 40)]:
        return "the kit's zones cover keys %s, not 36..39 one a key" % ranges
    return None


def check_wave_pcm(relative, samples, then=None):
    """A check that a written .wav (relative to -o) decodes to the given PCM8 wave,
    and that every path in `then` (also relative to -o) was written too."""
    def check(out_dir, stem):
        path = os.path.join(out_dir, relative)
        if not os.path.isfile(path):
            return "%s was not written" % relative
        pcm = read_wav_pcm(path)[3]
        if pcm != pcm8_decoded(samples):
            return "%s holds the wrong wave (a later input replaced the first)" % relative
        return check_written(*(then or ()))(out_dir, stem) if then else None
    return check


def check_standalone_cseq_entries(*labels):
    """A check that a loose multi-entry .bcseq wrote one .mid per label under the
    folder named for the input, and that the entries converted apart: each label
    names its own entry point, so each .mid starts on its own note."""
    def check(out_dir, stem):
        missing = [label for label in labels
                   if not os.path.isfile(os.path.join(out_dir, stem, label + ".mid"))]
        if missing:
            return "not written under %s/: %s" % (stem, ", ".join(m + ".mid" for m in missing))

        notes = {}
        for label in labels:
            note = read_first_midi_note(os.path.join(out_dir, stem, label + ".mid"))
            if note is None:
                return "%s/%s.mid holds no note" % (stem, label)
            notes[label] = note

        if len(set(notes.values())) != len(labels):
            return "the entries' first notes are not distinct (%s), so they did not convert apart" % ", ".join(
                "%s=%d" % (label, notes[label]) for label in labels)

def named_input(name, builder):
    """The `inputs` of a one-archive case: the archive, named for the case so its output
    folder is out/<case name>/ in the case's own, otherwise empty, output folder."""
    return lambda: [(name + ".bcsar", builder())]


def obstructed_input(name, builder, *in_the_way):
    """The `inputs` of a one-archive case whose run must write somewhere a directory
    already stands: the archive, named for the case, and an Obstacle at each path
    (relative to the archive's own output folder, out/<case name>/) the run writes a
    file to."""
    return lambda: [(name + ".bcsar", builder())] + [
        ("out/%s/%s" % (name, rel), Obstacle()) for rel in in_the_way]


def refused_write(name, mechanism, builder, written):
    """A case for one output file the run cannot create (a directory stands at its
    path): the run exits 1 and the error names that file, where it used to exit 0
    having written nothing (or, for the SoundFont, name nothing)."""
    return Case(name, mechanism, None, 1, r"could not write file[^\n]*" + re.escape(os.path.basename(written)), None,
                inputs=obstructed_input(name, builder, written))


def check_contained(out_dir, stem):
    """A check that the archive's folder is the only thing the run wrote under -o."""
    stray = sorted(set(os.listdir(out_dir)) - {stem})
    return "written outside the archive's folder: " + ", ".join(stray) if stray else None


def check_all_in_folders(out_dir, stem):
    """A check that every .bcbnk and .sf2 of the archive sits in a folder of its own
    below the archive's, not loose in the archive's folder."""
    loose = [name for name in os.listdir(os.path.join(out_dir, stem))
             if name.lower().endswith((".bcbnk", ".sf2"))]
    return "written loose in the archive's folder: " + ", ".join(loose) if loose else None


def check_count(extension, wanted):
    """A check that the archive's folder holds exactly `wanted` files of one extension."""
    def check(out_dir, stem):
        found = []
        for root, _, names in os.walk(os.path.join(out_dir, stem)):
            found += [name for name in names if name.lower().endswith(extension)]
        if len(found) != wanted:
            return "%d %s file(s) written, %d expected" % (len(found), extension, wanted)
        return None
    return check



def check_waves(*samples):
    """A check that the archive's folder holds a .wav of each of the given PCM8 waves."""
    def check(out_dir, stem):
        decoded = set()
        for root, _, names in os.walk(os.path.join(out_dir, stem)):
            decoded.update(read_wav_pcm(os.path.join(root, name))[3]
                           for name in names if name.lower().endswith(".wav"))
        missing = [one for one in samples if pcm8_decoded(one) not in decoded]
        return "%d wave(s) missing from the output" % len(missing) if missing else None
    return check


def check_distinct_mids(count):
    """A check that the archive's folder holds `count` .mid files that each start on
    a note, no two the same: a group-resident sequence's .mid is named from its INFO
    record's symbol, so two records of one symbol must still write two files."""
    def check(out_dir, stem):
        mids = []
        for root, _, names in os.walk(os.path.join(out_dir, stem)):
            mids += [os.path.join(root, name) for name in names if name.lower().endswith(".mid")]
        if len(mids) != count:
            return "%d .mid file(s) written, %d expected" % (len(mids), count)

        notes = [read_first_midi_note(path) for path in mids]

        if None in notes:
            return "a .mid file holds no note"

        if len(set(notes)) != count:
            return "the first notes are not distinct (%s), so one entry replaced the other" % ", ".join(
                str(note) for note in sorted(notes))
        return None
    return check

def mute_case(mode, notes, hard_stop):
    names = {1: "mutes the notes after it only", 2: "mutes and releases the track's sounding notes",
             3: "mutes and stops them at once (all sound off on the track's channel)",
             4: "does nothing, a value of 4 or more is no mode"}
    return Case("seq-mute-mode-%d" % mode, "a loose .bcseq: track mute mode %d %s" % (mode, names[mode]),
                lambda: build_mute_sequence(mode), 0, r"\S", r"ERROR IN",
                ext=".bcseq",
                check=check_midi_events("{stem}.mid", notes, {120: [(0, 12, 0)] if hard_stop else []}))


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

# `args` go to caesar before the fixture path (-w must precede it). `tool_markers`
# maps one of the other programs' modes ("--verify" for caesar-roundtrip) to a
# regex its output must carry on this fixture; every other run asserts only that
# the program ends on its own. `ext` is the fixture's file-name suffix (a standalone
# child file is not a .bcsar); `check(out_dir, stem)` looks at what was written under
# -o once the exit code and marker have passed, and returns None or a reason it failed.
# `inputs` (instead of `build`, which is then None) is a callable returning several
# files to give caesar in one run, as (path relative to the case's own directory,
# bytes); the run's -o is that directory's out/ (so a path under out/ is an input
# inside the output folder), and `check`'s out_dir is that folder.
# `files` and `absent` are paths under the fixture's own output folder
# (<out>/<case name>/) that must exist and must not; `contains` is (path, bytes) pairs:
# the file must exist and hold those bytes. They say what an exit 0 that skipped
# something still wrote, and what it did not.
Case = collections.namedtuple(
    "Case", "name mechanism build expect_exit marker forbid args tool_markers ext check inputs files absent contains",
    defaults=((), {}, ".bcsar", None, None, (), (), ()),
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
    Case("strg-first-offset-outside", "the first STRG string's placement is far outside the file",
         build_strg_first_offset_outside, 1, r"archive damaged", None),
    Case("file-offset-outside", "the FILE block's placement is far outside the file",
         build_file_offset_outside, 1, r"archive damaged", None),
    Case("bank-control", "a whole, empty bank in place of the header stub",
         build_bank_control, 0, r"\S", r"ERROR IN"),
    Case("bank-info-placement-past-end", "the bank's INFO placement leaves no room for the INFO header",
         build_bank_info_placement_past_end, 1, r"archive damaged", None),
    Case("bank-war-index-past-table", "a bank's sample names a wave archive past the archive's records",
         build_bank_war_index_past_table, 1, r"INSTEAD GOT\s+0x0000FFFF", None),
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
    Case("group-control", "a group holding two wave archives with distinct file ids",
         build_group_control, 0, r"\S", r"ERROR IN"),
    Case("group-warc-id-collision", "two of the group's wave archives share one file id",
         build_group_warc_id_collision, 0, r"\S", r"ERROR IN"),
    Case("group-file-overrun", "after the id collision, the last wave archive's length overruns the group",
         build_group_file_overrun, 1, r"archive damaged", None),
    Case("group-length-past-end", "a group declares a length far past the archive, with its INFO offset out there",
         build_group_length_past_end, 1, r"archive damaged", None),
    Case("direct-war-control", "a wave archive of the archive's own, with a neighbouring wave file after it",
         build_direct_war_control, 0, r"\S", r"ERROR IN"),
    Case("direct-war-wave-past-end", "the wave archive's wave record points past its end, at the neighbouring file",
         build_direct_war_wave_past_end, 1, r"archive damaged", None),
    Case("direct-adpcm-control", "a DSP-ADPCM wave of 16 samples that ends the wave archive and the file",
         build_direct_adpcm_control, 0, r"\S", r"ERROR IN"),
    Case("direct-adpcm-odd-sample-past-end", "the wave declares 17 samples: the odd one's byte is past the wave, at the file's end",
         build_direct_adpcm_odd_sample_past_end, 1, r"archive damaged", None),
    Case("direct-seq-control", "a sequence of the archive's own: three commands, a Fin and a label",
         build_direct_seq_control, 0, r"\S", r"ERROR IN"),
    Case("direct-seq-labl-length-past-end", "the sequence declares its LABL section 4 GiB long",
         build_direct_seq_labl_length_past_end, 1, r"archive damaged", None,
         tool_markers={"--verify": r"archive damaged"}),
    Case("direct-seq-labels-share-a-record", "three label entries of the sequence point at one record",
         build_direct_seq_labels_share_a_record, 1, r"archive damaged", None,
         tool_markers={"--verify": r"archive damaged"}),
    Case("group-seq-control", "a group holding a sequence ahead of two wave archives",
         build_group_seq_control, 0, r"\S", r"ERROR IN"),
    Case("group-seq-warning-names-sequence", "-w: a warning from a group's sequence names the sequence, not a wave archive",
         build_group_seq_warning, 0, r"WARNING IN\s+SEQ_7\.bcseq", r"ERROR IN", args=("-w",)),
    Case("standalone-cwav-ima", "a loose IMA-ADPCM .bcwav converts to the PCM vgmstream decodes",
         build_standalone_cwav_ima, 0, r"\S", r"ERROR IN",
         ext=".imaadpcm.bcwav", check=check_ima_pcm),
    Case("standalone-cwav-adpcm-offset-outside", "a loose .bcwav whose ADPCM-block offset is outside the file",
         build_standalone_cwav_adpcm_offset_outside, 1, r"archive damaged", None,
         ext=".bcwav", check=check_not_written("{stem}.wav")),
    Case("standalone-cwar", "a loose .bcwar's waves are written into a folder named for it",
         build_standalone_cwar, 0, r"\S", r"ERROR IN",
         ext=".bcwar", check=check_has_types(".bcwav", ".wav")),
    Case("standalone-cseq", "a loose one-label .bcseq converts to the .mid its label names, under a folder named for it",
         build_standalone_cseq, 0, r"\S", r"ERROR IN",
         ext=".bcseq", check=check_written("{stem}/main.mid")),
    Case("standalone-cseq-no-labels", "a loose .bcseq with no labels keeps the one .mid beside it, from the top of the data",
         build_standalone_cseq_no_labels, 0, r"\S", r"ERROR IN",
         ext=".bcseq", check=check_written("{stem}.mid")),
    Case("standalone-cseq-two-entries", "a loose two-entry .bcseq writes one .mid per label, each entry starting on its own note",
         build_standalone_cseq_two_entries, 0, r"\S", r"ERROR IN",
         ext=".bcseq", check=check_standalone_cseq_entries("first", "second")),
    Case("standalone-cseq-case-collision", "a loose .bcseq whose two labels differ only in case writes both entries, the later one suffixed",
         build_standalone_cseq_case_collision, 0, r"\S", r"ERROR IN",
         ext=".bcseq", check=check_standalone_cseq_entries("Main", "main_2")),
    Case("standalone-cseq-label-refused", "a loose .bcseq whose label the file system refuses as a name fails that input instead of reporting success",
         build_standalone_cseq_label_refused, 1, r"ERROR IN", None,
         ext=".bcseq", check=check_not_written("{stem}/" + "A" * 300 + ".mid")),
    Case("seq-velocity-range", "a loose .bcseq: velocity range (0xB3) scales each later note-on velocity by range/127",
         build_velocity_range_sequence, 0, r"\S", r"ERROR IN",
         ext=".bcseq",
         check=check_midi_events("{stem}.mid", [(0, 58, 100, 0, 12), (0, 60, 50, 12, 24),
                                                (0, 62, 64, 24, 36), (0, 65, 100, 36, 48)])),
    mute_case(1, [(0, 60, 100, 0, 48), (0, 64, 100, 24, 48), (0, 66, 100, 24, 54)], False),
    mute_case(2, [(0, 60, 100, 0, 12), (0, 64, 100, 24, 48), (0, 66, 100, 24, 54)], False),
    mute_case(3, [(0, 60, 100, 0, 12), (0, 64, 100, 24, 48), (0, 66, 100, 24, 54)], True),
    mute_case(4, [(0, 60, 100, 0, 48), (0, 62, 100, 12, 36), (0, 64, 100, 24, 48), (0, 66, 100, 24, 54)], False),
    Case("seq-mute-mode-2-tie", "a loose .bcseq: track mute mode 2 ends a held tie where it runs, not at the Fin",
         build_mute_release_tie_sequence, 0, r"\S", r"ERROR IN",
         ext=".bcseq", check=check_midi_events("{stem}.mid", [(0, 60, 100, 0, 24)])),
    Case("seq-mute-mode-3-after-release", "a loose .bcseq: track mute mode 3 after a mode 2 finds no channel to stop (no All Sound Off), but does after a new note",
         build_mute_stop_after_release_sequence, 0, r"\S", r"ERROR IN",
         ext=".bcseq",
         check=check_midi_events("{stem}.mid", [(0, 60, 100, 0, 12), (0, 62, 100, 20, 30)],
                                 {120: [(0, 30, 0)]})),
    Case("seq-mute-mode-3-after-detach", "a loose .bcseq: track mute mode 3 after a tie edge or mono on finds no channel to stop (no All Sound Off)",
         build_mute_stop_after_detach_sequence, 0, r"\S", r"ERROR IN",
         ext=".bcseq",
         check=check_midi_events("{stem}.mid", [(0, 60, 100, 0, 6), (0, 62, 100, 12, 18)],
                                 {120: []})),
    Case("seq-release-at-tie-edge", "a loose .bcseq: a note not waited for is released at a tie edge, whichever way the tie goes and even when it was already off",
         build_release_at_tie_edge_sequence, 0, r"\S", r"ERROR IN",
         ext=".bcseq", check=check_midi_events("{stem}.mid", [(0, 60, 100, 0, 12), (0, 62, 100, 18, 24)])),
    Case("seq-release-at-mono-on", "a loose .bcseq: a note not waited for is released where mono turns on, and not where it turns off",
         build_release_at_mono_on_sequence, 0, r"\S", r"ERROR IN",
         ext=".bcseq", check=check_midi_events("{stem}.mid", [(0, 60, 100, 0, 12), (0, 62, 100, 18, 48)])),
    Case("seq-release-at-mono-on-tie", "a loose .bcseq: a held tie is closed where mono turns on, not at the Fin",
         build_release_at_mono_on_tie_sequence, 0, r"\S", r"ERROR IN",
         ext=".bcseq", check=check_midi_events("{stem}.mid", [(0, 60, 100, 0, 24)])),
    Case("seq-tie-velocity-range", "a loose .bcseq: a velocity range changing under a tie does not split the tie's segment",
         build_tie_velocity_range_sequence, 0, r"\S", r"ERROR IN",
         ext=".bcseq", check=check_midi_events("{stem}.mid", [(0, 60, 100, 0, 24)])),
    Case("seq-fin-release", "a loose .bcseq: a note not waited for is released where its track reaches Fin",
         build_fin_release_sequence, 0, r"\S", r"ERROR IN",
         ext=".bcseq", check=check_midi_events("{stem}.mid", [(0, 60, 100, 0, 12)])),
    Case("seq-envelope-reset", "a loose .bcseq: envelope reset (0xFB) sends the controllers its overrides set back to 64",
         build_envelope_reset_sequence, 0, r"\S", r"ERROR IN",
         ext=".bcseq",
         check=check_midi_events("{stem}.mid", [(0, 60, 100, 0, 12), (0, 62, 100, 12, 24)],
                                 {73: [(0, 0, 96), (0, 12, 64)], 75: [(0, 0, 64)],
                                  72: [(0, 0, 72), (0, 12, 64)]})),
    Case("seq-mute-mode-3-track9", "a loose .bcseq: track 9 is moved off the GM drum channel and its mute mode 3 sends All Sound Off on the channel it moved to",
         build_mute_stop_track9_sequence, 0, r"\S", r"ERROR IN",
         ext=".bcseq", check=check_midi_events("{stem}.mid", [(1, 60, 100, 0, 12)], {120: [(1, 12, 0)]})),
    Case("seq-velocity-range-to-zero", "a loose .bcseq: a velocity range that scales a velocity to 0 leaves that note out and says so",
         build_velocity_range_to_zero_sequence, 0, r"content skipped or approximated", r"ERROR IN",
         ext=".bcseq", check=check_midi_events("{stem}.mid", [(0, 62, 1, 12, 24)])),
    Case("seq-counted-loop-forever", "a loose .bcseq: a counted loop (0xD4) whose count is 0 never ends, so the track ends at its 0xFC and nothing after it is written",
         lambda: build_counted_loop_sequence(0), 0, r"\S", r"ERROR IN",
         ext=".bcseq",
         check=check_both(check_midi_events("{stem}.mid", [(0, 60, 100, 0, 12)],
                                            {116: [(0, 0, 0)], 117: [(0, 12, 127)]}),
                          check_midi_track_end("{stem}.mid", 12, 13),
                          check_midi_markers("{stem}.mid", [(0, "loopStart"), (12, "loopEnd")]))),
    Case("seq-counted-loop-finite", "a loose .bcseq: a counted loop of a nonzero count is written once with its EMIDI markers and the code after it plays",
         lambda: build_counted_loop_sequence(2), 0, r"\S", r"ERROR IN",
         ext=".bcseq",
         check=check_both(check_midi_events("{stem}.mid", [(0, 60, 100, 0, 12), (0, 64, 100, 12, 24)],
                                            {116: [(0, 0, 2)], 117: [(0, 12, 127)]}),
                          check_midi_track_end("{stem}.mid", 24, 25),
                          check_midi_markers("{stem}.mid", []))),
    Case("seq-counted-loop-forever-exit", "a loose .bcseq: a conditional jump out of a loop that never ends is its exit, taken once, so the code after the loop is written",
         lambda: build_counted_loop_gated_jump_sequence("exit"), 0, r"\S", r"ERROR IN",
         ext=".bcseq",
         check=check_both(check_midi_events("{stem}.mid", [(0, 60, 100, 0, 12), (0, 64, 100, 12, 24)],
                                            {116: [(0, 0, 0)], 117: [(0, 12, 127)]}),
                          check_midi_track_end("{stem}.mid", 24, 25),
                          check_midi_markers("{stem}.mid", []))),
    Case("seq-counted-loop-forever-branch", "a loose .bcseq: a conditional jump that stays inside a loop that never ends is not an exit, so the body is written once and the track ends at the 0xFC",
         lambda: build_counted_loop_gated_jump_sequence("branch"), 0, r"\S", r"ERROR IN",
         ext=".bcseq",
         check=check_both(check_midi_events("{stem}.mid",
                                            [(0, 60, 100, 0, 12), (0, 62, 100, 12, 24), (0, 65, 100, 24, 36)],
                                            {116: [(0, 0, 0)], 117: [(0, 36, 127)]}),
                          check_midi_track_end("{stem}.mid", 36, 37),
                          check_midi_markers("{stem}.mid", [(0, "loopStart"), (36, "loopEnd")]))),
    Case("seq-counted-loop-forever-variant", "a loose .bcseq: a conditional jump to another variant of the body, which ends in a 0xFC of the same loop, is not an exit, so one variant is written",
         lambda: build_counted_loop_gated_jump_sequence("variant"), 0, r"\S", r"ERROR IN",
         ext=".bcseq",
         check=check_both(check_midi_events("{stem}.mid", [(0, 60, 100, 0, 12)],
                                            {116: [(0, 0, 0)], 117: [(0, 12, 127)]}),
                          check_midi_track_end("{stem}.mid", 12, 13),
                          check_midi_markers("{stem}.mid", [(0, "loopStart"), (12, "loopEnd")]))),
    Case("seq-counted-loop-forever-idle", "a loose .bcseq: a loop that never ends and holds only a rest ends the track but marks no loop span",
         build_counted_loop_idle_sequence, 0, r"\S", r"ERROR IN",
         ext=".bcseq",
         check=check_both(check_midi_events("{stem}.mid", [(0, 60, 100, 0, 12)],
                                            {116: [(0, 12, 0)], 117: [(0, 24, 127)]}),
                          check_midi_track_end("{stem}.mid", 24, 25),
                          check_midi_markers("{stem}.mid", []))),
    Case("standalone-cbnk-empty", "a loose .bcbnk that names no sample converts to a .sf2",
         build_standalone_cbnk_empty, 0, r"\S", r"ERROR IN",
         ext=".bcbnk", check=check_written("{stem}.sf2")),
    Case("standalone-cbnk-samples", "a loose .bcbnk that names samples is refused, with no output",
         build_standalone_cbnk_samples, 1, r"MESSAGE", None,
         ext=".bcbnk", check=check_not_written("{stem}.sf2")),
    Case("standalone-cgrp", "a loose .bcgrp extracts its waves, sequence and sample-free bank; a bank that names a sample is written but reported, not converted",
         build_standalone_cgrp, 0, r"content skipped or approximated", r"ERROR IN",
         ext=".bcgrp",
         check=lambda out_dir, stem: (
             check_has_types(".wav", ".bcwav", ".mid", ".bcbnk", ".sf2")(out_dir, stem)
             # the bank that names a sample is the one that must NOT have been converted
             or check_not_written("{stem}/BANK_%d/BANK_%d.sf2" % (GROUP_SAMPLE_BANK_ID, GROUP_SAMPLE_BANK_ID))(out_dir, stem))),
    Case("standalone-cwar-over-its-own-wave", "a loose .bcwar inside its own output folder would overwrite itself: refused, input intact",
         None, 1, r"refusing to write", None,
         check=check_unchanged("0/0.bcwav", build_bcwar([build_cwav_pcm8()])),
         inputs=inputs_cwar_over_its_own_wave),
    Case("standalone-cgrp-over-its-own-sequence", "a loose .bcgrp inside its own output folder would overwrite itself: refused, input intact",
         None, 1, r"refusing to write", None,
         check=check_unchanged("SEQ_%d/SEQ_%d.bcseq" % (GROUP_SEQUENCE_FILE_ID, GROUP_SEQUENCE_FILE_ID),
                               build_standalone_cgrp()),
         inputs=inputs_cgrp_over_its_own_sequence),
    Case("standalone-wave-name-collision", "two loose waves with one name: the second is refused, the first's .wav stays",
         None, 1, r"refusing to write", None,
         check=check_wave_pcm("0.wav", PCM8_A, then=("other.wav",)),
         inputs=inputs_wave_name_collision),
    Case("standalone-war-name-collision", "two loose wave archives with one name: the second is refused, the first's folder stays",
         None, 1, r"refusing to write", None,
         check=check_wave_pcm("W/0.wav", PCM8_A),
         inputs=inputs_war_name_collision),
    Case("standalone-output-is-another-input", "a loose wave whose .wav would land on another input of the run: refused, that input intact",
         None, 1, r"refusing to write", None,
         check=check_unchanged("0.wav", build_cwav_pcm8(PCM8_B)),
         inputs=inputs_output_is_another_input),
    Case("standalone-output-is-a-hard-link-of-the-input", "a loose wave whose .wav is a hard link to the input itself: refused, input intact",
         None, 1, r"refusing to write", None,
         check=check_unchanged("../in/0.bcwav", build_cwav_pcm8(PCM8_A)),
         inputs=inputs_output_is_a_hard_link_of_the_input),
    Case("standalone-folder-is-an-input", "a loose .bcwar with no extension whose output folder would be the input file: refused, input intact",
         None, 1, r"refusing to write", None,
         check=check_unchanged("G", build_bcwar([build_cwav_pcm8()])),
         inputs=inputs_folder_is_an_input),
    Case("standalone-archive-over-a-loose-input", "an archive, then a loose wave at a path the archive would extract to: refused, input intact",
         None, 1, r"refusing to write", None,
         check=check_unchanged("game/WARC_0/0.bcwav", build_cwav_pcm8(PCM8_B)),
         inputs=inputs_archive_then_a_loose_input_in_its_folder),
    Case("standalone-loose-input-then-the-archive-over-it", "a loose wave, then an archive that would extract over it: refused, input intact",
         None, 1, r"refusing to write", None,
         check=check_unchanged("game/WARC_0/0.bcwav", build_cwav_pcm8(PCM8_B)),
         inputs=inputs_a_loose_input_in_an_archives_folder_then_the_archive),
    Case("standalone-archive-in-its-own-folder", "an archive extracted into the folder it already lies in: converts, archive intact",
         None, 0, r"0\.bcwav", r"refusing to write",
         check=check_both(check_unchanged("game/game.bcsar", build_archive(direct_war=True)[0]),
                          check_has_types(".bcwar", ".bcwav", ".log")),
         inputs=inputs_archive_in_its_own_folder),
    Case("standalone-archive-in-its-own-folder-beside-another-input", "an archive in its own folder beside a second input: refused, both intact",
         None, 1, r"refusing to write into", None,
         check=check_both(check_unchanged("game/game.bcsar", build_archive(direct_war=True)[0]),
                          check_unchanged("game/other.bcwav", build_cwav_pcm8(PCM8_B))),
         inputs=inputs_archive_in_its_own_folder_with_another_input),
    Case("standalone-non-bcsar-archive-in-its-own-folder", "an archive not named .bcsar in its own folder: refused, archive intact",
         None, 1, r"refusing to write into", None,
         check=check_unchanged("game/game.bcgrp", build_archive(direct_war=True)[0]),
         inputs=inputs_non_bcsar_archive_in_its_own_folder),
    Case("direct-wsd-control", "a wave sound file of the archive's own: one wave sound, written as A.wav",
         build_direct_wsd_control, 0, r"(?m)^A\.wav\s*$", r"ERROR IN",
         tool_markers={"--verify": r"BCWSD\s+matched=1\s+mismatched=0"}),
    Case("group-wsd-control", "a wave sound file in a group, listed ahead of the wave archive it plays",
         build_group_wsd_control, 0, r"(?m)^A\.wav\s*$", r"ERROR IN",
         tool_markers={"--verify": r"BCWSD\s+matched=1\s+mismatched=0"}),
    Case("group-wsd-variants", "a group holds two different wave sound files under one file id: both are written",
         build_group_wsd_variants, 0, r"(?m)^A\.wav\s*$", r"ERROR IN",
         files=("WSD_2/A.wav", "WSD_2_2/A.wav")),
    Case("group-wsd-identical-repeat", "a group holds the same wave sound file twice: it is written once",
         build_group_wsd_identical_repeat, 0, r"(?m)^A\.wav\s*$", r"ERROR IN",
         files=("WSD_2/A.wav",), absent=("WSD_2_2",)),
    Case("direct-wsd-gap-roundtrip", "the wave sound file has non-zero padding no field accounts for",
         build_direct_wsd_gap_roundtrip, 0, r"(?m)^A\.wav\s*$", r"ERROR IN",
         tool_markers={"--verify": r"BCWSD\s+matched=1\s+mismatched=0"}),
    Case("direct-wsd-note-fields-roundtrip", "the note info sets all five optional fields (none in the corpus does)",
         build_direct_wsd_note_fields_roundtrip, 0, r"(?m)^A\.wav\s*$", r"ERROR IN",
         tool_markers={"--verify": r"BCWSD\s+matched=1\s+mismatched=0"}),
    Case("direct-wsd-unknown-flags", "the wave sound info sets a flag bit the parser has no field for: a notice, the rest written",
         build_direct_wsd_unknown_flags, 0, r"\S", r"ERROR IN",
         files=("WARC_0/0.wav", "WSD_1/WSD_1.bcwsd", "direct-wsd-unknown-flags.log"), absent=("WSD_1/A.wav",)),
    Case("direct-wsd-table-count-past-end", "the wave-id table declares 0x7FFFFFFF entries: a notice, the rest written",
         build_direct_wsd_table_count_past_end, 0, r"\S", r"ERROR IN",
         files=("WARC_0/0.wav", "WSD_1/WSD_1.bcwsd", "direct-wsd-table-count-past-end.log"), absent=("WSD_1/A.wav",)),
    Case("direct-wsd-orphan-past-end", "a CWSD in the FILE table no record names runs 256 MiB past the archive: a notice, the rest written",
         build_direct_wsd_orphan_past_end, 0, r"\S", r"ERROR IN",
         files=("WARC_0/0.wav", "WSD_1/A.wav", "direct-wsd-orphan-past-end.log"), absent=("WSD_2",)),
    Case("direct-wsd-record-names-other-file", "a wave sound record names the wave archive, not a CWSD: a notice, the rest written",
         build_direct_wsd_record_names_other_file, 0, r"\S", r"ERROR IN",
         files=("WARC_0/0.wav", "WSD_1/WSD_1.bcwsd", "WSD_1/0.wav", "direct-wsd-record-names-other-file.log"), absent=("WSD_0",)),
    Case("group-wsd-past-end", "a group's CWSD runs 256 MiB past the group: a notice, the group's other files written",
         build_group_wsd_past_end, 0, r"\S", r"ERROR IN",
         files=("WARC_1/0.wav", "WSD_2/A.wav", "group-wsd-past-end.log"), absent=("WSD_2_2",)),
    Case("group-wsd-own-war", "two groups hold the same wave sound file and their own wave archive of one file id: each plays its own",
         build_two_groups_own_wars, 0, r"(?m)^A\.wav\s*$", r"ERROR IN",
         files=("WSD_4/A.wav", "WSD_4_2/A.wav"),
         contains=(("WSD_4/A.wav", FIRST_PCM), ("WSD_4_2/A.wav", SECOND_PCM))),
    Case("group-wsd-war-in-later-group", "a group's wave sound file plays a wave archive only a later group stores",
         build_group_wsd_war_in_later_group, 0, r"(?m)^A\.wav\s*$", r"ERROR IN",
         files=("WSD_4/A.wav",), contains=(("WSD_4/A.wav", SECOND_PCM),)),
    Case("direct-wsd-copy-beside-group-copy", "the archive's own wave sound file and a group's byte-identical copy are both converted",
         build_direct_wsd_copy_beside_group_copy, 0, r"(?m)^A\.wav\s*$", r"ERROR IN",
         files=("WSD_0/A.wav", "WSD_0_2/A.wav"), contains=(("WSD_0/A.wav", FIRST_PCM), ("WSD_0_2/A.wav", FIRST_PCM))),
    Case("direct-wsd-war-in-later-group", "the archive's own wave sound file plays a wave archive only a later group holds",
         build_direct_wsd_war_in_later_group, 0, r"(?m)^A\.wav\s*$", r"ERROR IN",
         files=("WSD_0/A.wav",), contains=(("WSD_0/A.wav", SECOND_PCM),)),
    Case("kit-program-change-off-the-drum-channel", "a program change to a drum kit from channel 0 reaches the kit's preset, not another instrument",
         build_kit_program_change, 0, r"\S", r"ERROR IN",
         check=check_kit_reachable),
    Case("kit-first-key", "a drum kit whose key range starts at key 36: its zones sit on keys 36..39",
         build_kit_first_key, 0, r"\S", r"ERROR IN",
         check=check_kit_keys),
    Case("bank-note-flags-without-volume", "a bank note leaves its volume out (flags 0x21D): it converts like the note that writes the default",
         build_bank_note_flags_without_volume, 0, r"\S", r"ERROR IN",
         check=check_same_zones),

    Case("warc-symbol-dotdot", "a wave archive whose symbol is '..': everything it writes stays in the archive's folder",
         None, 0, r"\S", r"ERROR IN",
         check=check_both(check_contained, check_count(".bcwar", 1), check_waves(FIRST_SAMPLES)),
         inputs=named_input("warc-symbol-dotdot", build_warc_symbol_dotdot)),
    Case("bank-symbol-dotdot", "a bank whose symbol is '..': everything it writes stays in the archive's folder",
         None, 0, r"\S", r"ERROR IN",
         check=check_both(check_contained, check_count(".bcbnk", 1), check_count(".sf2", 1)),
         inputs=named_input("bank-symbol-dotdot", build_bank_symbol_dotdot)),
    Case("group-bank-symbol-dotdot", "a group-resident bank whose INFO symbol is '..': it is written inside the archive's folder",
         None, 0, r"\S", r"ERROR IN",
         check=check_both(check_contained, check_count(".bcbnk", 1), check_count(".sf2", 1)),
         inputs=named_input("group-bank-symbol-dotdot", build_group_bank_symbol_dotdot)),
    Case("warc-symbol-collision", "three wave archives share one symbol: each keeps its folder and its wave",
         None, 0, r"\S", r"ERROR IN",
         check=check_both(check_count(".bcwar", 3), check_waves(FIRST_SAMPLES, SECOND_SAMPLES, THIRD_SAMPLES)),
         inputs=named_input("warc-symbol-collision", build_warc_symbol_collision)),
    Case("bank-symbol-collision", "three banks share one symbol: each keeps its .bcbnk and .sf2",
         None, 0, r"\S", r"ERROR IN",
         check=check_both(check_count(".bcbnk", 3), check_count(".sf2", 3)),
         inputs=named_input("bank-symbol-collision", build_bank_symbol_collision)),
    Case("group-bank-symbol-collision", "three group-resident banks share one INFO symbol: each is written under its own name",
         None, 0, r"\S", r"ERROR IN",
         check=check_both(check_count(".bcbnk", 3), check_count(".sf2", 3)),
         inputs=named_input("group-bank-symbol-collision", build_group_bank_symbol_collision)),
    Case("group-symbol-collision", "two groups share one symbol: each keeps its .bcgrp and its wave archive",
         None, 0, r"\S", r"ERROR IN",
         check=check_both(check_count(".bcgrp", 2), check_waves(FIRST_SAMPLES, SECOND_SAMPLES)),
         inputs=named_input("group-symbol-collision", build_group_symbol_collision)),
    Case("warc-fallback-collision", "a group's unnamed wave archive falls back to the name a direct wave archive's symbol took: both survive, the fallback suffixed",
         None, 0, r"\S", r"ERROR IN",
         check=check_both(check_count(".bcwar", 2), check_waves(FIRST_SAMPLES, SECOND_SAMPLES)),
         inputs=named_input("warc-fallback-collision", build_warc_fallback_collision)),
    Case("group-warc-symbol-collision", "a group-held wave archive and a direct one share a symbol: both survive",
         None, 0, r"\S", r"ERROR IN",
         check=check_waves(FIRST_SAMPLES, SECOND_SAMPLES),
         inputs=named_input("group-warc-symbol-collision", build_group_warc_symbol_collision)),
    Case("group-warc-takes-bank-symbol", "a bank record's symbol must not name a group's wave archive of the same file id: both wave archives survive",
         None, 0, r"\S", r"ERROR IN",
         check=check_both(check_count(".bcwar", 2), check_waves(FIRST_SAMPLES, SECOND_SAMPLES)),
         inputs=named_input("group-warc-takes-bank-symbol", build_group_warc_takes_bank_symbol)),
    Case("group-seq-symbol-collision", "two group sequences of one symbol: both .mid are written, each starting on its own note",
         None, 0, r"\S", r"ERROR IN",
         check=check_distinct_mids(2),
         inputs=named_input("group-seq-symbol-collision", build_group_seq_symbol_collision)),
    Case("direct-seq-case-collision", "two archive sequences whose symbols differ only in case: both .mid are written, each starting on its own note",
         None, 0, r"\S", r"ERROR IN",
         check=check_distinct_mids(2),
         inputs=named_input("direct-seq-case-collision", build_direct_seq_case_collision)),
    Case("bank-symbol-reserved-device", "banks named CON, NUL, COM1 and aux.x are written like any other",
         None, 0, r"\S", r"ERROR IN",
         check=check_both(check_contained, check_count(".bcbnk", 4), check_count(".sf2", 4)),
         inputs=named_input("bank-symbol-reserved-device", build_bank_symbol_reserved_device)),
    Case("bank-symbol-trailing-dot-space", "banks named dot., dot, 'space ' and space are four different folders",
         None, 0, r"\S", r"ERROR IN",
         check=check_both(check_contained, check_count(".bcbnk", 4), check_count(".sf2", 4)),
         inputs=named_input("bank-symbol-trailing-dot-space", build_bank_symbol_trailing_dot_space)),
    Case("bank-symbol-empty", "two banks with an empty symbol are two different folders, not the archive's own",
         None, 0, r"\S", r"ERROR IN",
         check=check_both(check_count(".bcbnk", 2), check_count(".sf2", 2), check_all_in_folders),
         inputs=named_input("bank-symbol-empty", build_bank_symbol_empty)),
    # An output file the file system refuses: every dump and conversion a run writes
    # is checked, so the run fails and names the file. One case per place that
    # writes, because each is its own piece of code. The refusal is a directory
    # standing at the file's path (Obstacle).
    refused_write("refused-write-log", "the archive's .log cannot be created",
                  build_direct_seq_control, "refused-write-log.log"),
    refused_write("refused-write-archive-bcwar", "a wave archive of the archive's own cannot be dumped",
                  build_direct_war_control, "WARC_0/WARC_0.bcwar"),
    refused_write("refused-write-archive-bcwav", "a wave archive's wave cannot be dumped",
                  build_direct_war_control, "WARC_0/0.bcwav"),
    refused_write("refused-write-archive-bcbnk", "a bank of the archive's own cannot be dumped",
                  lambda: build_named_archive(banks=["B"]), "B/B.bcbnk"),
    refused_write("refused-write-soundfont", "a bank's .sf2 cannot be created",
                  lambda: build_named_archive(banks=["B"]), "B/B.sf2"),
    refused_write("refused-write-archive-bcseq", "a sequence of the archive's own cannot be dumped",
                  build_direct_seq_control, "A/A.bcseq"),
    refused_write("refused-write-archive-bcgrp", "a group cannot be dumped",
                  build_group_seq_control, "A.bcgrp"),
    refused_write("refused-write-group-bcwar", "a wave archive in a group cannot be dumped",
                  build_group_seq_control, "WARC_1/WARC_1.bcwar"),
    refused_write("refused-write-group-bcbnk", "a bank in a group cannot be dumped",
                  lambda: build_named_archive(absent_banks=["B"]), "B/B.bcbnk"),
    refused_write("refused-write-group-bcseq", "a sequence in a group cannot be dumped",
                  build_group_seq_control, "SEQ_7.bcseq"),

    # Names outside ASCII. A symbol is bytes in the archive; a name that is UTF-8 text
    # becomes the folder it names, and bytes that are not text become underscores. The
    # loose wave is found by a path outside ASCII.
    Case("bank-symbol-non-ascii", "a bank whose symbol is Japanese text is written under that name",
         None, 0, r"\S", r"ERROR IN",
         files=("\u5171\u901a/\u5171\u901a.bcbnk", "\u5171\u901a/\u5171\u901a.sf2"),
         inputs=named_input("bank-symbol-non-ascii", lambda: build_named_archive(banks=["\u5171\u901a"]))),
    Case("bank-symbol-not-utf8", "a bank whose symbol is bytes that are not text is written under underscores",
         None, 0, r"\S", r"ERROR IN",
         files=("b__x/b__x.bcbnk", "b__x/b__x.sf2"),
         inputs=named_input("bank-symbol-not-utf8", lambda: build_named_archive(banks=[b"b\xff\xfex"]))),
    Case("input-path-non-ascii", "a loose wave whose own path is outside ASCII is read and converted",
         None, 0, r"\S", r"ERROR IN",
         check=check_written("\u30c6\u30b9\u30c8.wav"),
         inputs=lambda: [("\u97f3\u697d/\u30c6\u30b9\u30c8.bcwav", build_cwav_pcm8())]),
    Case("empty-file", "zero-byte file",
         build_empty_file, 1, r"could not open or read file", None),
    Case("missing-file", "path does not exist",
         build_missing_file, 1, r"could not open or read file", None),
]


def ascii_safe(text):
    """Make captured output printable on any console encoding (cp1252 etc.)."""
    return text.encode("ascii", "replace").decode("ascii")


def run_case(case, caesar, work, out_dir):
    """Run one fixture; return (passed, summary line, combined output, fixture path).

    The path is None for a fixture that writes no file (the missing-file case).
    """
    if case.inputs is not None:
        # Several inputs in one run, in a directory of the case's own that starts
        # empty every time (a kept work directory must not carry a past run's output).
        case_dir = os.path.join(work, "cases", case.name)
        shutil.rmtree(case_dir, ignore_errors=True)
        out_dir = os.path.join(case_dir, "out")
        os.makedirs(out_dir)
        fixtures = []
        try:
            for relative, data in case.inputs():
                target = os.path.join(case_dir, relative)
                os.makedirs(os.path.dirname(target), exist_ok=True)
                if isinstance(data, Obstacle):
                    os.makedirs(target)
                    continue
                if isinstance(data, HardLink):
                    try:
                        os.link(os.path.join(case_dir, data.target), target)
                    except (OSError, NotImplementedError, AttributeError) as exc:
                        raise SkipCase("cannot make a hard link here (%s)" % exc)
                    continue
                with open(target, "wb") as handle:
                    handle.write(bytes(data))
                fixtures.append(target)
        except SkipCase as exc:
            return None, "SKIP %-26s %s" % (case.name, exc), "", None
        fixture = fixtures[0]
        path = fixture
    else:
        fixture = os.path.join(work, "fixtures", case.name + case.ext)
        data = case.build()
        if data is not None:
            with open(fixture, "wb") as handle:
                handle.write(bytes(data))
        fixtures = [fixture]
        path = fixture if data is not None else None

    # Each run starts from an empty output folder, so a kept work directory (--keep)
    # can never hand a file left by an earlier run to this one's checks. (A case with
    # inputs already started from an empty directory of its own, and what it made
    # under out/ is its own to keep: an obstacle stands there.)
    if case.inputs is None:
        shutil.rmtree(os.path.join(out_dir, case.name), ignore_errors=True)

    # cwd is the work directory so any stray relative output lands there, never
    # in the caller's checkout.
    try:
        proc = subprocess.run(
            [caesar, "-o", out_dir] + list(case.args) + fixtures,
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            cwd=work,
            timeout=TIMEOUT_SECONDS,
        )
    except subprocess.TimeoutExpired:
        line = "FAIL %-26s exit=timeout(%ds)  marker=n/a  %s" % (
            case.name, TIMEOUT_SECONDS, case.mechanism)
        return False, line, "", path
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

    # What the run wrote, once it has otherwise passed: a standalone child's check
    # reads the files under -o. The stem is the fixture's name less its last
    # extension, which is what ExtractChild names its outputs by.
    output_problem = None
    if exit_ok and marker_found and not forbidden and case.check is not None:
        output_problem = case.check(out_dir, os.path.splitext(os.path.basename(fixture))[0])
        if output_problem is not None:
            combined += "\nOUTPUT CHECK FAILED: " + output_problem


    # What the run left on disk, under the fixture's own output folder.
    folder = os.path.join(out_dir, case.name)
    file_problems = []
    for rel in case.files:
        if not os.path.exists(os.path.join(folder, rel)):
            file_problems.append("missing " + rel)
    for rel in case.absent:
        if os.path.exists(os.path.join(folder, rel)):
            file_problems.append("unexpected " + rel)
    for rel, wanted in case.contains:
        try:
            with open(os.path.join(folder, rel), "rb") as handle:
                if wanted not in handle.read():
                    file_problems.append("wrong samples in " + rel)
        except OSError:
            file_problems.append("missing " + rel)

    passed = exit_ok and marker_found and not forbidden and output_problem is None and not file_problems
    marker_label = "found" if marker_found else "MISSING"
    if forbidden:
        marker_label += ",forbidden-text-present"
    if output_problem is not None:
        marker_label += ",OUTPUT-WRONG"
    if file_problems:
        marker_label += ",files:" + "|".join(file_problems)
    line = "%s %-26s exit=%s (want %d)  marker=%s  %s" % (
        "PASS" if passed else "FAIL", case.name, exit_label,
        case.expect_exit, marker_label, case.mechanism)
    return passed, line, combined, path


def is_crash(returncode):
    """True for an exit status that is not an ordinary one.

    POSIX reports a fatal signal as a negative code. Windows reports an access
    violation as its NTSTATUS value (0xC0000005, which Python gives back as
    3221225477, or -1073741819 on a signed reading); every ordinary exit status
    of these programs is a small number, so anything above 255 is a crash too.
    """
    return returncode < 0 or returncode > 255


def run_crash_check(label, argv_prefix, case, path, work):
    """Run one read-only tool on one fixture; return (passed, line, output).

    Only that the tool ends on its own with an ordinary exit status is asserted,
    not which ordinary status, and its output only where the fixture names a
    marker for this tool's mode (Case.tool_markers).
    """
    try:
        proc = subprocess.run(
            argv_prefix + [path],
            stdin=subprocess.DEVNULL,
            stdout=subprocess.PIPE,
            stderr=subprocess.PIPE,
            cwd=work,
            timeout=TIMEOUT_SECONDS,
        )
    except subprocess.TimeoutExpired:
        line = "FAIL %-22s %-26s exit=timeout(%ds)" % (label, case.name, TIMEOUT_SECONDS)
        return False, line, ""
    except OSError as exc:
        raise HarnessError("cannot launch %s: %s" % (argv_prefix[0], exc))

    combined = (proc.stdout.decode("utf-8", errors="replace") + "\n"
                + proc.stderr.decode("utf-8", errors="replace"))

    if proc.returncode < 0:
        exit_label = "signal %d (crash)" % -proc.returncode
    elif proc.returncode > 255:
        exit_label = "0x%X (crash)" % (proc.returncode & 0xFFFFFFFF)
    else:
        exit_label = "%d" % proc.returncode

    marker = case.tool_markers.get(argv_prefix[1])
    marker_missing = marker is not None and re.search(marker, combined) is None

    passed = not is_crash(proc.returncode) and not marker_missing
    line = "%s %-22s %-26s exit=%s%s" % (
        "PASS" if passed else "FAIL", label, case.name, exit_label,
        "  marker=MISSING" if marker_missing else "")
    return passed, line, combined


def suppress_crash_dialogs():
    """Keep a crashing child from raising a modal dialog on Windows.

    A fixture that sends a tool into an access violation would otherwise wait on
    Windows Error Reporting until the timeout. The mode is inherited by the
    children, and only the dialogs are suppressed: the exit status is unchanged.
    """
    if os.name != "nt":
        return

    import ctypes

    SEM_FAILCRITICALERRORS = 0x0001
    SEM_NOGPFAULTERRORBOX = 0x0002
    SEM_NOOPENFILEERRORBOX = 0x8000
    ctypes.windll.kernel32.SetErrorMode(
        SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX)


def main(argv):
    parser = argparse.ArgumentParser(
        description="Corpus-free smoke check of caesar's malformed-input diagnostics.")
    parser.add_argument("--caesar", required=True, help="path to the caesar binary")
    parser.add_argument("--roundtrip", metavar="BINARY",
                        help="also run `BINARY --verify <fixture>` on every fixture written "
                             "and fail any that crashes (caesar-roundtrip)")
    parser.add_argument("--play", metavar="BINARY",
                        help="also run `BINARY --list <fixture>` on every fixture written "
                             "and fail any that crashes (caesar-play)")
    parser.add_argument("--keep", metavar="DIR",
                        help="write fixtures and output into DIR and keep it (debugging)")
    parser.add_argument("-v", "--verbose", action="store_true",
                        help="print each fixture's captured output")
    args = parser.parse_args(argv)

    caesar = os.path.abspath(args.caesar)
    if not os.path.isfile(caesar):
        print("diag-smoke: caesar binary not found: %s" % ascii_safe(caesar), file=sys.stderr)
        return 2

    # The extra programs, each as (label, argv before the fixture path).
    tools = []
    for flag, option, mode in (("--roundtrip", args.roundtrip, "--verify"),
                               ("--play", args.play, "--list")):
        if option is None:
            continue
        binary = os.path.abspath(option)
        if not os.path.isfile(binary):
            print("diag-smoke: %s binary not found: %s" % (flag, ascii_safe(binary)),
                  file=sys.stderr)
            return 2
        tools.append(("%s %s" % (os.path.basename(binary), mode), [binary, mode]))

    suppress_crash_dialogs()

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
    skipped_count = 0
    written = []
    crash_total = 0
    crash_passed = 0
    try:
        for case in CASES:
            passed, line, combined, path = run_case(case, caesar, work, out_dir)
            print(ascii_safe(line))
            if passed is None:
                skipped_count += 1
                continue
            if args.verbose or not passed:
                # A failing fixture always shows its output: that is the evidence.
                for text in combined.strip().splitlines():
                    print("    | " + ascii_safe(text))
            if passed:
                passed_count += 1
            if path is not None:
                written.append((case, path))

        # The crash check: every other program reads the same fixtures, and none
        # may die on one. A tool's own verdict on a damaged archive is not asserted.
        for label, argv_prefix in tools:
            for case, path in written:
                passed, line, combined = run_crash_check(label, argv_prefix, case, path, work)
                crash_total += 1
                print(ascii_safe(line))
                if args.verbose or not passed:
                    for text in combined.strip().splitlines():
                        print("    | " + ascii_safe(text))
                if passed:
                    crash_passed += 1
    except (HarnessError, OSError) as exc:
        print("diag-smoke: harness problem: %s" % ascii_safe(str(exc)), file=sys.stderr)
        return 2
    finally:
        if created_temp is not None:
            shutil.rmtree(created_temp, ignore_errors=True)

    print("diag-smoke: %d/%d passed%s" % (passed_count, len(CASES) - skipped_count,
          " (%d skipped: not a failure, but not checked here)" % skipped_count if skipped_count else ""))
    if tools:
        print("diag-smoke: %d/%d tool runs ended on their own" % (crash_passed, crash_total))
    if args.keep:
        print("diag-smoke: fixtures and output kept in %s" % ascii_safe(work))
    all_passed = passed_count == len(CASES) - skipped_count and crash_passed == crash_total
    return 0 if all_passed else 1


if __name__ == "__main__":
    sys.exit(main(sys.argv[1:]))
