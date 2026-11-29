#pragma once

#include "Options.hpp"

#include <string>

struct ParseContext;

// The child formats that also exist as files of their own. Almost every game
// ships its sound as archives (.bcsar), but a few ship loose files too: the
// IMA-ADPCM waves of the corpus are all standalone .bcwav, and a game's own
// extracted tree holds .bcwar / .bcbnk / .bcseq / .bcgrp. None is the sentinel
// for everything else (an archive, an unknown format, an unreadable file).
enum class ChildKind
{
	None,
	Cwav,
	Cwar,
	Cbnk,
	Cseq,
	Cgrp
};

// What the first four bytes of the file say it is. The file's name is never
// consulted. A file that is missing, shorter than four bytes, or carries any
// other magic -- including an archive's -- is None, so the caller's archive path
// reports it exactly as before.
ChildKind SniffChild(const std::string& fileName);

// Converts one standalone child file to the outputs the same child produces
// inside an archive, from the file's own bytes. Nothing is written over the
// input, and no copy of it is dumped (the archive path dumps one because the
// bytes were embedded; here they are already a file).
//
// Where the outputs land: outputDir is the folder they go in, or the input's own
// folder when empty (the -o rule, applied to a file instead of an archive).
//   CWAV  <dir>/<name>.wav
//   CSEQ  <dir>/<name>.mid, from the top of the sequence data with no bank
//         binding (the same as a group-resident sequence: a note of length 0
//         is told nothing about its bank, see Cgrp::Export).
//   CBNK  <dir>/<name>.sf2, but only for a bank that names no sample; a bank
//         with samples is refused (see below).
//   CWAR  <dir>/<name>/<n>.bcwav and <n>.wav, one pair per wave.
//   CGRP  <dir>/<name>/..., laid out as a group inside an archive lays out
//         its files, except that its banks are not converted (see below).
// <name> is the input's name without its last extension.
//
// A bank's samples are named by index into its archive's wave-archive table,
// which a loose file does not carry; resolving them against anything else
// would write a SoundFont of the wrong samples. So a CBNK that names samples
// throws a one-line reason, and a CGRP's banks are written out as .bcbnk,
// parsed, and reported in the default notice instead of converted.
//
// Returns false after a parse failure the context already printed; throws
// std::runtime_error with the reason otherwise (the caller prints it, as it
// does for any other input).
bool ExtractChild(ChildKind kind, const std::string& fileName, const Options& opts, ParseContext& ctx, const std::string& outputDir);
