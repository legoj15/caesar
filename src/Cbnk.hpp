#pragma once

#include "Cwar.hpp"
#include "Options.hpp"

#include <ios>
#include <cstdint>
#include <string>
#include <map>
#include <utility>
#include <vector>

struct ParseContext;

// The raw sample reference the CWAV table parses: which wave-archive (Cwar) and
// which sample within it (Id). Key is the note's root key, filled in by the
// instrument walk when a note references this sample. The decoded PCM, sample
// rate, channel count and loop points are NOT stored here -- they are resolved
// live from the owning Cwav at SF2-emit time, so the parser never reaches into
// live Cwav objects (see Cbnk::Export's sample-creation loop). Cwar is the war
// index resolved as (raw first table word - 0x5000000): a position in the
// archive's INFO wave-archive record table, resolved through WarTable::Find.
// Serialize re-adds the 0x5000000 to reproduce the stored word.
struct CbnkCwav
{
	uint32_t Cwar = 0;
	uint32_t Id = 0;
	uint32_t Key = 0;
};

struct WaveSmpl
{
	uint32_t CuePointId;
	uint32_t Type;
	uint32_t Start;
	uint32_t End;
	uint32_t Fraction;
	uint32_t PlayCount;
};

// One velocity region: the sample and the parameters a note-on resolves (NW4C's
// VelocityRegionInfo; the engine's reader is mapped in docs/NW4C-disasm-handoff.md,
// "Session 9"). A region is the wave-table index, a flags word, and one 32-bit
// slot per set flag bit, in bit order: bit 0 the original key, 1 the volume, 2 the
// pan, 3 the f32 pitch ratio, 4 the note parameters (ignore-note-off, key group,
// interpolation, a zero pad byte), 9 the envelope (an offset from the region's
// start to a reference whose offset, relative to that reference, names the five
// ADSHR bytes). The engine reads no other bit, though every set bit takes a slot.
// A parameter whose bit is clear takes the engine's default (key 60, volume 127,
// pan 64, pitch 1.0, note parameters 0, all five envelope bytes 127). A flags word
// of exactly 0x21F -- every observed region -- takes the engine's fast path, which
// reads the curve at region + 0x28 whatever the reference says; Parse does too.
struct CbnkVelRegion
{
	// The region's absolute offset within the .bcbnk, and the velocity-table entry
	// that names it: its reference type word (0x5902 on every observed region; the
	// engine does not read it) and its offset, relative to the velocity table.
	uint32_t BodyOffset = 0;
	uint32_t RefType = 0;
	uint32_t RefOffset = 0;

	// The highest velocity this region answers: a range table's bound byte, the
	// velocity of an index table's entry, 127 for a direct table.
	uint8_t VelHigh = 127;

	// The raw wave-table index (only the primary region's is resolved, as the
	// note's Cwav), the flags word, and every slot word the flags lay out, raw and
	// in bit order (Serialize writes them back verbatim, including the slot of a
	// bit the engine does not read).
	uint32_t CwavIndex = 0;
	uint32_t Flags = 0;
	std::vector<uint32_t> Slots;

	// The decoded parameters (the engine reads only the low byte of the key,
	// volume and pan slots).
	uint32_t RootKey = 60;
	uint32_t Volume = 127;
	uint32_t Pan = 64;
	float Tune = 1.0f;
	uint8_t IgnoreNoteOff = 0;
	uint8_t KeyGroup = 0;
	uint8_t Interpolation = 0;

	// The envelope: where its reference sits and the reference's two words (all
	// zero when bit 9 is clear), and where the curve was read (zero when the
	// default curve applies).
	uint32_t EnvRefAt = 0;
	uint32_t EnvRefType = 0;
	uint32_t EnvRefOffset = 0;
	uint32_t EnvAt = 0;
	uint8_t Attack = 127;
	uint8_t Decay = 127;
	uint8_t Sustain = 127;
	uint8_t Hold = 127;
	uint8_t Release = 127;

	bool HasParam(uint32_t bit) const { return ((Flags >> bit) & 1) != 0; }
};

// One key region of an instrument -- the "note" the exporter and the player pick by
// key: a reference to a velocity table, which names one or more velocity regions.
struct CbnkNote
{
	bool Exists = true;

	// The note's file-order entry in the instrument's note-offset table: the raw
	// first word (0x5901 on an existing note, whatever the file carried otherwise)
	// and the body offset relative to the instrument body + 8. Retained so
	// Serialize rebuilds the table verbatim, including non-existent entries.
	uint32_t TableMagic = 0;
	uint32_t TableOffset = 0;

	// This note body's absolute offset within the .bcbnk (relative to Data), the
	// span-relative replacement for the old raw uint8_t* Offset. Parse locates the
	// body through it and the release-127 warning positions against it.
	uint32_t BodyOffset = 0;

	// The note body is a reference to its velocity table: Id is the reference's
	// type word -- 0x6000 a direct table (one region), 0x6001 a range table
	// (regions split by an upper velocity bound each), 0x6002 an index table (one
	// region per velocity from IndexMin to IndexMax) -- and VelTableOffset the
	// table's offset relative to the note body (8 on every observed note). The
	// engine reads the type as a half-word; the upper half is retained in Id.
	uint32_t Id = 0;
	uint32_t VelTableOffset = 0;
	uint8_t IndexMin = 0;
	uint8_t IndexMax = 0;

	// Every velocity region the table names, in table order. Serialize writes the
	// note from these.
	std::vector<CbnkVelRegion> Regions;

	// The first region's sample and parameters, which the SF2 exporter and the
	// player use: neither splits a zone by velocity yet (on the corpus only the 46
	// range-table notes carry a second region, and the engine picks it for
	// velocity 127 alone). A copy of Regions[0] made by Parse; Serialize does not
	// read it. CwavIndex is the raw index, kept apart from Cwav because the
	// out-of-range substitution repoints Cwav to the first sample.
	uint32_t CwavIndex = 0;

	CbnkCwav* Cwav = nullptr;
	uint8_t StartNote = 0;
	uint8_t EndNote = 0;
	uint32_t Flags = 0;
	uint32_t RootKey = 0;
	uint32_t Volume = 0;
	uint32_t Pan = 0;
	float Tune = 1.0f;
	uint8_t Interpolation = 0;
	uint8_t Attack = 0;
	uint8_t Decay = 0;
	uint8_t Sustain = 0;
	uint8_t Hold = 0;
	uint8_t Release = 0;
};

struct CbnkInst
{
	bool Exists = true;

	// The instrument's file-order entry in the bank's instrument-offset table: the
	// raw first word (0x5900 on an existing instrument) and the body offset relative
	// to InfoOffset + 24. Retained so Serialize rebuilds the table verbatim.
	uint32_t TableMagic = 0;
	uint32_t TableOffset = 0;

	// This instrument body's absolute offset within the .bcbnk (relative to Data),
	// the span-relative replacement for the old raw uint8_t* Offset.
	uint32_t BodyOffset = 0;

	// The instrument-type discriminator word: 0x6000 (a single implicit note over
	// the whole keyboard), 0x6001 (a layered key-split list), or 0x6002 (a drum
	// kit, one note per key). Retained because the three serialize with different
	// body headers and 0x6000 is not recoverable from a 1-note NoteCount alone.
	uint32_t Type = 0;

	uint32_t NoteCount = 0;
	std::vector<CbnkNote> Notes;

	// A drum kit's (0x6002) key range: the table's first and last key bytes. Note
	// j plays key KitFirstKey + j; a last key below the first names no key (the
	// engine's lookup finds nothing). Kept raw so the header round-trips.
	uint8_t KitFirstKey = 0;
	uint8_t KitLastKey = 0;

	bool IsDrumKit = false;
};

struct Cbnk
{
	ParseContext& Ctx;

	std::string FileName;
	std::streamoff Length;
	uint8_t* Data = nullptr;

	// The frame this object's constructor pushed (Push returns its id); the
	// destructor removes that frame by id, so a bank deleted out of order with
	// its neighbours still leaves their frames alone.
	uint32_t Frame = 0;

	// The archive's wave archives, which the CWAV table's wave-archive indices
	// resolve through. Null when no archive stands behind the bank (the
	// round-trip tool parses a lone bank): the indices are then neither checked
	// nor resolved. Export requires a table.
	const WarTable* Cwars;
	Options Opts;

	// CBNK/INFO framing words retained for Serialize's exact reconstruction. The
	// file length is Length (the file-length header word equals it, asserted at
	// parse); Version is the 0x20-header version word, previously read and
	// discarded. CwavOffset/InstOffset are the INFO sub-table pointers.
	uint32_t Version = 0;
	uint32_t InfoOffset = 0;
	uint32_t InfoLength = 0;
	uint32_t CwavOffset = 0;
	uint32_t InstOffset = 0;

	// The parsed model, promoted from Convert's function locals so it survives the
	// Parse -> Export/Serialize split (the offsets on CbnkInst/CbnkNote reference
	// into Data, so this owner must outlive any use of them).
	std::vector<CbnkCwav> Cwavs;
	std::vector<CbnkInst> Insts;

	// Bytes the parser never reads -- note-body tails and inter-body padding the
	// offset tables skip over -- captured verbatim (offset relative to Data) so
	// Serialize reproduces the exact file layout. Only runs that contain a non-zero
	// byte are stored (Serialize zero-fills the rest); empty for all but a handful
	// of banks (corpus-wide only ~1.5 KB across 5 banks carry any unread byte), see
	// the round-trip write-up. Positional reconstruction plus this overlay is what
	// makes the region lossless despite the out-of-order, gapped body layout.
	std::vector<std::pair<uint32_t, std::vector<uint8_t>>> GapSpans;

	// The parent hands over the span its just-written .bcbnk was serialised from
	// (a pointer + length into the parent's already-loaded buffer), so the child
	// no longer re-reads the file it was just written from. FileName stays the
	// full output path (its directory is where the .sf2 is written). Data is
	// borrowed, never owned: every construction site's parent (Csar's own buffer
	// for a direct bank, the stack-local Cgrp's buffer for a group-resident one)
	// provably outlives this Cbnk, so the destructor never frees it.
	Cbnk(const std::string& fileName, uint8_t* data, std::streamoff length, const WarTable* cwars, const Options& opts, ParseContext& ctx);
	~Cbnk();

	// Parse the CBNK/INFO headers and build the model (cwav table, instrument and
	// note bodies), then capture the unread-byte GapSpans. No SF2 output; every
	// parse-phase Assert/Error/Analyse/Warning fires here. Call once before Export
	// or Serialize.
	bool Parse();

	// How many samples the bank names that live in a wave archive (a sample with
	// an id from 0xF000 up is a sentinel the exporter never resolves). A bank that
	// names none needs no wave-archive table to be converted. Call after Parse().
	size_t NamedSampleCount() const;

	// Build and write the .sf2 from the parsed model, resolving live Cwav samples
	// from the shared Cwars. The per-sample <id>.wav stdout echo, the release-127
	// warning, and the missing-sample throw fire here. Call only after Parse().
	bool Export();

	// Re-serialize the parsed model back to the exact source .bcbnk bytes: the
	// inverse of Parse, reading ONLY model state (never Data) -- so it proves the
	// model is a lossless representation of the file. The body region is
	// reconstructed positionally (each instrument/note body written at its retained
	// offset into a Length-sized zero buffer) because the offset tables place bodies
	// out of order with gaps; the retained GapSpans overlay the few unread runs. The
	// stage-1 round-trip harness (caesar-roundtrip) compares the result against a
	// saved copy of the source span. Call only after Parse().
	std::vector<uint8_t> Serialize();

private:
	// Parse one key region: its velocity table and every velocity region the
	// table names. The primary region (the first) feeds the note's flat fields,
	// the .log and the sample warnings.
	bool ParseNote(CbnkNote& note);
	bool ParseVelRegion(CbnkNote& note, CbnkVelRegion& region, bool primary);
};
