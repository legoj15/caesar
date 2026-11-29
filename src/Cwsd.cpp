#include "Cwsd.hpp"
#include "Common.hpp"
#include "Cwav.hpp"
#include "EngineLaws.hpp"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using namespace std;

namespace
{
	// The structures every item can hold are bounded together: a damaged table can
	// name millions of records that all lie inside a small file (each count only
	// has to fit the file on its own), and a parse that walked them all would be a
	// denial of service for nothing. No real file comes anywhere near this.
	constexpr size_t MaxStructures = 1u << 22;

	[[noreturn]] void damaged()
	{
		throw runtime_error("archive damaged: a file offset points outside the loaded data");
	}
}

Cwsd::Cwsd(const string& fileName, uint8_t* data, streamoff length, const WarTable* cwars, ParseContext& ctx) : Ctx(ctx), FileName(fileName), Cwars(cwars)
{
	Length = length;

	// The owner already holds these bytes -- the span its just-written .bcwsd was
	// serialised from -- so borrow them directly. A zero-length span is rejected the
	// way every other child rejects it, before the Push echo.
	Ctx.RequireOpen(true, Length, FileName);

	Data = data;

	Frame = Ctx.Push(filesystem::path(FileName).filename().string(), Data, Length);
}

void CwsdSet::Convert(ParseContext& ctx, int fileId, uint8_t* data, uint32_t length, const void* context, const filesystem::path& baseDir)
{
	Seen.insert(fileId);

	// Only bytes that say they are a wave sound file are dumped or converted.
	if (length < 0x20 || memcmp(data, "CWSD", 4) != 0)
	{
		ctx.Warning(data, "a wave sound record names a file that is not a wave sound file", CwsdNotice::NotAWaveSoundFile);

		return;
	}

	vector<Done>& done = Converted[fileId];

	for (const Done& known : done)
	{
		// The same physical file reached again (the archive lists a file its group
		// lists too) is the one file, and so are two byte-identical files of one place.
		// Byte-identical files of different places are not: they resolve against
		// different tables and can differ, so each is converted (the same bytes in
		// another group, or an archive's own copy beside a group's).
		if (known.Length == length && (known.Data == data || (known.Context == context && memcmp(known.Data, data, length) == 0)))
		{
			return;
		}
	}

	string name = TypedName(to_string(fileId), "WSD");

	if (!done.empty())
	{
		name += "_" + to_string(done.size() + 1);
	}

	done.push_back(Done{ data, length, context });

	filesystem::path wsdDir = baseDir / name;
	create_directories(wsdDir);

	// The raw file is kept whatever becomes of its wave sounds: its bytes are inside
	// the archive, which is all the dump needs.
	string wsdFile = (wsdDir / (name + ".bcwsd")).string();
	ofstream ofs(wsdFile, ofstream::binary);
	ofs.write(reinterpret_cast<const char*>(data), length);
	ofs.close();

	// A failed write is the one failure that ends the run: it is not about this file's
	// bytes, and every later write would go the same way.
	if (!ofs)
	{
		throw runtime_error("could not write file (write failed or incomplete): " + wsdFile);
	}

	// The .bcwsd was just written from a window into the archive's own buffer; this
	// Cwsd is converted and, unless wave sounds wait for Finish, destroyed here while
	// that buffer is alive, so borrowing is safe (a waiting one is destroyed by Finish,
	// within the archive's own lifetime too).
	unique_ptr<Cwsd> owned = make_unique<Cwsd>(wsdFile, data, length, Cwars, ctx);
	Cwsd& sounds = *owned;

	bool parsed = false;
	string reason;
	uint32_t at = 0;

	try
	{
		parsed = sounds.Parse();

		if (!parsed)
		{
			reason = sounds.Refusal;
			at = sounds.RefusalAt;
		}
	}
	catch (const runtime_error& e)
	{
		// A read that ran outside the file (the reader's own bounds check).
		reason = e.what();
	}

	if (!parsed)
	{
		// Named as the file's own reader, so the line's position is an offset into it.
		ParseContext::ReaderScope reading(ctx, sounds.Frame);

		ctx.Warning(at, "wave sound file " + name + " could not be read (" + reason + ")", CwsdNotice::Unreadable);

		return;
	}

	// The records name a wave sound by file id, so every different file of an id is
	// written under the same names, each in its own directory.
	sounds.ItemNames.assign(sounds.Sounds.size(), {});

	auto named = Names.find(fileId);

	if (named != Names.end())
	{
		for (const auto& item : named->second)
		{
			if (item.first < sounds.ItemNames.size())
			{
				sounds.ItemNames[item.first] = item.second;
			}
		}
	}

	// An archive's own file sees the finished table. A group's sees the group's, and
	// what that cannot resolve waits for Finish.
	bool finalPass = context == nullptr;

	sounds.Export(finalPass);

	if (!finalPass && !sounds.Unresolved.empty())
	{
		Waiting.push_back(std::move(owned));
	}
}

void CwsdSet::Finish()
{
	for (unique_ptr<Cwsd>& waiting : Waiting)
	{
		waiting->Export(true);
	}

	Waiting.clear();
}

Cwsd::~Cwsd()
{
	Ctx.Pop(Frame);

	// Data is borrowed from the owner's buffer; do not delete it here.
}

bool Cwsd::Parse()
{
	ParseContext::ReaderScope reading(Ctx, Frame);

	Refusal.clear();
	RefusalAt = 0;

	const uint64_t length = static_cast<uint64_t>(Length);

	// Every byte a field reads is marked, so the bytes no field accounts for can be
	// retained at the end.
	vector<uint8_t> covered(static_cast<size_t>(length), 0);

	// Bounds-checked reads at an absolute offset. The offsets come straight from
	// the file, so every one is held to the buffer before a pointer is formed
	// from it (a sum is made in 64 bits and never wraps).
	auto at = [&](uint64_t off, size_t bytes) -> uint8_t*
	{
		if ((off > length) || (bytes > length - off))
		{
			damaged();
		}

		return Data + off;
	};

	auto mark = [&](uint64_t off, size_t bytes)
	{
		for (uint64_t i = off; i < off + bytes; ++i)
		{
			covered[static_cast<size_t>(i)] = 1;
		}
	};

	auto rd = [&](uint64_t off, size_t bytes, bool littleEndian = true) -> uint32_t
	{
		uint8_t* pos = at(off, bytes);
		uint32_t v = static_cast<uint32_t>(Ctx.ReadFixLen(pos, bytes, littleEndian));
		mark(off, bytes);

		return v;
	};

	// A refusal is recorded, not printed: the owner turns it into a notice, so one
	// unreadable wave sound file does not become an error for the whole archive.
	auto refuse = [&](uint64_t off, const string& reason) -> bool
	{
		Refusal = reason;
		RefusalAt = static_cast<uint32_t>(off);

		return false;
	};

	auto expect = [&](uint64_t off, uint64_t expected, uint64_t found, const char* what) -> bool
	{
		if (found == expected)
		{
			return true;
		}

		ostringstream reason;
		reason << "expected " << what << " 0x" << hex << uppercase << expected << ", found 0x" << found;

		return refuse(off, reason.str());
	};

	auto rdRef = [&](uint64_t off, uint16_t expectedType, CwsdRef& ref) -> bool
	{
		ref.Type = static_cast<uint16_t>(rd(off, 2));
		ref.Pad = static_cast<uint16_t>(rd(off + 2, 2));
		ref.Offset = rd(off + 4, 4);

		return expect(off, expectedType, ref.Type, "a reference of type");
	};

	// The structure a reference names, relative to `from`; false when the section is
	// absent (offset -1).
	auto target = [&](uint64_t from, const CwsdRef& ref) -> uint64_t
	{
		uint64_t abs = from + ref.Offset;

		if (abs > length)
		{
			damaged();
		}

		return abs;
	};

	size_t structures = 0;

	auto budget = [&](uint64_t count) -> bool
	{
		structures += static_cast<size_t>(min<uint64_t>(count, MaxStructures + 1));

		if (structures > MaxStructures)
		{
			return refuse(0, "more structures than a wave sound file can hold");
		}

		return true;
	};

	// --- Header ---
	if (!expect(0, 0x43575344, rd(0, 4, false), "the magic")) { return false; }
	if (!expect(4, 0xFEFF, rd(4, 2), "the byte-order mark")) { return false; }

	HeaderSize = static_cast<uint16_t>(rd(6, 2));
	Version = rd(8, 4);

	if (!expect(0xC, length, rd(0xC, 4), "the file length")) { return false; }

	uint32_t blockCount = rd(0x10, 2);

	Blocks.clear();

	for (uint32_t i = 0; i < blockCount; ++i)
	{
		uint64_t entry = 0x14 + static_cast<uint64_t>(i) * 12;

		Block block;
		block.Id = static_cast<uint16_t>(rd(entry, 2));
		block.Pad = static_cast<uint16_t>(rd(entry + 2, 2));
		block.Offset = rd(entry + 4, 4);
		block.Length = rd(entry + 8, 4);

		Blocks.push_back(block);
	}

	// Blocks are looked up by id, and the INFO block is the only one the format has.
	bool haveInfo = false;

	for (const Block& block : Blocks)
	{
		if (block.Id != 0x6800)
		{
			return refuse(0x14, "a block that is not the INFO block (id 0x6800)");
		}

		if (haveInfo)
		{
			return refuse(0x14, "a second INFO block");
		}

		haveInfo = true;
		InfoOffset = block.Offset;
		InfoLength = block.Length;
	}

	if (!haveInfo)
	{
		return refuse(0x10, "no INFO block");
	}

	// --- INFO ---
	if (!expect(InfoOffset, 0x494E464F, rd(InfoOffset, 4, false), "the INFO magic")) { return false; }
	if (!expect(static_cast<uint64_t>(InfoOffset) + 4, InfoLength, rd(InfoOffset + 4, 4), "the INFO length")) { return false; }

	const uint64_t body = static_cast<uint64_t>(InfoOffset) + 8;

	if (!rdRef(body, 0x0100, WaveIdsRef)) { return false; }
	if (!rdRef(body + 8, 0x0101, SoundsRef)) { return false; }

	// The wave-id table.
	WaveIds.clear();

	if (WaveIdsRef.Present())
	{
		WaveIdsAt = static_cast<uint32_t>(target(body, WaveIdsRef));

		uint32_t count = rd(WaveIdsAt, 4);

		if (static_cast<uint64_t>(count) * 8 > length) { damaged(); }
		if (!budget(count)) { return false; }

		for (uint32_t i = 0; i < count; ++i)
		{
			CwsdWaveId id;
			id.ItemId = rd(static_cast<uint64_t>(WaveIdsAt) + 4 + static_cast<uint64_t>(i) * 8, 4);
			id.WaveIndex = rd(static_cast<uint64_t>(WaveIdsAt) + 8 + static_cast<uint64_t>(i) * 8, 4);

			WaveIds.push_back(id);
		}
	}

	// The wave sound table, and each item it names.
	Sounds.clear();

	if (SoundsRef.Present())
	{
		SoundsAt = static_cast<uint32_t>(target(body, SoundsRef));

		uint32_t count = rd(SoundsAt, 4);

		if (static_cast<uint64_t>(count) * 8 > length) { damaged(); }
		if (!budget(count)) { return false; }

		for (uint32_t i = 0; i < count; ++i)
		{
			CwsdSound sound;

			if (!rdRef(static_cast<uint64_t>(SoundsAt) + 4 + static_cast<uint64_t>(i) * 8, 0x4900, sound.Ref)) { return false; }

			sound.At = static_cast<uint32_t>(target(SoundsAt, sound.Ref));

			Sounds.push_back(sound);
		}
	}

	// The wave-sound flags and note flags the parser knows the fields of. A flag set
	// beyond them would put an unknown number of words in the way of the ones that
	// follow, so it is refused rather than guessed at.
	constexpr uint32_t knownInfoFlags = 0x1 | 0x2 | 0x4 | 0x100 | 0x200;
	constexpr uint32_t knownNoteFlags = 0x1 | 0x2 | 0x4 | 0x8 | 0x200;

	// An ADSHR curve: a flag-gated word, relative to the structure holding it, names
	// a reference (offset relative to its own position) to the five bytes.
	auto rdAdshr = [&](uint64_t holder, CwsdAdshr& adshr, uint64_t fieldAt) -> bool
	{
		adshr.Field = rd(fieldAt, 4);
		adshr.RefAt = static_cast<uint32_t>(holder + adshr.Field);

		if (holder + adshr.Field > length) { damaged(); }

		// The reference carries no type the curve is told apart by (type 0).
		if (!rdRef(adshr.RefAt, 0x0000, adshr.Ref)) { return false; }

		adshr.DataAt = static_cast<uint32_t>(target(adshr.RefAt, adshr.Ref));
		adshr.Attack = static_cast<uint8_t>(rd(adshr.DataAt + 0, 1));
		adshr.Decay = static_cast<uint8_t>(rd(adshr.DataAt + 1, 1));
		adshr.Sustain = static_cast<uint8_t>(rd(adshr.DataAt + 2, 1));
		adshr.Hold = static_cast<uint8_t>(rd(adshr.DataAt + 3, 1));
		adshr.Release = static_cast<uint8_t>(rd(adshr.DataAt + 4, 1));

		return true;
	};

	for (CwsdSound& sound : Sounds)
	{
		if (!rdRef(sound.At + 0x00, 0x4901, sound.InfoRef)) { return false; }
		if (!rdRef(sound.At + 0x08, 0x0101, sound.TracksRef)) { return false; }
		if (!rdRef(sound.At + 0x10, 0x0101, sound.NotesRef)) { return false; }

		// WaveSoundInfo.
		if (sound.InfoRef.Present())
		{
			CwsdInfo& info = sound.Info;
			sound.HasInfo = true;
			info.At = static_cast<uint32_t>(target(sound.At, sound.InfoRef));
			info.Flags = rd(info.At, 4);

			if (info.Flags & ~knownInfoFlags)
			{
				ostringstream reason;
				reason << "a wave sound info with a flag the parser has no field for (flags 0x" << hex << uppercase << info.Flags << ")";

				return refuse(info.At, reason.str());
			}

			uint64_t p = static_cast<uint64_t>(info.At) + 4;

			if (info.Flags & 0x1) { info.PanWord = rd(p, 4); p += 4; }
			if (info.Flags & 0x2) { info.PitchBits = rd(p, 4); p += 4; }
			if (info.Flags & 0x4) { info.BiquadWord = rd(p, 4); p += 4; }

			if (info.Flags & 0x100)
			{
				info.SendField = rd(p, 4);
				p += 4;

				info.SendAt = static_cast<uint32_t>(static_cast<uint64_t>(info.At) + info.SendField);

				if (static_cast<uint64_t>(info.At) + info.SendField > length) { damaged(); }

				for (size_t k = 0; k < 4; ++k)
				{
					info.Sends[k] = static_cast<uint8_t>(rd(static_cast<uint64_t>(info.SendAt) + k, 1));
				}
			}

			if (info.Flags & 0x200)
			{
				if (!rdAdshr(info.At, info.Adshr, p)) { return false; }

				p += 4;
			}
		}

		// The tracks: a table of track infos, each one a reference to its event table.
		if (sound.TracksRef.Present())
		{
			sound.HasTracks = true;
			sound.TracksAt = static_cast<uint32_t>(target(sound.At, sound.TracksRef));

			uint32_t trackCount = rd(sound.TracksAt, 4);

			if (static_cast<uint64_t>(trackCount) * 8 > length) { damaged(); }
			if (!budget(trackCount)) { return false; }

			for (uint32_t t = 0; t < trackCount; ++t)
			{
				CwsdTrack track;

				if (!rdRef(static_cast<uint64_t>(sound.TracksAt) + 4 + static_cast<uint64_t>(t) * 8, 0x4903, track.Ref)) { return false; }

				track.At = static_cast<uint32_t>(target(sound.TracksAt, track.Ref));

				if (!rdRef(track.At, 0x0000, track.EventsRef)) { return false; }

				if (track.EventsRef.Present())
				{
					track.EventsAt = static_cast<uint32_t>(target(track.At, track.EventsRef));

					uint32_t eventCount = rd(track.EventsAt, 4);

					if (static_cast<uint64_t>(eventCount) * 8 > length) { damaged(); }
					if (!budget(eventCount)) { return false; }

					for (uint32_t e = 0; e < eventCount; ++e)
					{
						CwsdEvent event;

						if (!rdRef(static_cast<uint64_t>(track.EventsAt) + 4 + static_cast<uint64_t>(e) * 8, 0x4904, event.Ref)) { return false; }

						event.At = static_cast<uint32_t>(target(track.EventsAt, event.Ref));
						event.PositionBits = rd(event.At + 0, 4);
						event.LengthBits = rd(event.At + 4, 4);
						event.NoteIndex = rd(event.At + 8, 4);

						track.Events.push_back(event);
					}
				}

				sound.Tracks.push_back(std::move(track));
			}
		}

		// The note infos the events play.
		if (sound.NotesRef.Present())
		{
			sound.HasNotes = true;
			sound.NotesAt = static_cast<uint32_t>(target(sound.At, sound.NotesRef));

			uint32_t noteCount = rd(sound.NotesAt, 4);

			if (static_cast<uint64_t>(noteCount) * 8 > length) { damaged(); }
			if (!budget(noteCount)) { return false; }

			for (uint32_t n = 0; n < noteCount; ++n)
			{
				CwsdNote note;

				if (!rdRef(static_cast<uint64_t>(sound.NotesAt) + 4 + static_cast<uint64_t>(n) * 8, 0x4902, note.Ref)) { return false; }

				note.At = static_cast<uint32_t>(target(sound.NotesAt, note.Ref));
				note.WaveIndex = static_cast<int32_t>(rd(note.At, 4));
				note.Flags = rd(note.At + 4, 4);

				if (note.Flags & ~knownNoteFlags)
				{
					ostringstream reason;
					reason << "a note info with a flag the parser has no field for (flags 0x" << hex << uppercase << note.Flags << ")";

					return refuse(note.At, reason.str());
				}

				uint64_t p = static_cast<uint64_t>(note.At) + 8;

				if (note.Flags & 0x1) { note.OriginalKey = rd(p, 4); p += 4; }
				if (note.Flags & 0x2) { note.Volume = rd(p, 4); p += 4; }
				if (note.Flags & 0x4) { note.PanWord = rd(p, 4); p += 4; }
				if (note.Flags & 0x8) { note.PitchBits = rd(p, 4); p += 4; }

				if (note.Flags & 0x200)
				{
					if (!rdAdshr(note.At, note.Adshr, p)) { return false; }

					p += 4;
				}

				sound.Notes.push_back(note);
			}
		}
	}

	// Capture the bytes no field covered: alignment padding between the structures,
	// and anything the format carries that is not modelled. Only runs with a
	// non-zero byte are kept; Serialize zero-fills the rest.
	GapSpans.clear();

	for (size_t i = 0; i < covered.size(); )
	{
		if (covered[i] != 0)
		{
			++i;

			continue;
		}

		size_t j = i;
		bool nonZero = false;

		while (j < covered.size() && covered[j] == 0)
		{
			if (Data[j] != 0)
			{
				nonZero = true;
			}

			++j;
		}

		if (nonZero)
		{
			GapSpans.emplace_back(static_cast<uint32_t>(i), vector<uint8_t>(Data + i, Data + j));
		}

		i = j;
	}

	return true;
}

vector<uint8_t> Cwsd::Serialize() const
{
	vector<uint8_t> out(static_cast<size_t>(Length), 0);

	// Write the low `bytes` bytes of `value` at absolute offset `off` (little-endian
	// by default, big-endian for the ASCII magics). Held to the file's own length:
	// every offset came off the parsed file, so a write outside it means the model
	// was not a wave sound file Parse accepted.
	auto put = [&](uint64_t off, uint32_t value, size_t bytes, bool littleEndian = true)
	{
		if (off + bytes > out.size())
		{
			throw out_of_range("Cwsd::Serialize: a field lies outside the file");
		}

		for (size_t i = 0; i < bytes; ++i)
		{
			out[static_cast<size_t>(off) + i] = static_cast<uint8_t>(value >> ((littleEndian ? i : bytes - i - 1) * 8));
		}
	};

	auto putRef = [&](uint64_t off, const CwsdRef& ref)
	{
		put(off, ref.Type, 2);
		put(off + 2, ref.Pad, 2);
		put(off + 4, ref.Offset, 4);
	};

	auto putAdshr = [&](uint64_t fieldAt, const CwsdAdshr& adshr)
	{
		put(fieldAt, adshr.Field, 4);
		putRef(adshr.RefAt, adshr.Ref);
		put(adshr.DataAt + 0, adshr.Attack, 1);
		put(adshr.DataAt + 1, adshr.Decay, 1);
		put(adshr.DataAt + 2, adshr.Sustain, 1);
		put(adshr.DataAt + 3, adshr.Hold, 1);
		put(adshr.DataAt + 4, adshr.Release, 1);
	};

	// Header and block table.
	put(0x00, 0x43575344, 4, false);   // 'CWSD'
	put(0x04, 0xFEFF, 2);
	put(0x06, HeaderSize, 2);
	put(0x08, Version, 4);
	put(0x0C, static_cast<uint32_t>(Length), 4);
	put(0x10, static_cast<uint32_t>(Blocks.size()), 2);

	for (size_t i = 0; i < Blocks.size(); ++i)
	{
		uint64_t entry = 0x14 + static_cast<uint64_t>(i) * 12;

		put(entry, Blocks[i].Id, 2);
		put(entry + 2, Blocks[i].Pad, 2);
		put(entry + 4, Blocks[i].Offset, 4);
		put(entry + 8, Blocks[i].Length, 4);
	}

	// INFO: its header and the two table references.
	put(InfoOffset, 0x494E464F, 4, false);   // 'INFO'
	put(static_cast<uint64_t>(InfoOffset) + 4, InfoLength, 4);
	putRef(static_cast<uint64_t>(InfoOffset) + 8, WaveIdsRef);
	putRef(static_cast<uint64_t>(InfoOffset) + 16, SoundsRef);

	// The wave-id table.
	if (WaveIdsRef.Present())
	{
		put(WaveIdsAt, static_cast<uint32_t>(WaveIds.size()), 4);

		for (size_t i = 0; i < WaveIds.size(); ++i)
		{
			put(static_cast<uint64_t>(WaveIdsAt) + 4 + i * 8, WaveIds[i].ItemId, 4);
			put(static_cast<uint64_t>(WaveIdsAt) + 8 + i * 8, WaveIds[i].WaveIndex, 4);
		}
	}

	// The wave sound table and every item's structures, each at its retained offset.
	if (SoundsRef.Present())
	{
		put(SoundsAt, static_cast<uint32_t>(Sounds.size()), 4);

		for (size_t i = 0; i < Sounds.size(); ++i)
		{
			const CwsdSound& sound = Sounds[i];

			putRef(static_cast<uint64_t>(SoundsAt) + 4 + i * 8, sound.Ref);

			putRef(sound.At + 0x00, sound.InfoRef);
			putRef(sound.At + 0x08, sound.TracksRef);
			putRef(sound.At + 0x10, sound.NotesRef);

			if (sound.HasInfo)
			{
				const CwsdInfo& info = sound.Info;

				put(info.At, info.Flags, 4);

				uint64_t p = static_cast<uint64_t>(info.At) + 4;

				if (info.Flags & 0x1) { put(p, info.PanWord, 4); p += 4; }
				if (info.Flags & 0x2) { put(p, info.PitchBits, 4); p += 4; }
				if (info.Flags & 0x4) { put(p, info.BiquadWord, 4); p += 4; }

				if (info.Flags & 0x100)
				{
					put(p, info.SendField, 4);
					p += 4;

					for (size_t k = 0; k < 4; ++k)
					{
						put(static_cast<uint64_t>(info.SendAt) + k, info.Sends[k], 1);
					}
				}

				if (info.Flags & 0x200)
				{
					putAdshr(p, info.Adshr);
				}
			}

			if (sound.HasTracks)
			{
				put(sound.TracksAt, static_cast<uint32_t>(sound.Tracks.size()), 4);

				for (size_t t = 0; t < sound.Tracks.size(); ++t)
				{
					const CwsdTrack& track = sound.Tracks[t];

					putRef(static_cast<uint64_t>(sound.TracksAt) + 4 + t * 8, track.Ref);
					putRef(track.At, track.EventsRef);

					if (track.EventsRef.Present())
					{
						put(track.EventsAt, static_cast<uint32_t>(track.Events.size()), 4);

						for (size_t e = 0; e < track.Events.size(); ++e)
						{
							const CwsdEvent& event = track.Events[e];

							putRef(static_cast<uint64_t>(track.EventsAt) + 4 + e * 8, event.Ref);
							put(event.At + 0, event.PositionBits, 4);
							put(event.At + 4, event.LengthBits, 4);
							put(event.At + 8, event.NoteIndex, 4);
						}
					}
				}
			}

			if (sound.HasNotes)
			{
				put(sound.NotesAt, static_cast<uint32_t>(sound.Notes.size()), 4);

				for (size_t n = 0; n < sound.Notes.size(); ++n)
				{
					const CwsdNote& note = sound.Notes[n];

					putRef(static_cast<uint64_t>(sound.NotesAt) + 4 + n * 8, note.Ref);
					put(note.At, static_cast<uint32_t>(note.WaveIndex), 4);
					put(note.At + 4, note.Flags, 4);

					uint64_t p = static_cast<uint64_t>(note.At) + 8;

					if (note.Flags & 0x1) { put(p, note.OriginalKey, 4); p += 4; }
					if (note.Flags & 0x2) { put(p, note.Volume, 4); p += 4; }
					if (note.Flags & 0x4) { put(p, note.PanWord, 4); p += 4; }
					if (note.Flags & 0x8) { put(p, note.PitchBits, 4); p += 4; }

					if (note.Flags & 0x200)
					{
						putAdshr(p, note.Adshr);
					}
				}
			}
		}
	}

	// Overlay the bytes no field covers; all-zero runs were not retained and stay
	// zero from the fill.
	for (const auto& span : GapSpans)
	{
		copy(span.second.begin(), span.second.end(), out.begin() + span.first);
	}

	return out;
}

// Write each wave sound as a .wav, rendered from the wave its first note event plays.
//
// What a wave sound is, in every file seen (docs/HISTORY.md, #6): one track with one
// note event at position 0 and length 0 that plays one note info, whose wave the
// wave-id table names. So the rendering is that wave's decoded PCM with the sound's
// own parameters applied where a .wav can carry them:
//   - pitch (the sound's, the note's and the note's original key against 60) scales
//     the sample rate, exactly and without resampling;
//   - the note's volume goes through the engine's decibel-square table, amplitude
//     10^(table[v]/200) -- (v/127)^2 for bytes 2 to 127, while bytes 0 and 1 sit at
//     the table's floor (-723 and -722, about -72 dB) -- exactly as the player applies
//     a bank note's volume byte (EngineLaws::VolumeByteToAmp), so a wave sound and the
//     same wave played from a bank agree. Every note in the corpus is 127, so this
//     never changes a sample there;
//   - the sound's pan goes through the engine's pan curve, the player's
//     (EngineLaws::PanCurveGain): p = (byte - 64) / 63, left = Curve(p), right =
//     Curve(-p), byte 0 hard left, a quantised sqrt table, constant power. A centred
//     pan (byte 64, which the law would give 0.70711 a side) and a byte past 127 (the
//     player's "no pan" sentinel) leave the wave exactly as it is, so a mono wave
//     stays mono at its stored level; any other byte makes a mono wave stereo, and a
//     stereo wave keeps its balance routing (left channel x left gain, right x right);
//   - a looping wave keeps its loop in a `smpl` chunk, as the wave's own .wav does.
// What it leaves out is counted as a notice: the effect sends (the .wav is dry), a
// low-pass filter, and note timing / extra events / note and surround pan. Left out
// without one: the envelope (ADSHR), whose release only shapes a stop a one-shot
// wave never has, and the sound record's own volume byte, an archive-level level that
// is not part of the wave sound file (the converter leaves per-sound volume to the
// player, as the MIDI path does).
bool Cwsd::Export(bool finalPass)
{
	ParseContext::ReaderScope reading(Ctx, Frame);

	filesystem::path dir = filesystem::path(FileName).parent_path();

	const string noEvent = "wave sounds with no playable note event or wave reference (not written)";
	const string noWave = "wave sounds whose wave archive is not embedded in this archive (not written)";
	const string badPitch = "wave sound pitch ratios outside the usable range (written at the wave's own rate)";
	const string badRate = "wave sounds whose wave has a sample rate that does not fit a WAV header (not written)";
	const string dry = "wave sounds written dry (their effect sends are not applied)";
	const string filtered = "wave sound low-pass filters not applied";
	const string timing = "wave sound note timing, extra note events and note or surround pan not applied";

	// Which wave sounds this call renders: all of them the first time, and on the
	// second call just the ones the first left for it.
	vector<size_t> todo;

	if (Exported)
	{
		todo.swap(Unresolved);
	}
	else
	{
		for (size_t i = 0; i < Sounds.size(); ++i)
		{
			todo.push_back(i);
		}
	}

	Exported = true;

	for (size_t i : todo)
	{
		const CwsdSound& sound = Sounds[i];
		uint32_t where = sound.At;

		// The first note event of the first track that has one.
		const CwsdEvent* event = nullptr;
		size_t events = 0;

		for (const CwsdTrack& track : sound.Tracks)
		{
			for (const CwsdEvent& e : track.Events)
			{
				if (event == nullptr)
				{
					event = &e;
				}

				++events;
			}
		}

		if (event == nullptr || event->NoteIndex >= sound.Notes.size())
		{
			Ctx.Warning(where, "wave sound " + to_string(i) + " has no playable note event", noEvent);

			continue;
		}

		const CwsdNote& note = sound.Notes[event->NoteIndex];

		if (note.WaveIndex < 0 || static_cast<size_t>(note.WaveIndex) >= WaveIds.size())
		{
			Ctx.Warning(where, "wave sound " + to_string(i) + " names a wave outside the wave-id table", noEvent);

			continue;
		}

		const CwsdWaveId& waveId = WaveIds[static_cast<size_t>(note.WaveIndex)];

		// A wave archive item id: type 5 in the high byte, a position in the archive's
		// wave-archive record table below it (the id a bank's CWAV table uses).
		if ((waveId.ItemId >> 24) != 5)
		{
			Ctx.Warning(where, "wave sound " + to_string(i) + " names a wave by an item id that is not a wave archive's", noEvent);

			continue;
		}

		Cwav* wave = nullptr;
		bool archiveHeld = false;

		if (Cwars != nullptr)
		{
			auto slot = Cwars->Find(waveId.ItemId & 0xFFFFFF);

			if (slot != Cwars->ByFileId.end() && slot->second != nullptr)
			{
				archiveHeld = true;

				if (waveId.WaveIndex < slot->second->Cwavs.size())
				{
					wave = slot->second->Cwavs[waveId.WaveIndex];
				}
			}
		}

		if (wave == nullptr || !wave->Converted || wave->Channels.empty() || wave->Channels[0].empty())
		{
			// A group's table is not the whole archive's yet: a wave archive only a
			// later group stores is not there, so the wave sound waits for the final
			// pass instead of being reported. Only an ABSENT wave archive waits: one
			// the group holds but whose wave is missing or empty is the group's own
			// answer, reported now (a later group's copy under the same file id must
			// not stand in for it).
			if (!finalPass && !archiveHeld)
			{
				Unresolved.push_back(i);

				continue;
			}

			Ctx.Warning(where, "wave sound " + to_string(i) + " plays a wave this run does not hold (its wave archive is external or absent)", noWave);

			continue;
		}

		// Pitch: a ratio of the sound's, the note's, and the note's original key against
		// the key it plays at (60). All 1 in every file seen.
		double pitch = static_cast<double>(sound.Info.Pitch()) * static_cast<double>(note.Pitch());

		if (note.OriginalKey != 60)
		{
			pitch *= pow(2.0, (60.0 - static_cast<double>(note.OriginalKey)) / 12.0);
		}

		// The pan decides how many channels the file has, and the WAV byte rate (rate x
		// channels x 2) must fit 32 bits, which caps the rate a pitch may reach.
		uint32_t pan = sound.Info.Pan() > 127 ? 0x40u : sound.Info.Pan();
		bool panned = pan != 0x40 && (wave->Channels.size() == 1 || wave->Channels.size() == 2);
		size_t outChannels = panned ? 2 : wave->Channels.size();
		const double maxRate = floor(4294967295.0 / (2.0 * static_cast<double>(outChannels)));

		// The rate is the pitch-scaled rate ROUNDED to a whole number, and it is that
		// rounded rate that has to fit (rate x channels x 2 in 32 bits), so the cap is
		// tested on it and the largest whole rate that fits is maxRate.
		auto scaledRate = [&](double ratio) { return floor(static_cast<double>(wave->SampleRate) * ratio + 0.5); };

		// The wave's own rate first: if even that does not fit, the sound is skipped
		// under its own notice, and the pitch notice (which says the sound was written
		// at the wave's own rate) never fires for it.
		if (scaledRate(1.0) > maxRate)
		{
			Ctx.Warning(where, "wave sound " + to_string(i) + " plays a wave whose sample rate does not fit a WAV header", badRate);

			continue;
		}

		if (!(pitch > 0.0) || !isfinite(pitch) || scaledRate(pitch) > maxRate)
		{
			Ctx.Warning(where, "wave sound " + to_string(i) + " has a pitch ratio of " + to_string(pitch), badPitch);

			pitch = 1.0;
		}

		uint32_t rate = static_cast<uint32_t>(max(1.0, scaledRate(pitch)));

		vector<vector<int16_t>> channels = wave->Channels;

		// Scale a sample by a gain, in double and clamped to the 16-bit range before it
		// is rounded, so no gain can overflow the conversion.
		auto scale = [](int16_t sample, double gain) -> int16_t
		{
			double v = static_cast<double>(sample) * gain;
			v = v < -32768.0 ? -32768.0 : (v > 32767.0 ? 32767.0 : v);

			return static_cast<int16_t>(lround(v));
		};

		// Volume: the note's, through the engine's decibel-square law like a bank
		// note's. Byte 127 is unity and leaves the samples as decoded; a byte past 127
		// is held to it.
		if (note.Volume != 127)
		{
			double gain = static_cast<double>(EngineLaws::VolumeByteToAmp(static_cast<int>(min<uint32_t>(note.Volume, 127))));

			for (vector<int16_t>& channel : channels)
			{
				for (int16_t& sample : channel)
				{
					sample = scale(sample, gain);
				}
			}
		}

		// Pan: the engine's curve, left = Curve(p), right = Curve(-p) with p the pan
		// byte's position (see the header comment). A centred or sentinel pan was
		// decided above to leave the wave alone.
		if (panned)
		{
			double position = (static_cast<double>(pan) - 64.0) / 63.0;
			double gains[2] = {
				static_cast<double>(EngineLaws::PanCurveGain(static_cast<float>(position))),
				static_cast<double>(EngineLaws::PanCurveGain(static_cast<float>(-position))) };

			if (channels.size() == 1)
			{
				channels.push_back(channels[0]);
			}

			for (size_t c = 0; c < 2; ++c)
			{
				for (int16_t& sample : channels[c])
				{
					sample = scale(sample, gains[c]);
				}
			}
		}

		// What the render leaves out, counted as notices.
		if (sound.Info.Sends[1] != 0 || sound.Info.Sends[2] != 0 || sound.Info.Sends[3] != 0)
		{
			Ctx.Warning(where, "wave sound " + to_string(i) + " is written dry (effect sends " + to_string(sound.Info.Sends[1]) + "/" + to_string(sound.Info.Sends[2]) + "/" + to_string(sound.Info.Sends[3]) + " not applied)", dry);
		}

		if (((sound.Info.BiquadWord >> 16) & 0xFF) != 0 || (sound.Info.BiquadWord & 0xFF) != 0x40)
		{
			Ctx.Warning(where, "wave sound " + to_string(i) + " has a low-pass filter this export does not apply", filtered);
		}

		bool timed = events > 1 || event->PositionBits != 0 || event->LengthBits != 0
			|| (note.Flags & 0x4) != 0 || sound.Info.SurroundPan() != 0;

		if (timed)
		{
			Ctx.Warning(where, "wave sound " + to_string(i) + " has note timing, extra note events or a note or surround pan this export does not apply", timing);
		}

		// Write it under each name a sound record gave it, or its index.
		vector<string> names = (i < ItemNames.size() && !ItemNames[i].empty()) ? ItemNames[i] : vector<string>{ to_string(i) };

		for (const string& name : names)
		{
			string stem = name.empty() ? to_string(i) : name;

			// Two names can land on one file (a symbol shared across wave sounds, or
			// two that differ only in case on a case-insensitive file system): the
			// later one is suffixed with its item index so neither overwrites the other.
			auto claim = [&](const string& candidate)
			{
				string folded = candidate;

				for (char& c : folded)
				{
					c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
				}

				return Claimed.insert(folded).second;
			};

			const string base = stem;

			for (size_t attempt = 0; !claim(stem); ++attempt)
			{
				stem = base + "_" + to_string(i) + (attempt == 0 ? string() : "_" + to_string(attempt));
			}

			string wavFile = (dir / (stem + ".wav")).string();

			// The per-file stdout echo every extracted file gets, as a bank's samples do.
			uint32_t echo = Ctx.Push(stem + ".wav", nullptr, 0);

			WriteWav(wavFile, rate, channels, (wave->SampleMode % 2) != 0, wave->LoopStart, wave->LoopEnd);

			Ctx.Pop(echo);
		}
	}

	return true;
}
