#include "SeqVm.hpp"

#include <algorithm>

using namespace std;

namespace
{
	// Per-track execution backstop (mirrors Cseq::Export's kTrackExecBudget
	// intent): a Call cycle or an all-zero-length spin would otherwise never
	// yield. Counted per track across its re-opens, not per tick. When exceeded
	// the track ends. A repeat of a counted loop and a whole-song pass each start
	// it over, since a loop that runs its count is no spin (a 255 x 255 nest of a
	// 16-command body is 1.04M commands and is legitimate); what a spin could do
	// there is bounded by the ceiling below.
	constexpr uint32_t kTrackExecBudget = 1u << 20;

	// What a track may execute in all, whatever the loops refill: they refill the
	// budget above, and without a ceiling nested counts (255 to the power of the
	// depth) or a thousand whole-song passes of a body that takes no time could run
	// a billion commands inside one tick, which --max-seconds cannot cut. 16 times
	// the budget: no corpus track comes near it, and a track that does ends with
	// SeqVmStop::ExecBudget like one that spins. Not refilled by anything, so a
	// track opened again keeps what it has spent, as with the budget.
	constexpr uint64_t kTrackExecCeiling = uint64_t(1) << 24;
	constexpr uint32_t kCondRetakeBudget = 1024;

	// Counted loops open at once on one track: a bound for a 0xD4 that runs again
	// and again with its 0xFC never reached (a jump back over it), which would grow
	// the stack without limit. A 0xD4 past it is not pushed, so the 0xFC that
	// matches it closes the innermost loop that is open, an outer one's, a turn
	// early: only a sequence nested 33 deep or broken that way gets there. The
	// corpus nests two deep at most.
	constexpr size_t kLoopDepthMax = 32;

	// How far runsIntoLoopEnd reads before it gives up: commands, and jumps
	// followed. A variant of a loop's body is a handful of commands.
	constexpr size_t kExitScanSteps = 512;
	constexpr size_t kExitScanHops = 16;
}

SeqVm::SeqVm(const map<uint32_t, CseqCmd>& cmds, uint32_t mask, const SeqVmPolicy& rules, SeqVmSink& out)
	: commands(cmds), policy(rules), sink(out), allocMask(mask)
{
	trackReach = rules.countedRepeats || rules.wholeSongLoops > 0;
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

	SeqVmOpenReport report{ tick, -1, 0, commands.end(), first->first, SeqVmOpenOutcome::Initial, false, false };
	sink.opened(report);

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

bool SeqVm::varWritten(int track, int32_t idx) const
{
	if (idx < 32)
	{
		return globalWritten[idx];
	}

	return tracks[track].varWritten[idx - 32];
}

// A read where the converter surfaces a never-written slot: a Var argument and
// a comparison's target. (An arithmetic op that reads its own target does not
// come through here.) On hardware the game seeds such slots; 0 stands in.
int32_t SeqVm::readVarReported(int track, SeqVmCmdIt it, int32_t idx)
{
	if (!varWritten(track, idx))
	{
		sink.diag(track, tick, it, SeqVmDiag::VarUnwritten, idx);
	}

	return readVar(track, idx);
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
int32_t SeqVm::resolveArg(int track, SeqVmCmdIt it, int slot, bool& drop)
{
	const CseqCmd& cmd = it->second;
	int32_t raw = cmd.Args[slot];

	if (cmd.Suffix1 == SuffixType::Var)
	{
		if (raw < 0 || raw >= 48)
		{
			sink.diag(track, tick, it, SeqVmDiag::VarIndexDrop, raw);
			drop = true;
			return 0;
		}

		return readVarReported(track, it, raw);
	}

	if (cmd.Suffix1 == SuffixType::Rnd)
	{
		int32_t mid = (cmd.Arg1Rnd.first + cmd.Arg1Rnd.second) / 2;
		sink.diag(track, tick, it, SeqVmDiag::RndMidpoint, mid);
		return mid;
	}

	return raw;
}

// A `_t`-suffixed command appends a trailing s16 ramp DURATION (in ticks) after
// its own arguments (parse: Suffix2 Time/TimeRnd/TimeVar). Resolve it the way
// the primary arg resolves -- a TimeVar reads the live VM, a TimeRnd stands in
// the range midpoint (PRNG-free), a plain Time is the raw s16. Returns 0 (an
// instant set) for a non-`_t` command or a negative/dropped duration. Nothing
// is reported: the converter flattens every ramp and never reads the duration.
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
// the sink. Args[0] is the target variable (a plain byte, never a Var read);
// Args[1] is the operand, resolvable through a Var/Rnd prefix.
void SeqVm::execExtended(int track, SeqVmCmdIt it)
{
	const CseqCmd& cmd = it->second;
	uint8_t ext = cmd.Cmd;
	Track& t = tracks[track];

	if (ext >= 0x80 && ext <= 0x8B)
	{
		int32_t idx = cmd.Args[0];

		if (idx < 0 || idx >= 48)
		{
			sink.diag(track, tick, it, SeqVmDiag::VarOpIndexRange, idx);
			sink.commandDropped(track, tick, it->first, cmd);
			return;
		}

		bool drop = false;
		int32_t op = resolveArg(track, it, 1, drop);

		if (drop)
		{
			sink.commandDropped(track, tick, it->first, cmd);
			return;
		}

		int32_t cur = readVar(track, idx);

		switch (ext)
		{
			case 0x80: writeVar(track, idx, op); break;
			case 0x81: writeVar(track, idx, cur + op); break;
			case 0x82: writeVar(track, idx, cur - op); break;
			case 0x83: writeVar(track, idx, cur * op); break;
			case 0x84:
				// divvar: a divisor of 0 leaves the variable unchanged, as the engine does.
				if (op != 0)
				{
					writeVar(track, idx, cur / op);
				}
				else
				{
					sink.diag(track, tick, it, SeqVmDiag::DivZero, 0);
				}
				break;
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
			case 0x86:
				// randvar -> midpoint (the VM is PRNG-free).
				sink.diag(track, tick, it, SeqVmDiag::Randvar, op);
				writeVar(track, idx, op / 2);
				break;
			case 0x87: writeVar(track, idx, cur & op); break;
			case 0x88: writeVar(track, idx, cur | op); break;
			case 0x89: writeVar(track, idx, cur ^ op); break;
			case 0x8A: writeVar(track, idx, ~static_cast<uint16_t>(op)); break;
			case 0x8B:
				// modvar: a divisor of 0 leaves the variable unchanged.
				if (op != 0)
				{
					writeVar(track, idx, cur % op);
				}
				else
				{
					sink.diag(track, tick, it, SeqVmDiag::ModZero, 0);
				}
				break;
			default: break;
		}
	}
	else if (ext >= 0x90 && ext <= 0x95)
	{
		int32_t idx = cmd.Args[0];

		if (idx < 0 || idx >= 48)
		{
			sink.diag(track, tick, it, SeqVmDiag::VarOpIndexRange, idx);
			sink.commandDropped(track, tick, it->first, cmd);
			return;
		}

		// Whether a Var operand reads a never-written slot, taken before the
		// operand is resolved (resolving writes nothing, but this is the
		// converter's order).
		bool opVarUnwritten = (cmd.Suffix1 == SuffixType::Var)
			&& (cmd.Args.size() > 1) && (cmd.Args[1] >= 0) && (cmd.Args[1] < 48)
			&& !varWritten(track, cmd.Args[1]);

		bool drop = false;
		int32_t op = resolveArg(track, it, 1, drop);

		if (drop)
		{
			sink.commandDropped(track, tick, it->first, cmd);
			return;
		}

		t.lastCmpGameDriven = !varWritten(track, idx) || opVarUnwritten;

		int32_t lhs = readVarReported(track, it, idx);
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
		SeqVmCommand c{ tick, it->first, cmd, 0, false, rampTicks(track, cmd) };
		sink.command(track, c);
	}
}

// An OpenTrack (0x88), in the converter's order of checks: a track the
// allocation mask leaves out (the OpenTrack arm 0x2E37E4 finds no track
// object and returns), a track opening itself (0x2E37FC cmp r5, r8: nothing),
// the open cap, then the open counts and the offset, a finished track, and a
// first open or a re-open; an index of 16 or more is ignored.
//
// Re-opening a track closes it first (Session 8 Q1, 0x2E3804 SeqTrack::Close),
// which releases every channel it owns -- before the engine looks at the new
// offset (0x2E3814), so also when that offset is no command. A track that
// reached Fin was given back: there is nothing to close.
void SeqVm::openTrack(int opener, SeqVmCmdIt openCmd)
{
	const CseqCmd& cmd = openCmd->second;

	if (cmd.Args.size() < 2)
	{
		return;
	}

	const int idx = cmd.Args[0];
	const uint32_t offset = static_cast<uint32_t>(cmd.Args[1]);

	SeqVmOpenReport report{ tick, opener, idx, openCmd, offset, SeqVmOpenOutcome::IndexRange, false, false };

	if (idx < 0 || idx >= 16)
	{
		sink.opened(report);
		return;
	}

	Track& t = tracks[idx];
	report.targetWasActive = t.active;
	report.targetFinished = trackFinished(idx);

	if ((allocMask & (1u << idx)) == 0)
	{
		report.outcome = SeqVmOpenOutcome::Unallocated;
		sink.opened(report);
		return;
	}

	if (idx == opener)
	{
		return;
	}

	if (policy.maxOpens != 0 && recordedOpens >= policy.maxOpens)
	{
		report.outcome = SeqVmOpenOutcome::CapRefused;
		sink.opened(report);
		return;
	}

	++recordedOpens;

	SeqVmOpen open{ tick, idx, offset, opener, openCmd->first, !t.ranAtAll };

	if (!report.targetFinished)
	{
		sink.openClosesTrack(open);
	}

	auto it = commands.find(offset);

	if (it == commands.end())
	{
		// KeepRoutine: the target keeps its active flag, read position and
		// wait, so a running track runs on in its old routine. StopRoutine:
		// the converter ends the target's routine at the open, leaving the
		// track allocated and open to a later 0x88.
		if (policy.badOpenOffset == SeqVmPolicy::BadOpenOffset::StopRoutine)
		{
			t.active = false;
		}

		report.outcome = SeqVmOpenOutcome::BadOffset;
		sink.opened(report);
		return;
	}

	if (report.targetFinished)
	{
		report.outcome = SeqVmOpenOutcome::Gone;
		sink.opened(report);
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
	report.outcome = t.ranAtAll ? SeqVmOpenOutcome::ReOpen : SeqVmOpenOutcome::FirstOpen;

	if (!t.ranAtAll)
	{
		t = Track{};
	}

	t.active = true;
	t.cursor = it;
	t.waitTicks = 0;
	t.finishWait = false;
	t.callStack.clear();
	t.loopStack.clear();
	t.wholeSongTaken = 0;
	t.offsetVersion.clear();   // a new routine: nothing of it has been reached yet
	t.reachLog.clear();
	t.condRetakes.clear();
	t.gatedExits.clear();
	t.gatedExitUsed.clear();

	sink.trackOpened(open);
	sink.opened(report);
}

void SeqVm::stopTrack(int track, SeqVmStop why, SeqVmCmdIt at)
{
	sink.trackStopped(track, why, tick);
	sink.stopped(track, tick, why, at);
	tracks[track].active = false;
}

// Code is about to run again (a loop body repeating, or the whole song starting
// over): the track has not run it yet this time. `mark` is a place in the track's
// reach log; every command reached since is forgotten, wherever in the data it
// lies, so a jump in the new play is judged as it was in the first (a jump to code
// an earlier play reached is not a jump back), and the retake counts of the
// conditional jumps are started over. The body may have jumped outside its own
// span, which is why this follows the order the commands were reached in and not
// an address range. An offset reached again after the mark loses its earlier
// stamp too: the rewind forgets it altogether. Each logged command is undone once.
void SeqVm::rewind(Track& t, size_t mark)
{
	while (t.reachLog.size() > mark)
	{
		const uint32_t offset = t.reachLog.back();
		t.reachLog.pop_back();

		t.offsetVersion.erase(offset);
		t.condRetakes.erase(offset);
		t.gatedExits.erase(offset);
		t.gatedExitUsed.erase(offset);
	}
}

// A whole-song loop point, passed with the reach-log place its pass began at (the
// target of the jump back was last reached there; a loop that never ends began
// where its 0xD4 had run). Takes it and returns true while the track's budget
// lasts (SeqVmPolicy::wholeSongLoops); false means the track ends there. A taken
// point starts a new pass: what the pass reached is rewound, the loops opened in
// it are dropped (running it again opens them anew), and the track's execution
// budget starts over, so a long song's later passes are not cut short by the
// earlier ones.
bool SeqVm::takeWholeSongLoop(Track& t, size_t mark)
{
	if (t.wholeSongTaken >= policy.wholeSongLoops)
	{
		return false;
	}

	++t.wholeSongTaken;
	++loopJumps;

	rewind(t, mark);

	while (!t.loopStack.empty() && t.loopStack.back().mark > mark)
	{
		t.loopStack.pop_back();
	}

	t.execs = 0;

	return true;
}

// LoopBack::EscapeOnce at a whole-song loop point spanning [from, here]: the
// first gated exit in that range (by offset) whose comparison read only
// sequence-written state, that was not taken yet in this routine, and whose own
// target is a command. Takes it (moves the cursor there) and returns true, or
// returns false when there is none. Whether an exit was taken is its own fact:
// an exit may lead back to this very loop point, which then runs again (and,
// the exit being used, ends the track that time).
//
// With `mustLeave` only a jump that leaves the loop counts, and two kinds do
// not. One lands inside [from, here]: a counted loop's span is its own, its
// 0xD4 to its 0xFC, so that is a branch of the body. The other lands past the
// 0xFC on code that runs into a 0xFC of its own with no loop opened on the way
// (runsIntoLoopEnd): a second variant of the body, closing the same loop, in a
// sound that plays one variant or another each pass. Taking either as an exit
// wrote more than one pass (one variant twice, or two variants, under a loop
// span of both). A jump back has no such span of its own to judge by and keeps
// the rule it had.
bool SeqVm::takeEscapeOnce(int track, Track& t, uint32_t from, uint32_t here, SeqVmCmdIt it, bool mustLeave)
{
	for (auto g = t.gatedExits.lower_bound(from); g != t.gatedExits.end() && g->first <= here; ++g)
	{
		if (g->second.second || t.gatedExitUsed.count(g->first) || !commands.count(g->second.first))
		{
			continue;
		}

		// The reading is the costly test, so it is kept for a jump that would
		// otherwise be taken.
		if (mustLeave && ((g->second.first >= from && g->second.first <= here) || runsIntoLoopEnd(g->second.first)))
		{
			continue;
		}

		t.gatedExitUsed.insert(g->first);
		sink.diag(track, tick, it, SeqVmDiag::RerollExitTaken, static_cast<int32_t>(g->second.first));
		t.cursor = commands.find(g->second.first);
		return true;
	}

	return false;
}

// Reads the code at `from` in a straight line and says whether it runs into a
// loop end (0xFC) that closes a loop opened before it. Loops opened on the way
// are followed to their own ends, and one that counts 0 stops the reading
// there (it never ends, so nothing past it runs). A Fin or a Return ends it,
// an unconditional jump is followed (one to no command is read past, as the VM
// skips it), and anything gated by [If] is read past. So is a call: its
// subroutine is not read, so one that ends the track is not seen.
// It is a reading of the bytes, not a run: variables are not consulted, a
// variable count is taken for a loop that ends, and the reading gives up
// (false) after kExitScanSteps commands or kExitScanHops jumps.
bool SeqVm::runsIntoLoopEnd(uint32_t from) const
{
	std::vector<bool> forever;   // the loops opened on the way: does each count 0
	size_t steps = 0;
	size_t hops = 0;
	auto s = commands.find(from);

	while (s != commands.end() && ++steps <= kExitScanSteps)
	{
		const CseqCmd& c = s->second;

		if (!c.Extended && c.Suffix3 != SuffixType::If)
		{
			if (c.Cmd == 0xD4)
			{
				forever.push_back(c.Suffix1 == SuffixType::None && !c.Args.empty() && c.Args[0] == 0);
			}
			else if (c.Cmd == 0xFC)
			{
				if (forever.empty())
				{
					return true;
				}

				if (forever.back())
				{
					return false;
				}

				forever.pop_back();
			}
			else if (c.Cmd == 0xFF || c.Cmd == 0xFD)
			{
				return false;
			}
			else if (c.Cmd == 0x89 && !c.Args.empty())
			{
				if (++hops > kExitScanHops)
				{
					return false;
				}

				const auto to = commands.find(static_cast<uint32_t>(c.Args[0]));

				if (to != commands.end())
				{
					s = to;
					continue;
				}
			}
		}

		++s;
	}

	return false;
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
		++t.execsTotal;

		if (++t.execs > kTrackExecBudget || t.execsTotal > kTrackExecCeiling)
		{
			stopTrack(track, SeqVmStop::ExecBudget, t.cursor);
			return;
		}

		if (t.cursor == commands.end())
		{
			stopTrack(track, SeqVmStop::RanOffEnd, t.cursor);   // ran off the end of the bank
			return;
		}

		const SeqVmCmdIt it = t.cursor;
		const uint32_t here = it->first;
		const CseqCmd& cmd = it->second;

		t.ranAtAll = true;

		Track::Reach& reach = t.offsetVersion[here];
		reach.version = vmVersion;

		if (trackReach)
		{
			reach.logIndex = t.reachLog.size();
			t.reachLog.push_back(here);
		}

		sink.reached(track, tick, it);

		// The [If] gate: exactly Cseq::Export's cmpFlag dispatch. 0xFE
		// alloc-track is consumed regardless of the flag.
		bool allocTrack = !cmd.Extended && cmd.Cmd == 0xFE;

		if (cmd.Suffix3 == SuffixType::If && !t.cmpFlag && !allocTrack)
		{
			// A skipped plain jump is remembered as a possible loop exit for
			// LoopBack::EscapeOnce. Gated calls are not: no corpus loop exits
			// through a call, and taking one would need a return the loop never
			// pushed.
			if (policy.loopBack == SeqVmPolicy::LoopBack::EscapeOnce
				&& !cmd.Extended && cmd.Cmd == 0x89 && !cmd.Args.empty())
			{
				t.gatedExits[here] = { static_cast<uint32_t>(cmd.Args[0]), t.lastCmpGameDriven };
			}

			++t.cursor;
			continue;
		}

		if (cmd.Extended)
		{
			SeqVmExec exec{ tick, track, it, 0, false, t.noteWait };
			sink.executed(exec);

			execExtended(track, it);
			++t.cursor;
			continue;
		}

		uint8_t c = cmd.Cmd;

		// The primary argument, resolved once by the converter's table: a note's
		// length is Args[1] (its velocity is never resolved); 0x80 rest, 0x81
		// program and the 0xB0-0xE4 parameters use Args[0]; structural commands,
		// the no-argument ones and 0xE5 and above have none.
		int slot = -1;

		if (c < 0x80)                        { slot = 1; }
		else if (c == 0x80 || c == 0x81)     { slot = 0; }
		else if (c >= 0xB0 && c <= 0xE4)     { slot = 0; }

		const bool hasPrimary = (slot >= 0) && (slot < static_cast<int>(cmd.Args.size()));
		bool drop = false;
		int32_t primary = hasPrimary ? resolveArg(track, it, slot, drop) : 0;

		// A Var index that names no slot drops the command: no effect and no time.
		if (drop)
		{
			if (c < 0x80 || c == 0x80 || c == 0xC7)
			{
				sink.commandDropped(track, tick, here, cmd);
			}
			else
			{
				SeqVmCommand sc{ tick, here, cmd, 0, true, rampTicks(track, cmd) };
				sink.command(track, sc);
			}

			++t.cursor;
			continue;
		}

		SeqVmExec exec{ tick, track, it, primary, hasPrimary, t.noteWait };
		sink.executed(exec);

		// Note.
		if (c < 0x80)
		{
			int32_t len = primary;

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
			++t.activity;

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
				// The converter spends no tick on it and reads on.
				if (policy.zeroLengthNoteParks)
				{
					t.finishWait = true;
					return;
				}
			}

			continue;
		}

		// Rest.
		if (c == 0x80)
		{
			int32_t wait = primary;

			++t.cursor;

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
			openTrack(track, it);
			++t.activity;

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
				sink.diag(track, tick, it, SeqVmDiag::JumpTargetMissing, static_cast<int32_t>(target));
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
				// moved since the target last ran and the budget holds. The
				// version counter is the sequence's, so another track's write to
				// a shared variable or its compare flip counts as movement too;
				// the stamps and the retake counts are this track's and start
				// over at every open.
				bool stateChanged = (vmVersion != t.offsetVersion[target].version);
				bool budgetOk = (t.condRetakes[here] < kCondRetakeBudget) && (t.execs < kTrackExecBudget);

				if (stateChanged && budgetOk)
				{
					++t.condRetakes[here];
					t.cursor = n;
					continue;
				}

				sink.diag(track, tick, it,
					stateChanged ? SeqVmDiag::CondRetakeBudget : SeqVmDiag::CondRetakeUnchanged, 0);

				++t.cursor;   // loop done: fall through
				continue;
			}

			// Unconditional jump.
			if (t.offsetVersion.count(target))
			{
				// LoopBack::EscapeOnce: the first gated exit between the loop's
				// target and this jump (by offset) whose comparison read only
				// sequence-written state, that was not taken yet in this routine,
				// and whose own target is a command.
				if (policy.loopBack == SeqVmPolicy::LoopBack::EscapeOnce
					&& takeEscapeOnce(track, t, target, here, it, false))
				{
					continue;
				}

				// Backward to already-played code: the format's whole-song loop.
				// The track takes it while its budget lasts (SeqVmPolicy::
				// wholeSongLoops, none by default: the body renders once) and then
				// ends here (Cseq::Export marks the loop and advances; the player
				// has no MIDI loop marker, so it simply stops -- the max-seconds
				// cap catches anything else).
				if (takeWholeSongLoop(t, t.offsetVersion[target].logIndex))
				{
					t.cursor = n;
					continue;
				}

				stopTrack(track, SeqVmStop::LoopBack, it);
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
				sink.diag(track, tick, it, SeqVmDiag::CallTargetMissing, static_cast<int32_t>(target));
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
			// The loops of the subroutine being left end with it.
			while (!t.loopStack.empty() && t.loopStack.back().depth >= t.callStack.size())
			{
				t.loopStack.pop_back();
			}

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

			stopTrack(track, SeqVmStop::StrayReturn, it);   // stray Return: end track (as Cseq::Export does)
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
			stopTrack(track, SeqVmStop::Fin, it);
			finishedMask |= (1u << track);
			return;
		}

		// Counted repeats. 0xD4 opens a loop of the resolved count (the engine
		// holds a byte: a negative value, which only a variable can give, is 0 as
		// in the converter's clamp, and one past a byte is 255); 0xFC closes the
		// innermost loop of this call level, which plays `count` times in all, and
		// a count of 0 never ends (a whole-song loop point). The stack is kept
		// under both policies: a walk that does not run the repeats still needs
		// the nesting, because the 0xFC of a loop that counted 0 is a whole-song
		// loop point for it too (see the converter's 0xFC below).
		if (c == 0xD4)
		{
			auto after = it;
			++after;

			if (after != commands.end() && t.loopStack.size() < kLoopDepthMax)
			{
				const uint32_t count = static_cast<uint32_t>(std::clamp<int32_t>(primary, 0, 255));
				t.loopStack.push_back({ t.reachLog.size(), after->first, count, t.callStack.size(), here, t.activity });
			}

			if (policy.countedRepeats)
			{
				++t.cursor;
				continue;
			}

			// The converter writes the loop start itself (CC116) and walks on;
			// the frame above only serves the 0xFC below.
		}

		if (policy.countedRepeats && c == 0xFC)
		{
			if (t.loopStack.empty() || t.loopStack.back().depth != t.callStack.size())
			{
				++t.cursor;   // no loop of this call level is open: nothing to repeat
				continue;
			}

			Track::LoopFrame& frame = t.loopStack.back();
			const auto body = commands.find(frame.start);

			if (frame.left == 0)
			{
				// Forever: a whole-song loop point, taken under the track's budget.
				if (takeWholeSongLoop(t, frame.mark))
				{
					t.cursor = body;
					continue;
				}

				stopTrack(track, SeqVmStop::LoopBack, it);
				return;
			}

			if (frame.left > 1)
			{
				--frame.left;
				++repeatJumps;
				rewind(t, frame.mark);
				t.execs = 0;   // a loop that runs its count is no spin; the ceiling bounds the nest
				t.cursor = body;
				continue;
			}

			t.loopStack.pop_back();   // the last play is done
			++t.cursor;
			continue;
		}

		// The converter's counted loops (countedRepeats false): it does not
		// unroll one -- the sink hears both commands and the .mid's loop markers
		// are the reader's to take -- but the loop is still closed on the stack,
		// so a later 0xFC matches the loop around it as the counting path's
		// stack would. A loop whose matching 0xD4 counted 0 never ends, so
		// nothing after that 0xFC on the track runs on hardware unless a jump
		// inside the loop goes there (most often what follows is the next
		// entry's code in a shared bank): the track ends at the 0xFC exactly as
		// at a jump back, after the same offer of a conditional exit, and the
		// loop point is marked the same way.
		if (!policy.countedRepeats && c == 0xFC
			&& !t.loopStack.empty() && t.loopStack.back().depth == t.callStack.size())
		{
			const uint32_t start = t.loopStack.back().start;
			const uint32_t open = t.loopStack.back().open;
			const size_t mark = t.loopStack.back().mark;
			const bool idle = (t.activity == t.loopStack.back().activity);

			if (t.loopStack.back().left == 0)
			{
				// The 0xFC is reported every time it runs, like any command that
				// bears no time, whichever way the track goes from here.
				SeqVmCommand sc{ tick, here, cmd, primary, false, rampTicks(track, cmd) };
				sink.command(track, sc);

				// A gated exit is offered first, as at a jump back
				// (LoopBack::EscapeOnce): the loop is the same whole-song loop
				// point, only spelled with a 0xFC. Only a jump that leaves the
				// loop is an exit here (see takeEscapeOnce). The frame stays
				// open when one is taken, as any jump out of a loop leaves it
				// (a jump pops nothing; not checked on the console): a later
				// 0xFC with no loop of its own then closes this one, and the
				// track ends there. Popping it instead would let the walk run
				// past that 0xFC into whatever follows, which is what this
				// branch exists to stop.
				if (policy.loopBack == SeqVmPolicy::LoopBack::EscapeOnce
					&& takeEscapeOnce(track, t, open, here, it, true))
				{
					continue;
				}

				const auto body = commands.find(start);

				// A whole-song loop point, taken under the track's budget
				// (SeqVmPolicy::wholeSongLoops): the converter's policy grants
				// none, so the body has played once and the track ends here.
				if (takeWholeSongLoop(t, mark))
				{
					t.cursor = body;
					continue;
				}

				// The span is marked before the stop: a 0xFC names no target of
				// its own, so the 0xD4's offset travels with the report.
				sink.countedLoopEnd(track, tick, it, open, idle);

				stopTrack(track, SeqVmStop::LoopBack, it);
				return;
			}

			t.loopStack.pop_back();   // the loop's one play in the walk is done
		}

		// Note-wait toggle.
		if (c == 0xC7)
		{
			t.noteWait = (primary != 0);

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
		SeqVmCommand sc{ tick, here, cmd, primary, false, rampTicks(track, cmd) };
		sink.command(track, sc);

		// The two loop commands come this way under the converter's policy; they
		// are the loop, not something its body does.
		if (c != 0xD4 && c != 0xFC)
		{
			++t.activity;
		}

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

void SeqVm::run()
{
	while (anyActive())
	{
		// A track with a wait of w executes in the w-th step from now (w == 0,
		// or parked: in the next one). The steps before the earliest of those
		// only count waits down, so they are skipped in one go.
		uint32_t idle = UINT32_MAX;

		for (const Track& t : tracks)
		{
			if (!t.active)
			{
				continue;
			}

			uint32_t steps = (t.waitTicks == 0 || t.finishWait) ? 0 : (t.waitTicks - 1);

			if (steps < idle)
			{
				idle = steps;
			}
		}

		if (idle > 0)
		{
			for (Track& t : tracks)
			{
				if (t.active)
				{
					t.waitTicks -= idle;
				}
			}

			tick += idle;
		}

		step();
	}
}
