// caesar-roundtrip — a DEVELOPMENT tool, never shipped in a release.
//
// caesar_core's first external consumer. Two jobs, both for the stage-1
// byte-identical round-trip milestone (docs/HISTORY.md, "Suite stage 1"):
//
//   1. The round-trip VERIFY (default mode). Parses a .bcsar, walks every embedded
//      child (BCSEQ, BCBNK, BCWAR, BCWAV -- the waves inside each wave archive
//      included -- BCWSD and BCGRP) plus the container itself, COPIES each source span
//      out, and re-serialises it from the parsed model. The compare is always
//      against that saved copy, and the re-serialisation is made honest by
//      POISONING: the child is parsed over a private copy of its bytes, the model
//      takes the owned spans its Serialize needs, the copy is then overwritten with
//      its own complement, and only then does Serialize run. A Serialize that
//      secretly reads the buffer it was parsed from gets the poison and mismatches.
//      The BCSAR container is the archive buffer itself, so it is verified last.
//      Every format is a deep one: there is no opaque child left. Exit contract
//      mirrors ab-verify: 0 all-match, 1 mismatch, 2 harness error.
//
//   2. Two one-time corpus SCANS that gate stage-1 commits 1 and 4:
//        --scan-varlen : are all VarLen-typed CSEQ args canonically encoded?
//                        (commit 1: canonical-only -> emit canonical, no model
//                        change; else CseqCmd needs a raw-length field.)
//        --scan-gaps   : are the FILE-section inter-blob / section-boundary /
//                        CGRP inter-file gap bytes always zero? (commit 4:
//                        reproduce-by-rule vs opaque gap-spans per site.)
//        --scan-cwsd   : what do the wave sound files (BCWSD) hold -- flag words, note
//                        events, note infos? One line per file and per wave sound
//                        (#6: the exporter's rendering rules are settled against it).
//
// Read-only: it calls Parse() (which does no I/O and creates no directories),
// never Extract()/Export(). The archive bytes stay in memory for the whole run.

#include "Cbnk.hpp"
#include "Cgrp.hpp"
#include "Common.hpp"
#include "Cseq.hpp"
#include "Csar.hpp"
#include "Cwar.hpp"
#include "Cwav.hpp"
#include "Cwsd.hpp"
#include "Options.hpp"

#include <algorithm>
#include <cstdint>
#include <iostream>
#include <map>
#include <memory>
#include <optional>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <vector>

using namespace std;

namespace
{
	// Exit contract, mirrored from ab-verify. 2 is the "did not verify anything"
	// value and must never be mistaken for a pass.
	constexpr int ExitAllMatch = 0;
	constexpr int ExitMismatch = 1;
	constexpr int ExitHarness  = 2;

	// Big-endian file magics (read the same way the parsers read them).
	constexpr uint32_t MagicCseq = 0x43534551; // "CSEQ"
	constexpr uint32_t MagicCbnk = 0x43424E4B; // "CBNK"
	constexpr uint32_t MagicCwar = 0x43574152; // "CWAR"
	constexpr uint32_t MagicCwav = 0x43574156; // "CWAV"
	constexpr uint32_t MagicCwsd = 0x43575344; // "CWSD"
	constexpr uint32_t MagicCgrp = 0x43475250; // "CGRP"

	// A silence guard for cout: the Csar/Cgrp/Cseq constructors echo the file
	// name (ParseContext::Push), which is noise for a read-only analyzer. Redirect
	// cout into a throwaway sink for the duration of a parse; restored on scope
	// exit even if a CheckBounds throws. A real sink (not a null rdbuf) is used
	// deliberately: a null buffer would set cout's failbit and silently swallow
	// every report line written after the guard is gone.
	struct CoutSilencer
	{
		streambuf* saved;
		ostringstream sink;
		CoutSilencer() : saved(cout.rdbuf()) { cout.rdbuf(sink.rdbuf()); }
		~CoutSilencer() { cout.rdbuf(saved); cout.clear(); }
		CoutSilencer(const CoutSilencer&) = delete;
		CoutSilencer& operator=(const CoutSilencer&) = delete;
	};

	// Harness-error carrier: any structural surprise (a bounds overrun, a broken
	// invariant in the scanner's own replay) aborts the current archive as an
	// exit-2 rather than being silently absorbed.
	struct HarnessError
	{
		string message;
	};

	// Bounds-checked little/big-endian 32-bit reads against the loaded archive.
	// A malformed/truncated blob offset must surface as a harness error, not a
	// read past the buffer.
	uint32_t readU32(const uint8_t* base, const uint8_t* end, const uint8_t* at, bool bigEndian)
	{
		if (at < base || at + 4 > end)
		{
			throw HarnessError{ "read past end of archive buffer" };
		}

		uint32_t v = 0;
		for (int i = 0; i < 4; ++i)
		{
			v |= static_cast<uint32_t>(at[i]) << ((bigEndian ? 3 - i : i) * 8);
		}
		return v;
	}

	// Whether the `length` bytes starting at `data` all lie inside the loaded
	// archive. A child's length is the word in its own header, so a damaged file
	// can name bytes the archive does not hold; copying or parsing that span
	// would read past the buffer. The remaining size is compared, never
	// data + length, so a length near 2^32 cannot wrap or form a pointer past
	// the allocation.
	bool spanInArchive(const Csar& csar, const uint8_t* data, uint32_t length)
	{
		const uint8_t* base = csar.Data;
		const uint8_t* end  = csar.Data + csar.Length;

		return (data >= base) && (data <= end) && (static_cast<size_t>(end - data) >= length);
	}

	string formatForMagic(uint32_t magic)
	{
		switch (magic)
		{
			case MagicCseq: return "BCSEQ";
			case MagicCbnk: return "BCBNK";
			case MagicCwar: return "BCWAR";
			case MagicCwav: return "BCWAV";
			case MagicCwsd: return "BCWSD";
			case MagicCgrp: return "BCGRP";
			default:        return "unknown";
		}
	}

	// One embedded child file, located as a span into the (still-live) archive
	// buffer. The gap/verify walks copy from Data; the offset is archive-relative
	// for reporting.
	struct Embedded
	{
		string   format;
		string   container; // "CSAR" or "CGRP:<id>"
		uint8_t* data;      // into Csar::Data
		uint32_t length;    // the blob's own header length (word at +0x0C)
		uint32_t archiveOffset;
	};

	// The waves inside one wave archive: each CWAV file its INFO table names, located
	// as a span into the archive buffer (the wave archive's own archive offset plus
	// the record's span-relative one) and de-duplicated by archive offset like every
	// other child, except a sum past 32 bits, which is kept so it reports damaged. Length is the table record's, which is exactly what Cwar::Export
	// dumps as the wave's own file. A wave whose record runs past the archive is still
	// listed, so verifying it reports it as damaged rather than silently leaving it
	// out. A wave archive that does not parse leaves its waves unenumerated: the
	// archive itself is reported when it is verified.
	void collectWaves(Csar& csar, vector<Embedded>& out, set<uint32_t>& seen, uint8_t* blob, uint32_t length, uint32_t archiveOffset)
	{
		if (!spanInArchive(csar, blob, length))
		{
			return;
		}

		try
		{
			CoutSilencer hush;
			Cwar war("<scan-war>", blob, length, false, csar.Ctx);

			if (!war.Parse())
			{
				return;
			}

			// A wave lies inside the wave archive's FILE payload. Cwar lifts each
			// record in 32 bits, so a damaged offset word can wrap back into the
			// archive's own header (even onto its own, already-seen offset); a record
			// outside the payload is reported as damage, never dedup'd or skipped.
			uint64_t payloadStart = static_cast<uint64_t>(war.FileSpanOffset) + 8;
			uint64_t payloadEnd   = min<uint64_t>(static_cast<uint64_t>(war.FileSpanOffset) + war.FileSpanLength, length);

			for (const CwarCwav& record : war.CwavRecords)
			{
				if (record.Offset < payloadStart || static_cast<uint64_t>(record.Offset) + record.Length > payloadEnd)
				{
					out.push_back({ "BCWAV", "CWAR:" + to_string(archiveOffset), csar.Data + csar.Length, record.Length ? record.Length : 1, archiveOffset });
					continue;
				}

				uint64_t waveOffset = static_cast<uint64_t>(archiveOffset) + record.Offset;

				// A sum past 32 bits is a damaged record: keep it (it reports DAMAGED) rather
				// than letting its truncated key alias another unit's.
				if (waveOffset <= UINT32_MAX && !seen.insert(static_cast<uint32_t>(waveOffset)).second)
				{
					continue;
				}

				uint64_t at = min<uint64_t>(waveOffset, static_cast<uint64_t>(csar.Length));

				out.push_back({ "BCWAV", "CWAR:" + to_string(archiveOffset), csar.Data + at, record.Length, static_cast<uint32_t>(at) });
			}
		}
		catch (const exception&)
		{
			// A damaged wave archive: its waves stay unenumerated.
		}
	}

	// Enumerate every embedded child, de-duplicated by archive offset: the CSAR
	// FILE-section internal blobs, and (recursively) the files inside every
	// embedded CGRP. Length is the blob's self-declared header length at +0x0C —
	// exactly what Csar/Cgrp Export copy out — so a span here is byte-for-byte the
	// extracted child file.
	//
	// The dedup matters: in grouped archives (GardenSound, Mario Kart 7's
	// ctr_dash) a CGRP container blob physically holds its CBNK/CSEQ/CWAR, and
	// those contained files ALSO appear as their own top-level FILE entries whose
	// data offset points inside the container. So a nested file is reached twice —
	// once as a top-level entry, once through the group's file table — and both
	// resolve to the SAME archive offset. Keying on that offset scans each
	// physical file exactly once. (A CGRP file offset is group-relative, so its
	// archive offset is the group blob's own offset plus it.)
	vector<Embedded> collectEmbedded(Csar& csar)
	{
		vector<Embedded> out;
		set<uint32_t> seen;
		const uint8_t* base = csar.Data;
		const uint8_t* end  = csar.Data + csar.Length;

		for (const CsarFile& file : csar.Files)
		{
			if (!file.Internal || !seen.insert(file.Offset).second)
			{
				continue;
			}

			uint8_t* blob = csar.Data + file.Offset;
			uint32_t magic = readU32(base, end, blob, true);
			uint32_t len   = readU32(base, end, blob + 12, false);

			out.push_back({ formatForMagic(magic), "CSAR", blob, len, file.Offset });

			if (magic == MagicCwar)
			{
				collectWaves(csar, out, seen, blob, len, file.Offset);
			}

			if (magic != MagicCgrp)
			{
				continue;
			}

			// The group's reader holds its reads to the length the group declares, so
			// a length that runs past the archive would let it follow an offset into
			// memory the archive does not own. Its files stay unenumerated; the group
			// itself, listed above, is reported as damaged when it is verified.
			if (!spanInArchive(csar, blob, len))
			{
				continue;
			}

			// Recurse into the group's own file table via caesar_core. Scoped so
			// the group's diagnostic frame is popped before the next iteration.
			try
			{
				CoutSilencer hush;
				WarTable noCwars;
				map<int, bool> noSeqs;
				map<pair<string, uint32_t>, string> noNames;
				Cgrp group("<scan-group>", blob, len, &noCwars, noSeqs, noNames, csar.Opts, csar.Ctx);

				if (!group.Parse())
				{
					continue; // a group header that fails to parse: leave its files unenumerated
				}

				for (const CgrpFile& gf : group.Files)
				{
					if (!gf.Present)
					{
						continue;
					}

					// The record's offset is relative to the group's FILE body; lift
					// it to an archive offset so the dedup collapses it against the
					// same file's top-level FILE entry. Summed here in 64 bits from
					// the raw word (gf.Offset is Cgrp's own 32-bit sum, which wraps).
					uint64_t inGroup   = static_cast<uint64_t>(group.FileOffset) + 8 + gf.RawOffset;
					uint64_t archOff64 = static_cast<uint64_t>(file.Offset) + inGroup;
					uint64_t at = min<uint64_t>(archOff64, static_cast<uint64_t>(csar.Length));

					// A record whose file does not lie inside its own group, or whose
					// header is not inside the archive, is a damaged group. It is
					// reported as a BCGRP unit with no readable bytes (a span at the
					// archive's end), so it holds the exit, instead of dedup'ing a
					// wrapped key, verifying some other child in its place, or letting
					// the header read throw away the group's other files.
					if (inGroup + gf.Length > len || archOff64 > UINT32_MAX || csar.Length - at < 16)
					{
						out.push_back({ "BCGRP", "CGRP:" + to_string(gf.Id), csar.Data + csar.Length, 16, static_cast<uint32_t>(at) });
						continue;
					}

					uint32_t archOff = static_cast<uint32_t>(archOff64);
					if (!seen.insert(archOff).second)
					{
						continue;
					}

					uint8_t* gblob = csar.Data + archOff;
					uint32_t gmagic = readU32(base, end, gblob, true);
					uint32_t glen   = readU32(base, end, gblob + 12, false);

					out.push_back({ formatForMagic(gmagic), "CGRP:" + to_string(gf.Id), gblob, glen, archOff });

					if (gmagic == MagicCwar)
					{
						collectWaves(csar, out, seen, gblob, glen, archOff);
					}
				}
			}
			catch (const HarnessError&)
			{
				// A malformed group blob: skip it rather than abort the archive.
				// (The verify/scan of the top-level container still proceeds.)
			}
		}

		return out;
	}

	// -----------------------------------------------------------------------
	// VERIFY (default mode)
	// -----------------------------------------------------------------------

	// Overwrite a buffer with its own bitwise complement. Every byte then differs from
	// the original, so a Serialize that reads the buffer its object was parsed from,
	// instead of the model, cannot reproduce the source: there is no position where a
	// read could still land on the right byte.
	void poisonBuffer(uint8_t* data, size_t length)
	{
		for (size_t i = 0; i < length; ++i)
		{
			data[i] = static_cast<uint8_t>(~data[i]);
		}
	}

	// The formats whose every present child must match for exit 0: each re-serialises
	// from its parsed model. A format outside this list could be skipped without
	// holding an archive short of a pass; none is left (BCWSD was the last opaque one).
	// A child whose magic is none of the known formats counts here too: no real
	// archive holds one (the corpus has none), so it is damage, such as a FILE or
	// group record pointing at the wrong bytes, and must hold the exit rather
	// than read as an informational opaque skip.
	bool isDeepFormat(const string& format)
	{
		return format == "BCSEQ" || format == "BCBNK" || format == "BCSAR"
			|| format == "BCWAR" || format == "BCWAV" || format == "BCGRP"
			|| format == "BCWSD" || format == "unknown";
	}

	// The serializer seam. Returns the re-serialised bytes for a format that has a
	// Serialize(), else nullopt (SKIPPED). Every format serialises; a new format
	// flips from SKIPPED to verified by one more branch here.
	//
	// Order inside every branch is the proof: parse the model, take the owned spans
	// its Serialize reads (RetainSpans; BCSEQ holds none, and BCBNK's only copies are
	// the unread gap runs its Parse already takes), POISON the buffer it was parsed from, and only
	// then Serialize. `data` is overwritten in place, so the caller hands a private copy
	// for every child, and the BCSAR container -- whose buffer is the archive's own --
	// is verified last. `poison` off is the control the self-test uses; `poisoned` says
	// whether the overwrite happened.
	//
	// The ctor/Parse read the span and never mutate it; the cast hands the buffer to
	// the reader, which types Data as mutable. Parse's name echo is hushed. A parse
	// failure is a genuine SKIP: caesar itself could not read the file, so there is
	// nothing faithful to re-serialise. A lone bank has no wave-archive table (null:
	// Parse then skips the index check) and Opts are Export-only, so default Options
	// suffice; a group gets an empty table.
	optional<vector<uint8_t>> trySerialize(const string& format, uint8_t* data, uint32_t length, ParseContext& ctx, Csar* container, bool poison, bool& poisoned)
	{
		poisoned = false;

		// Drop the source: from here on nothing may be read out of the buffer.
		auto dropSource = [&]()
		{
			if (poison)
			{
				poisonBuffer(data, length);
				poisoned = true;
			}
		};

		if (format == "BCSEQ")
		{
			CoutSilencer hush;
			Cseq seq("<roundtrip-seq>", data, length, ctx);
			if (!seq.Parse())
			{
				return nullopt;
			}
			dropSource();
			return seq.Serialize();
		}

		if (format == "BCBNK")
		{
			CoutSilencer hush;
			Options opts;
			Cbnk bank("<roundtrip-bnk>", data, length, nullptr, opts, ctx);
			if (!bank.Parse())
			{
				return nullopt;
			}
			dropSource();
			return bank.Serialize();
		}

		if (format == "BCWAV")
		{
			CoutSilencer hush;
			Cwav wave("<roundtrip-wav>", data, length, ctx);
			if (!wave.Parse() || !wave.RetainSpans())
			{
				return nullopt;
			}
			dropSource();
			return wave.Serialize();
		}

		if (format == "BCWAR")
		{
			CoutSilencer hush;
			Cwar waves("<roundtrip-war>", data, length, false, ctx);
			if (!waves.Parse() || !waves.RetainSpans())
			{
				return nullopt;
			}
			dropSource();
			return waves.Serialize();
		}

		if (format == "BCWSD")
		{
			// A lone file has no wave-archive table behind it (null: only Export reads
			// it), and the model holds everything Serialize writes.
			CoutSilencer hush;
			Cwsd sounds("<roundtrip-wsd>", data, length, nullptr, ctx);
			if (!sounds.Parse())
			{
				return nullopt;
			}
			dropSource();
			return sounds.Serialize();
		}

		if (format == "BCGRP")
		{
			CoutSilencer hush;
			WarTable noCwars;
			map<int, bool> noSeqs;
			map<pair<string, uint32_t>, string> noNames;
			Options opts;
			Cgrp group("<roundtrip-grp>", data, length, &noCwars, noSeqs, noNames, opts, ctx);
			if (!group.Parse() || !group.RetainSpans())
			{
				return nullopt;
			}
			dropSource();
			return group.Serialize();
		}

		if (format == "BCSAR")
		{
			// The container is already parsed (main parsed it once); re-serialise
			// that model directly. Unlike the children it is not re-constructed from a
			// span -- there is no span ctor, and re-parsing would be redundant. `data`
			// is the archive buffer itself (csar.Data).
			if (container == nullptr)
			{
				return nullopt;
			}
			container->RetainSpans();
			dropSource();
			return container->Serialize();
		}

		if (format == "LEAK")
		{
			// The self-test's control: a "serialiser" that returns the buffer it was
			// handed. Unpoisoned it reproduces the source; poisoned it must not, which
			// is what shows the poison would catch a real Serialize that reads its input.
			dropSource();
			return vector<uint8_t>(data, data + length);
		}

		return nullopt;
	}

	struct FormatTally
	{
		int matched = 0;
		int mismatched = 0;
		int skipped = 0;
		int poisoned = 0;   // units whose Serialize ran after the source buffer was overwritten
	};

	int runVerify(Csar& csar, const string& archivePath)
	{
		vector<Embedded> children;
		try
		{
			children = collectEmbedded(csar);
		}
		catch (const HarnessError& e)
		{
			cout << "HARNESS\t" << archivePath << "\t" << e.message << "\n";
			return ExitHarness;
		}

		map<string, FormatTally> tallies;
		int damaged = 0; // spans past the archive, of any format: they hold the exit

		// Verify one unit: copy the source span out (the compare is ALWAYS against
		// this copy, never the live buffer), have the serialiser rebuild it with its
		// source poisoned, then compare. A child is built over a private copy, so the
		// poison leaves the archive's own bytes intact for the units still to come;
		// the container IS the archive buffer, so it is verified last.
		auto verifyOne = [&](const string& format, uint8_t* data, uint32_t length, bool isContainer)
		{
			FormatTally& t = tallies[format];

			// A span that runs past the archive cannot be copied, let alone
			// re-serialised: report it and count it as a unit that was not verified.
			if (!spanInArchive(csar, data, length))
			{
				++t.skipped;
				++damaged;

				cout << "DAMAGED\t" << archivePath << "\t" << format
					<< "\toffset=0x" << hex << (data - csar.Data) << dec
					<< "\tdeclaredlen=" << length
					<< "\tarchivelen=" << csar.Length << "\n";

				return;
			}

			vector<uint8_t> saved(data, data + length);

			vector<uint8_t> scratch;
			uint8_t* input = data;
			if (!isContainer)
			{
				scratch = saved;
				input = scratch.data();
			}

			optional<vector<uint8_t>> produced;
			bool poisoned = false;

			// A child that throws (a damaged one tripping a bounds check, a model whose
			// Serialize refuses it) is one unit not verified, reported by name, rather
			// than the whole archive's run.
			try
			{
				produced = trySerialize(format, input, length, csar.Ctx, &csar, true, poisoned);
			}
			catch (const exception& e)
			{
				++t.skipped;

				cout << "ERROR\t" << archivePath << "\t" << format
					<< "\toffset=0x" << hex << (data - csar.Data) << dec
					<< "\t" << e.what() << "\n";

				return;
			}

			if (poisoned)
			{
				++t.poisoned;
			}

			if (!produced.has_value())
			{
				++t.skipped;
			}
			else if (produced.value() == saved)
			{
				++t.matched;
			}
			else
			{
				++t.mismatched;

				// A mismatch is the one thing this tool exists to catch, so name it
				// precisely: the first differing byte offset and the two bytes (or a
				// length difference when one is a prefix of the other). The offset is
				// into the child file / container, exactly where a hexdump should be
				// opened.
				const vector<uint8_t>& got = produced.value();
				size_t n = min(got.size(), saved.size());
				size_t at = 0;
				while ((at < n) && (got[at] == saved[at])) { ++at; }

				cout << "MISMATCH\t" << archivePath << "\t" << format
					<< "\tfirstdiff=0x" << hex << at << dec
					<< "\tgotlen=" << got.size() << "\tsrclen=" << saved.size();
				if (at < n)
				{
					cout << "\tgot=0x" << hex << static_cast<int>(got[at])
						<< "\tsrc=0x" << static_cast<int>(saved[at]) << dec;
				}
				cout << "\n";
			}
		};

		for (const Embedded& child : children)
		{
			verifyOne(child.format, child.data, child.length, false);
		}

		// The container itself is a verify target, and last: its poison overwrites
		// the archive buffer every child span above points into.
		verifyOne("BCSAR", csar.Data, static_cast<uint32_t>(csar.Length), true);

		int matched = 0, mismatched = 0, deepSkipped = 0, opaqueSkipped = 0;
		for (const auto& kv : tallies)
		{
			const FormatTally& t = kv.second;
			matched += t.matched;
			mismatched += t.mismatched;
			if (isDeepFormat(kv.first)) { deepSkipped += t.skipped; }
			else                        { opaqueSkipped += t.skipped; }
			cout << "VERIFY\t" << archivePath << "\t" << kv.first
				<< "\tmatched=" << t.matched
				<< "\tmismatched=" << t.mismatched
				<< "\tskipped=" << t.skipped
				<< "\tpoisoned=" << t.poisoned << "\n";
		}

		cout << "SUMMARY\t" << archivePath
			<< "\tmatched=" << matched
			<< "\tmismatched=" << mismatched
			<< "\tdeep_skipped=" << deepSkipped
			<< "\topaque_skipped=" << opaqueSkipped << "\n";

		// Exit contract (per archive):
		//   1  any child mismatched -- a real regression, the loudest signal.
		//   0  every DEEP format present (BCSEQ/BCBNK/BCWAR/BCWAV/BCWSD/BCGRP and the
		//      BCSAR container) re-serialised AND matched (deep_skipped == 0). A format
		//      with no Serialize would be informational and not hold the archive short
		//      of a pass; none is left.
		//   2  a deep format could not be re-serialised (a parse failure on a child),
		//      or nothing verifiable at all: still never a false pass.
		if (mismatched > 0)
		{
			return ExitMismatch;
		}
		if (deepSkipped > 0 || damaged > 0)
		{
			cout << "HARNESS\t" << archivePath << "\tpartial: " << deepSkipped
				<< " deep child(ren) SKIPPED, " << damaged
				<< " damaged span(s) (a deep format failed to re-serialise, or a record is damaged)\n";
			return ExitHarness;
		}
		if (matched > 0)
		{
			return ExitAllMatch;
		}

		// Nothing was re-serialised at all: not a pass.
		cout << "HARNESS\t" << archivePath << "\tno format is verifiable here; nothing was proven\n";
		return ExitHarness;
	}

	// -----------------------------------------------------------------------
	// SELF-TEST: the byte-flip proof and the poison proof
	// -----------------------------------------------------------------------

	// The poison's own proof, on a synthetic buffer: the LEAK control (a "serialiser"
	// that returns the buffer it was handed) reproduces its source when nothing is
	// poisoned -- so the pipeline can produce a match -- and does NOT once the
	// source is poisoned, i.e. a Serialize that reads its input would be caught.
	// Prints one SELFTEST POISON line and returns whether both halves hold.
	bool proveLeakCaught(const string& archivePath, ParseContext& ctx)
	{
		vector<uint8_t> source(256);
		for (size_t i = 0; i < source.size(); ++i)
		{
			source[i] = static_cast<uint8_t>(i);
		}

		bool poisoned = false;
		vector<uint8_t> controlInput = source;
		optional<vector<uint8_t>> control = trySerialize("LEAK", controlInput.data(), static_cast<uint32_t>(controlInput.size()), ctx, nullptr, false, poisoned);
		bool controlMatches = control.has_value() && (control.value() == source) && !poisoned;

		vector<uint8_t> leakInput = source;
		optional<vector<uint8_t>> leak = trySerialize("LEAK", leakInput.data(), static_cast<uint32_t>(leakInput.size()), ctx, nullptr, true, poisoned);
		bool leakCaught = leak.has_value() && (leak.value() != source) && poisoned;

		cout << "SELFTEST\t" << archivePath << "\tPOISON"
			<< "\tcontrol_roundtrip=" << (controlMatches ? 1 : 0)
			<< "\tleak_caught=" << (leakCaught ? 1 : 0) << "\n";

		return controlMatches && leakCaught;
	}

	// Prove, on the first serialisable child of EACH deep format present, BOTH halves
	// of the round-trip contract: (a) Serialize() -- run after the source buffer was
	// poisoned -- reproduces the source span byte-for-byte, and (b) a single planted
	// byte-flip in the output is DETECTED by the compare -- a harness that cannot
	// catch a planted diff must never be trusted with a clean verdict. Also proves
	// the poison itself (proveLeakCaught). Prints one SELFTEST line per proven format
	// and returns 0 only when every one holds both halves. If the archive carries no
	// serialisable deep child, returns 2 so the wrapper moves on.
	int runSelfTest(Csar& csar, const string& archivePath)
	{
		vector<Embedded> children;
		try
		{
			children = collectEmbedded(csar);
		}
		catch (const HarnessError& e)
		{
			cout << "HARNESS\t" << archivePath << "\t" << e.message << "\n";
			return ExitHarness;
		}

		size_t proven = 0;
		bool allOk = proveLeakCaught(archivePath, csar.Ctx);

		// The two halves of the round-trip contract, on one saved source span. Prints
		// one SELFTEST line and folds its result into proven/allOk. A child is built
		// over a private copy (the poison must not reach the archive's buffer); the
		// container is the archive buffer itself, so it is proven last.
		auto proveOne = [&](const string& format, uint8_t* data, uint32_t length, bool isContainer)
		{
			if (!spanInArchive(csar, data, length))
			{
				return; // a span the archive does not hold: try the next candidate of this format
			}

			vector<uint8_t> saved(data, data + length);

			vector<uint8_t> scratch;
			uint8_t* input = data;
			if (!isContainer)
			{
				scratch = saved;
				input = scratch.data();
			}

			optional<vector<uint8_t>> produced;
			bool poisoned = false;
			try
			{
				produced = trySerialize(format, input, length, csar.Ctx, &csar, true, poisoned);
			}
			catch (const exception&)
			{
				return; // would not serialise: try the next candidate of this format
			}

			if (!produced.has_value())
			{
				return; // would not parse: try the next candidate of this format
			}

			bool roundtrip = (produced.value() == saved);

			// Plant one flipped byte and confirm the compare catches it. Mid-buffer so
			// it lands in the body, XOR so it is provably a new value.
			vector<uint8_t> tampered = produced.value();
			bool caught = false;
			if (!tampered.empty())
			{
				size_t at = tampered.size() / 2;
				tampered[at] ^= 0xFF;
				caught = (tampered != saved);
			}

			cout << "SELFTEST\t" << archivePath << "\t" << format
				<< "\tlen=" << saved.size()
				<< "\troundtrip=" << (roundtrip ? 1 : 0)
				<< "\tbyteflip_caught=" << (caught ? 1 : 0)
				<< "\tpoisoned=" << (poisoned ? 1 : 0) << "\n";

			++proven;
			if (!(roundtrip && caught && poisoned))
			{
				allOk = false;
			}
		};

		// The first serialisable embedded child of each deep child format...
		const char* deepFormats[] = { "BCSEQ", "BCBNK", "BCWAR", "BCWAV", "BCWSD", "BCGRP" };
		for (const char* fmt : deepFormats)
		{
			for (const Embedded& child : children)
			{
				if (child.format != fmt)
				{
					continue;
				}

				size_t before = proven;
				proveOne(child.format, child.data, child.length, false);
				if (proven != before)
				{
					break; // only the first serialisable child of this format
				}
			}
		}

		// ...and the container itself, last: it is the archive buffer, which the poison
		// overwrites.
		proveOne("BCSAR", csar.Data, static_cast<uint32_t>(csar.Length), true);

		if (proven == 0)
		{
			cout << "SELFTEST\t" << archivePath << "\tno-serialisable-child\n";
			return ExitHarness;
		}

		return allOk ? ExitAllMatch : ExitMismatch;
	}

	// -----------------------------------------------------------------------
	// SCAN: VarLen canonicality
	// -----------------------------------------------------------------------

	// Canonical (minimum) byte count for a value under the CSEQ VarLen encoding
	// (7 bits/byte, high bit = continue).
	int canonicalVarLenBytes(uint32_t value)
	{
		int n = 1;
		while (value >= 0x80)
		{
			value >>= 7;
			++n;
		}
		return n;
	}

	// Decode a VarLen starting at p; returns bytes consumed, sets value and
	// whether the first byte was 0x80 (a leading zero-payload continuation — the
	// signature of a non-canonical encoding).
	int decodeVarLen(const uint8_t* p, const uint8_t* end, uint32_t& value, bool& firstByte80)
	{
		firstByte80 = (p < end) && (*p == 0x80);

		uint32_t result = 0;
		int nbytes = 0;
		while (p < end)
		{
			uint8_t b = *p++;
			result = (result << 7) | (b & 0x7Fu);
			++nbytes;
			if (!(b & 0x80))
			{
				break;
			}
		}

		value = result;
		return nbytes;
	}

	struct VarLenStats
	{
		long long totalArgs = 0;
		long long nonCanonical = 0;
		int seqsScanned = 0;
	};

	// Scan one .bcseq span for non-canonical VarLen encodings. Every VarLen slot
	// is Arg1 (note gate time for status<0x80, 0x80 wait, 0x81 program) and only
	// when no Rnd/Var prefix retyped it — so cmd.Arg1 == VarLen uniquely marks
	// them. The VarLen bytes are located by replaying the command's own prefix +
	// status (+ velocity for a note) layout; the decoded value is cross-checked
	// against Args.back(), which throws if the replay drifted (a scanner bug, not
	// data).
	void scanSeqVarLen(Cseq& seq, const string& seqName, const string& archivePath, VarLenStats& stats)
	{
		const uint8_t* base = seq.Data;
		const uint8_t* end  = seq.Data + seq.Length;
		const uint32_t cmdBase = seq.DataOffset + 8;

		for (const auto& kv : seq.Commands)
		{
			const CseqCmd& cmd = kv.second;

			if (cmd.Arg1 != ArgType::VarLen)
			{
				continue;
			}

			// Defensive: VarLen is only ever assigned to a plain (non-extended)
			// note / 0x80 / 0x81 (see Cseq::Parse). If that ever changes, stop
			// rather than mismeasure.
			if (cmd.Extended || !(cmd.Cmd < 0x80 || cmd.Cmd == 0x80 || cmd.Cmd == 0x81))
			{
				throw HarnessError{ "unexpected VarLen host command " + to_string(static_cast<unsigned>(cmd.Cmd)) };
			}

			// Replay the byte layout to reach the VarLen slot.
			uint32_t off = cmdBase + cmd.Offset;
			if (cmd.Suffix3 == SuffixType::If)   { ++off; } // 0xA2
			if (cmd.Suffix2 != SuffixType::None) { ++off; } // 0xA3 / 0xA4 / 0xA5
			if (cmd.Suffix1 != SuffixType::None) { ++off; } // 0xA0 / 0xA1
			++off;                                          // status byte
			if (cmd.Cmd < 0x80)                  { ++off; } // note velocity (fixed u8)

			const uint8_t* p = base + off;
			if (p < base || p >= end)
			{
				throw HarnessError{ "VarLen replay ran off the sequence buffer" };
			}

			uint32_t value = 0;
			bool firstByte80 = false;
			int measured = decodeVarLen(p, end, value, firstByte80);

			// Self-check: the value we just re-decoded must equal what Parse
			// stored (the last Arg in all three VarLen hosts). A mismatch means
			// the replay offset is wrong — a scanner defect.
			if (cmd.Args.empty() || static_cast<uint32_t>(cmd.Args.back()) != value)
			{
				throw HarnessError{ "VarLen self-check failed (replay offset wrong) at seq " + seqName };
			}

			int canonical = canonicalVarLenBytes(value);
			bool nonCanonicalByLen = measured > canonical;

			// The two definitions of non-canonical must agree (a leading 0x80 is
			// exactly a removable leading zero group).
			if (nonCanonicalByLen != firstByte80)
			{
				throw HarnessError{ "VarLen canonicality definitions disagree at seq " + seqName };
			}

			++stats.totalArgs;
			if (nonCanonicalByLen)
			{
				++stats.nonCanonical;
				cout << "VARLEN-NC\t" << archivePath << "\t" << seqName
					<< "\toff=0x" << hex << off << dec
					<< "\tvalue=" << value
					<< "\tbytes=" << measured
					<< "\tcanon=" << canonical << "\n";
			}
		}
	}

	int runScanVarLen(Csar& csar, const string& archivePath)
	{
		vector<Embedded> children;
		VarLenStats stats;
		try
		{
			children = collectEmbedded(csar);

			for (const Embedded& child : children)
			{
				if (child.format != "BCSEQ")
				{
					continue;
				}

				if (!spanInArchive(csar, child.data, child.length))
				{
					continue; // the sequence's own length runs past the archive: it stays unscanned
				}

				CoutSilencer hush;
				Cseq seq("<scan-seq>", child.data, child.length, csar.Ctx);
				if (!seq.Parse())
				{
					continue; // a .bcseq that fails to parse: caesar itself would error out too
				}

				++stats.seqsScanned;
				scanSeqVarLen(seq, child.container, archivePath, stats);
			}
		}
		catch (const HarnessError& e)
		{
			cout << "HARNESS\t" << archivePath << "\t" << e.message << "\n";
			return ExitHarness;
		}

		cout << "VARLEN\t" << archivePath
			<< "\tseqs=" << stats.seqsScanned
			<< "\ttotal=" << stats.totalArgs
			<< "\tnoncanonical=" << stats.nonCanonical << "\n";
		return ExitAllMatch;
	}

	// -----------------------------------------------------------------------
	// SCAN: wave sound files
	// -----------------------------------------------------------------------

	// One line per BCWSD child and one per wave sound in it: what the flag words, the
	// note events and the note infos actually hold across the corpus, which is what
	// the exporter's rendering rules are settled against. Read-only like the other scans.
	int runScanCwsd(Csar& csar, const string& archivePath)
	{
		vector<Embedded> children;

		try
		{
			children = collectEmbedded(csar);
		}
		catch (const HarnessError& e)
		{
			cout << "HARNESS\t" << archivePath << "\t" << e.message << "\n";
			return ExitHarness;
		}

		auto adshrText = [](bool present, const CwsdAdshr& a)
		{
			if (!present)
			{
				return string("-");
			}

			return to_string(a.Attack) + "," + to_string(a.Decay) + "," + to_string(a.Sustain) + "," + to_string(a.Hold) + "," + to_string(a.Release);
		};

		for (const Embedded& child : children)
		{
			if (child.format != "BCWSD")
			{
				continue;
			}

			ostringstream whereText;
			whereText << child.container << "@0x" << hex << child.archiveOffset;
			string where = whereText.str();

			if (!spanInArchive(csar, child.data, child.length))
			{
				cout << "CWSD\t" << archivePath << "\t" << where << "\tDAMAGED\n";
				continue;
			}

			try
			{
				// Owned from the moment it exists, so a Parse that throws cannot leak it.
				unique_ptr<Cwsd> owner;
				bool parsed = false;

				{
					CoutSilencer hush;
					owner.reset(new Cwsd("<scan-wsd>", child.data, child.length, nullptr, csar.Ctx));
					parsed = owner->Parse();
				}

				Cwsd* sounds = owner.get();

				if (!parsed)
				{
					cout << "CWSD\t" << archivePath << "\t" << where << "\tPARSEFAIL\n";
					continue;
				}

				cout << "CWSD\t" << archivePath << "\t" << where << "\tok"
					<< "\tlen=" << child.length
					<< "\tversion=0x" << hex << sounds->Version << dec
					<< "\thdr=" << sounds->HeaderSize
					<< "\tblocks=" << sounds->Blocks.size()
					<< "\twaveids=" << sounds->WaveIds.size()
					<< "\tsounds=" << sounds->Sounds.size()
					<< "\tgaps=" << sounds->GapSpans.size() << "\n";

				for (const auto& gap : sounds->GapSpans)
				{
					cout << "GAP\t" << where << "\toff=0x" << hex << gap.first << dec << "\tlen=" << gap.second.size() << "\n";
				}

				for (size_t w = 0; w < sounds->WaveIds.size(); ++w)
				{
					cout << "WAVEID\t" << where << "\t" << w << "\titem=0x" << hex << sounds->WaveIds[w].ItemId << dec << "\twave=" << sounds->WaveIds[w].WaveIndex << "\n";
				}

				for (size_t i = 0; i < sounds->Sounds.size(); ++i)
				{
					const CwsdSound& snd = sounds->Sounds[i];

					cout << "ITEM\t" << where << "\t" << i
						<< "\tinfo=" << (snd.HasInfo ? 1 : 0)
						<< "\tflags=0x" << hex << snd.Info.Flags << dec
						<< "\tpan=0x" << hex << snd.Info.PanWord << dec
						<< "\tpitch=" << snd.Info.Pitch()
						<< "\tbiquad=0x" << hex << snd.Info.BiquadWord << dec
						<< "\tsends=" << int(snd.Info.Sends[0]) << "," << int(snd.Info.Sends[1]) << "," << int(snd.Info.Sends[2]) << "," << int(snd.Info.Sends[3])
						<< "\tadshr=" << adshrText((snd.Info.Flags & 0x200) != 0, snd.Info.Adshr)
						<< "\ttracks=" << snd.Tracks.size()
						<< "\tnotes=" << snd.Notes.size() << "\n";

					for (size_t t = 0; t < snd.Tracks.size(); ++t)
					{
						for (const CwsdEvent& ev : snd.Tracks[t].Events)
						{
							cout << "EVENT\t" << where << "\t" << i << "\ttrack=" << t
								<< "\tpos=" << ev.Position() << "\tlen=" << ev.Length() << "\tnote=" << ev.NoteIndex << "\n";
						}
					}

					for (size_t n = 0; n < snd.Notes.size(); ++n)
					{
						const CwsdNote& nt = snd.Notes[n];

						cout << "NOTE\t" << where << "\t" << i << "\t" << n
							<< "\twave=" << nt.WaveIndex
							<< "\tflags=0x" << hex << nt.Flags << dec
							<< "\tkey=" << nt.OriginalKey
							<< "\tvol=" << nt.Volume
							<< "\tpan=0x" << hex << nt.PanWord << dec
							<< "\tpitch=" << nt.Pitch()
							<< "\tadshr=" << adshrText((nt.Flags & 0x200) != 0, nt.Adshr) << "\n";
					}
				}
			}
			catch (const exception& e)
			{
				cout << "CWSD\t" << archivePath << "\t" << where << "\tTHROW\t" << e.what() << "\n";
			}
		}


		// The sound records that name a wave sound: which file, which item, and how
		// many wave sounds and waves that file holds (so the item word can be told
		// from a wave index).
		for (const CsarCseq& rec : csar.CseqRecords)
		{
			if (rec.Type != 0x2202)
			{
				continue;
			}

			uint32_t items = 0, waves = 0;
			bool internal = false;

			if (rec.Id < csar.Files.size() && csar.Files[rec.Id].Internal)
			{
				internal = true;
				uint8_t* blob = csar.Data + csar.Files[rec.Id].Offset;
				uint32_t blobLen = readU32(csar.Data, csar.Data + csar.Length, blob + 12, false);

				if (spanInArchive(csar, blob, blobLen))
				{
					try
					{
						CoutSilencer hush;
						Cwsd probe("<scan-wsd>", blob, blobLen, nullptr, csar.Ctx);

						if (probe.Parse())
						{
							items = static_cast<uint32_t>(probe.Sounds.size());
							waves = static_cast<uint32_t>(probe.WaveIds.size());
						}
					}
					catch (const exception&)
					{
					}
				}
			}

			uint32_t d4 = 0, d8 = 0;

			if (static_cast<uint64_t>(rec.Offset) + rec.CbnkOffset + 12 <= static_cast<uint64_t>(csar.Length))
			{
				const uint8_t* d = csar.Data + rec.Offset + rec.CbnkOffset;
				d4 = readU32(csar.Data, csar.Data + csar.Length, d + 4, false);
				d8 = readU32(csar.Data, csar.Data + csar.Length, d + 8, false);
			}

			cout << "SREC\t" << archivePath << "\tfile=" << rec.Id << "\tinternal=" << (internal ? 1 : 0)
				<< "\tvol=" << int(rec.Volume) << "\tw04=0x" << hex << rec.Word04 << "\tw08=0x" << rec.Word08 << dec
				<< "\thas=" << (rec.HasWaveSound ? 1 : 0) << "\titem=" << rec.WaveSoundIndex
				<< "\td4=" << d4 << "\td8=0x" << hex << d8 << dec
				<< "\titems=" << items << "\twaves=" << waves << "\tname=" << rec.FileName << "\n";
		}

		return ExitAllMatch;
	}

	// -----------------------------------------------------------------------
	// SCAN: FILE-section gaps
	// -----------------------------------------------------------------------

	struct GapSite
	{
		long long gaps = 0;        // gaps examined (a nonzero-length run of padding)
		long long nonZero = 0;     // of those, ones with a non-zero byte
		long long overlaps = 0;    // blobs whose spans overlap (a layout anomaly)
	};

	// Check [from, to) for any non-zero byte; report the first offender. Returns
	// true if the range was all zero (or empty).
	bool checkZeroRange(const uint8_t* base, const uint8_t* end, uint32_t from, uint32_t to,
		const char* site, const string& archivePath, GapSite& tally)
	{
		if (to <= from)
		{
			return true;
		}
		const uint8_t* p = base + from;
		const uint8_t* q = base + to;
		if (p < base || q > end)
		{
			throw HarnessError{ string("gap range past buffer at ") + site };
		}

		++tally.gaps;
		for (const uint8_t* it = p; it < q; ++it)
		{
			if (*it != 0)
			{
				++tally.nonZero;
				cout << "GAP-NZ\t" << archivePath << "\t" << site
					<< "\toff=0x" << hex << from << "\tlen=0x" << (to - from)
					<< "\tfirstnz=0x" << static_cast<int>(*it) << dec << "\n";
				return false;
			}
		}
		return true;
	}

	// A blob's physical extent within the archive: start offset + declared length.
	struct Extent
	{
		uint32_t start;
		uint32_t len;
	};

	// Split extents into the MAXIMAL (top-level) set, counting the ones nested
	// inside a container. A grouped archive lists a CGRP container AND every file
	// it holds as sibling FILE entries, the latter's data lying inside the
	// former's span — so a naive "gap between consecutive entries" is meaningless
	// (entries nest). Sorting by start ascending / length descending, a blob whose
	// end does not exceed the running max-end of everything before it is contained
	// in some earlier (>= start, >= end) blob; the rest are the true top-level
	// tiling whose gaps the serializer must reproduce.
	void splitMaximal(vector<Extent>& ex, vector<Extent>& top, long long& nested)
	{
		sort(ex.begin(), ex.end(), [](const Extent& a, const Extent& b)
			{ return a.start != b.start ? a.start < b.start : a.len > b.len; });

		uint64_t runMax = 0;
		for (const Extent& e : ex)
		{
			uint64_t endHere = static_cast<uint64_t>(e.start) + e.len;
			if (endHere <= runMax)
			{
				++nested;
			}
			else
			{
				top.push_back(e);
			}
			runMax = max(runMax, endHere);
		}

		sort(top.begin(), top.end(), [](const Extent& a, const Extent& b) { return a.start < b.start; });
	}

	// Inter-blob gaps between the (already maximal, start-sorted) top-level blobs.
	void scanTopGaps(const uint8_t* base, const uint8_t* end, const vector<Extent>& top,
		const char* site, const string& archivePath, GapSite& tally)
	{
		for (size_t i = 1; i < top.size(); ++i)
		{
			uint64_t prevEnd = static_cast<uint64_t>(top[i - 1].start) + top[i - 1].len;
			uint32_t nextStart = top[i].start;
			if (nextStart < prevEnd)
			{
				// Two maximal blobs partially overlapping (neither contains the
				// other) — a genuine layout anomaly, distinct from clean nesting.
				++tally.overlaps;
				cout << "GAP-OVL\t" << archivePath << "\t" << site
					<< "\tprevEnd=0x" << hex << prevEnd << "\tnextStart=0x" << nextStart << dec << "\n";
				continue;
			}
			checkZeroRange(base, end, static_cast<uint32_t>(prevEnd), nextStart, site, archivePath, tally);
		}
	}

	int runScanGaps(Csar& csar, const string& archivePath)
	{
		GapSite interBlob;   // CSAR: between consecutive top-level FILE-section blobs
		GapSite sectionPad;  // CSAR: FILE-section leading + trailing padding
		GapSite cgrpInter;   // CGRP: between consecutive embedded files (per group)
		long long csarNested = 0;
		long long cgrpNested = 0;

		const uint8_t* base = csar.Data;
		const uint8_t* end  = csar.Data + csar.Length;

		try
		{
			// The FILE section start is the 0x2002 offset word — a fixed header
			// slot (byte 0x30) the parse model does not retain; read it directly.
			// The section spans [fileOffset, fileOffset + FileLength); child blobs
			// begin at fileOffset + 8 (after the 'FILE' magic + length words). Extents
			// use the INFO-declared allocation length (Files[i].Length), the archive's
			// own statement of the region a blob occupies.
			uint32_t fileOffset = readU32(base, end, base + 0x30, false);
			uint64_t sectionEnd = static_cast<uint64_t>(fileOffset) + csar.FileLength;

			// --- CSAR inter-blob + section boundaries (over top-level blobs) ---
			vector<Extent> csarEx;
			for (const CsarFile& file : csar.Files)
			{
				if (file.Internal)
				{
					csarEx.push_back({ file.Offset, file.Length });
				}
			}

			vector<Extent> csarTop;
			splitMaximal(csarEx, csarTop, csarNested);
			scanTopGaps(base, end, csarTop, "CSAR-interblob", archivePath, interBlob);

			if (!csarTop.empty())
			{
				uint32_t firstStart = csarTop.front().start;
				uint64_t lastEnd = 0;
				for (const Extent& e : csarTop)
				{
					lastEnd = max(lastEnd, static_cast<uint64_t>(e.start) + e.len);
				}

				checkZeroRange(base, end, fileOffset + 8, firstStart, "CSAR-section-lead", archivePath, sectionPad);

				// Clamp the trailing bound to the physical archive: an archive with
				// external content (Mario Kart 7's ctr_dash) declares a FILE-section
				// length that runs past its own end, so only the in-file remainder
				// [lastEnd, min(sectionEnd, Length)) is real padding to check.
				uint64_t trailEnd = min(sectionEnd, static_cast<uint64_t>(csar.Length));
				if (trailEnd >= lastEnd)
				{
					checkZeroRange(base, end, static_cast<uint32_t>(lastEnd), static_cast<uint32_t>(trailEnd), "CSAR-section-trail", archivePath, sectionPad);
				}
			}

			// --- CGRP inter-file (per embedded group; group-relative offsets
			//     lifted to archive-relative so one base suffices) ---
			for (const CsarFile& file : csar.Files)
			{
				if (!file.Internal)
				{
					continue;
				}
				uint8_t* blob = csar.Data + file.Offset;
				if (readU32(base, end, blob, true) != MagicCgrp)
				{
					continue;
				}

				vector<Extent> grpEx;
				try
				{
					uint32_t grpLen = readU32(base, end, blob + 12, false);
					if (!spanInArchive(csar, blob, grpLen))
					{
						continue; // the group's own length runs past the archive: its files stay unscanned
					}
					CoutSilencer hush;
					WarTable noCwars;
					map<int, bool> noSeqs;
					map<pair<string, uint32_t>, string> noNames;
					Cgrp group("<scan-group>", blob, grpLen, &noCwars, noSeqs, noNames, csar.Opts, csar.Ctx);
					if (!group.Parse())
					{
						continue;
					}
					for (const CgrpFile& gf : group.Files)
					{
						if (gf.Present)
						{
							grpEx.push_back({ file.Offset + gf.Offset, gf.Length });
						}
					}
				}
				catch (const HarnessError&)
				{
					continue; // one malformed group does not sink the archive's scan
				}

				vector<Extent> grpTop;
				splitMaximal(grpEx, grpTop, cgrpNested);
				scanTopGaps(base, end, grpTop, "CGRP-interfile", archivePath, cgrpInter);
			}
		}
		catch (const HarnessError& e)
		{
			cout << "HARNESS\t" << archivePath << "\t" << e.message << "\n";
			return ExitHarness;
		}

		cout << "GAPS\t" << archivePath
			<< "\tcsar_nested=" << csarNested
			<< "\tinterblob_gaps=" << interBlob.gaps << "\tinterblob_nz=" << interBlob.nonZero << "\tinterblob_ovl=" << interBlob.overlaps
			<< "\tsectionpad_gaps=" << sectionPad.gaps << "\tsectionpad_nz=" << sectionPad.nonZero
			<< "\tcgrp_nested=" << cgrpNested
			<< "\tcgrp_gaps=" << cgrpInter.gaps << "\tcgrp_nz=" << cgrpInter.nonZero << "\tcgrp_ovl=" << cgrpInter.overlaps
			<< "\n";
		return ExitAllMatch;
	}
}

int main(int argc, char** argv)
{
	// Usage: caesar-roundtrip [--verify|--scan-varlen|--scan-gaps] <archive.bcsar>
	string mode = "--verify";
	string archivePath;

	for (int i = 1; i < argc; ++i)
	{
		string arg = argv[i];
		if (arg == "--verify" || arg == "--scan-varlen" || arg == "--scan-gaps" || arg == "--scan-cwsd" || arg == "--selftest")
		{
			mode = arg;
		}
		else if (arg == "-h" || arg == "--help")
		{
			cout << "usage: caesar-roundtrip [--verify|--selftest|--scan-varlen|--scan-gaps|--scan-cwsd] <archive.bcsar>\n";
			return ExitAllMatch;
		}
		else if (archivePath.empty())
		{
			archivePath = arg;
		}
		else
		{
			cerr << "caesar-roundtrip: unexpected extra argument: " << arg << "\n";
			return ExitHarness;
		}
	}

	if (archivePath.empty())
	{
		cerr << "caesar-roundtrip: no archive given\n";
		cerr << "usage: caesar-roundtrip [--verify|--selftest|--scan-varlen|--scan-gaps|--scan-cwsd] <archive.bcsar>\n";
		return ExitHarness;
	}

	ParseContext ctx;
	Options opts;

	// Parse the archive once (no I/O, no directories). A parse failure or a
	// malformed-input throw is a harness error: nothing could be verified.
	try
	{
		CoutSilencer hush;
		Csar csar(archivePath.c_str(), opts, ctx);
		if (!csar.Parse())
		{
			cout.rdbuf(hush.saved); // restore before reporting
			cout << "HARNESS\t" << archivePath << "\tarchive failed to parse\n";
			return ExitHarness;
		}
		// restore cout for the mode's own (intended) output
		cout.rdbuf(hush.saved);

		if (mode == "--scan-varlen")
		{
			return runScanVarLen(csar, archivePath);
		}
		if (mode == "--scan-gaps")
		{
			return runScanGaps(csar, archivePath);
		}
		if (mode == "--scan-cwsd")
		{
			return runScanCwsd(csar, archivePath);
		}
		if (mode == "--selftest")
		{
			return runSelfTest(csar, archivePath);
		}
		return runVerify(csar, archivePath);
	}
	catch (const HarnessError& e)
	{
		cout << "HARNESS\t" << archivePath << "\t" << e.message << "\n";
		return ExitHarness;
	}
	catch (const exception& e)
	{
		cout << "HARNESS\t" << archivePath << "\t" << e.what() << "\n";
		return ExitHarness;
	}
}
