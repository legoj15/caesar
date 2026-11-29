#include "Cwar.hpp"
#include "Common.hpp"
#include "Cwav.hpp"

#include <algorithm>
#include <filesystem>
#include <fstream>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

using namespace std;

Cwar::Cwar(const string& fileName, uint8_t* data, streamoff length, bool ownsData, ParseContext& ctx) : Ctx(ctx), FileName(fileName), OwnsData(ownsData)
{
	Length = length;

	// The parent already holds these bytes -- the span its just-written .bcwar
	// was serialised from -- so take them directly instead of re-opening the
	// file we just wrote. A zero-length span is the same degenerate condition
	// the old file-path constructor rejected when it re-read an empty file
	// (RequireOpen on length <= 0); preserve that error identically, and fire it
	// before the Push echo so the stdout stream stays byte-for-byte unchanged.
	Ctx.RequireOpen(true, Length, FileName);

	if (OwnsData)
	{
		// A group-resident wave archive is built from the stack-local Cgrp's span (a
		// borrowed window into Csar's buffer) but stored in the archive-lifetime
		// shared wave-archive table (WarTable), so it takes a private copy rather
		// than depend on a span of the group that stored it.
		Data = new uint8_t[Length];
		copy(data, data + Length, Data);
	}
	else
	{
		// The parent buffer provably outlives this child (a direct Csar wave
		// archive lives in Csar's own Cwars, freed before Csar::Data); borrow it.
		Data = data;
	}

	Frame = Ctx.Push(filesystem::path(FileName).filename().string(), Data, Length);
}

Cwar::~Cwar()
{
	for (auto cwav : Cwavs)
	{
		delete cwav;
	}

	Ctx.Pop(Frame);

	// Only free Data when it is our own copy; a borrowed span belongs to the
	// parent (freed there, after this child -- see the construction sites).
	if (OwnsData)
	{
		delete[] Data;
	}
}

bool Cwar::Parse()
{
	ParseContext::ReaderScope reading(Ctx, Frame);

	uint8_t* pos = Data;

	if (!Ctx.Assert(pos, 0x43574152, Ctx.ReadFixLen(pos, 4, false))) { return false; }
	if (!Ctx.Assert(pos, 0xFEFF, Ctx.ReadFixLen(pos, 2))) { return false; }
	if (!Ctx.Assert(pos, 0x40, Ctx.ReadFixLen(pos, 2))) { return false; }

	Version = Ctx.ReadFixLen(pos, 4);

	if (!Ctx.Assert<uint64_t>(pos, Length, Ctx.ReadFixLen(pos, 4))) { return false; }
	if (!Ctx.Assert(pos, 0x2, Ctx.ReadFixLen(pos, 4))) { return false; }
	if (!Ctx.Assert(pos, 0x6800, Ctx.ReadFixLen(pos, 4))) { return false; }

	uint32_t infoOffset = Ctx.ReadFixLen(pos, 4);
	uint32_t infoLength = Ctx.ReadFixLen(pos, 4);

	InfoOffset = infoOffset;
	InfoLength = infoLength;

	if (!Ctx.Assert(pos, 0x6801, Ctx.ReadFixLen(pos, 4))) { return false; }

	FileSpanOffset = Ctx.ReadFixLen(pos, 4);
	FileSpanLength = Ctx.ReadFixLen(pos, 4);

	pos = Data + infoOffset;

	if (!Ctx.Assert(pos, 0x494E464F, Ctx.ReadFixLen(pos, 4, false))) { return false; }
	if (!Ctx.Assert<uint32_t>(pos, infoLength, Ctx.ReadFixLen(pos, 4))) { return false; }

	uint32_t cwavCount = Ctx.ReadFixLen(pos, 4);

	for (uint32_t i = 0; i < cwavCount; ++i)
	{
		if (!Ctx.Assert(pos, 0x1F00, Ctx.ReadFixLen(pos, 4))) { return false; }

		// Offsets are span-relative (against Data); Export resolves Data + Offset.
		CwarCwav cwav{};
		cwav.Offset = FileSpanOffset + 8 + Ctx.ReadFixLen(pos, 4);
		cwav.Length = Ctx.ReadFixLen(pos, 4);

		CwavRecords.push_back(cwav);
	}

	pos = Data + FileSpanOffset;

	if (!Ctx.Assert(pos, 0x46494C45, Ctx.ReadFixLen(pos, 4, false))) { return false; }
	if (!Ctx.Assert<uint32_t>(pos, FileSpanLength, Ctx.ReadFixLen(pos, 4))) { return false; }

	return true;
}

bool Cwar::RetainSpans()
{
	RawFile.clear();

	// The FILE section is an 8-byte header ('FILE' + its length) and then the
	// payload; only the payload is opaque, the header is rebuilt.
	if (FileSpanLength < 8)
	{
		return false;
	}

	uint64_t start = static_cast<uint64_t>(FileSpanOffset) + 8;
	uint64_t length = FileSpanLength - 8;

	if (start + length > static_cast<uint64_t>(Length))
	{
		return false;
	}

	RawFile.assign(Data + start, Data + start + length);

	return true;
}

vector<uint8_t> Cwar::Serialize() const
{
	if (RawFile.size() + 8 != FileSpanLength)
	{
		throw logic_error("Cwar::Serialize needs RetainSpans() after Parse()");
	}

	vector<uint8_t> out(static_cast<size_t>(Length), 0);

	// Write the low `bytes` bytes of `value` at absolute offset `off` (little-endian
	// by default, big-endian for the ASCII magics). Held to the file's own length:
	// every offset came off the parsed file, so a write outside it means the model
	// was not a wave archive Parse accepted.
	auto put = [&](size_t off, uint32_t value, size_t bytes, bool littleEndian = true)
	{
		if (off + bytes > out.size())
		{
			throw out_of_range("Cwar::Serialize: a field lies outside the file");
		}

		for (size_t i = 0; i < bytes; ++i)
		{
			out[off + i] = static_cast<uint8_t>(value >> ((littleEndian ? i : bytes - i - 1) * 8));
		}
	};

	// CWAR header (0x40; the bytes after the FILE reference stay zero).
	put(0x00, 0x43574152, 4, false);   // 'CWAR'
	put(0x04, 0xFEFF, 2);
	put(0x06, 0x40, 2);
	put(0x08, Version, 4);
	put(0x0C, static_cast<uint32_t>(Length), 4);
	put(0x10, 0x2, 4);                 // block count (INFO + FILE)
	put(0x14, 0x6800, 4); put(0x18, InfoOffset, 4); put(0x1C, InfoLength, 4);
	put(0x20, 0x6801, 4); put(0x24, FileSpanOffset, 4); put(0x28, FileSpanLength, 4);

	// INFO: the wave count, then one (0x1F00, offset, length) record per wave. The
	// offset is stored relative to the first byte after the FILE header.
	size_t io = InfoOffset;
	put(io + 0, 0x494E464F, 4, false);   // 'INFO'
	put(io + 4, InfoLength, 4);
	put(io + 8, static_cast<uint32_t>(CwavRecords.size()), 4);

	for (size_t i = 0; i < CwavRecords.size(); ++i)
	{
		put(io + 12 + i * 12 + 0, 0x1F00, 4);
		put(io + 12 + i * 12 + 4, CwavRecords[i].Offset - (FileSpanOffset + 8), 4);
		put(io + 12 + i * 12 + 8, CwavRecords[i].Length, 4);
	}

	// FILE: its header, then the retained payload (the wave files and the padding
	// between them).
	put(FileSpanOffset + 0, 0x46494C45, 4, false);   // 'FILE'
	put(FileSpanOffset + 4, FileSpanLength, 4);

	copy(RawFile.begin(), RawFile.end(), out.begin() + FileSpanOffset + 8);

	return out;
}

bool Cwar::Export()
{
	ParseContext::ReaderScope reading(Ctx, Frame);

	// Write each sub-file into this wave-archive's own directory (the folder its
	// dump was written into), composed from the full path rather than relying on
	// the working directory.
	filesystem::path dir = filesystem::path(FileName).parent_path();

	for (uint32_t i = 0; i < CwavRecords.size(); ++i)
	{
		uint8_t* cwavOffset = Data + CwavRecords[i].Offset;

		Ctx.CheckBounds(cwavOffset, CwavRecords[i].Length);

		string cwavFile = (dir / (to_string(i) + ".bcwav")).string();
		ofstream ofs(cwavFile, ofstream::binary);
		ofs.write(reinterpret_cast<const char*>(cwavOffset), CwavRecords[i].Length);
		ofs.close();

		// The .bcwav was just written from [Offset, Offset + Length) into this
		// wave archive's own buffer; hand that span to the child instead of
		// re-reading the file. This Cwav lives in Cwavs, freed before Data in
		// ~Cwar, so the borrow is safe.
		Cwavs.push_back(new Cwav(cwavFile, cwavOffset, CwavRecords[i].Length, Ctx));

		// Parse (INFO walk + PCM decode into the model), then export the .wav from
		// that model: two phases split out of the former one-pass Convert, invoked
		// back to back so the .wav bytes, the stdout echo, and every parse-phase
		// diagnostic stay byte-identical.
		if (!Cwavs[i]->Parse())
		{
			return false;
		}

		Cwavs[i]->ExportWav();
	}

	return true;
}

map<int, Cwar*>::const_iterator WarTable::Find(uint32_t index) const
{
	// The index is a position in the INFO record table; the file id that record
	// names is the key the live wave archive was stored under.
	if (index >= RecordIds.size())
	{
		return ByFileId.end();
	}

	return ByFileId.find(static_cast<int>(RecordIds[index]));
}
