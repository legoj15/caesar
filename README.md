<p align="center"><img src="assets/logo/caesar-salad.svg" width="180" alt="caesar salad logo: a bowl of greens with two orange slices"></p>

<h1 align="center">caesar salad</h1>

[![CI](https://github.com/legoj15/caesar/actions/workflows/build.yml/badge.svg)](https://github.com/legoj15/caesar/actions/workflows/build.yml)

A command-line tool that extracts the contents of Nintendo 3DS **BCSAR** sound
archives (`.bcsar`), converting the instrument banks into **SoundFont 2** (`.sf2`)
files and the music sequences into **MIDI** (`.mid`) files, and dumping the raw
wave archives it finds along the way.

## Building

Requirements: **CMake 3.21+** and a **C++17** compiler. On Windows, Visual Studio
2022 (or newer) with the *Desktop development with C++* workload provides both
(CMake and Ninja are bundled).

### Visual Studio (easiest)

1. **File → Open → Folder** and select this repository.
2. Visual Studio reads `CMakePresets.json` automatically. Pick the
   **Windows x64 (MSVC)** configuration, then **Build**.
3. The executable lands in `build/Release/caesar.exe` (or `build/Debug/`).

### Command line

From an *x64 Native Tools Command Prompt for VS*:

```
cmake --preset windows
cmake --build --preset release
```

The executable lands in `build/Release/caesar.exe`. Use `--preset debug` for a
debug build.

### Linux / macOS

Any C++17 toolchain (GCC, Clang, or AppleClang) and CMake 3.21+ work — no extra
dependencies to install. Either use the preset:

```
cmake --preset linux    # or: --preset macos
cmake --build --preset linux
```

or configure directly (what CI does):

```
cmake -S . -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build --config Release
```

The executable lands in `build/caesar`.

> Every push is built on Windows, Linux, and macOS by CI (see the badge above).
> Windows and Linux output is verified byte-for-byte identical on real archives;
> macOS builds in CI and is not yet output-verified.

## Usage

```
OVERVIEW: Caesar

USAGE: caesar [options] <inputs>

OPTIONS:
	-p		Do not ignore pan values of stereo samples
	-w		Show per-item warning detail (a summary of skipped/
			approximated content is shown by default)
	-o <dir>	Write output under <dir> (default: beside each input)
	-v, --version	Print the version and exit
	--pad-sustain[=SECONDS]
			Hold release-127 notes open for SECONDS (default 3.5).
			These stop instantly on hardware; their audible tail is
			DSP reverb a soundfont can't carry, so this fakes it by
			over-holding the note. Off by default.
```

For each input archive, caesar creates an output folder named after the archive
and writes the converted `.sf2`, `.mid`, and extracted wave files into it. By
default that folder is created beside the input file; pass `-o <dir>` (or
`--output-dir <dir>`) to collect every archive's folder under a chosen directory
instead. Multiple archives can be given in one invocation; a malformed one is
reported and skipped without affecting the others.

Single files taken out of an archive work too, whatever they are called: a
`.bcwav` wave becomes a `.wav`, a `.bcseq` sequence becomes a `.mid` (or a
folder of them, one per sequence it holds), and a
`.bcwar` (wave archive) or `.bcgrp` (group) becomes a folder of the same. A
`.bcbnk` bank needs the wave archives of the archive it came from, so on its own
it is only converted if it uses no samples, and is otherwise refused with a
message saying so; likewise, a bank inside a loose `.bcgrp` that uses samples is
written out as it is and reported, not converted.

caesar checks the files you give it against each other. It will not write a
loose file's output over one of them (or over a second name for one), and will
not extract an archive into a folder that holds another of them (a `.bcsar`
already sitting in its own output folder is fine). If two of them
would write to the same place, such as two files of one name with `-o`, the
second is skipped with a message and the exit code is 1; the first one's output
stays.

## Listening to the output

Each bank folder holds one `.sf2` instrument file and the `.mid` songs that use
it. Any MIDI player that can load a SoundFont will play them.

The easiest setup on Windows is [foobar2000](https://www.foobar2000.org/) with
the **foo_midi** component: open a `.mid` and it picks up the `.sf2` sitting in
the same folder by itself, and songs that loop on the console loop there too.
Set foo_midi's synthesizer to **FluidSynth**, which is what caesar's output is
tuned against.

Other players work as long as you point them at the `.sf2` next to the song.
Two things to expect: sound effects and streamed music are not converted, and
songs sound drier than on a 3DS, because the console adds its reverb while
playing and a SoundFont cannot carry it.

## Roadmap

This fork is actively evolving. See the [issues page](https://github.com/legoj15/caesar/issues) for the plan
toward the first maintained release and beyond.

## Licensing

caesar is licensed under the **GPL-3.0** (see [LICENSE](LICENSE)). It bundles two
third-party libraries under `src/`:

- **sf2cute 0.2** (`src/sf2cute-0.2`) — SoundFont 2 writer, zlib license.
- **libsmfc** (`src/libsmfc`) — Standard MIDI File writer by loveemu, vendored
  from [loveemu-lab](https://github.com/loveemu/loveemu-lab) under the MIT
  license (see [src/libsmfc/LICENSE](src/libsmfc/LICENSE)).

Both the MIT and zlib licenses are compatible with the GPL-3.0, so the combined
binary is distributable under the GPL-3.0 with those third-party notices
retained.
