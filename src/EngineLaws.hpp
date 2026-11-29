#pragma once

#include <cmath>
#include <cstdint>
#include <vector>

// The engine's own gain laws, read off the 3DS NW4C binary and measured on the
// console, in one place so the offline player (src/play) and the converter's
// wave sound export (Cwsd) apply the SAME law to the same byte. Header-only so
// caesar_core can use it without linking the player.
namespace EngineLaws
{
	// DecibelSquareTable[128] (s16), read BYTE-FOR-BYTE from StreetPass Mii Plaza
	// `code.bin` at vaddr 0x328844 (file offset vaddr-0x100000), the address
	// NW4C-disasm-handoff.md records; identical to the Wii NW4R ogws table. Head and
	// tail match the doc's fingerprint (-723,-722,-721,-651,...,-1,0). A volume byte
	// v is stored here as ~400*log10(v/127) -- tenths of a dB "of the square".
	inline constexpr int16_t DecibelSquareTable[128] =
	{
		-723, -722, -721, -651, -601, -562, -530, -503,
		-480, -460, -442, -425, -410, -396, -383, -371,
		-360, -349, -339, -330, -321, -313, -305, -297,
		-289, -282, -276, -269, -263, -257, -251, -245,
		-239, -234, -229, -224, -219, -214, -210, -205,
		-201, -196, -192, -188, -184, -180, -176, -173,
		-169, -165, -162, -158, -155, -152, -149, -145,
		-142, -139, -136, -133, -130, -127, -125, -122,
		-119, -116, -114, -111, -109, -106, -103, -101,
		-99, -96, -94, -91, -89, -87, -85, -82,
		-80, -78, -76, -74, -72, -70, -68, -66,
		-64, -62, -60, -58, -56, -54, -52, -50,
		-49, -47, -45, -43, -42, -40, -38, -36,
		-35, -33, -31, -30, -28, -27, -25, -23,
		-22, -20, -19, -17, -16, -14, -13, -11,
		-10, -8, -7, -6, -4, -3, -1, 0,
	};

	// Convert a 0..127 volume byte (a note zone's design volume, an expression or
	// track volume) to a LINEAR amplitude gain through the decibel-square domain:
	// amplitude = 10^(DecibelSquareTable[byte]/200). The table follows (v/127)^2 for
	// bytes 2 to 127; bytes 0 and 1 are not that square (it would be 0 and 6e-5) but
	// sit at the table's floor, -723 and -722, about -72 dB. The engine applies
	// value/10 as plain dB on amplitude, so the table's "dB of the square" is a
	// square in amplitude (the /400 byte-linear reading was refuted by console
	// measurement, docs/HISTORY.md). A byte past 127 is held to 127.
	inline float VolumeByteToAmp(int byte)
	{
		int b = byte < 0 ? 0 : (byte > 127 ? 127 : byte);
		float value = static_cast<float>(DecibelSquareTable[b]);

		// The table's lowest value (-723) is above the envelope's -904 floor, so the
		// floor never applies to a volume byte.
		if (value >= 0.0f)
		{
			return 1.0f;
		}

		return std::pow(10.0f, value / 200.0f);
	}

	// The engine's stereo pan curve (disasm Session 8 Q3, MiiPlaza Curve @ 0x2103A8
	// over the SQRT table @ 0x326F04; System Settings carries a byte-identical copy).
	// `p` is the voice pan position, -1 = byte 0 ... 0 = byte 64 ... +1 = byte 127
	// ((byte - 64) / 63). Curve clamps p to [-1, 1], maps it to idx = (int)((p + 1) / 2
	// * 256 + 0.5) (f32, truncating convert) and reads T[idx] from a 257-entry table
	// T[i] = sqrt(1 - i/256). The DSP's lane 0 (gain[0][0], left) is Curve(p) and lane 1
	// (gain[0][1], right) is Curve(-p), so byte 0 is hard LEFT. The table lookup, not
	// a continuous sqrt, is what the console writes: battery DSP read-back at byte 32
	// gave 0.86828 / 0.49608 = T[63] / T[193]. Constant power: left^2 + right^2 = 1 up
	// to the table's grid (centre is 0.70711 on both sides).
	inline float PanCurveGain(float p)
	{
		static const std::vector<float> table = []
		{
			std::vector<float> t(257);

			for (int i = 0; i <= 256; ++i)
			{
				t[static_cast<size_t>(i)] = static_cast<float>(std::sqrt(1.0 - static_cast<double>(i) / 256.0));
			}

			return t;
		}();

		p = p < -1.0f ? -1.0f : (p > 1.0f ? 1.0f : p);

		float x = (p + 1.0f) * 0.5f;
		int idx = static_cast<int>(x * 256.0f + 0.5f);
		idx = idx < 0 ? 0 : (idx > 256 ? 256 : idx);

		return table[static_cast<size_t>(idx)];
	}
}
