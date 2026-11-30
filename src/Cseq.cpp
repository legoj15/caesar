#include "Cseq.hpp"
#include "Common.hpp"
#include "SeqVm.hpp"
#include "VoiceModel.hpp"

#include "libsmfc/libsmfc.h"
#include "libsmfc/libsmfcx.h"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <filesystem>
#include <iterator>
#include <map>
#include <memory>
#include <set>
#include <stdexcept>
#include <string>
#include <vector>

using namespace std;

// Meta event type 0x06 = Marker. libsmfc has no named constant for it; it is
// used below to write the "loopStart"/"loopEnd" markers that express a
// whole-song loop, which loop-aware players (e.g. foobar2000's foo_midi) honor
// and DAWs display on the timeline.
static constexpr int SMF_META_MARKER = 0x06;

// The notices about notes of length 0, which only a voice model can measure.
static const char* const kZeroHeldCategory = "sounds held until the game stops them (written to the end of the sequence)";
static const char* const kZeroUnknownCategory = "zero-length notes of unknown length (no bank in the archive to measure them; written with length 0)";
static const char* const kZeroNoWaveCategory = "zero-length notes whose wave is not in the archive (they end at their release, or after one tick)";

// The value the sequencing VM reads from a variable the sequence never wrote:
// all three scopes (player, global, track) start at 0 (see SeqVm). This is a
// deliberate CONVERTER policy, not the hardware power-on value -- NW4R's
// DEFAULT_VARIABLE_VALUE is -1 for every scope, and on hardware the globals are
// static, seeded by the game via SetGlobalVariable and persisting across songs,
// neither of which a standalone converter can reproduce. 0 is the "game at rest
// / default section" value, and every conversion is deterministic. Named here
// for the notice that reports such a read.
static constexpr int16_t kVarInit = 0;

// The libsmfc writer silently returns false and drops an event when an argument
// is outside MIDI range (a control/program/master-volume value above 127, a
// pitch bend beyond +/-8192, a tempo out of the 24-bit range). The sequence
// stream can carry such values, so without checking the return the note or
// controller just vanishes with no trace. These wrappers surface a rejected
// event: they count a default-visible notice (grouped by kind) and, under -w,
// print the positional detail. Each returns the writer's own result so callers
// are unaffected. The category strings are shared so counts merge across sites.
// emitCtrl covers the channel controllers plus the value-carrying master volume,
// pitch bend and tempo events (all "parameter" writes), so its wording stays
// general rather than claiming every one is a MIDI control-change message.
static bool emitCtrl(ParseContext& Ctx, bool ok, uint32_t position)
{
	if (!ok)
	{
		Ctx.Warning(position, "control/parameter event out of MIDI range; dropped",
			"MIDI control/parameter events dropped (value out of range)");
	}

	return ok;
}

static bool emitProgram(ParseContext& Ctx, bool ok, uint32_t position)
{
	if (!ok)
	{
		Ctx.Warning(position, "program number out of MIDI range; dropped",
			"MIDI program changes dropped (value out of range)");
	}

	return ok;
}

// Clamp an already-resolved control/parameter value into 7-bit MIDI range,
// surfacing the approximation. A plain Uint8 argument is genuine sequence data
// in 0-255, so 128-255 clamps to 127 rather than dropping the write; the
// convert-time VM can also hand this a Var/Rnd-resolved s16 that is below 0,
// which clamps to 0. (Before the VM every argument reaching here was a literal
// value and only the high end was live -- the callers gated this on
// Suffix1 == None and let an unevaluated Rnd/Var stand-in drop through the
// emitCtrl notice instead; the value now arrives evaluated, so both ends are
// real and the caller no longer discriminates on the prefix.)
static int32_t clampCtrl(ParseContext& Ctx, int32_t value, uint32_t position)
{
	if (value > 127)
	{
		Ctx.Warning(position, "control/parameter value above MIDI range; clamped to 127",
			"MIDI control/parameter values clamped to 127 (above range)");

		return 127;
	}

	if (value < 0)
	{
		Ctx.Warning(position, "control/parameter value below MIDI range; clamped to 0",
			"MIDI control/parameter values clamped to 0 (below range)");

		return 0;
	}

	return value;
}

// A voice's pan is the SUM of three independent terms on hardware, not a single
// value: the bank note's own pan, the track's init pan (0xDC) and the track's pan
// (0xC0). The engine stores the latter two identically -- NW4R's MML parser reads
// each as a signed offset from centre (`pan = arg - 64`, `initPan = arg - 64`) and
// adds both into the voice's pan, so neither command overrides the other. caesar
// already exports the note term as the SF2 kPan generator, and a SoundFont player
// sums kPan with CC10 at the generator summing node -- the same additive model --
// so CC10 must carry exactly the other two terms and must not re-add the note pan.
// Writing either command's raw value straight to CC10 would clobber the other,
// which is why 0xDC needs this rather than a write of its own. The clamp is
// two-sided because two offsets in the same direction can push the sum past either
// end (each end is reached 54 times in the corpus), as the engine's own pan clamp
// does.
static int32_t combinePan(int32_t pan, int32_t initPan)
{
	return clamp(pan + initPan - 64, 0, 127);
}

vector<int32_t> ReadArgs(ParseContext& Ctx, uint8_t*& pos, ArgType argType, pair<int32_t, int32_t>* rndBounds)
{
	if (argType == ArgType::Uint8)
	{
		return { Ctx.ReadFixLen(pos, 1) };
	}
	else if (argType == ArgType::Int8)
	{
		return { Ctx.ReadFixLen(pos, 1, false, true) };
	}
	else if (argType == ArgType::Uint16)
	{
		return { Ctx.ReadFixLen(pos, 2, false) };
	}
	else if (argType == ArgType::Int16)
	{
		return { Ctx.ReadFixLen(pos, 2, false, true) };
	}
	else if (argType == ArgType::Rnd)
	{
		// A random range: two s16 bounds in file order (NOT necessarily
		// low-then-high -- corpus files carry both orders); the engine rolls a
		// fresh value between them per execution. The raw pair is retained in
		// the model (handed back through rndBounds), keeping the bytes lossless
		// and leaving the exporter's midpoint decision to the sequencing VM rather
		// than welding it into the parsed model here. A deterministic converter
		// must still pick one stand-in; caesar's is the range midpoint
		// ((lo + hi) / 2, C++ truncation toward zero), computed at emit in
		// resolveArg -- symmetric, so the unsorted order is irrelevant, and the
		// VM surfaces it as an approximation notice at the command site. The
		// value stored in Args is the first bound as an inert placeholder that
		// keeps the slot count intact; no consumer reads a Rnd slot's Args value
		// (every Rnd read goes through resolveArg, which uses the bounds).
		int32_t rndA = Ctx.ReadFixLen(pos, 2, false, true);
		int32_t rndB = Ctx.ReadFixLen(pos, 2, false, true);

		if (rndBounds)
		{
			*rndBounds = { rndA, rndB };
		}

		return { rndA };
	}
	else if (argType == ArgType::Var)
	{
		return { Ctx.ReadFixLen(pos, 1) };
	}
	else if (argType == ArgType::VarLen)
	{
		return { Ctx.ReadVarLen(pos) };
	}

	return { };
}

Cseq::Cseq(const string& fileName, uint8_t* data, streamoff length, ParseContext& ctx) : Ctx(ctx), FileName(fileName)
{
	Length = length;

	// The parent already holds these bytes -- the span its just-written .bcseq
	// was serialised from -- so borrow them directly instead of re-opening the
	// file we just wrote. A zero-length span is the same degenerate condition
	// the old file-path constructor rejected on an empty re-read (RequireOpen on
	// length <= 0); preserve that error identically, and fire it before the Push
	// echo so the stdout stream stays byte-for-byte unchanged.
	Ctx.RequireOpen(true, Length, FileName);

	Data = data;

	Frame = Ctx.Push(filesystem::path(FileName).filename().string(), Data, Length);
}

Cseq::~Cseq()
{
	Ctx.Pop(Frame);

	// Data is borrowed from the parent's buffer (freed by the parent, after this
	// child); do not delete it here.
}

// The set of track indices this entry uses, marked into trackUsed[16]. These
// archives pack many independent sequences into one shared DATA blob, so the
// tracks are gathered by following only the control flow reachable from this
// entry's start offset -- calls, jumps, conditional branches, and the tracks
// opened by 0x88 -- until each path ends at Fin/Return. A bank-wide scan would
// fold in OpenTracks belonging to unrelated entries: for a one-track sound
// effect sharing a bank with 16-track songs that wrongly reports 16 tracks in
// use, which would relocate track 9 or emit a rhythm-off SysEx and materialise
// empty SMF tracks the old converter never wrote. Track 0 (the entry's own
// start) is always in use. Over-approximates only along dead conditional
// branches, which is harmless for channel assignment. A 0x88 aimed at a track
// the sound's allocation mask leaves out, or at an index past 15, is neither
// marked nor followed: the engine finds no such track and does nothing, and
// Export does not convert it.
static void collectEntryTracks(const map<uint32_t, CseqCmd>& commands, uint32_t startOffset, uint32_t allocMask, bool trackUsed[16])
{
	trackUsed[0] = true;

	set<uint32_t> visited;
	vector<uint32_t> stack;
	stack.push_back(startOffset);

	while (!stack.empty())
	{
		auto it = commands.find(stack.back());
		stack.pop_back();

		while ((it != commands.end()) && !visited.count(it->first))
		{
			visited.insert(it->first);

			const CseqCmd& cmd = it->second;
			auto nextIt = next(it, 1);

			if (!cmd.Extended && (cmd.Cmd == 0x88))
			{
				bool allocated = !cmd.Args.empty() && (cmd.Args[0] >= 0) && (cmd.Args[0] < 16)
					&& ((allocMask & (1u << cmd.Args[0])) != 0);

				if (allocated)
				{
					trackUsed[cmd.Args[0]] = true;     // OpenTrack: this index plays
				}
				if (allocated && (cmd.Args.size() >= 2))
				{
					stack.push_back(cmd.Args[1]);      // explore the opened track
				}
				it = nextIt;
			}
			else if (!cmd.Extended && (cmd.Cmd == 0x89) && (cmd.Suffix3 != SuffixType::If))
			{
				it = commands.find(cmd.Args[0]);       // unconditional jump
			}
			else if (!cmd.Extended && (cmd.Cmd == 0x89) && (cmd.Suffix3 == SuffixType::If))
			{
				stack.push_back(cmd.Args[0]);          // conditional: the branch and
				it = nextIt;                           // the fall-through
			}
			else if (!cmd.Extended && (cmd.Cmd == 0x8A))
			{
				stack.push_back(cmd.Args[0]);          // call the subroutine, and
				it = nextIt;                           // continue after it returns
			}
			else if (!cmd.Extended && ((cmd.Cmd == 0xFF) || (cmd.Cmd == 0xFD)))
			{
				break;                                 // Fin / Return: path ends
			}
			else
			{
				it = nextIt;
			}
		}
	}
}

bool Cseq::Parse()
{
	ParseContext::ReaderScope reading(Ctx, Frame);

	uint8_t* pos = Data;

	if (!Ctx.Assert(pos, 0x43534551, Ctx.ReadFixLen(pos, 4, false))) { return false; }
	if (!Ctx.Assert(pos, 0xFEFF, Ctx.ReadFixLen(pos, 2))) { return false; }
	if (!Ctx.Assert(pos, 0x40, Ctx.ReadFixLen(pos, 2))) { return false; }

	Version = Ctx.ReadFixLen(pos, 4);

	if (!Ctx.Assert<uint64_t>(pos, Length, Ctx.ReadFixLen(pos, 4))) { return false; }
	if (!Ctx.Assert(pos, 0x2, Ctx.ReadFixLen(pos, 4))) { return false; }
	if (!Ctx.Assert(pos, 0x5000, Ctx.ReadFixLen(pos, 4))) { return false; }

	uint32_t dataOffset = Ctx.ReadFixLen(pos, 4);
	uint32_t dataLength = Ctx.ReadFixLen(pos, 4);

	if (!Ctx.Assert(pos, 0x5001, Ctx.ReadFixLen(pos, 4))) { return false; }

	uint32_t lablOffset = Ctx.ReadFixLen(pos, 4);
	uint32_t lablLength = Ctx.ReadFixLen(pos, 4);

	// Hold both sections to the sequence's own buffer. Every real sequence's DATA
	// and LABL sections end inside it (LABL exactly at its end), so a section that
	// runs past it is damaged, whatever else its words say. The lengths are used
	// only by Serialize, which pads its output out to them: a length near 2^32
	// would make it allocate gigabytes for a file of a few hundred bytes.
	Ctx.CheckBounds(Data + dataOffset, dataLength);
	Ctx.CheckBounds(Data + lablOffset, lablLength);

	// Retain the DATA-section offset on the model: Export derives every command
	// position (and every diagnostic AT POSITION) from it, without touching Data.
	// Retain the section lengths/offset too, for Serialize's exact reconstruction.
	// Only values the checks above accepted reach the model.
	DataOffset = dataOffset;
	DataLength = dataLength;
	LablOffset = lablOffset;
	LablLength = lablLength;

	pos = Data + lablOffset;

	if (!Ctx.Assert(pos, 0x4C41424C, Ctx.ReadFixLen(pos, 4, false))) { return false; }
	if (!Ctx.Assert<uint32_t>(pos, lablLength, Ctx.ReadFixLen(pos, 4))) { return false; }

	uint32_t lablCount = Ctx.ReadFixLen(pos, 4);

	vector<uint8_t*> lablOffsets;

	for (uint32_t i = 0; i < lablCount; ++i)
	{
		if (!Ctx.Assert(pos, 0x5100, Ctx.ReadFixLen(pos, 4))) { return false; }

		lablOffsets.push_back(Data + lablOffset + 8 + Ctx.ReadFixLen(pos, 4));
	}

	map<uint8_t*, CseqLabl> labls;

	// What Serialize writes for the label section: the count, the entry table,
	// and one record per ENTRY (the target, the name, its terminator and fill).
	// In every real sequence each entry has a record of its own and the total
	// fits the section (all of them re-serialise byte for byte). Entries can
	// also be made to share a record, and Serialize would then write that record
	// out once per entry: a few thousand entries naming one large record turn a
	// small file into hundreds of megabytes of output. A table that adds up to
	// more than its section holds is damaged.
	uint64_t lablBytes = 4 + static_cast<uint64_t>(lablCount) * 8;

	for (uint32_t i = 0; i < lablCount; ++i)
	{
		pos = lablOffsets[i];

		if (!Ctx.Assert(pos, 0x1F00, Ctx.ReadFixLen(pos, 4))) { return false; }

		CseqLabl labl;
		uint32_t labelTarget = Ctx.ReadFixLen(pos, 4);
		labl.Offset = Data + dataOffset + 8 + labelTarget;
		uint32_t nameLength = Ctx.ReadFixLen(pos, 4);
		Ctx.CheckBounds(pos, nameLength);

		lablBytes += 12 + static_cast<uint64_t>(nameLength);
		lablBytes += 4 - (lablBytes % 4);

		if ((lablBytes + 8) > lablLength)
		{
			throw runtime_error("archive damaged: a sequence's labels add up to more than its label section holds");
		}

		labl.Label = string(reinterpret_cast<const char*>(pos), nameLength);

		// The pointer-keyed map collapses labels that share a target (last wins),
		// which is what Export wants (one marker per offset); the full-fidelity list
		// keeps every entry in file order for Serialize.
		labls[labl.Offset] = labl;
		Labels.push_back({ labl.Label, labelTarget });
	}

	pos = Data + dataOffset;

	if (!Ctx.Assert(pos, 0x44415441, Ctx.ReadFixLen(pos, 4, false))) { return false; }
	if (!Ctx.Assert<uint32_t>(pos, dataLength, Ctx.ReadFixLen(pos, 4))) { return false; }

	// Build directly into the model's command map (keyed by DATA+8-relative
	// offset). Export reads it back; nothing here reorders parse.
	auto& commands = Commands;

	while (pos < (Data + dataOffset + dataLength))
	{
		uint32_t offset = static_cast<uint32_t>(pos - 8 - dataOffset - Data);
		CseqCmd cmd;
		cmd.Offset = offset;

		if (labls.count(pos))
		{
			cmd.Label = labls[pos].Label;
		}

		uint8_t statusByte = Ctx.ReadFixLen(pos, 1);

		if (statusByte == 0xA2)
		{
			cmd.Suffix3 = SuffixType::If;

			statusByte = Ctx.ReadFixLen(pos, 1);
		}

		if (statusByte == 0xA3)
		{
			cmd.Suffix2 = SuffixType::Time;
			cmd.Arg2 = ArgType::Int16;

			statusByte = Ctx.ReadFixLen(pos, 1);
		}
		else if (statusByte == 0xA4)
		{
			cmd.Suffix2 = SuffixType::TimeRnd;
			cmd.Arg2 = ArgType::Rnd;

			statusByte = Ctx.ReadFixLen(pos, 1);
		}
		else if (statusByte == 0xA5)
		{
			cmd.Suffix2 = SuffixType::TimeVar;
			cmd.Arg2 = ArgType::Var;

			statusByte = Ctx.ReadFixLen(pos, 1);
		}

		if (statusByte == 0xA0)
		{
			cmd.Suffix1 = SuffixType::Rnd;
			cmd.Arg1 = ArgType::Rnd;

			statusByte = Ctx.ReadFixLen(pos, 1);
		}
		else if (statusByte == 0xA1)
		{
			cmd.Suffix1 = SuffixType::Var;
			cmd.Arg1 = ArgType::Var;

			statusByte = Ctx.ReadFixLen(pos, 1);
		}

		cmd.Cmd = statusByte;

		if (statusByte < 0x80)
		{
			cmd.Args.push_back(Ctx.ReadFixLen(pos, 1));

			if (cmd.Arg1 == ArgType::None)
			{
				cmd.Arg1 = ArgType::VarLen;
			}

			vector<int32_t> args = ReadArgs(Ctx, pos, cmd.Arg1, &cmd.Arg1Rnd);

			cmd.Args.insert(cmd.Args.end(), args.begin(), args.end());
		}
		else if ((statusByte == 0x80) || (statusByte == 0x81))
		{
			if (cmd.Arg1 == ArgType::None)
			{
				cmd.Arg1 = ArgType::VarLen;
			}

			vector<int32_t> args = ReadArgs(Ctx, pos, cmd.Arg1, &cmd.Arg1Rnd);

			cmd.Args.insert(cmd.Args.end(), args.begin(), args.end());
		}
		else if (statusByte == 0x88)
		{
			cmd.Args.push_back(Ctx.ReadFixLen(pos, 1));
			cmd.Args.push_back(Ctx.ReadFixLen(pos, 3, false));
		}
		else if ((statusByte == 0x89) || (statusByte == 0x8A))
		{
			cmd.Args.push_back(Ctx.ReadFixLen(pos, 3, false));
		}
		// 0x90 and 0x96 are not CTR opcodes either (they exist only as
		// extended second-bytes; verified against CtrCafe.cs). The original
		// author probed them here with a guessed 2-byte length, which -- like
		// 0xB7-0xBC below -- could only paper over an upstream desync. They
		// now fall through to the unknown-command error at the end.
		else if ((statusByte >= 0xB0) && (statusByte <= 0xDF))
		{
			// 0xB7-0xBC are not CTR opcodes -- the plain command map jumps
			// 0xB6 -> 0xBD (verified against CtrCafe.cs). They used to be a
			// 1-byte catch-all here, but consuming a guessed length for a byte
			// that cannot legitimately appear only perpetuates whatever
			// upstream desync produced it: fail fast like any other unknown
			// byte. Zero corpus occurrences.
			if ((statusByte >= 0xB7) && (statusByte <= 0xBC))
			{
				Ctx.Error(pos - 1, "A valid command", statusByte);

				return false;
			}

			// Every command in this range reads one argument through ReadArgs,
			// honouring a Rnd/Var prefix's argument form; only the default type
			// differs. The old code gave 0xB2/0xBF/0xC7/0xC8/0xC9/0xCC/0xCE/
			// 0xDF a bare 1-byte read that ignored the prefix, so a Rnd's
			// 4-byte range was read as 1 byte and every later command in the
			// track misframed (the second wrong-arg-count hazard; zero corpus
			// occurrences).
			if ((statusByte == 0xB1) || (statusByte == 0xC3) || (statusByte == 0xC4) || (statusByte == 0xD0) || (statusByte == 0xD1) || (statusByte == 0xD2) || (statusByte == 0xD3))
			{
				if (cmd.Arg1 == ArgType::None)
				{
					cmd.Arg1 = ArgType::Int8;
				}
			}
			else if (statusByte == 0xD6)
			{
				// Print var names a variable slot, so the plain argument is a
				// var index.
				if (cmd.Arg1 == ArgType::None)
				{
					cmd.Arg1 = ArgType::Var;
				}
			}
			else if (cmd.Arg1 == ArgType::None)
			{
				cmd.Arg1 = ArgType::Uint8;
			}

			vector<int32_t> args = ReadArgs(Ctx, pos, cmd.Arg1, &cmd.Arg1Rnd);

			cmd.Args.insert(cmd.Args.end(), args.begin(), args.end());

			// Mod type (0xCC) selects the track LFO target. This used to be a
			// hard error for values above 2, but that is stricter than the
			// hardware: NW4R stores the byte unvalidated and its routing
			// if-chain simply applies no LFO to an out-of-range target, so the
			// console plays such a file (LFO silent) where caesar refused it
			// outright. Notice and continue; the emit handler suppresses the
			// pitch-vibrato CCs for any non-pitch target, which is exactly the
			// audible result. Only a literal argument can be range-checked here;
			// a Var/Rnd target is known only at emit, where the VM's resolved
			// value drives the same suppression. Zero corpus occurrences.
			if ((statusByte == 0xCC) && (cmd.Suffix1 == SuffixType::None) && (cmd.Args.back() > 2))
			{
				Ctx.Warning(pos - 1, "mod type above 2; the engine applies no LFO",
					"mod type out of range (engine applies no LFO)");
			}
		}
		else if ((statusByte == 0xE0) || (statusByte == 0xE1) || (statusByte == 0xE3) || (statusByte == 0xE4))
		{
			if (cmd.Arg1 == ArgType::None)
			{
				cmd.Arg1 = ArgType::Int16;
			}

			vector<int32_t> args = ReadArgs(Ctx, pos, cmd.Arg1, &cmd.Arg1Rnd);

			cmd.Args.insert(cmd.Args.end(), args.begin(), args.end());
		}
		else if (statusByte == 0xF0)
		{
			cmd.Extended = true;

			statusByte = Ctx.ReadFixLen(pos, 1);

			// Record the extended opcode itself. Cmd used to stay 0xF0 here,
			// which matched nothing in the walk's Extended branch, so every
			// extended command (353k setvar, 210k cmp_eq, ... corpus-wide)
			// fell through it silently -- not even its "not implemented"
			// warning could fire.
			cmd.Cmd = statusByte;

			if (((statusByte >= 0x80) && (statusByte <= 0x8B)) || ((statusByte >= 0x90) && (statusByte <= 0x95)))
			{
				vector<int32_t> args1 = ReadArgs(Ctx, pos, ArgType::Var);

				cmd.Args.insert(cmd.Args.end(), args1.begin(), args1.end());

				if (cmd.Arg1 == ArgType::None)
				{
					cmd.Arg1 = ArgType::Int16;
				}

				vector<int32_t> args2 = ReadArgs(Ctx, pos, cmd.Arg1, &cmd.Arg1Rnd);

				cmd.Args.insert(cmd.Args.end(), args2.begin(), args2.end());
			}
			else if ((statusByte >= 0xA0) && (statusByte <= 0xB1))
			{
				if (cmd.Arg1 == ArgType::None)
				{
					cmd.Arg1 = ArgType::Uint8;
				}

				vector<int32_t> args = ReadArgs(Ctx, pos, cmd.Arg1, &cmd.Arg1Rnd);

				cmd.Args.insert(cmd.Args.end(), args.begin(), args.end());

				// mod2/3/4 type (0xA4/0xAA/0xB0) needs no range validation:
				// the engine stores the target unvalidated (out of range =
				// no LFO applied), and the whole mod2-4 family is dropped at
				// emit with a notice anyway. The old hard error was stricter
				// than hardware, and these three also used to read a bare
				// byte that ignored a Rnd/Var prefix's argument form -- the
				// same wrong-arg-count desync as the plain fixed-1-byte
				// group. Both fixed; the shared ReadArgs above is all that
				// is needed.
			}
			else if (statusByte == 0xE0)
			{
				if (cmd.Arg1 == ArgType::None)
				{
					cmd.Arg1 = ArgType::Uint16;
				}

				vector<int32_t> args = ReadArgs(Ctx, pos, cmd.Arg1, &cmd.Arg1Rnd);

				cmd.Args.insert(cmd.Args.end(), args.begin(), args.end());
			}
			else if ((statusByte >= 0xE1) && (statusByte <= 0xE6))
			{
				if (cmd.Arg1 == ArgType::None)
				{
					cmd.Arg1 = ArgType::Int16;
				}

				vector<int32_t> args = ReadArgs(Ctx, pos, cmd.Arg1, &cmd.Arg1Rnd);

				cmd.Args.insert(cmd.Args.end(), args.begin(), args.end());
			}
			else
			{
				Ctx.Error(pos - 1, "A valid extended command", statusByte);

				return false;
			}
		}
		else if ((statusByte == 0xFB) || (statusByte == 0xFC) || (statusByte == 0xFD) || (statusByte == 0xFF))
		{
			// These commands take no arguments
		}
		else if (statusByte == 0xFE)
		{
			cmd.Args.push_back(Ctx.ReadFixLen(pos, 2, false));
		}
		else
		{
			Ctx.Error(pos - 1, "A valid command", statusByte);

			return false;
		}

		// The Time (_t) suffix appends a trailing s16 ramp duration (or its
		// Rnd/Var form) AFTER the command's own arguments -- for any command
		// the prefix byte can precede, not just 0xB0-0xDF, which is all the
		// old placement inside that branch consumed. A _t on a note, tempo,
		// sweep or extended command left those 2+ bytes unread and misframed
		// every later command in the track (the first wrong-arg-count hazard;
		// zero corpus occurrences -- all ~473k observed _t sit in the safe
		// range). Error paths above return before reaching this, as before.
		if (cmd.Arg2 != ArgType::None)
		{
			vector<int32_t> args = ReadArgs(Ctx, pos, cmd.Arg2, &cmd.Arg2Rnd);

			cmd.Args.insert(cmd.Args.end(), args.begin(), args.end());
		}

		commands[offset] = cmd;
	}

	return true;
}

// Emit one argument, the exact inverse of ReadArgs. For a random range the two
// raw s16 bounds are written verbatim in file order (big-endian, as ReadArgs read
// them) from the retained pair -- `value` is unused there. Fixed-width command
// arguments are big-endian (CSEQ command-stream convention); the single-byte and
// VarLen forms carry no endianness. Signed values (Int8/Int16) round-trip through
// their two's-complement low bytes.
static void emitArg(vector<uint8_t>& out, ArgType type, int32_t value, const pair<int32_t, int32_t>& rnd)
{
	switch (type)
	{
		case ArgType::Uint8:
		case ArgType::Int8:
		case ArgType::Var:
			WriteFixLen(out, static_cast<uint32_t>(value), 1);
			break;
		case ArgType::Uint16:
		case ArgType::Int16:
			WriteFixLen(out, static_cast<uint32_t>(value), 2, false);
			break;
		case ArgType::VarLen:
			WriteVarLen(out, static_cast<uint32_t>(value));
			break;
		case ArgType::Rnd:
			WriteFixLen(out, static_cast<uint32_t>(rnd.first), 2, false);
			WriteFixLen(out, static_cast<uint32_t>(rnd.second), 2, false);
			break;
		case ArgType::None:
			break;
	}
}

// Serialize one command, the inverse of the Parse dispatch: the prefix bytes in
// the SAME order Parse reads them (If 0xA2, then the Time family 0xA3/A4/A5, then
// Rnd/Var 0xA0/A1), the status byte (0xF0 + opcode for an extended command), the
// command's own arguments in the layout Parse built into Args, then the trailing
// _t (Arg2) argument. The Suffix1-governed Arg1 value lives at the Args slot Parse
// wrote it to (after the note velocity / extended var-index where present); a Rnd
// slot's real data is the retained bound pair, so `arg(slot)` there is only the
// inert placeholder emitArg ignores.
static void serializeCmd(vector<uint8_t>& out, const CseqCmd& cmd)
{
	if (cmd.Suffix3 == SuffixType::If) { out.push_back(0xA2); }

	if      (cmd.Suffix2 == SuffixType::Time)    { out.push_back(0xA3); }
	else if (cmd.Suffix2 == SuffixType::TimeRnd) { out.push_back(0xA4); }
	else if (cmd.Suffix2 == SuffixType::TimeVar) { out.push_back(0xA5); }

	if      (cmd.Suffix1 == SuffixType::Rnd) { out.push_back(0xA0); }
	else if (cmd.Suffix1 == SuffixType::Var) { out.push_back(0xA1); }

	uint8_t c = cmd.Cmd;

	if (cmd.Extended)
	{
		out.push_back(0xF0);
	}

	out.push_back(c);

	auto arg = [&](size_t slot) -> int32_t
	{
		return (slot < cmd.Args.size()) ? cmd.Args[slot] : 0;
	};

	if (!cmd.Extended)
	{
		if (c < 0x80)
		{
			WriteFixLen(out, static_cast<uint32_t>(arg(0)), 1);   // velocity
			emitArg(out, cmd.Arg1, arg(1), cmd.Arg1Rnd);
		}
		else if ((c == 0x80) || (c == 0x81))
		{
			emitArg(out, cmd.Arg1, arg(0), cmd.Arg1Rnd);
		}
		else if (c == 0x88)
		{
			WriteFixLen(out, static_cast<uint32_t>(arg(0)), 1);   // track index
			WriteFixLen(out, static_cast<uint32_t>(arg(1)), 3, false);
		}
		else if ((c == 0x89) || (c == 0x8A))
		{
			WriteFixLen(out, static_cast<uint32_t>(arg(0)), 3, false);
		}
		else if (((c >= 0xB0) && (c <= 0xDF)) || (c == 0xE0) || (c == 0xE1) || (c == 0xE3) || (c == 0xE4))
		{
			emitArg(out, cmd.Arg1, arg(0), cmd.Arg1Rnd);
		}
		else if (c == 0xFE)
		{
			WriteFixLen(out, static_cast<uint32_t>(arg(0)), 2, false);
		}
		// 0xFB / 0xFC / 0xFD / 0xFF: no arguments.
	}
	else
	{
		if (((c >= 0x80) && (c <= 0x8B)) || ((c >= 0x90) && (c <= 0x95)))
		{
			WriteFixLen(out, static_cast<uint32_t>(arg(0)), 1);   // target var index
			emitArg(out, cmd.Arg1, arg(1), cmd.Arg1Rnd);
		}
		else if (((c >= 0xA0) && (c <= 0xB1)) || (c == 0xE0) || ((c >= 0xE1) && (c <= 0xE6)))
		{
			emitArg(out, cmd.Arg1, arg(0), cmd.Arg1Rnd);
		}
	}

	// The trailing _t ramp (Arg2), appended by Parse after the command's own args;
	// its non-Rnd value is the last element Parse pushed, its Rnd bounds the pair.
	if (cmd.Arg2 != ArgType::None)
	{
		emitArg(out, cmd.Arg2, cmd.Args.empty() ? 0 : cmd.Args.back(), cmd.Arg2Rnd);
	}
}

vector<uint8_t> Cseq::Serialize()
{
	// 1. The DATA command stream: emit every command in offset order, then keep
	//    exactly DataLength - 8 bytes. Parse walks the 0x20 section padding as
	//    phantom note commands that read up to two bytes past the section into
	//    LABL; serialize reproduces that whole parsed byte range exactly, so its
	//    leading DataLength - 8 bytes are the original DATA content and the tail
	//    (the LABL spill) is sliced off -- reconstructed independently below.
	vector<uint8_t> cmdBytes;

	for (const auto& kv : Commands)
	{
		serializeCmd(cmdBytes, kv.second);
	}

	uint32_t dataContent = (DataLength >= 8) ? (DataLength - 8) : 0;

	// 2. The LABL symbol section body (everything after its 8-byte header): the
	//    label count, the 0x5100 entry table, then the 0x1F00 records. Emitted in
	//    the file order the model retained (the corpus stores them name-sorted, but
	//    reproducing the stored order verbatim needs no such assumption and keeps
	//    duplicate-target entries the pointer-keyed parse map would drop). Each
	//    record is the target offset (a command's own DATA+8-relative offset) plus
	//    the name, null-terminated and zero-padded so the next record starts
	//    4-byte aligned.
	vector<uint8_t> lablBody;
	WriteFixLen(lablBody, static_cast<uint32_t>(Labels.size()), 4);   // label count

	// Reserve the entry table (8 bytes each); backfilled once record offsets are
	// known. A record's relative offset is measured from the LABL header end
	// (LablOffset + 8), which is exactly its offset within this body vector.
	size_t entryTable = lablBody.size();
	lablBody.resize(entryTable + Labels.size() * 8, 0);

	vector<uint32_t> recordOffsets;

	for (const auto& label : Labels)
	{
		recordOffsets.push_back(static_cast<uint32_t>(lablBody.size()));

		WriteFixLen(lablBody, 0x1F00, 4);
		WriteFixLen(lablBody, label.second, 4);                      // target offset
		WriteFixLen(lablBody, static_cast<uint32_t>(label.first.size()), 4);
		lablBody.insert(lablBody.end(), label.first.begin(), label.first.end());

		// LablOffset + 8 is 4-aligned, so the body offset's low two bits equal the
		// absolute offset's: one null terminator plus alignment fill, 1-4 bytes.
		lablBody.insert(lablBody.end(), 4 - (lablBody.size() % 4), 0);
	}

	for (size_t k = 0; k < Labels.size(); ++k)
	{
		vector<uint8_t> entry;
		WriteFixLen(entry, 0x5100, 4);
		WriteFixLen(entry, recordOffsets[k], 4);
		copy(entry.begin(), entry.end(), lablBody.begin() + entryTable + k * 8);
	}

	// 3. Assemble the file positionally from the retained framing words. Header
	//    (0x40), DATA at DataOffset, LABL at LablOffset -- sections are contiguous
	//    and 0x20-padded in the corpus, so the pad-to-offset loops are the zero
	//    fill the format carries; the file-length word is the final size.
	vector<uint8_t> out;

	WriteFixLen(out, 0x43534551, 4, false);   // 'CSEQ'
	WriteFixLen(out, 0xFEFF, 2);              // byte-order mark
	WriteFixLen(out, 0x40, 2);                // header size
	WriteFixLen(out, Version, 4);
	size_t fileLenPos = out.size();
	WriteFixLen(out, 0, 4);                   // file length (patched below)
	WriteFixLen(out, 2, 4);                   // block count (DATA + LABL)
	WriteFixLen(out, 0x5000, 4);
	WriteFixLen(out, DataOffset, 4);
	WriteFixLen(out, DataLength, 4);
	WriteFixLen(out, 0x5001, 4);
	WriteFixLen(out, LablOffset, 4);
	WriteFixLen(out, LablLength, 4);

	while (out.size() < DataOffset) { out.push_back(0); }

	out.push_back('D'); out.push_back('A'); out.push_back('T'); out.push_back('A');
	WriteFixLen(out, DataLength, 4);

	if (cmdBytes.size() > dataContent)
	{
		cmdBytes.resize(dataContent);
	}

	out.insert(out.end(), cmdBytes.begin(), cmdBytes.end());

	while (out.size() < static_cast<size_t>(LablOffset)) { out.push_back(0); }

	out.push_back('L'); out.push_back('A'); out.push_back('B'); out.push_back('L');
	WriteFixLen(out, LablLength, 4);
	out.insert(out.end(), lablBody.begin(), lablBody.end());

	while ((out.size() - LablOffset) < static_cast<size_t>(LablLength)) { out.push_back(0); }

	// Backfill the file-length word now that the full size is known (little-endian,
	// matching the header read).
	uint32_t fileLen = static_cast<uint32_t>(out.size());
	out[fileLenPos + 0] = static_cast<uint8_t>(fileLen);
	out[fileLenPos + 1] = static_cast<uint8_t>(fileLen >> 8);
	out[fileLenPos + 2] = static_cast<uint8_t>(fileLen >> 16);
	out[fileLenPos + 3] = static_cast<uint8_t>(fileLen >> 24);

	return out;
}

namespace
{
	// MIDI channel 9: the channel GM/GS players reserve for percussion (see the
	// channel map in CseqMidiSink's constructor).
	constexpr int DRUM_CHANNEL = 9;

	// The MIDI channel-mode controller "All Sound Off": every voice of the
	// channel stops at once, release tails included, and nothing else changes
	// (libsmfcx.h names no constant for it).
	constexpr int CC_ALL_SOUND_OFF = 120;

	// Roland GS DT1 (F0 41 10 42 12 <addr> <data> <sum> F7): address 40 10 15 is
	// part 10's "Use for Rhythm Part", data 00 = OFF (a normal melodic part);
	// checksum 1B = (128 - ((0x40+0x10+0x15+0x00) & 0x7F)) & 0x7F. Emitted lazily
	// (see the note handler), just before track 9's first note, so it never
	// materialises an SMF track the note itself would not have created.
	static const uint8_t gsRhythmPartOff[] =
		{ 0xF0, 0x41, 0x10, 0x42, 0x12, 0x40, 0x10, 0x15, 0x00, 0x1B, 0xF7 };

	// The plain notes the running routine of a track wrote without waiting for
	// them (note-wait off): each goes on sounding after the command that wrote
	// it, so it can still be sounding when the track reaches Fin, a mute that
	// releases it (0xDD modes 2 and 3), a tie edge (0xC8) or mono on (0xB2),
	// where the console releases it. That tick
	// is not known when a note is written, so the note's span is kept here and
	// its end moved then (see releaseNotes). A note the track waits for ends at
	// or before any later command and is not kept. The list starts empty for
	// every routine.
	struct UnwaitedNote
	{
		uint32_t start;
		uint32_t end;
		int32_t key;
		int32_t channel;
	};

	using CseqCmdIt = map<uint32_t, CseqCmd>::const_iterator;

	// The MIDI side of Cseq::Export: everything that turns an executed command
	// into events in the .mid, or into a notice about what the .mid cannot carry.
	// The sequencing VM decides which command runs on which track at which tick
	// (opens and their outcomes, the [If] gate, the variables, argument
	// resolution and control flow); CseqExportDriver hands each command here.
	// Every SMF event for track index k goes to SMF track k, so the state behind
	// those events is kept per index, for the whole sequence: only a routine of
	// index k ever changes emit[k].
	class CseqMidiSink
	{
	public:
		// Creates the SMF and lays out the channel map for the entry that starts
		// at entryStart (a command offset) under the sound's allocation mask.
		CseqMidiSink(ParseContext& ctx, const map<uint32_t, CseqCmd>& commands, uint32_t dataOffset,
			uint32_t entryStart, uint32_t allocMask);
		~CseqMidiSink();

		CseqMidiSink(const CseqMidiSink&) = delete;
		CseqMidiSink& operator=(const CseqMidiSink&) = delete;

		// `track` starts a new routine: its own bookkeeping (the notes it wrote
		// without waiting, the ticks its commands were reached at) starts empty.
		// cutOffActive/release: whether a later 0x88 closes this routine, and the
		// tick of that 0x88, where the console releases what the track sounds.
		void beginRun(int track, bool cutOffActive, uint32_t release);

		// `track` reached the command at `it` (before the [If] gate): its tick is
		// recorded for a later loop marker, and its label written.
		void reach(int track, uint32_t tick, CseqCmdIt it);

		// `track` executed the command at `it` at `tick`. arg is its primary
		// argument as the VM resolved it (before any clamp); noteWait is the
		// track's note-wait flag as the command starts. Commands the VM consumes
		// (rest time, OpenTrack, Jump, Call, note-wait, Return, AllocTrack, Fin,
		// the variable ops and comparisons) come here too and emit only what they
		// share with every command (the _t notice, a negative-length notice).
		// zeroLengthAs, when positive, is the length in ticks a note of length 0
		// is written with (what a voice model measured for it).
		void command(int track, uint32_t tick, CseqCmdIt it, int32_t arg, bool noteWait, int32_t zeroLengthAs = 0);

		// Whether `track` is in tie mode (its notes are tie segments, whatever
		// their length).
		bool tieMode(int track) const { return emit[track].tieOn; }

		// Whether the command last handed to command() put a note into the .mid (or
		// into a tie's voice). False for anything that is not a note, for a note of
		// a muted track, and for one whose velocity cannot be written (out of range,
		// or 0 as written or after a velocity range).
		bool wroteNote() const { return noteWritten; }

		// `track` is still running when the conversion stops at endTick, held by
		// a sound only the game would stop: a held tie closes at endTick, and at
		// least minHold ticks after it began, with a notice. Returns the tick the
		// track's end timing has to cover.
		uint32_t closeHeld(int track, uint32_t endTick, uint32_t minHold);

		// Close the open tie segment of `track` at `end`.
		void closeTie(int track, uint32_t end);

		// The console closes `track` at a 0x88 that opens it again, at `release`:
		// a held tie closes there, one tick later if it only began there.
		void closeTieAtRelease(int track, uint32_t release);

		// The console releases what `track` is sounding at `tick`: a Fin, a mute
		// that does (0xDD modes 2 and 3), a tie edge (0xC8) or mono on (0xB2). Each note the routine wrote without
		// waiting for it that would still sound ends here instead.
		void releaseNotes(int track, uint32_t tick);

		// `track` ended at a whole-song loop point at `tick`: mark the loop span.
		// `start` is the offset the loop begins at -- the target a jump back
		// names, or the 0xD4 itself of a counted loop whose count is 0 (its 0xFC
		// names nothing). Marked only when the routine's record
		// holds that command's tick; the EMIDI pair a counted loop writes is a
		// loop marker without the span.
		void wholeSongLoop(int track, uint32_t tick, uint32_t start);

		// A routine of `track` ended at endTick: fold it into the index's end-tick
		// maximum.
		void foldEnd(int track, uint32_t endTick);

		// Set the end timing of SMF track `track` from that maximum.
		void setEndTiming(int track);

		// The OpenTrack notices, at the 0x88's position (pos).
		void openUnallocated(uint32_t pos);
		void openCapRefused(uint32_t pos);
		void openIndexRange(uint32_t pos);

		// An open whose target (at pos) is no command boundary.
		void openBadOffset(uint32_t pos);

		// An open (at pos) that found its track already ended.
		void openGone(uint32_t pos);

		// Default the timebase if no command set one, and write the file.
		void write(const string& path);

	private:
		struct TrackEmit
		{
			// Kept for the whole sequence.
			//
			// The track's two pan terms, in raw command units (64 = centre), which
			// the engine sums into one voice pan (see combinePan). Both start at the value
			// the engine initialises them to, so a track that never sends init pan emits
			// CC10 == its pan and converts byte-identically.
			int32_t trackPan = 64;
			int32_t trackInitPan = 64;
			// The track LFO's target (0xCC): 0 = pitch (the engine default), 1 = volume
			// (tremolo), 2 = pan (auto-pan). The pitch-vibrato CCs (CC1/76/77/78) only
			// describe the LFO while it targets pitch; on a volume/pan span they render
			// tremolo/auto-pan as pitch wobble -- CC1 in particular drives an audible
			// vibrato via the SF2 default mod-wheel modulator -- so they are suppressed
			// while trackModType != 0. The engine keeps ONE persistent parameter block
			// (depth/speed/range/delay) beside a separately retargetable target field,
			// so a value commanded on any span survives a target switch: modShadow holds
			// the last literal commanded value per CC and modWire the value actually on
			// the MIDI wire, letting a return to pitch restore what the engine would
			// still be playing. Slots: 0 = CC1 depth, 1 = CC76 rate, 2 = CC77 range,
			// 3 = CC78 delay; -1 = never commanded/emitted.
			int32_t trackModType = 0;
			int32_t modShadow[4] = { -1, -1, -1, -1 };
			int32_t modWire[4] = { -1, -1, -1, -1 };
			// Tie mode (0xC8). With tie on, the engine's track plays ONE continuous
			// voice: the first note attacks, each later note merely updates the
			// sounding voice's key/velocity (no re-attack), the note-length argument
			// is ignored for audio (NoteOn stores length -1, which never counts down,
			// so the voice sustains through gates and rests), and the voice releases
			// only at the next tie command -- BOTH edges release and free the track's
			// channels -- mono on, a Fin, or the track's end (NW4R SeqTrack::NoteOn /
			// UpdateChannelLength / MML_SET_TIE; note-wait still advances track time
			// by the length argument as usual). MIDI has no "retune the sounding
			// note" event a GM/SF2 player honours, so a tie region flattens to
			// back-to-back segments: one note per commanded pitch/velocity, each
			// running from its note-on to the next boundary -- gap-free, spanning
			// rests and gates, the last extended to the region's end. The remaining
			// approximation (a re-attack at each pitch change instead of one
			// continuous envelope) is surfaced once per region.
			bool tieOn = false;
			bool tieHeld = false;
			uint32_t tieStart = 0;
			uint32_t tieCmdOffset = 0;
			int32_t tieKey = 0;
			// The velocity the segment is written with (after the velocity range), and
			// the velocity its note carried in the sequence: a later tied note with the
			// same key and the same carried velocity continues the segment. The player's
			// tie ignores velocity altogether, so a velocity range that changes under a
			// tie must not split it; only the carried velocity does, as before.
			int32_t tieVel = 0;
			int32_t tieRawVel = 0;

			// Velocity range (0xB3, SeqTrack +0x85, 127 until set): every note-on
			// velocity of the track is scaled by range/127. A re-open keeps it.
			int32_t velRange = 127;

			// Track mute (0xDD, SeqTrack +0x48): a muted track skips its notes and
			// keeps their timing. Modes 2 and 3 also end what the track is sounding
			// when they run. A re-open keeps the flag.
			bool muted = false;

			// The value the attack (0xD0 -> CC73), decay (0xD1 -> CC75) and release
			// (0xD3 -> CC72) overrides last put on the wire, in that order; -1 =
			// never sent. The envelope reset (0xFB) sends the neutral 64 again for
			// each one that is away from it.
			int32_t envWire[3] = { -1, -1, -1 };

			// Per routine: reset by beginRun.
			//
			// Whether the track has a voice on the console's channel list for it: a note
			// has started since the last time the list was emptied (a re-open, mute mode
			// 2 or 3, a tie on or off, mono on). Mute mode 3 stops only the channels on
			// that list, so it sends All Sound Off only while this holds. It is not
			// cleared when the last voice ends by itself (a one-shot wave running out,
			// a timed note whose release has finished), which also frees its channel on
			// the console; a mode 3 after that sends an All Sound Off with nothing to
			// cut. Accepted: the converter has no clock for the end of a release.
			bool voicesAttached = false;
			vector<UnwaitedNote> unwaitedNotes;
			// Entries that have ended are swept out when the list has doubled since the
			// last sweep, so the sweep costs a constant per note however many are
			// sounding at once. An entry left in after its end does no harm: the Fin
			// only looks at notes still sounding.
			size_t unwaitedSweepAt = 64;

			// The tick each command offset was reached at in this routine, so a
			// whole-song loop's start marker lands where the loop target played.
			map<uint32_t, uint32_t> offsetTime;

			// The routine's cut-off (see beginRun): a note crossing the release
			// tick is written only up to it.
			bool cutOffActive = false;
			uint32_t release = 0;
		};

		ParseContext& Ctx;
		uint32_t dataOffset;
		Smf* smf;

		int channelOf[16];
		bool rhythmOffPending = false;

		// See wroteNote.
		bool noteWritten = false;

		// The highest end tick of any finished routine of each index. Routines of
		// one index share one SMF track, so this -- not the last end alone -- is
		// what that track's end timing must cover.
		uint32_t maxEndTick[16] = { 0 };

		TrackEmit emit[16];
	};

	CseqMidiSink::CseqMidiSink(ParseContext& ctx, const map<uint32_t, CseqCmd>& commands, uint32_t dataOffsetIn,
		uint32_t entryStart, uint32_t allocMask)
		: Ctx(ctx), dataOffset(dataOffsetIn), smf(smfCreate())
	{
		// MIDI channel assignment. The CSEQ track index has been used directly as the
		// MIDI channel on every emitted event, so a sequence's 10th track (index 9)
		// lands on channel 9 -- the channel GM/GS players reserve for percussion.
		// A player that forces channel 9 to its percussion bank (FluidSynth does,
		// and ignores the bank-select there) looks the track's program up in bank
		// 128, where a caesar SF2 holds only its drum kits: the melodic notes
		// render as a kit, or as silence when the program is not one. Decouple the
		// channel from the SMF track number (which stays equal to the track index,
		// so the file's track layout is unchanged and any sequence that never uses
		// track 9 converts byte-identically): keep every channel equal to its index,
		// but relocate track 9 to a free channel whenever this entry leaves one.
		// Only when the entry uses all 16 tracks -- no channel is free -- does track
		// 9 stay on channel 9, and then a GS "rhythm part off" SysEx (emitted lazily,
		// at track 9's first note; see command) keeps it melodic on players that
		// honour it (FluidSynth's changelog gives 2.2; 2.1.2 and 2.1.4 ignore it,
		// tested). A kit on that channel is found through the percussion bank, which
		// Cbnk::Export fills for that reason; a kit on any other channel through its
		// melodic-space preset.
		// trackUsed is scoped to this entry (from entryStart, the resolved start),
		// not the shared bank.
		bool trackUsed[16] = { false };
		collectEntryTracks(commands, entryStart, allocMask, trackUsed);

		for (int t = 0; t < 16; ++t)
		{
			channelOf[t] = t;
		}

		if (trackUsed[DRUM_CHANNEL])
		{
			int freeChannel = -1;

			for (int c = 0; c < 16; ++c)
			{
				if (!trackUsed[c])
				{
					freeChannel = c;
					break;
				}
			}

			if (freeChannel >= 0)
			{
				channelOf[DRUM_CHANNEL] = freeChannel;
			}
			else
			{
				rhythmOffPending = true;
			}
		}
	}

	CseqMidiSink::~CseqMidiSink()
	{
		smfDelete(smf);
	}

	void CseqMidiSink::beginRun(int track, bool cutOffActive, uint32_t release)
	{
		TrackEmit& e = emit[track];

		e.voicesAttached = false;
		e.unwaitedNotes.clear();
		e.unwaitedSweepAt = 64;
		e.offsetTime.clear();
		e.cutOffActive = cutOffActive;
		e.release = release;
	}

	void CseqMidiSink::reach(int track, uint32_t tick, CseqCmdIt it)
	{
		emit[track].offsetTime[it->first] = tick;

		// Labels are positional annotations on the stream, so they emit even for
		// a command the [If] gate skips.
		if (!it->second.Label.empty())
		{
			smfInsertMetaText(smf, tick, track, SMF_META_TEXT, it->second.Label.c_str());
		}
	}

	// Close the current tie segment, sounding from its note-on to `end`. A
	// zero-length segment (a pitch update in the tick it was opened, or a
	// region closed at its own start) never had time to sound and is skipped,
	// matching the per-frame granularity of the hardware update. The insertion
	// tick lies in the past, which libsmfc's time-sorted writer handles the
	// same way the loop-start markers already do. A velocity out of MIDI range
	// surfaces exactly like a rejected plain note.
	void CseqMidiSink::closeTie(int track, uint32_t end)
	{
		TrackEmit& e = emit[track];
		bool& tieHeld = e.tieHeld;
		const uint32_t tieStart = e.tieStart;
		const uint32_t tieCmdOffset = e.tieCmdOffset;
		const int32_t tieKey = e.tieKey;
		const int32_t tieVel = e.tieVel;
		const int32_t tieRawVel = e.tieRawVel;

		if (!tieHeld)
		{
			return;
		}

		tieHeld = false;

		if ((end > tieStart)
			&& !smfInsertNote(smf, tieStart, channelOf[track], track, tieKey, tieVel, end - tieStart))
		{
			if (tieVel > 127)
			{
				Ctx.Warning(dataOffset + 8 + tieCmdOffset, "note velocity out of MIDI range; note dropped",
					"MIDI notes dropped (velocity out of range)");
			}
			else if ((tieRawVel > 0) && (tieVel == 0))
			{
				Ctx.Warning(dataOffset + 8 + tieCmdOffset, "note velocity scaled to 0 by the velocity range; note dropped",
					"MIDI notes dropped (velocity range scaled the velocity to 0)");
			}
		}
	}

	uint32_t CseqMidiSink::closeHeld(int track, uint32_t endTick, uint32_t minHold)
	{
		const TrackEmit& e = emit[track];

		if (!e.tieHeld)
		{
			return endTick;
		}

		Ctx.Warning(dataOffset + 8 + e.tieCmdOffset, "tied sound held until the game stops it; written to the end of the sequence",
			kZeroHeldCategory);

		uint32_t end = max(endTick, e.tieStart + minHold);
		closeTie(track, end);

		return end;
	}

	void CseqMidiSink::closeTieAtRelease(int track, uint32_t release)
	{
		if (emit[track].tieHeld)
		{
			closeTie(track, max(release, emit[track].tieStart + 1));
		}
	}

	// The console releases every note the track is sounding, at this tick: its
	// Fin closes it, and the mute modes 2 and 3 (0xDD), a tie edge (0xC8) and
	// mono on (0xB2) release the channels it owns. Each note the routine wrote without waiting for it that would still
	// sound now ends here instead. A note that began in this very tick keeps one
	// tick: a note-off written at its own note-on tick sorts ahead of it and
	// would leave it sounding. Notes that end at or before this tick, and notes
	// of earlier routines, are not touched. A note moved is kept at its new end,
	// so a later release (a Fin after a mute) finds the end it now has.
	void CseqMidiSink::releaseNotes(int track, uint32_t absTime)
	{
		for (UnwaitedNote& note : emit[track].unwaitedNotes)
		{
			if (note.end <= absTime)
			{
				continue;
			}

			uint32_t newEnd = max(absTime, note.start + 1);

			if (newEnd < note.end)
			{
				if (smfMoveNoteEnd(smf, track, note.channel, note.key, note.end, newEnd))
				{
					note.end = newEnd;
				}
			}
		}
	}

	void CseqMidiSink::wholeSongLoop(int track, uint32_t tick, uint32_t start)
	{
		// The format's whole-song loop. A MIDI file cannot loop on
		// its own, so mark the loop span (start..here) with
		// "loopStart"/"loopEnd"; the VM ends the track instead of
		// following the loop point.
		const auto began = emit[track].offsetTime.find(start);

		if (began == emit[track].offsetTime.end())
		{
			return;
		}

		smfInsertMetaText(smf, began->second, track, SMF_META_MARKER, "loopStart");
		smfInsertMetaText(smf, tick, track, SMF_META_MARKER, "loopEnd");
	}

	void CseqMidiSink::foldEnd(int track, uint32_t endTick)
	{
		if (endTick > maxEndTick[track])
		{
			maxEndTick[track] = endTick;
		}
	}

	void CseqMidiSink::setEndTiming(int track)
	{
		smfSetEndTimingOfTrack(smf, track, maxEndTick[track]);
	}

	void CseqMidiSink::openUnallocated(uint32_t pos)
	{
		Ctx.Warning(pos, "OpenTrack to a track the sound does not allocate; track not converted (the console does not play it)",
			"OpenTrack to unallocated tracks (not converted; the console does not play them)");
	}

	void CseqMidiSink::openCapRefused(uint32_t pos)
	{
		Ctx.Warning(pos, "more than 256 track opens in one sequence; this one is not converted",
			"track opens beyond the per-sequence limit (not converted)");
	}

	void CseqMidiSink::openIndexRange(uint32_t pos)
	{
		Ctx.Warning(pos, "OpenTrack index out of range (>= 16); track ignored",
			"OpenTrack index out of range");
	}

	void CseqMidiSink::openBadOffset(uint32_t pos)
	{
		Ctx.Warning(pos, "OpenTrack target is not a command boundary; track skipped",
			"OpenTrack targets off a command boundary (track skipped)");
	}

	void CseqMidiSink::openGone(uint32_t pos)
	{
		Ctx.Warning(pos, "OpenTrack to a track that has already ended; not converted (the console cannot open a finished track again)",
			"OpenTrack to tracks that had already ended (not converted; the console does not play them)");
	}

	void CseqMidiSink::write(const string& path)
	{
		if (smf->timebase == 0)
		{
			smfSetTimebase(smf, 48);
		}

		// A .mid the file system refuses (an over-long name, a folder in the way, a
		// failed flush) is an error, not a silent success, as a .wav's is (WriteWav).
		if (!smfWriteFile(smf, path.c_str()))
		{
			throw runtime_error("could not write file (write failed or incomplete): " + path);
		}
	}

	void CseqMidiSink::command(int track, uint32_t tick, CseqCmdIt it, int32_t arg, bool noteWait, int32_t zeroLengthAs)
	{
		// The names the arms below were written against: the command, its tick,
		// its DATA-relative position, the track's MIDI channel, and the track's
		// state.
		const CseqCmdIt i = it;
		const uint32_t absTime = tick;
		const uint32_t here = dataOffset + 8 + i->first;
		const int chan = channelOf[track];

		noteWritten = false;

		TrackEmit& e = emit[track];
		int32_t& trackPan = e.trackPan;
		int32_t& trackInitPan = e.trackInitPan;
		int32_t& trackModType = e.trackModType;
		int32_t (&modShadow)[4] = e.modShadow;
		int32_t (&modWire)[4] = e.modWire;
		bool& tieOn = e.tieOn;
		bool& tieHeld = e.tieHeld;
		uint32_t& tieStart = e.tieStart;
		uint32_t& tieCmdOffset = e.tieCmdOffset;
		int32_t& tieKey = e.tieKey;
		int32_t& tieVel = e.tieVel;
		int32_t& tieRawVel = e.tieRawVel;
		vector<UnwaitedNote>& unwaitedNotes = e.unwaitedNotes;
		size_t& unwaitedSweepAt = e.unwaitedSweepAt;
		const bool runCutOffActive = e.cutOffActive;
		const uint32_t runRelease = e.release;

		auto finalizeTie = [&](uint32_t end)
		{
			closeTie(track, end);
		};

		// An envelope override (0xD0 attack, 0xD1 decay, 0xD3 release) as its
		// sound controller. What reached the wire is remembered for the envelope
		// reset (0xFB).
		auto sendEnvelope = [&](int slot, int controller, int32_t value)
		{
			if (emitCtrl(Ctx, smfInsertControl(smf, absTime, chan, track, controller, value), here))
			{
				e.envWire[slot] = value;
			}
		};

		// A _t ramp commands the engine to glide from the parameter's current
		// value to the target over the trailing duration; caesar emits the
		// target at the command tick instead (375k volume fades corpus-wide,
		// previously silent). Real interpolation is stage-2/5 flattening work.
		if (i->second.Suffix2 != SuffixType::None)
		{
			Ctx.Warning(here, "ramped (_t) change flattened to an instant jump at the command tick",
				"ramped (_t) changes flattened to instant jumps");
		}

		if (!i->second.Extended)
		{
			if (i->second.Cmd < 0x80)
			{
				// Resolved note length (Args[1] may be a Var read; arg holds it). A
				// negative s16 length is meaningless as a duration -- treat it as a
				// zero-length note (immediate) and surface it. Velocity (Args[0])
				// stays a plain byte, never resolved.
				int32_t len = arg;

				if (len < 0)
				{
					Ctx.Warning(here, "negative note length from variable; treated as 0",
						"negative note length/rest from variable (treated as 0)");

					len = 0;
				}

				// A muted track (0xDD) skips the note: nothing is written, and no
				// GS rhythm-off SysEx either, since the note that would carry it
				// never sounds. The track's wait is the VM's and does not change.
				if (e.muted)
				{
					return;
				}

				// Velocity range (0xB3): the note-on velocity becomes vel * range /
				// 127 (integer, as the engine's NoteOn computes it). A range of 127
				// is the identity. A velocity outside 1..127 is left as written, so
				// it is refused with its notice and a silent 0 stays silent.
				const int32_t rawVel = i->second.Args[0];
				const int32_t vel = ((rawVel > 0) && (rawVel <= 127)) ? ((rawVel * e.velRange) / 127) : rawVel;

				// The player starts a voice for any velocity in 1..127 (the range can
				// scale it to 0 and it still holds a channel), which is what mute
				// mode 3 looks for.
				if ((rawVel > 0) && (rawVel <= 127))
				{
					e.voicesAttached = true;
				}

				// This entry saturates all 16 tracks, so track 9 could not be
				// relocated off the GM drum channel; emit the GS rhythm-part-off
				// SysEx immediately before track 9's first note. Doing it lazily
				// (rather than up front) means a track 9 that is opened but plays
				// no note never gains the SysEx or a stray SMF track, so such a
				// sequence stays byte-identical. The SysEx is inserted first at
				// this tick, so libsmfc's stable equal-tick ordering keeps it
				// ahead of the note.
				if (rhythmOffPending && (track == DRUM_CHANNEL))
				{
					smfInsertSysex(smf, absTime, 0, track, gsRhythmPartOff, sizeof(gsRhythmPartOff));
					rhythmOffPending = false;
				}

				if (tieOn)
				{
					// A tied note joins (or opens) the track's one voice; it is only
					// absent from the .mid when its velocity cannot be written.
					noteWritten = ((vel > 0) && (vel <= 127));

					// One continuous voice: a key/velocity change closes the
					// current segment (its audio ran to this tick) and opens
					// the next; re-commanding the identical key and velocity
					// changes nothing on hardware, so the segment just
					// continues. The length argument plays no audio role here
					// (the note-wait advance below still uses it, as the
					// engine does).
					if (!tieHeld || (i->second.Cmd != tieKey) || (rawVel != tieRawVel))
					{
						finalizeTie(absTime);

						tieHeld = true;
						tieStart = absTime;
						tieCmdOffset = i->first;
						tieKey = i->second.Cmd;
						tieVel = vel;
						tieRawVel = rawVel;
					}
				}
				// key is Cmd (< 0x80, always valid); a note is only rejected on its
				// velocity. Velocity 0 as written is a legitimate silent note (the
				// writer skips it and timing below still advances), so a drop is
				// surfaced only when the velocity is out of MIDI range, or when a
				// velocity range scaled a velocity of 1..127 down to 0: the player
				// keeps that note, silent, and a note-on of velocity 0 is a note-off
				// in MIDI, so it is not written either (and not raised to 1, which
				// would sound).
				else
				{
					// A note of length 0 sounds until something releases it or
					// its wave runs out; a voice model gives that length.
					//
					// The console releases a sounding note the instant its track
					// is opened again (the re-open closes the track, releasing
					// every channel it owns), so a note whose written gate crosses
					// that 0x88's tick is written only up to it -- but never down
					// to nothing: a note-off at its own note-on tick sorts ahead of
					// it. The comparison is unsigned so a cut-off beyond the int32
					// range cannot turn into a negative length. The track's wait
					// still uses the full length, like the engine's wait counter;
					// the 0x88 then ends the routine.
					int32_t emitLen = ((len == 0) && (zeroLengthAs > 0)) ? zeroLengthAs : len;

					if (runCutOffActive && (emitLen > 0))
					{
						uint32_t room = (runRelease > absTime) ? (runRelease - absTime) : 1u;

						if (room < static_cast<uint32_t>(emitLen))
						{
							emitLen = static_cast<int32_t>(room);
						}
					}

					const bool written = smfInsertNote(smf, absTime, chan, track, i->second.Cmd, vel, emitLen);

					noteWritten = written;

					if (!written && rawVel > 127)
					{
						Ctx.Warning(here, "note velocity out of MIDI range; note dropped",
							"MIDI notes dropped (velocity out of range)");
					}
					else if (!written && (rawVel > 0) && (vel == 0))
					{
						Ctx.Warning(here, "note velocity scaled to 0 by the velocity range; note dropped",
							"MIDI notes dropped (velocity range scaled the velocity to 0)");
					}

					// A note the track does not wait for goes on sounding after
					// this command, so a later Fin may have to end it (see
					// unwaitedNotes). A note written with length 0 has no span to cut.
					if (written && !noteWait && (emitLen > 0))
					{
						if (unwaitedNotes.size() >= unwaitedSweepAt)
						{
							unwaitedNotes.erase(remove_if(unwaitedNotes.begin(), unwaitedNotes.end(),
								[&](const UnwaitedNote& note) { return note.end <= absTime; }), unwaitedNotes.end());

							unwaitedSweepAt = max<size_t>(64, unwaitedNotes.size() * 2);
						}

						unwaitedNotes.push_back({ absTime, absTime + static_cast<uint32_t>(emitLen), i->second.Cmd, chan });
					}
				}
			}
			else if (i->second.Cmd == 0x80)
			{
				// Rest: the VM advances track time by the resolved wait (Args[0]
				// may be a Var read). A negative s16 wait is meaningless -- it
				// counts as 0.
				if (arg < 0)
				{
					Ctx.Warning(here, "negative rest duration from variable; treated as 0",
						"negative note length/rest from variable (treated as 0)");
				}
			}
			else if (i->second.Cmd == 0x81)
			{
				// Args[0] is a flat instrument index that can exceed 127. A MIDI
				// program change only addresses 0-127, so a banked voice must be
				// reached with a bank select + a masked program: bank = Args[0] / 128,
				// program = Args[0] % 128 -- the same split Cbnk uses to place the
				// instrument (bank i/128, preset i%128), so the two line up. That holds
				// for a drum kit too: Cbnk writes a kit at that address as well as at
				// the GM percussion bank, which caesar's control 0 alone (seven bits) cannot select,
				// so a kit is reachable from any channel.
				//
				// The bank goes in the MSB control (CC0). Most SoundFont players
				// (FluidSynth's default GS mode, GM) take the SF2 bank from CC0 and
				// ignore the LSB, so the previous code -- which put the bank in the LSB
				// (CC32) and left CC0 at 0 -- selected bank 0 and played the wrong
				// instrument on those players; only XG/MMA-mode players read the LSB.
				// CC0 = bank, CC32 = 0 makes the common players correct. For a normal
				// (unbanked) voice, bank == 0, so this emits CC0=0 CC32=0 exactly as
				// before -- unbanked program changes stay byte-identical.
				//
				// The convert-time VM can make the resolved value negative (a Var/Rnd
				// s16); a negative value keeps its sign through /128 and %128, so the
				// emit* wrappers still surface anything the writer rejects.
				emitCtrl(Ctx, smfInsertControl(smf, absTime, chan, track, SMF_CONTROL_BANKSELM, (arg / 128) % 128), here);
				emitCtrl(Ctx, smfInsertControl(smf, absTime, chan, track, SMF_CONTROL_BANKSELL, 0), here);
				emitProgram(Ctx, smfInsertProgram(smf, absTime, chan, track, arg % 128), here);
			}
			else if ((i->second.Cmd == 0x88) || (i->second.Cmd == 0x89) || (i->second.Cmd == 0x8A))
			{
				// OpenTrack, Jump, Call: the VM's (its open notices are
				// CseqExportDriver's).
			}
			else if (i->second.Cmd == 0xB0)
			{
				smfSetTimebase(smf, arg);
			}
			else if (i->second.Cmd == 0xB1)
			{
				// NW4C ADSHR hold-stage override; no GM/GS controller exists for it.
				Ctx.Warning(here, "envelope hold has no MIDI equivalent; dropped",
					"envelope hold dropped (no MIDI equivalent)");
			}
			else if (i->second.Cmd == 0xB2)
			{
				// Mono/poly: the engine's per-track voice-allocation flag (mono =
				// a new note steals the track's previous voice). Turning it on also
				// releases what the track is sounding (handled below); turning it
				// off touches nothing. This used to be emitted as
				// CC126/CC127, but those are Channel MODE messages, not channel
				// controls: the MIDI 1.0 spec mandates an implicit All Notes Off
				// on CC124-127, so a mid-track toggle -- 56 of the 249 corpus
				// executions, 35 of them after the track has already sounded
				// notes -- chops every ringing note on the channel. Real players
				// are no gentler: FluidSynth honours these CCs only on a basic
				// channel (channel 0), where they reconfigure the whole
				// poly/mono channel-group and can disable every other channel
				// outright; most GM players ignore them entirely. There is no
				// per-channel MIDI control with the engine's semantics, so drop
				// with a notice. The future player reads the flag from the
				// sequence itself; nothing is lost for suite stage 2.
				Ctx.Warning(here, "mono/poly is a voice-allocation flag with no MIDI equivalent; dropped",
					"mono/poly dropped (no MIDI equivalent)");

				// Mono on releases every channel the track owns and empties its
				// channel list (ReleaseAllChannel + FreeAllChannel): the notes the
				// track wrote without waiting for end here, a held tie closes, and
				// the list is empty again (see voicesAttached). Mono off does none
				// of it. The flag itself is the notice above.
				if (arg != 0)
				{
					releaseNotes(track, absTime);
					closeTieAtRelease(track, absTime);

					e.voicesAttached = false;
				}
			}
			else if (i->second.Cmd == 0xB3)
			{
				// Velocity range: the track's note-on velocities are scaled by
				// range/127 from here on (the note arm applies it). The range is
				// the resolved byte, held to 0..127 like the player's. Zero corpus
				// occurrences.
				e.velRange = clamp(arg, 0, 127);
			}
			else if (i->second.Cmd == 0xB4)
			{
				// Voice biquad response select; no audible MIDI target.
				Ctx.Warning(here, "biquad type has no MIDI equivalent; dropped",
					"biquad filter dropped (no MIDI equivalent)");
			}
			else if (i->second.Cmd == 0xB5)
			{
				Ctx.Warning(here, "biquad value has no MIDI equivalent; dropped",
					"biquad filter dropped (no MIDI equivalent)");
			}
			else if (i->second.Cmd == 0xB6)
			{
				// A real fidelity gap (wrong instrument wherever a track switches
				// banks mid-sequence), but the emitted CC0 must be co-designed with
				// Cbnk's SF2 bank layout -- see the roadmap item.
				Ctx.Warning(here, "mid-sequence bank select not implemented; instrument may be wrong",
					"bank select dropped (not implemented)");
			}
			else if (i->second.Cmd == 0xBD)
			{
				Ctx.Warning(here, "mod phase has no MIDI equivalent; dropped",
					"LFO phase/curve dropped (no MIDI equivalent)");
			}
			else if (i->second.Cmd == 0xBE)
			{
				Ctx.Warning(here, "mod curve has no MIDI equivalent; dropped",
					"LFO phase/curve dropped (no MIDI equivalent)");
			}
			else if (i->second.Cmd == 0xBF)
			{
				// Surround-path routing flag (bypass the front virtualization);
				// only meaningful under the console's Surround output mode, and
				// MIDI has no surround axis at all.
				Ctx.Warning(here, "front bypass is surround routing with no MIDI equivalent; dropped",
					"front bypass dropped (no MIDI equivalent)");
			}
			else if (i->second.Cmd == 0xC0)
			{
				// Fold in whatever init pan (0xDC) the track is carrying. With none --
				// every sequence that does not use 0xDC -- this is the pan value itself,
				// so those files are untouched. The value is now always resolved (a plain
				// byte, a Var read or the Rnd midpoint), so the latch-and-combine runs
				// unconditionally rather than writing an unevaluated stand-in raw.
				int32_t pan = clampCtrl(Ctx, arg, here);

				trackPan = pan;
				pan = combinePan(trackPan, trackInitPan);

				emitCtrl(Ctx, smfInsertControl(smf, absTime, chan, track, SMF_CONTROL_PANPOT, pan), here);
			}
			else if (i->second.Cmd == 0xC1)
			{
				emitCtrl(Ctx, smfInsertControl(smf, absTime, chan, track, SMF_CONTROL_VOLUME, clampCtrl(Ctx, arg, here)), here);
			}
			else if (i->second.Cmd == 0xC2)
			{
				emitCtrl(Ctx, smfInsertMasterVolume(smf, absTime, 0, track, clampCtrl(Ctx, arg, here)), here);
			}
			else if (i->second.Cmd == 0xC3)
			{
				smfInsertControl(smf, absTime, chan, track, SMF_CONTROL_RPNM, 0);
				smfInsertControl(smf, absTime, chan, track, SMF_CONTROL_RPNL, 2);
				emitCtrl(Ctx, smfInsertControl(smf, absTime, chan, track, SMF_CONTROL_DATAENTRYM, arg + 64), here);
			}
			else if (i->second.Cmd == 0xC4)
			{
				emitCtrl(Ctx, smfInsertPitchBend(smf, absTime, chan, track, arg * 64), here);
			}
			else if (i->second.Cmd == 0xC5)
			{
				smfInsertControl(smf, absTime, chan, track, SMF_CONTROL_RPNM, 0);
				smfInsertControl(smf, absTime, chan, track, SMF_CONTROL_RPNL, 0);
				emitCtrl(Ctx, smfInsertControl(smf, absTime, chan, track, SMF_CONTROL_DATAENTRYM, clampCtrl(Ctx, arg, here)), here);
			}
			else if (i->second.Cmd == 0xC6)
			{
				// Voice-steal priority: engine scheduling state with no meaning in
				// MIDI (the future player must preserve it; nothing is lost here).
				Ctx.Warning(here, "voice priority has no MIDI equivalent; dropped",
					"priority dropped (no MIDI equivalent)");
			}
			else if (i->second.Cmd == 0xC7)
			{
				// Note-wait: the VM latches the flag and hands it to every command.
			}
			else if (i->second.Cmd == 0xC8)
			{
				// Tie on/off. Both edges release the sounding voice on hardware
				// (MML_SET_TIE runs ReleaseAllChannel + FreeAllChannel before
				// setting the flag), so either edge closes an open segment here,
				// ends the notes the track wrote without waiting for, and empties
				// the channel list (see voicesAttached), whichever way the flag
				// goes and whether or not it changes. The flag is now the resolved
				// value (plain, Var read or Rnd midpoint), so it always latches --
				// no stand-in to drop.
				finalizeTie(absTime);
				releaseNotes(track, absTime);

				e.voicesAttached = false;

				tieOn = (arg != 0);

				if (tieOn)
				{
					Ctx.Warning(here, "tie region approximated as back-to-back segments (single-envelope legato not expressible in MIDI)",
						"tie regions approximated (segments re-attack at pitch changes)");
				}
			}
			else if (i->second.Cmd == 0xC9)
			{
				emitCtrl(Ctx, smfInsertControl(smf, absTime, chan, track, SMF_CONTROL_PORTAMENTOCTRL, clampCtrl(Ctx, arg, here)), here);
			}
			else if (i->second.Cmd == 0xCA)
			{
				// Clamp once so the latched shadow and the emitted CC1 carry the same
				// value: the 0xCC restore path replays modShadow[0], so an unclamped
				// >127 there would drop on the replay even after clamping now. The
				// depth is always resolved now, so the shadow always latches.
				int32_t depth = clampCtrl(Ctx, arg, here);

				modShadow[0] = depth;

				if (trackModType == 0)
				{
					if (emitCtrl(Ctx, smfInsertControl(smf, absTime, chan, track, SMF_CONTROL_MODULATION, depth), here))
					{
						modWire[0] = depth;
					}
				}
				else
				{
					Ctx.Warning(here, "mod depth while the track LFO targets volume/pan; CC1 suppressed",
						"pitch-vibrato CCs suppressed (track LFO targets volume/pan)");
				}
			}
			else if (i->second.Cmd == 0xCB)
			{
				int32_t rate = (arg / 2) + 64;

				modShadow[1] = rate;

				if (trackModType == 0)
				{
					if (emitCtrl(Ctx, smfInsertControl(smf, absTime, chan, track, SMF_CONTROL_VIBRATORATE, rate), here))
					{
						modWire[1] = rate;
					}
				}
				else
				{
					Ctx.Warning(here, "mod speed while the track LFO targets volume/pan; CC76 suppressed",
						"pitch-vibrato CCs suppressed (track LFO targets volume/pan)");
				}
			}
			else if (i->second.Cmd == 0xCC)
			{
				// Track LFO target: 0 = pitch, 1 = volume (tremolo), 2 = pan
				// (auto-pan). A value above 2 gets no LFO at all on hardware
				// (stored unvalidated, routed nowhere), so any non-zero target
				// rightly suppresses the pitch-vibrato CCs here. Retargeting
				// only re-routes the engine's LFO -- its parameters persist -- so in
				// MIDI terms leaving pitch must silence a live CC1 (the SF2 default
				// mod-wheel modulator keeps wobbling pitch otherwise) and returning
				// to pitch must restore whatever the persistent parameters now hold.
				// The target is now always resolved (plain, Var read or Rnd
				// midpoint), so it always tracks; tremolo/auto-pan itself still has
				// no MIDI equivalent.
				int32_t newType = arg;

				if (newType != trackModType)
				{
					trackModType = newType;

					if (newType != 0)
					{
						if (modWire[0] > 0)
						{
							smfInsertControl(smf, absTime, chan, track, SMF_CONTROL_MODULATION, 0);
							modWire[0] = 0;

							if (newType <= 2)
							{
								Ctx.Warning(here, "track LFO retargeted to volume/pan; tremolo/auto-pan not rendered",
									"tremolo/auto-pan LFO dropped (no MIDI equivalent)");
							}
							else
							{
								Ctx.Warning(here, "track LFO target out of range; the engine applies no LFO",
									"mod type out of range (engine applies no LFO)");
							}
						}
					}
					else
					{
						const int32_t modCtrl[4] =
							{ SMF_CONTROL_MODULATION, SMF_CONTROL_VIBRATORATE, SMF_CONTROL_VIBRATODEPTH, SMF_CONTROL_VIBRATODELAY };

						for (int32_t slot = 0; slot < 4; ++slot)
						{
							if ((modShadow[slot] >= 0) && (modShadow[slot] != modWire[slot]))
							{
								if (emitCtrl(Ctx, smfInsertControl(smf, absTime, chan, track, modCtrl[slot], modShadow[slot]), here))
								{
									modWire[slot] = modShadow[slot];
								}
							}
						}
					}
				}
			}
			else if (i->second.Cmd == 0xCD)
			{
				int32_t range = (arg / 2) + 64;

				modShadow[2] = range;

				if (trackModType == 0)
				{
					if (emitCtrl(Ctx, smfInsertControl(smf, absTime, chan, track, SMF_CONTROL_VIBRATODEPTH, range), here))
					{
						modWire[2] = range;
					}
				}
				else
				{
					Ctx.Warning(here, "mod range while the track LFO targets volume/pan; CC77 suppressed",
						"pitch-vibrato CCs suppressed (track LFO targets volume/pan)");
				}
			}
			else if (i->second.Cmd == 0xCE)
			{
				smfInsertControl(smf, absTime, chan, track, SMF_CONTROL_PORTAMENTO, arg ? 127 : 0);
			}
			else if (i->second.Cmd == 0xCF)
			{
				emitCtrl(Ctx, smfInsertControl(smf, absTime, chan, track, SMF_CONTROL_PORTAMENTOTIME, clampCtrl(Ctx, arg, here)), here);
			}
			else if (i->second.Cmd == 0xD0)
			{
				sendEnvelope(0, SMF_CONTROL_ATTACKTIME, (arg / 2) + 64);
			}
			else if (i->second.Cmd == 0xD1)
			{
				sendEnvelope(1, SMF_CONTROL_DECAYTIME, (arg / 2) + 64);
			}
			else if (i->second.Cmd == 0xD2)
			{
				// ADSR sustain LEVEL (not the pedal -- that is 0xDF); no GM2/GS
				// controller exists for it.
				Ctx.Warning(here, "envelope sustain level has no MIDI equivalent; dropped",
					"sustain level dropped (no MIDI equivalent)");
			}
			else if (i->second.Cmd == 0xD3)
			{
				sendEnvelope(2, SMF_CONTROL_RELEASETIME, (arg / 2) + 64);
			}
			else if (i->second.Cmd == 0xD4)
			{
				// 0xD4 = loop start; the resolved value is the repeat count. Emit it
				// as the EMIDI CC116 (loop-start) value so a loop-aware player repeats
				// the section that many times instead of forever. The CTR and EMIDI
				// counts line up exactly -- both are total-plays with 0 meaning
				// "loop forever" (verified against GotaSequenceLib's CtrCafe
				// playback and the Apogee EMIDI v1.1 spec) -- so a literal count
				// passes straight through, 0 included. A count above the 7-bit CC
				// range clamps to 127 (still finite/"many") rather than being
				// dropped by the writer, which would lose the loop marker outright;
				// a resolved NEGATIVE count (only reachable via a Var/Rnd s16)
				// clamps to 0, i.e. loop forever.
				int32_t count = arg;

				if (count > 127)
				{
					Ctx.Warning(here, "loop repeat count above MIDI range; clamped to 127",
						"MIDI loop repeat counts clamped to 127 (above range)");

					count = 127;
				}
				else if (count < 0)
				{
					Ctx.Warning(here, "loop repeat count below MIDI range; clamped to 0 (loop forever)",
						"MIDI loop repeat counts clamped to 0 (below range)");

					count = 0;
				}

				smfInsertControl(smf, absTime, chan, track, 116, count);
			}
			else if (i->second.Cmd == 0xD5)
			{
				emitCtrl(Ctx, smfInsertControl(smf, absTime, chan, track, SMF_CONTROL_EXPRESSION, clampCtrl(Ctx, arg, here)), here);
			}
			else if (i->second.Cmd == 0xD6)
			{
				// A debug print of a sequence variable; nothing to render.
				Ctx.Warning(here, "print var is a debug command with no MIDI equivalent; dropped",
					"print var dropped (no MIDI equivalent)");
			}
			else if (i->second.Cmd == 0xD7)
			{
				// SurroundPan: the front/rear axis of the DSP's quad voice-gain
				// matrix. Audible on console only under the System Settings
				// "Surround" output mode (console-confirmed 2026-07-11); MIDI has
				// no surround axis in any mode, so there is nothing to map it to.
				// The future player must model it -- see the suite plan.
				Ctx.Warning(here, "span (front/rear surround pan) has no MIDI equivalent; dropped",
					"span dropped (no MIDI surround axis)");
			}
			else if (i->second.Cmd == 0xD8)
			{
				// LPF cutoff -> CC74 (brightness). Both are relative controls centred on
				// 64: NW4R's SeqTrack::InitParam starts lpfFreq at 64, and the command
				// scales the voice's low-pass cutoff by (value / 64), so 0-64 maps
				// straight through -- 0 is fully closed, 64 fully open.
				//
				// Above 64 the two diverge, and passing the value through would invent
				// sound the console never made: Voice::SetLpfFreq clamps that scale to
				// [0,1], so every byte >= 64 is identical to 64 (filter open, i.e. the
				// sample's own tone), whereas CC74 above 64 tells the synth to brighten
				// PAST the sample's tone. Clamp to the engine's own ceiling instead --
				// 261 commands in the corpus sit above it.
				//
				// The remaining approximation is the curve: hardware steps 187.5 cents
				// per unit (an exponential 31.25 Hz - 32 kHz sweep) against GM2's 150,
				// so a cut reads about 20% shallow. Direction, neutral point and the
				// closed/open ends are all right, which is what a relative control can
				// carry. The resolved value drives the same clamp (a negative Var/Rnd
				// value lands at the fully-closed 0).
				int32_t cutoff = clamp(arg, 0, 64);

				// Only an actual cut carries the ~20% curve error; landing on the
				// neutral 64 is a no-op that needs no notice.
				if (cutoff != 64)
				{
					Ctx.Warning(here, "lpf cutoff approximated (CC74 cuts ~20% shallower than hardware)",
						"lpf cutoff approximated (CC74 curve reads ~20% shallow)");
				}

				emitCtrl(Ctx, smfInsertControl(smf, absTime, chan, track, SMF_CONTROL_BRIGHTNESS, cutoff), here);
			}
			else if (i->second.Cmd == 0xD9)
			{
				// FX send A -> reverb depth (CC91). The aux-send level is a 7-bit
				// value in these sequences (observed 0-120 across MeetSound);
				// clamp defensively so an unexpected value can't push the control
				// out of MIDI range and get silently dropped by the writer.
				smfInsertControl(smf, absTime, chan, track, SMF_CONTROL_REVERB, clamp(arg, 0, 127));
			}
			else if (i->second.Cmd == 0xDA)
			{
				// FX send B -> chorus depth (CC93), same 0-127 convention.
				smfInsertControl(smf, absTime, chan, track, SMF_CONTROL_CHORUS, clamp(arg, 0, 127));
			}
			else if (i->second.Cmd == 0xDB)
			{
				// The main (dry) send: the level of the voice's direct path to the
				// output, beside the two effect sends (0xD9/0xDA). MIDI has no dry-
				// send controller. The nearest, CC7, is the channel volume the whole
				// voice follows -- the effect sends included -- and 0xC1 already
				// drives it, so mapping the send there would both clobber that
				// volume and silence the reverb a wet-only voice is meant to keep.
				Ctx.Warning(here, "main (dry) send has no MIDI equivalent (CC7 is the channel volume, which 0xC1 already sets); dropped",
					"main send dropped (no MIDI equivalent)");
			}
			else if (i->second.Cmd == 0xDC)
			{
				// Init pan: a second pan offset the engine ADDS to the track pan rather
				// than replacing it (see combinePan), so it cannot be written to CC10 on
				// its own -- that would clobber any 0xC0 pan, which 76 tracks in the
				// corpus set alongside it. Track it and emit the combined position.
				//
				// The name is misleading: hardware latches init pan at note-on and does
				// not move notes already sounding, and 74% of the corpus' uses fire
				// mid-track, after notes have started. CC10 moves the whole channel,
				// sounding notes included; MIDI has no per-note pan, so that difference
				// is not expressible and the tick is the honest place to put it.
				//
				// The init pan is now always the resolved value (plain, Var read or
				// Rnd midpoint), so it always latches and re-emits the combined pan.
				trackInitPan = clampCtrl(Ctx, arg, here);

				emitCtrl(Ctx, smfInsertControl(smf, absTime, chan, track, SMF_CONTROL_PANPOT, combinePan(trackPan, trackInitPan)), here);
			}
			else if (i->second.Cmd == 0xDD)
			{
				// Track mute is a mode, the argument's low byte (SeqTrack::SetMute,
				// disasm Session 8 Q4): 0 unmutes; 1 mutes, and the notes sounding
				// are left alone; 2 mutes and releases every note the track is
				// sounding; 3 mutes and stops them at once; 4 and above do nothing.
				// A muted track skips its notes (the note arm) and keeps their
				// timing, which is the VM's.
				//
				// The release ends the notes written without waiting (note-offs now)
				// and closes a held tie. A note the track waited for has ended before
				// any later command runs, so none is looked at; what stays approximated
				// is a waited note the damper pedal keeps past its length (the pedal is
				// CC64 in the .mid, where the console's release would end it). The
				// stop is the same note-offs, plus All Sound
				// Off on the track's channel: that cuts the release tails of notes the
				// track let go earlier, as the console's channel stop does. It reaches
				// only this track's voices, since a track has a MIDI channel to itself
				// (channelOf is one to one, and track 9's relocation takes a channel no
				// track of the entry uses).
				//
				// Both modes 2 and 3 empty the track's channel list, and the stop
				// reaches only the channels still on it: a tail that a mode 2 (or a
				// re-open, or a tie edge) detached keeps ringing through a later mode
				// 3. All Sound Off is therefore sent only when a note has started since
				// the list was last emptied (voicesAttached). It cuts every voice of the
				// channel, and MIDI cannot cut one: a new note beside an older detached
				// tail still ringing cuts that tail too, which is the approximation that
				// remains.
				const int32_t mode = arg & 0xFF;

				if (mode == 0)
				{
					e.muted = false;
				}
				else if (mode <= 3)
				{
					if (mode >= 2)
					{
						const bool attached = e.voicesAttached;

						releaseNotes(track, absTime);
						closeTieAtRelease(track, absTime);

						if ((mode == 3) && attached)
						{
							smfInsertControl(smf, absTime, chan, track, CC_ALL_SOUND_OFF, 0);
						}

						e.voicesAttached = false;
					}

					e.muted = true;
				}
			}
			else if (i->second.Cmd == 0xDE)
			{
				// FX send C: the third aux bus. A real CTR command (zero corpus
				// occurrences) that used to fall off the end of this chain with no
				// trace at all. Buses A/B map to CC91/93. The 3DS sound engine has
				// no third effect bus: its handler reads the byte and does nothing
				// (disasm Session 8 Q10), so no MIDI controller (CC94/CC95 included)
				// stands in for anything, and no sound is lost by not writing one.
				// Still said once per sequence, since it shows the sequence was
				// authored for an engine with a third bus.
				Ctx.Warning(here, "fx send C (third aux bus): the engine has no such bus and ignores it; nothing written",
					"fx send C not written (the engine ignores it; it has no third effect bus)");
			}
			else if (i->second.Cmd == 0xDF)
			{
				// Damper pedal -> CC64 (hold 1). The engine thresholds this Uint8
				// exactly the way MIDI does -- NW4R sets damperFlag = (u8)arg >= 64,
				// and a held damper suppresses the note's release -- so the raw value
				// was already right for 0-127. Applying the engine's own threshold
				// extends that to the argument's full 0-255 domain: a value above 127
				// is pedal-DOWN on hardware, but the writer drops any control outside
				// 7-bit range, so the pedal event used to vanish. Normalizing keeps the
				// value in range by construction, hence no emitCtrl guard.
				// (Gota's table types this Bool, but his player never runs the command;
				// the threshold is what the matching NW4R decomps and the corpus show.)
				smfInsertControl(smf, absTime, chan, track, 64, (arg >= 64) ? 127 : 0);
			}
			else if (i->second.Cmd == 0xE0)
			{
				// Mod delay: time from note-on before the track LFO engages,
				// in 5 ms units (NW4R reads it as lfoParam.delay = arg * 5 ms;
				// NW4C is its port). CC78 "vibrato delay" is relative to the
				// patch default (64 = no change), and these SF2s program no
				// LFO delay, so 64 is the 0 ms baseline: scale the delay into
				// the upper half, saturating at 1000 ms (corpus p99 = 500 ms,
				// max = 1150 ms). The old (x/2)+64 treated the time as a
				// signed +/-64 parameter and pushed delays >= 640 ms out of
				// MIDI range entirely. The value is now always resolved, so it
				// always runs the 5 ms-units path (a negative Var/Rnd value floors
				// at the 0 ms baseline via max).
				int32_t ms = max(arg, 0) * 5;
				int32_t delay = 64 + min(ms * 63 / 1000, 63);

				// CC78's upper half tops out at 1000 ms, but the corpus reaches
				// 1150 ms; delays past 1 s all flatten to 127, so surface the loss.
				if (ms > 1000)
				{
					Ctx.Warning(here, "mod delay above 1000 ms saturates CC78 (flattened to 127)",
						"mod delay saturated (CC78 caps at 1000 ms)");
				}

				modShadow[3] = delay;

				if (trackModType == 0)
				{
					smfInsertControl(smf, absTime, chan, track, SMF_CONTROL_VIBRATODELAY, delay);
					modWire[3] = delay;
				}
				else
				{
					Ctx.Warning(here, "mod delay while the track LFO targets volume/pan; CC78 suppressed",
						"pitch-vibrato CCs suppressed (track LFO targets volume/pan)");
				}
			}
			else if (i->second.Cmd == 0xE1)
			{
				// The resolved tempo can still be <= 0 (a signed-16-bit literal, or a
				// negative Var/Rnd value). bpm == 0 makes libsmfcx's 60000000 / bpm
				// infinite and the int cast of that is UB; guard caller-side to keep
				// the vendored copy pristine. The drop still surfaces through
				// emitCtrl's notice.
				emitCtrl(Ctx, (arg > 0) && smfInsertTempoBPM(smf, absTime, track, arg), here);
			}
			else if (i->second.Cmd == 0xE3)
			{
				// Sweep pitch: a signed intra-note pitch ramp (1/64-semitone
				// units) that glides from the offset to the note's nominal
				// pitch, independent of (and additive with) portamento. No
				// static MIDI control expresses it — the faithful form is a
				// pitch-bend ramp, which is player/stage-2 territory. It was
				// previously mis-emitted as CC78 "vibrato delay", where sweeps
				// of two semitones or more also fell out of MIDI range.
				Ctx.Warning(here, "sweep pitch (intra-note pitch ramp) has no MIDI equivalent; dropped",
					"sweep pitch dropped (no MIDI equivalent)");
			}
			else if (i->second.Cmd == 0xE4)
			{
				Ctx.Warning(here, "mod period has no MIDI equivalent; dropped",
					"LFO period dropped (no MIDI equivalent)");
			}
			else if (i->second.Cmd == 0xFB)
			{
				// Envelope reset: the attack, decay, sustain, release and hold
				// overrides all go back to "none", so the instrument's own envelope
				// applies again. For the three that have a controller, that is the
				// neutral 64 of the (arg / 2) + 64 mapping, sent for each one that is
				// away from it; a track that never overrode them has nothing to undo.
				// Sustain and hold have no controller (their own commands say so when
				// they run), so there is nothing left to say here.
				const int envelopeController[3] =
					{ SMF_CONTROL_ATTACKTIME, SMF_CONTROL_DECAYTIME, SMF_CONTROL_RELEASETIME };

				for (int slot = 0; slot < 3; ++slot)
				{
					if ((e.envWire[slot] >= 0) && (e.envWire[slot] != 64))
					{
						sendEnvelope(slot, envelopeController[slot], 64);
					}
				}
			}
			else if (i->second.Cmd == 0xFC)
			{
				// 0xFC = loop end -> EMIDI CC117 (loop-end marker). Its value is
				// fixed at 127 by the EMIDI v1.1 spec (it carries no count; a
				// reader jumps back to the matching CC116, whose value holds the
				// repeat count), so emit 127 rather than the old 0 to complete a
				// valid loop pair.
				smfInsertControl(smf, absTime, chan, track, 117, 127);
			}
			else if ((i->second.Cmd == 0xFD) || (i->second.Cmd == 0xFE) || (i->second.Cmd == 0xFF))
			{
				// Return, AllocTrack, Fin: the VM's (Fin releases its notes
				// through releaseNotes).
			}
			else
			{
				// Anything the chain above does not handle used to vanish with no
				// trace (0xDE sat here for years). Parse already vets the byte, so
				// reaching this means a command was parsed but never wired up --
				// surface it instead of silently perpetuating the gap.
				char msg[64];
				snprintf(msg, sizeof(msg), "unhandled sequence command 0x%02X; dropped", i->second.Cmd);
				Ctx.Warning(here, msg, "unhandled sequence commands dropped");
			}
		}
		else
		{
			// Extended (0xF0-prefixed) command space. The variable and comparison
			// ops (0x80-0x95) execute in the sequencing VM; the mod2-4
			// multi-LFO family (0xA0-0xB1, 0xE1-0xE6; zero corpus occurrences) and
			// userproc (0xE0) drop with a notice, served by the name table below
			// (in CtrCafe byte order) alongside the unknown catch-all.
			uint8_t ext = i->second.Cmd;

			if (((ext >= 0x80) && (ext <= 0x8B)) || ((ext >= 0x90) && (ext <= 0x95)))
			{
				// The variable and comparison ops: the VM's.
			}
			else
			{
				// Still-dropped families: mod2-4 multi-LFO (0xA0-0xB1, 0xE1-0xE6;
				// zero corpus occurrences), userproc (0xE0), and the unknown
				// catch-all. One name table in CtrCafe byte order -- the old chain's
				// mod4 labels (0xAC-0xB1) were scrambled against the map, which never
				// showed because the chain was dead code (see the parse fix that
				// records the extended opcode in Cmd).
				static const map<uint8_t, const char*> extendedNames =
				{
					{ 0xA0, "mod2_curve" }, { 0xA1, "mod2_phase" },  { 0xA2, "mod2_depth" },
					{ 0xA3, "mod2_speed" }, { 0xA4, "mod2_type" },   { 0xA5, "mod2_range" },
					{ 0xA6, "mod3_curve" }, { 0xA7, "mod3_phase" },  { 0xA8, "mod3_depth" },
					{ 0xA9, "mod3_speed" }, { 0xAA, "mod3_type" },   { 0xAB, "mod3_range" },
					{ 0xAC, "mod4_curve" }, { 0xAD, "mod4_phase" },  { 0xAE, "mod4_depth" },
					{ 0xAF, "mod4_speed" }, { 0xB0, "mod4_type" },   { 0xB1, "mod4_range" },
					{ 0xE0, "userproc" },
					{ 0xE1, "mod2_delay" }, { 0xE2, "mod2_period" },
					{ 0xE3, "mod3_delay" }, { 0xE4, "mod3_period" },
					{ 0xE5, "mod4_delay" }, { 0xE6, "mod4_period" },
				};

				auto name = extendedNames.find(ext);
				char msg[64];

				if (name == extendedNames.end())
				{
					// Parse vets extended bytes, so this is the same safety net as the
					// plain chain's final else: parsed but never wired up.
					snprintf(msg, sizeof(msg), "unhandled extended command 0x%02X; dropped", ext);
					Ctx.Warning(here, msg, "unhandled sequence commands dropped");
				}
				else
				{
					const char* category = (ext == 0xE0)
						? "userproc dropped (no MIDI equivalent)"
						: "multi-LFO (mod2-4) commands dropped (not implemented)";

					snprintf(msg, sizeof(msg), "%s not implemented; dropped", name->second);
					Ctx.Warning(here, msg, category);
				}
			}
		}
	}

	// One event of a VM run that decides how a routine ends: an open of a track
	// (with what it came to) or a track stopping.
	struct SeqEvent
	{
		bool isOpen = false;
		uint64_t tick = 0;
		int track = 0;              // the open's target, or the track that stopped
		int opener = -1;            // opens: the track that executed the 0x88 (-1 for the start)
		uint32_t offset = 0;        // opens: where the target is opened
		SeqVmOpenOutcome outcome = SeqVmOpenOutcome::Initial;
		bool targetFinished = false;
		SeqVmStop why = SeqVmStop::Fin;

		static SeqEvent open(const SeqVmOpenReport& r)
		{
			SeqEvent e;
			e.isOpen = true;
			e.tick = r.tick;
			e.track = r.target;
			e.opener = r.opener;
			e.offset = r.offset;
			e.outcome = r.outcome;
			e.targetFinished = r.targetFinished;
			return e;
		}

		static SeqEvent stop(int track, uint64_t tick, SeqVmStop why)
		{
			SeqEvent e;
			e.tick = tick;
			e.track = track;
			e.why = why;
			return e;
		}

		bool operator==(const SeqEvent& o) const
		{
			return (isOpen == o.isOpen) && (tick == o.tick) && (track == o.track) && (opener == o.opener)
				&& (offset == o.offset) && (outcome == o.outcome) && (targetFinished == o.targetFinished)
				&& (why == o.why);
		}

		// Whether this open closes the routine its target is running, or was about
		// to run: a new routine starts, or (a bad offset) the old one is stopped.
		// An open that finds its track finished closes nothing: the console gave
		// the track back at its Fin, and that Fin already ended its notes.
		bool closesTarget() const
		{
			return isOpen && !targetFinished
				&& ((outcome == SeqVmOpenOutcome::FirstOpen) || (outcome == SeqVmOpenOutcome::ReOpen)
					|| (outcome == SeqVmOpenOutcome::BadOffset));
		}

		// Whether this open starts a routine.
		bool startsRoutine() const
		{
			return isOpen
				&& ((outcome == SeqVmOpenOutcome::Initial) || (outcome == SeqVmOpenOutcome::FirstOpen)
					|| (outcome == SeqVmOpenOutcome::ReOpen));
		}
	};

	// Pass 1 of Cseq::Export: runs the VM and writes nothing, only logging every
	// open and every stop in the order they happen, and counting the notes of
	// length 0.
	class SeqEventRecorder : public SeqVmSink
	{
	public:
		vector<SeqEvent> events;
		size_t zeroLengthNotes = 0;

		void opened(const SeqVmOpenReport& report) override
		{
			events.push_back(SeqEvent::open(report));
		}

		void stopped(int track, uint64_t tick, SeqVmStop why, SeqVmCmdIt /*cmd*/) override
		{
			events.push_back(SeqEvent::stop(track, tick, why));
		}

		void note(int /*track*/, const SeqVmNote& n) override
		{
			if (n.length == 0)
			{
				++zeroLengthNotes;
			}
		}
	};

	// One VM run feeding two sinks: a voice model, which answers the note-finish
	// wait, and the pass's own sink. Every report reaches the model first.
	class SeqVmTee : public SeqVmSink
	{
	public:
		SeqVmTee(SeqVoiceModel& voices, SeqVmSink& pass) : model(voices), sink(pass) {}

		void beforeTrackTick(int track, uint64_t tick) override { model.beforeTrackTick(track, tick); sink.beforeTrackTick(track, tick); }
		void openClosesTrack(const SeqVmOpen& open) override { model.openClosesTrack(open); sink.openClosesTrack(open); }
		void trackOpened(const SeqVmOpen& open) override { model.trackOpened(open); sink.trackOpened(open); }
		void opened(const SeqVmOpenReport& report) override { model.opened(report); sink.opened(report); }
		void trackStopped(int track, SeqVmStop why, uint64_t tick) override { model.trackStopped(track, why, tick); sink.trackStopped(track, why, tick); }
		void stopped(int track, uint64_t tick, SeqVmStop why, SeqVmCmdIt cmd) override { model.stopped(track, tick, why, cmd); sink.stopped(track, tick, why, cmd); }
		void reached(int track, uint64_t tick, SeqVmCmdIt cmd) override { model.reached(track, tick, cmd); sink.reached(track, tick, cmd); }
		void executed(const SeqVmExec& exec) override { model.executed(exec); sink.executed(exec); }
		void note(int track, const SeqVmNote& n) override { model.note(track, n); sink.note(track, n); }
		void command(int track, const SeqVmCommand& c) override { model.command(track, c); sink.command(track, c); }
		void countedLoopEnd(int track, uint64_t tick, SeqVmCmdIt at, uint32_t start, bool idle) override { model.countedLoopEnd(track, tick, at, start, idle); sink.countedLoopEnd(track, tick, at, start, idle); }
		bool trackSounding(int track) override { return model.trackSounding(track); }

		void commandDropped(int track, uint64_t tick, uint32_t offset, const CseqCmd& cmd) override
		{
			model.commandDropped(track, tick, offset, cmd);
			sink.commandDropped(track, tick, offset, cmd);
		}

		void diag(int track, uint64_t tick, SeqVmCmdIt cmd, SeqVmDiag kind, int32_t detail) override
		{
			model.diag(track, tick, cmd, kind, detail);
			sink.diag(track, tick, cmd, kind, detail);
		}

	private:
		SeqVoiceModel& model;
		SeqVmSink& sink;
	};

	// How a run the voice model clocked came to an end.
	struct SteppedRun
	{
		bool held = false;          // every running track was parked on a sound that never ends
		bool capped = false;        // the model's clock reached its bound
		uint64_t lastTick = 0;      // the last tick stepped
	};

	// Step the VM one tick at a time on the model's clock until no track runs,
	// every track still running is parked for good (nothing is left that could
	// open it again), or the clock reaches its bound.
	SteppedRun runStepped(SeqVm& vm, SeqVoiceModel& model)
	{
		SteppedRun run;

		while (vm.anyActive())
		{
			bool allHeld = true;

			for (int t = 0; (t < 16) && allHeld; ++t)
			{
				if (vm.trackActive(t) && (!vm.trackParked(t) || !model.trackHoldsForever(t)))
				{
					allHeld = false;
				}
			}

			if (allHeld)
			{
				run.held = true;
				break;
			}

			if (!model.advanceTick())
			{
				run.capped = true;
				break;
			}

			vm.step();
		}

		run.lastTick = (vm.ticks() > 0) ? (vm.ticks() - 1) : 0;

		return run;
	}

	// Pass 2 of Cseq::Export: runs the VM again and turns what it reports into
	// the .mid (through CseqMidiSink) and into the converter's notices.
	//
	// A routine is one execution of a track, from the open that starts it (or
	// the sequence's start) until the track stops or a later 0x88 closes it. A
	// note written early in a routine must already be cut at the 0x88 that will
	// close it, so this pass takes, from pass 1's log, whether and where each
	// routine will be closed; the VM is deterministic, so the two runs meet the
	// same events in the same order, which is checked as they come.
	//
	// Under -w the warnings of one sequence are printed per track index, then per
	// routine of that index in time order (a bad-offset open counts as one), then
	// in the order they were raised; tag() names the routine before anything is
	// raised.
	class CseqExportDriver : public SeqVmSink
	{
	public:
		CseqExportDriver(ParseContext& ctx, CseqMidiSink& midi, const map<uint32_t, CseqCmd>& cmds,
			uint32_t dataOffsetIn, const vector<SeqEvent>& events);

		// Called after the VM has run: every logged event must have been met.
		void finish();

		// The lengths a voice model measured for the notes of length 0, in the
		// order the VM plays them (the model's run of pass 1); each such note is
		// written with its length.
		void measureZeroLength(const vector<SeqZeroLengthNote>& notes) { measured = &notes; }

		// No voice model can measure this sequence's notes of length 0: each is
		// written with length 0 and a notice saying why.
		void zeroLengthUnknown(const string& why) { unknownWhy = why; }

		// The run stopped at endTick with `track` still running (parked for good,
		// or at the clock's bound): its routine ends there. A held tie lasts at
		// least minHold ticks.
		void endUnfinished(int track, uint32_t endTick, uint32_t minHold);

		// The positions of the 0x88s that found their track finished, in the
		// order they came.
		const vector<uint32_t>& goneOpens() const { return gone; }

		void opened(const SeqVmOpenReport& report) override;
		void reached(int track, uint64_t tick, SeqVmCmdIt cmd) override;
		void executed(const SeqVmExec& exec) override;
		void diag(int track, uint64_t tick, SeqVmCmdIt cmd, SeqVmDiag kind, int32_t detail) override;
		void countedLoopEnd(int track, uint64_t tick, SeqVmCmdIt at, uint32_t start, bool idle) override;
		void stopped(int track, uint64_t tick, SeqVmStop why, SeqVmCmdIt cmd) override;

	private:
		// The routine a track index is running, or last ran.
		struct Routine
		{
			uint32_t ordinal = 0;       // its place among the index's routines (the -w tag)
			bool live = false;          // started and not yet stopped or closed
			bool executed = false;      // reached at least one command

			// The routine's last command was a note it waits for, or a rest, and
			// the track is waiting it out (see closeRoutine).
			bool offEndPending = false;
			uint32_t offEndTick = 0;
		};

		uint32_t pos(SeqVmCmdIt it) const { return dataOffset + 8 + it->first; }
		void tag(int track) { Ctx.SetWarningTag(static_cast<uint32_t>(track), routines[track].ordinal); }
		void match(const SeqEvent& e);
		void closeRoutine(const SeqVmOpenReport& report);
		void endRoutine(int track, uint32_t endTick);

		ParseContext& Ctx;
		CseqMidiSink& sink;
		const map<uint32_t, CseqCmd>& commands;
		uint32_t dataOffset;

		const vector<SeqEvent>& log;
		size_t logPos = 0;
		bool diverged = false;

		// Per logged event that starts a routine: whether a later 0x88 closes it,
		// and that 0x88's tick.
		vector<pair<bool, uint32_t>> cutOff;

		Routine routines[16];
		uint32_t nextOrdinal[16] = { 0 };

		// Whether the index has already spent its execution budget.
		bool budgetSpent[16] = { false };

		vector<uint32_t> gone;

		// The voice model's measurements (see measureZeroLength), the next one to
		// use, and whether they stopped matching the notes this run plays.
		const vector<SeqZeroLengthNote>* measured = nullptr;
		size_t nextMeasured = 0;
		bool measuredLost = false;

		string unknownWhy;
	};

	CseqExportDriver::CseqExportDriver(ParseContext& ctx, CseqMidiSink& midi, const map<uint32_t, CseqCmd>& cmds,
		uint32_t dataOffsetIn, const vector<SeqEvent>& events)
		: Ctx(ctx), sink(midi), commands(cmds), dataOffset(dataOffsetIn), log(events), cutOff(events.size(), { false, 0u })
	{
		// A routine's cut-off is the next open of its index, in the order the
		// opens happen, that closes it.
		bool closerKnown[16] = { false };
		uint32_t closerTick[16] = { 0 };

		for (size_t k = events.size(); k-- > 0; )
		{
			const SeqEvent& e = events[k];

			if (!e.isOpen || (e.track < 0) || (e.track >= 16))
			{
				continue;
			}

			if (e.startsRoutine())
			{
				cutOff[k] = { closerKnown[e.track], closerTick[e.track] };
			}

			if (e.closesTarget())
			{
				closerKnown[e.track] = true;
				closerTick[e.track] = static_cast<uint32_t>(e.tick);
			}
		}
	}

	// Pass 2 must meet pass 1's events in pass 1's order. Should it ever not, the
	// cut-offs taken from the log no longer belong to the routines they would be
	// applied to, so none is applied from then on, and the .mid is still written.
	// What the log gives is foreknowledge only: where to clip a note as it is
	// written. A routine's close (its tie, its end tick) is always taken from
	// the open pass 2 itself meets, with or without a usable log, so after a
	// mismatch a re-opened track still ends there and only its notes run long.
	void CseqExportDriver::match(const SeqEvent& e)
	{
		if (diverged)
		{
			return;
		}

		if ((logPos < log.size()) && (log[logPos] == e))
		{
			++logPos;
			return;
		}

		diverged = true;

		Ctx.Warning(dataOffset + 8, "the two runs of the sequencing VM disagree; OpenTrack cut-offs not applied",
			"internal: sequencing VM runs disagreed (OpenTrack cut-offs not applied)");
	}

	void CseqExportDriver::finish()
	{
		if (!diverged && (logPos != log.size()))
		{
			diverged = true;

			Ctx.Warning(dataOffset + 8, "the two runs of the sequencing VM disagree; OpenTrack cut-offs not applied",
				"internal: sequencing VM runs disagreed (OpenTrack cut-offs not applied)");
		}
	}

	// An open (ReOpen, a bad offset, or a FirstOpen of a track that has not run
	// yet) ends the routine its target is running. The console closes the track
	// at the 0x88, releasing every note it is sounding, so a held tie closes at
	// the 0x88's tick (one tick later if it only began there: a note-off written
	// at its own note-on tick sorts ahead of it and leaves the note sounding),
	// and the routine ends at the tick the new routine starts: the 0x88's tick
	// for a higher index, the next tick for a lower one, which the console has
	// already visited in this tick. A routine that never reached a command
	// writes nothing and ends nothing.
	void CseqExportDriver::closeRoutine(const SeqVmOpenReport& report)
	{
		Routine& r = routines[report.target];

		if (r.live && r.executed)
		{
			const uint32_t release = static_cast<uint32_t>(report.tick);
			uint32_t endTick = release + ((report.target < report.opener) ? 1u : 0u);

			Ctx.SetWarningTag(static_cast<uint32_t>(report.target), r.ordinal);

			// A routine whose last command was a note it waits for, or a rest,
			// ends at the tick that wait runs out, also when the 0x88 closes it
			// sooner: the tie closes there too, and the track's end timing covers
			// it. That is the end the .mid's track bookkeeping records for a track
			// that runs off the end of the data; only the notes are cut at the
			// 0x88.
			if (r.offEndPending)
			{
				endTick = r.offEndTick;
				sink.closeTie(report.target, endTick);
			}
			else
			{
				sink.closeTieAtRelease(report.target, release);
			}

			sink.foldEnd(report.target, endTick);
			sink.setEndTiming(report.target);
		}

		r.live = false;
	}

	// A routine stopped at endTick: a held tie closes there, and the index's SMF
	// track end timing covers it.
	void CseqExportDriver::endRoutine(int track, uint32_t endTick)
	{
		Routine& r = routines[track];

		if (r.live && r.executed)
		{
			sink.closeTie(track, endTick);
			sink.foldEnd(track, endTick);
			sink.setEndTiming(track);
		}

		r.live = false;
	}

	void CseqExportDriver::endUnfinished(int track, uint32_t endTick, uint32_t minHold)
	{
		Routine& r = routines[track];

		if (r.live && r.executed)
		{
			tag(track);

			sink.foldEnd(track, sink.closeHeld(track, endTick, minHold));
			sink.setEndTiming(track);
		}

		r.live = false;
	}

	void CseqExportDriver::opened(const SeqVmOpenReport& report)
	{
		const size_t at = logPos;

		match(SeqEvent::open(report));

		switch (report.outcome)
		{
			case SeqVmOpenOutcome::Initial:
			case SeqVmOpenOutcome::FirstOpen:
			case SeqVmOpenOutcome::ReOpen:
			{
				closeRoutine(report);

				Routine& r = routines[report.target];

				r.ordinal = nextOrdinal[report.target]++;
				r.live = true;
				r.executed = false;
				r.offEndPending = false;

				const bool cut = !diverged && cutOff[at].first;

				sink.beginRun(report.target, cut, cut ? cutOff[at].second : 0u);
				break;
			}

			case SeqVmOpenOutcome::BadOffset:
				// An OpenTrack whose target is not a command boundary (malformed
				// input only) starts nothing, and stops what its track was running.
				closeRoutine(report);

				Ctx.SetWarningTag(static_cast<uint32_t>(report.target), nextOrdinal[report.target]++);
				sink.openBadOffset(dataOffset + 8 + report.offset);
				break;

			case SeqVmOpenOutcome::Gone:
				// Said after the run, once the sequence's other notices are out.
				gone.push_back(pos(report.openCmd));
				break;

			case SeqVmOpenOutcome::Unallocated:
				tag(report.opener);
				sink.openUnallocated(pos(report.openCmd));
				break;

			case SeqVmOpenOutcome::CapRefused:
				tag(report.opener);
				sink.openCapRefused(pos(report.openCmd));
				break;

			case SeqVmOpenOutcome::IndexRange:
				tag(report.opener);
				sink.openIndexRange(pos(report.openCmd));
				break;
		}
	}

	void CseqExportDriver::reached(int track, uint64_t tick, SeqVmCmdIt cmd)
	{
		Routine& r = routines[track];

		tag(track);

		r.executed = true;
		r.offEndPending = false;

		sink.reach(track, static_cast<uint32_t>(tick), cmd);
	}

	void CseqExportDriver::executed(const SeqVmExec& exec)
	{
		const uint32_t tick = static_cast<uint32_t>(exec.tick);
		const CseqCmd& cmd = exec.cmd->second;

		tag(exec.track);

		// A note the VM plays with length 0 (a negative length counts as 0).
		const bool zeroLength = !cmd.Extended && (cmd.Cmd < 0x80) && (exec.primary <= 0);
		const SeqZeroLengthNote* m = nullptr;
		int32_t zeroLengthAs = 0;

		if (zeroLength && (measured != nullptr) && !measuredLost)
		{
			if (nextMeasured < measured->size())
			{
				const SeqZeroLengthNote& z = (*measured)[nextMeasured++];

				if ((z.track == exec.track) && (z.tick == exec.tick) && (z.offset == exec.cmd->first))
				{
					m = &z;
				}
			}

			if (m == nullptr)
			{
				measuredLost = true;

				Ctx.Warning(pos(exec.cmd), "the voice model's runs disagree; notes of length 0 written with length 0 from here",
					"internal: voice model runs disagreed (zero-length notes written with length 0)");
			}
			else
			{
				zeroLengthAs = static_cast<int32_t>(min<uint64_t>(m->endTick - m->tick, INT32_MAX));
			}
		}

		sink.command(exec.track, tick, exec.cmd, exec.primary, exec.noteWait, zeroLengthAs);

		// What is said about a length-0 note is about how it is written, so a note
		// that is not written (a muted track's, or one whose velocity cannot be
		// written) gets none.
		if (sink.wroteNote())
		{
			if (zeroLength && !unknownWhy.empty())
			{
				Ctx.Warning(pos(exec.cmd), unknownWhy, kZeroUnknownCategory);
			}
			else if ((m != nullptr) && !sink.tieMode(exec.track))
			{
				if (m->endless)
				{
					Ctx.Warning(pos(exec.cmd), "zero-length note on a sound only the game would stop; written to the end of the sequence",
						kZeroHeldCategory);
				}
				else if (m->sounds && !m->resolved)
				{
					Ctx.Warning(pos(exec.cmd), "zero-length note whose wave is not in the archive; it ends at its release, or after one tick",
						kZeroNoWaveCategory);
				}
			}
		}

		// The last command of the data, if the track waits on it, leaves the
		// track to run off the end once the wait runs out (see closeRoutine).
		if (!cmd.Extended && (next(exec.cmd) == commands.end()) && (exec.primary > 0)
			&& (((cmd.Cmd < 0x80) && exec.noteWait) || (cmd.Cmd == 0x80)))
		{
			routines[exec.track].offEndPending = true;
			routines[exec.track].offEndTick = tick + static_cast<uint32_t>(exec.primary);
		}
	}

	void CseqExportDriver::diag(int track, uint64_t /*tick*/, SeqVmCmdIt cmd, SeqVmDiag kind, int32_t detail)
	{
		const uint32_t here = pos(cmd);

		tag(track);

		switch (kind)
		{
			case SeqVmDiag::VarIndexDrop:
			case SeqVmDiag::VarOpIndexRange:
				Ctx.Warning(here, "variable index out of range; command dropped",
					"variable index out of range (command dropped)");
				break;

			case SeqVmDiag::VarUnwritten:
			{
				// A read of a slot the sequence never wrote is where the init-0
				// stand-in does its work (on hardware the game seeds such slots).
				char msg[80];
				snprintf(msg, sizeof(msg),
					"variable %d read before any write; converter default %d stands in", detail, kVarInit);
				Ctx.Warning(here, msg,
					"variables read before any write (converter init-0 default)");
				break;
			}

			case SeqVmDiag::RndMidpoint:
				Ctx.Warning(here, "Rnd argument approximated by its range midpoint",
					"Rnd-valued arguments approximated (range midpoint)");
				break;

			case SeqVmDiag::DivZero:
				Ctx.Warning(here, "divvar by zero; variable left unchanged",
					"variable divide/modulo by zero (skipped)");
				break;

			case SeqVmDiag::ModZero:
				Ctx.Warning(here, "modvar by zero; variable left unchanged",
					"variable divide/modulo by zero (skipped)");
				break;

			case SeqVmDiag::Randvar:
				Ctx.Warning(here, "randvar approximated by the operand midpoint (VM is PRNG-free)",
					"randvar approximated (operand midpoint)");
				break;

			case SeqVmDiag::JumpTargetMissing:
				Ctx.Warning(here, "jump target out of range; jump ignored",
					"jump targets out of range (jump ignored)");
				break;

			case SeqVmDiag::CondRetakeUnchanged:
				Ctx.Warning(here, "conditional backward jump with unchanged state; loop not repeated (spin-wait broken out)",
					"conditional loops broken (unchanged state / spin-wait)");
				break;

			case SeqVmDiag::CondRetakeBudget:
				Ctx.Warning(here, "conditional loop exceeded the revisit budget; loop broken",
					"conditional loops broken (revisit budget exhausted)");
				break;

			case SeqVmDiag::CallTargetMissing:
				Ctx.Warning(here, "call target out of range; call ignored",
					"call targets out of range (call ignored)");
				break;

			case SeqVmDiag::RerollExitTaken:
				Ctx.Warning(here, "re-roll loop exit taken once (sequence-rolled condition always clears on hardware)",
					"re-roll loop exits taken once (PRNG-free stand-in never clears them)");
				break;
		}
	}

	// The end of a counted loop whose count is 0 (it never ends), where the VM
	// ends the track: the same whole-song loop span a jump back marks, with its
	// start handed over (a 0xFC names no target of its own). A loop whose body
	// did nothing gets no span: it is a track waiting out the rest of the song,
	// with nothing in it to repeat, and players that read these markers take a
	// second pair beside the song's real one badly (one loops from the earliest
	// start to the latest end, one takes the last pair, one refuses the loop).
	// The track still ends here.
	void CseqExportDriver::countedLoopEnd(int track, uint64_t tick, SeqVmCmdIt /*at*/, uint32_t start, bool idle)
	{
		if (!idle)
		{
			sink.wholeSongLoop(track, static_cast<uint32_t>(tick), start);
		}
	}

	void CseqExportDriver::stopped(int track, uint64_t tick, SeqVmStop why, SeqVmCmdIt cmd)
	{
		const uint32_t endTick = static_cast<uint32_t>(tick);

		match(SeqEvent::stop(track, tick, why));

		tag(track);

		switch (why)
		{
			case SeqVmStop::Fin:
				sink.releaseNotes(track, endTick);
				break;

			case SeqVmStop::LoopBack:
				// A jump back names its own loop target; the 0xFC of a counted
				// loop that never ends names nothing, and its span was marked as
				// the loop ended (countedLoopEnd, which the VM hands the 0xD4's
				// offset to).
				if (!cmd->second.Extended && (cmd->second.Cmd == 0xFC))
				{
					break;
				}

				sink.wholeSongLoop(track, endTick, static_cast<uint32_t>(cmd->second.Args[0]));
				break;

			case SeqVmStop::StrayReturn:
				// A Return with no matching Call. These archives pack many
				// sequence entries into one shared bank, and an entry's start
				// offset often lands on a helper subroutine that ends in Return.
				// The track ends there, and unlike a Fin it leaves the notes it is
				// sounding at their written lengths, as the player does at the
				// same spot: this is where the conversion stops, not where the
				// console closes the track.
				Ctx.Warning(pos(cmd), "Return with empty call stack; ending track");
				break;

			case SeqVmStop::ExecBudget:
				// The budget is the index's, across its re-opens: it is said once,
				// at the command that tripped it, and a later routine of the index
				// converts nothing.
				if ((cmd != commands.end()) && !budgetSpent[track])
				{
					sink.reach(track, endTick, cmd);
					routines[track].executed = true;

					Ctx.Warning(pos(cmd), "track exceeded the execution budget (likely a call cycle); ending track",
						"track execution budget exceeded (track ended)");
				}

				budgetSpent[track] = true;
				break;

			case SeqVmStop::RanOffEnd:
				break;
		}

		endRoutine(track, endTick);
	}
}

bool Cseq::Export(uint32_t startOffset, uint32_t allocMask, const SeqVoiceBinding* voices, const string* outPath)
{
	// Nothing here reads through the context; the scope keeps a read added later
	// held to this sequence's own buffer.
	ParseContext::ReaderScope reading(Ctx, Frame);

	// The parsed command map plus DataOffset are the whole input; Data is never
	// read here. Every diagnostic locates via stored offsets (DataOffset + 8 +
	// the command's own offset), so its AT POSITION is the true DATA-relative
	// offset with no pointer to resolve and no dependence on which frames are
	// live (the group-resident/deferred case included).
	const map<uint32_t, CseqCmd>& commands = Commands;
	const uint32_t dataOffset = DataOffset;

	// The VM begins at this entry's start offset within the shared bank. If it
	// does not land on a command boundary (a malformed offset, or an archive
	// that stores it differently), the VM starts from the top rather than skip
	// the sequence.
	auto first = commands.find(startOffset);

	if (first == commands.end())
	{
		if (startOffset != 0)
		{
			Ctx.Warning(dataOffset + 8, "sequence start offset is not a command boundary; starting from the top");
		}

		first = commands.begin();
	}

	// The SMF and the channel map for this entry (from the resolved start).
	CseqMidiSink sink(Ctx, commands, dataOffset, (first != commands.end()) ? first->first : startOffset, allocMask);

	// Pass 1: learn how every routine ends.
	SeqEventRecorder recorder;

	{
		SeqVm vm(commands, allocMask, SeqVmPolicy::exporter(), recorder);

		if (vm.start(startOffset))
		{
			vm.run();
		}
	}

	// A note of length 0 holds its track, under note-wait, until every sound the
	// track started has ended, and sounds itself until it is released or its
	// wave runs out: both take the voices of the sequence's bank, which a voice
	// model has. With one, pass 1 runs again with the model and parking on, so
	// the log comes from the run pass 2 repeats, and pass 2 does the same, each
	// on a fresh model. A sequence with no such note is converted as before.
	unique_ptr<SeqVoiceModel> pass1Model;
	unique_ptr<SeqVoiceModel> pass2Model;

	if ((recorder.zeroLengthNotes > 0) && (voices != nullptr) && (voices->models != nullptr))
	{
		pass1Model = voices->models->make(voices->bankSlots);
		pass2Model = voices->models->make(voices->bankSlots);
	}

	const bool parkedRuns = (pass1Model != nullptr) && (pass2Model != nullptr);

	SeqVmPolicy parking = SeqVmPolicy::exporter();
	parking.zeroLengthNoteParks = true;

	vector<SeqZeroLengthNote> measured;
	uint32_t heldTicks = 0;

	if (parkedRuns)
	{
		SeqEventRecorder parkedRecorder;
		SeqVmTee tee(*pass1Model, parkedRecorder);
		SeqVm vm(commands, allocMask, parking, tee);

		if (vm.start(startOffset))
		{
			runStepped(vm, *pass1Model);
		}

		measured = pass1Model->zeroLengthNotes();
		heldTicks = static_cast<uint32_t>(min<uint64_t>(4 * static_cast<uint64_t>(pass1Model->timebase()), UINT32_MAX));
		recorder.events = std::move(parkedRecorder.events);
		pass1Model.reset(); // its tick record is spent; pass 2 runs its own
	}

	// Pass 2: write the .mid and raise the notices.
	CseqExportDriver driver(Ctx, sink, commands, dataOffset, recorder.events);

	if (parkedRuns)
	{
		driver.measureZeroLength(measured);
	}
	else if ((recorder.zeroLengthNotes > 0) && (voices != nullptr))
	{
		driver.zeroLengthUnknown((voices->models == nullptr)
			? "zero-length note in a sequence no INFO entry binds to a bank; its length is unknown, written with length 0"
			: "zero-length note whose bank cannot be loaded from the archive; its length is unknown, written with length 0");
	}

	{
		ParseContext::DeferredWarningsScope deferred(Ctx);

		if (parkedRuns)
		{
			SeqVmTee tee(*pass2Model, driver);
			SeqVm vm(commands, allocMask, parking, tee);

			if (vm.start(startOffset))
			{
				SteppedRun run = runStepped(vm, *pass2Model);

				// The tracks still running are parked for good (or the clock gave
				// out): the sequence ends here for them.
				for (int t = 0; t < 16; ++t)
				{
					if (vm.trackActive(t))
					{
						driver.endUnfinished(t, static_cast<uint32_t>(run.lastTick), heldTicks);
					}
				}

				if (run.capped)
				{
					Ctx.Warning(dataOffset + 8, "the voice model's clock reached its bound (an hour, or 2^24 ticks); conversion stopped there",
						"internal: voice model clock bound reached (conversion stopped there)");
				}
			}
		}
		else
		{
			SeqVm vm(commands, allocMask, SeqVmPolicy::exporter(), driver);

			if (vm.start(startOffset))
			{
				vm.run();
			}
		}

		driver.finish();
	}

	// The opens that found no track, after the sequence's other notices, in the
	// order the opens came.
	for (uint32_t pos : driver.goneOpens())
	{
		sink.openGone(pos);
	}

	// The .mid goes beside FileName (the .bcseq path, minus "bcseq" plus "mid")
	// unless this entry's own path was handed in: a loose multi-entry bank writes
	// one .mid per label, each named for the label and not for the file.
	sink.write((outPath != nullptr) ? *outPath : FileName.substr(0, FileName.length() - 5).append("mid"));

	return true;
}
