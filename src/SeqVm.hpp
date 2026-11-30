#pragma once

#include "Cseq.hpp"

#include <cstddef>
#include <cstdint>
#include <map>
#include <set>
#include <utility>
#include <vector>

// The sequencing VM: what a parsed sequence (Cseq::Commands) executes, on which
// track, at which tick. It steps all sixteen tracks one tick at a time in index
// order, the way the engine's player loop does, and owns every rule that decides
// the order of execution: track opens and ends, waits, jumps, calls, counted
// loops (for a consumer that asks for them), the [If] gate, the variables and
// comparisons, and the budgets, a whole-song loop's included. What a command
// DOES to the sound (notes, parameters, releases, tempo) is the consumer's: the
// VM hands those to a SeqVmSink. The VM knows nothing of samples or seconds; a
// consumer with a clock calls step() once per tick, one without calls run().
//
// Determinism. The VM holds no global or static state. Under a policy that never
// parks (zeroLengthNoteParks false) it never calls SeqVmSink::trackSounding, and
// no other sink return value feeds its control flow (every other callback returns
// void). Two runs over the same command map, allocation mask and policy therefore
// make the same sequence of sink calls with the same arguments. A consumer may
// rely on this to run the VM twice and match the runs up.

// A command's identity: its entry in the command map. The key is the command's
// offset, next(it) == commands.end() tells the last command, and
// it->second.Label is its label.
using SeqVmCmdIt = std::map<uint32_t, CseqCmd>::const_iterator;

// Why a track stopped running.
enum class SeqVmStop
{
	Fin,           // 0xFF: the track is given back and cannot be opened again
	LoopBack,      // a whole-song loop point the track may not take again: an unconditional jump back to code
	               // the track already ran, or the end of a counted loop whose count is 0 (it never ends)
	StrayReturn,   // 0xFD with an empty call stack
	ExecBudget,    // the track executed more commands than the budget allows
	RanOffEnd,     // the track ran past the last command of the data
};

// What an OpenTrack (0x88) came to, or the sequence's start.
enum class SeqVmOpenOutcome
{
	Initial,       // track 0 at the start offset (opener -1)
	FirstOpen,     // a track that had never executed a command starts a routine
	ReOpen,        // a track that has executed starts a new routine, keeping its parameters
	BadOffset,     // the offset holds no command: no routine starts (see SeqVmPolicy::BadOpenOffset)
	Gone,          // the track reached Fin earlier: there is no track to open
	Unallocated,   // the sound's allocation mask has no such track
	CapRefused,    // SeqVmPolicy::maxOpens opens were already recorded: ignored
	IndexRange,    // the index is outside 0..15: ignored
};

// The events the converter reports as notices while it walks a sequence, at the
// same point in each rule.
enum class SeqVmDiag
{
	VarIndexDrop,         // a Var argument names no slot (detail: the index); the command is dropped
	VarUnwritten,         // a variable is read before anything wrote it (detail: the index); 0 stands in
	RndMidpoint,          // a Rnd argument is taken at its range midpoint (detail: the value)
	VarOpIndexRange,      // a variable op's or comparison's target is no slot (detail: the index); dropped
	DivZero,              // divvar by 0: the variable is left unchanged
	ModZero,              // modvar by 0: the variable is left unchanged
	Randvar,              // randvar writes the operand midpoint (detail: the operand)
	JumpTargetMissing,    // a jump's target is no command (detail: the target); the jump is ignored
	CondRetakeUnchanged,  // a conditional backward jump with no variable or flag change since the target ran: not taken
	CondRetakeBudget,     // a conditional backward jump over its retake or execution budget: not taken
	CallTargetMissing,    // a call's target is no command (detail: the target); the call is ignored
	RerollExitTaken,      // the one-shot loop escape was taken (detail: the exit's target)
};

// An OpenTrack (0x88), or the sequence's start (opener -1).
struct SeqVmOpen
{
	uint64_t tick;      // ticks since the sequence started
	int track;          // the track being opened
	uint32_t offset;    // where it is opened (a command-map key when the open takes)
	int opener;         // the track that executed the 0x88; -1 for the start
	uint32_t at;        // the 0x88's own offset; the start offset for the start
	bool firstOpen;     // the track has never executed a command: its state is fresh
};

// Every open with what it came to (SeqVmSink::opened).
struct SeqVmOpenReport
{
	uint64_t tick;
	int opener;                 // -1 for Initial
	int target;                 // Args[0] as written (may be outside 0..15 for IndexRange)
	SeqVmCmdIt openCmd;         // the 0x88; commands.end() for Initial
	uint32_t offset;            // the offset the open names (the track's start offset for Initial)
	SeqVmOpenOutcome outcome;
	bool targetWasActive;       // the target was running when the open came
	bool targetFinished;        // the target had reached Fin before the open
};

// A note command (key < 0x80) that executed. velocity is the raw argument (never
// resolved); length is the resolved length in ticks, never negative.
struct SeqVmNote
{
	uint64_t tick;
	uint32_t offset;
	const CseqCmd& cmd;
	int key;
	int velocity;
	int32_t length;
	bool waits;         // note-wait is on: the track waits for this note
};

// An executed command the VM does not consume itself (SeqVmSink::command).
// value is the command's primary argument resolved through Suffix1 (a Var reads
// the live variable, a Rnd stands in the range midpoint): Args[0] for 0x81 and
// 0xB0-0xE4, 0 for a command without one. dropped is set when that Var names no
// slot (an index outside 0..47); value is then meaningless. rampTicks is the
// trailing `_t` duration resolved through Suffix2, 0 for an instant command or a
// negative or dropped duration.
struct SeqVmCommand
{
	uint64_t tick;
	uint32_t offset;
	const CseqCmd& cmd;
	int32_t value;
	bool dropped;
	uint32_t rampTicks;
};

// Every command that passed the [If] gate and its primary-argument resolution
// (SeqVmSink::executed), the ones the VM consumes included. The primary
// argument is, by the converter's table: Args[1] for a note, Args[0] for 0x80,
// 0x81 and 0xB0-0xE4 (when the command has that slot); no other command has one
// (the extended ops resolve their operand in their own rule). primary is the
// resolved value before any clamp.
struct SeqVmExec
{
	uint64_t tick;
	int track;
	SeqVmCmdIt cmd;
	int32_t primary;
	bool hasPrimary;
	bool noteWait;      // the track's note-wait flag as the command starts (before a 0xC7 applies)
};

// What the VM reports to its consumer. Every call happens at the point in the
// order of operations where the console does the same thing, so a consumer that
// acts on each call when it arrives stays in step with the VM. Every callback
// has a default that does nothing (trackSounding answers no), so a consumer
// overrides only what it uses.
//
// A callback must not call back into the VM's step(), run() or start(): the VM
// holds references to the track and the command across the call. The read-only
// queries are safe, with one thing to know: trackStopped() and stopped() arrive
// BEFORE the track is marked inactive, so trackActive() still says true inside
// them.
//
// Where two reports cover one event, they arrive in this order, and a consumer
// that needs the whole picture should use the second of each pair:
//   - an open: openClosesTrack (the release point), then trackOpened (when a
//     routine starts), then opened (every open, with its outcome);
//   - a command: reached (before the gate), then executed (every executed
//     command), then note or command (the player's split of what the VM leaves
//     to its consumer);
//   - a stop: trackStopped, then stopped (which also names the command).
// The diag reports of a command's primary argument come before its executed();
// those of its own rule (a variable op, a comparison, a jump, a call) after it.
class SeqVmSink
{
public:
	virtual ~SeqVmSink() = default;

	// Once per tick for every running track, before its wait is counted down and
	// before its commands run -- also for a track that is waiting or parked.
	// run() skips the ticks on which no track would execute a command, and does
	// not call this for them.
	virtual void beforeTrackTick(int /*track*/, uint64_t /*tick*/) {}

	// An OpenTrack is closing `open.track` before it opens it again. Called for
	// every executed 0x88 that names an allocated track other than the opener
	// that has not reached Fin, and that the open cap lets through, before the
	// VM looks at the offset: also when the offset holds no command (then no
	// trackOpened follows) and when the track is not running.
	virtual void openClosesTrack(const SeqVmOpen& /*open*/) {}

	// `open.track` now runs from `open.offset`. On a first open the VM's own
	// state for the track is fresh; on a re-open only its wait, note-finish wait,
	// call stack and loop bookkeeping were reset.
	virtual void trackOpened(const SeqVmOpen& /*open*/) {}

	// Every open and its outcome, including the ones that do nothing, and the
	// start (Initial, before tick 0). Fired while the opener is being processed,
	// after openClosesTrack and trackOpened, before the target's new routine can
	// run. A self-open does nothing and is not reported, and neither is a 0x88
	// with fewer than two arguments (the parser always supplies two). Under
	// BadOpenOffset::StopRoutine, a BadOffset open has already stopped an active
	// target (without trackStopped or stopped; targetWasActive says so).
	virtual void opened(const SeqVmOpenReport& /*report*/) {}

	// `track` stopped running.
	virtual void trackStopped(int /*track*/, SeqVmStop /*why*/, uint64_t /*tick*/) {}

	// `track` stopped running at `cmd`: the Fin, the stray Return, the jump (or
	// the 0xFC) of a whole-song loop, the command that tripped the execution
	// budget (or commands.end() if the track was past its last command),
	// commands.end() for running off the end.
	virtual void stopped(int /*track*/, uint64_t /*tick*/, SeqVmStop /*why*/, SeqVmCmdIt /*cmd*/) {}

	// Every command a track reaches, at the point the VM stamps it as reached:
	// before the [If] gate, so a command the gate skips is reported, and the ones
	// the VM consumes are too.
	virtual void reached(int /*track*/, uint64_t /*tick*/, SeqVmCmdIt /*cmd*/) {}

	// Every command that passed the gate and its primary-argument resolution,
	// before the VM applies its own rule. A command whose PRIMARY argument is a
	// Var that names no slot is not executed (it gets diag VarIndexDrop instead).
	// A variable op or comparison has no primary argument: it is executed, and
	// a bad index in it is reported afterwards (diag, then commandDropped).
	virtual void executed(const SeqVmExec& /*exec*/) {}

	// A note executed (also on a muted track and at velocity 0 or above 127: the
	// VM does not judge whether it sounds).
	virtual void note(int /*track*/, const SeqVmNote& /*n*/) {}

	// Any other executed command the VM does not consume, and such a command
	// whose primary argument was dropped (dropped set). Under
	// SeqVmPolicy::countedRepeats the VM consumes 0xD4 and 0xFC; otherwise they
	// come here like any command that bears no time.
	virtual void command(int /*track*/, const SeqVmCommand& /*c*/) {}

	// The track is about to end at the end of a counted loop whose resolved
	// count is 0 (it never ends), under a policy that does not run the repeats
	// (SeqVmPolicy::countedRepeats false): the same whole-song loop point an
	// unconditional jump back is, and ended the same way (SeqVmStop::LoopBack
	// follows). The 0xFC itself was reported as a command just before; `start`
	// is the offset of the loop's 0xD4, which a consumer that marks a loop span
	// needs and a 0xFC cannot name. It is the 0xD4 and not the body's first
	// command because a jump inside the body can run that command again, and a
	// span anchored on its last run would start late.
	// `idle` says the loop's body did nothing: since its 0xD4 the track ran no
	// note, no OpenTrack and no plain command other than the two loop commands
	// (rests, flow, dropped commands and extended commands do not count; see
	// Track::activity). That is how a track waits out the rest of a song, and
	// there is nothing in such a span to repeat.
	// Arrives before the track's trackStopped/stopped.
	virtual void countedLoopEnd(int /*track*/, uint64_t /*tick*/, SeqVmCmdIt /*at*/, uint32_t /*start*/, bool /*idle*/) {}

	// Asked once per tick while a track is parked after a length-0 note under
	// note-wait: does the track still own a sounding channel? The track reads
	// on (in the same tick) once the answer is no. Never asked under a policy
	// with zeroLengthNoteParks false.
	virtual bool trackSounding(int /*track*/) { return false; }

	// A command the VM consumes did nothing because a variable index names no
	// slot: a note or rest whose Var length is out of range, a 0xC7 whose Var is,
	// or a variable op or comparison with a bad target or operand. It always
	// follows a diag for the same command (VarIndexDrop or VarOpIndexRange): the
	// two are one event, and a consumer that reports it should act on one of them.
	virtual void commandDropped(int /*track*/, uint64_t /*tick*/, uint32_t /*offset*/, const CseqCmd& /*cmd*/) {}

	// An event the converter reports as a notice (see SeqVmDiag). One notice of
	// the converter's has no diag: a `_t` ramp it flattens, which a consumer reads
	// off the command's own second suffix.
	virtual void diag(int /*track*/, uint64_t /*tick*/, SeqVmCmdIt /*cmd*/, SeqVmDiag /*kind*/, int32_t /*detail*/) {}
};

// The rules on which the converter's walk and the player differ. Each consumer
// sets them to what it does; player() and exporter() give the two sets.
struct SeqVmPolicy
{
	// An unconditional jump back to code the track has already run.
	enum class LoopBack
	{
		EndTrack,     // the track ends there (the player)
		EscapeOnce,   // the converter: first look for an [If]-skipped plain jump inside the
		              // loop (from the jump's target up to the jump itself) whose comparison
		              // read only variables the sequence wrote, whose own target is a command
		              // and that was not taken before in this routine; take it once. The
		              // PRNG-free midpoint never clears a re-roll loop's comparison, while
		              // the console always leaves through that exit in the end. Without
		              // such an exit the track ends. The end of a loop that never ends
		              // (a 0xFC whose 0xD4 counted 0, under countedRepeats false) offers
		              // the same once, but only a jump that leaves the loop: one that
		              // lands inside it, or on another variant of its body, is refused
		              // (SeqVm::takeEscapeOnce).
	};

	// An OpenTrack whose offset holds no command.
	enum class BadOpenOffset
	{
		KeepRoutine,  // the target is closed (openClosesTrack) and keeps running what it ran (the player)
		StopRoutine,  // the converter: the target stops at the open; it stays allocated and can be opened again
	};

	LoopBack loopBack = LoopBack::EndTrack;
	BadOpenOffset badOpenOffset = BadOpenOffset::KeepRoutine;

	// Counted repeats, 0xD4 loop start and 0xFC loop end. With true (the player)
	// the VM runs them: the body between the two plays `count` times in all (the
	// engine's total-plays count), the count being 0xD4's argument, plain or read
	// from a variable, and 0 meaning forever. A loop that never ends is a
	// whole-song loop point, taken under wholeSongLoops below like the jump back;
	// the VM consumes both commands (the sink hears neither). A 0xFC with no loop
	// open at its own call level does nothing. Every command of every repeat counts
	// against the track's execution limits: each repeat starts the per-track budget
	// over, and a ceiling the loops cannot refill (SeqVm.cpp) ends a track that
	// nests counts too deep to run out, with SeqVmStop::ExecBudget. With false (the
	// converter) the flow ignores the repeats and the sink gets both commands, which
	// the converter writes as the EMIDI loop markers; it does not unroll a loop, so a
	// consumer that compares against the converter's notes turns this off. The loop
	// nesting is still tracked (the stack is shared with the counting path), because
	// a loop whose count is 0 never ends: its 0xFC is a whole-song loop point here
	// too. A conditional exit is offered first under LoopBack::EscapeOnce; then it
	// is taken under wholeSongLoops like the jump back, and the track ends at it
	// when the budget does not grant the pass.
	bool countedRepeats = true;

	// How many times a track takes its whole-song loop point, the jump back or the
	// end of a loop that never ends, before it stops there (SeqVmStop::LoopBack).
	// The count is the track's own, one budget spent across all of its loop points
	// (a track with two of them has n jumps between them, not n each): a track that
	// loops over a different length takes as many jumps as any other. 0 = none: the
	// first time a track reaches the point it ends, so the body has played once
	// (the player's default and the converter's). With n, the body plays n + 1
	// times in all, the first pass and n repeats. Every pass the track starts
	// afresh for what it ran before:
	// whatever the pass reached, inside the loop or past it, counts as not yet run
	// (so a jump forward to code an earlier pass reached is not taken for a loop),
	// its conditional-retake counts start over, and its execution budget does.
	uint32_t wholeSongLoops = 0;

	// How many OpenTrack commands take effect in one sequence; 0 = no limit (the
	// player). The converter records at most 256 and ignores the opens after
	// them. Every open that names an allocated track other than its opener
	// counts, bad offsets and opens of a finished track included; the start
	// does not.
	uint32_t maxOpens = 0;

	// A note of length 0 under note-wait parks its track until it owns no
	// sounding channel (the engine's noteFinishWait; the player). With false
	// (the converter) it costs no tick: the track reads on in the same tick
	// and trackSounding is never asked.
	bool zeroLengthNoteParks = true;

	static SeqVmPolicy player()
	{
		return SeqVmPolicy{};
	}

	static SeqVmPolicy exporter()
	{
		SeqVmPolicy p;
		p.loopBack = LoopBack::EscapeOnce;
		p.badOpenOffset = BadOpenOffset::StopRoutine;
		p.maxOpens = 256;
		p.zeroLengthNoteParks = false;
		p.countedRepeats = false;
		return p;
	}
};

class SeqVm
{
public:
	// allocMask: bit i = track i exists (the INFO allocation mask). A 0x88 to a
	// clear bit does nothing. The command map and the sink must outlive the VM.
	SeqVm(const std::map<uint32_t, CseqCmd>& cmds, uint32_t mask, const SeqVmPolicy& rules, SeqVmSink& out);

	// Open track 0 at startOffset (the first command when startOffset is not a
	// command boundary) and report it through trackOpened and opened. Returns
	// false, and opens nothing, when the sequence has no commands.
	bool start(uint32_t startOffset);

	// Run one tick: every running track in index order.
	void step();

	// Run until no track is active, for a consumer without a clock. Tracks are
	// still visited 0..15 within each tick, and ticks() counts every tick; the
	// ticks on which no track would execute a command are skipped without
	// calling beforeTrackTick. Under a policy that parks, this ends only once
	// trackSounding answers no for every parked track.
	void run();

	bool anyActive() const;
	bool trackActive(int track) const { return tracks[track].active; }

	// Whether a track has executed at least one command.
	bool trackRan(int track) const { return tracks[track].ranAtAll; }

	// Whether a track has reached Fin (it cannot be opened again).
	bool trackFinished(int track) const { return (finishedMask & (1u << track)) != 0; }

	// Whether a track is parked after a length-0 note under note-wait, reading
	// nothing until SeqVmSink::trackSounding says its channels have stopped.
	bool trackParked(int track) const { return tracks[track].active && tracks[track].finishWait; }

	// Ticks stepped so far; during step(), the index of the tick being stepped.
	uint64_t ticks() const { return tick; }

	// The opens counted against SeqVmPolicy::maxOpens so far.
	uint32_t opensRecorded() const { return recordedOpens; }

	// Whole-song loop points taken so far (SeqVmPolicy::wholeSongLoops), over all
	// tracks, and the repeats of counted loops that end (the bodies run again).
	uint64_t wholeSongJumps() const { return loopJumps; }
	uint64_t countedRepeatJumps() const { return repeatJumps; }

private:
	struct Track
	{
		bool active = false;
		bool ranAtAll = false;
		SeqVmCmdIt cursor;

		uint32_t waitTicks = 0;
		bool noteWait = true;

		// The engine's noteFinishWait (track+0x4A): set by a length-0 note while
		// note-wait is on, it parks the track until every channel it owns has
		// stopped (SeqVmSink::trackSounding).
		bool finishWait = false;

		bool cmpFlag = true;
		int16_t vars[16] = { 0 };        // slots 32-47 (track-local)
		bool varWritten[16] = { false };

		// Whether the last comparison that ran read a variable the sequence never
		// wrote (its target, or a Var operand): its result then hinges on state only
		// the game writes. An [If]-jump that comparison gates off inherits the tag,
		// so the loop escape can tell a sequence-internal re-roll from a game-driven
		// wait. Kept through a re-open.
		bool lastCmpGameDriven = false;

		std::vector<uint32_t> callStack;

		// A counted loop that is open: 0xD4 pushes one, the matching 0xFC repeats
		// the body or pops it. Kept under both policies (see
		// SeqVmPolicy::countedRepeats): a walk that does not run the repeats still
		// needs to know which 0xD4 a 0xFC matches and what it counted, for the
		// loop that never ends. `depth` is the call stack's size when it was
		// pushed, so a loop belongs to its own call level: a Return drops the
		// loops of the subroutine it leaves, and a 0xFC finds only the loops of
		// its own level. Leaving a subroutine by a jump instead of a Return leaves
		// its call level, and so its open loops, in place: a later 0xFC at that
		// level closes the innermost of them. That is malformed code, and not
		// modelled further. The same holds for a jump out of a loop's body: the
		// loop stays open, so a 0xFC meant for a loop around it would close the
		// inner one. The converter's walk of the 93-archive corpus was searched
		// for that (2026-11-30): of 10,373 tracks that end at a count-0 loop,
		// none has a loop with a count open beneath it, and every 0xFC that
		// closes a loop with a count is the one written for that loop. 39 of
		// those tracks end at a 0xFC other than the first one written after
		// the loop's 0xD4: a loop with several ends, one per variant of its
		// body, which is the same loop each time.
		struct LoopFrame
		{
			size_t mark;         // reachLog.size() once the 0xD4 had run: what the body reaches comes after it
			uint32_t start;      // the offset the body starts at (the command after the 0xD4)
			uint32_t left;       // plays still to go, this one included; 0 = forever
			size_t depth;
			uint32_t open;       // the 0xD4's own offset: run once before the body, so the loop span starts there
			uint64_t activity;   // the track's activity count when the loop opened (see Track::activity)
		};

		std::vector<LoopFrame> loopStack;

		// How many notes, OpenTrack commands (whether or not one opened a track)
		// and plain commands the sink hears as commands the track has run. Not
		// counted: the loop commands 0xD4/0xFC, rests, flow, the two commands the
		// VM consumes itself (note-wait 0xC7, AllocTrack 0xFE), a command dropped
		// for a bad variable index, and every extended command (the variable ones,
		// and the mod2-4 family, which the converter drops). A loop frame keeps the count it
		// opened at, so its end can tell a body that did something from one that
		// only waited.
		uint64_t activity = 0;

		// Whole-song loop points this track has taken (SeqVmPolicy::wholeSongLoops).
		// Cleared by an open: it belongs to the routine the track is running.
		uint32_t wholeSongTaken = 0;

		// Per-track control-flow bookkeeping. offsetVersion, condRetakes and the
		// gated exits are cleared by an open: they belong to the routine the track
		// is running, and a track can be opened on more than one. offsetVersion
		// doubles as the "already reached" set for loop detection. execs is NOT
		// cleared: the execution budget is per track across its re-opens, as the
		// exporter's is per index.
		//
		// A reached offset keeps the vmVersion it was reached at and, when the policy
		// can repeat code (countedRepeats or wholeSongLoops), its place in reachLog,
		// which holds every command reached, in order. A loop that runs again rewinds
		// to a place in that log (SeqVm::rewind): everything reached after it is
		// forgotten, wherever in the data it lies, which an address range cannot do,
		// since a body can jump to code outside its own span.
		struct Reach
		{
			uint64_t version;
			size_t logIndex;
		};

		std::map<uint32_t, Reach> offsetVersion;
		std::vector<uint32_t> reachLog;
		std::map<uint32_t, uint32_t> condRetakes;

		// Commands executed since the budget was last refilled (a repeat of a counted
		// loop, a whole-song pass) and in all (never refilled, the ceiling's count).
		uint32_t execs = 0;
		uint64_t execsTotal = 0;

		// LoopBack::EscapeOnce only: every plain jump the [If] gate skipped in this
		// routine (its offset -> its target and the gating comparison's tag), and
		// the exits already taken.
		std::map<uint32_t, std::pair<uint32_t, bool>> gatedExits;
		std::set<uint32_t> gatedExitUsed;
	};

	int16_t readVar(int track, int32_t idx) const;
	bool varWritten(int track, int32_t idx) const;
	int32_t readVarReported(int track, SeqVmCmdIt it, int32_t idx);
	void writeVar(int track, int32_t idx, int32_t value);
	int32_t resolveArg(int track, SeqVmCmdIt it, int slot, bool& drop);
	uint32_t rampTicks(int track, const CseqCmd& cmd) const;
	void execExtended(int track, SeqVmCmdIt it);
	void openTrack(int opener, SeqVmCmdIt openCmd);
	void stopTrack(int track, SeqVmStop why, SeqVmCmdIt at);
	void runTrack(int track);
	void rewind(Track& t, size_t mark);
	bool takeWholeSongLoop(Track& t, size_t mark);
	bool takeEscapeOnce(int track, Track& t, uint32_t from, uint32_t here, SeqVmCmdIt it, bool mustLeave);
	bool runsIntoLoopEnd(uint32_t from) const;

	const std::map<uint32_t, CseqCmd>& commands;
	SeqVmPolicy policy;
	SeqVmSink& sink;

	// Which track objects exist (Session 8 Q1): SeqPlayer::Setup (0x14C14C)
	// allocates a track only for each set bit, so a 0x88 to a clear bit finds no
	// track (GetPlayerTrack 0x14BE8C returns NULL) and does nothing.
	uint32_t allocMask;

	// The tracks that reached Fin. The player loop gives such a track back, so a
	// later 0x88 to it finds no track either, exactly like an index the mask
	// never allocated; kept apart from allocMask so the two can be told apart.
	uint32_t finishedMask = 0;

	// The opens counted against SeqVmPolicy::maxOpens.
	uint32_t recordedOpens = 0;

	uint64_t loopJumps = 0;
	uint64_t repeatJumps = 0;

	// Whether the tracks keep Track::reachLog: only a policy that repeats code
	// (countedRepeats or wholeSongLoops) ever rewinds, so the converter's walk,
	// which does neither, keeps no log and runs as it did.
	bool trackReach = false;

	// A 48-slot variable file with the converter's scoping: 0-31 are shared
	// across the (single) player (player-local 0-15 + global 16-31), 32-47 are
	// per track (Track::vars).
	int16_t globalVars[32] = { 0 };
	bool globalWritten[32] = { false };

	// Bumped by every variable write that changes a value or is a first write,
	// and by every compare-flag change, on any track.
	uint64_t vmVersion = 0;

	Track tracks[16];
	uint64_t tick = 0;
};
