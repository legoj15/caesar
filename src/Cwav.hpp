#pragma once

#include <cstdint>
#include <ios>
#include <string>
#include <vector>

struct ParseContext;

struct DspContext
{
	uint8_t PredScal;
	int16_t SampHist1;
	int16_t SampHist2;
};

// An IMA-ADPCM channel's decoder state at one point in the stream: the last
// sample (the predictor) and the position in the 89-entry step-size table.
struct ImaContext
{
	int16_t Predictor;
	uint8_t StepIndex;

	// The padding byte after the step index. Decode ignores it and no wave needs
	// it to be zero, so it is kept as read for Serialize rather than assumed.
	uint8_t Pad = 0;
};

// Write 16-bit PCM channels (one vector per channel, all the same length, at least
// one) as a RIFF/WAVE file at `path`; with `loop` set, a `smpl` chunk carries the
// one loop between the two sample positions. Shared by a wave's own .wav
// (Cwav::ExportWav) and the wave sounds rendered from waves (Cwsd::Export), so both
// write the same bytes for the same audio. Throws on a failed or incomplete write,
// and on a rate x channels x 2 that does not fit the header's 32-bit byte rate.
void WriteWav(const std::string& path, uint32_t sampleRate, const std::vector<std::vector<int16_t>>& channels, bool loop, uint32_t loopStart, uint32_t loopEnd);

struct CwavChan
{
	// Offsets are stored relative to the .bcwav span base (Cwav::Data), not as
	// raw pointers, so the record stays valid across a future buffer drop
	// (stage 1). Parse reconstructs a read cursor as Data + <offset>.
	uint32_t InfoOffset;   // channel info block, INFO section
	uint32_t SampOffset;   // first sample, DATA section

	uint32_t AdpcmType;
	uint32_t AdpcmOffset;  // ADPCM info block, INFO section; 0 unless DSP- or IMA-ADPCM

	// The channel record's ADPCM-reference offset word exactly as stored
	// (relative to the channel record, 0xFFFFFFFF when the codec has no ADPCM
	// info). AdpcmOffset above is only resolved for DSP- and IMA-ADPCM, so
	// Serialize needs the stored word to write the other codecs' records back.
	uint32_t AdpcmRefWord = 0;

	int16_t DspCoeffs[16];
	DspContext DspCntx;
	DspContext DspLoopCntx;

	// IMA-ADPCM (codec 3) only: the starting context and the loop-point context.
	ImaContext ImaCntx;
	ImaContext ImaLoopCntx;
};

struct Cwav
{
	ParseContext& Ctx;

	std::string FileName;
	std::streamoff Length;
	uint8_t* Data = nullptr;

	// The frame this object's constructor pushed (Push returns its id); the
	// destructor removes that frame by id, so a wave freed alongside its
	// siblings removes nobody else's frame.
	uint32_t Frame = 0;

	// Header words parsed off the CWAV/INFO headers, retained for round-trip.
	uint32_t Version = 0;              // cwavVersion (0x40-block version word)
	uint32_t UnalignedLoopStart = 0;  // INFO loop start before block alignment
	uint32_t InfoOffset = 0;           // the 0x7000 INFO block placement
	uint32_t InfoLength = 0;

	// The DATA section: its placement as an offset+length window into Data, and
	// (once RetainSpans has run) its payload as an owned copy. The window is
	// borrowed -- Data is the parent Cwar's buffer, freed after this child -- so
	// it stops resolving the moment that buffer is dropped; RawData is the copy
	// Serialize reads instead, and the samples are never re-encoded from the
	// decoded PCM (DSP- and IMA-ADPCM payloads stay the bytes they were).
	uint32_t DataSpanOffset = 0;
	uint32_t DataSpanLength = 0;       // == the 0x7001 dataLength header word (8-byte DATA header included)
	std::vector<uint8_t> RawData;

	uint8_t Codec = 0;
	uint8_t SampleMode = 0;

	uint16_t ChanCount = 0;
	uint32_t SampleRate = 0;
	uint32_t LoopStart = 0;
	uint32_t LoopEnd = 0;

	// Per-channel parse records (span-relative offsets + DSP context/coefficients).
	std::vector<CwavChan> ChannelInfo;

	// Decoded PCM, one vector per channel. The SF2 path (Cbnk) consumes this live.
	std::vector<std::vector<int16_t>> Channels;

	bool Converted = false;

	// The owning wave archive hands over the span its just-written .bcwav was
	// serialised from (a pointer + length into the Cwar's buffer), so the child
	// no longer re-reads the file it was just written from. FileName stays the
	// full output path (the .wav is written beside it). Data is borrowed, never
	// owned: the Cwar frees its Cwav children before its own buffer, so the span
	// outlives this Cwav regardless of whether the Cwar owns or borrows it.
	Cwav(const std::string& fileName, uint8_t* data, std::streamoff length, ParseContext& ctx);
	~Cwav();

	// Parse the INFO header and decode PCM into the model. No file output; every
	// Assert and the codec/channel errors fire here.
	bool Parse();

	// Write the .wav beside FileName purely from the decoded model. Throws on a
	// failed or incomplete write. Call only after a successful Parse().
	void ExportWav();

	// Copy the DATA payload out of the buffer into RawData, so Serialize no longer
	// depends on it. Not done by Parse: the converter never serializes, and the
	// copy would sit in memory beside every decoded wave. False when the DATA
	// section runs past the file (RawData is then left empty). Call only after a
	// successful Parse().
	bool RetainSpans();

	// Re-serialize the parsed model back to the exact source .bcwav bytes: the
	// inverse of Parse. The header and INFO section (the codec words, loop points,
	// channel table, each channel's record and its ADPCM info block) are rebuilt
	// from the typed fields at their retained offsets; the DATA payload is copied
	// from RawData. Reads only model state, never Data. Call only after a
	// successful Parse() and RetainSpans().
	std::vector<uint8_t> Serialize() const;
};
