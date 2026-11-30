#pragma once

// caesar_play — the suite stage-2 offline dry player. Public surface shared by
// the loader, the voice DSP, the sequencer and the CLI. Nothing here reaches
// into caesar_core's export paths: the player is a consumer of the same parsed
// models (Csar/Cbnk/Cseq/Cwav) and of the core's sequencing VM (SeqVm.hpp),
// which decides what executes when; everything about sound is here.

#include <cstddef>
#include <cstdint>
#include <map>
#include <memory>
#include <string>
#include <vector>

struct ParseContext;
struct Csar;
struct Cbnk;
struct CbnkNote;
struct Cseq;
struct Cwav;
class SeqVoiceModelFactory;

namespace play
{
	// The DSP's native mix rate and frame size (Azahar/Citra audio_types.h:
	// native_sample_rate = 32728, samples_per_frame = 160 -> 204.55 frames/s,
	// 4.889 ms/frame). Every voice is resampled to this bus; a single final
	// sinc upsample to the output rate is provably transparent (Nyquist 16.364 kHz).
	constexpr uint32_t kNativeRate = 32728;
	constexpr uint32_t kFrameSamples = 160;

	// One renderable sequence enumerated from an archive's INFO table. Only
	// Type 0x2203 in-archive ("Convertible") sequences appear -- external
	// streams (0x2201) and CWSD wave-sound blocks (0x2202) are not sequences.
	struct SequenceInfo
	{
		uint32_t index = 0;        // 0-based over the renderable sequences (the --seq index)
		std::string name;          // the INFO symbol name
		uint32_t bankIndex = 0;    // index into Csar::CbnkRecords: the bank this seq binds to (slot 0)

		// The sound's own INFO bank slots as CbnkRecords indices (CsarCseq::BankSlots:
		// an empty slot is CsarCseq::NoBankSlot; [0] == bankIndex). A 0xB6 bank select
		// indexes this list, not Csar::CbnkRecords.
		std::vector<uint32_t> bankSlots;

		uint32_t startOffset = 0;  // entry start within the shared sequence bank (DATA+8-relative)
		uint32_t allocMask = 1;    // the INFO track allocation mask (bit i = track i exists)
		uint32_t recordIndex = 0;  // index into Csar::CseqRecords
		uint8_t volume = 127;      // the INFO per-sound volume byte (linear vol/127; >127 = boost)
	};

	// --- Diagnostics (read-only; caesar-play --zones / --trace) ---------------
	//
	// Why a note could not become a voice. getBank and resolveVoice report it through
	// an optional out-parameter; the render path passes none and never reads it, so
	// recording a reason cannot change a decision. Each value names exactly one early
	// return of the lookup chain bank -> instrument -> zone -> wave archive -> sample.
	enum class DropReason : uint8_t
	{
		None,                 // resolved (a zone's status "ok")
		BankIndexRange,       // bank index >= Csar::CbnkRecords.size()
		BankSlotEmpty,        // the track's 0xB6 slot is past the sound's slot count, or names no bank
		BankExternal,         // bank has no in-archive data
		BankParseFailed,      // bank constructor/Parse threw or returned false
		ProgramRange,         // program >= the bank's instrument count
		InstrumentMissing,    // the instrument slot is not an existing instrument
		NoZone,               // no existing zone's [StartNote, EndNote] covers the key
		ZoneNoCwav,           // the zone carries no sample reference
		SentinelSample,       // the zone's sample id is a >= 0xF000 "no sample" sentinel
		CwarsNull,            // the bank has no wave-archive table
		WarPositionMissing,   // the zone's wave-archive index names no stored slot
		WarExternal,          // that wave archive is external (a null slot)
		SampleIndexRange,     // the sample id is beyond the wave archive's sample count
		SampleNotConverted,   // the sample did not decode
		EmptyChannel          // channel 0 decoded to no frames
	};

	// The stable lowercase-hyphen name of a reason ("ok" for None), as the TSV prints it.
	const char* dropReasonName(DropReason reason);

	// What resolveVoice / resolveZoneWave learned about the zone a note landed on,
	// filled as far as the lookup got (a note dropped at the sample step still reports
	// its zone and wave archive). Written only when the caller passes one.
	struct VoiceTrace
	{
		DropReason reason = DropReason::None;
		bool haveZone = false;       // a zone covering the key was found; the fields below are valid
		uint32_t zoneIndex = 0;      // index into the instrument's Notes
		uint32_t cwarPos = 0;        // CbnkCwav.Cwar: the wave-archive index, a position in the INFO record table
		uint32_t waveIndex = 0;      // CbnkCwav.Id: the sample's index inside that wave archive
		int32_t warFileId = -1;      // that record's wave-archive FILE id; -1 = the index names no stored slot
		uint32_t rootKey = 0;
		float tune = 1.0f;
		uint32_t volume = 0;
		uint32_t pan = 0;
		bool haveWave = false;       // the sample was found; sampleRate is valid
		uint32_t sampleRate = 0;     // the wave's native rate
	};

	// The decoded sample one zone plays, resolved exactly as resolveVoice does it
	// (wave archive by its index -> sample index -> Converted -> non-empty channel 0).
	// Null on failure, with `reason` set; `trace` (optional) gets every fact known up to
	// the failure.
	const Cwav* resolveZoneWave(const Cbnk& bank, const CbnkNote& zone, VoiceTrace* trace, DropReason& reason);

	// Whether a decoded wave plays as a loop under the player's rule (smpl-chunk
	// SampleMode odd and [LoopStart, LoopEnd) a valid span inside channel 0's frames):
	// the rule resolveVoice applies, shared so the --zones report cannot drift from it.
	bool waveIsLooped(const Cwav& wave);

	// Where an argument came from: a literal, a variable slot, or a random range (the
	// player stands the midpoint in for a range).
	enum class ArgSource : uint8_t { Plain, Var, Rnd };

	// A track's mix state at a note-on, for the trace. Values are the track timeline's
	// value at the note's start sample (a `_t` ramp in flight reports its mid-ramp
	// value). The fx/main sends are recorded from their argument only; the player
	// safe-skips those opcodes, so they never reach audio. -1 = the track never set it.
	struct TrackSnapshot
	{
		float volume = 127.0f;      // 0xC1
		float expression = 127.0f;  // 0xD5
		float pan = 64.0f;          // 0xC0
		float initPan = 64.0f;      // 0xDC
		float transpose = 0.0f;     // 0xC3
		float bend = 0.0f;          // 0xC4
		float bendRange = 2.0f;     // 0xC5
		int fxSendA = -1;           // 0xD9
		int fxSendB = -1;           // 0xDA
		int mainSend = -1;          // 0xDB
	};

	// Where a note came from in the sequence; captured only when a trace is requested.
	struct NoteOrigin
	{
		uint32_t cmdOffset = 0;                 // the note command's offset in the shared sequence blob
		uint64_t tick = 0;                      // sequencer tick the note-on ran at
		int lenTicks = 0;                       // the resolved note length, in ticks
		ArgSource lenSource = ArgSource::Plain; // how the length argument was written
		TrackSnapshot track;
	};

	// One note event of a traced sequence: the scheduled note, the voice it resolved
	// to (or why it did not), and the envelope the voice would run.
	struct NoteTraceRow
	{
		NoteOrigin origin;
		uint32_t bankIndex = 0;      // CbnkRecords index the note resolved against (the track's 0xB6 slot); CsarCseq::NoBankSlot when the slot names none
		int track = 0;
		uint32_t startSample = 0;    // on the 32,728 Hz bus
		uint32_t gateSamples = 0;
		uint32_t program = 0;
		int key = 0;
		int velocity = 0;
		int priority = 64;
		bool mono = false;
		bool resolved = false;       // became a voice (the 24-voice pool is NOT run by a trace)
		VoiceTrace voice;            // the zone facts, and the reason when !resolved
		uint8_t env[5] = { 0, 0, 0, 0, 0 };  // attack, hold, decay, sustain, release actually used; valid when resolved
		float sweepFromSemis = 0.0f;
		uint32_t sweepDurSamples = 0;
		float portaFromSemis = 0.0f;
		uint32_t portaDurSamples = 0;
		int tieRegion = -1;
	};

	// Every note event of one sequence, in the order the sequencer scheduled them.
	// Tied notes folded into a region's continuous voice are not events (RenderStats
	// counts them as tieRetunes).
	struct SequenceTrace
	{
		std::vector<NoteTraceRow> notes;
	};

	// The loaded, resolved object graph for one archive plus (optionally) one
	// chosen sequence. Members are declared in dependency order so their reverse
	// destruction stays inside the pointer lifetimes: the seq/bank (built last,
	// parsing spans borrowed from the Csar's buffer) release before the Csar,
	// whose ~Csar frees the wave archives it constructed, and the ParseContext --
	// whose frames every object removes by its own id, whatever the order --
	// outlives every object that holds a reference to it. The wave archives
	// themselves live in Csar::Cwars, decoded in-memory by the loader (never
	// written to disk).
	//
	// A borrowed archive (borrowArchive) points `csar` at an archive somebody
	// else parsed and owns, and keeps only the ParseContext its own banks are
	// parsed through; `quiet` then keeps those parses off both console streams.
	struct LoadedArchive
	{
		std::unique_ptr<ParseContext> ctx;
		std::unique_ptr<Csar> ownedCsar;   // null for a borrowed archive
		Csar* csar = nullptr;              // the archive: ownedCsar, or the borrowed one
		bool quiet = false;                // bank parses print nothing, not even errors
		std::unique_ptr<Cbnk> bank;  // the chosen sequence's bank; null until resolveSequence
		std::unique_ptr<Cseq> seq;   // the chosen sequence; null until resolveSequence
		uint32_t bankIndex = 0;      // the sequence's default bank (index into CbnkRecords): slot 0 of bankSlots

		// The chosen sound's bank slots, as SequenceInfo::bankSlots; set by resolveSequence.
		// The 0xB6 bank select picks a slot of this list.
		std::vector<uint32_t> bankSlots;

		// C10: additional banks a 0xB6 mid-sequence switch selects (through bankSlots),
		// built on demand and cached by CbnkRecords index. An entry holds the built
		// bank, or the reason the bank cannot be built (external, or it failed to
		// parse), so that is found out once and not again on every note. Both empty =
		// not tried yet. Declared after `seq` so it destructs BEFORE ~Csar frees the
		// wave archives these banks resolve against (the same ordered-teardown rule
		// the members above follow).
		struct SwitchBank
		{
			std::unique_ptr<Cbnk> bank;
			DropReason failed = DropReason::None;
		};

		std::vector<SwitchBank> switchBanks;

		uint32_t startOffset = 0;    // the chosen entry's start offset
		uint32_t allocMask = 1;      // the chosen sound's track allocation mask (INFO)
		uint8_t seqVolume = 127;     // the chosen sound's INFO volume byte (linear vol/127)

		LoadedArchive();
		~LoadedArchive();

		LoadedArchive(const LoadedArchive&) = delete;
		LoadedArchive& operator=(const LoadedArchive&) = delete;
	};

	// Parse an archive read-only (Csar::Parse, no extraction/Export) and
	// construct+parse every internal wave archive into Csar::Cwars, decoding its
	// samples in memory. No files are written. Returns null on failure, with a
	// message already printed to stderr. Diagnostics the parse fires (Analyse
	// rows, notices) are collateral of loading a new surface and are discarded.
	std::unique_ptr<LoadedArchive> loadArchive(const std::string& path);

	// A LoadedArchive over an archive another caller has parsed, whose Csar::Cwars
	// already holds every direct wave archive with its waves decoded (Csar::Export
	// from its sequence loop on). Nothing is read or copied here; banks are built
	// on demand by getBank, through the result's own ParseContext and in silence,
	// so nothing they do reaches the owner's output, diagnostics or notices. The
	// result must be released before `csar` is destroyed or its Cwars change.
	std::unique_ptr<LoadedArchive> borrowArchive(Csar& csar);

	// Enumerate the renderable sequences of a loaded archive, in INFO order.
	std::vector<SequenceInfo> listSequences(const Csar& csar);

	// Resolve one chosen sequence: construct+parse its bank (Csar::CbnkRecords
	// [bankIndex]) and its own .bcseq, filling arch.bank/arch.seq/arch.startOffset.
	// The bank's samples resolve live against the already-decoded Csar::Cwars, so
	// no disk round-trip happens. Returns false on failure (message to stderr).
	bool resolveSequence(LoadedArchive& arch, const SequenceInfo& info);

	// Drop the resolved sequence and every bank built for it, so
	// resolveSequence can bind the next sequence of a multi-sequence run
	// (--trace). Each object removes its own ParseContext frame by id, so the
	// release order is free; the bank still releases after the sequence that
	// played against it, as built.
	void releaseSequence(LoadedArchive& arch);

	// Return the parsed bank at CbnkRecords index `bankIndex`, building + caching it
	// on demand -- a 0xB6 mid-sequence bank switch's target (C10). The sequence's own
	// default bank is returned directly; others are constructed against the already-
	// decoded Cwars, exactly like resolveSequence's bank. Null if the index is out of
	// range or the bank has no in-archive data (an external bank); `why` (optional)
	// then says which, or that the bank failed to parse. With no sequence resolved
	// (--zones) every bank is built on demand.
	Cbnk* getBank(LoadedArchive& arch, uint32_t bankIndex, DropReason* why = nullptr);

	// --- The voice DSP + native mix bus (C2) --------------------------------

	// The native-rate (32,728 Hz) float stereo mix bus. Voices accumulate into
	// l/r; a single final resample takes it to the output rate.
	struct StereoBus
	{
		std::vector<float> l;
		std::vector<float> r;

		void ensure(size_t frames)
		{
			if (l.size() < frames)
			{
				l.resize(frames, 0.0f);
				r.resize(frames, 0.0f);
			}
		}

		size_t frames() const { return l.size(); }
	};

	// --- The per-track parameter timeline (C7 `_t` ramp synthesis) -----------
	//
	// The reusable timeline-flattener the blueprint says stage 5's `.it` export
	// shares. A ParamCurve is a piecewise-linear function of ABSOLUTE bus sample
	// position, in the engine's CONTROL-VALUE domain (a 0..127 volume/pan byte, a
	// signed bend/transpose in semitones, an LFO parameter). NW4R ramps the STORED
	// control value linearly and converts it to amplitude / pan angle / pitch ratio
	// downstream each frame -- so a `_t` glide is linear in THIS domain, not in dB
	// (documented + flagged in HISTORY; the engine's MoveValue precedent). A plain
	// (non-`_t`) set is a zero-duration segment (an instant step). `set` chains a
	// new ramp from the curve's CURRENT interpolated value, so an interrupted ramp
	// re-anchors correctly. Segments are appended in non-decreasing `start` order
	// (the frame clock only advances); the renderer samples valueAt per frame.
	struct ParamCurve
	{
		struct Seg
		{
			uint32_t start;  // absolute bus sample the ramp begins
			uint32_t dur;    // ramp length in samples (0 = instant step)
			float from;      // value at `start`
			float to;        // value at `start + dur` and after
		};

		std::vector<Seg> segs;
		float initial = 0.0f;  // the value before the first segment

		void reset(float v)
		{
			initial = v;
			segs.clear();
		}

		// The control value at absolute sample `s`. Before the first segment it is
		// `initial`; within a segment it interpolates linearly; after, it holds the
		// segment's target. O(log n) over the segments.
		float valueAt(uint32_t s) const
		{
			if (segs.empty() || s < segs.front().start)
			{
				return initial;
			}

			// The last segment whose start <= s (hand-rolled upper_bound - 1 so the
			// header stays dependency-light; segments are start-sorted by construction).
			size_t lo = 0;
			size_t hi = segs.size();

			while (lo < hi)
			{
				size_t mid = (lo + hi) / 2;

				if (segs[mid].start <= s)
				{
					lo = mid + 1;
				}
				else
				{
					hi = mid;
				}
			}

			const Seg& g = segs[lo - 1];

			if (g.dur == 0 || s >= g.start + g.dur)
			{
				return g.to;
			}

			float t = static_cast<float>(s - g.start) / static_cast<float>(g.dur);

			return g.from + (g.to - g.from) * t;
		}

		// Command the parameter to `target` over `durSamples` (0 = instant), gliding
		// from wherever it sits NOW (the chained-ramp anchor).
		void set(uint32_t s, float target, uint32_t durSamples)
		{
			segs.push_back({ s, durSamples, valueAt(s), target });
		}

		bool active() const { return !segs.empty(); }
	};

	// The live per-track parameters a voice follows each frame (C7+). Volumes/pans
	// are 0..127 byte curves (127 = unity, 64 = centre); bend is the 0xC4 signed
	// value, bendRange the 0xC5 semitone span (default 2), transpose the 0xC3 coarse
	// tune. Each starts at the engine's SeqTrack::InitParam default and every `_t`
	// command adds a ramp segment. The LFO block (C9) and biquad LPF (C10) extend it.
	struct TrackTimeline
	{
		ParamCurve volume;      // 0xC1
		ParamCurve expression;  // 0xD5
		ParamCurve pan;         // 0xC0
		ParamCurve initPan;     // 0xDC
		ParamCurve bend;        // 0xC4 (signed)
		ParamCurve bendRange;   // 0xC5 (semitones)
		ParamCurve transpose;   // 0xC3 (semitones)

		// The persistent LFO parameter block (C9). ONE block per track, retargetable
		// via `lfoTarget` (0 = pitch, 1 = volume, 2 = pan). depth 0xCA / rate 0xCB /
		// range 0xCD / delay 0xE0 (5 ms units). Retargeting preserves the block, so a
		// value commanded on any target survives a target switch (the converter's
		// wire/shadow model). Pitch LFO cents = depth x range x 100/128 (depth/128 of a semitone).
		ParamCurve lfoDepth;    // 0xCA (0..127)
		ParamCurve lfoRate;     // 0xCB
		ParamCurve lfoRange;    // 0xCD
		ParamCurve lfoDelayMs;  // 0xE0 x 5 ms (stored as ms)
		ParamCurve lfoTarget;   // 0xCC (0/1/2)

		// The voice biquad low-pass cutoff (C10). 0xD8, 0..127; 64 = open (no cut).
		ParamCurve lpfCutoff;   // 0xD8

		// The damper pedal (C10). 0xDF; >= 64 = down, which suppresses a note's release
		// until it lifts (a sounding voice's note-off is deferred).
		ParamCurve damper;      // 0xDF (0..127)

		void reset()
		{
			volume.reset(127.0f);
			expression.reset(127.0f);
			pan.reset(64.0f);
			initPan.reset(64.0f);
			bend.reset(0.0f);
			bendRange.reset(2.0f);
			transpose.reset(0.0f);
			lfoDepth.reset(0.0f);
			lfoRate.reset(0.0f);
			lfoRange.reset(0.0f);
			lfoDelayMs.reset(0.0f);
			lfoTarget.reset(0.0f);
			lpfCutoff.reset(64.0f);
			damper.reset(0.0f);
		}
	};

	// A resolved voice: the static synthesis parameters for one note, pointing at
	// decoded PCM owned by a live Cwav (in Csar::Cwars). The read `step` folds the
	// sample rate, the key-vs-root-key semitone ratio and the note's Tune together.
	struct VoiceSpec
	{
		const std::vector<int16_t>* chan0 = nullptr;  // channel 0 (mono uses this for both)
		const std::vector<int16_t>* chan1 = nullptr;  // channel 1 (stereo); == chan0 for mono
		double step = 1.0;                            // source samples advanced per native-rate output sample
		float gainL = 1.0f;
		float gainR = 1.0f;
		bool looped = false;
		uint32_t loopStart = 0;
		uint32_t loopEnd = 0;
		uint32_t sampleCount = 0;

		// The NW4R ADSHR envelope bytes for this note (resolved from the CbnkNote,
		// or overridden by the track's 0xB1/0xD0-0xD3 commands). The player runs the
		// real NW4R EnvGenerator over these (see Dsp.cpp) -- NOT Cbnk's SF2 timecent
		// approximations. Each byte is 0..127 in the engine's own units; 127 on decay
		// or release is the FASTEST rate (instant), the release-127 correction.
		uint8_t envAttack = 127;   // 127 = instant attack
		uint8_t envHold = 0;       // 0 = no hold
		uint8_t envDecay = 127;    // 127 = instant decay to sustain
		uint8_t envSustain = 127;  // 127 = full level (0 dB)
		uint8_t envRelease = 127;  // 127 = instant release

		// The note zone's own pan (CbnkNote.Pan, 0..127, 64 = centre); the additive
		// base the track's live 0xC0/0xDC pans offset each frame (C7, via VoiceMod).
		uint8_t notePan = 64;

		// The note's own root key vs its played key, in semitones (C8 portamento
		// glides from the previous key TO this note's key, so the target pitch is
		// this note's nominal). Retained so a live pitch modifier knows the nominal.
		int key = 60;
	};

	// The live modulation a sounding voice follows per frame (C7+). `track` points
	// at the voice's track timeline (volume/pan/pitch/LFO/LPF curves), `master` at
	// the sequence-wide master-volume curve, `noteOnSample` anchors the LFO delay.
	// When null, renderVoice runs the voice with static gain/pan/step (the C2
	// single-note proof path). The per-note sweep/portamento fields are additive
	// semitone offsets that glide to zero over their duration (C8).
	struct VoiceMod
	{
		const TrackTimeline* track = nullptr;
		const ParamCurve* master = nullptr;
		uint32_t noteOnSample = 0;

		// 0xE3 sweep: a signed intra-note ramp gliding from `sweepFromSemis` to the
		// note's nominal pitch (0 offset) over `sweepDurSamples`. Independent of and
		// additive with portamento.
		float sweepFromSemis = 0.0f;
		uint32_t sweepDurSamples = 0;

		// 0xC9/0xCE/0xCF portamento: glide from the previous key (as an offset
		// `portaFromSemis` relative to this note) to this note's key over
		// `portaDurSamples`.
		float portaFromSemis = 0.0f;
		uint32_t portaDurSamples = 0;

		// 0xC8 tie: an additive semitone-offset curve for a tie region's ONE
		// continuous voice. The first tied note sets the base pitch; each later tied
		// note steps this curve to (newKey - firstKey), retuning the LIVE voice with
		// no re-attack. Null for a non-tied voice. Owned by the sequencer for the
		// render's lifetime.
		const ParamCurve* voicePitch = nullptr;
	};

	// Convert a 0..127 volume/expression byte to a linear amplitude gain, through the
	// engine's decibel-square domain: amp = 10^(DecibelSquareTable[byte]/200), i.e.
	// byte v -> (v/127)^2 amplitude (the /200-vs-/400 resolution is documented at
	// gainFromValue in Dsp.cpp). This is the SAME table+conversion the envelope
	// sustain uses. Multiplying these per-source amplitudes equals summing their
	// decibel contributions -- the NW4R volume model. (C6)
	float volumeByteToAmp(int byte);

	// Convert a control-value byte (0..127, fractional allowed for a mid-ramp value)
	// to a linear amplitude gain, interpolating the DecibelSquareTable in its stored
	// decibel domain then applying amp = 10^(value/200) -- the float-domain form of
	// volumeByteToAmp a `_t` volume ramp needs. Integer bytes match volumeByteToAmp
	// exactly. (C7)
	float decibelSquareAmp(float byte);

	// Resolve (program, key, velocity) against the loaded bank and its wave
	// archives, the way Cbnk's SF2 emit walk resolves a note zone -> sample: pick
	// the instrument's key-split zone containing `key`, take its root key / volume
	// / tune, then resolve the live Cwav through the bank's wave-archive index.
	// Returns false for a note with no matching instrument, zone, or sample
	// (a dropped note), leaving `out` untouched. `bank` is the track's CURRENT bank
	// (the sequence default, or a 0xB6-switched one), so a mid-sequence bank change
	// re-points the instrument lookup (C10). `trace` (optional, diagnostics only) is
	// filled with the zone facts and, on a false return, the reason; it never alters
	// the result.
	bool resolveVoice(const Cbnk& bank, uint32_t program, int key, int velocity, VoiceSpec& out,
		VoiceTrace* trace = nullptr);

	// Render one voice into the native-rate bus: loop-aware, linearly-interpolated
	// sample fetch, shaped by the NW4R EnvGenerator (attack/hold/decay/sustain, then
	// release once the note-off at `gateSamples` is crossed), accumulated (+=) at
	// `startSample`. The voice renders past `gateSamples` for its release tail until
	// the envelope is silent. `stopSample` (absolute, on the bus) force-stops the
	// voice early -- a C5 steal / mono re-trigger / the render cap; UINT32_MAX = no
	// early stop. A force-stopped voice renders ONE extra frame past the stop,
	// linearly faded to zero (~4.9 ms) -- the hardware per-frame gain interpolation,
	// so a steal never steps the bus. Deterministic; the caller drives the accumulation order by the
	// order it renders voices. `mod` (optional) makes the voice follow its track's
	// live volume/pan/pitch/LFO/LPF each frame plus its per-note sweep/portamento
	// (C7-C10); null renders the static voice (the C2 single-note proof path).
	void renderVoice(StereoBus& bus, const VoiceSpec& v, uint32_t startSample, uint32_t gateSamples,
		uint32_t stopSample = UINT32_MAX, const VoiceMod* mod = nullptr);

	// The absolute sample at which this voice falls silent (note-on at `startSample`,
	// note-off at `startSample + gateSamples`): the earlier of its envelope release
	// tail and its one-shot sample exhaustion, clamped to `capSample`. Frame-quantised.
	// The C5 voice allocator uses this to know when a pool slot frees; renderVoice
	// uses it to size the bus. `mod` (optional) makes a one-shot's exhaustion follow
	// the voice's per-frame pitch modulation: the PCM end is walked with the SAME
	// effective step renderVoice advances by (see modulatedSemis in Dsp.cpp), so a
	// voice pitched below its base ends later (the wave plays longer) and one pitched
	// above ends sooner. A voice whose per-frame offset is never nonzero, and any
	// call with no `mod`, keeps the static closed form over `v.step` -- bit-identical
	// to the unmodulated player. A looped voice never exhausts and ignores `mod`.
	// A voice whose gate reaches the cap is held throughout: no envelope ends
	// before its note-off, so only a one-shot's exhaustion can end it sooner.
	uint32_t voiceEndSample(const VoiceSpec& v, uint32_t startSample, uint32_t gateSamples, uint32_t capSample,
		const VoiceMod* mod = nullptr);

	// One final band-limited resample of the native-rate bus to `outRate`, then
	// clamp + round to interleaved 16-bit stereo PCM (ready for writeWavPcm).
	std::vector<int16_t> finalizeToPcm(const StereoBus& busNative, uint32_t outRate);

	// C2 DSP proof: find the first playable instrument zone in the resolved bank
	// and render that one note at its root key into `bus` (1 s gate + 1 s tail,
	// velocity 100). Deterministic. Returns false if the bank has no playable note.
	bool renderSingleNote(const LoadedArchive& arch, StereoBus& bus);

	// --- The sequencer spine (C3) -------------------------------------------

	// Summary of one sequence render, for the CLI/report and audibility checks.
	struct RenderStats
	{
		uint32_t notesFired = 0;      // note events scheduled
		uint32_t notesDropped = 0;    // notes with no resolvable instrument/zone/sample
		uint32_t tracksOpened = 0;    // distinct tracks that ran
		uint64_t tickLength = 0;      // total sequence ticks stepped
		uint64_t nativeSamples = 0;   // rendered length on the 32,728 Hz bus
		double tempoBpm = 120.0;      // last tempo in force
		uint32_t timebase = 48;       // last timebase in force
		bool loopDetected = false;    // a whole-song loop point ended a track (after its budget of jumps, none by default)
		bool cappedByMaxSeconds = false;

		// Loops the sequence VM ran (SeqVmPolicy): whole-song loop points taken
		// (RenderOptions::loops; always 0 without it) and the repeats of counted
		// loops (0xD4/0xFC) that ran the body again.
		uint64_t loopJumps = 0;
		uint64_t repeatJumps = 0;

		// Tracks the VM stopped because they used up their execution budget or
		// ceiling (SeqVmStop::ExecBudget): a command cycle that never yields, or a
		// nest of counted loops too big. The track's notes end where it stopped.
		uint32_t execBudgetStops = 0;

		// The 24-voice priority pool (C5). notesRefused: allocation refused because
		// the pool was full of higher-priority voices (the note silently did not
		// sound). voicesStolen: a sounding voice cut short because a higher-priority
		// note stole its slot. monoRetriggers: a mono track's previous voice released
		// early for a new note. maxConcurrent: peak simultaneous voices (<= 24).
		uint32_t notesRefused = 0;
		uint32_t voicesStolen = 0;      // total voices force-stopped by a steal
		uint32_t voicesStolenHeld = 0;  // of those, ones still held (audibly cut)
		uint32_t monoRetriggers = 0;
		uint32_t maxConcurrent = 0;

		// C7: `_t` ramp segments applied (a volume/pan/pitch glide over a non-zero
		// duration). instantSets counts the plain (0-duration) parameter steps.
		// longestRampTicks is the biggest single ramp duration seen (a clean fade
		// shows a large value on few ramps).
		uint32_t rampsApplied = 0;
		uint32_t instantSets = 0;
		uint32_t longestRampTicks = 0;

		// C8: tieVoices = tie regions opened (each ONE continuous voice); tieRetunes =
		// tied notes that retuned a live voice with no re-attack (folded into a region,
		// so not counted in notesFired). A tie repro shows many retunes on few voices.
		uint32_t tieVoices = 0;
		uint32_t tieRetunes = 0;

		// C9: track-LFO parameter commands executed (0xCA/CB/CC/CD/E0). A vibrato /
		// tremolo / auto-pan track shows a positive count.
		uint32_t lfoCommands = 0;

		// C10: mid-sequence bank switches executed (0xB6). A SoundData1 bank-switcher
		// shows many; the notes that were dropped without them now resolve.
		uint32_t bankSwitches = 0;

		// Opcodes the walk safe-skipped (never desyncing time): plain command byte,
		// or 0x100 | ext for an extended (0xF0-prefixed) op. For the handoff report.
		std::vector<uint32_t> skippedOps;
	};

	// --- The 24-voice priority pool (C5) ------------------------------------

	// One note competing for the 24-voice pool. `naturalEnd` is voiceEndSample for
	// the (start, gate) note; the allocator fills `stopAt` (a steal / mono re-trigger
	// force-stop, else UINT32_MAX = natural) and `sounds` (false = the pool refused
	// it). Priority is playerPriority(64) + the track's 0xC6 value. Public so the
	// allocator is independently unit-testable (the C5 stress + refuse proofs).
	struct PoolVoice
	{
		VoiceSpec v;
		uint32_t start = 0;
		uint32_t gate = 0;
		uint32_t naturalEnd = 0;
		uint32_t stopAt = UINT32_MAX;
		int priority = 64;
		int track = 0;
		bool mono = false;
		bool sounds = true;

		// C7+C8 live modulation: the track timeline and master-volume curve the voice
		// follows per frame, plus its own sweep/portamento offsets and tie region
		// pitch curve, built once from the note event (renderSequence's eventMod).
		// The SAME object sizes naturalEnd, the allocator's mono re-trigger recompute
		// of it, and the render, so all three agree on the voice's modulated length.
		// It points into the Runtime's tracks/tieRegions, so it is valid only while
		// those are frozen -- after the sequencer phase ends. The allocator itself
		// ignores it.
		VoiceMod mod;

		uint32_t effectiveEnd() const { return (stopAt < naturalEnd) ? stopAt : naturalEnd; }
	};

	// Run the single 24-voice priority pool over `voices` (which MUST be in
	// non-decreasing `start` order, as the sequencer emits them), filling each
	// voice's `stopAt`/`sounds` and the pool RenderStats. The steal policy is
	// verbatim from docs/NW4C-disasm-handoff.md session 3: reuse a free voice; else
	// take the FRONT of the priority-sorted active list (lowest current priority,
	// released voices dropped to priority 1); REFUSE if the front outranks the
	// requester; else evict the front. `capSample` bounds a mono re-trigger's
	// recomputed release tail. Deterministic.
	void allocateVoicePool(std::vector<PoolVoice>& voices, uint32_t capSample, RenderStats& stats);

	// How a render runs the sequence's loops (SeqVmPolicy: wholeSongLoops and
	// countedRepeats). The defaults are the plain render: every counted loop plays
	// its count, and each track's whole-song loop point (an unconditional jump back
	// into code it has run, or the 0xFC of a loop that never ends) ends the track
	// the first time it is reached, so the body plays once.
	struct RenderOptions
	{
		// Repeats of the song's loop after its first pass: the whole-song loop points
		// each track takes before it ends there. The count is per track: a track that
		// loops over a different length takes as many jumps as any other. With n, a
		// looping track plays its body n + 1 times in all, then its voices ring out;
		// 0 plays it once. Mind `maxSeconds`: a long song's passes do not
		// fit in the default cap.
		uint32_t loops = 0;

		// false: the loop commands 0xD4/0xFC do not repeat, as in the converter,
		// which writes them as EMIDI loop markers and does not unroll a loop; only
		// a loop whose count is 0 (it never ends) ends the track at its 0xFC, as
		// the converter ends it there. The notes scheduled are then the ones the
		// converter's .mid carries, except where the converter takes a loop's
		// conditional exit once, at a jump back or at the end of a count-0 loop
		// (it writes the code after such a loop; the player never takes one and
		// ends the track at the loop).
		bool countedRepeats = true;
	};

	// Render a resolved sequence (arch.seq bound to arch.bank) to the native-rate
	// bus. Runs the concurrent per-tick VM (notes/rests/program/tempo/timebase/
	// control-flow, noteWait default on) against the 160-sample frame clock,
	// producing note events that drive voices through resolveVoice/renderVoice.
	// `maxSeconds` caps a forever-looping sequence. Returns false only on a hard
	// setup error; an empty/instant sequence still returns true with 0 notes.
	// Non-const: a 0xB6 bank switch lazily builds + caches its target bank (C10).
	//
	// `trace` (optional, diagnostics only): run the same VM and the same note -> voice
	// resolution, record every note event into it, then stop -- the 24-voice pool and
	// the mixer never run, `bus` stays empty, and the pool counters in `stats` stay 0.
	// Passing none changes nothing about the render.
	bool renderSequence(LoadedArchive& arch, StereoBus& bus, uint32_t maxSeconds, RenderStats& stats,
		SequenceTrace* trace = nullptr, const RenderOptions& options = RenderOptions());

	// --- The converter's voice models -----------------------------------------

	// What the converter installs in Options::VoiceModels (VoiceModel.hpp): voice
	// models that are the player's own phase A (the sink and the tick clock
	// renderSequence drives), over the converter's parsed archive (borrowArchive).
	// They schedule exactly as renderSequence does, under a clock bounded at an
	// hour instead of --max-seconds. Stateless; lives for the whole program.
	const SeqVoiceModelFactory& voiceModelFactory();
}
