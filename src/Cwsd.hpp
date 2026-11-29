#pragma once

#include "Cwar.hpp"

#include <cstdint>
#include <cstring>
#include <filesystem>
#include <ios>
#include <map>
#include <memory>
#include <set>
#include <string>
#include <utility>
#include <vector>

struct ParseContext;

// The notice categories a wave sound file's failure is counted under (the default
// per-input summary; -w adds the per-item line). None of them fails the archive.
namespace CwsdNotice
{
	inline constexpr const char* NotAWaveSoundFile = "wave sound records that name a file that is not a wave sound file (skipped)";
	inline constexpr const char* PastEnd = "wave sound files that run past the end of their archive or group (not converted)";
	inline constexpr const char* Unreadable = "wave sound files that could not be read (their wave sounds are not converted)";
}

// The format's section reference: a u16 type id, a u16 pad, and a u32 offset
// (relative to the structure the reference sits in, see each use). A section that
// is not present has offset 0xFFFFFFFF. All three words are kept as stored, so a
// reference writes back exactly whatever it read.
struct CwsdRef
{
	uint16_t Type = 0;
	uint16_t Pad = 0;
	uint32_t Offset = 0xFFFFFFFFu;

	bool Present() const { return Offset != 0xFFFFFFFFu; }
};

// One entry of the wave-id table: the item id of a wave archive (type 5 in the high
// byte, a position in the archive's wave-archive record table in the low 24 bits --
// the id a bank's CWAV table names its archive by) and the wave's index inside it.
struct CwsdWaveId
{
	uint32_t ItemId = 0;
	uint32_t WaveIndex = 0;
};

// An ADSHR curve reached through a reference: the optional-field word that points at
// the reference (relative to the structure holding the field), the reference itself
// (its offset is relative to its own position), and the five bytes it leads to
// (attack, decay, sustain, hold, release). Every position is kept absolute against
// the file so the curve is written back where it was read.
struct CwsdAdshr
{
	uint32_t Field = 0;       // the flag-gated word, as stored
	uint32_t RefAt = 0;       // absolute offset of the reference
	CwsdRef Ref;
	uint32_t DataAt = 0;      // absolute offset of the five bytes
	uint8_t Attack = 0;
	uint8_t Decay = 0;
	uint8_t Sustain = 0;
	uint8_t Hold = 0;
	uint8_t Release = 0;
};

// The wave sound's own parameters (WaveSoundInfo, 0x4901). Each optional field is
// present when its flag bit is set, in bit order, one u32 apiece.
struct CwsdInfo
{
	uint32_t At = 0;          // absolute offset of the structure
	uint32_t Flags = 0;

	// The defaults stand where a flag is clear: a centred pan, a pitch ratio of 1, no
	// filter (low-pass frequency 0x40), and a full main send.
	uint32_t PanWord = 0x40;           // 0x1: 0x0000XXYY, XX surround pan, YY pan (0x40 centre)
	uint32_t PitchBits = 0x3F800000u;  // 0x2: f32 pitch ratio, as raw bits
	uint32_t BiquadWord = 0x40;        // 0x4: 0x00XXYYZZ, XX biquad value, YY biquad type, ZZ low-pass frequency
	uint32_t SendField = 0;            // 0x100: offset (from At) of four send bytes
	uint32_t SendAt = 0;               // absolute offset of the four send bytes
	uint8_t Sends[4] = { 127, 0, 0, 0 };   // main send, then three effect sends
	CwsdAdshr Adshr;                   // 0x200

	float Pitch() const { float f; std::memcpy(&f, &PitchBits, sizeof(f)); return f; }
	uint8_t Pan() const { return static_cast<uint8_t>(PanWord & 0xFF); }
	uint8_t SurroundPan() const { return static_cast<uint8_t>((PanWord >> 8) & 0xFF); }
};

// One note event (0x4904): when a note starts and for how long, and which note
// info it plays. Position and length are f32 (raw bits kept).
struct CwsdEvent
{
	CwsdRef Ref;              // the event table's reference to it
	uint32_t At = 0;          // absolute offset of the 12 bytes
	uint32_t PositionBits = 0;
	uint32_t LengthBits = 0;
	uint32_t NoteIndex = 0;

	float Position() const { float f; std::memcpy(&f, &PositionBits, sizeof(f)); return f; }
	float Length() const { float f; std::memcpy(&f, &LengthBits, sizeof(f)); return f; }
};

// A track (0x4903): one reference to the table of its note events.
struct CwsdTrack
{
	CwsdRef Ref;              // the track table's reference to it
	uint32_t At = 0;          // absolute offset of the track info
	CwsdRef EventsRef;        // the track info's own reference to the event table
	uint32_t EventsAt = 0;    // absolute offset of the event table (its count word)
	std::vector<CwsdEvent> Events;
};

// A note info (0x4902): the wave one note plays, and what it does to it.
struct CwsdNote
{
	CwsdRef Ref;              // the note table's reference to it
	uint32_t At = 0;          // absolute offset of the structure
	int32_t WaveIndex = 0;    // index into the wave-id table
	uint32_t Flags = 0;

	uint32_t OriginalKey = 60;  // 0x1 (default 60)
	uint32_t Volume = 127;      // 0x2 (default 127)
	uint32_t PanWord = 0;       // 0x4: 0x0000XXYY, XX surround pan, YY pan
	uint32_t PitchBits = 0x3F800000u;   // 0x8: f32 pitch ratio (default 1.0), raw bits
	CwsdAdshr Adshr;            // 0x200

	float Pitch() const { float f; std::memcpy(&f, &PitchBits, sizeof(f)); return f; }
};

// One wave sound (0x4900): its parameters, its tracks of note events, and the table
// of note infos those events play.
struct CwsdSound
{
	CwsdRef Ref;              // the item table's reference to it
	uint32_t At = 0;          // absolute offset of the item

	CwsdRef InfoRef;          // 0x4901
	CwsdRef TracksRef;        // 0x0101
	CwsdRef NotesRef;         // 0x0101

	CwsdInfo Info;
	bool HasInfo = false;

	uint32_t TracksAt = 0;    // absolute offset of the track table (its count word)
	bool HasTracks = false;
	std::vector<CwsdTrack> Tracks;

	uint32_t NotesAt = 0;     // absolute offset of the note table (its count word)
	bool HasNotes = false;
	std::vector<CwsdNote> Notes;
};

struct Cwsd
{
	ParseContext& Ctx;

	std::string FileName;
	std::streamoff Length;
	uint8_t* Data = nullptr;

	// The frame the constructor pushed; the destructor removes it by id.
	uint32_t Frame = 0;

	// The wave archives the wave-id table's item ids resolve through (the owning
	// archive's table, null for a lone file). Export reads it; Parse and Serialize
	// never do. Not owned: the archive outlives every Cwsd.
	const WarTable* Cwars = nullptr;

	// --- Retained parse model ---

	// The header: its declared size, the version word, and the block table as the
	// file lists it (id, offset, length; the 0x6800 INFO block is the only one the
	// format has).
	uint16_t HeaderSize = 0;
	uint32_t Version = 0;
	struct Block
	{
		uint16_t Id = 0;
		uint16_t Pad = 0;
		uint32_t Offset = 0;
		uint32_t Length = 0;
	};
	std::vector<Block> Blocks;

	uint32_t InfoOffset = 0;
	uint32_t InfoLength = 0;

	// The INFO block's two references (wave-id table 0x0100, wave sound table 0x0101;
	// offsets relative to the first byte after the INFO header).
	CwsdRef WaveIdsRef;
	CwsdRef SoundsRef;
	uint32_t WaveIdsAt = 0;   // absolute offset of the wave-id table (its count word)
	uint32_t SoundsAt = 0;    // absolute offset of the wave sound table (its count word)

	std::vector<CwsdWaveId> WaveIds;
	std::vector<CwsdSound> Sounds;

	// Bytes no field above accounts for (alignment padding between structures, a
	// field the parser does not model), captured verbatim so Serialize reproduces
	// the file. Only runs holding a non-zero byte are stored; Serialize zero-fills
	// the rest.
	std::vector<std::pair<uint32_t, std::vector<uint8_t>>> GapSpans;

	// Why Parse returned false, and the offset it stopped at. Parse reports a refusal
	// here and prints nothing, so its owner can make an unreadable file a notice.
	std::string Refusal;
	uint32_t RefusalAt = 0;

	// Whether Export has run (a second call renders only the Unresolved), and the file
	// names it has written so far (one folder never gets a name twice, in any pass).
	bool Exported = false;
	std::set<std::string> Claimed;

	// The names each wave sound is written under, by item index, set by the owner
	// before Export from the archive's wave-sound records (a wave sound no record
	// names is written under its index; one several records name is written under
	// each name).
	std::vector<std::vector<std::string>> ItemNames;

	// The owner hands over the span its just-written .bcwsd was serialised from (a
	// pointer + length into the owner's already-loaded buffer). FileName stays the
	// full output path: its directory is where the .wav files are written. Data is
	// borrowed, never owned.
	Cwsd(const std::string& fileName, uint8_t* data, std::streamoff length, const WarTable* cwars, ParseContext& ctx);
	~Cwsd();

	// Parse the header and the INFO tables into the model and capture the GapSpans.
	// No file output. A file this format does not allow (a wrong magic or reference
	// type, a flag the parser has no field for) returns false with Refusal set; a read
	// that runs outside the file throws, as every reader does.
	bool Parse();

	// Write each wave sound as a .wav beside FileName, rendered from the waves its
	// note events play, resolved live through Cwars. Call only after a successful
	// Parse().
	//
	// With `finalPass` false, a wave sound whose wave Cwars cannot resolve yet (its wave
	// archive is not stored, or only a later group will store it) is not reported:
	// its index is kept in Unresolved, and a second call with `finalPass` true renders
	// just those against the table as it stands then and reports any still missing.
	// With `finalPass` true on the first call, every wave sound is rendered and reported.
	bool Export(bool finalPass = true);

	// The wave sounds a non-final Export left for the final one.
	std::vector<size_t> Unresolved;

	// Re-serialize the parsed model back to the exact source .bcwsd bytes: the
	// inverse of Parse, reading only model state, never Data. Every structure is
	// written at its retained offset (the tables place them anywhere in the block),
	// and the GapSpans overlay the bytes no field covers. Call only after a
	// successful Parse().
	std::vector<uint8_t> Serialize() const;
};

// The wave sound files of one archive, converted as the walk finds them.
//
// A wave sound names its waves through the archive's wave archive table, and a
// wave archive's file id can be stored by several groups with different bytes (each
// group is loaded with its own copy). A file therefore resolves against the wave
// archives of the place it was found. A file inside a group is converted at the end
// of that group's own walk, when the group's table is complete (its own wave
// archives, over those stored before it); a wave sound of it whose wave that table
// does not hold (a wave archive only a later group stores) waits for the last pass
// and resolves against the finished table. A file the archive itself embeds is
// converted in the last pass too, once every group has stored its wave archives, so
// a wave archive in a later group resolves. One file id can also hold several
// different files (each group lists its own copy, and the copies differ where they
// name another wave archive); each is written to its own folder.
struct CwsdSet
{
	// The archive's wave archive table. Set by the owning Csar before any file is
	// converted; not owned.
	const WarTable* Cwars = nullptr;

	// What the sound records name: file id -> wave sound index -> the names to write
	// that wave sound under (set by the Csar from its records, before the walk).
	std::map<int, std::map<uint32_t, std::vector<std::string>>> Names;

	// The file ids found so far, whether or not converting them worked (a record
	// whose file was never found is reported at the end of the walk).
	std::set<int> Seen;

	// Convert the wave sound file `data` (a window into the archive's buffer) found
	// under `fileId`, writing it under `baseDir` into WSD_<id>, or WSD_<id>_2,
	// WSD_<id>_3 ... for each further file of that id: the raw .bcwsd, then a .wav per
	// wave sound. `context` says where it was found (the owning group's buffer, or
	// null for the archive's own FILE section), and decides which files are one: the
	// same physical file reached twice (the archive lists a file its group lists too)
	// and byte-identical files of one place are converted once. Byte-identical files
	// of different places are each converted, because they resolve against different
	// tables and can come out differently (the same bytes in two groups, or an
	// archive's own copy beside a group's, each get a folder).
	//
	// A group's file (context set) is converted against the table as it stands now;
	// its wave sounds that table cannot resolve are kept for Finish. An archive's own
	// file (context null) is converted against the final table at once.
	//
	// One file's failure is a notice, not the archive's: bytes that are not a wave
	// sound file are skipped, one that cannot be read keeps its raw .bcwsd dump and
	// its wave sounds are not converted, and the archive's other output goes on. Only
	// a failed write ends the run.
	void Convert(ParseContext& ctx, int fileId, uint8_t* data, uint32_t length, const void* context, const std::filesystem::path& baseDir);

	// The last pass, once every group has stored its wave archives: the wave sounds
	// of a group's files that its own table could not resolve are resolved against
	// the finished table (and reported if even that has no wave for them).
	void Finish();

private:
	struct Done
	{
		const uint8_t* Data;
		uint32_t Length;
		const void* Context;
	};

	std::map<int, std::vector<Done>> Converted;

	// The group files converted with wave sounds still waiting for Finish. They stay
	// alive (their frames stay on the context) until it has run.
	std::vector<std::unique_ptr<Cwsd>> Waiting;
};
