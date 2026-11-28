#pragma once

#include "Cseq.hpp"

#include <cstdint>
#include <map>
#include <vector>

// The sequencing VM: what a parsed sequence (Cseq::Commands) executes, on which
// track, at which tick. It steps all sixteen tracks one tick at a time in index
// order, the way the engine's player loop does, and owns every rule that decides
// the order of execution: track opens and ends, waits, jumps, calls, the [If]
// gate, the variables and comparisons, and both budgets. What a command DOES to
// the sound (notes, parameters, releases, tempo) is the consumer's: the VM hands
// those to a SeqVmSink. The VM knows nothing of samples or seconds; the consumer
// keeps its own clock and calls step() once per tick.

// Why a track stopped running.
enum class SeqVmStop
{
	Fin,           // 0xFF: the track is given back and cannot be opened again
	LoopBack,      // an unconditional jump back to code the track already ran (the whole-song loop)
	StrayReturn,   // 0xFD with an empty call stack
	ExecBudget,    // the track executed more commands than the budget allows
	RanOffEnd,     // the track ran past the last command of the data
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

// An executed command the VM does not consume itself. value is Args[0] resolved
// through Suffix1 (a Var reads the live variable, a Rnd stands in the range
// midpoint), 0 when the command has no arguments. dropped is set when a Var names
// no slot (an index outside 0..47); value is then meaningless. rampTicks is the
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

// What the VM reports to its consumer. Every call happens at the point in the
// order of operations where the console does the same thing, so a consumer that
// acts on each call when it arrives stays in step with the VM.
//
// A callback must not call back into the VM's step() or start(): the VM holds
// references to the track and the command across the call. The read-only
// queries are safe, with one thing to know: trackStopped() arrives BEFORE the
// track is marked inactive, so trackActive() still says true inside it.
class SeqVmSink
{
public:
	virtual ~SeqVmSink() = default;

	// Once per tick for every running track, before its wait is counted down and
	// before its commands run -- also for a track that is waiting or parked.
	virtual void beforeTrackTick(int track, uint64_t tick) = 0;

	// An OpenTrack is closing `open.track` before it opens it again. Called for
	// every executed 0x88 that names an allocated track other than the opener,
	// before the VM looks at the offset: also when the offset holds no command
	// (then no trackOpened follows) and when the track is not running.
	virtual void openClosesTrack(const SeqVmOpen& open) = 0;

	// `open.track` now runs from `open.offset`. On a first open the VM's own
	// state for the track is fresh; on a re-open only its wait, note-finish wait,
	// call stack and loop bookkeeping were reset.
	virtual void trackOpened(const SeqVmOpen& open) = 0;

	// `track` stopped running.
	virtual void trackStopped(int track, SeqVmStop why, uint64_t tick) = 0;

	// A note executed (also on a muted track and at velocity 0 or above 127: the
	// VM does not judge whether it sounds).
	virtual void note(int track, const SeqVmNote& n) = 0;

	// Any other executed command the VM does not consume.
	virtual void command(int track, const SeqVmCommand& c) = 0;

	// Asked once per tick while a track is parked after a length-0 note under
	// note-wait: does the track still own a sounding channel? The track reads
	// on (in the same tick) once the answer is no.
	virtual bool trackSounding(int track) = 0;

	// A command the VM consumes did nothing because its variable index names no
	// slot: a note or rest whose Var length is out of range, a 0xC7 whose Var is,
	// or a variable op or comparison with a bad target or operand. Optional.
	virtual void commandDropped(int /*track*/, uint64_t /*tick*/, uint32_t /*offset*/, const CseqCmd& /*cmd*/) {}
};

// The rules on which the converter's walk and the player's differ and that are
// not settled yet. The defaults are the player's rules; the other values are
// named so a consumer can ask for them, but they are NOT IMPLEMENTED yet.
struct SeqVmPolicy
{
	// An unconditional jump back to code the track has already run.
	enum class LoopBack
	{
		EndTrack,     // the track ends there
		EscapeOnce,   // NOT IMPLEMENTED: the converter first takes, once, an [If]-skipped
		              // plain jump inside the loop whose comparison read only variables
		              // the sequence wrote (its re-roll escape), and ends the track otherwise
	};

	// An OpenTrack whose offset holds no command.
	enum class BadOpenOffset
	{
		KeepRoutine,  // the target is closed (openClosesTrack) and keeps running what it ran
		StopRoutine,  // NOT IMPLEMENTED: the converter ends the target's earlier routine at the open
	};

	LoopBack loopBack = LoopBack::EndTrack;
	BadOpenOffset badOpenOffset = BadOpenOffset::KeepRoutine;

	// How many OpenTrack commands take effect in one sequence; 0 = no limit.
	// NOT IMPLEMENTED for a nonzero value: the converter records at most 256 and
	// ignores the opens after them.
	uint32_t maxOpens = 0;
};

class SeqVm
{
public:
	// allocMask: bit i = track i exists (the INFO allocation mask). A 0x88 to a
	// clear bit does nothing, and a track's bit is cleared when it reaches Fin.
	// The command map and the sink must outlive the VM.
	SeqVm(const std::map<uint32_t, CseqCmd>& cmds, uint32_t mask, const SeqVmPolicy& rules, SeqVmSink& out);

	// Open track 0 at startOffset (the first command when startOffset is not a
	// command boundary) and report it through trackOpened. Returns false, and
	// opens nothing, when the sequence has no commands.
	bool start(uint32_t startOffset);

	// Run one tick: every running track in index order.
	void step();

	bool anyActive() const;
	bool trackActive(int track) const { return tracks[track].active; }

	// Whether a track has executed at least one command.
	bool trackRan(int track) const { return tracks[track].ranAtAll; }

	// Ticks stepped so far; during step(), the index of the tick being stepped.
	uint64_t ticks() const { return tick; }

private:
	struct Track
	{
		bool active = false;
		bool ranAtAll = false;
		std::map<uint32_t, CseqCmd>::const_iterator cursor;

		uint32_t waitTicks = 0;
		bool noteWait = true;

		// The engine's noteFinishWait (track+0x4A): set by a length-0 note while
		// note-wait is on, it parks the track until every channel it owns has
		// stopped (SeqVmSink::trackSounding).
		bool finishWait = false;

		bool cmpFlag = true;
		int16_t vars[16] = { 0 };        // slots 32-47 (track-local)
		bool varWritten[16] = { false };

		std::vector<uint32_t> callStack;

		// Per-track control-flow bookkeeping. offsetVersion and condRetakes are
		// cleared by an open: they belong to the routine the track is running,
		// and a track can be opened on more than one. offsetVersion doubles as
		// the "already reached" set for loop detection. execs is NOT cleared:
		// the execution budget is per track across its re-opens, as the
		// exporter's is per index.
		std::map<uint32_t, uint64_t> offsetVersion;
		std::map<uint32_t, uint32_t> condRetakes;
		uint32_t execs = 0;
	};

	int16_t readVar(int track, int32_t idx) const;
	void writeVar(int track, int32_t idx, int32_t value);
	int32_t resolveArg(int track, const CseqCmd& cmd, int slot, bool& drop) const;
	uint32_t rampTicks(int track, const CseqCmd& cmd) const;
	void execExtended(int track, uint32_t offset, const CseqCmd& cmd);
	void openTrack(int opener, uint32_t at, int idx, uint32_t offset);
	void stopTrack(int track, SeqVmStop why);
	void runTrack(int track);

	const std::map<uint32_t, CseqCmd>& commands;
	SeqVmPolicy policy;
	SeqVmSink& sink;

	// Which track objects exist (Session 8 Q1): SeqPlayer::Setup (0x14C14C)
	// allocates a track only for each set bit, so a 0x88 to a clear bit finds no
	// track (GetPlayerTrack 0x14BE8C returns NULL) and does nothing. A track's
	// bit is cleared when it reaches Fin: a track that has ended is given back
	// and cannot be opened again for the rest of the play.
	uint32_t allocMask;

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
