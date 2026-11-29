#pragma once

#include "Cwav.hpp"

#include <cstdint>
#include <ios>
#include <map>
#include <string>
#include <vector>

struct ParseContext;

struct CwarCwav
{
	// Offset is stored relative to the .bcwar span base (Cwar::Data), not as a
	// raw pointer, so the record stays valid across a future buffer drop
	// (stage 1). Export reconstructs the read cursor as Data + Offset.
	uint32_t Offset;
	uint32_t Length;
};

struct Cwar
{
	ParseContext& Ctx;

	std::string FileName;
	std::streamoff Length;
	uint8_t* Data = nullptr;
	bool OwnsData = false;

	// The frame this object's constructor pushed (Push returns its id); the
	// destructor removes that frame by id -- the Cwavs freed ahead of it in
	// ~Cwar each remove their own, so nothing here depends on destruction
	// unwinding in push order.
	uint32_t Frame = 0;

	// Header word parsed off the CWAR/0x40 block, retained for round-trip.
	uint32_t Version = 0;              // cwarVersion
	uint32_t InfoOffset = 0;           // the 0x6800 INFO block placement
	uint32_t InfoLength = 0;

	// The FILE section: its placement as an offset+length window into Data (the
	// per-record Offsets below all resolve against it), and -- once RetainSpans
	// has run -- the bytes after its 8-byte header as an owned copy. The wave
	// files and the padding between them are an opaque span to the archive (each
	// wave is its own model, Cwav), so Serialize copies this and rebuilds
	// everything around it.
	uint32_t FileSpanOffset = 0;
	uint32_t FileSpanLength = 0;       // the FILE-section length word (header included)
	std::vector<uint8_t> RawFile;

	// The INFO cwav table: one offset+length record per sub-file, built by
	// Parse and consumed by Export. Retained so the model survives past the walk.
	std::vector<CwarCwav> CwavRecords;

	std::vector<Cwav*> Cwavs;

	// The parent hands over the span its just-written .bcwar was serialised
	// from (a pointer + length into the parent's already-loaded buffer), so the
	// child no longer re-reads the file it was just written from. FileName stays
	// the full output path (its directory is where the child .bcwav files are
	// written). ownsData = false borrows the parent's bytes (only where the
	// parent provably outlives this Cwar); true takes a private copy.
	Cwar(const std::string& fileName, uint8_t* data, std::streamoff length, bool ownsData, ParseContext& ctx);
	~Cwar();

	// Parse the CWAR/INFO/FILE headers into the model (the cwav table + FILE
	// span). No file output; every Assert fires here.
	bool Parse();

	// Write each sub-file's .bcwav from the parsed model and recurse into the
	// child Cwavs (construct -> Parse -> ExportWav), per file. Call only after a
	// successful Parse().
	bool Export();

	// Copy the FILE section's payload out of the buffer into RawFile, so Serialize
	// no longer depends on it. Not done by Parse: the converter never serializes.
	// False when the section runs past the file (RawFile is then left empty). Call
	// only after a successful Parse().
	bool RetainSpans();

	// Re-serialize the parsed model back to the exact source .bcwar bytes: the
	// inverse of Parse. The header, the INFO wave table (each record's offset
	// recomputed against the FILE section) and the FILE header are rebuilt from the
	// typed fields; the FILE payload is copied from RawFile. Reads only model
	// state, never Data. Call only after a successful Parse() and RetainSpans().
	std::vector<uint8_t> Serialize() const;
};

// The wave archives of one sound archive as its banks look them up. A bank's
// CWAV table names a wave archive by INDEX (the engine's item id, low 24 bits):
// a position in the archive's INFO wave-archive record table. That is neither a
// file id nor a rank within ByFileId -- group-resident wave archives are stored
// into the same map, and file ids are not dense -- so the record order travels
// with the live objects and Find resolves the index through it.
struct WarTable
{
	// The live wave archives by file id; a null slot is a record whose file is
	// not embedded in the archive (an external wave archive).
	std::map<int, Cwar*> ByFileId;

	// The file id each INFO wave-archive record names, in record order. Filled
	// by Csar::Parse; empty for a table with no archive behind it.
	std::vector<uint32_t> RecordIds;

	// The slot the bank-stored wave-archive index names, or ByFileId.end() when
	// the index is past the record table or no slot was stored for the record's
	// file id. A returned slot's pointer may still be null (external).
	std::map<int, Cwar*>::const_iterator Find(uint32_t index) const;
};
