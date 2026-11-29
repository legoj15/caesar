#pragma once

#include "Options.hpp"

#include <cstdint>
#include <filesystem>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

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

// The paths one run has to keep apart, shared by all its inputs. Loose outputs
// of different inputs land in the same -o folder, where two inputs of one name
// (a wave 0.bcwav from two folders: both want 0.wav) would silently replace each
// other; and an output must never land on a file that is itself an input of the
// run, or inside a folder that holds one (the input is read into memory first, so
// writing over it reports success and destroys the file).
//
// Name every input of the run first (AddInput), then claim each output just
// before writing it. A refused claim throws a one-line reason naming the path.
//
// An archive claims its output folder as a whole, from main, before it is
// extracted (ClaimFolder); its files are not claimed one by one. So an archive
// is refused when an input of the run lies anywhere in its folder (other than a
// .bcsar archive lying directly in its own folder, see ClaimFolder), and a loose
// input is refused when it would write into a folder an archive (or another
// loose input) already claimed; what an archive writes inside its own folder is
// otherwise unchecked.
class OutputClaims
{
public:
	// Names an input of the run: its file, and every folder it lies in.
	void AddInput(const std::string& fileName);

	// An output file: refused if it is an input of the run, or the same file as
	// one under another name (a hard link, a link, the same path spelled with a
	// different case), or an earlier input of the run already wrote it.
	void ClaimFile(const std::filesystem::path& output);

	// An output folder (everything an input writes under it): refused if the
	// folder's path is itself an input file, or if ANY input of the run lies
	// anywhere inside it, or an earlier input of the run already wrote there.
	// The inside rule is deliberately loud rather than precise: it refuses even
	// an input whose name no output could take (`caesar a/x.bcwav a.bcwar` writes
	// into a/, where a.bcwar's folder is a/a), because a folder that holds one of
	// the run's inputs is not one the run should be writing into.
	//
	// `owner` is the archive whose folder this is: an archive re-extracted where it
	// lies (`caesar -o out out/game/game.bcsar`) does not count against its own
	// folder, provided its canonical path lies directly in the folder and ends in
	// .bcsar (both read from its canonical path). No file an archive writes
	// directly in its folder is a .bcsar: its .log (the caller claims it with
	// ClaimFile), its groups' .bcgrp dumps and their .bcseq/.mid, and a nameless
	// child's .bcwar/.bcbnk dump. (A child folder named from a symbol can be;
	// creating it on top of the input fails loudly and overwrites nothing.) A loose
	// wave archive or group passes no owner: its waves and copies take names an
	// input can carry.
	void ClaimFolder(const std::filesystem::path& folder, const std::filesystem::path* owner = nullptr);

private:
	// True when `path` exists as a file that is the same file as an input of the
	// run. Only inputs with the same size and modification time are compared
	// (std::filesystem::equivalent), which every alias of one file shares, so no
	// alias is missed and the run does not compare against every input.
	bool IsInputByIdentity(const std::filesystem::path& path) const;

	std::set<std::string> InputFiles;
	// The first path registered under each key, to tell a repeated input from a
	// different file whose key folds to the same one.
	std::map<std::string, std::filesystem::path> FirstInputByKey;
	// How many distinct inputs lie (at any depth) inside each folder.
	std::map<std::string, std::size_t> InputFolders;
	std::set<std::string> Written;
	std::map<std::pair<std::uintmax_t, std::filesystem::file_time_type>, std::vector<std::filesystem::path>> InputsByStamp;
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
//   CSEQ  <dir>/<name>.mid from the top of the sequence data with no bank
//         binding (the same as a group-resident sequence: a note of length 0
//         is told nothing about its bank, see Cgrp::Export), for a file whose
//         LABL section names no entry point. A file with labels is a shared
//         sequence bank: one <dir>/<name>/<label>.mid per distinct label
//         target, each converted from that offset, the label made safe as an
//         archive names a sequence (TypedName "SEQ"; the first label in file
//         order names a shared target, and labels mapping to one safe name,
//         compared case-folded as a wave sound's names are, are suffixed _2,
//         _3, ...).
//   CBNK  <dir>/<name>.sf2, but only for a bank that names no sample; a bank
//         with samples is refused (see below).
//   CWAR  <dir>/<name>/<n>.bcwav and <n>.wav, one pair per wave.
//   CGRP  <dir>/<name>/..., laid out as a group inside an archive lays out
//         its files, except that a bank that names samples is not converted
//         (see below).
// <name> is the input's name without its last extension.
//
// A bank's samples are named by index into its archive's wave-archive table,
// which a loose file does not carry; resolving them against anything else
// would write a SoundFont of the wrong samples. So a CBNK that names samples
// throws a one-line reason, and a CGRP's banks that name samples are written
// out as .bcbnk, parsed, and reported in the default notice instead of
// converted. A bank that names none needs no table and converts in either.
//
// Every output is checked against `claims` (below) before it is written; a
// refused one throws, so the run reports it as that input's failure.
//
// Returns false after a parse failure the context already printed; throws
// std::runtime_error with the reason otherwise (the caller prints it, as it
// does for any other input).
bool ExtractChild(ChildKind kind, const std::string& fileName, const Options& opts, ParseContext& ctx, const std::string& outputDir, OutputClaims& claims);
