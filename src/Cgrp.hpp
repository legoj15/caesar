#pragma once

#include "Cbnk.hpp"
#include "Cseq.hpp"
#include "Cwar.hpp"
#include "Cwsd.hpp"
#include "Options.hpp"

#include <cstdint>
#include <ios>
#include <map>
#include <set>
#include <string>
#include <utility>
#include <vector>

struct ParseContext;

struct CgrpFile
{
	uint32_t Id;

	// The internal/external discriminator, made explicit (it was an Offset ==
	// nullptr sentinel): Present is a marker == 0x1F00 entry whose data span lies
	// inside this group; the offset field is consumed unconditionally at parse (a
	// non-0x1F00 marker still advances past it) but only meaningful when Present.
	bool Present = false;
	uint32_t Offset = 0;   // span-relative (against Cgrp::Data); valid only when Present
	uint32_t Length = 0;

	uint32_t Marker = 0;   // retained presence marker (0x1F00 for an embedded file)

	// The record's own place in the INFO section (absolute, against Cgrp::Data), and
	// its offset word as stored (relative to the FILE section's first payload byte;
	// Offset above is zero for a file that is not Present, so the stored word is
	// kept here for Serialize).
	uint32_t RecordOffset = 0;
	uint32_t RawOffset = 0;
};

struct Cgrp
{
	ParseContext& Ctx;

	std::string FileName;
	std::streamoff Length;
	uint8_t* Data = nullptr;

	// The frame this object's constructor pushed (Push returns its id); the
	// destructor removes that frame by id, so the wave archives this group
	// stores in the archive-lifetime wave-archive table (WarTable) -- which outlive it -- keep
	// their own frames, and the group cannot leave its frame behind by
	// removing one of theirs.
	uint32_t Frame = 0;

	WarTable* Cwars;
	std::vector<Cbnk*> Cbnks;
	std::vector<Cseq*> Cseqs;
	std::map<int, bool> CseqsFromCsar;

	// Where the wave sound files found in this group are converted: at the end of
	// this group's Export, when its wave archives are stored over the table the
	// archive and earlier groups left, so each file resolves against this group's
	// own copies (a wave sound that table cannot resolve waits for the archive's last
	// pass, see CwsdSet::Finish). Set by the owning Csar; Export needs it when the group holds a
	// wave sound file (a lone group built only to be parsed has none).
	CwsdSet* WaveSounds = nullptr;

	// (kind, file id) -> the symbol name the CSAR level gave that KIND's record
	// for that file (Csar::NamesByKindAndId). A group-resident
	// bank/wave-archive/sequence carries only a numeric id in the group's own file
	// table, but the CSAR INFO section names it (and, for banks, leaves an empty
	// symbol-named directory). Looking the (kind, id) pair up here lets the group
	// extract into that name instead of a numeric duplicate -- and only for the
	// kind it asks by, so a bank record's symbol never names a group's wave
	// archive (the three record tables number their files independently, and an
	// id can carry a record of each at once).
	std::map<std::pair<std::string, uint32_t>, std::string> NamesFromCsar;

	// The archive's settled names of each kind a numeric fallback can collide
	// with ("WARC", "BANK"), folded (Csar::NamesTakenByKind, the UniqueNames
	// outputs); null for a group with no archive above it (Standalone.hpp),
	// whose folder nothing else writes into. A group-resident file the INFO
	// section does not enumerate falls back to TypedName(id), a name that never
	// took part in the archive's collision pass, so Export checks it here and
	// suffixes it apart when it lands on a name of its kind.
	std::map<std::string, std::set<std::string>>* NamesTakenByKind = nullptr;
	// Fallback names already handed out, by "<type>:<id>" (Csar::FallbackNames).
	std::map<std::string, std::string>* FallbackNames = nullptr;

	// The output paths already claimed by a sequence, and the (file id, start
	// offset) that claimed each (Csar::Export's claimedSeqFiles, shared with the
	// archive's own sequence pass so both halves of one extraction agree). A
	// group-resident sequence writes <name>.bcseq straight into the archive's
	// folder, and two of one symbol (or one whose symbol lands on a name the
	// archive's own pass used) composed one path, the later write clobbering the
	// earlier; a group now claims its path here and is suffixed apart on a
	// collision with a different (id, offset), exactly as a direct entry is.
	// Null for a group with no archive above it (Standalone.hpp), whose folder
	// nothing else writes into.
	std::map<std::string, std::pair<uint32_t, uint32_t>>* ClaimedSeqFiles = nullptr;
	Options Opts;

	// True when the group is a file converted on its own rather than a member of
	// an archive (Standalone.hpp). A bank's samples are named by index into the
	// ARCHIVE's wave-archive table, which a lone group does not have, so a bank
	// that names samples is dumped and parsed but not converted, and a notice says
	// so; a bank that names none converts as usual, and everything else in the
	// group extracts as it does inside an archive. Set before Export.
	bool Standalone = false;

	// --- Retained parse model ---
	//
	// Header words read and discarded before the split, retained for the stage-1
	// round-trip: Version (cgrpVersion), the chunk table in the order the file lists
	// it (ChunkIds) with each chunk's placement, FileLength (the 0x7801 FILE-chunk
	// length), and the INFX (0x7802) chunk kept as an opaque offset+length span (both
	// come straight from the chunk table, so this one is a true offset+length span).
	uint32_t Version = 0;
	std::vector<uint32_t> ChunkIds;
	uint32_t InfoOffset = 0;
	uint32_t InfoLength = 0;
	uint32_t FileOffset = 0;
	uint32_t FileLength = 0;
	uint32_t InfxOffset = 0;
	uint32_t InfxLength = 0;

	// What Serialize copies rather than rebuilds, once RetainSpans has run: the FILE
	// section's payload (the embedded files and the padding between them -- each file
	// is its own model) and the INFX chunk (a settled opaque span, see docs/HISTORY.md
	// "#9: INFX"; its offsets are relative to the chunk, so a verbatim copy stays valid
	// wherever it lands).
	std::vector<uint8_t> RawFile;
	std::vector<uint8_t> RawInfx;

	// The INFO file table (persistent), built by Parse and walked by Export.
	std::vector<CgrpFile> Files;

	// Csar hands over the span its just-written .bcgrp was serialised from (a
	// pointer + length into Csar's own already-loaded buffer), so the group no
	// longer re-reads the file it was just written from. FileName stays the full
	// output path (its parent directory is the archive folder the group extracts
	// into). Data is borrowed, never owned: the sole construction site is a
	// stack-local in Csar::Export, and Csar::Data outlives it, so the destructor
	// never frees it. The group's own children (Cbnk/Cseq borrow spans into this
	// Data, i.e. windows into Csar::Data; the group-resident Cwar copies) are all
	// freed before this borrowed Data would notionally end, so the chain is safe.
	Cgrp(const std::string& fileName, uint8_t* data, std::streamoff length, WarTable* cwars, const std::map<int, bool>& cseqsFromCsar, const std::map<std::pair<std::string, uint32_t>, std::string>& namesFromCsar, const Options& opts, ParseContext& ctx);
	~Cgrp();

	// Parse the CGRP/INFO headers and the file table into the model. No file
	// output, no child construction; every Assert/Error fires here. Call once
	// before Export.
	bool Parse();

	// Walk the parsed file table: dump each embedded sub-file, construct the child
	// Cbnk/Cseq/Cwar objects (in the file-table walk), then convert them in the
	// deferred second loops. The deferral keeps the stdout echoes and the
	// diagnostics of every group child at their historical points in the output
	// streams, so it is preserved exactly. Call only after a successful Parse.
	bool Export();

	// Copy the FILE payload and the INFX chunk out of the buffer into RawFile and
	// RawInfx, so Serialize no longer depends on it. Not done by Parse: the
	// converter never serializes. False when either runs past the file (both are
	// then left empty). Call only after a successful Parse().
	bool RetainSpans();

	// Re-serialize the parsed model back to the exact source .bcgrp bytes: the
	// inverse of Parse. The header and its chunk table, the INFO file table (each
	// record's offset word written as parsed, RawOffset) and the FILE header are
	// rebuilt from the typed fields; the FILE payload and the INFX chunk are copied
	// from RawFile / RawInfx. Reads only model state, never Data. Call only after a
	// successful Parse() and RetainSpans().
	std::vector<uint8_t> Serialize() const;
};
