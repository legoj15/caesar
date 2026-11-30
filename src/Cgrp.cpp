#include "Cgrp.hpp"
#include "Cbnk.hpp"
#include "Common.hpp"
#include "Cseq.hpp"
#include "Cwar.hpp"
#include "VoiceModel.hpp"

#include <algorithm>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <stdexcept>
#include <string>
#include <vector>

using namespace std;
using namespace filesystem;

Cgrp::Cgrp(const string& fileName, uint8_t* data, streamoff length, WarTable* cwars, const map<int, bool>& cseqsFromCsar, const map<pair<string, uint32_t>, string>& namesFromCsar, const Options& opts, ParseContext& ctx) : Ctx(ctx), FileName(fileName), Cwars(cwars), CseqsFromCsar(cseqsFromCsar), NamesFromCsar(namesFromCsar), Opts(opts)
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

	ChunkIds.clear();

	for (uint32_t i = 0; i < chunkCount; ++i)
	{
		uint32_t chunkId = Ctx.ReadFixLen(pos, 4);

		ChunkIds.push_back(chunkId);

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

	InfoOffset = infoOffset;
	InfoLength = infoLength;
	FileOffset = fileOffset;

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

	Files.clear();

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
		file.RecordOffset = fileOffsets[i];
		file.Id = Ctx.ReadFixLen(pos, 4);
		file.Marker = Ctx.ReadFixLen(pos, 4);
		uint32_t offset = Ctx.ReadFixLen(pos, 4);
		file.RawOffset = offset;
		file.Present = file.Marker == 0x1F00;
		file.Offset = file.Present ? fileOffset + 8 + offset : 0;
		file.Length = Ctx.ReadFixLen(pos, 4);

		Files.push_back(file);
	}

	return true;
}

bool Cgrp::RetainSpans()
{
	RawFile.clear();
	RawInfx.clear();

	auto has = [&](uint32_t id) { return find(ChunkIds.begin(), ChunkIds.end(), id) != ChunkIds.end(); };

	// The FILE section is an 8-byte header ('FILE' + its length) and then the
	// payload; only the payload is opaque, the header is rebuilt.
	if (has(0x7801))
	{
		uint64_t start = static_cast<uint64_t>(FileOffset) + 8;

		if ((FileLength < 8) || (start + (FileLength - 8) > static_cast<uint64_t>(Length)))
		{
			return false;
		}

		RawFile.assign(Data + start, Data + start + (FileLength - 8));
	}

	if (has(0x7802))
	{
		if (static_cast<uint64_t>(InfxOffset) + InfxLength > static_cast<uint64_t>(Length))
		{
			RawFile.clear();

			return false;
		}

		RawInfx.assign(Data + InfxOffset, Data + InfxOffset + InfxLength);
	}

	return true;
}

vector<uint8_t> Cgrp::Serialize() const
{
	auto has = [&](uint32_t id) { return find(ChunkIds.begin(), ChunkIds.end(), id) != ChunkIds.end(); };

	if ((has(0x7801) && (RawFile.size() + 8 != FileLength)) || (has(0x7802) && (RawInfx.size() != InfxLength)))
	{
		throw logic_error("Cgrp::Serialize needs RetainSpans() after Parse()");
	}

	vector<uint8_t> out(static_cast<size_t>(Length), 0);

	// Write the low `bytes` bytes of `value` at absolute offset `off` (little-endian
	// by default, big-endian for the ASCII magics). Held to the file's own length:
	// every offset came off the parsed file, so a write outside it means the model
	// was not a group Parse accepted.
	auto put = [&](size_t off, uint32_t value, size_t bytes, bool littleEndian = true)
	{
		if (off + bytes > out.size())
		{
			throw out_of_range("Cgrp::Serialize: a field lies outside the file");
		}

		for (size_t i = 0; i < bytes; ++i)
		{
			out[off + i] = static_cast<uint8_t>(value >> ((littleEndian ? i : bytes - i - 1) * 8));
		}
	};

	// CGRP header, then the chunk table in the order the file listed it.
	put(0x00, 0x43475250, 4, false);   // 'CGRP'
	put(0x04, 0xFEFF, 2);
	put(0x06, 0x40, 2);
	put(0x08, Version, 4);
	put(0x0C, static_cast<uint32_t>(Length), 4);
	put(0x10, static_cast<uint32_t>(ChunkIds.size()), 4);

	for (size_t i = 0; i < ChunkIds.size(); ++i)
	{
		uint32_t offset = 0;
		uint32_t length = 0;

		switch (ChunkIds[i])
		{
			case 0x7800: offset = InfoOffset; length = InfoLength; break;
			case 0x7801: offset = FileOffset; length = FileLength; break;
			case 0x7802: offset = InfxOffset; length = InfxLength; break;
		}

		put(0x14 + i * 12 + 0, ChunkIds[i], 4);
		put(0x14 + i * 12 + 4, offset, 4);
		put(0x14 + i * 12 + 8, length, 4);
	}

	// INFO: the file count, one (0x7900, offset) entry per file -- the offset is
	// relative to the first byte after the INFO header -- and then each file's
	// 16-byte record where its entry points.
	size_t io = InfoOffset;
	put(io + 0, 0x494E464F, 4, false);   // 'INFO'
	put(io + 4, InfoLength, 4);
	put(io + 8, static_cast<uint32_t>(Files.size()), 4);

	for (size_t i = 0; i < Files.size(); ++i)
	{
		put(io + 12 + i * 8 + 0, 0x7900, 4);
		put(io + 12 + i * 8 + 4, Files[i].RecordOffset - (InfoOffset + 8), 4);

		size_t rp = Files[i].RecordOffset;
		put(rp + 0, Files[i].Id, 4);
		put(rp + 4, Files[i].Marker, 4);
		put(rp + 8, Files[i].RawOffset, 4);
		put(rp + 12, Files[i].Length, 4);
	}

	// FILE: its header, then the retained payload (the embedded files and the
	// padding between them).
	if (has(0x7801))
	{
		put(FileOffset + 0, 0x46494C45, 4, false);   // 'FILE'
		put(FileOffset + 4, FileLength, 4);

		copy(RawFile.begin(), RawFile.end(), out.begin() + FileOffset + 8);
	}

	// INFX: the settled opaque span, verbatim.
	if (has(0x7802))
	{
		copy(RawInfx.begin(), RawInfx.end(), out.begin() + InfxOffset);
	}

	return out;
}

bool Cgrp::Export()
{
	ParseContext::ReaderScope reading(Ctx, Frame);

	// A group shares the archive's output directory (the folder its own dump was
	// written into); its wave-archives/banks get sub-folders there and its
	// sequences sit directly in it. Compose everything from that base instead of
	// changing the working directory.
	path baseDir = path(FileName).parent_path();

	// The wave sound files this walk finds, converted at its end (see WaveSounds).
	struct WaveSoundFile
	{
		int Id;
		uint8_t* Data;
		uint32_t Length;
	};

	vector<WaveSoundFile> waveSoundFiles;

	// Resolve a group-resident file's output name. The group's own file table
	// only carries a numeric id, but the CSAR INFO section already named the same
	// file (by its shared id) -- and for banks it left an empty symbol-named
	// directory at this level. Prefer that CSAR name so the extraction fills the
	// empty directory instead of creating a numeric duplicate beside it; fall back
	// to the numeric type-prefixed name for anything the CSAR did not enumerate.
	// The lookup is by (type, id), never id alone: the wave-archive, bank and
	// sequence tables number their files independently, so a bank record of this
	// id holding symbol 'X' must not name this group's wave archive (which would
	// write X/X.bcwar over a direct wave archive the archive itself named X).
	auto nameFor = [&](uint32_t id, const string& type) -> string
	{
		auto it = NamesFromCsar.find(make_pair(type, id));

		if (it != NamesFromCsar.end() && !it->second.empty())
		{
			return it->second;
		}

		string name = TypedName(to_string(id), type);

		// The fallback never took part in the archive's UniqueNames pass, so it
		// can be a name that pass settled on for a record of the same kind: a
		// direct wave archive whose symbol is literally "WARC_<n>" and a group's
		// unnamed wave archive of file id n both composed WARC_n/WARC_n.bcwar,
		// and the group's later write replaced the archive's. Suffix the fallback
		// apart the way UniqueNames suffixes a colliding record, against the
		// kind's settled names (folded, as that pass compares); a fallback
		// nothing shares keeps its name, so only a colliding archive changes.
		// One file id held by two groups is one file and keeps one fallback (the
		// memo below). A fallback handed out also joins the taken names, which keeps
		// the set an exact record of the kind's folders.
		const string key = type + ":" + to_string(id);

		if (FallbackNames != nullptr)
		{
			auto known = FallbackNames->find(key);

			if (known != FallbackNames->end())
			{
				return known->second;
			}
		}

		if (NamesTakenByKind != nullptr)
		{
			auto kind = NamesTakenByKind->find(type);

			if (kind != NamesTakenByKind->end())
			{
				const string bare = name;

				for (unsigned attempt = 2; kind->second.count(FoldedName(name)) != 0; ++attempt)
				{
					name = bare + "_" + to_string(attempt);
				}

				kind->second.insert(FoldedName(name));
			}
		}

		if (FallbackNames != nullptr)
		{
			(*FallbackNames)[key] = name;
		}

		return name;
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
				WriteFileBytes(warcFile, pos, cwarLength);

				// The .bcwar was just written from [pos, pos + cwarLength) into
				// this Cgrp's buffer; hand that span to the child instead of
				// re-reading the file. Unlike the Csar path, this Cwar is stored
				// in the archive-lifetime shared wave-archive table (WarTable) yet built from this
				// Cgrp's span, which is a borrowed window into Csar's buffer (the
				// stack-local Cgrp neither owns nor frees it) -- so it takes a
				// private copy (ownsData = true) rather than depend on a span of
				// the group that stored it.
				//
				// The id can already be occupied -- a direct wave archive of the
				// archive, or an earlier group's -- and storing over it would
				// displace that Cwar without freeing it, leaking the object and
				// its decoded PCM. Nothing keeps a pointer into this map past the
				// statement that looks it up (a bank resolves each sample fresh,
				// through its wave-archive index, at emit time), so free the
				// displaced object once the replacement has taken its place. Every object retires its
				// own parse frame, so this cannot take the group's or a sibling's
				// bounds range with it.
				Cwar* displaced = Cwars->ByFileId[Files[i].Id];
				Cwars->ByFileId[Files[i].Id] = new Cwar(warcFile, pos, cwarLength, true, Ctx);
				delete displaced;

				// Parse the model, then write the sub-files and recurse into the
				// child Cwavs, back to back per file (see the Csar call site) so
				// the .bcwav dumps, stdout echoes, and diagnostics stay identical.
				if (!Cwars->ByFileId[Files[i].Id]->Parse() || !Cwars->ByFileId[Files[i].Id]->Export())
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
				WriteFileBytes(bankFile, pos, cbnkLength);

				// The .bcbnk was just written from [pos, pos + cbnkLength) into this
				// Cgrp's buffer; hand that span to the child instead of re-reading
				// the file. Unlike the group's wave archives (copied into the
				// archive-lifetime shared wave-archive table (WarTable)), this Cbnk lives only in
				// Cgrp::Cbnks and is freed in ~Cgrp before Cgrp::Data, so the borrow
				// is safe even though its conversion is deferred to later in this
				// same Export call.
				// A standalone group has no wave-archive table behind it (Standalone),
				// so its banks are built without one: their sample indices are then
				// neither checked nor resolved.
				Cbnks.push_back(new Cbnk(bankFile, pos, cbnkLength, Standalone ? nullptr : Cwars, Opts, Ctx));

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

				// Claim the path against the same table the archive's own
				// sequence pass uses: a group sequence writes straight into the
				// archive's folder, so two of one symbol (their INFO records can
				// share one, and SEQ is not one of the kinds the fallback check
				// above knows) composed one path and the later write clobbered
				// the earlier's .bcseq and .mid. The first claimant keeps the bare
				// name, and the same file id met again (two groups holding one
				// file) keeps it too; a different (id, offset) is suffixed apart as
				// a direct entry is. A group converts from the top of its data, so
				// the offset half of that suffix is 0 and the file id tells two of
				// one symbol apart. A symbol can itself spell a suffixed name, so a
				// name still taken after both suffixes gets _2, _3, ... until free.
				//
				// A group's claim is compared folded, as Windows and macOS compare
				// file names. The archive's own entries keep exact keys; the two
				// never meet, because a direct sequence sits inside its bank's
				// folder, one path component deeper than a group's (TypedName keeps
				// separators out of a record's name).
				if (ClaimedSeqFiles != nullptr)
				{
					string claimKey = FoldedName(seqFile);

					auto claimed = ClaimedSeqFiles->find(claimKey);

					if (claimed != ClaimedSeqFiles->end() && claimed->second != make_pair(Files[i].Id, 0u))
					{
						name += "_0x0";
						seqFile = (baseDir / (name + ".bcseq")).string();
						claimKey = FoldedName(seqFile);

						claimed = ClaimedSeqFiles->find(claimKey);

						if (claimed != ClaimedSeqFiles->end() && claimed->second != make_pair(Files[i].Id, 0u))
						{
							name += "_" + to_string(Files[i].Id);
							string stem = name;

							for (int n = 2;; ++n)
							{
								seqFile = (baseDir / (name + ".bcseq")).string();
								claimKey = FoldedName(seqFile);
								claimed = ClaimedSeqFiles->find(claimKey);

								if (claimed == ClaimedSeqFiles->end() || claimed->second == make_pair(Files[i].Id, 0u))
								{
									break;
								}

								name = stem + "_" + to_string(n);
							}
						}
					}

					(*ClaimedSeqFiles)[claimKey] = make_pair(Files[i].Id, 0u);
				}

				WriteFileBytes(seqFile, pos, cseqLength);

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
				if (WaveSounds == nullptr)
				{
					throw logic_error("Cgrp::Export found a wave sound file in a group that was not given a CwsdSet");
				}

				// A file whose own length word names bytes this group does not hold is
				// not converted (a notice, not an archive error): only the header's 16
				// bytes and the length it declares are read, both held to the group.
				uint8_t* cwsdStart = pos - 4;

				if (static_cast<uint64_t>(Files[i].Offset) + 16 > static_cast<uint64_t>(Length))
				{
					WaveSounds->Seen.insert(static_cast<int>(Files[i].Id));
					Ctx.Warning(cwsdStart, "wave sound file runs past the end of its group", CwsdNotice::PastEnd);

					break;
				}

				pos += 8;

				uint32_t cwsdLength = Ctx.ReadFixLen(pos, 4);

				pos -= 16;

				if (static_cast<uint64_t>(Files[i].Offset) + cwsdLength > static_cast<uint64_t>(Length))
				{
					WaveSounds->Seen.insert(static_cast<int>(Files[i].Id));
					Ctx.Warning(cwsdStart, "wave sound file runs past the end of its group", CwsdNotice::PastEnd);

					break;
				}

				// Converted once this group's table is complete (after its banks and
				// sequences, below): its wave archives are stored by then, and it
				// resolves against them. The span is a window into this group's buffer,
				// which is Csar's own.
				waveSoundFiles.push_back({ static_cast<int>(Files[i].Id), pos, cwsdLength });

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
		if (!Cbnks[i]->Parse())
		{
			return false;
		}

		if (Standalone)
		{
			// The bank is a valid file, written out above. One that names samples
			// cannot be converted, for want of the archive's wave-archive table (see
			// the member); one that names none looks nothing up and is converted.
			if (size_t samples = Cbnks[i]->NamedSampleCount())
			{
				Ctx.Warning(Cbnks[i]->Data, "bank " + path(Cbnks[i]->FileName).filename().string() + " not converted: it names " + to_string(samples)
					+ " sample(s) by index into its archive's wave-archive table, which a standalone group does not carry",
					"banks not converted (they name samples in their archive's wave-archive table, which a standalone group does not carry)");

				continue;
			}

			Cbnks[i]->Cwars = Cwars;
		}

		if (!Cbnks[i]->Export())
		{
			return false;
		}
	}

	// No INFO entry names the bank of a sequence that is here (the ones that
	// have one were converted by the archive), so no voice model can measure its
	// notes of length 0; when the caller has models, Export says so.
	SeqVoiceBinding noBank;
	const SeqVoiceBinding* voices = (Opts.VoiceModels != nullptr) ? &noBank : nullptr;

	for (uint32_t i = 0; i < Cseqs.size(); ++i)
	{
		// Parse then emit, back to back per sequence (the Cwar/Cwav split
		// convention). Deferred to this second loop exactly as the old single
		// Convert() was, so the per-file interleave is unchanged; the emit walk
		// locates its diagnostics via stored offsets, so a group-resident
		// sequence's -w AT POSITION is the true DATA-relative offset.
		if (!Cseqs[i]->Parse() || !Cseqs[i]->Export(0, 0xFFFF, voices))
		{
			return false;
		}
	}

	// The group's wave sound files, last: its wave archives are stored over the
	// archive's table by now, so each file resolves against this group's own copies
	// (a later group storing another copy under the same file id cannot take them).
	for (const WaveSoundFile& file : waveSoundFiles)
	{
		WaveSounds->Convert(Ctx, file.Id, file.Data, file.Length, Data, baseDir);
	}

	if (InfxOffset)
	{
		uint8_t* pos = Data + InfxOffset;

		Ctx.Warning(pos, "Skipping INFX chunk", "INFX metadata chunks skipped");
	}

	return true;
}
