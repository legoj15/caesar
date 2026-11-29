#!/usr/bin/env python3
"""Census of the converter's drum-kit program changes: does a kit reach its preset?

    kit_census.py --caesar CAESAR [ARCHIVE ...] [--list FILE] [--jobs N] [--work DIR]
                  [--corpus DIR] [--json FILE]

A drum kit (a bank instrument of type 0x6002) is selected by a sequence's 0x81
program change like any other instrument, by its flat index in the bank. The
converter writes that as bank = index / 128 and program = index % 128, and the
.sf2 beside the .mid has to carry a preset at that (bank, program) that plays the
instrument of that index (the preset and the instrument it plays are named by
the index). A kit written only to the GM percussion bank (128) is reached from
the GM drum channel (9) alone: a player that forces channel 9 to bank 128 finds
it there, and any other channel asks for a melodic preset that does not exist.

For every archive named (the whole corpus under --corpus when none is), the tool
runs the converter into a scratch folder, reads each .mid's program changes, the
.sf2 beside it and the .bcbnk beside that (for which instruments are kits), counts
and deletes the folder. Counted, over every program change that selects a kit:

  off the drum channel / on channel 9: how many, and of those how many land on a
  preset that plays the kit through the (bank, program) the .mid wrote ("reached"),
  and, for channel 9, through (128, program), the lookup of a player that forces
  the drum bank ("reached by drum bank").

A kit the .sf2 carries no preset for at all (it has no zone to play) is counted
apart ("kit without a preset"): it is not reachable by any layout.

--json writes the whole count. Standard library only; the readers are
tools/diag-smoke/diag_smoke.py's.
"""

import argparse
import collections
import json
import os
import shutil
import struct
import subprocess
import sys
import tempfile
from concurrent.futures import ThreadPoolExecutor
from pathlib import Path

HERE = Path(__file__).resolve().parent
sys.path.insert(0, str(HERE.parent / 'diag-smoke'))

import diag_smoke                      # noqa: E402  (the SF2 and MIDI readers)

CORPUS = r'E:\legoj\Documents\3DSWii Dumps\Dumps'
DRUM_CHANNEL = 9
DRUM_BANK = 128


def fail(message):
    sys.stderr.write('kit_census: %s\n' % message)
    raise SystemExit(2)


def kit_indices(path):
    """The instrument indices of a .bcbnk whose type is 0x6002 (a drum kit)."""
    data = Path(path).read_bytes()
    if data[:4] != b'CBNK' or len(data) < 0x30:
        return set()
    info = struct.unpack_from('<I', data, 24)[0]
    inst_table = info + 8 + struct.unpack_from('<I', data, info + 20)[0]
    count = struct.unpack_from('<I', data, inst_table)[0]
    kits = set()
    for i in range(count):
        magic, offset = struct.unpack_from('<II', data, inst_table + 4 + 8 * i)
        body = info + 24 + offset
        if magic == 0x5900 and body + 4 <= len(data) and struct.unpack_from('<I', data, body)[0] == 0x6002:
            kits.add(i)
    return kits


def census_folder(folder, mids, total):
    """Count the kit program changes of the .mid files of one bank folder."""
    sf2s = [f for f in os.listdir(folder) if f.lower().endswith('.sf2')]
    bcbnks = [f for f in os.listdir(folder) if f.lower().endswith('.bcbnk')]
    if len(sf2s) != 1 or len(bcbnks) != 1:
        total['mids_unpaired'] += len(mids)
        return
    presets = diag_smoke.read_sf2_presets(os.path.join(folder, sf2s[0]))
    kits = kit_indices(os.path.join(folder, bcbnks[0]))
    played_names = {name for _, name in presets.values() if name is not None}
    if kits:
        total['banks_with_kits'] += 1
        total['kit_instruments'] += len(kits)
        total['kit_instruments_with_preset'] += sum(1 for k in kits if str(k) in played_names)
    for mid in mids:
        total['mids'] += 1
        kit_mid = False
        for _, _, channel, bank, program in diag_smoke.read_midi_program_changes(os.path.join(folder, mid)):
            total['program_changes'] += 1
            index = bank * 128 + program
            if index not in kits:
                continue
            kit_mid = True
            side = 'drum_channel' if channel == DRUM_CHANNEL else 'other_channel'
            total[side + '_kit_changes'] += 1
            if str(index) not in played_names:
                total[side + '_kit_without_preset'] += 1
                continue
            if presets.get((bank, program), (None, None))[1] == str(index):
                total[side + '_reached'] += 1
            if channel == DRUM_CHANNEL and presets.get((DRUM_BANK, program), (None, None))[1] == str(index):
                total['drum_channel_reached_by_drum_bank'] += 1
            if index >= 128:
                total[side + '_kit_index_ge_128'] += 1
        if kit_mid:
            total['mids_with_kit_changes'] += 1


def census_archive(caesar, archive, work):
    """The counts for one archive (a Counter); the extraction folder is removed."""
    out = tempfile.mkdtemp(prefix='k', dir=work)
    total = collections.Counter()
    try:
        proc = subprocess.run([caesar, '-o', out, str(archive)], stdin=subprocess.DEVNULL,
                              stdout=subprocess.DEVNULL, stderr=subprocess.DEVNULL)
        total['archives'] += 1
        if proc.returncode != 0:
            total['archives_failed'] += 1
        for folder, _, files in os.walk(out):
            mids = [f for f in files if f.lower().endswith('.mid')]
            if mids:
                census_folder(folder, mids, total)
    finally:
        shutil.rmtree(out, ignore_errors=True)
    return total


def main(argv=None):
    parser = argparse.ArgumentParser(description=__doc__, formatter_class=argparse.RawDescriptionHelpFormatter)
    parser.add_argument('archives', nargs='*')
    parser.add_argument('--caesar', required=True)
    parser.add_argument('--list')
    parser.add_argument('--corpus', default=CORPUS)
    parser.add_argument('--jobs', type=int, default=6)
    parser.add_argument('--work')
    parser.add_argument('--json')
    args = parser.parse_args(argv)

    if not os.path.isfile(args.caesar):
        fail('no such executable: %s' % args.caesar)
    args.caesar = os.path.abspath(args.caesar)
    archives = list(args.archives)
    if args.list:
        archives += [line.strip() for line in Path(args.list).read_text().splitlines() if line.strip()]
    if not archives:
        archives = sorted(str(p) for p in Path(args.corpus).rglob('*.bcsar'))
    if not archives:
        fail('no archives')

    work = args.work or tempfile.mkdtemp(prefix='kit_census_')
    os.makedirs(work, exist_ok=True)
    grand = collections.Counter()
    per_archive = {}
    for archive in archives:
        if not os.path.isfile(archive):
            fail('no such archive: %s' % archive)
    # Largest first, so the biggest archive does not land last.
    archives.sort(key=lambda a: -os.path.getsize(a))
    with ThreadPoolExecutor(max_workers=args.jobs) as pool:
        for archive, counts in zip(archives, pool.map(lambda a: census_archive(args.caesar, a, work), archives)):
            per_archive[archive] = dict(counts)
            grand.update(counts)
    if not args.work:
        shutil.rmtree(work, ignore_errors=True)

    for key in sorted(grand):
        print('%-40s %d' % (key, grand[key]))
    if args.json:
        Path(args.json).write_text(json.dumps({'total': dict(grand), 'archives': per_archive}, indent=1))
    return 0


if __name__ == '__main__':
    sys.exit(main())
