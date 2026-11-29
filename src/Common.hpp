#pragma once

#include <cstdint>
#include <iomanip>
#include <ios>
#include <iostream>
#include <map>
#include <string>
#include <utility>
#include <vector>

// One entry on a ParseContext's frame list: the identity its pushing object
// pops by, the name diagnostics print, and the loaded buffer's extent
// CheckBounds validates against. Base is null for an echo-only frame (the Cbnk
// per-sample dump echo), which is backed by no buffer and contains no pointer.
// A frame whose object has died stays in the list for a while, marked Dead and
// stripped of its buffer (see ParseContext::Pop).
struct Frame
{
	uint32_t Id;
	std::string Name;
	uint8_t* Base;
	uint8_t* End;
	bool Dead = false;
};

// Normalize an archive-supplied output name (context-free; see the definition
// in Common.cpp for the rationale). The result is never empty and is safe as a
// file or folder name on every platform: it holds no path separator, is not "."
// or "..", does not end in a dot or space, is not a Windows device name, and is
// well-formed UTF-8 (a stored symbol is bytes; the ones that are not text in any
// encoding become underscores, so the same archive extracts to the same names on
// every platform and a Windows build never has to refuse one).
std::string TypedName(const std::string& name, const std::string& type);

// Lower-case a name's ASCII letters: the case-insensitive comparison Windows and
// macOS apply to file names, and so the one UniqueNames (and, after it, the group
// fallback check beside that pass) compares output names with, so a dump comes out
// the same on every platform.
std::string FoldedName(std::string name);

// Every output file goes through one of these, so a write the file system refuses
// is an error and never a silent success: it throws a runtime_error naming the
// file, which the run reports against its input and turns into a nonzero exit.
// RequireWritten is the check on its own, for a stream the caller wrote itself:
// call it after close() (a flush that fails sets the stream's state then), and
// it throws when the file never opened, a write failed or the flush did.
// WriteFileBytes is the whole write for the common case, a byte span dumped to
// `path` (created or replaced).
void RequireWritten(const std::ostream& out, const std::string& path);
void WriteFileBytes(const std::string& path, const uint8_t* data, size_t length);

// Give each record of one kind (wave archives, banks or groups) a name no other
// record of the kind shares. `records` are the kind's records in record order, each
// as the file id it names and its TypedName; the result is the name each is written
// under, in the same order. Two records collide when their names are equal
// ignoring ASCII case (Windows and macOS fold it, and a dump must come out the same
// on every platform) and they name different files; records naming one file id are
// one file and never collide (each keeps the name it was given; two spellings of
// one id differing only in case fold together harmlessly, the bytes being the same). The first claimant keeps its name, later ones get
// "<name>_<file id>", and a name no other record shares is never changed, so
// every non-colliding archive extracts exactly as before.
std::vector<std::string> UniqueNames(const std::vector<std::pair<uint32_t, std::string>>& records);

// The write side of the parse helpers -- exact inverses of ParseContext's
// ReadFixLen / ReadVarLen, appending onto a growing byte vector. Free functions
// (no ParseContext, no bounds context) because a serializer builds its own buffer
// rather than reading into loaded archive spans; they are the shared low-level
// emit primitives every format's Serialize() uses (Cseq's command stream today,
// Cbnk's tables next). WriteFixLen writes the low `bytes` bytes of `value`,
// little-endian by default or big-endian when littleEndian is false -- byte i
// carries the same shift ReadFixLen reads it from, so a signed value round-trips
// through its two's-complement low bytes. WriteVarLen emits the CANONICAL
// (minimum-length) 7-bits-per-byte encoding ReadVarLen decodes; the corpus scan
// proved every CSEQ VarLen argument is already canonical (3,268,437 args, 0
// non-canonical), so canonical output is byte-identical.
void WriteFixLen(std::vector<uint8_t>& out, uint32_t value, size_t bytes, bool littleEndian = true);
void WriteVarLen(std::vector<uint8_t>& out, uint32_t value);

// The mutable state a single parse threads through every reader, together with
// the helpers that read and diagnose against it: the frame list that names the
// loaded buffers and bounds-checks reads against them, the analysis Log, the
// per-input dropped/approximated Notices tally, and the -w flag. A fresh
// instance is created per top-level input in main and passed by reference
// (Csar -> Cgrp -> Cbnk/Cwar/Cwav/Cseq, mirroring the Options injection), which
// is what makes the readers reentrant. Because its lifetime is scoped to one
// input, every input behaves exactly as if it were the only argument on the
// command line -- no analysis Log rows or Notices bleed from one input into the
// next (the leaked cerr format flags, being on the stream rather than here,
// still carry across).
struct ParseContext
{
	bool ShowWarnings = false;

	// The pushed parse frames, oldest first. Every model object appends one in
	// its constructor (keeping the id Push returns) and removes exactly that
	// frame in its destructor, so a frame is always removed by the object that
	// pushed it however the objects die: the wave archives a Csar keeps alive
	// for its whole life sit above its own frame without disturbing it, and a
	// group whose children outlive it cannot leave its frame behind.
	std::vector<Frame> Frames;

	// The id the next Push hands out: never 0 (0 marks "no frame") and never
	// reused, so a stale id cannot name a fresh frame. Ids only grow and frames
	// are only appended, so the list is always sorted by id. (All of this holds
	// for the first 2^32 - 1 pushes of one context; an archive makes thousands.)
	uint32_t NextFrameId = 1;

	// How many frames in the list are dead and not yet squeezed out.
	size_t DeadFrames = 0;

	// The id of the frame whose object is reading right now, or 0 when nobody
	// said. A child borrows a span of its parent's buffer, so a read that starts
	// outside the child's own buffer can still land inside the parent's frame;
	// when a reader is set, CheckBounds holds the read to that reader's frame
	// alone. Set through a ReaderScope, never directly.
	uint32_t Reader = 0;

	// Where the reader's frame was last found in Frames. Only a hint -- a push,
	// a pop or a nested reader moves it -- verified against the frame's id on
	// every use, so a stale value costs one binary search and nothing else.
	size_t ReaderHint = 0;

	// Names the object doing the reading for the length of a block: sets Reader
	// to the given frame id on entry and puts the previous one back on the way
	// out, so a call into a child reads as the child and the return reads as the
	// parent again, however the block is left.
	struct ReaderScope
	{
		ParseContext& Ctx;
		uint32_t Previous;

		ReaderScope(ParseContext& ctx, uint32_t frame) : Ctx(ctx), Previous(ctx.Reader)
		{
			ctx.Reader = frame;
		}

		~ReaderScope()
		{
			Ctx.Reader = Previous;
		}

		ReaderScope(const ReaderScope&) = delete;
		ReaderScope& operator=(const ReaderScope&) = delete;
	};

	std::vector<std::string> Log;

	// Counts, per top-level input, of content that was skipped or approximated
	// (keyed by a human-readable category). Populated regardless of -w so the
	// summary in FlushNotices can be shown by default; the per-item positional
	// detail behind those counts still only prints with -w.
	std::map<std::string, size_t> Notices;

	// The frame a pointer-form diagnostic is positioned against: the newest
	// frame whose [Base, End) contains pos -- the buffer that owns the pointer
	// -- or, when no frame contains it, the newest frame; null only when there
	// is no frame at all.
	const Frame* DiagFrame(const uint8_t* pos) const;

	// The live frame of the current reader, or null when no reader is set or its
	// frame is gone (popped, or backed by no buffer).
	const Frame* ReaderFrame();

	template<typename T>
	bool Assert(uint8_t* pos, T expected, T found)
	{
		if (found != expected)
		{
			const Frame* frame = DiagFrame(pos);

			std::cerr << std::hex << std::setfill('0') << std::uppercase << std::endl;
			std::cerr << "ERROR IN\t" << (frame != nullptr ? frame->Name : std::string()) << std::endl;
			std::cerr << "AT POSITION\t0x" << std::setw(8) << (((frame != nullptr) && (frame->Base != nullptr)) ? pos - frame->Base : static_cast<std::ptrdiff_t>(0)) << std::endl;
			std::cerr << "EXPECTED\t0x" << std::setw(8) << expected << std::endl;
			std::cerr << "INSTEAD GOT\t0x" << std::setw(8) << found << std::endl;
			std::cerr << std::endl;

			return false;
		}

		return true;
	}

	template<typename T>
	void Error(uint8_t* pos, std::string expected, T found)
	{
		const Frame* frame = DiagFrame(pos);

		std::cerr << std::hex << std::setfill('0') << std::uppercase << std::endl;
		std::cerr << "ERROR IN\t" << (frame != nullptr ? frame->Name : std::string()) << std::endl;
		std::cerr << "AT POSITION\t0x" << std::setw(8) << (((frame != nullptr) && (frame->Base != nullptr)) ? pos - frame->Base : static_cast<std::ptrdiff_t>(0)) << std::endl;
		std::cerr << "EXPECTED\t" << expected << std::endl;
		std::cerr << "INSTEAD GOT\t0x" << std::setw(8) << found << std::endl;
		std::cerr << std::endl;
	}

	void Warning(uint8_t* pos, std::string msg, const std::string& noticeCategory = "");

	// Offset-taking overload: the caller supplies the AT POSITION value directly
	// (a buffer-relative offset) instead of a raw pointer, so the position never
	// depends on resolving a frame. Where a reader locates a warning by a stored
	// offset it already knows (e.g. Cseq's export over a parsed command map,
	// which holds no live pointer at all), pass it here and the AT POSITION line
	// is the true in-file offset. IN names the current reader's frame (the walk's
	// own object, see ReaderScope), or the newest frame when no reader is set, so
	// a caller outside a reader scope should prefer the pointer form whenever a
	// pointer into the buffer is in hand. Identical output format to the pointer
	// form.
	void Warning(uint32_t position, std::string msg, const std::string& noticeCategory = "");

	// Holding back the per-item -w lines of one stretch of work so they can be
	// printed in an order of the caller's choosing rather than the order they are
	// raised in. Between BeginDeferredWarnings and FlushDeferredWarnings, every
	// Warning that would print is kept instead, with the tag last set by
	// SetWarningTag and everything it prints (the reader's name and the position
	// are taken when it is raised, not when it is printed). The flush prints them
	// in tag order -- major, then minor -- and in the order they were raised within
	// one tag, in exactly the format Warning prints. Notice counts are taken when
	// a warning is raised, as always, so they never depend on the deferral; and
	// without -w nothing is kept at all.
	void BeginDeferredWarnings();
	void SetWarningTag(uint32_t major, uint32_t minor);
	void FlushDeferredWarnings();

	// Defers warnings for the length of a block and flushes them however the
	// block is left.
	struct DeferredWarningsScope
	{
		ParseContext& Ctx;

		explicit DeferredWarningsScope(ParseContext& ctx) : Ctx(ctx)
		{
			ctx.BeginDeferredWarnings();
		}

		~DeferredWarningsScope()
		{
			Ctx.FlushDeferredWarnings();
		}

		DeferredWarningsScope(const DeferredWarningsScope&) = delete;
		DeferredWarningsScope& operator=(const DeferredWarningsScope&) = delete;
	};

	void FlushNotices(const std::string& inputName);
	uint32_t Push(std::string fileName, uint8_t* data, std::streamoff length);
	void Pop(uint32_t frame);
	void RequireOpen(bool streamOk, std::streamoff length, const std::string& fileName);
	void CheckBounds(uint8_t* pos, size_t bytes);
	void Analyse(std::string tag, uint32_t val);
	void Dump(std::string fileName);

	int32_t ReadFixLen(uint8_t*& pos, size_t bytes, bool littleEndian = true, bool isSigned = false);
	int32_t ReadVarLen(uint8_t*& pos);

private:
	// One warning held back by the deferral: its tag, and the three things it
	// prints, already formatted.
	struct DeferredWarning
	{
		uint32_t Major;
		uint32_t Minor;
		std::string In;
		std::string Position;
		std::string Message;
	};

	bool DeferringWarnings = false;
	uint32_t WarningTagMajor = 0;
	uint32_t WarningTagMinor = 0;
	std::vector<DeferredWarning> Deferred;

	// Print one warning block, or keep it while warnings are deferred. position
	// is the AT POSITION value already formatted (eight upper-case hex digits).
	void EmitWarning(const std::string& in, const std::string& position, const std::string& msg);
};
