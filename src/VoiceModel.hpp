#pragma once

#include "SeqVm.hpp"

#include <cstdint>
#include <memory>
#include <vector>

struct Csar;

// What a voice model says became of one note of length 0 (see
// SeqVoiceModel::zeroLengthNotes).
struct SeqZeroLengthNote
{
	int track = 0;
	uint64_t tick = 0;      // the tick the note ran at
	uint32_t offset = 0;    // the note command's offset

	// The model scheduled a sound for the note. It does not on a muted track, at
	// a velocity outside 1..127, or for a note that retunes a tie voice; endTick
	// is then the next tick.
	bool sounds = false;

	// The sound found its wave. One that does not has no voice: unreleased, it
	// ends at once.
	bool resolved = false;

	// Nothing released the note and its sound never ends on its own (a looped
	// wave held at its envelope's level): only the game would stop it. endTick
	// is then the last tick of the run, and at least four beats after the note.
	bool endless = false;

	// Where the note ends, never before the next tick: the tick it was released
	// at (a Fin, a re-open, a 0xC8/0xB2/0xDD release, a later mono note on its
	// track), which is MIDI's note-off whether or not its sound had run out by
	// then; with no release, the first tick at or past the end of its sound.
	uint64_t endTick = 0;
};

// A model of the console's voices that the sequencing VM drives: the converter
// asks it how long a sound lasts, which the command stream alone cannot say. It
// is the sink of the VM it rides along with (a consumer that needs the reports
// too hands each one on to it as well), answers SeqVmSink::trackSounding for the
// note-finish wait, and keeps the clock that turns ticks into samples, so a VM
// driving it is stepped one tick at a time:
//
//     while (vm.anyActive() && model.advanceTick()) { vm.step(); }
//
// Every model starts fresh; two models built alike and driven by the same VM
// calls answer alike, so the VM's runs stay deterministic under parking.
class SeqVoiceModel : public SeqVmSink
{
public:
	// Move the clock on to the next tick. Call it once before every
	// SeqVm::step(). False when the clock has reached its safety bound (an hour, or a tick count),
	// and the run has to stop there.
	virtual bool advanceTick() = 0;

	// Whether `track` holds a sound that nothing but a release can end: an
	// unreleased note of length 0, or an open tie voice, on a looped wave. A
	// track parked on such a sound (SeqVm::trackParked) never reads on unless
	// another track opens it again.
	virtual bool trackHoldsForever(int track) = 0;

	// The sequence's timebase as the model last had it (the last 0xB0 the VM ran
	// with a positive value, or the default).
	virtual uint32_t timebase() const = 0;

	// After the run: every note of length 0 the VM played, in the order it played
	// them.
	virtual std::vector<SeqZeroLengthNote> zeroLengthNotes() = 0;
};

// The voice models of one archive's sequences.
class SeqVoiceModels
{
public:
	virtual ~SeqVoiceModels() = default;

	// A fresh model for a sequence whose sound has these bank slots (CsarCseq::
	// BankSlots: CbnkRecords indices, an empty slot marked CsarCseq::NoBankSlot;
	// slot 0 is the sequence's primary bank and a 0xB6 bank select picks a slot of
	// this list). Null when there are no slots or the primary bank cannot be built
	// (it is not in the archive, or it does not parse).
	virtual std::unique_ptr<SeqVoiceModel> make(const std::vector<uint32_t>& bankSlots) = 0;
};

// What a caller installs in Options::VoiceModels to give the converter voice
// models; with none installed, Cseq::Export writes a note of length 0 as length
// 0, as a converter with no access to the banks has to.
class SeqVoiceModelFactory
{
public:
	virtual ~SeqVoiceModelFactory() = default;

	// The models for `csar` at the start of Csar::Export's sequence loop, when
	// every direct wave archive is in Csar::Cwars with its waves decoded and no
	// group has been read yet. The result borrows the archive and must be
	// released before Csar::Cwars changes again. It may parse the archive's banks,
	// but nothing of that reaches the converter's output, diagnostics or notices.
	virtual std::unique_ptr<SeqVoiceModels> forArchive(Csar& csar) const = 0;
};

// What Cseq::Export is told about the voices of the sequence it converts, when
// the caller has voice models at all (with none it is told nothing, and a note
// of length 0 is written as length 0 without a word).
struct SeqVoiceBinding
{
	SeqVoiceModels* models = nullptr;   // null: no model can be had for this sequence (its bank is unknown)
	std::vector<uint32_t> bankSlots;    // the sound's bank slots (CsarCseq::BankSlots), when models is set
};
