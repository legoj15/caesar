#include "Csar.hpp"
#include "Cbnk.hpp"
#include "Cgrp.hpp"
#include "Common.hpp"
#include "Cseq.hpp"
#include "Cwar.hpp"
#include "Options.hpp"
#include "VoiceModel.hpp"

#include <algorithm>
#include <memory>
#include <cstdint>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <map>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using namespace std;
using namespace filesystem;

// Make the output names of one kind of INFO record (wave archives, banks or groups)
// unique, in place, through UniqueNames. A record with no name (a group placeholder)
// is left out of it. The three kinds are separate: a wave archive and a bank of one
// name share a folder, which loses nothing because the files each writes there have
// different names (<name>.bcwar and numbered waves against <name>.bcbnk, .sf2 and
// the sequences).
//
// `externalNamesClaim` says whether a record whose file is not in the archive takes
// part. A group whose file is external is never written, so its name is free:
// leaving it out keeps it from pushing a needless "_<file id>" suffix onto an
// internal group of its symbol. Wave archives and banks claim whatever their file
// is: one that lives in a group has no internal top-level file either, yet the
// group writes it under the name its record got here (and a bank's folder is made
// even when its file is absent).
template <class Record>
static void makeNamesUnique(vector<Record>& records, const vector<CsarFile>& files, bool externalNamesClaim)
{
	vector<size_t> at;
	vector<pair<uint32_t, string>> named;

	for (size_t i = 0; i < records.size(); ++i)
	{
		if (records[i].FileName.empty() || (!externalNamesClaim && !files[records[i].Id].Internal))
		{
			continue;
		}

		at.push_back(i);
		named.emplace_back(records[i].Id, records[i].FileName);
	}

	vector<string> unique = UniqueNames(named);

	for (size_t k = 0; k < at.size(); ++k)
	{
		records[at[k]].FileName = unique[k];
	}
}

Csar::Csar(const char* fileName, const Options& opts, ParseContext& ctx) : Ctx(ctx), FileName(fileName), Opts(opts)
{
	ifstream ifs(FileName, ios::binary | ios::ate);

	Length = ifs.tellg();
	Ctx.RequireOpen(ifs.good(), Length, FileName);
	Data = new uint8_t[Length];

	Frame = Ctx.Push(FileName, Data, Length);

	ifs.seekg(0, ios::beg);
	ifs.read(reinterpret_cast<char*>(Data), Length);
	ifs.close();
}

Csar::~Csar()
{
	for (auto& cwar : Cwars.ByFileId)
	{
		delete cwar.second;
	}

	Ctx.Pop(Frame);

	delete[] Data;
}

path Csar::OutputFolder(const string& fileName, const string& outputDir)
{
	path archiveDir;

	if (outputDir.empty())
	{
		archiveDir = fileName;
		archiveDir.replace_extension();
	}
	else
	{
		archiveDir = path(outputDir) / path(fileName).stem();
	}

	return archiveDir;
}

bool Csar::Extract(const string& outputDir)
{
	// Compose the archive's output directory rather than changing into it: every
	// output path below is built from archiveDir, so no global working-directory
	// state is touched (which is what previously limited failure recovery and
	// parallel/multi-file use). Default layout is unchanged -- beside the input,
	// in a folder named after the archive -- while an explicit outputDir puts
	// every archive under "<outputDir>/<name>/".
	path archiveDir = OutputFolder(FileName, outputDir);

	// Create the archive directory up front (before parsing), matching the
	// historical layout: even a header-invalid archive left its (empty) directory
	// behind. The parse-then-export split keeps that -- the model is built first,
	// then the whole output surface is emitted from it.
	create_directories(archiveDir);

	if (!Parse())
	{
		return false;
	}

	return Export(archiveDir.string());
}

bool Csar::Parse()
{
	ParseContext::ReaderScope reading(Ctx, Frame);

	uint8_t* pos = Data;

	if (!Ctx.Assert(pos, 0x43534152, Ctx.ReadFixLen(pos, 4, false))) { return false; }
	if (!Ctx.Assert(pos, 0xFEFF, Ctx.ReadFixLen(pos, 2))) { return false; }
	if (!Ctx.Assert(pos, 0x40, Ctx.ReadFixLen(pos, 2))) { return false; }

	Version = Ctx.ReadFixLen(pos, 4);
	DeclaredLength = Ctx.ReadFixLen(pos, 4);

	if (Version != 0x02000000)
	{
		if (!Ctx.Assert<uint64_t>(pos, Length, DeclaredLength)) { return false; }
	}

	if (!Ctx.Assert(pos, 0x3, Ctx.ReadFixLen(pos, 4))) { return false; }
	if (!Ctx.Assert(pos, 0x2000, Ctx.ReadFixLen(pos, 4))) { return false; }

	// Retain the three section placements for Serialize; keep the local aliases the
	// downstream walk already reads by name. StrgOffset is 0xFFFFFFFF when the
	// archive carries no symbol table (a few corpus archives), which the STRG guard
	// below and Serialize both key on.
	StrgOffset = Ctx.ReadFixLen(pos, 4);
	StrgLength = Ctx.ReadFixLen(pos, 4);
	uint32_t strgOffset = StrgOffset;
	uint32_t strgLength = StrgLength;

	if (!Ctx.Assert(pos, 0x2001, Ctx.ReadFixLen(pos, 4))) { return false; }

	InfoOffset = Ctx.ReadFixLen(pos, 4);
	InfoLength = Ctx.ReadFixLen(pos, 4);
	uint32_t infoOffset = InfoOffset;
	uint32_t infoLength = InfoLength;

	if (!Ctx.Assert(pos, 0x2002, Ctx.ReadFixLen(pos, 4))) { return false; }

	FileOffset = Ctx.ReadFixLen(pos, 4);
	FileLength = Ctx.ReadFixLen(pos, 4);
	uint32_t fileOffset = FileOffset;

	// Nothing below reads the FILE block's own header: embedded files are
	// reached through this placement only when a record needs one. Serialize
	// writes that 8-byte header back at the placement, so hold it to the
	// archive here.
	Ctx.CheckBounds(Data + FileOffset, 8);

	if (strgOffset != 0xFFFFFFFF)
	{
		pos = Data + strgOffset;

		if (!Ctx.Assert(pos, 0x53545247, Ctx.ReadFixLen(pos, 4, false))) { return false; }
		if (!Ctx.Assert<uint32_t>(pos, strgLength, Ctx.ReadFixLen(pos, 4))) { return false; }
		if (!Ctx.Assert(pos, 0x2400, Ctx.ReadFixLen(pos, 4))) { return false; }

		StrgStringsOffset = Ctx.ReadFixLen(pos, 4);

		if (!Ctx.Assert(pos, 0x2401, Ctx.ReadFixLen(pos, 4))) { return false; }

		StrgUnknownOffset = Ctx.ReadFixLen(pos, 4);
		uint32_t strgCount = Ctx.ReadFixLen(pos, 4);

		for (uint32_t i = 0; i < strgCount; ++i)
		{
			if (!Ctx.Assert(pos, 0x1F01, Ctx.ReadFixLen(pos, 4))) { return false; }

			CsarStrg strg;
			strg.Offset = strgOffset + 24 + Ctx.ReadFixLen(pos, 4);
			strg.Length = Ctx.ReadFixLen(pos, 4);

			Strgs.push_back(strg);
		}

		for (uint32_t i = 0; i < strgCount; ++i)
		{
			// A record's placement is where Serialize writes the string back. The
			// first string is read from where the records end rather than from its
			// placement, so nothing else vouches for that offset word: check the
			// placement itself, for every string.
			Ctx.CheckBounds(Data + Strgs[i].Offset, Strgs[i].Length - 1);

			Ctx.CheckBounds(pos, Strgs[i].Length - 1);
			Strgs[i].String = string(reinterpret_cast<const char*>(pos), Strgs[i].Length - 1);

			pos = i != (strgCount - 1) ? Data + Strgs[i + 1].Offset : pos + Strgs[i].Length;
		}
	}

	pos = Data + infoOffset;

	if (!Ctx.Assert(pos, 0x494E464F, Ctx.ReadFixLen(pos, 4, false))) { return false; }
	if (!Ctx.Assert<uint32_t>(pos, infoLength, Ctx.ReadFixLen(pos, 4))) { return false; }

	uint32_t infoCseqOffset = 0;
	uint32_t infoCbnkOffset = 0;
	uint32_t infoPlayerOffset = 0;
	uint32_t infoCwarOffset = 0;
	uint32_t infoSetOffset = 0;
	uint32_t infoCgrpOffset = 0;
	uint32_t infoFileOffset = 0;

	for (uint8_t i = 0; i < 8; ++i)
	{
		uint32_t offsetId = Ctx.ReadFixLen(pos, 4);

		// Retain the slot order so Serialize re-emits the reference block exactly (the
		// seven sub-tables appear in a fixed order in the corpus, but the model does
		// not depend on that -- it replays whatever order this archive used).
		InfoRefIds.push_back(offsetId);

		switch (offsetId)
		{
			case 0x2100:
				infoCseqOffset = Ctx.ReadFixLen(pos, 4); break;

			case 0x2101:
				infoCbnkOffset = Ctx.ReadFixLen(pos, 4); break;

			case 0x2102:
				infoPlayerOffset = Ctx.ReadFixLen(pos, 4); break;

			case 0x2103:
				infoCwarOffset = Ctx.ReadFixLen(pos, 4); break;

			case 0x2104:
				infoSetOffset = Ctx.ReadFixLen(pos, 4); break;

			case 0x2105:
				infoCgrpOffset = Ctx.ReadFixLen(pos, 4); break;

			case 0x2106:
				infoFileOffset = Ctx.ReadFixLen(pos, 4); break;

			case 0x220B:
				InfoEndOffset = Ctx.ReadFixLen(pos, 4); break;

			default:
				Ctx.Error(pos - 4, "A valid chunk type", offsetId);

				return false;
		}
	}

	// Retain the sub-table start offsets (span-relative) for Serialize's framing
	// recompute, alongside the PlayerTableOffset/SetTableOffset set later.
	CseqTableOffset = infoOffset + 8 + infoCseqOffset;
	CbnkTableOffset = infoOffset + 8 + infoCbnkOffset;
	CwarTableOffset = infoOffset + 8 + infoCwarOffset;
	CgrpTableOffset = infoOffset + 8 + infoCgrpOffset;
	FileTableOffset = infoOffset + 8 + infoFileOffset;

	pos = Data + infoOffset + 8 + infoFileOffset;

	uint32_t fileCount = Ctx.ReadFixLen(pos, 4);

	vector<uint32_t> fileOffsets;

	for (uint32_t i = 0; i < fileCount; ++i)
	{
		if (!Ctx.Assert(pos, 0x220A, Ctx.ReadFixLen(pos, 4))) { return false; }

		fileOffsets.push_back(infoOffset + 8 + infoFileOffset + Ctx.ReadFixLen(pos, 4));
	}

	for (uint32_t i = 0; i < fileCount; ++i)
	{
		pos = Data + fileOffsets[i];

		CsarFile file;
		file.RecordOffset = fileOffsets[i];
		uint32_t fileId = Ctx.ReadFixLen(pos, 4);

		switch (fileId)
		{
			case 0x220C:
			{
				// 8-byte little-endian field: low word is the size (0xC), high
				// word is reserved (0). Read it as two 32-bit halves -- ReadFixLen
				// is a 32-bit reader, so a width-8 call would shift by up to 56
				// bits (undefined behaviour) and fold the top four bytes back into
				// the low word under MSVC.
				if (!Ctx.Assert(pos, 0xC, Ctx.ReadFixLen(pos, 4))) { return false; }
				if (!Ctx.Assert(pos, 0x0, Ctx.ReadFixLen(pos, 4))) { return false; }

				// The reserved third word: read (advancing pos), retained, and
				// replayed to the .log by Export -- the read order/value are
				// byte-identical, only the Analyse call moves to the emit walk.
				file.Is220C = true;
				file.Word220C08 = Ctx.ReadFixLen(pos, 4);

				uint32_t relOffset = fileOffset + 8 + Ctx.ReadFixLen(pos, 4);
				uint32_t len = Ctx.ReadFixLen(pos, 4);

				if (((Data + relOffset) >= (Data + Length)) || (len == 0xFFFFFFFF))
				{
					file.Internal = false;
				}
				else
				{
					file.Internal = true;
					file.Offset = relOffset;
					file.Length = len;
				}

				break;
			}

			case 0x220D:
			{
				// Same 8-byte little-endian field as 0x220C (see above): low word
				// is the size (0xC), high word is reserved (0). Read as two 32-bit
				// halves to avoid the undefined width-8 shift.
				if (!Ctx.Assert(pos, 0xC, Ctx.ReadFixLen(pos, 4))) { return false; }
				if (!Ctx.Assert(pos, 0x0, Ctx.ReadFixLen(pos, 4))) { return false; }

				while (true)
				{
					Ctx.CheckBounds(pos, 1);

					if (*pos == 0x00)
					{
						break;
					}

					file.Location += *pos++;
				}

				break;
			}

			case 0: // Actually 0xFFFFFFFF
				break;

			default:
				Ctx.Error(pos - 4, "A valid file type", fileId);

				return false;
		}

		Files.push_back(file);
	}

	pos = Data + infoOffset + 8 + infoCwarOffset;

	uint32_t cwarCount = Ctx.ReadFixLen(pos, 4);

	// An INFO record names its file by index into the file table and its symbol
	// by index into the string table. Both words come straight from the archive
	// and both are used as vector subscripts (here, and for the file id again in
	// Export), so both are checked before use. Unchecked, an out-of-range value
	// was an access violation with no message, or, for a small overshoot, a read
	// of whatever sat past the table and a run that "succeeded".
	auto fileIdInRange = [&](uint8_t* at, uint32_t id) -> bool
	{
		if (id < Files.size())
		{
			return true;
		}

		Ctx.Error(at, "A file index below the file count", id);

		return false;
	};

	auto symbolAt = [&](uint8_t* at, uint32_t index, string& symbol) -> bool
	{
		if (index >= Strgs.size())
		{
			Ctx.Error(at, "A string index below the string count", index);

			return false;
		}

		// An empty symbol names nothing, so the record stays as unnamed as one of an
		// archive with no string table: it keeps its id as its name.
		if (!Strgs[index].String.empty())
		{
			symbol = Strgs[index].String;
		}

		return true;
	};

	vector<uint32_t> cwarOffsets;

	for (uint32_t i = 0; i < cwarCount; ++i)
	{
		if (!Ctx.Assert(pos, 0x2207, Ctx.ReadFixLen(pos, 4))) { return false; }

		cwarOffsets.push_back(infoOffset + 8 + infoCwarOffset + Ctx.ReadFixLen(pos, 4));
	}

	for (uint32_t i = 0; i < cwarCount; ++i)
	{
		CsarCwar cwar;
		cwar.Offset = cwarOffsets[i];

		pos = Data + cwar.Offset;

		cwar.Id = Ctx.ReadFixLen(pos, 4);

		if (!fileIdInRange(pos - 4, cwar.Id)) { return false; }

		cwar.Word04 = Ctx.ReadFixLen(pos, 4);

		uint32_t hasFileName = Ctx.ReadFixLen(pos, 4);
		cwar.HasFileName = hasFileName != 0;

		// The symbol word is read only when the record says it has a name and the
		// archive has a string table, exactly as before.
		string cwarSymbol = to_string(cwar.Id);

		if (hasFileName && (strgOffset != 0xFFFFFFFF))
		{
			uint32_t symbolIndex = Ctx.ReadFixLen(pos, 4);

			if (!symbolAt(pos - 4, symbolIndex, cwarSymbol)) { return false; }
		}

		cwar.FileName = TypedName(cwarSymbol, "WARC");

		CwarRecords.push_back(cwar);

		// A bank's wave-archive index is a position in this record order, so the
		// table banks resolve through carries each record's file id by position.
		Cwars.RecordIds.push_back(cwar.Id);
	}

	// Two records of one symbol would dump into one folder and overwrite each
	// other's files; a name is final once the kind is complete, and the table a
	// group names its files from is filled only then.
	makeNamesUnique(CwarRecords, Files, true);

	for (const CsarCwar& cwar : CwarRecords)
	{
		NamesByKindAndId[{ "WARC", cwar.Id }] = cwar.FileName;

		// The kind's settled names, for the groups' numeric fallbacks (see
		// NamesTakenByKind): every record may be written, directly or by the group
		// that holds it, so a fallback must not land on any of them.
		NamesTakenByKind["WARC"].insert(FoldedName(cwar.FileName));
	}

	pos = Data + infoOffset + 8 + infoCbnkOffset;

	uint32_t cbnkCount = Ctx.ReadFixLen(pos, 4);

	vector<uint32_t> cbnkOffsets;

	for (uint32_t i = 0; i < cbnkCount; ++i)
	{
		if (!Ctx.Assert(pos, 0x2206, Ctx.ReadFixLen(pos, 4))) { return false; }

		cbnkOffsets.push_back(infoOffset + 8 + infoCbnkOffset + Ctx.ReadFixLen(pos, 4));
	}

	for (uint32_t i = 0; i < cbnkCount; ++i)
	{
		CsarCbnk cbnk;
		cbnk.Offset = cbnkOffsets[i];

		pos = Data + cbnk.Offset;

		cbnk.Id = Ctx.ReadFixLen(pos, 4);

		if (!fileIdInRange(pos - 4, cbnk.Id)) { return false; }

		cbnk.Word04 = Ctx.ReadFixLen(pos, 4);
		cbnk.Word08 = Ctx.ReadFixLen(pos, 4);
		cbnk.Word0C = Ctx.ReadFixLen(pos, 4);

		string cbnkSymbol = to_string(cbnk.Id);

		if (strgOffset != 0xFFFFFFFF)
		{
			uint32_t symbolIndex = Ctx.ReadFixLen(pos, 4);

			if (!symbolAt(pos - 4, symbolIndex, cbnkSymbol)) { return false; }
		}

		cbnk.FileName = TypedName(cbnkSymbol, "BANK");

		CbnkRecords.push_back(cbnk);
	}

	// As for the wave archives: a bank's folder is its own. Every bank record
	// claims, even one whose file is not in the archive (see makeNamesUnique).
	makeNamesUnique(CbnkRecords, Files, true);

	for (const CsarCbnk& cbnk : CbnkRecords)
	{
		NamesByKindAndId[{ "BANK", cbnk.Id }] = cbnk.FileName;

		// The kind's settled names for the groups' numeric fallbacks, as above.
		NamesTakenByKind["BANK"].insert(FoldedName(cbnk.FileName));
	}

	pos = Data + infoOffset + 8 + infoCseqOffset;

	uint32_t cseqCount = Ctx.ReadFixLen(pos, 4);

	vector<uint32_t> cseqOffsets;

	for (uint32_t i = 0; i < cseqCount; ++i)
	{
		if (!Ctx.Assert(pos, 0x2200, Ctx.ReadFixLen(pos, 4))) { return false; }

		cseqOffsets.push_back(infoOffset + 8 + infoCseqOffset + Ctx.ReadFixLen(pos, 4));
	}

	for (uint32_t i = 0; i < cseqCount; ++i)
	{
		CsarCseq cseq;
		cseq.Offset = cseqOffsets[i];

		pos = Data + cseq.Offset;

		cseq.Id = Ctx.ReadFixLen(pos, 4);
		cseq.Word04 = Ctx.ReadFixLen(pos, 4);
		cseq.Word08 = Ctx.ReadFixLen(pos, 4);
		cseq.Volume = static_cast<uint8_t>(cseq.Word08 & 0xFF);
		cseq.Type = Ctx.ReadFixLen(pos, 4);
		cseq.CbnkOffset = Ctx.ReadFixLen(pos, 4);
		cseq.Word14 = Ctx.ReadFixLen(pos, 4);

		// The symbol-index word is part of the record whether or not the archive
		// carries a string table, so consume it unconditionally: the bank
		// reference below is located relative to pos. Skipping it for a
		// table-less archive left pos 4 bytes short, so BankIndex read the
		// word before the bank id (the sound's bank-reference count, 1 in
		// every archive seen) and every sequence bound to bank position 1.
		uint32_t symbolIndex = Ctx.ReadFixLen(pos, 4);

		string cseqSymbol = to_string(cseq.Id);

		if (strgOffset != 0xFFFFFFFF && !symbolAt(pos - 4, symbolIndex, cseqSymbol)) { return false; }

		cseq.FileName = TypedName(cseqSymbol, "SEQ");

		NamesByKindAndId[{ "SEQ", cseq.Id }] = cseq.FileName;

		// The skip warning (external stream / CWSD) points here: the type field,
		// pos - 16 from just after the symbol lookup. Store it span-relative so
		// Export reconstructs Data + WarnOffset and hands it to the pointer-form
		// Warning, preserving this Csar site's exact AT POSITION (pinned behaviour).
		// For an archive without a string table the position sat 4 bytes early
		// (on Word08) until the symbol word above was read unconditionally;
		// it is the type field for both archive kinds now.
		cseq.WarnOffset = static_cast<uint32_t>((pos - 16) - Data);

		switch (cseq.Type)
		{
			case 0x2201:
				break;

			case 0x2202:
			{
				// A wave-sound record names which wave sound of its CWSD file it plays,
				// in the first word of its detail structure. The word is only a binding
				// for the exporter, so a detail outside the archive leaves the record
				// unbound instead of refusing an archive that always parsed.
				uint64_t detail = static_cast<uint64_t>(cseq.Offset) + cseq.CbnkOffset;

				if (detail + 4 <= static_cast<uint64_t>(Length))
				{
					uint8_t* detailPos = Data + detail;
					cseq.WaveSoundIndex = Ctx.ReadFixLen(detailPos, 4);
					cseq.HasWaveSound = true;
				}

				cseq.WaveSoundName = TypedName(cseqSymbol, "WSD");

				break;
			}

			case 0x2203:
			{
				// Only a sequence record's id is used as a file index (here and
				// in Export), so only it is checked: a stream or wave-sound
				// record is skipped whatever its id says.
				if (!fileIdInRange(Data + cseq.Offset, cseq.Id)) { return false; }

				if (Files[cseq.Id].Internal)
				{
					cseq.Convertible = true;

					// The entry's start offset within the sequence data (relative to
					// its DATA+8). These archives map many entries onto one shared
					// sequence bank, each beginning at its own offset; without this
					// every entry would convert from the top of the bank.
					//
					// The field sits just before the bank-reference sub-structure that
					// CbnkOffset locates, so its position tracks CbnkOffset (which
					// grows when the record carries extra optional fields). Anchoring
					// to CbnkOffset handles both record layouts seen in the wild: the
					// common one (CbnkOffset 0x44 -> field at +0x54) and a +0xC-larger
					// one (CbnkOffset 0x50 -> field at +0x60). A fixed +0x54 would
					// silently read the wrong word for the larger layout.
					uint8_t* startPos = Data + cseq.Offset + cseq.CbnkOffset + 0x10;
					cseq.StartOffset = Ctx.ReadFixLen(startPos, 4);

					// The allocateTrackFlags word sits 8 bytes earlier, after the
					// bank-table reference and before the option flags. Corpus check:
					// wherever a 0xFE command immediately precedes the start offset,
					// this word equals its mask, or that mask with bit 0 added.
					uint8_t* maskPos = Data + cseq.Offset + cseq.CbnkOffset + 0x8;
					cseq.AllocateTrackFlags = Ctx.ReadFixLen(maskPos, 4);

					pos += cseq.CbnkOffset;

					// The bank-slot table: a count word, then one ItemId word per
					// slot, the word before slot 0 being the count (the same layout
					// the 2026-11-16 fix located slot 0 from).
					uint8_t* countPos = pos - 4;
					uint8_t* slotPos = pos;
					uint32_t slotCount = Ctx.ReadFixLen(countPos, 4);

					cseq.BankIndex = Ctx.ReadFixLen(pos, 2);

					// Export indexes CbnkRecords with this (the bank records are
					// all parsed above), so a value past the table is a malformed
					// record, not something to carry forward.
					if (cseq.BankIndex >= CbnkRecords.size())
					{
						Ctx.Error(pos - 2, "A bank index below the bank count", cseq.BankIndex);

						return false;
					}

					cseq.BankSlots.push_back(cseq.BankIndex);

					// The sound's other slots, which a 0xB6 bank select reaches. A
					// count of 0 reads as the one slot read above (no archive has
					// one; synthetic records leave the word zero), and the format
					// holds at most four. A slot's id names a bank by its low half
					// (the high byte is the bank item type); 0xFFFFFFFF, or an index
					// past the bank table, is a slot with no bank, which the record
					// itself does not make malformed: only slot 0 is required.
					if (slotCount > CsarCseq::MaxBankSlots)
					{
						Ctx.Warning(countPos, "more bank slots than the format holds; the extra ones are ignored",
							"bank slots beyond the fourth ignored");

						slotCount = CsarCseq::MaxBankSlots;
					}

					for (uint32_t slot = 1; slot < slotCount; ++slot)
					{
						uint8_t* idPos = slotPos + 4 * slot;
						uint32_t bank = Ctx.ReadFixLen(idPos, 4) & 0xFFFF;

						cseq.BankSlots.push_back((bank < CbnkRecords.size()) ? bank : CsarCseq::NoBankSlot);
					}
				}

				break;
			}

			default:
				Ctx.Error(pos - 16, "A valid music type", cseq.Type);

				return false;
		}

		CseqRecords.push_back(cseq);
	}

	pos = Data + infoOffset + 8 + infoPlayerOffset;

	PlayerTableOffset = infoOffset + 8 + infoPlayerOffset;
	uint32_t playerCount = Ctx.ReadFixLen(pos, 4);

	for (uint32_t i = 0; i < playerCount; ++i)
	{
		if (!Ctx.Assert(pos, 0x2209, Ctx.ReadFixLen(pos, 4))) { return false; }

		PlayerEntryOffsets.push_back(infoOffset + 8 + infoPlayerOffset + Ctx.ReadFixLen(pos, 4));
	}

	pos = Data + infoOffset + 8 + infoSetOffset;

	SetTableOffset = infoOffset + 8 + infoSetOffset;
	uint32_t setCount = Ctx.ReadFixLen(pos, 4);

	for (uint32_t i = 0; i < setCount; ++i)
	{
		if (!Ctx.Assert(pos, 0x2204, Ctx.ReadFixLen(pos, 4))) { return false; }

		SetEntryOffsets.push_back(infoOffset + 8 + infoSetOffset + Ctx.ReadFixLen(pos, 4));
	}

	pos = Data + infoOffset + 8 + infoCgrpOffset;

	uint32_t cgrpCount = Ctx.ReadFixLen(pos, 4);

	vector<uint32_t> cgrpOffsets;

	for (uint32_t i = 0; i < cgrpCount; ++i)
	{
		if (!Ctx.Assert(pos, 0x2208, Ctx.ReadFixLen(pos, 4))) { return false; }

		cgrpOffsets.push_back(infoOffset + 8 + infoCgrpOffset + Ctx.ReadFixLen(pos, 4));
	}

	for (uint32_t i = 0; i < cgrpCount; ++i)
	{
		CsarCgrp cgrp;
		cgrp.Offset = cgrpOffsets[i];

		pos = Data + cgrp.Offset;

		cgrp.Id = Ctx.ReadFixLen(pos, 4);

		if (cgrp.Id == 0xFFFFFFFF)
		{
			// A placeholder entry: nothing more is read for it. Keep it in the tree
			// (Valid == false) so the record set is complete; Export skips it.
			CgrpRecords.push_back(cgrp);

			continue;
		}

		cgrp.Valid = true;

		if (!fileIdInRange(pos - 4, cgrp.Id)) { return false; }

		if (!Ctx.Assert(pos, 0x1, Ctx.ReadFixLen(pos, 4))) { return false; }

		string cgrpSymbol = to_string(cgrp.Id);

		if (strgOffset != 0xFFFFFFFF)
		{
			uint32_t symbolIndex = Ctx.ReadFixLen(pos, 4);

			if (!symbolAt(pos - 4, symbolIndex, cgrpSymbol)) { return false; }
		}

		cgrp.FileName = TypedName(cgrpSymbol, "GROUP");

		CgrpRecords.push_back(cgrp);
	}

	// A group is dumped as <name>.bcgrp beside the archive's other output: two of
	// one symbol would overwrite one file. A group whose file is external is only
	// reported, never written, so it does not claim.
	makeNamesUnique(CgrpRecords, Files, false);

	return true;
}

bool Csar::Export(const string& archiveDir)
{
	ParseContext::ReaderScope reading(Ctx, Frame);

	path baseDir(archiveDir);

	// The .log rows this level contributed were logged as it walked; each was
	// tagged with the name of the newest frame at that moment (the last direct
	// wave-archive's, not the archive's, once any wave archive is built).
	// Replaying them here -- in the same walk order, before the same child is
	// constructed -- reproduces those tags and that order byte-for-byte, which a
	// pure parse pass could not (it has no child frames pushed).

	// The wave sound files the archive embeds directly, by file id, found from its
	// sound records and (after the walk) from the FILE table, and converted last (see
	// WaveSounds). A file whose bytes are not a wave sound file, or whose own length
	// word runs past the archive, is a notice and not converted; it never fails the
	// archive.
	enum class WaveSoundFile { WaveSound, NotAWaveSound, PastEnd };

	map<int, pair<uint8_t*, uint32_t>> archiveWaveSounds;
	map<int, WaveSoundFile> locatedWaveSounds;

	auto locateWaveSound = [&](size_t id) -> WaveSoundFile
	{
		auto known = locatedWaveSounds.find(static_cast<int>(id));

		if (known != locatedWaveSounds.end())
		{
			return known->second;
		}

		const CsarFile& file = Files[id];
		WaveSoundFile verdict = WaveSoundFile::NotAWaveSound;

		if (static_cast<uint64_t>(file.Offset) + 16 <= static_cast<uint64_t>(Length))
		{
			uint8_t* pos = Data + file.Offset;

			if (static_cast<uint32_t>(Ctx.ReadFixLen(pos, 4, false)) == 0x43575344)
			{
				pos += 8;

				uint32_t cwsdLength = Ctx.ReadFixLen(pos, 4);

				pos -= 16;

				if (static_cast<uint64_t>(file.Offset) + cwsdLength > static_cast<uint64_t>(Length))
				{
					verdict = WaveSoundFile::PastEnd;

					Ctx.Warning(pos, "wave sound file runs past the end of the archive", CwsdNotice::PastEnd);
				}
				else
				{
					verdict = WaveSoundFile::WaveSound;
					archiveWaveSounds[static_cast<int>(id)] = { pos, cwsdLength };
				}
			}
		}

		locatedWaveSounds[static_cast<int>(id)] = verdict;
		WaveSounds.Seen.insert(static_cast<int>(id));

		return verdict;
	};

	WaveSounds.Cwars = &Cwars;

	for (const CsarCseq& cseq : CseqRecords)
	{
		if (cseq.Type == 0x2202 && cseq.HasWaveSound)
		{
			WaveSounds.Names[static_cast<int>(cseq.Id)][cseq.WaveSoundIndex].push_back(cseq.WaveSoundName);
		}
	}

	// File-table words first (the newest frame is still the archive's own -- no
	// child built yet).
	for (const CsarFile& file : Files)
	{
		if (file.Is220C)
		{
			Ctx.Analyse("0x220C 0x08", file.Word220C08);
		}
	}

	for (const CsarCwar& cwar : CwarRecords)
	{
		Ctx.Analyse("Cwar 0x04", cwar.Word04);

		if (Files[cwar.Id].Internal)
		{
			uint8_t* pos = Data + Files[cwar.Id].Offset + 12;

			uint32_t cwarLength = Ctx.ReadFixLen(pos, 4);

			pos -= 16;

			path warcDir = baseDir / cwar.FileName;
			create_directories(warcDir);

			Ctx.CheckBounds(pos, cwarLength);

			string warcFile = (warcDir / (cwar.FileName + ".bcwar")).string();
			WriteFileBytes(warcFile, pos, cwarLength);

			// The .bcwar was just written from [pos, pos + cwarLength) into Csar's
			// own buffer; hand that span to the child instead of re-reading the
			// file. This Cwar lives in Csar::Cwars, freed before Csar::Data in
			// ~Csar, so borrowing (ownsData = false) is safe.
			//
			// Two INFO wave-archive records can name the same file id, and
			// storing over the earlier record's Cwar would displace it without
			// freeing it. Nothing keeps a pointer into this map past the
			// statement that looks it up (a bank resolves each sample fresh,
			// through its wave-archive index, at emit time), so free the displaced
			// object once the replacement has taken its place.
			Cwar* displaced = Cwars.ByFileId[cwar.Id];
			Cwars.ByFileId[cwar.Id] = new Cwar(warcFile, pos, cwarLength, false, Ctx);
			delete displaced;

			// Parse the model, then write the sub-files and recurse into the child
			// Cwavs, invoked back to back per file so the .bcwav dumps, the stdout
			// echoes, and every parse-phase diagnostic stay byte-identical.
			if (!Cwars.ByFileId[cwar.Id]->Parse() || !Cwars.ByFileId[cwar.Id]->Export())
			{
				return false;
			}
		}
		else
		{
			// Whether a file is internal is a property of the file the id names,
			// so every record with this id comes this way and the slot never held
			// an object: there is nothing to free here.
			Cwars.ByFileId[cwar.Id] = nullptr;
		}
	}

	for (const CsarCbnk& cbnk : CbnkRecords)
	{
		Ctx.Analyse("Cbnk 0x04", cbnk.Word04);
		Ctx.Analyse("Cbnk 0x08", cbnk.Word08);
		Ctx.Analyse("Cbnk 0x0C", cbnk.Word0C);

		// Create the bank directory unconditionally (even when the bank has no
		// data), matching the historical layout.
		path bankDir = baseDir / cbnk.FileName;
		create_directories(bankDir);

		if (Files[cbnk.Id].Internal)
		{
			uint8_t* pos = Data + Files[cbnk.Id].Offset + 12;

			uint32_t cbnkLength = Ctx.ReadFixLen(pos, 4);

			pos -= 16;

			Ctx.CheckBounds(pos, cbnkLength);

			string bankFile = (bankDir / (cbnk.FileName + ".bcbnk")).string();
			WriteFileBytes(bankFile, pos, cbnkLength);

			// The .bcbnk was just written from [pos, pos + cbnkLength) into Csar's
			// own buffer; hand that span to the child instead of re-reading the
			// file. This Cbnk is a stack local, converted and destroyed here while
			// Csar::Data is alive, so borrowing is safe.
			Cbnk bank(bankFile, pos, cbnkLength, &Cwars, Opts, Ctx);

			// Parse then emit, back to back per bank (the Cwar/Cwav/Cseq split
			// convention). Parse builds the retained model and fires every parse-phase
			// diagnostic; Export resolves live samples and writes the .sf2. Splitting
			// at that seam keeps the output stream byte-for-byte unchanged.
			if (!bank.Parse() || !bank.Export())
			{
				return false;
			}
		}
	}

	// Distinct sequence entries can share one symbol name: many INFO entries map
	// onto shared sequence banks, each beginning at its own start offset. Both the
	// .bcseq and the .mid are named from that symbol, so same-named entries would
	// compose the same output path and the later writer would silently clobber the
	// earlier entry's music (safe.bcsar maps 17 INFO entries -- 15 distinct
	// sequences -- onto one SEQ_1 name; 14 of them never reached disk). Remember
	// which seqFile path each distinct (id, startOffset) pair has claimed so a
	// later collision can be suffixed apart instead of overwriting what is
	// already on disk.
	// Keys are case-folded (FoldedName), as the wave-archive, bank and group
	// passes fold theirs: two symbols differing only in case (Bgm, bgm) would
	// otherwise share one file on Windows and macOS while Linux kept both.
	//
	// The same table is handed to every group below (Cgrp::ClaimedSeqFiles), so a
	// group-resident sequence claims its output path against these entries and
	// against the other groups': two of one symbol no longer write one file. The
	// direct pass has run its course by then, so an archive-named sequence always
	// keeps the bare name and a group's collision is the one suffixed.
	map<string, pair<uint32_t, uint32_t>> claimedSeqFiles;

	// The track mask each claimed path was converted with. The mask is part of
	// what a .mid is made from, so two entries that share name, file and start
	// offset but not their mask are not the exact duplicates the rule below
	// takes them for: the first entry's mask is kept, which keeps the rewrite
	// identical, and the difference is reported.
	map<string, uint32_t> claimedSeqMasks;

	// The voice models that give a note of length 0 its length, over this
	// archive as it stands now: every direct wave archive decoded, no group read
	// yet (a group's wave archives change Cwars, so the models go before that).
	unique_ptr<SeqVoiceModels> voiceModels;

	if (Opts.VoiceModels != nullptr)
	{
		voiceModels = Opts.VoiceModels->forArchive(*this);
	}

	for (const CsarCseq& cseq : CseqRecords)
	{
		Ctx.Analyse("Cseq 0x04", cseq.Word04);
		Ctx.Analyse("Cseq 0x08", cseq.Word08);
		Ctx.Analyse("Cseq 0x14", cseq.Word14);

		switch (cseq.Type)
		{
			case 0x2201:
			{
				Ctx.Warning(Data + cseq.WarnOffset, "Skipping external stream", "external streams skipped (audio stored in a separate file)");

				break;
			}

			case 0x2202:
			{
				// A wave sound plays from a CWSD file, which holds many of them. When the
				// archive embeds that file directly, find it here; one inside a group is
				// found by the group's walk, and one in neither is reported once the walk
				// is over. The conversion itself waits for the end of the walk (see
				// WaveSounds).
				if (cseq.Id < Files.size() && Files[cseq.Id].Internal
					&& locateWaveSound(cseq.Id) == WaveSoundFile::NotAWaveSound)
				{
					Ctx.Warning(Data + cseq.WarnOffset, "wave sound record names a file that is not a wave sound file", CwsdNotice::NotAWaveSoundFile);
				}

				break;
			}

			case 0x2203:
			{
				if (cseq.Convertible)
				{
					uint8_t* pos = Data + Files[cseq.Id].Offset + 12;

					uint32_t cseqLength = Ctx.ReadFixLen(pos, 4);

					pos -= 16;

					// The sequence is written into the directory of the bank it
					// references (created in the bank loop above).
					path bankDir = baseDir / CbnkRecords[cseq.BankIndex].FileName;

					Ctx.CheckBounds(pos, cseqLength);

					// The first entry to claim a path keeps the bare symbol name, so
					// non-colliding entries (the vast majority) and each collision
					// group's first entry stay byte-identical to before. A later entry
					// landing on a path already claimed by a DIFFERENT (id, startOffset)
					// is a genuinely distinct sequence sharing the name: suffix its
					// start offset (lowercase hex) so it keeps its own .bcseq/.mid
					// rather than overwriting the earlier one. If even that collides
					// (same name and start offset but a different file id), fall back to
					// the id, then to _2, _3, ... until the name is free (see below). A
					// repeat of the same (id,
					// startOffset) is an exact-duplicate INFO entry and is left to
					// rewrite identical bytes over the same path, exactly as before.
					// The suffix is local to this path composition: cseq.FileName and
					// the SEQ entry NamesByKindAndId holds for this id keep the bare
					// name, so group naming (Cgrp reads that entry) and log/display
					// uses are unaffected. The suffixed basename does surface in this
					// entry's own per-file notices, which is what tells the collision
					// siblings apart.
					string seqName = cseq.FileName;
					string seqFile = (bankDir / (seqName + ".bcseq")).string();

					auto claimed = claimedSeqFiles.find(FoldedName(seqFile));

					if (claimed != claimedSeqFiles.end() && claimed->second != make_pair(cseq.Id, cseq.StartOffset))
					{
						ostringstream suffixed;
						suffixed << seqName << "_0x" << hex << cseq.StartOffset;
						seqName = suffixed.str();
						seqFile = (bankDir / (seqName + ".bcseq")).string();

						claimed = claimedSeqFiles.find(FoldedName(seqFile));

						if (claimed != claimedSeqFiles.end() && claimed->second != make_pair(cseq.Id, cseq.StartOffset))
						{
							// A symbol can itself spell a suffixed name, so a name
							// still taken here gets _2, _3, ... until it is free.
							seqName += "_" + to_string(cseq.Id);
							string stem = seqName;

							for (int n = 2;; ++n)
							{
								seqFile = (bankDir / (seqName + ".bcseq")).string();
								claimed = claimedSeqFiles.find(FoldedName(seqFile));

								if (claimed == claimedSeqFiles.end() || claimed->second == make_pair(cseq.Id, cseq.StartOffset))
								{
									break;
								}

								seqName = stem + "_" + to_string(n);
							}
						}
					}

					claimedSeqFiles[FoldedName(seqFile)] = make_pair(cseq.Id, cseq.StartOffset);

					// Track 0 is kept whatever the word says: the sound starts on it,
					// later SDKs force its bit on, and no corpus sound clears it (the
					// player does the same; docs/NW4C-disasm-handoff.md, Session 8 Q1).
					uint32_t seqMask = cseq.AllocateTrackFlags | 1u;
					auto firstMask = claimedSeqMasks.find(FoldedName(seqFile));

					if (firstMask == claimedSeqMasks.end())
					{
						claimedSeqMasks[FoldedName(seqFile)] = seqMask;
					}
					else if (firstMask->second != seqMask)
					{
						Ctx.Warning(pos, "sequence entry repeats an earlier one with a different track mask; the first entry's mask is kept",
							"repeated sequence entries with a different track mask (first one's mask kept)");

						seqMask = firstMask->second;
					}

					WriteFileBytes(seqFile, pos, cseqLength);

					// The .bcseq was just written from [pos, pos + cseqLength) into
					// Csar's own buffer; hand that span to the child instead of
					// re-reading the file. This Cseq is a stack local, converted and
					// destroyed here while Csar::Data is alive, so borrowing is safe.
					// (StartOffset addresses inside the child's own span, so it is
					// unaffected by where the bytes came from.)
					Cseq seq(seqFile, pos, cseqLength, Ctx);

					// Parse the model, then walk it to the .mid, back to back per
					// file (mirrors the Cwar/Cwav split): the emit walk locates its
					// diagnostics via stored offsets, so the phase boundary stays
					// per-file and the -w positions are the true DATA-relative
					// offsets.
					SeqVoiceBinding voices;
					voices.models = voiceModels.get();
					voices.bankSlots = cseq.BankSlots;

					// A caller with no factory (caesar_core alone) passes no binding,
					// so it is told nothing about notes of length 0 (VoiceModel.hpp).
					const SeqVoiceBinding* binding = (Opts.VoiceModels != nullptr) ? &voices : nullptr;

					if (!seq.Parse() || !seq.Export(cseq.StartOffset, seqMask, binding))
					{
						return false;
					}

					CseqsFromCsar[cseq.Id] = true;
				}

				break;
			}

			default:
				break;
		}
	}

	voiceModels.reset();

	for (const CsarCgrp& cgrp : CgrpRecords)
	{
		if (!cgrp.Valid)
		{
			continue;
		}

		if (Files[cgrp.Id].Internal)
		{
			uint8_t* pos = Data + Files[cgrp.Id].Offset + 12;

			uint32_t cgrpLength = Ctx.ReadFixLen(pos, 4);

			pos -= 16;

			Ctx.CheckBounds(pos, cgrpLength);

			string grpFile = (baseDir / (cgrp.FileName + ".bcgrp")).string();
			WriteFileBytes(grpFile, pos, cgrpLength);

			// The .bcgrp was just written from [pos, pos + cgrpLength) into Csar's
			// own buffer; hand that span to the child instead of re-reading the
			// file. This Cgrp is a stack local, extracted and destroyed here while
			// Csar::Data is alive, so borrowing is safe -- and the spans it hands
			// its own Cbnk/Cseq children are windows into this same Csar::Data.
			Cgrp group(grpFile, pos, cgrpLength, &Cwars, CseqsFromCsar, NamesByKindAndId, Opts, Ctx);
			group.WaveSounds = &WaveSounds;
			group.NamesTakenByKind = &NamesTakenByKind;
			group.FallbackNames = &FallbackNames;
			group.ClaimedSeqFiles = &claimedSeqFiles;

			// Parse the group's model, then run its child-dump/recurse walk, back to
			// back (mirrors the other children): the two-loop deferral inside the
			// group is preserved, so the stdout echoes and group-path warnings fire
			// at the same points in the stream exactly as before.
			if (!group.Parse() || !group.Export())
			{
				return false;
			}
		}
		else
		{
			// The group's data is not embedded in this archive -- it lives in an
			// external sibling .bcgrp that caesar does not load yet, so the banks,
			// wave archives and sequences it references stay absent (their named
			// directories are left empty). Surface it instead of dropping silently.
			Ctx.Warning(Data + cgrp.Offset, "group " + cgrp.FileName + " lives in an external .bcgrp (not loaded)", "external group files not loaded (their banks/sequences are absent)");
		}
	}

	// A wave sound file in the FILE table that no sound record names and no group
	// listed (an unused one, often with no wave sounds at all) is still dumped and
	// converted, its wave sounds written under their index: every file the table holds
	// is looked at, and only one that says it is a wave sound file is taken.
	for (size_t id = 0; id < Files.size(); ++id)
	{
		if (Files[id].Internal)
		{
			locateWaveSound(id);
		}
	}

	// The wave sounds the archive embeds directly, last: every wave archive of the
	// archive, direct or in a group, is stored by now, so each file's waves resolve
	// against the whole table (the files inside a group were converted at the end of
	// their group's own walk, against that group's table). A file a group lists too is
	// the same physical file and is converted once, by the group; an archive copy that
	// merely has the same bytes as a group's is a different file, resolved against
	// this finished table, and is converted as well (WSD_<id>_2).
	for (const auto& entry : archiveWaveSounds)
	{
		WaveSounds.Convert(Ctx, entry.first, entry.second.first, entry.second.second, nullptr, baseDir);
	}

	// Then the wave sounds of the groups' files that their own tables could not
	// resolve, against the finished table: a wave archive only a later group stores.
	WaveSounds.Finish();

	// A wave sound whose file is in neither the archive's FILE section nor an embedded
	// group (an external file, or a group that lives in an external .bcgrp) has nothing
	// to convert; say so rather than leave it silent.
	for (const CsarCseq& cseq : CseqRecords)
	{
		if (cseq.Type == 0x2202 && WaveSounds.Seen.count(static_cast<int>(cseq.Id)) == 0)
		{
			Ctx.Warning(Data + cseq.WarnOffset, "wave sound file is not embedded in this archive", "wave sounds in files that are not embedded in this archive (not extracted)");
		}
	}

	Ctx.Dump((baseDir / (path(FileName).stem().string() + ".log")).string());

	return true;
}

void Csar::RetainSpans()
{
	Source.assign(Data, Data + Length);
}

// Reconstruct the exact source .bcsar bytes from the parsed model, the inverse of
// Parse. Positional reconstruction into a Length-sized zero buffer (the Cbnk
// pattern): the header, STRG, INFO and FILE sections are each written at their
// retained placement, every offset/length is recomputed from the laid-out content,
// and the genuinely opaque regions (the STRG lookup tree, each sub-table's record
// tails, the 0x220B block, the child blobs) are copied through as spans of Source,
// the owned copy RetainSpans took -- never of Data, the buffer Parse read. Those
// copy-throughs are the only reads of the archive's bytes; no field is re-read.
vector<uint8_t> Csar::Serialize()
{
	if (Source.size() != static_cast<size_t>(Length))
	{
		throw logic_error("Csar::Serialize needs RetainSpans() after Parse()");
	}

	vector<uint8_t> out(static_cast<size_t>(Length), 0);

	// Write the low `bytes` bytes of `value` at absolute offset `off` (little-endian
	// by default, big-endian for the ASCII magics). Offsets come from the parsed
	// model, so they are in range on any archive Parse accepted.
	auto put = [&](size_t off, uint32_t value, size_t bytes, bool littleEndian = true)
	{
		for (size_t i = 0; i < bytes; ++i)
		{
			out[off + i] = static_cast<uint8_t>(value >> ((littleEndian ? i : bytes - i - 1) * 8));
		}
	};

	// Copy a span of the owned source copy straight through (an opaque region: a
	// record tail, the STRG lookup tree, the 0x220B block, a child blob). Clamped to
	// the physical buffer so a length that runs past the archive's own end -- the
	// FILE section of an archive with external content declares exactly that --
	// copies only the in-file remainder rather than overrunning.
	auto copyThrough = [&](size_t dstOff, size_t srcOff, size_t len)
	{
		if (srcOff >= static_cast<size_t>(Length)) { return; }
		size_t n = min(len, static_cast<size_t>(Length) - srcOff);
		memcpy(out.data() + dstOff, Source.data() + srcOff, n);
	};

	// --- CSAR header (0x40; the trailing 0x38..0x3F stay zero) ---
	put(0x00, 0x43534152, 4, false);   // 'CSAR'
	put(0x04, 0xFEFF, 2);
	put(0x06, 0x40, 2);
	put(0x08, Version, 4);
	put(0x0C, DeclaredLength, 4);      // the logical size (>= physical Length when external content is referenced)
	put(0x10, 0x3, 4);                 // block count
	put(0x14, 0x2000, 4); put(0x18, StrgOffset, 4); put(0x1C, StrgLength, 4);
	put(0x20, 0x2001, 4); put(0x24, InfoOffset, 4); put(0x28, InfoLength, 4);
	put(0x2C, 0x2002, 4); put(0x30, FileOffset, 4); put(0x34, FileLength, 4);

	// --- STRG (skipped entirely when the archive has no symbol table) ---
	if (StrgOffset != 0xFFFFFFFF)
	{
		size_t so = StrgOffset;
		put(so + 0x00, 0x53545247, 4, false);   // 'STRG'
		put(so + 0x04, StrgLength, 4);
		put(so + 0x08, 0x2400, 4);
		put(so + 0x0C, StrgStringsOffset, 4);
		put(so + 0x10, 0x2401, 4);
		put(so + 0x14, StrgUnknownOffset, 4);
		put(so + 0x18, static_cast<uint32_t>(Strgs.size()), 4);   // string count

		// String-offset table + string data. Each record offset is recomputed from
		// the string's retained placement (relative to StrgOffset + 24, the base Parse
		// read it against); the bytes are written positionally at that placement, with
		// the null terminator left as the zero fill.
		for (size_t i = 0; i < Strgs.size(); ++i)
		{
			put(so + 0x1C + i * 12 + 0, 0x1F01, 4);
			put(so + 0x1C + i * 12 + 4, Strgs[i].Offset - (StrgOffset + 24), 4);
			put(so + 0x1C + i * 12 + 8, Strgs[i].Length, 4);

			memcpy(out.data() + Strgs[i].Offset, Strgs[i].String.data(), Strgs[i].String.size());
		}

		// The 0x2401 lookup tree: an unparsed region running from its start to the
		// section end. Copy it through.
		size_t lookupStart = StrgOffset + 8 + StrgUnknownOffset;
		copyThrough(lookupStart, lookupStart, (StrgOffset + StrgLength) - lookupStart);
	}

	// --- INFO ---
	size_t io = InfoOffset;
	size_t base = io + 8;
	put(io + 0, 0x494E464F, 4, false);   // 'INFO'
	put(io + 4, InfoLength, 4);

	// The seven sub-tables, each (id, retained start, record count, entry magic). The
	// record region past the entry array is copied through opaquely (records carry
	// unparsed tails); only the framing is recomputed. Player/set are two of these,
	// treated identically to the rest.
	struct Sub { uint32_t id; uint32_t start; size_t count; uint32_t magic; const vector<uint32_t>* entryOffsets; };

	// Per-sub entry offsets: the record offsets each entry points at. For the record
	// sub-tables these live on the record structs; assemble them once so the entry
	// array recompute below is uniform.
	vector<uint32_t> cseqEntry, cbnkEntry, cwarEntry, cgrpEntry, fileEntry;
	for (const CsarCseq& r : CseqRecords) { cseqEntry.push_back(r.Offset); }
	for (const CsarCbnk& r : CbnkRecords) { cbnkEntry.push_back(r.Offset); }
	for (const CsarCwar& r : CwarRecords) { cwarEntry.push_back(r.Offset); }
	for (const CsarCgrp& r : CgrpRecords) { cgrpEntry.push_back(r.Offset); }
	for (const CsarFile& f : Files)       { fileEntry.push_back(f.RecordOffset); }

	vector<Sub> subs = {
		{ 0x2100, CseqTableOffset,   CseqRecords.size(),      0x2200, &cseqEntry },
		{ 0x2101, CbnkTableOffset,   CbnkRecords.size(),      0x2206, &cbnkEntry },
		{ 0x2103, CwarTableOffset,   CwarRecords.size(),      0x2207, &cwarEntry },
		{ 0x2105, CgrpTableOffset,   CgrpRecords.size(),      0x2208, &cgrpEntry },
		{ 0x2102, PlayerTableOffset, PlayerEntryOffsets.size(), 0x2209, &PlayerEntryOffsets },
		{ 0x2104, SetTableOffset,    SetEntryOffsets.size(),  0x2204, &SetEntryOffsets },
		{ 0x2106, FileTableOffset,   Files.size(),            0x220A, &fileEntry },
	};

	// Physical layout order (by start offset). Each sub-table's content ends where
	// the next begins; the last ends at the 0x220B block, i.e. base + InfoEndOffset.
	vector<const Sub*> order;
	for (const Sub& s : subs) { order.push_back(&s); }
	sort(order.begin(), order.end(), [](const Sub* a, const Sub* b) { return a->start < b->start; });

	size_t endAbs220B = base + InfoEndOffset;

	for (size_t k = 0; k < order.size(); ++k)
	{
		const Sub& s = *order[k];
		size_t endAbs = (k + 1 < order.size()) ? order[k + 1]->start : endAbs220B;

		put(s.start, static_cast<uint32_t>(s.count), 4);   // record count

		for (size_t i = 0; i < s.count; ++i)
		{
			put(s.start + 4 + i * 8 + 0, s.magic, 4);
			put(s.start + 4 + i * 8 + 4, (*s.entryOffsets)[i] - s.start, 4);   // record offset, recomputed
		}

		// The record region: everything past the entry array up to the next
		// sub-table. Includes each record's unparsed tail and any inter-sub padding.
		size_t regStart = s.start + 4 + s.count * 8;
		if (endAbs > regStart) { copyThrough(regStart, regStart, endAbs - regStart); }
	}

	// The 0x220B trailing block (archive-wide player/counts metadata Parse never
	// walks): from InfoEndOffset to the section end, copied through.
	copyThrough(endAbs220B, endAbs220B, (io + InfoLength) - endAbs220B);

	// The 8-entry reference block, in the retained slot order, offsets recomputed.
	for (size_t i = 0; i < InfoRefIds.size(); ++i)
	{
		uint32_t id = InfoRefIds[i];
		put(base + i * 8 + 0, id, 4);

		uint32_t refOff = InfoEndOffset;   // the 0x220B marker points at the trailing block

		if (id != 0x220B)
		{
			for (const Sub& s : subs)
			{
				if (s.id == id) { refOff = s.start - static_cast<uint32_t>(base); break; }
			}
		}

		put(base + i * 8 + 4, refOff, 4);
	}

	// --- FILE ---
	put(FileOffset + 0, 0x46494C45, 4, false);   // 'FILE'
	put(FileOffset + 4, FileLength, 4);

	// Lay out the MAXIMAL (top-level) blobs only. A grouped archive lists a CGRP
	// container AND each file it holds as sibling FILE entries whose data lies inside
	// the container -- so those nested entries must NOT be copied independently; their
	// bytes come from the container copy, and their 0x220C data offset (re-pointed
	// just below) already resolves inside it. Sorting by
	// start ascending / length descending, a blob whose end does not exceed the
	// running max-end of everything before it is contained in an earlier blob (the
	// splitMaximal rule the gap scan proved); the rest tile the section and are
	// copied at their retained offsets, with the inter-blob gaps left as the zero
	// fill (the scan proved every gap byte is zero).
	vector<pair<uint32_t, uint32_t>> extents;
	for (const CsarFile& f : Files)
	{
		if (f.Internal) { extents.push_back({ f.Offset, f.Length }); }
	}
	sort(extents.begin(), extents.end(), [](const pair<uint32_t, uint32_t>& a, const pair<uint32_t, uint32_t>& b)
		{ return a.first != b.first ? a.first < b.first : a.second > b.second; });

	uint64_t runMax = 0;
	for (const auto& e : extents)
	{
		uint64_t endHere = static_cast<uint64_t>(e.first) + e.second;
		if (endHere > runMax)   // a maximal blob (an exact duplicate or a contained one does not exceed runMax)
		{
			copyThrough(e.first, e.first, e.second);
		}
		runMax = max(runMax, endHere);
	}

	// Re-point every internal 0x220C file entry's data offset + length into the
	// laid-out FILE section. For a top-level blob this points at its own copied span;
	// for a nested one it points inside the copied container -- both are the retained
	// archive offset relative to the FILE section content start (FileOffset + 8),
	// because commit 4 lays maximal blobs at their original positions (the deep
	// re-layout that would move them is the commit-5 capstone). A 0x220D location
	// record and an absent entry keep the bytes their record region carried.
	for (const CsarFile& f : Files)
	{
		if (f.Is220C && f.Internal)
		{
			put(static_cast<size_t>(f.RecordOffset) + 0x10, f.Offset - (FileOffset + 8), 4);
			put(static_cast<size_t>(f.RecordOffset) + 0x14, f.Length, 4);
		}
	}

	return out;
}
