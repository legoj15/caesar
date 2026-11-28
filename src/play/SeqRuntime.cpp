#include "CaesarPlay.hpp"

#include "Cseq.hpp"

#include <algorithm>
#include <cstdint>
#include <map>
#include <set>
#include <vector>

using namespace std;

namespace play
{
	namespace
	{
		// Player defaults. A sequence that never issues 0xE1/0xB0 plays at the MIDI
		// convention (120 BPM) on the converter's default timebase (48), which is
		// exactly what Cseq::Export falls back to (smfSetTimebase(smf, 48)).
		constexpr double kDefaultTempoBpm = 120.0;
		constexpr uint32_t kDefaultTimebase = 48;

		// Per-track execution backstop, per tick (mirrors Cseq::Export's
		// kTrackExecBudget intent): a Call cycle or an all-zero-length spin would
		// otherwise never yield. When exceeded the track ends.
		constexpr uint32_t kTrackExecBudget = 1u << 20;
		constexpr uint32_t kCondRetakeBudget = 1024;

		// One scheduled note: everything the DSP needs, resolved later per voice.
		// envOverride carries the track's 0xB1/0xD0-0xD3 ADSHR overrides as they stood
		// at note-on (-1 = use the note's own byte). Order: attack, hold, decay,
		// sustain, release. Applied in Phase B on top of the resolved note bytes.
		struct NoteEvent
		{
			uint32_t startSample;
			uint32_t gateSamples;
			uint32_t program;
			int key;
			int velocity;
			int envOverride[5] = { -1, -1, -1, -1, -1 };

			// The 24-voice pool inputs (C5), captured at note-on. priority is
			// playerPriority(64) + the track's 0xC6 priority; the track index and mono
			// flag drive mono re-trigger. Released voices drop to priority 1 in the sim.
			int priority = 64;
			int track = 0;
			bool mono = false;

			// The C7 live-modulation anchor: the voice follows track `track`'s live
			// timeline (volume/pan/pitch/LFO/LPF) and the master-volume curve from
			// `startSample` onward -- no per-note latch of volume/pan/pitch anymore.
			// noteOnSample == startSample; kept explicit for the LFO delay reference.

			// C8 per-note pitch modifiers, captured at note-on. sweep (0xE3) and
			// portamento (0xC9/CE/CF) are additive semitone offsets that glide to 0
			// over their duration. tieRegion >= 0 marks this event as a tie region's
			// ONE continuous voice; its pitch retune curve lives in Runtime::tieRegions
			// and its gate is finalised when the region closes.
			float sweepFromSemis = 0.0f;
			uint32_t sweepDurSamples = 0;
			float portaFromSemis = 0.0f;
			uint32_t portaDurSamples = 0;
			int tieRegion = -1;

			// C10: the track's CURRENT bank (0xB6) at note-on -- the voice resolves its
			// instrument against this bank, so a mid-sequence switch re-points it.
			uint32_t bankIndex = 0;

			// A written length of 0 (disasm Session 8 Q2: Parse turns length <= 0 into -1,
			// and UpdateChannelLength never counts -1 down to a release). Such a note has
			// no timed note-off: gateSamples starts at the render cap and is cut short only
			// when something releases it (releaseChannels). The damper, which acts only
			// on a timed note-off, does not apply to it.
			bool lengthZero = false;

			// The tick-grid gate (Session 8 Q2): the engine stores the note's length
			// in TICKS on the channel (Channel::Start 0x194048) and
			// UpdateChannelLength (0x191B54) counts it down once per sequencer tick,
			// so a note ends on the tick grid whatever the tempo did meanwhile.
			// lengthTicks is what the counter still owes. A length-0 note and a tie
			// region's voice, which the engine gives length -1, are never counted:
			// they leave lengthTicks at 0 and never enter TrackState::ticking.
			// While gateOpen the gate is not final: gateSamples holds a provisional
			// gate reaching the render cap, and every reader must treat the note as
			// still held. stopSample is the hard stop of 0xDD mode 3 (Channel::Stop);
			// UINT32_MAX = none.
			uint32_t lengthTicks = 0;
			bool gateOpen = false;
			uint32_t stopSample = UINT32_MAX;

			// Trace-only: where the note came from (command offset, tick, track mix state).
			// Filled only when a trace was requested; never read by the render.
			NoteOrigin origin;
		};

		// A 48-slot variable file with the converter's scoping: 0-31 are shared
		// across the (single) player (player-local 0-15 + global 16-31), 32-47 are
		// per track. cmpFlag/track vars live on TrackState; the shared half lives on
		// the Runtime.
		struct TrackState
		{
			bool active = false;
			bool ranAtAll = false;
			map<uint32_t, CseqCmd>::const_iterator cursor;

			uint32_t waitTicks = 0;
			bool noteWait = true;
			uint32_t program = 0;

			// Length-0 notes (Session 8 Q2). finishWait is the engine's noteFinishWait
			// (track+0x4A): set by a length-0 note while note-wait is on, it parks the
			// track until every channel it owns has stopped. channels indexes every
			// event still attached to the track (its channel list, track+0xC4), pruned
			// as they stop and emptied when the track releases them (releaseChannels).
			// ticking indexes the timed notes whose length is still counting down
			// (updateChannelLength); it is a subset of channels.
			bool finishWait = false;
			vector<size_t> channels;
			vector<size_t> ticking;

			// Per-track ADSHR envelope overrides (0xB1 hold, 0xD0 attack, 0xD1 decay,
			// 0xD2 sustain, 0xD3 release; 0xFB resets all). -1 = no override (use the
			// note's own byte). Order: attack, hold, decay, sustain, release. The
			// converter drops these (no MIDI equivalent); the player honours them.
			int envOverride[5] = { -1, -1, -1, -1, -1 };

			// Voice-allocation state (C5). trackPriority: the track's 0xC6 priority
			// (added to the player's 64). mono: 0xB2 monophonic flag (a new note
			// re-triggers the track's single voice). Both drop the converter on the
			// floor; the player uses them.
			int trackPriority = 0;
			bool mono = false;

			// C7 native mix state as LIVE per-frame curves (volume 0xC1 / expression
			// 0xD5 / pan 0xC0 / init pan 0xDC / bend 0xC4 / bend range 0xC5 / transpose
			// 0xC3), each in the engine's control-value domain. A `_t`-suffixed command
			// glides the curve from its current value to the target over the trailing
			// duration; a plain command is an instant step. Sounding voices sample these
			// each frame, so a mid-note change follows the note (the engine model) rather
			// than latching at onset. The LFO block + LPF (0xD8) extend the same struct.
			TrackTimeline timeline;

			// C8 tie (0xC8): one continuous voice across tied notes. tieOn latches the
			// flag; while a region is open, tieRegion indexes Runtime::tieRegions and
			// tieFirstKey is the base pitch each later tied note steps the region's
			// pitch curve to (newKey - firstKey), retuning the LIVE voice with no
			// re-attack. Both edges of 0xC8, a Fin, or the track end close the region.
			bool tieOn = false;
			int tieRegion = -1;
			int tieFirstKey = 60;

			// C8 sweep (0xE3): a signed pitch offset (semitones) pending for the NEXT
			// note, gliding to 0 over that note's gate. 0 = none.
			float pendingSweepSemis = 0.0f;

			// C8 portamento (0xC9 set-start+enable / 0xCE on-off / 0xCF time). A note
			// glides from the origin key (portaStartKey if set by 0xC9, else the
			// previous note's key) to its own key over a portaTime-scaled duration.
			bool portaOn = false;
			int portaStartKey = -1;   // 0xC9 one-shot origin; -1 = use lastNoteKey
			int portaTime = 0;        // 0xCF
			int lastNoteKey = -1;     // previous note's key (default glide origin)

			// C10 track features. bankIndex (0xB6) re-points the instrument lookup to
			// another CbnkRecords bank mid-sequence; velRange (0xB3) scales note-on
			// velocities (127 = identity); muted (0xDD) suppresses this track's notes
			// (time still advances). Damper (0xDF) and the LPF (0xD8) live as curves on
			// the timeline (they affect a sounding voice per frame / at note-off).
			uint32_t bankIndex = 0;
			int velRange = 127;
			bool muted = false;

			// Trace-only (0xD9 fx send A, 0xDA fx send B, 0xDB main send): the last value
			// the track commanded, -1 = never. The player has no effect bus, so the opcodes
			// stay safe-skipped; the argument is recorded for --trace and nothing else.
			int fxSendA = -1;
			int fxSendB = -1;
			int mainSend = -1;

			bool cmpFlag = true;
			int16_t vars[16] = { 0 };        // slots 32-47 (track-local)
			bool varWritten[16] = { false };

			vector<uint32_t> callStack;

			// Per-track control-flow bookkeeping. offsetVersion and condRetakes are
			// cleared by openTrack: they belong to the routine the track is running,
			// and a track can be opened on more than one. offsetVersion doubles as
			// the "already reached" set for loop detection. execs is NOT cleared:
			// the execution budget is per track across its re-opens, as the
			// exporter's is per index.
			map<uint32_t, uint64_t> offsetVersion;
			map<uint32_t, uint32_t> condRetakes;
			uint32_t execs = 0;
		};

		struct Runtime
		{
			const map<uint32_t, CseqCmd>& commands;

			double tempoBpm = kDefaultTempoBpm;
			uint32_t timebase = kDefaultTimebase;

			uint32_t defaultBankIndex = 0;   // the sequence's bound bank (0xB6 default)

			// Which track objects exist (Session 8 Q1): SeqPlayer::Setup (0x14C14C)
			// allocates a track only for each set bit, so a 0x88 to a clear bit finds no
			// track (GetPlayerTrack 0x14BE8C returns NULL) and does nothing. A track's
			// bit is cleared when it reaches Fin: a track that has ended is given back
			// and cannot be opened again for the rest of the play.
			uint32_t allocMask = 1;

			ParamCurve masterVolume;   // 0xC2, sequence-wide, live (C7)

			int16_t globalVars[32] = { 0 };      // slots 0-31 (shared)
			bool globalWritten[32] = { false };
			uint64_t vmVersion = 0;

			TrackState tracks[16];

			// C8 tie regions: one continuous voice per region, keyed to a NoteEvent by
			// index. `pitch` is the retune curve (a step per tied note, offset from the
			// region's first key). Stored on the Runtime so a Phase-B VoiceMod can point
			// at it for the whole render.
			struct TieRegion
			{
				ParamCurve pitch;
				size_t eventIndex = 0;
			};

			vector<TieRegion> tieRegions;

			vector<NoteEvent> events;
			RenderStats* stats = nullptr;
			set<uint32_t> skipped;   // safe-skipped opcodes (for the report)

			// The note-wait channel check (Session 8 Q2) needs each note's voice end while
			// the VM runs: the archive to resolve it against, the render cap that bounds
			// it, and a cache of (effective gate -> end sample) per event.
			LoadedArchive* arch = nullptr;
			uint32_t renderCap = UINT32_MAX;

			struct EndCache
			{
				uint32_t gate = UINT32_MAX;
				uint32_t end = 0;
				size_t shape = 0;   // pitch-curve segment count the end was computed against
				bool known = false;
			};

			vector<EndCache> endCache;

			// Trace-only: capture each note's NoteOrigin (and the send opcodes' arguments).
			// currentTick is the 0-based index of the sequencer tick being stepped.
			bool captureOrigin = false;
			uint64_t currentTick = 0;

			explicit Runtime(const map<uint32_t, CseqCmd>& cmds) : commands(cmds)
			{
				masterVolume.reset(127.0f);

				for (TrackState& t : tracks)
				{
					t.timeline.reset();
				}
			}

			bool anyActive() const
			{
				for (const TrackState& t : tracks)
				{
					if (t.active)
					{
						return true;
					}
				}

				return false;
			}

			int16_t readVar(int track, int32_t idx)
			{
				if (idx < 32)
				{
					return globalVars[idx];
				}

				return tracks[track].vars[idx - 32];
			}

			bool varWritten(int track, int32_t idx) const
			{
				if (idx < 32)
				{
					return globalWritten[idx];
				}

				return tracks[track].varWritten[idx - 32];
			}

			void writeVar(int track, int32_t idx, int32_t value)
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
					TrackState& t = tracks[track];

					if (t.vars[idx - 32] != v || !t.varWritten[idx - 32])
					{
						t.vars[idx - 32] = v;
						t.varWritten[idx - 32] = true;
						++vmVersion;
					}
				}
			}
		};

		// A track's mix state at `sample`, for the trace (see TrackSnapshot).
		TrackSnapshot snapshotTrack(const TrackState& t, uint32_t sample)
		{
			TrackSnapshot snap;

			snap.volume = t.timeline.volume.valueAt(sample);
			snap.expression = t.timeline.expression.valueAt(sample);
			snap.pan = t.timeline.pan.valueAt(sample);
			snap.initPan = t.timeline.initPan.valueAt(sample);
			snap.transpose = t.timeline.transpose.valueAt(sample);
			snap.bend = t.timeline.bend.valueAt(sample);
			snap.bendRange = t.timeline.bendRange.valueAt(sample);
			snap.fxSendA = t.fxSendA;
			snap.fxSendB = t.fxSendB;
			snap.mainSend = t.mainSend;

			return snap;
		}

		// One trace row from a scheduled note event plus what it resolved to. `voice` is
		// null for a dropped note; `zone` holds the facts (and the drop reason) either way.
		NoteTraceRow makeTraceRow(const NoteEvent& ev, const VoiceTrace& zone, const VoiceSpec* voice)
		{
			NoteTraceRow row;

			row.origin = ev.origin;
			row.bankIndex = ev.bankIndex;
			row.track = ev.track;
			row.startSample = ev.startSample;
			row.gateSamples = ev.gateSamples;
			row.program = ev.program;
			row.key = ev.key;
			row.velocity = ev.velocity;
			row.priority = ev.priority;
			row.mono = ev.mono;
			row.resolved = (voice != nullptr);
			row.voice = zone;
			row.sweepFromSemis = ev.sweepFromSemis;
			row.sweepDurSamples = ev.sweepDurSamples;
			row.portaFromSemis = ev.portaFromSemis;
			row.portaDurSamples = ev.portaDurSamples;
			row.tieRegion = ev.tieRegion;

			if (voice)
			{
				row.env[0] = voice->envAttack;
				row.env[1] = voice->envHold;
				row.env[2] = voice->envDecay;
				row.env[3] = voice->envSustain;
				row.env[4] = voice->envRelease;
			}

			return row;
		}

		double samplesPerTick(const Runtime& rt)
		{
			double bpm = (rt.tempoBpm > 0.0) ? rt.tempoBpm : kDefaultTempoBpm;
			uint32_t tb = (rt.timebase > 0) ? rt.timebase : kDefaultTimebase;

			// samples/tick = (native samples/sec) / (ticks/sec); ticks/sec = bpm/60 * tb.
			return static_cast<double>(kNativeRate) * 60.0 / (bpm * static_cast<double>(tb));
		}

		// Resolve a command's Suffix1-governed argument the way Cseq::Export does:
		// a Var slot reads the live VM (out-of-range -> drop), a Rnd slot stands in
		// the range midpoint (PRNG-free; stage 4 wires the real LCG), else the raw.
		int32_t resolveArg(Runtime& rt, int track, const CseqCmd& cmd, int slot, bool& drop)
		{
			int32_t raw = cmd.Args[slot];

			if (cmd.Suffix1 == SuffixType::Var)
			{
				if (raw < 0 || raw >= 48)
				{
					drop = true;
					return 0;
				}

				return rt.readVar(track, raw);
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
		uint32_t rampDurationTicks(Runtime& rt, int track, const CseqCmd& cmd)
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

				dur = rt.readVar(track, idx);
			}

			return (dur > 0) ? static_cast<uint32_t>(dur) : 0;
		}

		// Command a live track/master parameter: resolve the target (Args[0], honouring
		// a Var/Rnd prefix) and the `_t` ramp duration, convert the duration from ticks
		// to samples at the current tempo, and glide the curve there. A non-`_t` command
		// is an instant step (0 duration). A dropped Var arg leaves the curve unchanged.
		void setParam(Runtime& rt, int track, const CseqCmd& cmd, uint32_t currentSample,
			ParamCurve& curve, float lo, float hi)
		{
			bool drop = false;
			int32_t val = cmd.Args.empty() ? 0 : resolveArg(rt, track, cmd, 0, drop);

			if (drop)
			{
				return;
			}

			float target = static_cast<float>(clamp<int32_t>(val, static_cast<int32_t>(lo), static_cast<int32_t>(hi)));

			uint32_t durTicks = rampDurationTicks(rt, track, cmd);
			uint32_t durSamples = durTicks
				? static_cast<uint32_t>(static_cast<double>(durTicks) * samplesPerTick(rt) + 0.5)
				: 0;

			curve.set(currentSample, target, durSamples);

			if (rt.stats)
			{
				if (durSamples > 0)
				{
					++rt.stats->rampsApplied;

					if (durTicks > rt.stats->longestRampTicks)
					{
						rt.stats->longestRampTicks = durTicks;
					}
				}
				else
				{
					++rt.stats->instantSets;
				}
			}
		}

		// Close a track's open tie region (C8): its ONE continuous voice is released at
		// `endSample`, or cut there when `stopNow` (0xDD mode 3). Every close is a
		// release the track makes itself (releaseChannels), so the damper does not
		// hold the voice past it.
		void closeTie(Runtime& rt, TrackState& t, uint32_t endSample, bool stopNow)
		{
			if (t.tieRegion < 0)
			{
				return;
			}

			NoteEvent& ev = rt.events[rt.tieRegions[static_cast<size_t>(t.tieRegion)].eventIndex];
			ev.gateSamples = (endSample > ev.startSample) ? (endSample - ev.startSample) : 0;
			ev.gateOpen = false;

			if (stopNow && endSample < ev.stopSample)
			{
				ev.stopSample = endSample;
			}

			t.tieRegion = -1;
		}

		// Finish an open timed note where nothing will ever run its length update
		// again -- its track was ended by one of the player's own stops (the
		// channel left the track's list), or the sequencer phase ended under it.
		// The engine would keep counting the length down once per tick, so the
		// gate is the time already elapsed plus the remaining ticks at the tempo
		// now in force. The damper is not consulted: it is read on a tick, no tick
		// follows here, and nothing after this point can lift a pedal that is down
		// (a hold would last to the render cap).
		void finishOpenNote(Runtime& rt, NoteEvent& ev, uint32_t now)
		{
			uint32_t soFar = (now > ev.startSample) ? (now - ev.startSample) : 0;
			uint64_t gate = soFar
				+ static_cast<uint64_t>(static_cast<double>(ev.lengthTicks) * samplesPerTick(rt) + 0.5);

			// The same safety clamp the note arm puts on a written gate: no single
			// note may grow the bus past the render cap.
			if (static_cast<uint64_t>(ev.startSample) + gate > rt.renderCap)
			{
				gate = (rt.renderCap > ev.startSample) ? (rt.renderCap - ev.startSample) : 0;
			}

			ev.gateSamples = static_cast<uint32_t>(gate);
			ev.gateOpen = false;
		}

		// Resolve a scheduled note to its voice: the track's bank at note-on, the zone,
		// then the track's ADSHR overrides captured at note-on (order: attack, hold,
		// decay, sustain, release). Shared by the render and by the note-wait channel
		// check so both see the same voice. On a bank failure the bank's reason lands
		// in zoneTrace (when given).
		bool resolveEventVoice(LoadedArchive& arch, const NoteEvent& ev, VoiceSpec& v, VoiceTrace* zoneTrace)
		{
			DropReason bankReason = DropReason::None;
			Cbnk* bank = getBank(arch, ev.bankIndex, zoneTrace ? &bankReason : nullptr);

			if (!bank)
			{
				if (zoneTrace)
				{
					zoneTrace->reason = bankReason;
				}

				return false;
			}

			if (!resolveVoice(*bank, ev.program, ev.key, ev.velocity, v, zoneTrace))
			{
				return false;
			}

			if (ev.envOverride[0] >= 0) v.envAttack = static_cast<uint8_t>(ev.envOverride[0]);
			if (ev.envOverride[1] >= 0) v.envHold = static_cast<uint8_t>(ev.envOverride[1]);
			if (ev.envOverride[2] >= 0) v.envDecay = static_cast<uint8_t>(ev.envOverride[2]);
			if (ev.envOverride[3] >= 0) v.envSustain = static_cast<uint8_t>(ev.envOverride[3]);
			if (ev.envOverride[4] >= 0) v.envRelease = static_cast<uint8_t>(ev.envOverride[4]);

			return true;
		}

		// Which of a track's channels a release reaches.
		//   All     the engine's own release of a track's channel list: SeqTrack::Close
		//           (0x201B68: Fin, re-opening the track with 0x88), ReleaseAllChannel +
		//           FreeAllChannel (0x2E372C/0x2E3738: 0xC8 on or off, 0xB2 mono on) and
		//           SetMute mode 2 (0x191F64). Every sounding channel goes into its own
		//           release now, whatever length it has left and whatever the damper holds.
		//   Stop    SetMute mode 3 (0x191F3C, Channel::Stop): the same channels, cut at once.
		//   Untimed the player's own stops, which the engine does not have (the loop point,
		//           the exec budget, a stray return, the end of the bank): only what would
		//           otherwise never end is released (length-0 notes, the tie voice);
		//           a timed note plays out its gate.
		enum class Release { All, Stop, Untimed };

		// Release a track's channels at `sample` and empty its channel list. The tie
		// region's one voice is a channel like the rest. The engine also stops pushing
		// track volume and pan to a detached tail; here the tail keeps following them.
		void releaseChannels(Runtime& rt, TrackState& t, uint32_t sample, Release how)
		{
			closeTie(rt, t, sample, how == Release::Stop);

			for (size_t idx : t.channels)
			{
				NoteEvent& ev = rt.events[idx];

				if (how == Release::Untimed)
				{
					// The player's own stop: a timed note is not released, but the
					// channel is leaving the track's list, so nothing will ever run
					// its length update again -- finish its gate from what is known.
					// A length-0 note IS released, by the stamp below.
					if (ev.gateOpen && !ev.lengthZero)
					{
						finishOpenNote(rt, ev, sample);
					}

					if (!ev.lengthZero)
					{
						continue;
					}
				}

				// All/Stop release every channel the track owns: an open note is
				// stamped here and now, whatever length it has left and whatever the
				// damper holds (a length-0 note is open until something releases it,
				// since the tick grid never reaches it). An already-stamped note
				// keeps its stamp -- the earlier release is the shorter one.
				if (ev.gateOpen)
				{
					ev.gateSamples = (sample > ev.startSample) ? (sample - ev.startSample) : 0;
					ev.gateOpen = false;
				}

				if (how == Release::Stop && sample < ev.stopSample)
				{
					ev.stopSample = sample;
				}
			}

			t.channels.clear();
			t.ticking.clear();
		}

		// The live modulation one note's voice follows: its track's timeline and the
		// master-volume curve (pointers into the Runtime), anchored at the note's own
		// sample position, plus its sweep/portamento offsets and tie region pitch
		// curve. During the sequencer phase (channelEnd) it is built per call and used
		// within it only -- rt.tieRegions still grows there, so nothing holding these
		// pointers may survive the call. renderSequence builds it once per voice after
		// the VM has finished, when the timelines and tie regions are frozen for the
		// rest of the render, and keeps it on the PoolVoice.
		VoiceMod eventMod(const Runtime& rt, const NoteEvent& ev)
		{
			VoiceMod mod;
			mod.track = &rt.tracks[ev.track].timeline;
			mod.master = &rt.masterVolume;
			mod.noteOnSample = ev.startSample;
			mod.sweepFromSemis = ev.sweepFromSemis;
			mod.sweepDurSamples = ev.sweepDurSamples;
			mod.portaFromSemis = ev.portaFromSemis;
			mod.portaDurSamples = ev.portaDurSamples;

			if (ev.tieRegion >= 0)
			{
				mod.voicePitch = &rt.tieRegions[static_cast<size_t>(ev.tieRegion)].pitch;
			}

			return mod;
		}

		// How many ramp segments every curve a modulated voice's per-frame semitone sum
		// reads (modulatedSemis in Dsp.cpp) currently carries: the track's bend / bend
		// range / transpose / LFO block, and the event's tie retune curve. While a
		// track runs the counts only grow -- each parameter command appends one
		// segment, a tie retune appends one step -- and a re-open resets the track and
		// releases its channels, so no event of the old incarnation is checked again.
		// An equal count therefore means the curves are exactly the shape a cached end
		// was computed against; a `_t` ramp or retune added since grows the count,
		// which forces the recompute a modulated one-shot's end needs (that end
		// depends on the timeline, which the still-running sequence keeps extending).
		size_t pitchShape(const Runtime& rt, const NoteEvent& ev)
		{
			const TrackTimeline& tl = rt.tracks[ev.track].timeline;

			size_t n = tl.bend.segs.size() + tl.bendRange.segs.size() + tl.transpose.segs.size()
				+ tl.lfoDepth.segs.size() + tl.lfoRate.segs.size() + tl.lfoRange.segs.size()
				+ tl.lfoTarget.segs.size() + tl.lfoDelayMs.segs.size();

			if (ev.tieRegion >= 0 && static_cast<size_t>(ev.tieRegion) < rt.tieRegions.size())
			{
				n += rt.tieRegions[static_cast<size_t>(ev.tieRegion)].pitch.segs.size();
			}

			return n;
		}

		// The sample at which event `idx`'s channel stops for gate `gate`, as the render
		// computes it (voiceEndSample over the resolved voice, following the same live
		// pitch modulation the render applies, so a parked track waits out a modulated
		// one-shot's real retuned length). A note that does not resolve has no channel
		// and ends at its start. Cached per gate AND pitch-curve shape, because a
		// parked track re-checks every tick. `gate` is whatever the caller holds the
		// note to -- an open note's provisional gate reaches the render cap, so the
		// note reads as held exactly until the tick grid stamps it.
		uint32_t channelEnd(Runtime& rt, size_t idx, uint32_t gate)
		{
			const NoteEvent& ev = rt.events[idx];

			if (rt.endCache.size() < rt.events.size())
			{
				rt.endCache.resize(rt.events.size());
			}

			size_t shape = pitchShape(rt, ev);
			Runtime::EndCache& c = rt.endCache[idx];

			if (c.known && c.gate == gate && c.shape == shape)
			{
				return c.end;
			}

			VoiceSpec v;
			uint32_t end = ev.startSample;

			if (rt.arch && resolveEventVoice(*rt.arch, ev, v, nullptr))
			{
				VoiceMod mod = eventMod(rt, ev);

				end = voiceEndSample(v, ev.startSample, gate, rt.renderCap, &mod);
			}

			c.gate = gate;
			c.shape = shape;
			c.end = end;
			c.known = true;

			return end;
		}

		// Whether any channel the track owns is still sounding at `now` -- the engine's
		// "channel list empty?" test that holds a track in noteFinishWait (Session 8
		// Q2, ParseNextTick 0x191960). Stopped channels are pruned (nothing restarts a
		// stopped voice), except mono notes, which stay as the cut point for the
		// track's earlier voices: a mono note releases them at its note-on, as the
		// voice pool does. The open tie region's voice has no gate until the region
		// closes, so it is measured as held to the render cap: it stops only when its
		// one-shot wave runs out. What the voice pool does to a
		// note is not known yet at this point (the pool runs after the VM), so a voice
		// it later steals, or refuses outright, is counted to its natural end.
		bool trackHasChannels(Runtime& rt, TrackState& t, uint32_t now)
		{
			bool live = false;
			uint32_t laterMonoStart = UINT32_MAX;
			vector<size_t> keep;

			for (size_t k = t.channels.size(); k-- > 0;)
			{
				size_t idx = t.channels[k];
				const NoteEvent& ev = rt.events[idx];
				uint32_t gate = ev.gateSamples;

				if (t.tieRegion >= 0 && rt.tieRegions[static_cast<size_t>(t.tieRegion)].eventIndex == idx)
				{
					gate = (rt.renderCap > ev.startSample) ? (rt.renderCap - ev.startSample) : 0;
				}

				if (laterMonoStart != UINT32_MAX)
				{
					uint32_t cut = (laterMonoStart > ev.startSample) ? (laterMonoStart - ev.startSample) : 0;
					gate = (cut < gate) ? cut : gate;
				}

				bool sounding = channelEnd(rt, idx, gate) > now;
				live = live || sounding;

				// An unreleased length-0 note stays listed after its wave has run
				// out, so that the track's next release still ends its gate (it would
				// otherwise read as held to the render cap in a trace); an open timed
				// note stays listed for that and one more: the tick grid has not
				// stamped its gate yet, and it cannot be stamped once it has left
				// the list.
				if (sounding || ev.mono || ev.gateOpen)
				{
					keep.push_back(idx);
				}

				if (ev.mono)
				{
					laterMonoStart = ev.startSample;
				}
			}

			reverse(keep.begin(), keep.end());
			t.channels = std::move(keep);

			return live;
		}

		// Portamento rate anchor: time byte 48 glides at 2.841 st/s (0.352 s/semitone,
		// R^2=0.99998; console battery 2026-07-14 KEY_FLY, re-confirmed battery v2).
		constexpr double kPortaRateByte = 48.0;
		constexpr double kPortaRateStPerSec = 2.841;

		// The portamento glide DURATION for a 0xCF time byte, in samples. The glide is
		// CONSTANT-RATE and linear-in-cents, so the duration is DISTANCE-PROPORTIONAL
		// (duration = |distance| / rate). Battery v2 (2026-07-15, both agents,
		// blind-cross-verified) pinned the byte->rate law at THREE points -- byte
		// 24/48/96 = 11.49/2.84/0.713 st/s -- which is rate proportional to 1/byte^2
		// (byte^2 * rate ~= 6578, constant to +/-0.6%), NOT the earlier PROVISIONAL
		// 1/byte (which predicts 5.68/1.42 st/s at byte 24/96 -- 2x wrong). So
		// rate = 2.841 * (48/byte)^2 st/s (time-per-semitone proportional to byte^2),
		// anchored at byte 48 = 2.841 st/s and tempo-independent (a wall-clock rate).
		// The distance law and the byte-48 anchor were already confirmed; only the
		// byte->rate EXPONENT changes here. Byte 0 (portamento off) stays instant.
		uint32_t portaDurationSamples(int portaTime, float distanceSemis)
		{
			double dist = distanceSemis < 0.0f ? -static_cast<double>(distanceSemis) : static_cast<double>(distanceSemis);

			if (portaTime <= 0 || dist == 0.0)
			{
				return 0;
			}

			// rate = rate@48 * (48/byte)^2  ->  seconds/semitone = byte^2 / (rate@48 * 48^2);
			// duration = |distance| x that.
			double secPerSemi = static_cast<double>(portaTime) * static_cast<double>(portaTime)
				/ (kPortaRateStPerSec * kPortaRateByte * kPortaRateByte);
			double durSamples = dist * secPerSemi * static_cast<double>(kNativeRate);

			return static_cast<uint32_t>(durSamples + 0.5);
		}

		// The extended (0xF0) variable + comparison ops -- ported verbatim from
		// Cseq::Export's convert-time VM so [If] gates resolve exactly. All instant
		// (no time), so a track never desyncs on them.
		void execExtendedVm(Runtime& rt, int track, const CseqCmd& cmd)
		{
			uint8_t ext = cmd.Cmd;
			TrackState& t = rt.tracks[track];

			if (ext >= 0x80 && ext <= 0x8B)
			{
				int32_t idx = cmd.Args[0];

				if (idx < 0 || idx >= 48)
				{
					return;
				}

				bool drop = false;
				int32_t op = resolveArg(rt, track, cmd, 1, drop);

				if (drop)
				{
					return;
				}

				int32_t cur = rt.readVar(track, idx);

				switch (ext)
				{
					case 0x80: rt.writeVar(track, idx, op); break;
					case 0x81: rt.writeVar(track, idx, cur + op); break;
					case 0x82: rt.writeVar(track, idx, cur - op); break;
					case 0x83: rt.writeVar(track, idx, cur * op); break;
					case 0x84: if (op != 0) { rt.writeVar(track, idx, cur / op); } break;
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

						rt.writeVar(track, idx, v);
						break;
					}
					case 0x86: rt.writeVar(track, idx, op / 2); break;  // randvar -> midpoint
					case 0x87: rt.writeVar(track, idx, cur & op); break;
					case 0x88: rt.writeVar(track, idx, cur | op); break;
					case 0x89: rt.writeVar(track, idx, cur ^ op); break;
					case 0x8A: rt.writeVar(track, idx, ~static_cast<uint16_t>(op)); break;
					case 0x8B: if (op != 0) { rt.writeVar(track, idx, cur % op); } break;
					default: break;
				}
			}
			else if (ext >= 0x90 && ext <= 0x95)
			{
				int32_t idx = cmd.Args[0];

				if (idx < 0 || idx >= 48)
				{
					return;
				}

				bool drop = false;
				int32_t op = resolveArg(rt, track, cmd, 1, drop);

				if (drop)
				{
					return;
				}

				int32_t lhs = rt.readVar(track, idx);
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
					++rt.vmVersion;
				}
			}
			else
			{
				// mod2-4 / userproc: no engine effect here (stage 4), instant.
				rt.skipped.insert(0x100u | ext);
			}
		}

		// Activate a track at `offset`. The first open gives it fresh per-track state
		// (SeqTrack::InitParam); a later one keeps its parameters and resets only the
		// parse state (see below).
		// Re-opening a track closes it first (Session 8 Q1, 0x2E3804 SeqTrack::Close),
		// which releases every channel it owns at `currentSample` -- before the engine
		// looks at the new offset (0x2E3814), so also when that offset is no command.
		void openTrack(Runtime& rt, int idx, uint32_t offset, uint32_t currentSample)
		{
			TrackState& t = rt.tracks[idx];
			releaseChannels(rt, t, currentSample, Release::All);

			auto it = rt.commands.find(offset);

			if (it == rt.commands.end())
			{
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
				t = TrackState{};
				t.timeline.reset();   // fresh SeqTrack::InitParam defaults (assignment above cleared it)
				t.bankIndex = rt.defaultBankIndex;   // inherit the sequence's bank until 0xB6
			}

			t.active = true;
			t.cursor = it;
			t.waitTicks = 0;
			t.finishWait = false;
			t.callStack.clear();
			t.offsetVersion.clear();   // a new routine: nothing of it has been reached yet
			t.condRetakes.clear();
		}

		// Run one track until it blocks (sets waitTicks > 0) or ends. currentSample
		// is the frame-quantised sample position note-ons are stamped at.
		void processTrack(Runtime& rt, int track, uint32_t currentSample, uint32_t maxSamples)
		{
			TrackState& t = rt.tracks[track];

			// noteFinishWait (Session 8 Q2, ParseNextTick 0x191960): after a length-0
			// note under note-wait the track reads nothing more until every channel it
			// owns has stopped -- including earlier notes' release tails. A looped wave
			// never stops on its own, so such a track stays parked until the render cap.
			if (t.active && t.finishWait)
			{
				if (trackHasChannels(rt, t, currentSample))
				{
					return;
				}

				t.finishWait = false;
			}

			while (t.active)
			{
				if (++t.execs > kTrackExecBudget)
				{
					releaseChannels(rt, t, currentSample, Release::Untimed);
					t.active = false;
					return;
				}

				if (t.cursor == rt.commands.end())
				{
					releaseChannels(rt, t, currentSample, Release::Untimed);
					t.active = false;   // ran off the end of the bank
					return;
				}

				const uint32_t here = t.cursor->first;
				const CseqCmd& cmd = t.cursor->second;

				t.ranAtAll = true;
				t.offsetVersion[here] = rt.vmVersion;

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
					execExtendedVm(rt, track, cmd);
					++t.cursor;
					continue;
				}

				uint8_t c = cmd.Cmd;

				// Note.
				if (c < 0x80)
				{
					bool drop = false;
					int32_t len = (cmd.Args.size() > 1) ? resolveArg(rt, track, cmd, 1, drop) : 0;

					if (drop)
					{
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
					const bool lengthZero = (len == 0);

					int rawVel = cmd.Args.empty() ? 0 : cmd.Args[0];

					// C10 velocity range (0xB3): scale the note-on velocity (127 =
					// identity). The note is still gated on the RAW velocity, so a
					// velocity-0 note stays a silent-but-timed note as before.
					int velocity = clamp<int>(rawVel * t.velRange / 127, 0, 127);

					// C10 mute (0xDD): a muted track produces no notes; time still
					// advances below.
					if (!t.muted && rawVel > 0 && rawVel <= 127)
					{
						// The WRITTEN gate (len x samplesPerTick at note-on): the sweep
						// duration (0xE3 glides over it) and a tie region's provisional
						// gate. A timed note's own gate is not known yet -- the tick grid
						// stamps it when the length runs out.
						double spt = samplesPerTick(rt);
						uint64_t gate = static_cast<uint64_t>(static_cast<double>(len) * spt + 0.5);

						// Clamp the gate so a single long note cannot grow the bus past
						// the safety cap (plus a short tail).
						uint64_t capEnd = static_cast<uint64_t>(maxSamples) + 2ull * kNativeRate;

						if (static_cast<uint64_t>(currentSample) + gate > capEnd)
						{
							gate = (capEnd > currentSample) ? (capEnd - currentSample) : 0;
						}

						int key = static_cast<int>(c);

						if (t.tieOn && t.tieRegion >= 0)
						{
							// C8 tie retune: step the region's ONE voice to the new key
							// (no re-attack). The note-length still advances track time
							// below; it plays no audio role here.
							rt.tieRegions[static_cast<size_t>(t.tieRegion)].pitch.set(
								currentSample, static_cast<float>(key - t.tieFirstKey), 0);

							if (rt.stats)
							{
								++rt.stats->tieRetunes;
							}
						}
						else
						{
							NoteEvent ev;
							ev.startSample = currentSample;
							ev.gateSamples = static_cast<uint32_t>(gate);
							ev.program = t.program;
							ev.key = key;
							ev.velocity = velocity;

							for (int e = 0; e < 5; ++e)
							{
								ev.envOverride[e] = t.envOverride[e];
							}

							// The 24-voice pool inputs, latched at note-on. Volume/pan/pitch
							// are NOT latched -- the voice follows track `track`'s live
							// timeline each frame (C7), so a mid-note change reaches it.
							ev.priority = clamp<int>(64 + t.trackPriority, 0, 255);
							ev.track = track;
							ev.mono = t.mono;
							ev.bankIndex = t.bankIndex;   // C10: resolve against the current bank

							// A length-0 note sounds until released (track end, 0xC8,
							// 0xB2 on, 0xDD 2 or 3, re-open), its one-shot wave runs out,
							// or the pool stops it; until then its gate reaches the render
							// cap. A timed note is OPEN until the tick grid stamps its
							// gate (Session 8 Q2), and behaves as a held note meanwhile,
							// so it carries the same cap-reaching provisional gate while
							// its length counts down. Either way the note is not yet
							// released: the grid reaches only the timed one, everything
							// else that ends one of them goes through releaseChannels. A
							// tie region's opening note keeps the tie's own gate
							// handling (closeTie finalises it).
							if (!t.tieOn)
							{
								ev.gateOpen = true;

								if (lengthZero)
								{
									ev.lengthZero = true;
								}
								else
								{
									ev.lengthTicks = static_cast<uint32_t>(len);
									t.ticking.push_back(rt.events.size());
								}

								ev.gateSamples = (capEnd > currentSample) ? static_cast<uint32_t>(capEnd - currentSample) : 0;
							}

							t.channels.push_back(rt.events.size());

							if (rt.captureOrigin)
							{
								ev.origin.cmdOffset = here;
								ev.origin.tick = rt.currentTick;
								ev.origin.lenTicks = len;
								ev.origin.lenSource = ArgSource::Plain;

								if (cmd.Args.size() > 1)
								{
									if (cmd.Suffix1 == SuffixType::Rnd)
									{
										ev.origin.lenSource = ArgSource::Rnd;
									}
									else if (cmd.Suffix1 == SuffixType::Var)
									{
										ev.origin.lenSource = ArgSource::Var;
									}
								}

								ev.origin.track = snapshotTrack(t, currentSample);
							}

							// C8 sweep (0xE3): a pending signed pitch offset gliding to 0
							// over this note's gate.
							if (t.pendingSweepSemis != 0.0f)
							{
								ev.sweepFromSemis = t.pendingSweepSemis;
								ev.sweepDurSamples = static_cast<uint32_t>(gate);
							}

							// C8 portamento (0xC9/CE/CF): glide from the origin key (0xC9's
							// key, else the previous note's) to this note's key.
							if (t.portaOn)
							{
								int origin = (t.portaStartKey >= 0) ? t.portaStartKey : t.lastNoteKey;

								if (origin >= 0 && origin != key)
								{
									ev.portaFromSemis = static_cast<float>(origin - key);
									ev.portaDurSamples = portaDurationSamples(t.portaTime, ev.portaFromSemis);
								}
							}

							// C8 tie OPEN: this note starts a continuous voice; later tied
							// notes retune it. Its gate is finalised when the region closes.
							if (t.tieOn)
							{
								Runtime::TieRegion region;
								region.pitch.reset(0.0f);
								region.eventIndex = rt.events.size();
								rt.tieRegions.push_back(region);
								t.tieRegion = static_cast<int>(rt.tieRegions.size() - 1);
								t.tieFirstKey = key;
								ev.tieRegion = t.tieRegion;

								if (rt.stats)
								{
									++rt.stats->tieVoices;
								}
							}

							rt.events.push_back(ev);

							if (rt.stats)
							{
								++rt.stats->notesFired;
							}
						}

						// Sweep is consumed by the note; 0xC9's one-shot origin too; the
						// previous-key origin for the next portamento is this note's key.
						t.pendingSweepSemis = 0.0f;
						t.portaStartKey = -1;
						t.lastNoteKey = key;
					}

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
					int32_t wait = cmd.Args.empty() ? 0 : resolveArg(rt, track, cmd, 0, drop);

					++t.cursor;

					if (drop)
					{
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

				// Program change.
				if (c == 0x81)
				{
					bool drop = false;
					int32_t prog = cmd.Args.empty() ? 0 : resolveArg(rt, track, cmd, 0, drop);

					if (!drop && prog >= 0)
					{
						t.program = static_cast<uint32_t>(prog);
					}

					++t.cursor;
					continue;
				}

				// OpenTrack.
				if (c == 0x88)
				{
					// The OpenTrack arm (0x2E37E4) returns without effect when the target
					// track was never allocated (its mask bit is clear, or N > 15) and when
					// a track opens itself (0x2E37FC cmp r5, r8).
					if (cmd.Args.size() >= 2 && cmd.Args[0] >= 0 && cmd.Args[0] < 16
						&& (rt.allocMask & (1u << cmd.Args[0])) != 0 && cmd.Args[0] != track)
					{
						openTrack(rt, cmd.Args[0], static_cast<uint32_t>(cmd.Args[1]), currentSample);
					}

					++t.cursor;
					continue;
				}

				// Jump.
				if (c == 0x89)
				{
					uint32_t target = static_cast<uint32_t>(cmd.Args.empty() ? 0 : cmd.Args[0]);
					auto n = rt.commands.find(target);

					if (n == rt.commands.end())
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
						bool stateChanged = (rt.vmVersion != t.offsetVersion[target]);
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
						if (rt.stats)
						{
							rt.stats->loopDetected = true;
						}

						releaseChannels(rt, t, currentSample, Release::Untimed);
						t.active = false;
						return;
					}

					t.cursor = n;   // forward goto into new code
					continue;
				}

				// Call.
				if (c == 0x8A)
				{
					uint32_t target = static_cast<uint32_t>(cmd.Args.empty() ? 0 : cmd.Args[0]);
					auto n = rt.commands.find(target);

					if (n == rt.commands.end())
					{
						++t.cursor;
						continue;
					}

					auto ret = t.cursor;
					++ret;

					if (ret != rt.commands.end())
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

						auto n = rt.commands.find(retOff);

						if (n != rt.commands.end())
						{
							t.cursor = n;
							continue;
						}
					}

					releaseChannels(rt, t, currentSample, Release::Untimed);
					t.active = false;   // stray Return: end track (as Cseq::Export does)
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
					releaseChannels(rt, t, currentSample, Release::All);
					t.active = false;
					rt.allocMask &= ~(1u << track);
					return;
				}

				// Timebase.
				if (c == 0xB0)
				{
					bool drop = false;
					int32_t tb = cmd.Args.empty() ? 0 : resolveArg(rt, track, cmd, 0, drop);

					if (!drop && tb > 0)
					{
						rt.timebase = static_cast<uint32_t>(tb);
					}

					++t.cursor;
					continue;
				}

				// Tempo.
				if (c == 0xE1)
				{
					bool drop = false;
					int32_t bpm = cmd.Args.empty() ? 0 : resolveArg(rt, track, cmd, 0, drop);

					if (!drop && bpm > 0)
					{
						rt.tempoBpm = static_cast<double>(bpm);
					}

					++t.cursor;
					continue;
				}

				// Note-wait toggle.
				if (c == 0xC7)
				{
					bool drop = false;
					int32_t v = cmd.Args.empty() ? 0 : resolveArg(rt, track, cmd, 0, drop);

					if (!drop)
					{
						t.noteWait = (v != 0);
					}

					++t.cursor;
					continue;
				}

				// AllocTrack mask -- consumed and ignored. An INFO-started sound takes its
				// mask from the INFO record (Runtime::allocMask); the engine reads a 0xFE
				// only when a sound is started from a label, and Parse ignores one met
				// mid-stream (Session 4).
				if (c == 0xFE)
				{
					++t.cursor;
					continue;
				}

				// Per-track ADSHR envelope overrides (C4). 0xB1 hold, 0xD0 attack,
				// 0xD1 decay, 0xD2 sustain, 0xD3 release: latch the resolved value
				// (plain / Var / Rnd) into the track override slot so the next note
				// uses it instead of its own byte. 0xFB resets all overrides. The
				// value is an engine ADSHR byte (0..127); clamp defensively.
				if (c == 0xB1 || c == 0xD0 || c == 0xD1 || c == 0xD2 || c == 0xD3)
				{
					bool drop = false;
					int32_t val = cmd.Args.empty() ? 0 : resolveArg(rt, track, cmd, 0, drop);

					if (!drop)
					{
						int slot = (c == 0xD0) ? 0 : (c == 0xB1) ? 1 : (c == 0xD1) ? 2 : (c == 0xD2) ? 3 : 4;
						t.envOverride[slot] = clamp<int32_t>(val, 0, 127);
					}

					++t.cursor;
					continue;
				}

				// Envelope reset: back to the note's own ADSHR bytes.
				if (c == 0xFB)
				{
					for (int e = 0; e < 5; ++e)
					{
						t.envOverride[e] = -1;
					}

					++t.cursor;
					continue;
				}

				// Voice-steal priority (C5): the track's priority, added to the
				// player's 64 at note-on. The converter drops this; the player's pool
				// uses it to decide which voices to steal.
				if (c == 0xC6)
				{
					bool drop = false;
					int32_t val = cmd.Args.empty() ? 0 : resolveArg(rt, track, cmd, 0, drop);

					if (!drop)
					{
						t.trackPriority = clamp<int32_t>(val, 0, 255);
					}

					++t.cursor;
					continue;
				}

				// Mono/poly (C5): a per-track voice-allocation flag MIDI cannot carry
				// (the converter demotes it to a notice). Nonzero = mono: a new note on
				// the track re-triggers its single voice (the previous note releases at
				// the new note-on). Turning it off leaves sounding voices alone; turning
				// it on releases them all.
				if (c == 0xB2)
				{
					bool drop = false;
					int32_t val = cmd.Args.empty() ? 0 : resolveArg(rt, track, cmd, 0, drop);

					if (!drop)
					{
						t.mono = (val != 0);

						// Mono ON runs ReleaseAllChannel + FreeAllChannel (Session 8 Q2,
						// 0x2E372C/0x2E3738): every channel is released and leaves the
						// track's list.
						if (t.mono)
						{
							releaseChannels(rt, t, currentSample, Release::All);
						}
					}

					++t.cursor;
					continue;
				}

				// Tie on/off (C8, 0xC8). Both edges release the sounding voice on
				// hardware, so either edge closes an open region; a nonzero value arms
				// the next note to start one continuous voice.
				if (c == 0xC8)
				{
					bool drop = false;
					int32_t v = cmd.Args.empty() ? 0 : resolveArg(rt, track, cmd, 0, drop);

					if (!drop)
					{
						// Both edges run ReleaseAllChannel + FreeAllChannel (Session 8
						// Q2): every channel is released and leaves the list.
						releaseChannels(rt, t, currentSample, Release::All);
						t.tieOn = (v != 0);
					}

					++t.cursor;
					continue;
				}

				// Sweep pitch (C8, 0xE3): a signed intra-note ramp in 1/64-semitone
				// units, pending for the next note (glides from the offset to nominal).
				if (c == 0xE3)
				{
					bool drop = false;
					int32_t v = cmd.Args.empty() ? 0 : resolveArg(rt, track, cmd, 0, drop);

					if (!drop)
					{
						t.pendingSweepSemis = static_cast<float>(v) / 64.0f;
					}

					++t.cursor;
					continue;
				}

				// Portamento (C8). 0xC9 sets the glide start key AND enables; 0xCE
				// toggles on/off; 0xCF sets the glide time.
				if (c == 0xC9)
				{
					bool drop = false;
					int32_t v = cmd.Args.empty() ? 0 : resolveArg(rt, track, cmd, 0, drop);

					if (!drop)
					{
						t.portaStartKey = clamp<int32_t>(v, 0, 127);
						t.portaOn = true;
					}

					++t.cursor;
					continue;
				}

				if (c == 0xCE)
				{
					bool drop = false;
					int32_t v = cmd.Args.empty() ? 0 : resolveArg(rt, track, cmd, 0, drop);

					if (!drop)
					{
						t.portaOn = (v != 0);
					}

					++t.cursor;
					continue;
				}

				if (c == 0xCF)
				{
					bool drop = false;
					int32_t v = cmd.Args.empty() ? 0 : resolveArg(rt, track, cmd, 0, drop);

					// The whole byte counts. On the console a glide at byte 200 took
					// 2.48 times as long as the same glide at byte 127 (30.54 s against
					// 12.31 s for five semitones; battery v6, B1), which is (200/127)^2:
					// the 1/byte^2 law carries on past 127, with no clamp and no 7-bit
					// mask. A Var or Rnd value is held to the byte's range.
					if (!drop)
					{
						t.portaTime = clamp<int32_t>(v, 0, 255);
					}

					++t.cursor;
					continue;
				}

				// The persistent track LFO (C9): ONE parameter block, retargetable. 0xCA
				// depth / 0xCB rate / 0xCD range / 0xCC target (0 pitch, 1 volume, 2 pan)
				// each latch (or `_t`-glide) their own curve; the block persists across a
				// target switch, so a value commanded on any target survives it -- exactly
				// the converter's wire/shadow model, but trivially, since the player keeps
				// the values. Applied per frame in renderVoice; pitch cents = depth x range x 100/128.
				if (c == 0xCA || c == 0xCB || c == 0xCC || c == 0xCD)
				{
					ParamCurve& curve =
						(c == 0xCA) ? t.timeline.lfoDepth :
						(c == 0xCB) ? t.timeline.lfoRate :
						(c == 0xCD) ? t.timeline.lfoRange : t.timeline.lfoTarget;

					setParam(rt, track, cmd, currentSample, curve, 0, 127);

					if (rt.stats) { ++rt.stats->lfoCommands; }

					++t.cursor;
					continue;
				}

				// Mod delay (0xE0): time from note-on before the LFO engages, in 5 ms
				// units (NW4R lfoParam.delay = arg * 5 ms). Stored as ms.
				if (c == 0xE0)
				{
					bool drop = false;
					int32_t v = cmd.Args.empty() ? 0 : resolveArg(rt, track, cmd, 0, drop);

					if (!drop)
					{
						int32_t ms = (v > 0 ? v : 0) * 5;
						t.timeline.lfoDelayMs.set(currentSample, static_cast<float>(ms), 0);

						if (rt.stats) { ++rt.stats->lfoCommands; }
					}

					++t.cursor;
					continue;
				}

				// C10 track features. Bank switch (0xB6): re-point the track's instrument
				// lookup to another CbnkRecords bank; captured per note at note-on.
				if (c == 0xB6)
				{
					bool drop = false;
					int32_t v = cmd.Args.empty() ? 0 : resolveArg(rt, track, cmd, 0, drop);

					if (!drop && v >= 0)
					{
						t.bankIndex = static_cast<uint32_t>(v);

						if (rt.stats) { ++rt.stats->bankSwitches; }
					}

					++t.cursor;
					continue;
				}

				// Velocity range (0xB3): scale note-on velocities (127 = identity).
				if (c == 0xB3)
				{
					bool drop = false;
					int32_t v = cmd.Args.empty() ? 0 : resolveArg(rt, track, cmd, 0, drop);

					if (!drop)
					{
						t.velRange = clamp<int32_t>(v, 0, 127);
					}

					++t.cursor;
					continue;
				}

				// Track mute (0xDD), SeqTrack::SetMute 0x191EF8 (Session 8 Q4). The mode
				// is the argument's low byte: 0 unmutes; 1 mutes and leaves sounding notes
				// alone; 2 mutes and releases every channel the track owns; 3 mutes and
				// stops them at once; 4 and above do nothing. A muted track skips its
				// note-ons and keeps its timing.
				if (c == 0xDD)
				{
					bool drop = false;
					int32_t v = cmd.Args.empty() ? 0 : resolveArg(rt, track, cmd, 0, drop);

					if (!drop)
					{
						int mode = v & 0xFF;

						if (mode == 0)
						{
							t.muted = false;
						}
						else if (mode <= 3)
						{
							if (mode >= 2)
							{
								releaseChannels(rt, t, currentSample, (mode == 3) ? Release::Stop : Release::All);
							}

							t.muted = true;
						}
					}

					++t.cursor;
					continue;
				}

				// LPF cutoff (0xD8) + damper (0xDF): live curves. The LPF cuts a sounding
				// voice per frame; the damper defers a note's release while it is down.
				if (c == 0xD8) { setParam(rt, track, cmd, currentSample, t.timeline.lpfCutoff, 0, 127); ++t.cursor; continue; }
				if (c == 0xDF) { setParam(rt, track, cmd, currentSample, t.timeline.damper,    0, 127); ++t.cursor; continue; }

				// Biquad type / value (0xB4 / 0xB5): a general voice biquad. The disasm
				// doc records no filter topology, so these fold into the same LPF path
				// (0xB5 as an added cut) and are FLAGGED -- the exact type mapping is a
				// console-capture item. Tracked so they are audible, not dropped.
				if (c == 0xB5) { setParam(rt, track, cmd, currentSample, t.timeline.lpfCutoff, 0, 127); ++t.cursor; continue; }
				if (c == 0xB4) { ++t.cursor; continue; }   // biquad type select (flagged; no distinct topology modelled)

				// Native volume / pan / pitch (C7), as LIVE curves. A `_t` suffix glides
				// the parameter from its current value to the target over the trailing
				// duration (ticks -> samples at the current tempo); a plain command is an
				// instant step. Sounding voices sample these each frame.
				if (c == 0xC1) { setParam(rt, track, cmd, currentSample, t.timeline.volume,     0, 127); ++t.cursor; continue; }
				if (c == 0xC2) { setParam(rt, track, cmd, currentSample, rt.masterVolume,       0, 127); ++t.cursor; continue; }
				if (c == 0xD5) { setParam(rt, track, cmd, currentSample, t.timeline.expression, 0, 127); ++t.cursor; continue; }
				if (c == 0xC0) { setParam(rt, track, cmd, currentSample, t.timeline.pan,        0, 127); ++t.cursor; continue; }
				if (c == 0xDC) { setParam(rt, track, cmd, currentSample, t.timeline.initPan,    0, 127); ++t.cursor; continue; }
				if (c == 0xC4) { setParam(rt, track, cmd, currentSample, t.timeline.bend,    -128, 127); ++t.cursor; continue; }
				if (c == 0xC5) { setParam(rt, track, cmd, currentSample, t.timeline.bendRange,   0, 127); ++t.cursor; continue; }
				if (c == 0xC3) { setParam(rt, track, cmd, currentSample, t.timeline.transpose, -64,  63); ++t.cursor; continue; }

				// FX send A/B and main send (0xD9/0xDA/0xDB): recorded for --trace only,
				// then safe-skipped below exactly as before -- the player has no effect bus.
				if (rt.captureOrigin && (c == 0xD9 || c == 0xDA || c == 0xDB) && !cmd.Args.empty())
				{
					bool drop = false;
					int32_t sent = resolveArg(rt, track, cmd, 0, drop);

					if (!drop)
					{
						int& slot = (c == 0xD9) ? t.fxSendA : (c == 0xDA) ? t.fxSendB : t.mainSend;
						slot = sent;
					}
				}

				// Everything else is a parameter/effect command that does NOT bear
				// time (LFO, fx sends, tie, sweep, portamento, ...). Safe-skip it so the
				// cursor never desyncs; native rendering of these is C8+.
				rt.skipped.insert(c);
				++t.cursor;
			}
		}

		// UpdateChannelLength (Session 8 Q2, 0x191B54): once per sequencer tick, for
		// every channel on the track's list, the engine counts a positive length down
		// and notes the channel off when it reaches 0 -- so a note of length N armed
		// during tick T is released by the length update of tick T+N, before that
		// tick's commands are parsed, and whatever the tempo did meanwhile (the
		// length is in TICKS, not samples). The stamp is the note-off position:
		// gateSamples = the tick grid's sample minus the note-on sample. A length-0
		// note and a tie region's voice carry the engine's -1 and are never released
		// here; while the damper is down (0xDF >= 64) a spent counter stays at 0 and
		// the note goes out on the first later tick that finds the pedal up.
		void updateChannelLength(Runtime& rt, TrackState& t, uint32_t currentSample)
		{
			if (t.ticking.empty())
			{
				return;
			}

			bool damperDown = t.timeline.damper.valueAt(currentSample) >= 64.0f;
			size_t kept = 0;

			// Only the notes still counting are visited (t.ticking), not the whole
			// channel list, which also holds every note in its release tail.
			for (size_t idx : t.ticking)
			{
				NoteEvent& ev = rt.events[idx];

				if (ev.lengthTicks > 0)
				{
					--ev.lengthTicks;
				}

				if (ev.lengthTicks == 0 && !damperDown)
				{
					ev.gateSamples = (currentSample > ev.startSample) ? (currentSample - ev.startSample) : 0;
					ev.gateOpen = false;
				}
				else
				{
					t.ticking[kept++] = idx;
				}
			}

			t.ticking.resize(kept);
		}

		void stepOneTick(Runtime& rt, uint32_t currentSample, uint32_t maxSamples)
		{
			// The engine's player loop (0x193508): the tracks in index order, each
			// UpdateChannelLength FIRST and ParseNextTick second. The length update
			// reads nothing the track parses, so a waiting, parked (finishWait) or
			// muted track still gets it.
			for (int t = 0; t < 16; ++t)
			{
				if (!rt.tracks[t].active)
				{
					continue;
				}

				updateChannelLength(rt, rt.tracks[t], currentSample);

				if (rt.tracks[t].waitTicks > 0)
				{
					--rt.tracks[t].waitTicks;
				}

				if (rt.tracks[t].waitTicks == 0)
				{
					processTrack(rt, t, currentSample, maxSamples);
				}
			}
		}
	}

	void allocateVoicePool(vector<PoolVoice>& voices, uint32_t capSample, RenderStats& stats)
	{
		// A single pool of 24 voices (byte-confirmed three ways in the disasm). A slot
		// holds an index into `voices` (-1 = free). Released voices (note-off passed)
		// drop to the release priority so they are stolen before any held note.
		constexpr int kVoicePool = 24;
		constexpr int kReleasePriority = 1;

		int slots[kVoicePool];

		for (int s = 0; s < kVoicePool; ++s)
		{
			slots[s] = -1;
		}

		// The current priority of a slot's voice at time t: a voice whose note-off has
		// passed is releasing, and drops to the release priority.
		auto slotPriority = [&](int vi, uint32_t t) -> int
		{
			const PoolVoice& p = voices[static_cast<size_t>(vi)];

			if (p.start + p.gate <= t)
			{
				return kReleasePriority;
			}

			return p.priority;
		};

		for (size_t i = 0; i < voices.size(); ++i)
		{
			PoolVoice& cur = voices[i];
			uint32_t t = cur.start;

			// 1. Reclaim voices that fell silent at or before this note-on.
			for (int s = 0; s < kVoicePool; ++s)
			{
				if (slots[s] >= 0 && voices[static_cast<size_t>(slots[s])].effectiveEnd() <= t)
				{
					slots[s] = -1;
				}
			}

			// 2. Mono: the track's previous voice releases at this note-on. Shorten its
			// gate to end here so it drops into release, then reclaim its slot if that
			// release finishes by now.
			if (cur.mono)
			{
				for (int s = 0; s < kVoicePool; ++s)
				{
					if (slots[s] < 0)
					{
						continue;
					}

					PoolVoice& prev = voices[static_cast<size_t>(slots[s])];

					// A voice with a stop still ahead of it (0xDD mode 3 later in the
					// sequence) is sounding now and is re-triggered like any other;
					// only the stop itself, when it comes, ends it sooner.
					if (prev.track == cur.track && (prev.stopAt == UINT32_MAX || prev.stopAt > t))
					{
						uint32_t newGate = (t > prev.start) ? (t - prev.start) : 0;

						if (newGate < prev.gate)
						{
							prev.gate = newGate;
							// Recomputed with the voice's own riding modulation (the
							// VoiceMod carried on the PoolVoice), like the original
							// naturalEnd, so the shortened tail is the modulated one.
							prev.naturalEnd = voiceEndSample(prev.v, prev.start, newGate, capSample, &prev.mod);
							++stats.monoRetriggers;

							if (prev.effectiveEnd() <= t)
							{
								slots[s] = -1;
							}
						}
					}
				}
			}

			// 3. Find a free slot.
			int chosen = -1;

			for (int s = 0; s < kVoicePool; ++s)
			{
				if (slots[s] < 0)
				{
					chosen = s;
					break;
				}
			}

			// 4. Pool full: find the front (lowest current priority; among a tie, the
			// oldest = lowest allocation index, since events are start-ordered -- this
			// is the deterministic FIFO-within-priority tie-break, flagged for Net-B).
			if (chosen < 0)
			{
				int frontSlot = -1;
				int frontPrio = 0;
				int frontIdx = 0;

				for (int s = 0; s < kVoicePool; ++s)
				{
					int vi = slots[s];
					int prio = slotPriority(vi, t);

					if (frontSlot < 0 || prio < frontPrio || (prio == frontPrio && vi < frontIdx))
					{
						frontSlot = s;
						frontPrio = prio;
						frontIdx = vi;
					}
				}

				// Refuse if the front outranks the requester (the NW4R bgt -> NULL guard,
				// verbatim): the note silently does not sound.
				if (frontPrio > cur.priority)
				{
					cur.sounds = false;
					++stats.notesRefused;
					continue;
				}

				// Steal the front: force-stop it here and take its slot. Every steal
				// truncates a render -- a still-held note is cut audibly, a releasing
				// one loses (largely inaudible) tail. Count both; the report notes how
				// many were still held.
				PoolVoice& victim = voices[static_cast<size_t>(slots[frontSlot])];

				++stats.voicesStolen;

				if (victim.start + victim.gate > t)
				{
					++stats.voicesStolenHeld;
				}

				victim.stopAt = t;
				slots[frontSlot] = -1;
				chosen = frontSlot;
			}

			slots[chosen] = static_cast<int>(i);

			// Peak concurrency (occupied slots after this allocation).
			uint32_t occupied = 0;

			for (int s = 0; s < kVoicePool; ++s)
			{
				if (slots[s] >= 0)
				{
					++occupied;
				}
			}

			if (occupied > stats.maxConcurrent)
			{
				stats.maxConcurrent = occupied;
			}
		}
	}

	bool renderSequence(LoadedArchive& arch, StereoBus& bus, uint32_t maxSeconds, RenderStats& stats,
		SequenceTrace* trace)
	{
		if (!arch.seq)
		{
			return false;
		}

		Runtime rt(arch.seq->Commands);
		rt.stats = &stats;
		rt.captureOrigin = (trace != nullptr);
		rt.defaultBankIndex = arch.bankIndex;   // C10: the bank 0xB6 switches away from

		// The INFO allocateTrackFlags word. Track 0 is always kept: the sequence starts
		// by opening track 0, and eShop SDK 11.2 forces bit 0 on (0x2DB76C orr r1, #1);
		// the older MiiPlaza SDK would leave such a sound silent. No corpus sound has a
		// mask without bit 0, so the choice changes no render.
		rt.allocMask = arch.allocMask | 1u;

		// Start the conductor track at the entry's start offset (fall back to the
		// top if it is not a command boundary, as Cseq::Export does).
		auto start = rt.commands.find(arch.startOffset);

		if (start == rt.commands.end())
		{
			start = rt.commands.begin();
		}

		if (start == rt.commands.end())
		{
			// An empty sequence: nothing to render, but not an error.
			stats.tempoBpm = rt.tempoBpm;
			stats.timebase = rt.timebase;
			return true;
		}

		rt.tracks[0].active = true;
		rt.tracks[0].cursor = start;
		rt.tracks[0].bankIndex = arch.bankIndex;

		const uint32_t maxSamples = maxSeconds * kNativeRate;

		// A hard cap bounds each voice's envelope release tail (a release byte 0 is a
		// 9.4-minute tail) so the bus cannot grow unbounded past the render window.
		// The VM needs it too: the note-wait channel check computes voice ends.
		const uint32_t renderCap = maxSamples + 2u * kNativeRate;

		rt.arch = &arch;
		rt.renderCap = renderCap;

		// Phase A: run the concurrent tick VM to produce note events.
		//
		// The tick clock is the engine family's UpdateTick: it carries the time left
		// until the next tick, runs every tick that falls inside the frame, and
		// re-reads the tempo after each one, so a tempo command takes effect within
		// the frame it lands in. The first tick runs in the first frame.
		//
		// Console-measured (battery v3 track A through the DSP tap, 2026-11-26): given
		// the phase that play started with (0.03 of a tick), this rule reproduces the
		// start frame of all 48 notes and which one-tick notes the console starts
		// silent. The console's phase at the start of a play is not constant (about
		// 0.1 of a tick on another capture), so the zero used here is the nominal
		// case, and with it 45 of the 48 land on the console's frame. The rule this
		// replaces (add the frame's ticks at the frame's tempo, take the whole part,
		// apply a tempo change from the next frame) put 40 there, and no variant
		// that defers the tempo change did better than 42 at any phase.
		const double frameSeconds = static_cast<double>(kFrameSamples) / static_cast<double>(kNativeRate);

		auto ticksPerSecond = [&rt]()
		{
			return (rt.tempoBpm > 0.0 ? rt.tempoBpm : kDefaultTempoBpm) / 60.0
				* static_cast<double>(rt.timebase > 0 ? rt.timebase : kDefaultTimebase);
		};

		uint64_t frame = 0;
		double ticksToNext = 0.0;     // ticks left until the next tick is due
		uint64_t totalTicks = 0;
		uint32_t lastTickSample = 0;

		while (rt.anyActive() && frame * kFrameSamples < maxSamples)
		{
			uint32_t currentSample = static_cast<uint32_t>(frame * kFrameSamples);

			double rest = frameSeconds;
			double next = ticksToNext / ticksPerSecond();

			while (next < rest && rt.anyActive())
			{
				rest -= next;

				rt.currentTick = totalTicks;
				lastTickSample = currentSample;
				stepOneTick(rt, currentSample, maxSamples);
				++totalTicks;

				next = 1.0 / ticksPerSecond();
			}

			// Negative only when the last track ended inside this frame (the inner
			// loop left early); nothing reads it then, but keep what it says true.
			ticksToNext = std::max(0.0, (next - rest) * ticksPerSecond());

			++frame;
		}

		if (rt.anyActive() && frame * kFrameSamples >= maxSamples)
		{
			stats.cappedByMaxSeconds = true;
		}

		// A timed note can still be open here: its track was ended by one of the
		// player's own stops (Release::Untimed, which finishes those it still
		// lists), or the phase ended while its track was still running (every
		// track inactive is covered by that track's own end; the --max-seconds
		// cap is not). Nothing will run the length update again, so finish the
		// gate from what is known rather than leaving the note held to the cap.
		// An unreleased length-0 note keeps its cap-reaching gate (the engine
		// never releases it by length); so does an unclosed tie voice, whose
		// gate belongs to the tie.
		for (NoteEvent& ev : rt.events)
		{
			if (ev.gateOpen && !ev.lengthZero)
			{
				finishOpenNote(rt, ev, lastTickSample);
			}
		}

		// Phase B: resolve each note to a voice, run the 24-voice priority pool over
		// the note-ons in time order (they are pushed in non-decreasing startSample),
		// then render the surviving voices, each bounded by renderCap.
		vector<PoolVoice> voices;
		voices.reserve(rt.events.size());

		for (const NoteEvent& ev : rt.events)
		{
			VoiceSpec v;

			// Diagnostics only (--trace): the zone facts and the drop reason, filled through
			// optional out-parameters; null in a normal render, which never reads them.
			VoiceTrace zoneTrace;

			// C10: resolve against the track's CURRENT bank (a 0xB6 switch may have
			// re-pointed it), built + cached on demand; then the track's ADSHR overrides
			// (captured at note-on) on top of the note's own envelope bytes.
			if (!resolveEventVoice(arch, ev, v, trace ? &zoneTrace : nullptr))
			{
				++stats.notesDropped;

				if (trace)
				{
					trace->notes.push_back(makeTraceRow(ev, zoneTrace, nullptr));
				}

				continue;
			}

			// A trace stops here: the note resolved to a voice. It leaves `voices` empty, so
			// the pool and the mixer below run over nothing and `bus` stays silent.
			if (trace)
			{
				trace->notes.push_back(makeTraceRow(ev, zoneTrace, &v));
				continue;
			}

			// The per-sound INFO volume byte: the archive-static attenuation the sound
			// designer set on this sequence (retail archives almost never ship 127).
			// A plain linear ratio vol/127 -- bytes ABOVE 127 exist in the wild
			// (140/150), unrepresentable by the 128-entry decibel table, so the law is
			// linear-with-boost. Folded into the static per-voice gain, upstream of
			// the clamp, exactly where hardware applies its sound-level gain. Omitting
			// this ran the bus hot: the diagnosed eShop clamp-clipping bass distortion
			// (this byte is worth -2.0 dB there). Flagged for the Net-B capture:
			// BGM_MAIN_Mii_Only_One (byte 64) directly calibrates the linear law.
			float seqGain = static_cast<float>(arch.seqVolume) / 127.0f;
			v.gainL *= seqGain;
			v.gainR *= seqGain;

			// C7: volume/pan/pitch are NOT folded here -- the voice follows its track's
			// live timeline per frame in renderVoice (see the VoiceMod in the render
			// loop). The VoiceSpec keeps only the note's static base (velocity x zone
			// volume, note pan, key/root/tune step).

			// The note-off position the tick grid stamped (a damper that held the
			// note is already folded into the stamp; a length-0 note carries its
			// cap-reaching gate until something released it).
			uint32_t gate = ev.gateSamples;

			PoolVoice p;
			p.v = v;
			p.start = ev.startSample;
			p.gate = gate;
			p.mod = eventMod(rt, ev);
			p.naturalEnd = voiceEndSample(v, ev.startSample, gate, renderCap, &p.mod);
			p.priority = ev.priority;
			p.track = ev.track;
			p.mono = ev.mono;
			p.stopAt = ev.stopSample;   // 0xDD mode 3; the pool may still steal it earlier

			voices.push_back(p);
		}

		allocateVoicePool(voices, renderCap, stats);

		// Render the surviving voices in event order (deterministic accumulation),
		// each through the VoiceMod built above: the sequencer phase is over, so the
		// timeline and tie-region pointers in it are stable to the end of the render.
		for (const PoolVoice& p : voices)
		{
			if (!p.sounds)
			{
				continue;
			}

			renderVoice(bus, p.v, p.start, p.gate, (p.stopAt < renderCap) ? p.stopAt : renderCap, &p.mod);
		}

		// Stats.
		for (const TrackState& t : rt.tracks)
		{
			if (t.ranAtAll)
			{
				++stats.tracksOpened;
			}
		}

		stats.tickLength = totalTicks;
		stats.nativeSamples = bus.frames();
		stats.tempoBpm = rt.tempoBpm;
		stats.timebase = rt.timebase;
		stats.skippedOps.assign(rt.skipped.begin(), rt.skipped.end());

		return true;
	}
}
