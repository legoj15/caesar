#include "CaesarPlay.hpp"

#include "Csar.hpp"
#include "Cseq.hpp"
#include "SeqVm.hpp"
#include "VoiceModel.hpp"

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

			// C10: the CbnkRecords index of the bank the track's CURRENT slot (0xB6)
			// names at note-on -- the voice resolves its instrument against this bank,
			// so a mid-sequence switch re-points it. CsarCseq::NoBankSlot when the slot
			// is past the sound's slot count or empty: the engine's note-on finds no
			// bank there and drops the note.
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

			// The tick a release stamped the gate at (releaseChannels, closeTie): for
			// the converter's voice model, which needs the release on the tick grid,
			// where several ticks can share one frame sample. Never read by the render.
			uint64_t releaseTick = 0;

			// Trace-only: where the note came from (command offset, tick, track mix state).
			// Filled only when a trace was requested; never read by the render.
			NoteOrigin origin;
		};

		// What a track's commands have done to its sound. Which command runs when
		// (the read position, waits, note-wait, the call stack, the compare flag and
		// variables) is the sequencing VM's (SeqVm); this is the rest.
		struct TrackState
		{
			uint32_t program = 0;

			// Length-0 notes (Session 8 Q2). channels indexes every event still
			// attached to the track (its channel list, track+0xC4), pruned as they
			// stop and emptied when the track releases them (releaseChannels); a
			// track parked in the engine's noteFinishWait waits for it to empty
			// (trackHasChannels). ticking indexes the timed notes whose length is
			// still counting down (updateChannelLength); it is a subset of channels.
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

			// C10 track features. bankSlot (0xB6) re-points the instrument lookup to
			// another of the sound's own bank slots mid-sequence (0 = the primary bank,
			// SeqTrack::InitParam; the raw `arg & 0xFF`, resolved against the slot list
			// only at note-on); velRange (0xB3) scales note-on velocities (127 =
			// identity); muted (0xDD) suppresses this track's notes (time still
			// advances). Damper (0xDF) and the LPF (0xD8) live as curves on the
			// timeline (they affect a sounding voice per frame / at note-off).
			uint32_t bankSlot = 0;
			int velRange = 127;
			bool muted = false;

			// Trace-only (0xD9 fx send A, 0xDA fx send B, 0xDB main send): the last value
			// the track commanded, -1 = never. The player has no effect bus, so the opcodes
			// stay safe-skipped; the argument is recorded for --trace and nothing else.
			int fxSendA = -1;
			int fxSendB = -1;
			int mainSend = -1;
		};

		struct Runtime
		{
			double tempoBpm = kDefaultTempoBpm;
			uint32_t timebase = kDefaultTimebase;

			// The sound's bank slots (CbnkRecords indices, CsarCseq::NoBankSlot for an
			// empty one): what a track's bankSlot indexes at note-on.
			vector<uint32_t> bankSlots;

			ParamCurve masterVolume;   // 0xC2, sequence-wide, live (C7)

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

			// The tick the VM is stepping (the clock sets it before every step).
			uint64_t tick = 0;

			// Trace-only: capture each note's NoteOrigin (and the send opcodes' arguments).
			bool captureOrigin = false;

			Runtime()
			{
				masterVolume.reset(127.0f);

				for (TrackState& t : tracks)
				{
					t.timeline.reset();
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

		// Command a live track/master parameter: take the target (Args[0], which the VM
		// resolved through a Var/Rnd prefix) and the `_t` ramp duration, convert the
		// duration from ticks to samples at the current tempo, and glide the curve there.
		// A non-`_t` command is an instant step (0 duration). A dropped Var arg leaves
		// the curve unchanged.
		void setParam(Runtime& rt, const SeqVmCommand& sc, uint32_t currentSample,
			ParamCurve& curve, float lo, float hi)
		{
			if (sc.dropped)
			{
				return;
			}

			int32_t val = sc.value;
			float target = static_cast<float>(clamp<int32_t>(val, static_cast<int32_t>(lo), static_cast<int32_t>(hi)));

			uint32_t durTicks = sc.rampTicks;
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
			ev.releaseTick = rt.tick;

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
			// A slot with no bank is the engine's NULL bank: the note is dropped.
			if (ev.bankIndex == CsarCseq::NoBankSlot)
			{
				if (zoneTrace)
				{
					zoneTrace->reason = DropReason::BankSlotEmpty;
				}

				return false;
			}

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
					ev.releaseTick = rt.tick;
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

		// A note the VM executed: schedule its NoteEvent (or retune the open tie
		// region). currentSample is the frame-quantised sample position note-ons are
		// stamped at. The VM has already resolved the length (never negative) and
		// decides the wait; here only the sound is decided.
		void playNote(Runtime& rt, int track, const SeqVmNote& n, uint32_t currentSample, uint32_t maxSamples)
		{
			TrackState& t = rt.tracks[track];
			const CseqCmd& cmd = n.cmd;
			const int32_t len = n.length;

			const bool lengthZero = (len == 0);

			int rawVel = n.velocity;

			// C10 velocity range (0xB3): scale the note-on velocity (127 =
			// identity). The note is still gated on the RAW velocity, so a
			// velocity-0 note stays a silent-but-timed note as before.
			int velocity = clamp<int>(rawVel * t.velRange / 127, 0, 127);

			// C10 mute (0xDD): a muted track produces no notes; time still
			// advances (the VM's wait).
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

				int key = n.key;

				if (t.tieOn && t.tieRegion >= 0)
				{
					// C8 tie retune: step the region's ONE voice to the new key
					// (no re-attack). The note-length still advances track time
					// in the VM; it plays no audio role here.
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
					// C10: the bank of the track's current slot (0xB6; slot 0 until one
					// runs). The engine resolves the slot at note-on, in the sound's own
					// slot array; one with no bank is dropped when the voice resolves.
					ev.bankIndex = (t.bankSlot < rt.bankSlots.size()) ? rt.bankSlots[t.bankSlot] : CsarCseq::NoBankSlot;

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
						ev.origin.cmdOffset = n.offset;
						ev.origin.tick = n.tick;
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
		}

		// Any other command the VM executed: what it does to the track's sound (or to
		// the sequence-wide tempo, timebase and master volume). sc.value is Args[0]
		// resolved by the VM; sc.dropped means a Var named no slot.
		void runCommand(Runtime& rt, int track, const SeqVmCommand& sc, uint32_t currentSample)
		{
			TrackState& t = rt.tracks[track];
			const CseqCmd& cmd = sc.cmd;
			const bool drop = sc.dropped;

			if (cmd.Extended)
			{
				// mod2-4 / userproc: no engine effect here (stage 4), instant.
				rt.skipped.insert(0x100u | cmd.Cmd);
				return;
			}

			uint8_t c = cmd.Cmd;

			// Program change.
			if (c == 0x81)
			{
				int32_t prog = sc.value;

				if (!drop && prog >= 0)
				{
					t.program = static_cast<uint32_t>(prog);
				}

				return;
			}

			// Timebase.
			if (c == 0xB0)
			{
				int32_t tb = sc.value;

				if (!drop && tb > 0)
				{
					rt.timebase = static_cast<uint32_t>(tb);
				}

				return;
			}

			// Tempo.
			if (c == 0xE1)
			{
				int32_t bpm = sc.value;

				if (!drop && bpm > 0)
				{
					rt.tempoBpm = static_cast<double>(bpm);
				}

				return;
			}

			// Per-track ADSHR envelope overrides (C4). 0xB1 hold, 0xD0 attack,
			// 0xD1 decay, 0xD2 sustain, 0xD3 release: latch the resolved value
			// (plain / Var / Rnd) into the track override slot so the next note
			// uses it instead of its own byte. 0xFB resets all overrides. The
			// value is an engine ADSHR byte (0..127); clamp defensively.
			if (c == 0xB1 || c == 0xD0 || c == 0xD1 || c == 0xD2 || c == 0xD3)
			{
				int32_t val = sc.value;

				if (!drop)
				{
					int slot = (c == 0xD0) ? 0 : (c == 0xB1) ? 1 : (c == 0xD1) ? 2 : (c == 0xD2) ? 3 : 4;
					t.envOverride[slot] = clamp<int32_t>(val, 0, 127);
				}

				return;
			}

			// Envelope reset: back to the note's own ADSHR bytes.
			if (c == 0xFB)
			{
				for (int e = 0; e < 5; ++e)
				{
					t.envOverride[e] = -1;
				}

				return;
			}

			// Voice-steal priority (C5): the track's priority, added to the
			// player's 64 at note-on. The converter drops this; the player's pool
			// uses it to decide which voices to steal.
			if (c == 0xC6)
			{
				int32_t val = sc.value;

				if (!drop)
				{
					t.trackPriority = clamp<int32_t>(val, 0, 255);
				}

				return;
			}

			// Mono/poly (C5): a per-track voice-allocation flag MIDI cannot carry
			// (the converter demotes it to a notice). Nonzero = mono: a new note on
			// the track re-triggers its single voice (the previous note releases at
			// the new note-on). Turning it off leaves sounding voices alone; turning
			// it on releases them all.
			if (c == 0xB2)
			{
				int32_t val = sc.value;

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

				return;
			}

			// Tie on/off (C8, 0xC8). Both edges release the sounding voice on
			// hardware, so either edge closes an open region; a nonzero value arms
			// the next note to start one continuous voice.
			if (c == 0xC8)
			{
				int32_t v = sc.value;

				if (!drop)
				{
					// Both edges run ReleaseAllChannel + FreeAllChannel (Session 8
					// Q2): every channel is released and leaves the list.
					releaseChannels(rt, t, currentSample, Release::All);
					t.tieOn = (v != 0);
				}

				return;
			}

			// Sweep pitch (C8, 0xE3): a signed intra-note ramp in 1/64-semitone
			// units, pending for the next note (glides from the offset to nominal).
			if (c == 0xE3)
			{
				int32_t v = sc.value;

				if (!drop)
				{
					t.pendingSweepSemis = static_cast<float>(v) / 64.0f;
				}

				return;
			}

			// Portamento (C8). 0xC9 sets the glide start key AND enables; 0xCE
			// toggles on/off; 0xCF sets the glide time.
			if (c == 0xC9)
			{
				int32_t v = sc.value;

				if (!drop)
				{
					t.portaStartKey = clamp<int32_t>(v, 0, 127);
					t.portaOn = true;
				}

				return;
			}

			if (c == 0xCE)
			{
				int32_t v = sc.value;

				if (!drop)
				{
					t.portaOn = (v != 0);
				}

				return;
			}

			if (c == 0xCF)
			{
				int32_t v = sc.value;

				// The whole byte counts. On the console a glide at byte 200 took
				// 2.48 times as long as the same glide at byte 127 (30.54 s against
				// 12.31 s for five semitones; battery v6, B1), which is (200/127)^2:
				// the 1/byte^2 law carries on past 127, with no clamp and no 7-bit
				// mask. A Var or Rnd value is held to the byte's range.
				if (!drop)
				{
					t.portaTime = clamp<int32_t>(v, 0, 255);
				}

				return;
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

				setParam(rt, sc, currentSample, curve, 0, 127);

				if (rt.stats) { ++rt.stats->lfoCommands; }

				return;
			}

			// Mod delay (0xE0): time from note-on before the LFO engages, in 5 ms
			// units (NW4R lfoParam.delay = arg * 5 ms). Stored as ms.
			if (c == 0xE0)
			{
				int32_t v = sc.value;

				if (!drop)
				{
					int32_t ms = (v > 0 ? v : 0) * 5;
					t.timeline.lfoDelayMs.set(currentSample, static_cast<float>(ms), 0);

					if (rt.stats) { ++rt.stats->lfoCommands; }
				}

				return;
			}

			// C10 track features. Bank select (0xB6): re-point the track's instrument
			// lookup to another of the SOUND'S OWN bank slots (disasm Session 6: the
			// handler stores `arg & 0xFF` raw into SeqTrack[+0x4D]; the slot is resolved
			// at note-on against the sound's INFO slot array, so an index past the count
			// is not an error here, it drops the notes that follow). Captured per note.
			if (c == 0xB6)
			{
				int32_t v = sc.value;

				if (!drop)
				{
					t.bankSlot = static_cast<uint32_t>(v) & 0xFFu;

					if (rt.stats) { ++rt.stats->bankSwitches; }
				}

				return;
			}

			// Velocity range (0xB3): scale note-on velocities (127 = identity).
			if (c == 0xB3)
			{
				int32_t v = sc.value;

				if (!drop)
				{
					t.velRange = clamp<int32_t>(v, 0, 127);
				}

				return;
			}

			// Track mute (0xDD), SeqTrack::SetMute 0x191EF8 (Session 8 Q4). The mode
			// is the argument's low byte: 0 unmutes; 1 mutes and leaves sounding notes
			// alone; 2 mutes and releases every channel the track owns; 3 mutes and
			// stops them at once; 4 and above do nothing. A muted track skips its
			// note-ons and keeps its timing.
			if (c == 0xDD)
			{
				int32_t v = sc.value;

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

				return;
			}

			// LPF cutoff (0xD8) + damper (0xDF): live curves. The LPF cuts a sounding
			// voice per frame; the damper defers a note's release while it is down.
			if (c == 0xD8) { setParam(rt, sc, currentSample, t.timeline.lpfCutoff, 0, 127); return; }
			if (c == 0xDF) { setParam(rt, sc, currentSample, t.timeline.damper,    0, 127); return; }

			// Biquad type / value (0xB4 / 0xB5): a general voice biquad. The disasm
			// doc records no filter topology, so these fold into the same LPF path
			// (0xB5 as an added cut) and are FLAGGED -- the exact type mapping is a
			// console-capture item. Tracked so they are audible, not dropped.
			if (c == 0xB5) { setParam(rt, sc, currentSample, t.timeline.lpfCutoff, 0, 127); return; }
			if (c == 0xB4) { return; }   // biquad type select (flagged; no distinct topology modelled)

			// Native volume / pan / pitch (C7), as LIVE curves. A `_t` suffix glides
			// the parameter from its current value to the target over the trailing
			// duration (ticks -> samples at the current tempo); a plain command is an
			// instant step. Sounding voices sample these each frame.
			if (c == 0xC1) { setParam(rt, sc, currentSample, t.timeline.volume,     0, 127); return; }
			if (c == 0xC2) { setParam(rt, sc, currentSample, rt.masterVolume,       0, 127); return; }
			if (c == 0xD5) { setParam(rt, sc, currentSample, t.timeline.expression, 0, 127); return; }
			if (c == 0xC0) { setParam(rt, sc, currentSample, t.timeline.pan,        0, 127); return; }
			if (c == 0xDC) { setParam(rt, sc, currentSample, t.timeline.initPan,    0, 127); return; }
			if (c == 0xC4) { setParam(rt, sc, currentSample, t.timeline.bend,    -128, 127); return; }
			if (c == 0xC5) { setParam(rt, sc, currentSample, t.timeline.bendRange,   0, 127); return; }
			if (c == 0xC3) { setParam(rt, sc, currentSample, t.timeline.transpose, -64,  63); return; }

			// FX send A/B and main send (0xD9/0xDA/0xDB): recorded for --trace only,
			// then safe-skipped below exactly as before -- the player has no effect bus.
			if (rt.captureOrigin && (c == 0xD9 || c == 0xDA || c == 0xDB) && !cmd.Args.empty())
			{
				int32_t sent = sc.value;

				if (!drop)
				{
					int& slot = (c == 0xD9) ? t.fxSendA : (c == 0xDA) ? t.fxSendB : t.mainSend;
					slot = sent;
				}
			}

			// Everything else is a parameter/effect command that does NOT bear
			// time (LFO, fx sends, tie, sweep, portamento, ...). Safe-skip it;
			// native rendering of these is C8+.
			rt.skipped.insert(c);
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

		// The player as the sequencing VM's consumer: every call lands on the Runtime
		// at the frame sample the current tick is stamped with.
		struct PlayerSink : SeqVmSink
		{
			Runtime& rt;
			uint32_t currentSample = 0;
			uint32_t maxSamples = 0;

			explicit PlayerSink(Runtime& r) : rt(r) {}

			// UpdateChannelLength, before the track's wait and commands.
			void beforeTrackTick(int track, uint64_t) override
			{
				updateChannelLength(rt, rt.tracks[track], currentSample);
			}

			// Re-opening a track closes it first (Session 8 Q1, 0x2E3804 SeqTrack::Close),
			// which releases every channel it owns at `currentSample`.
			void openClosesTrack(const SeqVmOpen& open) override
			{
				releaseChannels(rt, rt.tracks[open.track], currentSample, Release::All);
			}

			// A first open gives the track the parameters it was created with
			// (SeqTrack::InitParam); a re-open keeps every one of them.
			void trackOpened(const SeqVmOpen& open) override
			{
				if (open.firstOpen)
				{
					TrackState& t = rt.tracks[open.track];
					t = TrackState{};
					t.timeline.reset();   // fresh SeqTrack::InitParam defaults (assignment above cleared it)
				}
			}

			void trackStopped(int track, SeqVmStop why, uint64_t) override
			{
				TrackState& t = rt.tracks[track];

				// Fin: the player loop closes the track (SeqTrack::Close, 0x201B68),
				// releasing every channel it owns.
				if (why == SeqVmStop::Fin)
				{
					releaseChannels(rt, t, currentSample, Release::All);
					return;
				}

				if (why == SeqVmStop::LoopBack && rt.stats)
				{
					rt.stats->loopDetected = true;
				}

				if (why == SeqVmStop::ExecBudget && rt.stats)
				{
					++rt.stats->execBudgetStops;
				}

				// The player's own stops (the loop point, the exec budget, a stray
				// return, the end of the bank).
				releaseChannels(rt, t, currentSample, Release::Untimed);
			}

			void note(int track, const SeqVmNote& n) override
			{
				playNote(rt, track, n, currentSample, maxSamples);
			}

			void command(int track, const SeqVmCommand& c) override
			{
				runCommand(rt, track, c, currentSample);
			}

			// The note-finish wait: does any channel the track owns still sound?
			bool trackSounding(int track) override
			{
				return trackHasChannels(rt, rt.tracks[track], currentSample);
			}
		};

		// The sequencer's tick clock: when each tick runs, as a frame on the bus.
		//
		// It is the engine family's UpdateTick: it carries the time left until the
		// next tick, runs every tick that falls inside the frame, and re-reads the
		// tempo after each one, so a tempo command takes effect within the frame it
		// lands in. The first tick runs in the first frame.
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
		//
		// advance() hands out one tick at a time; the caller steps the VM once for
		// each (the tempo the next interval is measured at is read on the following
		// call, after that step). A copy goes on counting from where the original
		// stood, with the tempo as it is now.
		struct TickClock
		{
			const Runtime* rt;
			uint32_t maxSamples;
			uint64_t maxTicks = UINT64_MAX; // the voice model also bounds ticks (tempo x timebase can run millions a second)

			uint64_t frame = 0;
			double ticksToNext = 0.0;     // ticks left until the next tick is due, at a frame's start
			double rest = 0.0;            // seconds of the current frame not yet used
			double next = 0.0;            // seconds from there to the next tick
			bool inFrame = false;
			bool stepped = false;         // a tick was handed out and its interval is still to be read

			uint32_t currentSample = 0;   // the frame sample of the last tick handed out
			uint64_t ticks = 0;           // ticks handed out

			TickClock(const Runtime& r, uint32_t maxSamplesIn) : rt(&r), maxSamples(maxSamplesIn) {}

			double ticksPerSecond() const
			{
				return (rt->tempoBpm > 0.0 ? rt->tempoBpm : kDefaultTempoBpm) / 60.0
					* static_cast<double>(rt->timebase > 0 ? rt->timebase : kDefaultTimebase);
			}

			// The next tick: true when one is due (step the VM for it), false once
			// the clock has reached maxSamples without one.
			bool advance()
			{
				if (ticks >= maxTicks)
				{
					return false;
				}

				const double frameSeconds = static_cast<double>(kFrameSamples) / static_cast<double>(kNativeRate);

				if (stepped)
				{
					next = 1.0 / ticksPerSecond();
					stepped = false;
				}

				for (;;)
				{
					if (!inFrame)
					{
						if (frame * kFrameSamples >= maxSamples)
						{
							return false;
						}

						currentSample = static_cast<uint32_t>(frame * kFrameSamples);
						rest = frameSeconds;
						next = ticksToNext / ticksPerSecond();
						inFrame = true;
					}

					if (next < rest)
					{
						rest -= next;
						stepped = true;
						++ticks;
						return true;
					}

					ticksToNext = std::max(0.0, (next - rest) * ticksPerSecond());
					++frame;
					inFrame = false;
				}
			}
		};

		// Phase A of a render: the sequencing VM's consumer (PlayerSink over the
		// Runtime it fills) and the tick clock that says when the VM steps. The
		// player's renderSequence and the converter's voice model (PlayVoiceModel)
		// both drive this one class:
		//
		//     SeqVm vm(commands, mask, SeqVmPolicy::player(), seq.sink);
		//     vm.start(offset);
		//     while (vm.anyActive() && seq.advanceTick()) { vm.step(); }
		class Sequencer
		{
		public:
			Runtime rt;
			PlayerSink sink;
			TickClock clock;

			// The frame sample of the last tick run.
			uint32_t lastTickSample = 0;

			// With recordTicks set, the frame sample of every tick run, by tick.
			bool recordTicks = false;
			vector<uint32_t> tickSamples;

			// `arch` resolves the voices whose length the note-finish wait needs; the
			// clock stops at maxSamples, and a voice is held at most two seconds past
			// it (the render cap).
			Sequencer(LoadedArchive* arch, const vector<uint32_t>& bankSlots, uint32_t maxSamples)
				: sink(rt), clock(rt, maxSamples)
			{
				rt.bankSlots = bankSlots;
				rt.arch = arch;
				rt.renderCap = maxSamples + 2u * kNativeRate;
				sink.maxSamples = maxSamples;
			}

			Sequencer(const Sequencer&) = delete;
			Sequencer& operator=(const Sequencer&) = delete;

			// Move on to the next tick; call SeqVm::step() for it when this says
			// true. False when the clock has reached maxSamples or maxTicks.
			bool advanceTick()
			{
				if (!clock.advance())
				{
					return false;
				}

				sink.currentSample = clock.currentSample;
				lastTickSample = clock.currentSample;
				rt.tick = clock.ticks - 1;

				if (recordTicks)
				{
					tickSamples.push_back(clock.currentSample);
				}

				return true;
			}

			// Whether the clock stopped at maxSamples or maxTicks.
			bool capped() const
			{
				return clock.frame * kFrameSamples >= clock.maxSamples || clock.ticks >= clock.maxTicks;
			}
		};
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
		SequenceTrace* trace, const RenderOptions& options)
	{
		if (!arch.seq)
		{
			return false;
		}

		const uint32_t maxSamples = maxSeconds * kNativeRate;

		// C10: arch.bankSlots are the banks 0xB6 selects among (slot 0 is the
		// default). The clock stops at maxSamples; a hard cap two seconds past it
		// bounds each voice's envelope release tail (a release byte 0 is a
		// 9.4-minute tail) so the bus cannot grow unbounded past the render window,
		// and the note-wait channel check computes voice ends against it.
		Sequencer seq(&arch, arch.bankSlots, maxSamples);
		Runtime& rt = seq.rt;
		rt.stats = &stats;
		rt.captureOrigin = (trace != nullptr);

		const uint32_t renderCap = rt.renderCap;

		// The rules the converter's walk does differently stay the player's own:
		// a whole-song loop point ends the track once its budget of jumps is spent
		// (none unless RenderOptions asks for some), counted loops run their count,
		// an open to no command leaves the target running, no open cap, and a
		// length-0 note under note-wait parks its track.
		SeqVmPolicy policy = SeqVmPolicy::player();
		policy.wholeSongLoops = options.loops;
		policy.countedRepeats = options.countedRepeats;

		// The INFO allocateTrackFlags word. Track 0 is always kept: the sequence starts
		// by opening track 0, and eShop SDK 11.2 forces bit 0 on (0x2DB76C orr r1, #1);
		// the older MiiPlaza SDK would leave such a sound silent. No corpus sound has a
		// mask without bit 0, so the choice changes no render.
		SeqVm vm(arch.seq->Commands, arch.allocMask | 1u, policy, seq.sink);

		// Start the conductor track at the entry's start offset; the first open
		// gives it the sequence's bank.
		if (!vm.start(arch.startOffset))
		{
			// An empty sequence: nothing to render, but not an error.
			stats.tempoBpm = rt.tempoBpm;
			stats.timebase = rt.timebase;
			return true;
		}

		// Phase A: run the concurrent tick VM on the tick clock to produce note
		// events.
		while (vm.anyActive() && seq.advanceTick())
		{
			vm.step();
		}

		if (vm.anyActive() && seq.capped())
		{
			stats.cappedByMaxSeconds = true;
		}

		const uint32_t lastTickSample = seq.lastTickSample;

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
		for (int t = 0; t < 16; ++t)
		{
			if (vm.trackRan(t))
			{
				++stats.tracksOpened;
			}
		}

		stats.tickLength = vm.ticks();
		stats.loopJumps = vm.wholeSongJumps();
		stats.repeatJumps = vm.countedRepeatJumps();
		stats.nativeSamples = bus.frames();
		stats.tempoBpm = rt.tempoBpm;
		stats.timebase = rt.timebase;
		stats.skippedOps.assign(rt.skipped.begin(), rt.skipped.end());

		return true;
	}

	namespace
	{
		// The voice model's clock bound: an hour of samples. Only a sequence that
		// keeps a track busy that long reaches it; a track parked for good on a
		// sound that never ends is caught without running there (see
		// SeqVoiceModel::trackHoldsForever).
		constexpr uint32_t kModelMaxSamples = 3600u * kNativeRate;

		// And a tick bound, since the model records every tick it steps: an hour
		// at 240 BPM on a 480 timebase is under 7M ticks, while a crafted tempo and
		// timebase could ask for billions inside the hour (64 MB of tick samples
		// here, then the bound).
		constexpr uint64_t kModelMaxTicks = uint64_t(1) << 24;

		// The converter's voice model (VoiceModel.hpp) for one sequence: the
		// player's own phase A, riding along with the converter's VM. Every VM
		// report goes to the player's sink as it comes, the clock is the player's,
		// and the note-finish wait is answered by the player's channel check, so
		// the converter's VM parks and resumes on the ticks the player's does.
		class PlayVoiceModel : public SeqVoiceModel
		{
		public:
			PlayVoiceModel(LoadedArchive& arch, const vector<uint32_t>& bankSlots) : seq(&arch, bankSlots, kModelMaxSamples)
			{
				seq.recordTicks = true;
				seq.clock.maxTicks = kModelMaxTicks;
			}

			void beforeTrackTick(int track, uint64_t tick) override { seq.sink.beforeTrackTick(track, tick); }
			void openClosesTrack(const SeqVmOpen& open) override { seq.sink.openClosesTrack(open); }
			void trackOpened(const SeqVmOpen& open) override { seq.sink.trackOpened(open); }
			void opened(const SeqVmOpenReport& report) override { seq.sink.opened(report); }
			void trackStopped(int track, SeqVmStop why, uint64_t tick) override { seq.sink.trackStopped(track, why, tick); }
			void stopped(int track, uint64_t tick, SeqVmStop why, SeqVmCmdIt cmd) override { seq.sink.stopped(track, tick, why, cmd); }
			void reached(int track, uint64_t tick, SeqVmCmdIt cmd) override { seq.sink.reached(track, tick, cmd); }
			void executed(const SeqVmExec& exec) override { seq.sink.executed(exec); }
			void command(int track, const SeqVmCommand& c) override { seq.sink.command(track, c); }
			bool trackSounding(int track) override { return seq.sink.trackSounding(track); }

			void commandDropped(int track, uint64_t tick, uint32_t offset, const CseqCmd& cmd) override
			{
				seq.sink.commandDropped(track, tick, offset, cmd);
			}

			void diag(int track, uint64_t tick, SeqVmCmdIt cmd, SeqVmDiag kind, int32_t detail) override
			{
				seq.sink.diag(track, tick, cmd, kind, detail);
			}

			void note(int track, const SeqVmNote& n) override;

			bool advanceTick() override { return seq.advanceTick(); }
			bool trackHoldsForever(int track) override;
			uint32_t timebase() const override { return seq.rt.timebase; }
			vector<SeqZeroLengthNote> zeroLengthNotes() override;

		private:
			// A note of length 0 the VM played: where, the event it scheduled
			// (-1 for none), and the tick a later mono note on its track cut it at.
			struct ZeroNote
			{
				int track = 0;
				uint64_t tick = 0;
				uint32_t offset = 0;
				int64_t event = -1;
				bool cut = false;
				uint64_t cutTick = 0;
			};

			bool eventLooped(size_t idx);
			bool damperHolds(const TrackState& t) const;
			uint64_t firstTickAtOrPast(uint64_t after, uint32_t sample) const;

			Sequencer seq;
			vector<ZeroNote> zeros;

			// Per event: whether its voice resolves to a looped wave (-1 = not
			// looked up yet).
			vector<int8_t> looped;
		};

		void PlayVoiceModel::note(int track, const SeqVmNote& n)
		{
			Runtime& rt = seq.rt;
			const size_t before = rt.events.size();

			seq.sink.note(track, n);

			const bool scheduled = rt.events.size() > before;

			// A mono note releases the track's earlier voices at its note-on (the
			// voice pool's re-trigger, which trackHasChannels follows too).
			if (scheduled && rt.events[before].mono)
			{
				for (ZeroNote& z : zeros)
				{
					if ((z.track == track) && (z.event >= 0) && !z.cut && rt.events[static_cast<size_t>(z.event)].gateOpen)
					{
						z.cut = true;
						z.cutTick = n.tick;
					}
				}
			}

			if (n.length == 0)
			{
				ZeroNote z;
				z.track = track;
				z.tick = n.tick;
				z.offset = n.offset;
				z.event = scheduled ? static_cast<int64_t>(before) : -1;
				zeros.push_back(z);
			}
		}

		bool PlayVoiceModel::eventLooped(size_t idx)
		{
			if (looped.size() <= idx)
			{
				looped.resize(seq.rt.events.size(), -1);
			}

			if (looped[idx] < 0)
			{
				VoiceSpec v;
				bool resolved = seq.rt.arch && resolveEventVoice(*seq.rt.arch, seq.rt.events[idx], v, nullptr);
				looped[idx] = (resolved && v.looped) ? 1 : 0;
			}

			return looped[idx] == 1;
		}

		// Whether the damper holds a spent timed note for good: it is down now and
		// its last segment (the only one that can still be moving: a parked track
		// adds none) ends down too.
		bool PlayVoiceModel::damperHolds(const TrackState& t) const
		{
			const ParamCurve& damper = t.timeline.damper;

			return !damper.segs.empty() && (damper.valueAt(seq.sink.currentSample) >= 64.0f) && (damper.segs.back().to >= 64.0f);
		}

		// A held channel on a looped wave sounds until something releases it, the
		// way trackHasChannels measures it: an unreleased length-0 note, the open
		// tie voice, or a spent timed note the damper holds, unless a later mono
		// note on the track has cut it.
		bool PlayVoiceModel::trackHoldsForever(int track)
		{
			const Runtime& rt = seq.rt;
			const TrackState& t = rt.tracks[track];
			uint32_t laterMonoStart = UINT32_MAX;

			for (size_t k = t.channels.size(); k-- > 0;)
			{
				size_t idx = t.channels[k];
				const NoteEvent& ev = rt.events[idx];
				bool tieVoice = (t.tieRegion >= 0) && (rt.tieRegions[static_cast<size_t>(t.tieRegion)].eventIndex == idx);
				bool held = tieVoice || (ev.gateOpen && (ev.lengthZero || ((ev.lengthTicks == 0) && damperHolds(t))));

				if (held && (laterMonoStart == UINT32_MAX) && eventLooped(idx))
				{
					return true;
				}

				if (ev.mono)
				{
					laterMonoStart = ev.startSample;
				}
			}

			return false;
		}

		// The first tick after `after` whose frame sample is at or past `sample`:
		// from the ticks the run stepped, then, past them, by counting the clock on
		// at the tempo the run left. UINT64_MAX when the clock's bound comes first.
		uint64_t PlayVoiceModel::firstTickAtOrPast(uint64_t after, uint32_t sample) const
		{
			const vector<uint32_t>& ticks = seq.tickSamples;
			const size_t from = static_cast<size_t>(after) + 1;

			if (from < ticks.size())
			{
				auto it = lower_bound(ticks.begin() + static_cast<ptrdiff_t>(from), ticks.end(), sample);

				if (it != ticks.end())
				{
					return static_cast<uint64_t>(it - ticks.begin());
				}
			}

			TickClock clock = seq.clock;

			while (clock.advance())
			{
				uint64_t tick = clock.ticks - 1;

				if ((tick > after) && (clock.currentSample >= sample))
				{
					return tick;
				}
			}

			return UINT64_MAX;
		}

		vector<SeqZeroLengthNote> PlayVoiceModel::zeroLengthNotes()
		{
			const Runtime& rt = seq.rt;
			const uint64_t lastTick = (seq.clock.ticks > 0) ? (seq.clock.ticks - 1) : 0;
			const uint64_t heldTicks = 4ull * timebase();

			vector<SeqZeroLengthNote> out;
			out.reserve(zeros.size());

			for (const ZeroNote& z : zeros)
			{
				SeqZeroLengthNote r;
				r.track = z.track;
				r.tick = z.tick;
				r.offset = z.offset;

				if (z.event < 0)
				{
					r.endTick = z.tick + 1;
					out.push_back(r);
					continue;
				}

				const NoteEvent& ev = rt.events[static_cast<size_t>(z.event)];
				VoiceSpec v;

				r.sounds = true;
				r.resolved = rt.arch && resolveEventVoice(*rt.arch, ev, v, nullptr);

				// The note-off is the release, as in MIDI (a one-shot that ran out
				// before it ran out in the SoundFont too): the stamp of
				// releaseChannels (or of closeTie, for a tie's voice), or a later
				// mono note's cut.
				const bool open = (ev.tieRegion >= 0) ? (rt.tracks[ev.track].tieRegion == ev.tieRegion) : ev.gateOpen;
				uint64_t end = open ? UINT64_MAX : ev.releaseTick;

				if (z.cut && (z.cutTick < end))
				{
					end = z.cutTick;
				}

				// With no release, where the sound ends on its own, under the pitch
				// curves as the run left them (the ones the render follows). A voice
				// that does not resolve has no channel: it ends at once.
				if (end == UINT64_MAX)
				{
					end = z.tick + 1;

					if (r.resolved)
					{
						VoiceMod mod = eventMod(rt, ev);
						uint32_t heldGate = (rt.renderCap > ev.startSample) ? (rt.renderCap - ev.startSample) : 0;
						uint32_t ends = voiceEndSample(v, ev.startSample, heldGate, rt.renderCap, &mod);

						end = (ends < rt.renderCap) ? firstTickAtOrPast(z.tick, ends) : UINT64_MAX;
					}
				}

				if (end == UINT64_MAX)
				{
					r.endless = true;
					end = max(lastTick, z.tick + heldTicks);
				}

				r.endTick = max(end, z.tick + 1);
				out.push_back(r);
			}

			return out;
		}

		// The voice models of one archive: one borrowed LoadedArchive, so every
		// bank is parsed once per archive however many sequences use it.
		class PlayVoiceModels : public SeqVoiceModels
		{
		public:
			explicit PlayVoiceModels(unique_ptr<LoadedArchive> borrowed) : arch(std::move(borrowed)) {}

			unique_ptr<SeqVoiceModel> make(const vector<uint32_t>& bankSlots) override
			{
				// The primary bank (slot 0) has to build; the other slots build when a
				// note resolves against them, and drop the note if they cannot.
				if (bankSlots.empty() || !getBank(*arch, bankSlots[0]))
				{
					return nullptr;
				}

				return make_unique<PlayVoiceModel>(*arch, bankSlots);
			}

		private:
			unique_ptr<LoadedArchive> arch;
		};

		class PlayVoiceModelFactory : public SeqVoiceModelFactory
		{
		public:
			unique_ptr<SeqVoiceModels> forArchive(Csar& csar) const override
			{
				return make_unique<PlayVoiceModels>(borrowArchive(csar));
			}
		};
	}

	const SeqVoiceModelFactory& voiceModelFactory()
	{
		static const PlayVoiceModelFactory factory;

		return factory;
	}
}
