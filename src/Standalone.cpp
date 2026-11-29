#include "Standalone.hpp"
#include "Cbnk.hpp"
#include "Cgrp.hpp"
#include "Common.hpp"
#include "Cseq.hpp"
#include "Cwar.hpp"
#include "Cwav.hpp"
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

	// An output file must never be the input: the converter reads the input into
	// memory first, so overwriting it would succeed and destroy the only copy.
	void RefuseInput(const path& output, const path& input)
	{
		error_code ec;

		if (exists(output, ec) && equivalent(output, input, ec))
		{
			throw runtime_error("the output file would overwrite the input: " + output.string());
		}
	}
}

bool ExtractChild(ChildKind kind, const string& fileName, const Options& opts, ParseContext& ctx, const string& outputDir)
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
			RefuseInput(dir / (name + ".wav"), input);

			Cwav wav(childName(dir, ".bcwav"), bytes.data(), length, ctx);

			if (!wav.Parse())
			{
				return false;
			}

			wav.ExportWav();

			return true;
		}

		case ChildKind::Cseq:
		{
			RefuseInput(dir / (name + ".mid"), input);

			Cseq seq(childName(dir, ".bcseq"), bytes.data(), length, ctx);

			// No INFO record names this sequence's bank, so no voice model can measure
			// its notes of length 0: the binding says so, as a group-resident
			// sequence's does. A caller with no models passes none.
			SeqVoiceBinding noBank;
			const SeqVoiceBinding* voices = (opts.VoiceModels != nullptr) ? &noBank : nullptr;

			return seq.Parse() && seq.Export(0, 0xFFFF, voices);
		}

		case ChildKind::Cbnk:
		{
			RefuseInput(dir / (name + ".sf2"), input);

			// No wave-archive table: the bank's sample indices are neither checked nor
			// resolved while it parses.
			Cbnk bank(childName(dir, ".bcbnk"), bytes.data(), length, nullptr, opts, ctx);

			if (!bank.Parse())
			{
				return false;
			}

			// Samples with an id from 0xF000 up are sentinels the exporter never
			// resolves; any other one is a wave in an archive this file lacks.
			size_t samples = static_cast<size_t>(count_if(bank.Cwavs.begin(), bank.Cwavs.end(),
				[](const CbnkCwav& cwav) { return cwav.Id < 0xF000; }));

			if (samples != 0)
			{
				throw runtime_error("cannot convert a bank on its own: it names " + to_string(samples)
					+ " sample(s) stored in its archive's wave archives, which this file does not carry; convert the archive (or group) that holds it");
			}

			// Nothing is looked up through the table when no sample is named, but give
			// Export one to stand on rather than a null.
			WarTable none;
			bank.Cwars = &none;

			return bank.Export();
		}

		case ChildKind::Cwar:
		{
			// A wave archive's waves go in a folder of its own, as they do inside an
			// archive. The folder is named for the input; the input is not copied in.
			path warDir = dir / name;
			create_directories(warDir);

			Cwar war(childName(warDir, ".bcwar"), bytes.data(), length, false, ctx);

			return war.Parse() && war.Export();
		}

		case ChildKind::Cgrp:
		{
			path groupDir = dir / name;
			create_directories(groupDir);

			// No archive stands behind the group: no name table, no wave-archive record
			// order, no sequences already converted.
			OwnedWarTable wars;
			map<int, bool> cseqsFromCsar;
			map<int, string> namesFromCsar;

			Cgrp group(childName(groupDir, ".bcgrp"), bytes.data(), length, &wars.Table, cseqsFromCsar, namesFromCsar, opts, ctx);
			group.Standalone = true;

			return group.Parse() && group.Export();
		}

		default:
			break;
	}

	throw logic_error("ExtractChild called with no child kind");
}
