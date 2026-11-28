#include "SeqVm.hpp"

#include <stdexcept>

using namespace std;

namespace
{
	// Per-track execution backstop (mirrors Cseq::Export's kTrackExecBudget
	// intent): a Call cycle or an all-zero-length spin would otherwise never
	// yield. Counted per track across its re-opens, not per tick. When exceeded
	// the track ends.
	constexpr uint32_t kTrackExecBudget = 1u << 20;
	constexpr uint32_t kCondRetakeBudget = 1024;
}

SeqVm::SeqVm(const map<uint32_t, CseqCmd>& cmds, uint32_t mask, const SeqVmPolicy& rules, SeqVmSink& out)
	: commands(cmds), policy(rules), sink(out), allocMask(mask)
{
	// Only the player's side of each policy switch is implemented so far. A
	// consumer that asks for the other side must not silently get the player's,
	// in any build, so this is not an assert.
	if ((policy.loopBack != SeqVmPolicy::LoopBack::EndTrack)
		|| (policy.badOpenOffset != SeqVmPolicy::BadOpenOffset::KeepRoutine)
		|| (policy.maxOpens != 0))
	{
		throw std::logic_error("SeqVm: a policy value that is not implemented yet was requested");
	}
}

bool SeqVm::start(uint32_t startOffset)
{
	// Start the conductor track at the entry's start offset (fall back to the
	// top if it is not a command boundary, as Cseq::Export does).
	auto first = commands.find(startOffset);

	if (first == commands.end())
	{
		first = commands.begin();
	}

	if (first == commands.end())
	{
		return false;
	}

	tracks[0].active = true;
	tracks[0].cursor = first;

	SeqVmOpen open{ tick, 0, first->first, -1, startOffset, true };
	sink.trackOpened(open);

	return true;
}

bool SeqVm::anyActive() const
{
	for (const Track& t : tracks)
	{
		if (t.active)
		{
			return true;
		}
	}

	return false;
}

int16_t SeqVm::readVar(int track, int32_t idx) const
{
	if (idx < 32)
	{
		return globalVars[idx];
	}

	return tracks[track].vars[idx - 32];
}

void SeqVm::writeVar(int track, int32_t idx, int32_t value)
{
	int16_t v = static_cast<int16_t>(value);

	if (idx < 32)
	{
		if (globalVars[idx] != v || !globalWritten[idx])
		{
			globalVars[idx] = v;
			globalWritten[idx] = true;
			++vmVersion;
		}
	}
	else
	{
		Track& t = tracks[track];

		if (t.vars[idx - 32] != v || !t.varWritten[idx - 32])
		{
			t.vars[idx - 32] = v;
			t.varWritten[idx - 32] = true;
			++vmVersion;
		}
	}
}

// Resolve a command's Suffix1-governed argument the way Cseq::Export does:
// a Var slot reads the live VM (out-of-range -> drop), a Rnd slot stands in
// the range midpoint (PRNG-free; stage 4 wires the real LCG), else the raw.
int32_t SeqVm::resolveArg(int track, const CseqCmd& cmd, int slot, bool& drop) const
{
	int32_t raw = cmd.Args[slot];

	if (cmd.Suffix1 == SuffixType::Var)
	{
		if (raw < 0 || raw >= 48)
		{
			drop = true;
			return 0;
		}

		return readVar(track, raw);
	}

	if (cmd.Suffix1 == SuffixType::Rnd)
	{
		return (cmd.Arg1Rnd.first + cmd.Arg1Rnd.second) / 2;
	}

	return raw;
}

// A `_t`-suffixed command appends a trailing s16 ramp DURATION (in ticks) after
// its own arguments (parse: Suffix2 Time/TimeRnd/TimeVar). Resolve it the way
// the primary arg resolves -- a TimeVar reads the live VM, a TimeRnd stands in
// the range midpoint (PRNG-free), a plain Time is the raw s16. Returns 0 (an
// instant set) for a non-`_t` command or a negative/dropped duration.
uint32_t SeqVm::rampTicks(int track, const CseqCmd& cmd) const
{
	if (cmd.Suffix2 == SuffixType::None || cmd.Args.empty())
	{
		return 0;
	}

	int32_t last = static_cast<int32_t>(cmd.Args.size()) - 1;
	int32_t dur = cmd.Args[last];

	if (cmd.Suffix2 == SuffixType::TimeRnd)
	{
		dur = (cmd.Arg2Rnd.first + cmd.Arg2Rnd.second) / 2;
	}
	else if (cmd.Suffix2 == SuffixType::TimeVar)
	{
		int32_t idx = cmd.Args[last];

		if (idx < 0 || idx >= 48)
		{
			return 0;
		}

		dur = readVar(track, idx);
	}

	return (dur > 0) ? static_cast<uint32_t>(dur) : 0;
}

// The extended (0xF0) variable + comparison ops -- ported verbatim from
// Cseq::Export's convert-time VM so [If] gates resolve exactly. All instant
// (no time), so a track never desyncs on them. Any other extended op goes to
// the sink.
void SeqVm::execExtended(int track, uint32_t offset, const CseqCmd& cmd)
{
	uint8_t ext = cmd.Cmd;
	Track& t = tracks[track];

	if (ext >= 0x80 && ext <= 0x8B)
	{
		int32_t idx = cmd.Args[0];

		if (idx < 0 || idx >= 48)
		{
			sink.commandDropped(track, tick, offset, cmd);
			return;
		}

		bool drop = false;
		int32_t op = resolveArg(track, cmd, 1, drop);

		if (drop)
		{
			sink.commandDropped(track, tick, offset, cmd);
			return;
		}

		int32_t cur = readVar(track, idx);

		switch (ext)
		{
			case 0x80: writeVar(track, idx, op); break;
			case 0x81: writeVar(track, idx, cur + op); break;
			case 0x82: writeVar(track, idx, cur - op); break;
			case 0x83: writeVar(track, idx, cur * op); break;
			case 0x84: if (op != 0) { writeVar(track, idx, cur / op); } break;
			case 0x85:
			{
				int32_t v = cur;

				if (op >= 0)
				{
					v = (op >= 16) ? 0 : static_cast<int32_t>(static_cast<uint32_t>(v) << op);
				}
				else
				{
					int32_t rs = -op;
					v = v >> ((rs >= 16) ? 15 : rs);
				}

				writeVar(track, idx, v);
				break;
			}
			case 0x86: writeVar(track, idx, op / 2); break;  // randvar -> midpoint
			case 0x87: writeVar(track, idx, cur & op); break;
			case 0x88: writeVar(track, idx, cur | op); break;
			case 0x89: writeVar(track, idx, cur ^ op); break;
			case 0x8A: writeVar(track, idx, ~static_cast<uint16_t>(op)); break;
			case 0x8B: if (op != 0) { writeVar(track, idx, cur % op); } break;
			default: break;
		}
	}
	else if (ext >= 0x90 && ext <= 0x95)
	{
		int32_t idx = cmd.Args[0];

		if (idx < 0 || idx >= 48)
		{
			sink.commandDropped(track, tick, offset, cmd);
			return;
		}

		bool drop = false;
		int32_t op = resolveArg(track, cmd, 1, drop);

		if (drop)
		{
			sink.commandDropped(track, tick, offset, cmd);
			return;
		}

		int32_t lhs = readVar(track, idx);
		bool result = t.cmpFlag;

		switch (ext)
		{
			case 0x90: result = (lhs == op); break;
			case 0x91: result = (lhs >= op); break;
			case 0x92: result = (lhs >  op); break;
			case 0x93: result = (lhs <= op); break;
			case 0x94: result = (lhs <  op); break;
			case 0x95: result = (lhs != op); break;
			default: break;
		}

		if (result != t.cmpFlag)
		{
			t.cmpFlag = result;
			++vmVersion;
		}
	}
	else
	{
		// mod2-4 / userproc: no sequencing effect, instant.
		bool drop = false;
		int32_t value = cmd.Args.empty() ? 0 : resolveArg(track, cmd, 0, drop);
		SeqVmCommand c{ tick, offset, cmd, value, drop, rampTicks(track, cmd) };
		sink.command(track, c);
	}
}

// Activate a track at `offset`. The first open gives it fresh per-track state
// (SeqTrack::InitParam); a later one keeps its parameters and resets only the
// parse state (see below).
// Re-opening a track closes it first (Session 8 Q1, 0x2E3804 SeqTrack::Close),
// which releases every channel it owns -- before the engine looks at the new
// offset (0x2E3814), so also when that offset is no command.
void SeqVm::openTrack(int opener, uint32_t at, int idx, uint32_t offset)
{
	Track& t = tracks[idx];

	SeqVmOpen open{ tick, idx, offset, opener, at, !t.ranAtAll };
	sink.openClosesTrack(open);

	auto it = commands.find(offset);

	if (it == commands.end())
	{
		// BadOpenOffset::KeepRoutine: the target keeps its active flag, read
		// position and wait, so a running track runs on in its old routine.
		// TODO(BadOpenOffset::StopRoutine): end the target's routine here.
		return;
	}

	// A track that has not run yet has the parameters it was created with
	// (SeqTrack::InitParam, once, when the sound starts). A track that has
	// run keeps every one of them through a re-open: the engine closes it,
	// moves its read position and opens it again, and that resets only the
	// parse state -- the wait, the note-finish wait and the call stack.
	// Seen on the console (battery v5, 2026-11-27): a track set to volume 40
	// and pan 0 kept both after another track re-opened it. The rest rests
	// on the engine: its open routine (0x14D8B0) stores to those three
	// fields and the open flag and to nothing else, so tie mode, note-wait,
	// the compare flag, the variables, and the values armed for the next
	// note (a sweep, a portamento start key) stand as well. Battery v6
	// showed four of them on the console: tie mode, note-wait, an armed
	// sweep and an armed start key all carried into the routine a track
	// was re-opened on. (A track this player stopped itself -- at a whole-song
	// loop-back, say, where the console's goes on -- is in the same
	// position: its parameters stand.)
	if (!t.ranAtAll)
	{
		t = Track{};
	}

	t.active = true;
	t.cursor = it;
	t.waitTicks = 0;
	t.finishWait = false;
	t.callStack.clear();
	t.offsetVersion.clear();   // a new routine: nothing of it has been reached yet
	t.condRetakes.clear();

	sink.trackOpened(open);
}

void SeqVm::stopTrack(int track, SeqVmStop why)
{
	sink.trackStopped(track, why, tick);
	tracks[track].active = false;
}

// Run one track until it blocks (sets waitTicks > 0) or ends.
void SeqVm::runTrack(int track)
{
	Track& t = tracks[track];

	// noteFinishWait (Session 8 Q2, ParseNextTick 0x191960): after a length-0
	// note under note-wait the track reads nothing more until every channel it
	// owns has stopped -- including earlier notes' release tails. A looped wave
	// never stops on its own, so such a track stays parked until the render cap.
	if (t.active && t.finishWait)
	{
		if (sink.trackSounding(track))
		{
			return;
		}

		t.finishWait = false;
	}

	while (t.active)
	{
		if (++t.execs > kTrackExecBudget)
		{
			stopTrack(track, SeqVmStop::ExecBudget);
			return;
		}

		if (t.cursor == commands.end())
		{
			stopTrack(track, SeqVmStop::RanOffEnd);   // ran off the end of the bank
			return;
		}

		const uint32_t here = t.cursor->first;
		const CseqCmd& cmd = t.cursor->second;

		t.ranAtAll = true;
		t.offsetVersion[here] = vmVersion;

		// The [If] gate: exactly Cseq::Export's cmpFlag dispatch. 0xFE
		// alloc-track is consumed regardless of the flag.
		bool allocTrack = !cmd.Extended && cmd.Cmd == 0xFE;

		if (cmd.Suffix3 == SuffixType::If && !t.cmpFlag && !allocTrack)
		{
			++t.cursor;
			continue;
		}

		if (cmd.Extended)
		{
			execExtended(track, here, cmd);
			++t.cursor;
			continue;
		}

		uint8_t c = cmd.Cmd;

		// Note.
		if (c < 0x80)
		{
			bool drop = false;
			int32_t len = (cmd.Args.size() > 1) ? resolveArg(track, cmd, 1, drop) : 0;

			if (drop)
			{
				sink.commandDropped(track, tick, here, cmd);
				++t.cursor;
				continue;
			}

			if (len < 0)
			{
				len = 0;
			}

			// Parse (0x2E3D34): length <= 0 becomes -1, a note the length
			// counter never releases (Session 8 Q2). A negative length, which
			// only a variable or random argument can produce, is played as 0
			// here; the engine also leaves it in the track's wait counter,
			// which stalls that track for good (the parse loop at 0x1919C4
			// runs only while wait == 0).
			SeqVmNote n{ tick, here, cmd, static_cast<int>(c), cmd.Args.empty() ? 0 : cmd.Args[0], len, t.noteWait };
			sink.note(track, n);

			++t.cursor;

			if (t.noteWait)
			{
				t.waitTicks = static_cast<uint32_t>(len);

				if (len > 0)
				{
					return;
				}

				// Length 0 under note-wait sets noteFinishWait (0x2E3D78) whether
				// or not a note sounded (a muted track skips only the NoteOn). The
				// parse loop stops for this tick (0x1919C4: it runs only while
				// wait == 0 and the flag is clear); from the next tick the track
				// waits for its channels (the check at the top of this function).
				t.finishWait = true;
				return;
			}

			continue;
		}

		// Rest.
		if (c == 0x80)
		{
			bool drop = false;
			int32_t wait = cmd.Args.empty() ? 0 : resolveArg(track, cmd, 0, drop);

			++t.cursor;

			if (drop)
			{
				sink.commandDropped(track, tick, here, cmd);
				continue;
			}

			if (wait < 0)
			{
				wait = 0;
			}

			t.waitTicks = static_cast<uint32_t>(wait);

			if (wait > 0)
			{
				return;
			}

			continue;
		}

		// OpenTrack.
		if (c == 0x88)
		{
			// The OpenTrack arm (0x2E37E4) returns without effect when the target
			// track was never allocated (its mask bit is clear, or N > 15) and when
			// a track opens itself (0x2E37FC cmp r5, r8).
			// TODO(SeqVmPolicy::maxOpens != 0): count the opens and ignore those
			// past the cap. With the default (no cap) every open takes effect.
			if (cmd.Args.size() >= 2 && cmd.Args[0] >= 0 && cmd.Args[0] < 16
				&& (allocMask & (1u << cmd.Args[0])) != 0 && cmd.Args[0] != track)
			{
				openTrack(track, here, cmd.Args[0], static_cast<uint32_t>(cmd.Args[1]));
			}

			++t.cursor;
			continue;
		}

		// Jump.
		if (c == 0x89)
		{
			uint32_t target = static_cast<uint32_t>(cmd.Args.empty() ? 0 : cmd.Args[0]);
			auto n = commands.find(target);

			if (n == commands.end())
			{
				++t.cursor;   // bad target: skip
				continue;
			}

			if (cmd.Suffix3 == SuffixType::If)
			{
				// Conditional jump; the gate above already proved cmpFlag true.
				if (!t.offsetVersion.count(target))
				{
					t.cursor = n;   // forward / first entry: take it
					continue;
				}

				// Backward: a counted/spin loop. Take it only while VM state has
				// moved since the target last ran and the budget holds (matches
				// Cseq::Export's vmVersion/condRetakes bound).
				bool stateChanged = (vmVersion != t.offsetVersion[target]);
				bool budgetOk = (t.condRetakes[here] < kCondRetakeBudget) && (t.execs < kTrackExecBudget);

				if (stateChanged && budgetOk)
				{
					++t.condRetakes[here];
					t.cursor = n;
					continue;
				}

				++t.cursor;   // loop done: fall through
				continue;
			}

			// Unconditional jump.
			if (t.offsetVersion.count(target))
			{
				// Backward to already-played code: the format's whole-song loop.
				// Render the body once and end the track (Cseq::Export marks the
				// loop and advances; the player has no MIDI loop marker, so it
				// simply stops -- the max-seconds cap catches anything else).
				// TODO(SeqVmPolicy::LoopBack::EscapeOnce): the converter's one-shot
				// re-roll escape would be tried here first.
				stopTrack(track, SeqVmStop::LoopBack);
				return;
			}

			t.cursor = n;   // forward goto into new code
			continue;
		}

		// Call.
		if (c == 0x8A)
		{
			uint32_t target = static_cast<uint32_t>(cmd.Args.empty() ? 0 : cmd.Args[0]);
			auto n = commands.find(target);

			if (n == commands.end())
			{
				++t.cursor;
				continue;
			}

			auto ret = t.cursor;
			++ret;

			if (ret != commands.end())
			{
				t.callStack.push_back(ret->first);
			}

			t.cursor = n;
			continue;
		}

		// Return.
		if (c == 0xFD)
		{
			if (!t.callStack.empty())
			{
				uint32_t retOff = t.callStack.back();
				t.callStack.pop_back();

				auto n = commands.find(retOff);

				if (n != commands.end())
				{
					t.cursor = n;
					continue;
				}
			}

			stopTrack(track, SeqVmStop::StrayReturn);   // stray Return: end track (as Cseq::Export does)
			return;
		}

		// Fin: the player loop closes the track (SeqTrack::Close, 0x201B68) and
		// gives the track object back, so from here on a 0x88 to this index
		// finds no track and does nothing, exactly like an index the mask never
		// allocated. Seen on the console (battery v4, 2026-11-27): every open of
		// a track after its first routine had reached Fin stayed silent, and in
		// the second loop pass no track that had ended in the first played again.
		if (c == 0xFF)
		{
			stopTrack(track, SeqVmStop::Fin);
			allocMask &= ~(1u << track);
			return;
		}

		// Note-wait toggle.
		if (c == 0xC7)
		{
			bool drop = false;
			int32_t v = cmd.Args.empty() ? 0 : resolveArg(track, cmd, 0, drop);

			if (!drop)
			{
				t.noteWait = (v != 0);
			}
			else
			{
				sink.commandDropped(track, tick, here, cmd);
			}

			++t.cursor;
			continue;
		}

		// AllocTrack mask -- consumed and ignored. An INFO-started sound takes its
		// mask from the INFO record (the allocMask given to the VM); the engine
		// reads a 0xFE only when a sound is started from a label, and Parse
		// ignores one met mid-stream (Session 4).
		if (c == 0xFE)
		{
			++t.cursor;
			continue;
		}

		// Everything else is a command that does NOT bear time: the sink acts on
		// it (or skips it). The cursor never desyncs.
		bool drop = false;
		int32_t value = cmd.Args.empty() ? 0 : resolveArg(track, cmd, 0, drop);
		SeqVmCommand sc{ tick, here, cmd, value, drop, rampTicks(track, cmd) };
		sink.command(track, sc);

		++t.cursor;
	}
}

void SeqVm::step()
{
	// The engine's player loop (0x193508): the tracks in index order, each
	// UpdateChannelLength FIRST (the sink's beforeTrackTick) and ParseNextTick
	// second. The length update reads nothing the track parses, so a waiting,
	// parked (finishWait) or muted track still gets it.
	for (int t = 0; t < 16; ++t)
	{
		if (!tracks[t].active)
		{
			continue;
		}

		sink.beforeTrackTick(t, tick);

		if (tracks[t].waitTicks > 0)
		{
			--tracks[t].waitTicks;
		}

		if (tracks[t].waitTicks == 0)
		{
			runTrack(t);
		}
	}

	++tick;
}
