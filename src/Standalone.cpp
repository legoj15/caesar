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
	// in lower case where the file system ignores case.
	string KeyOf(const path& p)
	{
		error_code ec;
		path full = weakly_canonical(p, ec);

		if (ec || full.empty())
		{
			full = absolute(p, ec).lexically_normal();
		}

		string key = (full.empty() ? p : full).generic_u8string();

#ifdef _WIN32
		transform(key.begin(), key.end(), key.begin(), [](unsigned char c) { return static_cast<char>(tolower(c)); });
#endif

		return key;
	}
}

void OutputClaims::AddInput(const string& fileName)
{
	string key = KeyOf(path(fileName));

	InputFiles.insert(key);

	// Every folder above the file, found from the key itself: the folder list is
	// what lets a folder claim ask "does any input lie inside" in one lookup.
	for (size_t cut = key.rfind('/'); cut != string::npos && cut > 0; cut = key.rfind('/', cut - 1))
	{
		InputFolders.insert(key.substr(0, cut));
	}
}

void OutputClaims::ClaimFile(const path& output)
{
	string key = KeyOf(output);

	if (InputFiles.count(key) != 0)
	{
		throw runtime_error("refusing to write " + output.string() + ": it is an input of this run");
	}

	if (!Written.insert(key).second)
	{
		throw runtime_error("refusing to write " + output.string() + ": an earlier input of this run already wrote it");
	}
}

void OutputClaims::ClaimFolder(const path& folder)
{
	string key = KeyOf(folder);

	if (InputFolders.count(key) != 0)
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

			claims.ClaimFile(dir / (name + ".mid"));

			return seq.Export(0, 0xFFFF, voices);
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
