#include "Cwav.hpp"
#include "Common.hpp"

#include <algorithm>
#include <cmath>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <utility>
#include <vector>

using namespace std;

const int8_t nibbles[] = { 0, 1, 2, 3, 4, 5, 6, 7, -8, -7, -6, -5, -4, -3, -2, -1 };

// The IMA-ADPCM step sizes, indexed by a channel's running step index (0-88),
// and the amount each 4-bit code moves that index by (the sign bit is ignored:
// codes 8-15 move it as 0-7 do).
const int16_t imaStepSizes[89] =
{
	7, 8, 9, 10, 11, 12, 13, 14,
	16, 17, 19, 21, 23, 25, 28, 31,
	34, 37, 41, 45, 50, 55, 60, 66,
	73, 80, 88, 97, 107, 118, 130, 143,
	157, 173, 190, 209, 230, 253, 279, 307,
	337, 371, 408, 449, 494, 544, 598, 658,
	724, 796, 876, 963, 1060, 1166, 1282, 1411,
	1552, 1707, 1878, 2066, 2272, 2499, 2749, 3024,
	3327, 3660, 4026, 4428, 4871, 5358, 5894, 6484,
	7132, 7845, 8630, 9493, 10442, 11487, 12635, 13899,
	15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794,
	32767
};

const int8_t imaIndexAdjust[16] = { -1, -1, -1, -1, 2, 4, 6, 8, -1, -1, -1, -1, 2, 4, 6, 8 };

Cwav::Cwav(const string& fileName, uint8_t* data, streamoff length, ParseContext& ctx) : Ctx(ctx), FileName(fileName)
{
	Length = length;

	// The parent wave archive already holds these bytes -- the span its
	// just-written .bcwav was serialised from -- so borrow them directly instead
	// of re-opening the file we just wrote. A zero-length span is the same
	// degenerate condition the old file-path constructor rejected on an empty
	// re-read (RequireOpen on length <= 0); preserve that error identically, and
	// fire it before the Push echo so the stdout stream stays byte-for-byte
	// unchanged.
	Ctx.RequireOpen(true, Length, FileName);

	Data = data;

	Frame = Ctx.Push(filesystem::path(FileName).filename().string(), Data, Length);
}

Cwav::~Cwav()
{
	Ctx.Pop(Frame);

	// Data is borrowed from the parent wave archive's buffer (freed by the Cwar,
	// after this child); do not delete it here.
}

bool Cwav::Parse()
{
	ParseContext::ReaderScope reading(Ctx, Frame);

	uint8_t* pos = Data;

	if (!Ctx.Assert(pos, 0x43574156, Ctx.ReadFixLen(pos, 4, false))) { return false; }
	if (!Ctx.Assert(pos, 0xFEFF, Ctx.ReadFixLen(pos, 2))) { return false; }
	if (!Ctx.Assert(pos, 0x40, Ctx.ReadFixLen(pos, 2))) { return false; }

	Version = Ctx.ReadFixLen(pos, 4);

	if (!Ctx.Assert<uint64_t>(pos, Length, Ctx.ReadFixLen(pos, 4))) { return false; }
	if (!Ctx.Assert(pos, 0x2, Ctx.ReadFixLen(pos, 4))) { return false; }
	if (!Ctx.Assert(pos, 0x7000, Ctx.ReadFixLen(pos, 4))) { return false; }

	uint32_t infoOffset = Ctx.ReadFixLen(pos, 4);
	uint32_t infoLength = Ctx.ReadFixLen(pos, 4);

	if (!Ctx.Assert(pos, 0x7001, Ctx.ReadFixLen(pos, 4))) { return false; }

	uint32_t dataOffset = Ctx.ReadFixLen(pos, 4);
	uint32_t dataLength = Ctx.ReadFixLen(pos, 4);

	// Record the DATA section's placement as an offset+length window into Data (no
	// bytes copied here; RetainSpans takes the owned copy Serialize reads), and
	// the INFO placement the header names, for Serialize.
	InfoOffset = infoOffset;
	InfoLength = infoLength;
	DataSpanOffset = dataOffset;
	DataSpanLength = dataLength;

	pos = Data + infoOffset;

	if (!Ctx.Assert(pos, 0x494E464F, Ctx.ReadFixLen(pos, 4, false))) { return false; }
	if (!Ctx.Assert<uint32_t>(pos, infoLength, Ctx.ReadFixLen(pos, 4))) { return false; }

	Codec = Ctx.ReadFixLen(pos, 1);
	SampleMode = Ctx.ReadFixLen(pos, 1);

	if (!Ctx.Assert(pos, 0x0, Ctx.ReadFixLen(pos, 2))) { return false; }

	uint32_t sampleRate = Ctx.ReadFixLen(pos, 4);
	uint32_t loopStart = Ctx.ReadFixLen(pos, 4);
	uint32_t loopEnd = Ctx.ReadFixLen(pos, 4);
	UnalignedLoopStart = Ctx.ReadFixLen(pos, 4);
	uint16_t chanCount = Ctx.ReadFixLen(pos, 2);

	if (!Ctx.Assert(pos, 0x0, Ctx.ReadFixLen(pos, 2))) { return false; }

	// A malformed wave with zero channels would later index channel 0 on an empty
	// vector; reject it cleanly instead of over-reading.
	if (chanCount == 0)
	{
		Ctx.Error(Data + infoOffset + 8, "at least one channel", chanCount);

		return false;
	}

	ChannelInfo.clear();
	ChannelInfo.reserve(chanCount);

	for (uint16_t i = 0; i < chanCount; ++i)
	{
		if (!Ctx.Assert(pos, 0x7100, Ctx.ReadFixLen(pos, 4))) { return false; }

		CwavChan chan{};
		chan.InfoOffset = infoOffset + 28 + Ctx.ReadFixLen(pos, 4);

		ChannelInfo.push_back(chan);
	}

	// One decoded-PCM vector per channel; the decode writes straight into these.
	Channels.assign(chanCount, {});

	for (uint16_t i = 0; i < chanCount; ++i)
	{
		pos = Data + ChannelInfo[i].InfoOffset;

		if (!Ctx.Assert(pos, 0x1F00, Ctx.ReadFixLen(pos, 4))) { return false; }

		ChannelInfo[i].SampOffset = dataOffset + 8 + Ctx.ReadFixLen(pos, 4);
		ChannelInfo[i].AdpcmType = Ctx.ReadFixLen(pos, 4);
		uint32_t adpcmOffset = Ctx.ReadFixLen(pos, 4);

		ChannelInfo[i].AdpcmRefWord = adpcmOffset;

		vector<int16_t>& pcm = Channels[i];

		switch (Codec)
		{
			case 0:
			{
				pos = Data + ChannelInfo[i].SampOffset;

				for (uint32_t j = 0; j < loopEnd; ++j)
				{
					pcm.push_back(Ctx.ReadFixLen(pos, 1) << 8);
				}

				break;
			}

			case 1:
			{
				pos = Data + ChannelInfo[i].SampOffset;

				for (uint32_t j = 0; j < loopEnd; ++j)
				{
					pcm.push_back(Ctx.ReadFixLen(pos, 2, true, true));
				}

				break;
			}

			case 2:
			{
				ChannelInfo[i].AdpcmOffset = ChannelInfo[i].InfoOffset + adpcmOffset;

				pos = Data + ChannelInfo[i].AdpcmOffset;

				for (uint8_t j = 0; j < 16; ++j)
				{
					ChannelInfo[i].DspCoeffs[j] = Ctx.ReadFixLen(pos, 2, true, true);
				}

				DspContext dspCntx{};
				dspCntx.PredScal = Ctx.ReadFixLen(pos, 1);

				if (!Ctx.Assert(pos, 0x0, Ctx.ReadFixLen(pos, 1))) { return false; }

				dspCntx.SampHist1 = Ctx.ReadFixLen(pos, 2, true, true);
				dspCntx.SampHist2 = Ctx.ReadFixLen(pos, 2, true, true);

				DspContext dspLoopCntx{};
				dspLoopCntx.PredScal = Ctx.ReadFixLen(pos, 1);

				if (!Ctx.Assert(pos, 0x0, Ctx.ReadFixLen(pos, 1))) { return false; }

				dspLoopCntx.SampHist1 = Ctx.ReadFixLen(pos, 2, true, true);
				dspLoopCntx.SampHist2 = Ctx.ReadFixLen(pos, 2, true, true);

				ChannelInfo[i].DspCntx = dspCntx;
				ChannelInfo[i].DspLoopCntx = dspLoopCntx;

				pos = Data + ChannelInfo[i].SampOffset;

				int8_t predScal = ChannelInfo[i].DspCntx.PredScal;
				int16_t hist1 = ChannelInfo[i].DspCntx.SampHist1;
				int16_t hist2 = ChannelInfo[i].DspCntx.SampHist2;

				for (uint32_t j = 0; j < ceil(loopEnd / 14.0f); ++j)
				{
					predScal = Ctx.ReadFixLen(pos, 1);
					// The predictor selects one of 8 coefficient pairs, so mask to 3
					// bits: valid data is already 0-7 (identical result), while a
					// corrupt high nibble of 8-15 would otherwise index DspCoeffs
					// (16 entries) out of bounds at pred*2+1.
					int32_t pred = (predScal >> 4) & 0x7;
					int32_t scal = 1 << (predScal & 0xF);
					int16_t coef1 = ChannelInfo[i].DspCoeffs[pred * 2];
					int16_t coef2 = ChannelInfo[i].DspCoeffs[(pred * 2) + 1];

					uint32_t samplesToRead = min<uint32_t>(14, static_cast<uint32_t>(loopEnd - pcm.size()));

					for (uint32_t k = 0; k < samplesToRead; ++k)
					{
						int32_t adpcm;

						if (k % 2 == 0)
						{
							// The first sample of a pair reads its byte without moving past
							// it (the second sample reads the same byte and advances), so
							// the bounds check has to come from here.
							Ctx.CheckBounds(pos, 1);

							adpcm = nibbles[*pos >> 4];
						}
						else
						{
							adpcm = nibbles[Ctx.ReadFixLen(pos, 1) & 0xF];
						}

						int32_t distance = (scal * adpcm) << 11;
						int32_t predicted = (coef1 * hist1) + (coef2 * hist2);
						int32_t corrected = predicted + distance;
						int32_t scaled = (corrected + 1024) >> 11;

						if (scaled < -32768)
						{
							pcm.push_back(-32768);
						}
						else if (scaled > 32767)
						{
							pcm.push_back(32767);
						}
						else
						{
							pcm.push_back(scaled);
						}

						hist2 = hist1;
						hist1 = pcm.back();
					}
				}

				break;
			}

			case 3:
			{
				ChannelInfo[i].AdpcmOffset = ChannelInfo[i].InfoOffset + adpcmOffset;

				pos = Data + ChannelInfo[i].AdpcmOffset;

				// The channel's starting context, then the one at the loop point:
				// a predictor, a step index and a padding byte each. The padding is
				// kept but not asserted: a wave whose pad byte is not zero still
				// decodes, where an Assert here would end the whole wave archive's
				// conversion.
				ImaContext imaCntx{};
				imaCntx.Predictor = Ctx.ReadFixLen(pos, 2, true, true);
				imaCntx.StepIndex = Ctx.ReadFixLen(pos, 1);
				imaCntx.Pad = Ctx.ReadFixLen(pos, 1);

				ImaContext imaLoopCntx{};
				imaLoopCntx.Predictor = Ctx.ReadFixLen(pos, 2, true, true);
				imaLoopCntx.StepIndex = Ctx.ReadFixLen(pos, 1);
				imaLoopCntx.Pad = Ctx.ReadFixLen(pos, 1);

				ChannelInfo[i].ImaCntx = imaCntx;
				ChannelInfo[i].ImaLoopCntx = imaLoopCntx;

				pos = Data + ChannelInfo[i].SampOffset;

				// Like the DSP path, the loop context is carried but not used: the
				// decode runs straight through from the starting context to loopEnd.
				int32_t hist = ChannelInfo[i].ImaCntx.Predictor;

				// The step table has 89 entries, so a step index past 88 (only a
				// corrupt wave has one) is held to the last.
				int32_t stepIndex = min<int32_t>(ChannelInfo[i].ImaCntx.StepIndex, 88);

				uint8_t pair = 0;

				for (uint32_t j = 0; j < loopEnd; ++j)
				{
					int32_t code;

					if (j % 2 == 0)
					{
						// Each byte holds two samples, the low nibble first; this read
						// is the bounds check for both.
						pair = Ctx.ReadFixLen(pos, 1);

						code = pair & 0xF;
					}
					else
					{
						code = pair >> 4;
					}

					int32_t step = imaStepSizes[stepIndex];
					int32_t delta = step >> 3;

					if (code & 1) { delta += step >> 2; }
					if (code & 2) { delta += step >> 1; }
					if (code & 4) { delta += step; }
					if (code & 8) { delta = -delta; }

					hist = clamp(hist + delta, -32768, 32767);
					stepIndex = clamp(stepIndex + imaIndexAdjust[code], 0, 88);

					pcm.push_back(static_cast<int16_t>(hist));
				}

				break;
			}

			default:
			{
				Ctx.Error(Data + infoOffset + 8, "A valid codec identifier", Codec);

				return false;
			}
		}
	}

	// Publish the SF2-path fields the live object exposes (Cbnk reads these).
	ChanCount = chanCount;
	SampleRate = sampleRate;
	LoopStart = loopStart;
	LoopEnd = loopEnd;

	Converted = true;

	return true;
}

bool Cwav::RetainSpans()
{
	RawData.clear();

	// The DATA section is an 8-byte header ('DATA' + its length) and then the
	// payload; only the payload is opaque, the header is rebuilt.
	if (DataSpanLength < 8)
	{
		return false;
	}

	uint64_t start = static_cast<uint64_t>(DataSpanOffset) + 8;
	uint64_t length = DataSpanLength - 8;

	if (start + length > static_cast<uint64_t>(Length))
	{
		return false;
	}

	RawData.assign(Data + start, Data + start + length);

	return true;
}

vector<uint8_t> Cwav::Serialize() const
{
	if (RawData.size() + 8 != DataSpanLength)
	{
		throw logic_error("Cwav::Serialize needs RetainSpans() after Parse()");
	}

	vector<uint8_t> out(static_cast<size_t>(Length), 0);

	// Write the low `bytes` bytes of `value` at absolute offset `off` (little-endian
	// by default, big-endian for the ASCII magics). Held to the file's own length:
	// every offset came off the parsed file, so a write outside it means the model
	// was not a wave Parse accepted.
	auto put = [&](size_t off, uint32_t value, size_t bytes, bool littleEndian = true)
	{
		if (off + bytes > out.size())
		{
			throw out_of_range("Cwav::Serialize: a field lies outside the file");
		}

		for (size_t i = 0; i < bytes; ++i)
		{
			out[off + i] = static_cast<uint8_t>(value >> ((littleEndian ? i : bytes - i - 1) * 8));
		}
	};

	// CWAV header (0x40; the bytes after the DATA reference stay zero).
	put(0x00, 0x43574156, 4, false);   // 'CWAV'
	put(0x04, 0xFEFF, 2);
	put(0x06, 0x40, 2);
	put(0x08, Version, 4);
	put(0x0C, static_cast<uint32_t>(Length), 4);
	put(0x10, 0x2, 4);                 // block count (INFO + DATA)
	put(0x14, 0x7000, 4); put(0x18, InfoOffset, 4); put(0x1C, InfoLength, 4);
	put(0x20, 0x7001, 4); put(0x24, DataSpanOffset, 4); put(0x28, DataSpanLength, 4);

	// INFO: the codec words and loop points, then the channel reference table. The
	// table's offsets are measured from the channel-count word (InfoOffset + 28).
	size_t io = InfoOffset;
	put(io + 0, 0x494E464F, 4, false);   // 'INFO'
	put(io + 4, InfoLength, 4);
	put(io + 8, Codec, 1);
	put(io + 9, SampleMode, 1);
	put(io + 12, SampleRate, 4);
	put(io + 16, LoopStart, 4);
	put(io + 20, LoopEnd, 4);
	put(io + 24, UnalignedLoopStart, 4);
	put(io + 28, ChanCount, 2);

	for (size_t i = 0; i < ChannelInfo.size(); ++i)
	{
		put(io + 32 + i * 8, 0x7100, 4);
		put(io + 32 + i * 8 + 4, ChannelInfo[i].InfoOffset - static_cast<uint32_t>(io + 28), 4);
	}

	// Each channel's record, and (DSP- and IMA-ADPCM) its ADPCM info block. The
	// sample reference is relative to the first byte after the DATA header.
	for (const CwavChan& chan : ChannelInfo)
	{
		size_t cp = chan.InfoOffset;
		put(cp + 0, 0x1F00, 4);
		put(cp + 4, chan.SampOffset - (DataSpanOffset + 8), 4);
		put(cp + 8, chan.AdpcmType, 4);
		put(cp + 12, chan.AdpcmRefWord, 4);

		if (Codec == 2)
		{
			size_t ap = chan.AdpcmOffset;

			for (size_t j = 0; j < 16; ++j)
			{
				put(ap + j * 2, static_cast<uint16_t>(chan.DspCoeffs[j]), 2);
			}

			put(ap + 32, chan.DspCntx.PredScal, 1);
			put(ap + 34, static_cast<uint16_t>(chan.DspCntx.SampHist1), 2);
			put(ap + 36, static_cast<uint16_t>(chan.DspCntx.SampHist2), 2);
			put(ap + 38, chan.DspLoopCntx.PredScal, 1);
			put(ap + 40, static_cast<uint16_t>(chan.DspLoopCntx.SampHist1), 2);
			put(ap + 42, static_cast<uint16_t>(chan.DspLoopCntx.SampHist2), 2);
		}
		else if (Codec == 3)
		{
			size_t ap = chan.AdpcmOffset;

			put(ap + 0, static_cast<uint16_t>(chan.ImaCntx.Predictor), 2);
			put(ap + 2, chan.ImaCntx.StepIndex, 1);
			put(ap + 3, chan.ImaCntx.Pad, 1);
			put(ap + 4, static_cast<uint16_t>(chan.ImaLoopCntx.Predictor), 2);
			put(ap + 6, chan.ImaLoopCntx.StepIndex, 1);
			put(ap + 7, chan.ImaLoopCntx.Pad, 1);
		}
	}

	// DATA: its header, then the retained payload as it was (never re-encoded from
	// the decoded PCM).
	put(DataSpanOffset + 0, 0x44415441, 4, false);   // 'DATA'
	put(DataSpanOffset + 4, DataSpanLength, 4);

	copy(RawData.begin(), RawData.end(), out.begin() + DataSpanOffset + 8);

	return out;
}

void WriteWav(const string& wavName, uint32_t sampleRate, const vector<vector<int16_t>>& channels, bool loop, uint32_t loopStart, uint32_t loopEnd)
{
	uint16_t chanCount = static_cast<uint16_t>(channels.size());

	// The header's byte rate is rate x channels x 2 in 32 bits; a rate that makes it
	// wrap would be written as a header that lies about the file, so refuse it.
	if (static_cast<uint64_t>(sampleRate) * chanCount * 2 > 0xFFFFFFFFull)
	{
		throw runtime_error("could not write file (the sample rate overflows the WAV byte rate): " + wavName);
	}

	uint32_t fmtLength = 16;
	uint16_t waveCodec = 1;
	uint16_t bitsPerSample = 16;
	uint32_t byteRate = (sampleRate * chanCount) * (bitsPerSample / 8);
	uint16_t blockAlign = chanCount * (bitsPerSample / 8);
	uint32_t waveDataLength = static_cast<uint32_t>((channels[0].size() * chanCount) * (bitsPerSample / 8));
	uint32_t length = 36 + waveDataLength;

	uint32_t smplLength = 60;
	uint32_t zero = 0;
	uint32_t sampleLoops = 1;

	if (loop)
	{
		length += 8 + smplLength;
	}

	ofstream ofs(wavName, ofstream::binary);

	ofs.write("RIFF", 4);
	ofs.write(reinterpret_cast<const char*>(&length), 4);
	ofs.write("WAVE", 4);
	ofs.write("fmt ", 4);
	ofs.write(reinterpret_cast<const char*>(&fmtLength), 4);
	ofs.write(reinterpret_cast<const char*>(&waveCodec), 2);
	ofs.write(reinterpret_cast<const char*>(&chanCount), 2);
	ofs.write(reinterpret_cast<const char*>(&sampleRate), 4);
	ofs.write(reinterpret_cast<const char*>(&byteRate), 4);
	ofs.write(reinterpret_cast<const char*>(&blockAlign), 2);
	ofs.write(reinterpret_cast<const char*>(&bitsPerSample), 2);
	ofs.write("data", 4);
	ofs.write(reinterpret_cast<const char*>(&waveDataLength), 4);

	for (size_t i = 0; i < channels[0].size(); ++i)
	{
		for (uint16_t j = 0; j < chanCount; ++j)
		{
			ofs.write(reinterpret_cast<const char*>(&channels[j][i]), 2);
		}
	}

	if (loop)
	{
		ofs.write("smpl", 4);
		ofs.write(reinterpret_cast<const char*>(&smplLength), 4);

		for (uint8_t i = 0; i < 7; ++i)
		{
			ofs.write(reinterpret_cast<const char*>(&zero), 4);
		}

		ofs.write(reinterpret_cast<const char*>(&sampleLoops), 4);

		for (uint8_t i = 0; i < 3; ++i)
		{
			ofs.write(reinterpret_cast<const char*>(&zero), 4);
		}

		ofs.write(reinterpret_cast<const char*>(&loopStart), 4);
		ofs.write(reinterpret_cast<const char*>(&loopEnd), 4);

		for (uint8_t i = 0; i < 2; ++i)
		{
			ofs.write(reinterpret_cast<const char*>(&zero), 4);
		}
	}

	ofs.close();

	// The ofstream was never checked before, so a failed or truncated write still
	// reported success. This only fires on a real I/O error, never on healthy data.
	if (!ofs)
	{
		throw runtime_error("could not write file (write failed or incomplete): " + wavName);
	}
}

void Cwav::ExportWav()
{
	// Nothing here reads through the context; the scope keeps a read added later
	// held to this wave's own buffer.
	ParseContext::ReaderScope reading(Ctx, Frame);

	string wavName = FileName.substr(0, FileName.length() - 5).append("wav");

	WriteWav(wavName, SampleRate, Channels, (SampleMode % 2) != 0, LoopStart, LoopEnd);
}
