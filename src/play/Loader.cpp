#include "CaesarPlay.hpp"

#include "Cbnk.hpp"
#include "Common.hpp"
#include "Cseq.hpp"
#include "Csar.hpp"
#include "Cwar.hpp"
#include "Cwav.hpp"
#include "Options.hpp"

#include <exception>
#include <iostream>
#include <sstream>
#include <string>
#include <vector>

using namespace std;

namespace play
{
	namespace
	{
		// The Csar/Cwar/Cwav/Cbnk/Cseq constructors echo the file name they parse
		// (ParseContext::Push writes it to cout). For the player that is noise, so
		// redirect cout into a throwaway sink for the duration of a load. A real
		// ostringstream sink (not a null rdbuf) is used deliberately: a null buffer
		// would set cout's failbit and swallow every later line. Restored on scope
		// exit even if a bounds check throws (mirrors caesar-roundtrip's guard).
		struct CoutSilencer
		{
			streambuf* saved;
			ostringstream sink;
			CoutSilencer() : saved(cout.rdbuf()) { cout.rdbuf(sink.rdbuf()); }
			~CoutSilencer() { cout.rdbuf(saved); cout.clear(); }
			CoutSilencer(const CoutSilencer&) = delete;
			CoutSilencer& operator=(const CoutSilencer&) = delete;
		};

		// What a borrowed archive's bank parses add to that: cerr is silenced too
		// (a parse error prints there before it throws), and both streams get back
		// the formatting they had, which an error block changes for good (hex,
		// zero fill, upper case) and the owner's later output would inherit.
		struct StreamGuard
		{
			ostream& stream;
			streambuf* saved;
			ios_base::fmtflags flags;
			char fill;
			streamsize precision;
			streamsize width;
			ostringstream sink;

			StreamGuard(ostream& s, bool silence)
				: stream(s), saved(s.rdbuf()), flags(s.flags()), fill(s.fill()), precision(s.precision()), width(s.width())
			{
				if (silence)
				{
					s.rdbuf(sink.rdbuf());
				}
			}

			~StreamGuard()
			{
				stream.rdbuf(saved);
				stream.clear();
				stream.flags(flags);
				stream.fill(fill);
				stream.precision(precision);
				stream.width(width);
			}

			StreamGuard(const StreamGuard&) = delete;
			StreamGuard& operator=(const StreamGuard&) = delete;
		};

		// The silence a bank parse runs in: cout always (see CoutSilencer), and for a
		// borrowed archive cerr as well, with both streams' formatting put back.
		struct BankParseSilence
		{
			unique_ptr<StreamGuard> out;
			unique_ptr<StreamGuard> err;
			CoutSilencer hush;

			explicit BankParseSilence(bool quiet)
				: out(quiet ? make_unique<StreamGuard>(cout, false) : nullptr),
				  err(quiet ? make_unique<StreamGuard>(cerr, true) : nullptr)
			{
			}
		};

		// Locate an internal child blob the way Csar::Export does: the file record's
		// data span begins 16 bytes before its length word, which sits at
		// Files[id].Offset + 12. Reads (and bounds-checks) that length off the live
		// archive buffer, then returns the borrowed [data, data+length) span.
		bool locateChild(Csar& csar, uint32_t fileId, uint8_t*& outData, uint32_t& outLen)
		{
			if (fileId >= csar.Files.size() || !csar.Files[fileId].Internal)
			{
				return false;
			}

			// The archive is the one reading its own buffer here, as in Csar::Export.
			ParseContext::ReaderScope reading(csar.Ctx, csar.Frame);

			uint8_t* pos = csar.Data + csar.Files[fileId].Offset + 12;
			uint32_t length = static_cast<uint32_t>(csar.Ctx.ReadFixLen(pos, 4));
			pos -= 16;

			csar.Ctx.CheckBounds(pos, length);

			outData = pos;
			outLen = length;

			return true;
		}
	}

	LoadedArchive::LoadedArchive() = default;

	// Destruction order (reverse member order): seq -> bank -> csar -> ctx.
	// Every object removes its own ParseContext frame by id, so the frame list
	// stays balanced whatever the order; this order keeps the borrowed buffers
	// valid (the sequence and bank, which parse spans of the Csar's buffer,
	// release before ~Csar frees it) and tears the ParseContext -- referenced by
	// every object above -- down last of all.
	LoadedArchive::~LoadedArchive() = default;

	unique_ptr<LoadedArchive> loadArchive(const string& path)
	{
		auto arch = make_unique<LoadedArchive>();
		arch->ctx = make_unique<ParseContext>();

		try
		{
			CoutSilencer hush;

			Options opts;
			arch->ownedCsar = make_unique<Csar>(path.c_str(), opts, *arch->ctx);
			arch->csar = arch->ownedCsar.get();

			if (!arch->csar->Parse())
			{
				cerr << "caesar-play: failed to parse archive: " << path << "\n";
				return nullptr;
			}

			Csar& csar = *arch->csar;

			// Construct + parse every wave archive into Csar::Cwars, decoding its
			// samples in memory. This mirrors Csar::Export's Cwar loop exactly
			// minus the disk writes: an absent (external) entry is still recorded as
			// a null slot (Cbnk resolves a sample's wave archive through the record
			// order Csar::Parse stored, and the slot for an external record must
			// still exist to be told apart from an index past the table). The child
			// Cwavs are then constructed and Parse()d -- Parse decodes the PCM into
			// Cwav::Channels and sets Converted -- but never ExportWav()'d.
			for (const CsarCwar& cwar : csar.CwarRecords)
			{
				uint8_t* data = nullptr;
				uint32_t length = 0;

				if (!locateChild(csar, cwar.Id, data, length))
				{
					csar.Cwars.ByFileId[cwar.Id] = nullptr;
					continue;
				}

				// Two wave-archive records can name one file id. Storing over the
				// earlier record's Cwar would leak it, so free what the store
				// displaces; nothing holds a pointer into this map yet (no bank is
				// built and no voice resolved until the load is done). (Whether a
				// file can be located depends on the id alone, so the branch above
				// never displaces anything.)
				Cwar* displaced = csar.Cwars.ByFileId[cwar.Id];
				Cwar* war = new Cwar(cwar.FileName + ".bcwar", data, length, false, *arch->ctx);
				csar.Cwars.ByFileId[cwar.Id] = war;
				delete displaced;

				if (!war->Parse())
				{
					cerr << "caesar-play: failed to parse wave archive " << cwar.FileName << "\n";
					return nullptr;
				}

				// Decode each sub-file the way Cwar::Export does, without writing a
				// .bcwav: the record's span into the war's own buffer, bounds-checked,
				// handed to a borrowed Cwav that decodes in Parse().
				for (size_t j = 0; j < war->CwavRecords.size(); ++j)
				{
					uint8_t* cwavData = war->Data + war->CwavRecords[j].Offset;
					uint32_t cwavLen = war->CwavRecords[j].Length;

					// The wave archive is checking its own record, as in Cwar::Export.
					{
						ParseContext::ReaderScope reading(*arch->ctx, war->Frame);

						arch->ctx->CheckBounds(cwavData, cwavLen);
					}

					string cwavName = cwar.FileName + "/" + to_string(j) + ".bcwav";
					Cwav* wav = new Cwav(cwavName, cwavData, cwavLen, *arch->ctx);
					war->Cwavs.push_back(wav);

					if (!wav->Parse())
					{
						cerr << "caesar-play: failed to decode sample " << j << " of " << cwar.FileName << "\n";
						return nullptr;
					}
				}
			}
		}
		catch (const exception& e)
		{
			cerr << "caesar-play: error loading " << path << ": " << e.what() << "\n";
			return nullptr;
		}

		return arch;
	}

	unique_ptr<LoadedArchive> borrowArchive(Csar& csar)
	{
		auto arch = make_unique<LoadedArchive>();
		arch->ctx = make_unique<ParseContext>();
		arch->csar = &csar;
		arch->quiet = true;
		arch->switchBanks.resize(csar.CbnkRecords.size());

		return arch;
	}

	vector<SequenceInfo> listSequences(const Csar& csar)
	{
		vector<SequenceInfo> out;

		for (size_t r = 0; r < csar.CseqRecords.size(); ++r)
		{
			const CsarCseq& rec = csar.CseqRecords[r];

			if (rec.Type != 0x2203 || !rec.Convertible)
			{
				continue;
			}

			SequenceInfo info;
			info.index = static_cast<uint32_t>(out.size());
			info.name = rec.FileName;
			info.bankIndex = rec.BankIndex;
			info.bankSlots = rec.BankSlots;
			info.startOffset = rec.StartOffset;
			info.allocMask = rec.AllocateTrackFlags;
			info.recordIndex = static_cast<uint32_t>(r);
			info.volume = rec.Volume;

			out.push_back(info);
		}

		return out;
	}

	bool resolveSequence(LoadedArchive& arch, const SequenceInfo& info)
	{
		Csar& csar = *arch.csar;

		if (info.bankIndex >= csar.CbnkRecords.size())
		{
			cerr << "caesar-play: sequence '" << info.name << "' references bank index "
				<< info.bankIndex << " which does not exist\n";
			return false;
		}

		try
		{
			CoutSilencer hush;

			// The bank the sequence binds to. Built once here (Csar::Export builds a
			// fresh stack-local Cbnk per bank); its samples resolve live against the
			// already-decoded Cwars, so no .wav is re-read from disk.
			const CsarCbnk& bankRec = csar.CbnkRecords[info.bankIndex];
			uint8_t* bankData = nullptr;
			uint32_t bankLen = 0;

			if (!locateChild(csar, bankRec.Id, bankData, bankLen))
			{
				cerr << "caesar-play: bank '" << bankRec.FileName << "' has no in-archive data\n";
				return false;
			}

			arch.bank = make_unique<Cbnk>(bankRec.FileName + ".bcbnk", bankData, bankLen, &csar.Cwars, csar.Opts, *arch.ctx);

			if (!arch.bank->Parse())
			{
				cerr << "caesar-play: failed to parse bank '" << bankRec.FileName << "'\n";
				return false;
			}

			// The sequence's own .bcseq span.
			const CsarCseq& seqRec = csar.CseqRecords[info.recordIndex];
			uint8_t* seqData = nullptr;
			uint32_t seqLen = 0;

			if (!locateChild(csar, seqRec.Id, seqData, seqLen))
			{
				cerr << "caesar-play: sequence '" << info.name << "' has no in-archive data\n";
				return false;
			}

			arch.seq = make_unique<Cseq>(seqRec.FileName + ".bcseq", seqData, seqLen, *arch.ctx);

			if (!arch.seq->Parse())
			{
				cerr << "caesar-play: failed to parse sequence '" << info.name << "'\n";
				return false;
			}

			arch.startOffset = info.startOffset;
			arch.allocMask = info.allocMask;
			arch.bankIndex = info.bankIndex;
			arch.bankSlots = info.bankSlots;
			arch.seqVolume = info.volume;
			arch.switchBanks.resize(csar.CbnkRecords.size());
		}
		catch (const exception& e)
		{
			cerr << "caesar-play: error resolving sequence '" << info.name << "': " << e.what() << "\n";
			return false;
		}

		return true;
	}

	void releaseSequence(LoadedArchive& arch)
	{
		// Reverse of the build order: the switch banks (built last, on demand), then the
		// sequence, then its bank (both built by resolveSequence, bank first). Each
		// object removes its own ParseContext frame, so the order is a convention
		// rather than a requirement.
		arch.switchBanks.clear();
		arch.bankSlots.clear();
		arch.seq.reset();
		arch.bank.reset();

		// Every parse appends analysis rows to the shared context's Log. Nothing in the
		// player reads them, and a run over many sequences would grow it without bound.
		arch.ctx->Log.clear();
	}

	Cbnk* getBank(LoadedArchive& arch, uint32_t bankIndex, DropReason* why)
	{
		if (why)
		{
			*why = DropReason::None;
		}

		// The sequence's own default bank is already built (resolveSequence). With no
		// sequence resolved (--zones) there is none, so every bank is built on demand.
		if (arch.bank && bankIndex == arch.bankIndex)
		{
			return arch.bank.get();
		}

		Csar& csar = *arch.csar;

		if (bankIndex >= csar.CbnkRecords.size())
		{
			if (why)
			{
				*why = DropReason::BankIndexRange;
			}

			return nullptr;
		}

		if (bankIndex >= arch.switchBanks.size())
		{
			arch.switchBanks.resize(csar.CbnkRecords.size());
		}

		// The vector is not resized again below, so this reference stays valid.
		LoadedArchive::SwitchBank& slot = arch.switchBanks[bankIndex];

		// Already built.
		if (slot.bank)
		{
			return slot.bank.get();
		}

		// A failure is cached too: a bank that is external or does not parse gives the
		// same answer on every later note, so it is located and parsed only once.
		auto fail = [&](DropReason reason) -> Cbnk*
		{
			slot.failed = reason;

			if (why)
			{
				*why = reason;
			}

			return nullptr;
		};

		if (slot.failed != DropReason::None)
		{
			return fail(slot.failed);
		}

		try
		{
			BankParseSilence hush(arch.quiet);

			const CsarCbnk& bankRec = csar.CbnkRecords[bankIndex];
			uint8_t* bankData = nullptr;
			uint32_t bankLen = 0;

			if (!locateChild(csar, bankRec.Id, bankData, bankLen))
			{
				return fail(DropReason::BankExternal);   // external bank: no in-archive data
			}

			auto bank = make_unique<Cbnk>(bankRec.FileName + ".bcbnk", bankData, bankLen, &csar.Cwars, csar.Opts, *arch.ctx);

			if (!bank->Parse())
			{
				return fail(DropReason::BankParseFailed);
			}

			slot.bank = std::move(bank);

			// Nothing reads the analysis rows a parse appends, and a borrowed
			// archive's context lives as long as the conversion of its archive.
			arch.ctx->Log.clear();

			return slot.bank.get();
		}
		catch (const exception&)
		{
			return fail(DropReason::BankParseFailed);   // a malformed switch target must not abort the render
		}
	}
}
