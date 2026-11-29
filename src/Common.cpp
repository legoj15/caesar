#include "Common.hpp"

#include <algorithm>
#include <cctype>
#include <cstdint>
#include <fstream>
#include <iostream>
#include <map>
#include <set>
#include <sstream>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

using namespace std;

// Throw when a read of `bytes` bytes starting at `pos`, a position inside frame
// `f`, runs past the frame's end.
static void RequireWithinFrame(const Frame& f, const uint8_t* pos, size_t bytes)
{
	if (bytes > static_cast<size_t>(f.End - pos))
	{
		ostringstream msg;
		msg << "archive damaged: a read of " << bytes << " byte(s) runs past the end of \""
			<< f.Name << "\" (at offset 0x" << hex << uppercase << (pos - f.Base) << ")";

		throw runtime_error(msg.str());
	}
}

// Verify that a read of `bytes` bytes starting at `pos` stays inside the loaded
// buffer it belongs to. Offsets in these archives are read from the file itself,
// so a corrupt or truncated file can point anywhere; without this the readers
// would walk off the end of the buffer and crash. Throwing here turns that into
// a clean error caught by main.
//
// A child borrows a span of its parent's buffer, so its frame lies inside the
// parent's and a pointer past the child's end is still inside the parent's: only
// the reading object can say which buffer the read is supposed to stay in. When a
// reader is set (see ReaderScope) the read must lie in that reader's frame and
// nowhere else. With no reader the newest frame holding `pos` decides, so a child
// span wins over the parent it was carved from.
void ParseContext::CheckBounds(uint8_t* pos, size_t bytes)
{
	const Frame* reader = ReaderFrame();

	if (reader != nullptr)
	{
		if (pos < reader->Base || pos >= reader->End)
		{
			throw runtime_error("archive damaged: a file offset points outside the loaded data");
		}

		RequireWithinFrame(*reader, pos, bytes);

		return;
	}

	for (size_t i = Frames.size(); i-- > 0; )
	{
		const Frame& f = Frames[i];

		// A frame with no buffer (a dead one, or the echo-only frame) contains
		// no pointer, and is skipped before its null bounds are compared with
		// one: ordering a pointer against null is not defined.
		if (f.Base != nullptr && pos >= f.Base && pos < f.End)
		{
			RequireWithinFrame(f, pos, bytes);

			return;
		}
	}

	throw runtime_error("archive damaged: a file offset points outside the loaded data");
}

const Frame* ParseContext::ReaderFrame()
{
	if (Reader == 0)
	{
		return nullptr;
	}

	// The hint is right except just after a nested reader returned or a pop
	// squeezed the list; the list is sorted by id (see NextFrameId), so the miss
	// is a binary search, not a scan.
	if ((ReaderHint >= Frames.size()) || (Frames[ReaderHint].Id != Reader))
	{
		auto it = lower_bound(Frames.begin(), Frames.end(), Reader,
			[](const Frame& f, uint32_t id) { return f.Id < id; });

		ReaderHint = static_cast<size_t>(it - Frames.begin());

		if ((it == Frames.end()) || (it->Id != Reader))
		{
			return nullptr;
		}
	}

	// A dead frame, like the echo-only one, has no buffer: it is not a frame a
	// read can be held to.
	const Frame& f = Frames[ReaderHint];

	return (f.Base != nullptr) ? &f : nullptr;
}

int32_t ParseContext::ReadFixLen(uint8_t*& pos, size_t bytes, bool littleEndian, bool isSigned)
{
	CheckBounds(pos, bytes);

	int32_t result = 0;

	for (size_t i = 0; i < bytes; ++i)
	{
		result |= *pos++ << ((littleEndian ? i : bytes - i - 1) * 8);
	}

	if (isSigned && (result >= (1 << ((bytes * 8) - 1))))
	{
		result -= 1 << (bytes * 8);
	}

	return result;
}

int32_t ParseContext::ReadVarLen(uint8_t*& pos)
{
	int32_t result = 0;

	while (true)
	{
		CheckBounds(pos, 1);

		uint8_t b = *pos++;
		result = (result << 7) | (b & 0x7F);

		if (!(b & 0x80))
		{
			break;
		}
	}

	return result;
}

void WriteFixLen(vector<uint8_t>& out, uint32_t value, size_t bytes, bool littleEndian)
{
	for (size_t i = 0; i < bytes; ++i)
	{
		out.push_back(static_cast<uint8_t>(value >> ((littleEndian ? i : bytes - i - 1) * 8)));
	}
}

void WriteVarLen(vector<uint8_t>& out, uint32_t value)
{
	// Build the 7-bit groups least-significant first (the low group carries no
	// continue bit), then emit most-significant first -- the minimum-length form
	// ReadVarLen decodes back to the same value.
	uint8_t groups[5];
	size_t n = 0;

	groups[n++] = value & 0x7F;
	value >>= 7;

	while (value > 0)
	{
		groups[n++] = static_cast<uint8_t>((value & 0x7F) | 0x80);
		value >>= 7;
	}

	while (n-- > 0)
	{
		out.push_back(groups[n]);
	}
}

// Report something the converter could not fully handle. A bare call is
// per-item detail that only appears under -w (unchanged behaviour). When a
// noticeCategory is given, the site is also flagged as dropped/approximated
// content: it is tallied under that category and surfaced by default in the
// per-input FlushNotices summary, so a normal run tells the user what it left
// out even without -w. The verbose positional line below still needs -w. The
// IN/AT POSITION lines resolve the frame from the pointer itself (DiagFrame),
// so they name the buffer that owns the pointer, not whichever frame was pushed
// last.
void ParseContext::Warning(uint8_t* pos, string msg, const string& noticeCategory)
{
	if (!noticeCategory.empty())
	{
		++Notices[noticeCategory];
	}

	if (ShowWarnings)
	{
		const Frame* frame = DiagFrame(pos);

		ostringstream position;
		position << hex << setfill('0') << uppercase << setw(8) << (((frame != nullptr) && (frame->Base != nullptr)) ? pos - frame->Base : static_cast<ptrdiff_t>(0));

		EmitWarning(frame != nullptr ? frame->Name : string(), position.str(), msg);
	}
}

// Offset-taking overload (see the header). Identical to the pointer form except
// that AT POSITION is the caller-supplied value verbatim -- no frame is resolved
// for the position, which the emit walks need because they locate their
// diagnostics by a stored offset with no live pointer in hand. IN names the
// object doing the reading (the frame of the ReaderScope the walk runs under):
// the newest frame is only that object's own when nothing was pushed after it,
// and a sequence in a group is exported with the group's wave archives pushed
// above it. With no reader set it falls back to the newest frame. The
// `hex << setfill('0') << uppercase << setw(8)` formatting matches
// byte-for-byte, so a site that already resolved to its own buffer prints the
// same bytes through either overload.
void ParseContext::Warning(uint32_t position, string msg, const string& noticeCategory)
{
	if (!noticeCategory.empty())
	{
		++Notices[noticeCategory];
	}

	if (ShowWarnings)
	{
		const Frame* reader = ReaderFrame();

		ostringstream positionText;
		positionText << hex << setfill('0') << uppercase << setw(8) << position;

		EmitWarning(reader != nullptr ? reader->Name : (Frames.empty() ? string() : Frames.back().Name), positionText.str(), msg);
	}
}

// The one place a warning block is printed. The stream is left in hex,
// upper-case, zero-filled, as it always has been (FlushNotices restores it).
void ParseContext::EmitWarning(const string& in, const string& position, const string& msg)
{
	if (DeferringWarnings)
	{
		Deferred.push_back({ WarningTagMajor, WarningTagMinor, in, position, msg });

		return;
	}

	cerr << hex << setfill('0') << uppercase << endl;
	cerr << "WARNING IN\t" << in << endl;
	cerr << "AT POSITION\t0x" << position << endl;
	cerr << "MESSAGE\t\t" << msg << endl;
	cerr << endl;
}

void ParseContext::BeginDeferredWarnings()
{
	// One stretch at a time: beginning another while one is open prints what
	// the open one holds, so nothing held is ever dropped.
	if (DeferringWarnings)
	{
		FlushDeferredWarnings();
	}

	DeferringWarnings = ShowWarnings;
	WarningTagMajor = 0;
	WarningTagMinor = 0;
	Deferred.clear();
}

void ParseContext::SetWarningTag(uint32_t major, uint32_t minor)
{
	WarningTagMajor = major;
	WarningTagMinor = minor;
}

void ParseContext::FlushDeferredWarnings()
{
	DeferringWarnings = false;

	// The list is in the order the warnings were raised, so a stable sort on the
	// tag keeps that order within each tag.
	stable_sort(Deferred.begin(), Deferred.end(), [](const DeferredWarning& a, const DeferredWarning& b)
	{
		return (a.Major != b.Major) ? (a.Major < b.Major) : (a.Minor < b.Minor);
	});

	for (const DeferredWarning& w : Deferred)
	{
		EmitWarning(w.In, w.Position, w.Message);
	}

	Deferred.clear();
}

// Print the "content skipped or approximated" summary gathered while processing
// one top-level input, then reset for the next. Shown by default (independent of
// -w) so a normal run reports what it dropped; -w adds the per-item detail. A no
// -op when nothing was dropped, so clean archives stay quiet.
void ParseContext::FlushNotices(const string& inputName)
{
	if (Notices.empty())
	{
		return;
	}

	// Warning() leaves the stream in hex/uppercase/zero-fill; restore decimal.
	cerr << dec << nouppercase << setfill(' ') << endl;
	cerr << "NOTE\t\tcontent skipped or approximated in \"" << inputName
		<< "\" (use -w for per-item detail):" << endl;

	for (const auto& notice : Notices)
	{
		cerr << "\t\t" << setw(6) << notice.second << "  " << notice.first << endl;
	}

	cerr << endl;

	Notices.clear();
}

// Append a frame for a buffer a reader is about to parse, echo its name to
// stdout, and hand back the frame's id so the pushing object can remove exactly
// this frame when it dies.
uint32_t ParseContext::Push(string fileName, uint8_t* data, streamoff length)
{
	uint32_t id = NextFrameId++;

	Frames.push_back(Frame{ id, std::move(fileName), data, data + static_cast<size_t>(length) });

	cout << Frames.back().Name << endl;

	return id;
}

// Retire the frame with this id wherever it sits in the list, keeping the order
// of the others. An id that is not in the list -- 0, or a frame already popped
// -- is ignored, so a pop can never remove a frame the popper did not push.
void ParseContext::Pop(uint32_t frame)
{
	// The list is sorted by id (see NextFrameId), so the frame is found by
	// binary search however many are live.
	auto it = lower_bound(Frames.begin(), Frames.end(), frame,
		[](const Frame& f, uint32_t id) { return f.Id < id; });

	if ((it == Frames.end()) || (it->Id != frame) || it->Dead)
	{
		return;
	}

	// Erasing it would shift every later frame, and a parent's children die
	// oldest first -- an archive tears down tens of thousands of wave frames
	// that way -- so the frame is only marked dead and stripped of its buffer,
	// after which it contains no pointer. Dead frames are dropped from the end
	// at once, which keeps the newest frame a live one and leaves nothing
	// behind after a newest-first teardown, and are squeezed out of the middle
	// once they outnumber the live ones.
	it->Dead = true;
	it->Base = nullptr;
	it->End = nullptr;
	it->Name.clear();
	++DeadFrames;

	while (!Frames.empty() && Frames.back().Dead)
	{
		Frames.pop_back();
		--DeadFrames;
	}

	if ((DeadFrames > 64) && (DeadFrames > Frames.size() / 2))
	{
		Frames.erase(remove_if(Frames.begin(), Frames.end(), [](const Frame& f) { return f.Dead; }), Frames.end());
		DeadFrames = 0;
	}
}

const Frame* ParseContext::DiagFrame(const uint8_t* pos) const
{
	for (size_t i = Frames.size(); i-- > 0; )
	{
		const Frame& f = Frames[i];

		if (f.Base != nullptr && pos >= f.Base && pos < f.End)
		{
			return &f;
		}
	}

	return Frames.empty() ? nullptr : &Frames.back();
}

// Reject a failed or empty file open before its length is used to allocate a
// buffer. A missing/unreadable file yields a length of -1, which would
// otherwise become an enormous allocation and crash.
void ParseContext::RequireOpen(bool streamOk, streamoff length, const string& fileName)
{
	if (!streamOk || length <= 0)
	{
		throw runtime_error("could not open or read file (missing, empty, or unreadable): " + fileName);
	}
}

// Whether `name` is one Windows reads as a device instead of a file: CON, PRN,
// AUX, NUL, COM0-9 and LPT0-9 (also with the superscript digits 1-3), CONIN$ and
// CONOUT$, each with or without an extension ("CON.txt" is the console too) and
// whatever the case. The part before the first dot decides, trailing spaces
// dropped.
static bool IsReservedDeviceName(const string& name)
{
	string stem = name.substr(0, name.find('.'));

	while (!stem.empty() && stem.back() == ' ')
	{
		stem.pop_back();
	}

	for (char& c : stem)
	{
		c = static_cast<char>(toupper(static_cast<unsigned char>(c)));
	}

	if (stem == "CON" || stem == "PRN" || stem == "AUX" || stem == "NUL" || stem == "CONIN$" || stem == "CONOUT$")
	{
		return true;
	}

	if (stem.size() == 4 && (stem.compare(0, 3, "COM") == 0 || stem.compare(0, 3, "LPT") == 0) && isdigit(static_cast<unsigned char>(stem[3])))
	{
		return true;
	}

	// COM or LPT followed by a superscript 1, 2 or 3 (UTF-8: C2 B9, C2 B2, C2 B3).
	return stem.size() == 5 && (stem.compare(0, 3, "COM") == 0 || stem.compare(0, 3, "LPT") == 0)
		&& static_cast<unsigned char>(stem[3]) == 0xC2
		&& (static_cast<unsigned char>(stem[4]) == 0xB9 || static_cast<unsigned char>(stem[4]) == 0xB2 || static_cast<unsigned char>(stem[4]) == 0xB3);
}

// Replace, with an underscore, every byte of `text` that belongs to no well-formed
// UTF-8 sequence (the byte ranges of the Unicode Standard's Table 3-7: no stray
// continuation or lead byte, no overlong form, no surrogate, nothing past U+10FFFF).
// ASCII is well-formed and is never touched.
static void ReplaceInvalidUtf8(string& text)
{
	size_t i = 0;

	while (i < text.size())
	{
		unsigned char lead = static_cast<unsigned char>(text[i]);

		if (lead < 0x80)
		{
			++i;

			continue;
		}

		// The sequence length, and the range the byte after the lead must lie in
		// (every later byte is an ordinary 80..BF continuation).
		size_t length = 0;
		unsigned char low = 0x80;
		unsigned char high = 0xBF;

		if (lead >= 0xC2 && lead <= 0xDF) { length = 2; }
		else if (lead == 0xE0)            { length = 3; low = 0xA0; }
		else if (lead == 0xED)            { length = 3; high = 0x9F; }
		else if (lead >= 0xE1 && lead <= 0xEF) { length = 3; }
		else if (lead == 0xF0)            { length = 4; low = 0x90; }
		else if (lead == 0xF4)            { length = 4; high = 0x8F; }
		else if (lead >= 0xF1 && lead <= 0xF3) { length = 4; }

		bool whole = length != 0 && i + length <= text.size();

		for (size_t k = 1; whole && k < length; ++k)
		{
			unsigned char next = static_cast<unsigned char>(text[i + k]);

			whole = next >= ((k == 1) ? low : 0x80) && next <= ((k == 1) ? high : 0xBF);
		}

		if (whole)
		{
			i += length;
		}
		else
		{
			text[i++] = '_';
		}
	}
}

// Normalize an archive-supplied output name. First replace characters that are
// illegal in file names (the stored name is untrusted, and a path separator
// could otherwise let extraction escape the output directory). Then, if the
// name is only digits — an item the archive left unnamed, identified only by
// its id — give it a type prefix like "BANK_206" so it is recognizable and
// banks/wave-archives/etc. that share a number don't collide; an empty name is
// the same (it names nothing), and comes out "BANK_". Names that carry a real
// symbol from the archive are returned as-is, apart from the two rules that keep
// them usable as a file or folder name on every platform (the stored name is
// untrusted: a symbol of ".." made the folder above the archive's own the dump's
// destination):
//   - a trailing run of dots and spaces becomes underscores ("." is "_", ".." is
//     "__", "a." is "a_"): Windows strips them, so the name would not be the one
//     asked for, and a name that is only dots is the folder itself or its parent;
//   - a Windows device name (CON, NUL, COM1 ...) gets a leading underscore.
// A stored symbol is bytes and a file name is text: on Windows the name becomes
// UTF-16 (the build runs with a UTF-8 code page, src/caesar.manifest) and that
// conversion refuses bytes that are not UTF-8, while on Linux any byte would be a
// name. Every symbol in the corpus is plain ASCII, which this leaves as it was. A
// name that is valid UTF-8 (a symbol written in Japanese) is kept, and each byte
// that belongs to no well-formed UTF-8 sequence becomes an underscore, so one
// archive extracts to the same names on every platform.
//
// Context-free (a pure name transform), so it stays a free function through the
// fold rather than living on the context.
string TypedName(const string& name, const string& type)
{
	string clean = name;

	ReplaceInvalidUtf8(clean);

	for (char& c : clean)
	{
		if (c == '<' || c == '>' || c == ':' || c == '"' || c == '/' || c == '\\' ||
			c == '|' || c == '?' || c == '*' || static_cast<unsigned char>(c) < 0x20)
		{
			c = '_';
		}
	}

	bool digits = true;

	for (unsigned char c : clean)
	{
		if (!isdigit(c))
		{
			digits = false;

			break;
		}
	}

	if (digits)
	{
		return type + "_" + clean;
	}

	// The trailing dots and spaces: everything after the last other character.
	size_t keep = clean.find_last_not_of(". ");
	keep = (keep == string::npos) ? 0 : keep + 1;

	for (size_t i = keep; i < clean.size(); ++i)
	{
		clean[i] = '_';
	}

	if (IsReservedDeviceName(clean))
	{
		clean.insert(0, 1, '_');
	}

	return clean;
}

string FoldedName(string name)
{
	for (char& c : name)
	{
		c = static_cast<char>(tolower(static_cast<unsigned char>(c)));
	}

	return name;
}

vector<string> UniqueNames(const vector<pair<uint32_t, string>>& records)
{
	// The first claimant of a name (folded) owns it; a later record naming another
	// file is a collision, and one naming the same file is the same file again.
	map<string, uint32_t> owner;
	vector<bool> collides(records.size(), false);

	for (size_t i = 0; i < records.size(); ++i)
	{
		auto claim = owner.emplace(FoldedName(records[i].second), records[i].first);

		collides[i] = !claim.second && claim.first->second != records[i].first;
	}

	// Every name any record asks for is taken, so a suffixed name can never be the bare
	// name another record keeps; the suffixed ones are then handed out in record order.
	set<string> taken;

	for (const auto& claimed : owner)
	{
		taken.insert(claimed.first);
	}

	map<pair<string, uint32_t>, string> renamed;
	vector<string> unique;

	for (size_t i = 0; i < records.size(); ++i)
	{
		const string& name = records[i].second;

		if (!collides[i])
		{
			unique.push_back(name);

			continue;
		}

		// Records naming one file share the name the first of them was given.
		auto known = renamed.find({ FoldedName(name), records[i].first });

		if (known != renamed.end())
		{
			unique.push_back(known->second);

			continue;
		}

		string base = name + "_" + to_string(records[i].first);
		string candidate = base;

		for (unsigned attempt = 2; !taken.insert(FoldedName(candidate)).second; ++attempt)
		{
			candidate = base + "_" + to_string(attempt);
		}

		renamed[{ FoldedName(name), records[i].first }] = candidate;
		unique.push_back(candidate);
	}

	return unique;
}

void ParseContext::Analyse(string tag, uint32_t val)
{
	Log.push_back((Frames.empty() ? string() : Frames.back().Name) + "," + tag + "," + to_string(val));
}

void RequireWritten(const ostream& out, const string& path)
{
	if (!out)
	{
		throw runtime_error("could not write file (write failed or incomplete): " + path);
	}
}

void WriteFileBytes(const string& path, const uint8_t* data, size_t length)
{
	ofstream ofs(path, ofstream::binary);
	ofs.write(reinterpret_cast<const char*>(data), static_cast<streamsize>(length));
	ofs.close();

	RequireWritten(ofs, path);
}

void ParseContext::Dump(string fileName)
{
	ofstream ofs(fileName);
	ofs << "fileName,tag,val" << endl;

	for (size_t i = 0; i < Log.size(); ++i)
	{
		ofs << Log[i] << endl;
	}

	ofs.close();

	RequireWritten(ofs, fileName);
}
