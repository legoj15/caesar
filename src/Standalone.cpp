#include "Standalone.hpp"
#include "Cbnk.hpp"
#include "Cgrp.hpp"
#include "Common.hpp"
#include "Cseq.hpp"
#include "Cwar.hpp"
#include "Cwav.hpp"
#include "VoiceModel.hpp"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

using namespace std;
using namespace filesystem;

ChildKind SniffChild(const string& fileName)
{
	ifstream ifs(fileName, ios::binary);

	uint8_t magic[4];

	if (!ifs.read(reinterpret_cast<char*>(magic), 4))
	{
		return ChildKind::None;
	}

	uint32_t word = (static_cast<uint32_t>(magic[0]) << 24) | (static_cast<uint32_t>(magic[1]) << 16) | (static_cast<uint32_t>(magic[2]) << 8) | magic[3];

	switch (word)
	{
		case 0x43574156: return ChildKind::Cwav;
		case 0x43574152: return ChildKind::Cwar;
		case 0x43424E4B: return ChildKind::Cbnk;
		case 0x43534551: return ChildKind::Cseq;
		case 0x43475250: return ChildKind::Cgrp;
		default:         return ChildKind::None;
	}
}

namespace
{
	// The wave archives a standalone group stores while it extracts. Csar owns the
	// ones its groups store; here nothing does, so this frees them when the group
	// is done. Declared before the group, so it outlives it, as Csar::Cwars does.
	struct OwnedWarTable
	{
		WarTable Table;

		OwnedWarTable() = default;
		OwnedWarTable(const OwnedWarTable&) = delete;
		OwnedWarTable& operator=(const OwnedWarTable&) = delete;

		~OwnedWarTable()
		{
			for (auto& war : Table.ByFileId)
			{
				delete war.second;
			}
		}
	};

	// The key two spellings of one path share: its canonical form (the part that
	// exists is resolved on disk, so the case and any links are the file system's),
	// in lower case where the file system ignores case by default (Windows, macOS;
	// on a case-sensitive volume that refuses two names that differ only in case,
	// which is loud and safe). The same file under any other name -- a hard link, a
	// link, a spelling the key misses -- is OutputClaims::IsInputByIdentity's.
	string KeyOf(const path& p)
	{
		error_code ec;
		path full = weakly_canonical(p, ec);

		if (ec || full.empty())
		{
			full = absolute(p, ec).lexically_normal();
		}

		string key = (full.empty() ? p : full).generic_u8string();

#if defined(_WIN32) || defined(__APPLE__)
		transform(key.begin(), key.end(), key.begin(), [](unsigned char c) { return static_cast<char>(tolower(c)); });
#endif

		return key;
	}
}

void OutputClaims::AddInput(const string& fileName)
{
	path file(fileName);
	string key = KeyOf(file);

	auto first = FirstInputByKey.emplace(key, file);

	// What IsInputByIdentity compares by, taken now, before any output is written.
	// An input that cannot be sized (it does not exist) has no identity to match.
	error_code ec;
	uintmax_t size = file_size(file, ec);

	if (!ec)
	{
		file_time_type time = last_write_time(file, ec);

		if (!ec)
		{
			InputsByStamp[make_pair(size, time)].push_back(file);
		}
	}

	InputFiles.insert(key);

	// An input named twice is one input, its folders counted once. A second name
	// with the same key that is NOT the same file (two names differing only in
	// case, in a case-sensitive folder of a case-folding platform) is another
	// input and is counted.
	if (!first.second)
	{
		ec.clear();

		if (equivalent(file, first.first->second, ec) || ec)
		{
			return;
		}
	}

	// Every folder above the file, found from the key itself: the folder list is
	// what lets a folder claim ask "does any input lie inside" in one lookup.
	for (size_t cut = key.rfind('/'); cut != string::npos && cut > 0; cut = key.rfind('/', cut - 1))
	{
		++InputFolders[key.substr(0, cut)];
	}
}

bool OutputClaims::IsInputByIdentity(const path& candidate) const
{
	error_code ec;

	if (!is_regular_file(candidate, ec))
	{
		return false;
	}

	uintmax_t size = file_size(candidate, ec);

	if (ec)
	{
		return false;
	}

	file_time_type time = last_write_time(candidate, ec);

	if (ec)
	{
		return false;
	}

	auto found = InputsByStamp.find(make_pair(size, time));

	if (found == InputsByStamp.end())
	{
		return false;
	}

	for (const path& input : found->second)
	{
		ec.clear();

		if (equivalent(candidate, input, ec) && !ec)
		{
			return true;
		}
	}

	return false;
}

void OutputClaims::ClaimFile(const path& output)
{
	string key = KeyOf(output);

	if (InputFiles.count(key) != 0 || IsInputByIdentity(output))
	{
		throw runtime_error("refusing to write " + output.string() + ": it is an input of this run, or the same file as one");
	}

	if (!Written.insert(key).second)
	{
		throw runtime_error("refusing to write " + output.string() + ": an earlier input of this run already wrote it");
	}
}

void OutputClaims::ClaimFolder(const path& folder, const path* owner)
{
	string key = KeyOf(folder);

	// The folder's own path can be an input file (a wave archive with no
	// extension, named for what it would be extracted into).
	if (InputFiles.count(key) != 0 || IsInputByIdentity(folder))
	{
		throw runtime_error("refusing to write into " + folder.string() + ": it is an input of this run, or the same file as one");
	}

	auto inside = InputFolders.find(key);
	// The owner is exempt only when its own (canonical) key lies directly in the
	// folder, so the input counted there is the owner itself and not another one
	// reached through a link, and only when it is a .bcsar: no FILE an archive
	// writes directly into its folder carries that extension (its .log, its
	// groups' .bcgrp dumps and their sequences, a nameless child's dump). A child
	// folder can (a symbol "game.bcsar"), but creating a folder on top of the
	// input fails loudly and writes nothing over it.
	size_t allowed = 0;

	if (owner != nullptr)
	{
		string ownerKey = KeyOf(*owner);
		size_t cut = ownerKey.rfind('/');
		// Both tests on the canonical key: a link spelled game.bcsar to a file of
		// another name must not borrow the exemption.
		string extension = path(ownerKey).extension().string();

		for (char& c : extension)
		{
			c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
		}

		if (cut != string::npos && ownerKey.compare(0, cut, key) == 0 && cut == key.size() && extension == ".bcsar")
		{
			allowed = 1;
		}
	}

	if (inside != InputFolders.end() && inside->second > allowed)
	{
		throw runtime_error("refusing to write into " + folder.string() + ": an input of this run lies inside it");
	}

	if (!Written.insert(key).second)
	{
		throw runtime_error("refusing to write into " + folder.string() + ": an earlier input of this run already wrote there");
	}
}

bool ExtractChild(ChildKind kind, const string& fileName, const Options& opts, ParseContext& ctx, const string& outputDir, OutputClaims& claims)
{
	path input(fileName);
	string name = input.stem().string();
	path dir = outputDir.empty() ? input.parent_path() : path(outputDir);

	if (!dir.empty())
	{
		create_directories(dir);
	}

	ifstream ifs(fileName, ios::binary | ios::ate);
	streamoff length = ifs.tellg();

	ctx.RequireOpen(ifs.good(), length, fileName);

	vector<uint8_t> bytes(static_cast<size_t>(length));

	ifs.seekg(0, ios::beg);
	ifs.read(reinterpret_cast<char*>(bytes.data()), length);
	ifs.close();

	// A child names its outputs by cutting its six-character extension off its own
	// FileName and appending the output's, so the name handed in always ends in the
	// format's .bcxxx whatever the input is called. Nothing is ever written to it.
	auto childName = [&](const path& where, const char* extension) -> string
	{
		return (where / (name + extension)).string();
	};

	switch (kind)
	{
		case ChildKind::Cwav:
		{
			Cwav wav(childName(dir, ".bcwav"), bytes.data(), length, ctx);

			if (!wav.Parse())
			{
				return false;
			}

			claims.ClaimFile(dir / (name + ".wav"));

			wav.ExportWav();

			return true;
		}

		case ChildKind::Cseq:
		{
			Cseq seq(childName(dir, ".bcseq"), bytes.data(), length, ctx);

			// No INFO record names this sequence's bank, so no voice model can measure
			// its notes of length 0: the binding says so, as a group-resident
			// sequence's does. A caller with no models passes none.
			SeqVoiceBinding noBank;
			const SeqVoiceBinding* voices = (opts.VoiceModels != nullptr) ? &noBank : nullptr;

			if (!seq.Parse())
			{
				return false;
			}

			// The file's own LABL section names this bank's entry points, as the
			// DATA+8-relative offsets an archive's INFO record carries for the same
			// bytes. A file with none is one plain sequence and keeps the single
			// <stem>.mid from the top of the data, exactly as before; a file with
			// them is a shared bank, and each entry converts from its own label's
			// offset into a folder of its own, laid out as a wave archive's is.
			if (seq.Labels.empty())
			{
				claims.ClaimFile(dir / (name + ".mid"));

				return seq.Export(0, 0xFFFF, voices);
			}

			path seqDir = dir / name;

			// Every .mid goes under the folder, so the folder is what is claimed, as
			// a wave archive's is: an input lying anywhere inside it would be
			// written over by the first .mid.
			claims.ClaimFolder(seqDir);
			create_directories(seqDir);

			// The first label in file order names an entry point: two labels naming
			// one offset are two symbols for one sound, not two sounds.
			set<uint32_t> targets;
			set<string> named;

			for (size_t index = 0; index < seq.Labels.size(); ++index)
			{
				const auto& label = seq.Labels[index];

				if (!targets.insert(label.second).second)
				{
					continue;
				}

				// A label is the loose bank's own symbol for its entry, so it names
				// the .mid as an archive's symbol names a sequence; an empty label
				// falls back to its index, as a nameless wave sound does.
				string base = TypedName(label.first, "SEQ");

				if (base.empty())
				{
					base = to_string(index);
				}
				string safe = base;

				// Two labels can map to one safe name (a repeated symbol, or two that
				// differ only in case on a case-insensitive file system); the later
				// ones are suffixed apart rather than overwrite the earlier .mid. The
				// fold is unconditional, as a wave sound's is (Cwsd::Export), so the
				// names come out the same on every platform.
				auto fold = [](string text)
				{
					for (char& c : text)
					{
						c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
					}

					return text;
				};

				for (size_t n = 2; named.count(fold(safe)) != 0; ++n)
				{
					safe = base + "_" + to_string(n);
				}

				named.insert(fold(safe));

				path mid = seqDir / (safe + ".mid");
				string midPath = mid.string();

				claims.ClaimFile(mid);

				if (!seq.Export(label.second, 0xFFFF, voices, &midPath))
				{
					return false;
				}
			}

			return true;
		}

		case ChildKind::Cbnk:
		{
			// The table the bank's samples would resolve through, empty: a loose bank
			// has none. It outlives the bank (declared first).
			WarTable none;

			// Built without it, though: with a table to check against, Parse would
			// reject any sample index as past the end of an empty table, and the bank
			// would fail with that instead of the reason below. With none, indices are
			// neither checked nor resolved while it parses.
			Cbnk bank(childName(dir, ".bcbnk"), bytes.data(), length, nullptr, opts, ctx);

			if (!bank.Parse())
			{
				return false;
			}

			if (size_t samples = bank.NamedSampleCount())
			{
				throw runtime_error("cannot convert a bank on its own: it names " + to_string(samples)
					+ " sample(s) stored in its archive's wave archives, which this file does not carry; convert the archive (or group) that holds it");
			}

			claims.ClaimFile(dir / (name + ".sf2"));

			// Nothing is looked up through the table when no sample is named; give
			// Export the empty one to stand on rather than a null.
			bank.Cwars = &none;

			return bank.Export();
		}

		case ChildKind::Cwar:
		{
			// A wave archive's waves go in a folder of its own, as they do inside an
			// archive. The folder is named for the input; the input is not copied in.
			path warDir = dir / name;

			Cwar war(childName(warDir, ".bcwar"), bytes.data(), length, false, ctx);

			if (!war.Parse())
			{
				return false;
			}

			// Every wave goes under the folder, so the folder is what is claimed: an
			// input inside it (a wave archive named 0.bcwav in its own folder) would be
			// written over by its first wave.
			claims.ClaimFolder(warDir);
			create_directories(warDir);

			return war.Export();
		}

		case ChildKind::Cgrp:
		{
			path groupDir = dir / name;

			// No archive stands behind the group: no name table, no wave-archive record
			// order, no sequences already converted.
			OwnedWarTable wars;
			map<int, bool> cseqsFromCsar;
			map<int, string> namesFromCsar;

			Cgrp group(childName(groupDir, ".bcgrp"), bytes.data(), length, &wars.Table, cseqsFromCsar, namesFromCsar, opts, ctx);
			group.Standalone = true;

			if (!group.Parse())
			{
				return false;
			}

			// The group's files go in the folder, one level and two down; claimed whole,
			// as a wave archive's are.
			claims.ClaimFolder(groupDir);
			create_directories(groupDir);

			return group.Export();
		}

		default:
			break;
	}

	throw logic_error("ExtractChild called with no child kind");
}
