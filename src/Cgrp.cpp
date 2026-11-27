#include "Cgrp.hpp"
#include "Cbnk.hpp"
#include "Common.hpp"
#include "Cseq.hpp"
#include "Cwar.hpp"

#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <string>
#include <vector>

using namespace std;
using namespace filesystem;

Cgrp::Cgrp(const string& fileName, uint8_t* data, streamoff length, map<int, Cwar*>* cwars, const map<int, bool>& cseqsFromCsar, const map<int, string>& namesFromCsar, const Options& opts, ParseContext& ctx) : Ctx(ctx), FileName(fileName), Cwars(cwars), CseqsFromCsar(cseqsFromCsar), NamesFromCsar(namesFromCsar), Opts(opts)
{
	Length = length;

	// Csar already holds these bytes -- the span its just-written .bcgrp was
	// serialised from -- so borrow them directly instead of re-opening the file
	// we just wrote. A zero-length span is the same degenerate condition the old
	// file-path constructor rejected on an empty re-read (RequireOpen on
	// length <= 0); preserve that error identically, and fire it before the Push
	// echo so the stdout stream stays byte-for-byte unchanged.
	Ctx.RequireOpen(true, Length, FileName);

	Data = data;

	Frame = Ctx.Push(filesystem::path(FileName).filename().string(), Data, Length);
}

Cgrp::~Cgrp()
{
	for (auto cseq : Cseqs)
	{
		delete cseq;
	}

	for (auto cbnk : Cbnks)
	{
		delete cbnk;
	}

	Ctx.Pop(Frame);

	// Data is borrowed from Csar's buffer (freed by Csar, after this stack-local
	// group and every child above); do not delete it here.
}

bool Cgrp::Parse()
{
	ParseContext::ReaderScope reading(Ctx, Frame);

	uint8_t* pos = Data;

	if (!Ctx.Assert(pos, 0x43475250, Ctx.ReadFixLen(pos, 4, false))) { return false; }
	if (!Ctx.Assert(pos, 0xFEFF, Ctx.ReadFixLen(pos, 2))) { return false; }
	if (!Ctx.Assert(pos, 0x40, Ctx.ReadFixLen(pos, 2))) { return false; }

	Version = Ctx.ReadFixLen(pos, 4);

	// The whole-file length word: used only to check against the actual span
	// length, never retained (the 0x7801 FILE-chunk length below is the retained
	// FileLength). Kept a local so the two length concepts do not collide.
	uint32_t declaredLength = Ctx.ReadFixLen(pos, 4);

	if (!Ctx.Assert<uint64_t>(pos, Length, declaredLength)) { return false; }

	uint32_t chunkCount = Ctx.ReadFixLen(pos, 4);

	uint32_t infoOffset = 0;
	uint32_t infoLength = 0;

	uint32_t fileOffset = 0;

	for (uint32_t i = 0; i < chunkCount; ++i)
	{
		uint32_t chunkId = Ctx.ReadFixLen(pos, 4);

		switch (chunkId)
		{
			case 0x7800:
				infoOffset = Ctx.ReadFixLen(pos, 4);
				infoLength = Ctx.ReadFixLen(pos, 4);

				break;

			case 0x7801:
				fileOffset = Ctx.ReadFixLen(pos, 4);
				FileLength = Ctx.ReadFixLen(pos, 4);

				break;

			case 0x7802:
				InfxOffset = Ctx.ReadFixLen(pos, 4);
				InfxLength = Ctx.ReadFixLen(pos, 4);

				break;

			default:
			{
				Ctx.Error(pos - 4, "A valid chunk type", chunkId);

				return false;
			}
		}
	}

	pos = Data + infoOffset;

	if (!Ctx.Assert(pos, 0x494E464F, Ctx.ReadFixLen(pos, 4, false))) { return false; }
	if (!Ctx.Assert<uint32_t>(pos, infoLength, Ctx.ReadFixLen(pos, 4))) { return false; }

	uint32_t fileCount = Ctx.ReadFixLen(pos, 4);

	vector<uint32_t> fileOffsets;

	for (uint32_t i = 0; i < fileCount; ++i)
	{
		if (!Ctx.Assert(pos, 0x7900, Ctx.ReadFixLen(pos, 4))) { return false; }

		fileOffsets.push_back(infoOffset + 8 + Ctx.ReadFixLen(pos, 4));
	}

	for (uint32_t i = 0; i < fileCount; ++i)
	{
		pos = Data + fileOffsets[i];

		// Each record is a fixed 16 bytes: Id, a presence marker, an offset, and a
		// length. The offset field must be consumed unconditionally -- reading it
		// only when the marker is 0x1F00 (as a short-circuiting ?: did) left pos 4
		// bytes short on any other marker, so Length picked up the offset field and
		// every following record was parsed from the wrong position. A group holding
		// an external or absent file (marker != 0x1F00) misparsed everything after it.
		CgrpFile file{};
		file.Id = Ctx.ReadFixLen(pos, 4);
		file.Marker = Ctx.ReadFixLen(pos, 4);
		uint32_t offset = Ctx.ReadFixLen(pos, 4);
		file.Present = file.Marker == 0x1F00;
		file.Offset = file.Present ? fileOffset + 8 + offset : 0;
		file.Length = Ctx.ReadFixLen(pos, 4);

		Files.push_back(file);
	}

	return true;
}

bool Cgrp::Export()
{
	ParseContext::ReaderScope reading(Ctx, Frame);

	// A group shares the archive's output directory (the folder its own dump was
	// written into); its wave-archives/banks get sub-folders there and its
	// sequences sit directly in it. Compose everything from that base instead of
	// changing the working directory.
	path baseDir = path(FileName).parent_path();

	// Resolve a group-resident file's output name. The group's own file table
	// only carries a numeric id, but the CSAR INFO section already named the same
	// file (by its shared id) -- and for banks it left an empty symbol-named
	// directory at this level. Prefer that CSAR name so the extraction fills the
	// empty directory instead of creating a numeric duplicate beside it; fall back
	// to the numeric type-prefixed name for anything the CSAR did not enumerate.
	auto nameFor = [&](uint32_t id, const string& type) -> string
	{
		auto it = NamesFromCsar.find(id);

		if (it != NamesFromCsar.end() && !it->second.empty())
		{
			return it->second;
		}

		return TypedName(to_string(id), type);
	};

	for (uint32_t i = 0; i < Files.size(); ++i)
	{
		if (!Files[i].Present)
		{
			continue;
		}

		if (CseqsFromCsar[Files[i].Id] == true)
		{
			continue;
		}

		uint8_t* pos = Data + Files[i].Offset;

		uint32_t fileId = Ctx.ReadFixLen(pos, 4, false);

		switch (fileId)
		{
			case 0x43574152:
			{
				pos += 8;

				uint32_t cwarLength = Ctx.ReadFixLen(pos, 4);

				pos -= 16;

				string name = nameFor(Files[i].Id, "WARC");

				path warcDir = baseDir / name;
				create_directories(warcDir);

				Ctx.CheckBounds(pos, cwarLength);

				string warcFile = (warcDir / (name + ".bcwar")).string();
				ofstream ofs(warcFile, ofstream::binary);
				ofs.write(reinterpret_cast<const char*>(pos), cwarLength);
				ofs.close();

				// The .bcwar was just written from [pos, pos + cwarLength) into
				// this Cgrp's buffer; hand that span to the child instead of
				// re-reading the file. Unlike the Csar path, this Cwar is stored
				// in the archive-lifetime shared Cwars map yet built from the
				// stack-local Cgrp's Data, which is freed when this Cgrp is
				// destroyed at the end of Csar's group loop -- so it must own a
				// private copy (ownsData = true), not borrow.
				//
				// The id can already be occupied -- a direct wave archive of the
				// archive, or an earlier group's -- and storing over it would
				// displace that Cwar without freeing it, leaking the object and
				// its decoded PCM. Nothing keeps a pointer into this map past the
				// statement that looks it up (a bank resolves each sample fresh,
				// positionally, at emit time), so free the displaced object once
				// the replacement has taken its place. Every object retires its
				// own parse frame, so this cannot take the group's or a sibling's
				// bounds range with it.
				Cwar* displaced = (*Cwars)[Files[i].Id];
				(*Cwars)[Files[i].Id] = new Cwar(warcFile, pos, cwarLength, true, Ctx);
				delete displaced;

				// Parse the model, then write the sub-files and recurse into the
				// child Cwavs, back to back per file (see the Csar call site) so
				// the .bcwav dumps, stdout echoes, and diagnostics stay identical.
				if (!(*Cwars)[Files[i].Id]->Parse() || !(*Cwars)[Files[i].Id]->Export())
				{
					return false;
				}

				break;
			}

			case 0x43424E4B:
			{
				pos += 8;

				uint32_t cbnkLength = Ctx.ReadFixLen(pos, 4);

				pos -= 16;

				string name = nameFor(Files[i].Id, "BANK");

				path bankDir = baseDir / name;
				create_directories(bankDir);

				Ctx.CheckBounds(pos, cbnkLength);

				string bankFile = (bankDir / (name + ".bcbnk")).string();
				ofstream ofs(bankFile, ofstream::binary);
				ofs.write(reinterpret_cast<const char*>(pos), cbnkLength);
				ofs.close();

				// The .bcbnk was just written from [pos, pos + cbnkLength) into this
				// Cgrp's buffer; hand that span to the child instead of re-reading
				// the file. Unlike the group's wave archives (copied into the
				// archive-lifetime shared Cwars map), this Cbnk lives only in
				// Cgrp::Cbnks and is freed in ~Cgrp before Cgrp::Data, so the borrow
				// is safe even though its conversion is deferred to later in this
				// same Export call.
				Cbnks.push_back(new Cbnk(bankFile, pos, cbnkLength, Cwars, Opts, Ctx));

				break;
			}

			case 0x43534551:
			{
				pos += 8;

				uint32_t cseqLength = Ctx.ReadFixLen(pos, 4);

				pos -= 16;

				string name = nameFor(Files[i].Id, "SEQ");

				Ctx.CheckBounds(pos, cseqLength);

				string seqFile = (baseDir / (name + ".bcseq")).string();
				ofstream ofs(seqFile, ofstream::binary);
				ofs.write(reinterpret_cast<const char*>(pos), cseqLength);
				ofs.close();

				// The .bcseq was just written from [pos, pos + cseqLength) into this
				// Cgrp's buffer; hand that span to the child instead of re-reading
				// the file. This Cseq lives only in Cgrp::Cseqs and is freed in
				// ~Cgrp before Cgrp::Data, so the borrow is safe even though its
				// conversion is deferred to later in this same Export call.
				Cseqs.push_back(new Cseq(seqFile, pos, cseqLength, Ctx));

				break;
			}

			case 0x43575344:
			{
				Ctx.Warning(pos - 4, "Skipping CWSD", "CWSD wave-sound blocks skipped (sound effects not extracted)");

				break;
			}

			default:
			{
				Ctx.Error(pos - 4, "A valid file type", fileId);

				return false;
			}
		}
	}

	for (uint32_t i = 0; i < Cbnks.size(); ++i)
	{
		// Parse then emit, back to back per bank (the Cseq deferred-conversion
		// convention below). Deferred to this loop exactly as the old single
		// Convert() was, so the group's per-file interleave is unchanged; the parse
		// model now survives into Export instead of living in Convert's locals.
		if (!Cbnks[i]->Parse() || !Cbnks[i]->Export())
		{
			return false;
		}
	}

	for (uint32_t i = 0; i < Cseqs.size(); ++i)
	{
		// Parse then emit, back to back per sequence (the Cwar/Cwav split
		// convention). Deferred to this second loop exactly as the old single
		// Convert() was, so the per-file interleave is unchanged; the emit walk
		// locates its diagnostics via stored offsets, so a group-resident
		// sequence's -w AT POSITION is the true DATA-relative offset.
		if (!Cseqs[i]->Parse() || !Cseqs[i]->Export())
		{
			return false;
		}
	}

	if (InfxOffset)
	{
		uint8_t* pos = Data + InfxOffset;

		Ctx.Warning(pos, "Skipping INFX chunk", "INFX metadata chunks skipped");
	}

	return true;
}
