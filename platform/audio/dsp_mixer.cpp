// Software DSP mixer: renders the voices JAudio describes in its DSPBuffer
// blocks. Layouts and semantics are derived from the decomp's own JAudio
// source (JASDSPInterface.hpp/.cpp, JASChannel.cpp, JASDSPChannel.cpp,
// JASDriverTables.cpp); see PROTOCOL.md for the evidence behind each choice
// and for what is approximated.
#include "dsp_mixer.h"

#include <atomic>
#include <math.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

namespace {

// ---------------------------------------------------------------------------
// Game-side blocks (host byte order: the CPU writes them field by field).
// Pointer-typed members in the game header are stored here as u32: they hold
// ARAM addresses or sample indices, never host pointers the mixer follows.

struct MixSlot {
	uint16_t bus;     // DSP bus address (connect_table), 0 = unconnected
	uint16_t target;  // Q15 volume the slot ramps to over one subframe
	uint16_t current; // Q15 volume at the start of the subframe (DSP writes back)
	uint16_t level;   // hi: init delay, lo: delay (surround pan delay; ignored)
};

struct Voice {
	uint16_t enabled;          // 0x000
	uint16_t done;             // 0x002 DSP sets when the voice has finished
	uint16_t ratio;            // 0x004 Q12 resampling ratio (0x1000 = 1:1)
	uint8_t volumeClass;       // 0x006 port tag, not the DSP's: PORT_DSPMIX_CLASS_* (written by TChannel::playLogicalChannel)
	uint8_t height;            // 0x007 port tag: a sound effect's height above or below Mario, 0x80 | 1..127 (64 level), 0 none (decomp-patches zzz-audio-08)
	uint16_t resetVpb;         // 0x008 set by playStart: (re)start decoding
	uint16_t endReached;       // 0x00A DSP sets at the end of a one-shot wave
	uint16_t pause;            // 0x00C useConstantSample (setPauseFlag)
	uint16_t delayMax;         // 0x00E setMixerInitDelayMax
	MixSlot slot[6];           // 0x010
	uint8_t pad040[0x10];      // 0x040
	uint16_t amPan;            // 0x050 auto mixer: pan << 8 | dolby
	uint16_t amFx;             // 0x052 auto mixer: fx << 8
	uint16_t amVolCurrent;     // 0x054
	uint16_t amVolTarget;      // 0x056
	uint16_t amEnabled;        // 0x058 useDolbyVolume
	uint8_t distance;          // 0x05A port tag: a sound effect's distance from Mario, 1 + 40 * log2(1 + metres), 0 none (zzz-audio-08)
	uint8_t occlusion;         // 0x05B port tag: how much a wall stands between it and Mario, 0 none to 255 (zzz-audio-08)
	uint8_t width;             // 0x05C port tag: how wide it is (the sea, wind, a crowd), 0 a point to 255 all round (zzz-audio-08)
	uint8_t pad05D[3];         // 0x05D
	int16_t posFrac;           // 0x060
	uint16_t pad062;           // 0x062
	int16_t blockSamples;      // 0x064
	int16_t constantSample;    // 0x066
	int32_t position;          // 0x068
	uint32_t samplesBeforeLoop;// 0x06C
	uint32_t aramAddr;         // 0x070
	uint32_t remaining;        // 0x074
	int16_t resampleHist[4];   // 0x078
	uint16_t firHist[20];      // 0x080
	int16_t iirHist[4];        // 0x0A8 biquad history: x[n-1], x[n-2], y[n-1], y[n-2] (playStart clears it)
	uint16_t afcSamples[16];   // 0x0B0
	int16_t lpHist[2];         // 0x0D0 low-pass history: y[n-1], x[n-1] (the DSP clears it on resetVpb)
	uint8_t pad0D4[0x2C];      // 0x0D4
	uint16_t sourceType;       // 0x100 9 ADPCM4, 5 ADPCM2, 8 PCM8, 16 PCM16, else oscillator (kOsc*)
	uint16_t looping;          // 0x102
	int16_t loopYN1;           // 0x104
	int16_t loopYN2;           // 0x106
	int16_t filterMode;        // 0x108 bit 5: biquad on; low 5 bits: FIR8 length (not applied)
	uint16_t endRequested;     // 0x10A
	uint32_t cpuTicks;         // 0x10C (CPU-owned age counter)
	uint32_t loopStart;        // 0x110 sample index (stored through an s16*)
	uint32_t endPosition;      // 0x114 loop end, or sample count
	uint32_t base;             // 0x118 ARAM byte address of the wave
	int32_t sampleCount;       // 0x11C
	int16_t fir[20];           // 0x120
	int16_t iir[4];            // 0x148 biquad: b1, b2, a1, a2 (Q15; 0x7FFF, 0, 0, 0 = off)
	int16_t lowPass;           // 0x150 distance low-pass coefficient (0 = off)
	uint8_t pad152[0x2E];      // 0x152
};
static_assert(sizeof(Voice) == 0x180, "DSPBuffer is 0x180 bytes");
static_assert(offsetof(Voice, slot) == 0x10, "mixChannels");
static_assert(offsetof(Voice, amPan) == 0x50, "dolbyVoicePosition");
static_assert(offsetof(Voice, posFrac) == 0x60, "currentPosFrac");
static_assert(offsetof(Voice, sourceType) == 0x100, "samplesSourceType");
static_assert(offsetof(Voice, endRequested) == 0x10A, "endRequested");
static_assert(offsetof(Voice, base) == 0x118, "baseAddress");
static_assert(offsetof(Voice, fir) == 0x120, "variableFirCoeffs");

struct FxLine {
	uint16_t mode;      // 0x00 0 = off (config unk0)
	uint16_t length;    // 0x02 delay length in subframes (config unkC)
	uint32_t buffer;    // 0x04 main-memory delay buffer (non-zero = active)
	uint16_t busA;      // 0x08 SEND_TABLE[config unk2]
	int16_t gainA;      // 0x0A Q15
	uint16_t busB;      // 0x0C SEND_TABLE[config unk6]
	int16_t gainB;      // 0x0E Q15
	int16_t taps[8];    // 0x10 Q15 FIR
};
static_assert(sizeof(FxLine) == 0x20, "FXBuffer is 0x20 bytes");

// ---------------------------------------------------------------------------
// Tables

// DSPADPCM_FILTER from the decomp (JASDriverTables.cpp): the AFC predictor
// pairs, Q11. Used when the setup command does not provide a table.
const uint32_t kAdpcmDefault[16] = {
	0x0,        0x08000000, 0x00000800, 0x04000400, 0x1000f800, 0x0e00fa00, 0x0c00fc00, 0x1200f600,
	0x1068f738, 0x12c0f704, 0x1400f400, 0x0800f800, 0x0400fc00, 0xfc000400, 0xfc000000, 0xf8000000,
};

enum { kBuses = 12, kMaxN = 1024, kDirectPcm = 0x21 };

// Oscillator sources (JAudio's noteOnOsc: program 0xF0 + type). They have no
// wave data; the DSP synthesises one period every 32 output samples at ratio
// 0x1000, which is the period JAudio's pitch constant assumes (16736.016 / 32
// = 523 Hz, C5). The pattern sources play 64-sample tables from the setup
// table (DSPRES_FILTER after the resampling taps: a sine, a triangle and two
// clicks). Source 10 (pattern 0 with a step modulated by another buffer) is
// played as plain pattern 0.
enum {
	kOscSquare    = 0,  // 50 % duty, +-0x4000
	kOscSaw       = 1,  // full-scale rising ramp
	kOscSquare25  = 3,  // 25 % duty, +-0x4000
	kOscPattern1  = 4,
	kOscPattern0  = 7,
	kOscPattern0V = 10,
	kOscPattern2  = 11,
	kOscPattern3  = 12,
};

// Bus addresses in DSP DRAM, indexed as JASDSPInterface's connect_table.
const uint16_t kBusAddr[kBuses] = { 0x0000, 0x0D00, 0x0D60, 0x0DC0, 0x0E20, 0x0E80,
	                                0x0EE0, 0x0CA0, 0x0F40, 0x0FA0, 0x0B00, 0x09A0 };

int bus_index(uint16_t addr)
{
	for (int i = 1; i < kBuses; i++)
		if (kBusAddr[i] == addr)
			return i;
	return 0;
}

// Per-class gains (percent): the settings menu changes them on the game's thread, the mixer reads
// them once per subframe. A class starts at 100, which leaves its samples untouched.
const int kUnityGain = 32768; // Q15
struct ClassPercent {
	std::atomic<int> percent;
	constexpr ClassPercent() : percent(100) { }
} gClassPercent[PORT_DSPMIX_CLASSES];

struct Decoder {
	float occLp;     // the occlusion's low pass (Surround Enhanced/Atmos): its last output
	float occAmount; // and how much, eased toward the voice's occlusion byte
	bool active;
	bool ended;       // one-shot source ran out
	int tail;         // samples pulled past the end (window flush)
	uint32_t idx;     // next source sample to decode
	int32_t h1, h2;   // ADPCM history
	uint32_t frame;   // cached frame header index (+1; 0 = none)
	uint8_t header;
	uint32_t remaining; // direct PCM: samples left to pull
	uint32_t written;   // remainingLength as last written back
	uint32_t startTick; // trace: subframe the voice started
	int16_t win[4];   // x[n-1], x[n], x[n+1], x[n+2]
	uint32_t frac;    // Q16 position between win[1] and win[2]
	uint32_t phase;   // oscillators: Q22 position in the period
	uint64_t filterSig; // trace: the filter settings last logged
};

struct State {
	Voice* voices;
	uint32_t nvoices;
	FxLine* fx;
	int16_t res[64 * 4];
	int16_t pattern[4][64]; // oscillator patterns (setup table, after res)
	int16_t coef[16][2];
	port_dspmix_aram_fn aram;
	Decoder dec[64];
	int32_t bus[kBuses][kMaxN];
	// the surround output's other speakers (PORT_BED_*: centre, sides, backs, tops), past the front pair
	int32_t bed[PORT_BED_COUNT][kMaxN];
	bool bedWanted; // the output plays them (ai.cpp)
	bool enhanced;  // and the Surround setting is Enhanced or Atmos: voices placed round the listener, reverb behind too
	// Atmos (the Surround setting, with Windows' spatial sound): each placed voice kept apart, with its
	// direction, for an object of its own (ai.cpp, spatial_win.cpp)
	bool atmos;
	int32_t obj[PORT_OBJECTS][kMaxN];
	uint16_t objPos[PORT_OBJECTS]; // az << 8 | el (0 none), as port_audio_objects has it
	uint8_t objDist[PORT_OBJECTS]; // its distance byte (Voice::distance)
	uint64_t objOn;
	port_dspmix_mram_fn mram;
	uint32_t fxBuffer[4];
	uint32_t fxLength[4];
	uint32_t fxPos[4];
	int32_t fxHist[4][8];
	int active;
	int gainFrom[PORT_DSPMIX_CLASSES]; // Q15: each class's gain at the start and the end of this subframe
	int gainTo[PORT_DSPMIX_CLASSES];
	bool gainSeen;                      // gainTo holds the last subframe's gain
	int masterShift; // master level fixed point: Q15 (measured against retail, PROTOCOL.md)
	int slotShift;   // mixChannels volume fixed point: Q13 (measured against retail, PROTOCOL.md)
	bool fxOff;
	bool filtersOff;
	bool warnedFir;
	bool trace;
	uint32_t traceTick;
	bool warnedSource;
} g;

void build_default_resampler()
{
	// Catmull-Rom weights for x[n-1..n+2], Q15. Only used without the game's
	// DSPRES_FILTER (the WAV test).
	for (int p = 0; p < 64; p++) {
		double t = p / 64.0, t2 = t * t, t3 = t2 * t;
		double w[4] = { -0.5 * t3 + t2 - 0.5 * t, 1.5 * t3 - 2.5 * t2 + 1.0, -1.5 * t3 + 2.0 * t2 + 0.5 * t,
			            0.5 * t3 - 0.5 * t2 };
		for (int k = 0; k < 4; k++)
			g.res[p * 4 + k] = (int16_t)lrint(w[k] * 32767.0);
	}
}

void build_default_patterns()
{
	// The game's patterns 0 and 1 (a sine and a triangle); the clicks in 2
	// and 3 are left silent. Only used without the game's table.
	memset(g.pattern, 0, sizeof g.pattern);
	for (int i = 0; i < 64; i++) {
		g.pattern[0][i] = (int16_t)lrint(sin(i * M_PI / 32) * 32767.0);
		int t           = (i < 16 ? i : i < 48 ? 32 - i : i - 64) * 2048;
		g.pattern[1][i] = (int16_t)(t > 32767 ? 32767 : t < -32767 ? -32767 : t);
	}
}

void load_adpcm_table(const uint32_t* t)
{
	for (int i = 0; i < 16; i++) {
		g.coef[i][0] = (int16_t)(t[i] >> 16);
		g.coef[i][1] = (int16_t)(t[i] & 0xFFFF);
	}
}

inline int32_t sat16(int32_t v) { return v < -32768 ? -32768 : v > 32767 ? 32767 : v; }

// What a voice's volume follows: the music setting for a stream (direct PCM) and for a voice a BGM
// sequence started (the game's tag), the SFX setting for the rest.
int voice_class(const Voice& v)
{
	return v.sourceType == kDirectPcm || v.volumeClass == PORT_DSPMIX_CLASS_MUSIC ? PORT_DSPMIX_CLASS_MUSIC
	                                                                           : PORT_DSPMIX_CLASS_SFX;
}

// The gains for this subframe: the settings' values now, ramped to from the last subframe's, so a
// change made while a sound plays does not click.
void begin_class_gains()
{
	for (int c = 0; c < PORT_DSPMIX_CLASSES; c++) {
		// a mod's music playing (port_clips.cpp): the game's own music silent meanwhile, faded
		const int to = c == PORT_DSPMIX_CLASS_MUSIC && port_music_active() ? 0 : port_dspmix_class_gain(c);
		g.gainFrom[c] = g.gainSeen ? g.gainTo[c] : to;
		g.gainTo[c]   = to;
	}
	g.gainSeen = true;
}

// Scale a voice's source samples by its class's gain before they go to any send, so its dry level
// and its FX sends (the reverb it feeds) follow the setting together.
void apply_class_gain(const Voice& v, int32_t* src, int n)
{
	const int c = voice_class(v);
	const int32_t from = g.gainFrom[c], to = g.gainTo[c];
	if (from == kUnityGain && to == kUnityGain)
		return;
	for (int k = 0; k < n; k++) {
		const int32_t gain = from + (to - from) * (k + 1) / n;
		src[k]             = (int32_t)(((int64_t)src[k] * gain) >> 15);
	}
}

const uint8_t* aram(uint32_t addr) { return g.aram ? g.aram(addr) : NULL; }

// ---------------------------------------------------------------------------
// Source decoding (one sample at a time; ADPCM frames are 16 samples).

int32_t decode_at(Decoder& d, const Voice& v)
{
	uint32_t i = d.idx;
	switch (v.sourceType) {
	case 9:
	case 5: {
		// AFC ADPCM: per 16-sample frame one header byte (high nibble: scale
		// exponent, low nibble: predictor index into the ADPCM table), then
		// 16 signed 4-bit (9-byte frames) or 2-bit (5-byte frames) residuals.
		const uint32_t fbytes = v.sourceType;
		uint32_t f            = i >> 4;
		const uint8_t* p      = aram(v.base + f * fbytes);
		if (!p)
			return 0;
		int k = i & 15, r;
		if (fbytes == 9) {
			uint8_t b = p[1 + (k >> 1)];
			r         = (k & 1) ? (b & 0xF) : (b >> 4);
			r         = (r ^ 8) - 8;
		} else {
			uint8_t b = p[1 + (k >> 2)];
			r         = (b >> (6 - 2 * (k & 3))) & 3;
			r         = ((r ^ 2) - 2) * 4; // 2-bit residual on the 4-bit scale
		}
		int scale = p[0] >> 4, pi = p[0] & 0xF;
		int32_t s = ((int32_t)(r << scale) << 11) + g.coef[pi][0] * d.h1 + g.coef[pi][1] * d.h2;
		s         = sat16(s >> 11);
		d.h2      = d.h1;
		d.h1      = s;
		return s;
	}
	case 8: {
		const uint8_t* p = aram(v.base + i);
		return p ? (int8_t)p[0] * 256 : 0;
	}
	case 16: {
		const uint8_t* p = aram(v.base + i * 2); // PCM16 waves are big-endian in ARAM
		return p ? (int16_t)((p[0] << 8) | p[1]) : 0;
	}
	case kDirectPcm:
		// Stream voices (JAInter::StreamLib::Play_DirectPCM): a ring of host-
		// order s16 in main memory, filled by the CPU's AFC decoder.
		return v.base ? ((const int16_t*)(uintptr_t)v.base)[i] : 0;
	}
	return 0;
}

int32_t pull(Decoder& d, const Voice& v)
{
	if (d.ended) {
		d.tail++;
		return 0;
	}
	if (v.sourceType == kDirectPcm) {
		// endPosition is the ring length in 16.16; remainingLength counts the
		// samples still to play (0xFFFFFFFF: endless, a looping stream).
		uint32_t ring = v.endPosition >> 16;
		if (d.remaining == 0 || !ring) {
			d.ended = true;
			d.tail  = 1;
			return 0;
		}
		if (d.remaining != 0xFFFFFFFFu)
			d.remaining--;
		if (d.idx >= ring)
			d.idx = 0;
		int32_t s = decode_at(d, v);
		d.idx++;
		return s;
	}
	if (d.idx >= v.endPosition) {
		if (v.looping && v.loopStart < v.endPosition) {
			if (v.sourceType == 9 || v.sourceType == 5) {
				// The stored loop history is y[-1], y[-2] of the ADPCM frame
				// that holds the loop start (verified against every looped
				// wave on the disc: tests/audio_test). Resume at that frame
				// and decode up to the loop start so the period stays exact.
				d.idx = v.loopStart & ~15u;
				d.h1  = v.loopYN1;
				d.h2  = v.loopYN2;
				while (d.idx < v.loopStart) {
					decode_at(d, v);
					d.idx++;
				}
			} else {
				d.idx = v.loopStart;
			}
		} else {
			d.ended = true;
			d.tail  = 1;
			return 0;
		}
	}
	int32_t s = decode_at(d, v);
	d.idx++;
	return s;
}

int pattern_index(uint16_t type)
{
	switch (type) {
	case kOscPattern0:
	case kOscPattern0V: return 0;
	case kOscPattern1: return 1;
	case kOscPattern2: return 2;
	case kOscPattern3: return 3;
	}
	return -1;
}

bool is_oscillator(uint16_t type)
{
	return type == kOscSquare || type == kOscSaw || type == kOscSquare25 || pattern_index(type) >= 0;
}

void start(Decoder& d, const Voice& v)
{
	memset(&d, 0, sizeof d);
	d.active    = true;
	d.remaining = v.remaining;
	d.written   = v.remaining;
	if (is_oscillator(v.sourceType))
		return; // no source data: the phase starts at 0
	d.win[0] = 0;
	for (int k = 1; k < 4; k++)
		d.win[k] = (int16_t)pull(d, v);
}

bool supported(uint16_t type)
{
	return type == 9 || type == 5 || type == 8 || type == 16 || type == kDirectPcm || is_oscillator(type);
}

// Synthesise `n` samples of an oscillator voice. The phase is Q22 per period
// (64 pattern samples of Q16), stepping ratio << 5 per output sample: 32
// samples a period at 0x1000. No resampling filter is applied.
void oscillate(Decoder& d, const Voice& v, int32_t* out, int n)
{
	const uint32_t step = (uint32_t)v.ratio << 5, mask = (1u << 22) - 1;
	const int pi        = pattern_index(v.sourceType);
	uint32_t ph         = d.phase;
	for (int k = 0; k < n; k++) {
		switch (v.sourceType) {
		case kOscSquare: out[k] = (ph >> 21) & 1 ? -0x4000 : 0x4000; break;
		case kOscSquare25: out[k] = (ph >> 20) & 3 ? -0x4000 : 0x4000; break;
		case kOscSaw: out[k] = (int16_t)(ph >> 6); break;
		default: out[k] = g.pattern[pi][ph >> 16]; break;
		}
		ph = (ph + step) & mask;
	}
	d.phase = ph;
}

// Resample `n` samples of voice `v` into out; returns the number produced
// before a one-shot source ran dry (the rest is zero-filled).
int resample(Decoder& d, const Voice& v, int32_t* out, int n)
{
	uint32_t step = (uint32_t)v.ratio << 4; // Q12 -> Q16
	int k;
	for (k = 0; k < n; k++) {
		if (d.ended && d.tail > 2)
			break;
		const int16_t* c = &g.res[(d.frac >> 10) * 4];
		out[k]           = (c[0] * d.win[0] + c[1] * d.win[1] + c[2] * d.win[2] + c[3] * d.win[3]) >> 15;
		d.frac += step;
		while (d.frac >= 0x10000) {
			d.frac -= 0x10000;
			d.win[0] = d.win[1];
			d.win[1] = d.win[2];
			d.win[2] = d.win[3];
			d.win[3] = (int16_t)pull(d, v);
		}
	}
	for (int j = k; j < n; j++)
		out[j] = 0;
	return k;
}

// The voice filters the microcode runs on a voice's resampled samples before
// any send, in its order: the one-pole distance low-pass, then the biquad.
// Both follow Dolphin's Zelda HLE (ApplyLowPassFilter, ApplyBiquadFilter),
// sample for sample, including the s16 saturation of every output. JAudio
// writes them from a track's IIR parameters (JASChannel.cpp __UpdateJcToDSP:
// setIIRFilterParam, setFilterMode, setDistFilter); sequences pick a row of
// Player::CUTOFF_TO_IIR_TABLE with the IIR cutoff command. Sunshine's sound
// effects do that from MSSeCallBack::setParameterSeqSync (sync 12 and 13),
// which answers 0x7F minus MSSeCallBack::smWaterFilter: 0x78 while the camera
// is under water (TMap, setWaterCameraFir), so effects are muffled there.
// The variable FIR8 (filterMode's low bits) is not applied: Dolphin does not
// implement it either.
void low_pass(Voice& v, bool reset, int32_t* src, int n)
{
	int32_t yn1 = reset ? 0 : v.lpHist[0], xn1 = reset ? 0 : v.lpHist[1];
	const int32_t coeff = (uint16_t)v.lowPass; // 9.7
	for (int k = 0; k < n; k++) {
		const int32_t xn0 = sat16(src[k]);
		const int32_t yn0 = (int32_t)sat16((int32_t)((((int64_t)(xn0 - xn1) * coeff) >> 7) + yn1));
		src[k]            = yn0;
		yn1               = yn0;
		xn1               = xn0;
	}
	v.lpHist[0] = (int16_t)yn1;
	v.lpHist[1] = (int16_t)xn1;
}

bool biquad_on(const Voice& v)
{
	return (v.filterMode & 0x20)
	    && (v.iir[0] != 0x7FFF || v.iir[1] != 0 || v.iir[2] != 0 || v.iir[3] != 0);
}

void biquad(Voice& v, int32_t* src, int n)
{
	int32_t xn1 = v.iirHist[0], xn2 = v.iirHist[1], yn1 = v.iirHist[2], yn2 = v.iirHist[3];
	const int32_t b1 = v.iir[0], b2 = v.iir[1], a1 = v.iir[2], a2 = v.iir[3];
	for (int k = 0; k < n; k++) {
		const int32_t xn0 = sat16(src[k]);
		const int64_t acc = (int64_t)b1 * xn1 + (int64_t)b2 * xn2 + (int64_t)a1 * yn1 + (int64_t)a2 * yn2;
		const int64_t q   = acc >> 15;
		const int32_t yn0 = q < -32768 ? -32768 : q > 32767 ? 32767 : (int32_t)q;
		src[k]            = yn0;
		xn2               = xn1;
		xn1               = xn0;
		yn2               = yn1;
		yn1               = yn0;
	}
	v.iirHist[0] = (int16_t)xn1;
	v.iirHist[1] = (int16_t)xn2;
	v.iirHist[2] = (int16_t)yn1;
	v.iirHist[3] = (int16_t)yn2;
}

void apply_filters(int vi, Voice& v, Decoder& d, bool reset, int32_t* src, int n)
{
	const bool on = v.lowPass != 0 || biquad_on(v) || (v.filterMode & 0x1F);
	if (g.trace) {
		// Logged when a voice's filters change, and once when they turn off.
		uint64_t sig = on ? (uint64_t)(uint16_t)v.filterMode << 48 | (uint64_t)(uint16_t)v.lowPass << 32
		                        | (uint64_t)(uint16_t)v.iir[0] << 16 | (uint16_t)v.iir[2]
		                  : 0;
		if (sig != d.filterSig) {
			d.filterSig = sig;
			fprintf(stderr, "[audio] voice %2d filter: mode 0x%02x iir %04x %04x %04x %04x lowpass %04x %s\n", vi,
			        (uint16_t)v.filterMode, (uint16_t)v.iir[0], (uint16_t)v.iir[1], (uint16_t)v.iir[2],
			        (uint16_t)v.iir[3], (uint16_t)v.lowPass, voice_class(v) == PORT_DSPMIX_CLASS_MUSIC ? "music" : "sfx");
		}
	}
	if (!on || g.filtersOff)
		return;
	if ((v.filterMode & 0x1F) && !g.warnedFir) {
		g.warnedFir = true;
		fprintf(stderr, "[audio] FIR8 voice filter (length %d) is not applied\n", v.filterMode & 0x1F);
	}
	if (v.lowPass != 0)
		low_pass(v, reset, src, n);
	if (biquad_on(v))
		biquad(v, src, n);
}

// `shift` is the volume's fixed point: 13 for mixChannels sends (so JAudio's
// MAX_MIXERLEVEL, gain x 16384, is 2.0), 15 for the auto mixer (volume x
// 32767.5). Both measured against retail (PROTOCOL.md, Levels).
void mix_slot(int32_t* bus, const int32_t* src, int n, int32_t cur, int32_t tgt, int shift)
{
	if (cur == 0 && tgt == 0)
		return;
	for (int k = 0; k < n; k++) {
		int32_t vol = cur + (tgt - cur) * (k + 1) / n;
		bus[k] += (int32_t)(((int64_t)src[k] * vol) >> shift);
	}
}

// A direction's gains on the surround output's speakers (constant power): azimuth (radians, 0 ahead,
// + right) between the two nearest ear-level speakers, and a part of it on the two nearest top ones by its
// elevation (radians, + up). gains[0], [1]: front left, right; gains[2 + PORT_BED_*]: the others.
// ai.cpp: Surround Enhanced and Atmos's strengths in percent (0 music spread, 1 walls, 2 Doppler, 3 room echo)
extern "C" int port_surround_strength(int which) __attribute__((weak));
static double strength(int which) { return port_surround_strength ? port_surround_strength(which) / 100.0 : (which == 0 ? 0.75 : 1.0); }

// The Dynamic Range setting: a compressor over the whole output (every speaker and Atmos object, one gain),
// so loud sounds come down and, with its make-up gain, quiet ones up. Its level is the subframe's power
// over all of them (2.5 ms), eased in quickly (5 ms) and out slowly (250 ms); a peak never past full.
struct DynamicRange {
	float thresholdDb, ratio, makeupDb;
};
static const DynamicRange kDynamicRange[5] = {
	{0, 1, 0},          // Maximum: the game's own
	{-18, 1.5f, 2.0f},  // Wide
	{-22, 2.0f, 4.0f},  // Medium
	{-26, 3.0f, 7.0f},  // Narrow
	{-30, 5.0f, 10.0f}, // Midnight
};
static float g_drLevelDb = -90.0f, g_drGain = 1.0f;
static void compress(int n, int32_t master);

// ai.cpp: the Dynamic Range setting (0 Maximum, the game's own; 1 Wide, 2 Medium, 3 Narrow, 4 Midnight) and
// the Azimuth setting (degrees a sound at Mario's side is placed at, 30 to 90; 90 the game's)
extern "C" int port_audio_dynamic_range(void) __attribute__((weak));
extern "C" int port_audio_azimuth(void) __attribute__((weak));

// A placed sound's direction with the Azimuth setting: the front half (to the sides) narrowed to `azimuth`
// degrees each way, the back half stretched to meet behind
static double azimuth_turn(double az)
{
	const int set = port_audio_azimuth ? port_audio_azimuth() : 90;
	if (set >= 90 || set <= 0)
		return az;
	const double A = set * M_PI / 180.0, a = fabs(az), sgn = az < 0 ? -1.0 : 1.0;
	return sgn * (a <= M_PI / 2 ? a * (A / (M_PI / 2)) : A + (a - M_PI / 2) * ((M_PI - A) / (M_PI / 2)));
}

// How enclosed the room round Mario is, 0 open air to 1 a cave (MSHandle, zzz-audio-08): the reverb's
// send in Surround Enhanced/Atmos is scaled by it, softer in the open, more in caves and rooms
static std::atomic<float> g_room{-1.0f};
extern "C" void port_audio_set_room(float enclosed) { g_room.store(enclosed < 0 ? -1.0f : enclosed > 1 ? 1 : enclosed, std::memory_order_relaxed); }
static double room_send()
{
	const float r = g_room.load(std::memory_order_relaxed);
	const double k = r < 0 ? 0.0 : (0.7 + 0.6 * r) - 1.0; // unknown: as the game has it
	const double s = 1.0 + k * strength(3);                // the Surround Room Echo setting
	return s < 0.1 ? 0.1 : s;
}

// The music's gains (power kept) at the front, beside and behind you for a spread of `amount` (0 the
// front only, 1 the Surround Music setting's 100, 2 its 200): its stereo pair carried to the sides and backs
extern "C" void port_music_spread(double amount, double* front, double* side, double* rear)
{
	double a  = amount < 0 ? 0 : amount > 2 ? 2 : amount;
	double sp = 0.30 * a, bp = 0.20 * a; // power beside and behind
	if (sp + bp > 0.8) {
		const double k = 0.8 / (sp + bp);
		sp *= k, bp *= k;
	}
	*front = sqrt(1.0 - sp - bp), *side = sqrt(sp), *rear = sqrt(bp);
}

// A wide sound's gains: its place's spread over every speaker by `w` (0 a point, 1 all round), its
// power kept
static void widen(double* gains, double w)
{
	if (w <= 0.0)
		return;
	static const int ring[7] = {0, 1, 2 + PORT_BED_C, 2 + PORT_BED_SL, 2 + PORT_BED_SR, 2 + PORT_BED_BL, 2 + PORT_BED_BR};
	double all[2 + PORT_BED_COUNT] = {0};
	for (int i = 0; i < 7; i++)
		all[ring[i]] = 1.0 / 7.0; // (power)
	for (int i = 0; i < 2 + PORT_BED_COUNT; i++)
		gains[i] = sqrt((1.0 - w) * gains[i] * gains[i] + w * all[i]);
}

void place(double az, double el, double* gains)
{
	for (int i = 0; i < 2 + PORT_BED_COUNT; i++)
		gains[i] = 0.0;
	const double d = M_PI / 180.0;
	// the ear-level ring, round from ahead: centre, front right, side right, back right, back left, side
	// left, front left (as 7.1 has them)
	static const double ringAz[7] = {0, 30, 90, 150, 210, 270, 330};
	static const int ringCh[7]    = {2 + PORT_BED_C, 1, 2 + PORT_BED_SR, 2 + PORT_BED_BR, 2 + PORT_BED_BL, 2 + PORT_BED_SL, 0};
	static const double topAz[4]  = {45, 135, 225, 315};
	static const int topCh[4]     = {2 + PORT_BED_TFR, 2 + PORT_BED_TBR, 2 + PORT_BED_TBL, 2 + PORT_BED_TFL};
	double a = fmod(az / d, 360.0);
	if (a < 0)
		a += 360.0;
	const double up = el > 0 ? sin(el) : 0.0, level = el > 0 ? cos(el) : 1.0;
	for (int i = 0; i < 7; i++) {
		const double a0 = ringAz[i], a1 = i + 1 < 7 ? ringAz[i + 1] : 360.0;
		if (a >= a0 && a < a1) {
			const double t = (a - a0) / (a1 - a0);
			gains[ringCh[i]] += level * cos(t * M_PI / 2);
			gains[ringCh[(i + 1) % 7]] += level * sin(t * M_PI / 2);
			break;
		}
	}
	if (up > 0.0) {
		double b = a - 45.0;
		if (b < 0)
			b += 360.0;
		const int i   = (int)(b / 90.0) % 4;
		const double t = (b - i * 90.0) / 90.0;
		gains[topCh[i]] += up * cos(t * M_PI / 2);
		gains[topCh[(i + 1) % 4]] += up * sin(t * M_PI / 2);
	}
	(void)topAz;
}

void render_voice(int vi, int n)
{
	Voice& v   = g.voices[vi];
	Decoder& d = g.dec[vi];
	const bool reset = v.resetVpb != 0;
	if (v.resetVpb) {
		v.resetVpb = 0;
		d.active   = false;
		if (g.trace)
			fprintf(stderr,
			        "[audio] voice %2d start: src %2u base 0x%06x ratio 0x%04x loop %u [%u,%u) n %d vol "
			        "%04x/%04x/%04x/%04x bus %03x/%03x/%03x/%03x am %u %s\n",
			        vi, v.sourceType, v.base, v.ratio, v.looping, v.loopStart, v.endPosition, v.sampleCount,
			        v.slot[0].target, v.slot[1].target, v.slot[2].target, v.slot[3].target, v.slot[0].bus,
			        v.slot[1].bus, v.slot[2].bus, v.slot[3].bus, v.amEnabled,
			        voice_class(v) == PORT_DSPMIX_CLASS_MUSIC ? "music" : "sfx");
	}
	bool stopping = v.endRequested != 0;
	if (!supported(v.sourceType)) {
		if (!g.warnedSource) {
			g.warnedSource = true;
			fprintf(stderr, "[audio] source type %u is not supported\n", v.sourceType);
		}
		if (stopping)
			v.done = 1;
		return;
	}
	if (!d.active) {
		start(d, v);
		d.startTick = g.traceTick;
	} else if (v.sourceType == kDirectPcm && v.remaining != d.written)
		d.remaining = v.remaining;
	d.written   = v.remaining; // the CPU rewrote the count (endless streams)
	if (v.pause) {
		if (stopping)
			v.done = 1;
		return;
	}
	int32_t src[kMaxN];
	int got;
	if (is_oscillator(v.sourceType)) {
		oscillate(d, v, src, n);
		got = n; // endless: only a stop request finishes it
	} else {
		got = resample(d, v, src, n);
	}
	apply_filters(vi, v, d, reset, src, n);
	apply_class_gain(v, src, n);
	g.active++;
	if (reset)
		d.occLp = 0, d.occAmount = 0;
	// Surround Enhanced/Atmos: a sound behind a wall heard dull and softer (its reverb not: rooms still
	// carry it). dry: what goes straight to the speakers.
	int32_t dryBuf[kMaxN];
	const int32_t* dry = src;
	if (g.enhanced && v.amEnabled && (v.height & 0x80) && ((v.occlusion && strength(1) > 0) || d.occAmount > 0.002f)) {
		float want = (float)(v.occlusion / 255.0 * strength(1)); // the Surround Walls setting
		want       = want > 1.0f ? 1.0f : want;
		d.occAmount += (want - d.occAmount) * 0.12f; // eased over about 20 ms a step (no clicks)
		const float o   = d.occAmount;
		const float cut = 16000.0f * powf(0.06f, o); // 16 kHz open to about 1 kHz fully behind
		const float a   = 1.0f - expf(-2.0f * (float)M_PI * cut / 32000.0f);
		const float gain = 1.0f - 0.6f * o;
		float y         = d.occLp;
		for (int k = 0; k < n; k++) {
			y += a * ((float)src[k] - y);
			dryBuf[k] = (int32_t)(y * gain);
		}
		d.occLp = y;
		dry     = dryBuf;
	}

	if (v.amEnabled) {
		// Auto mixer (mix config 0xFFFF): volume ramp, sine-law pan, fx send.
		int32_t cur = v.amVolCurrent, tgt = stopping ? cur / 2 : v.amVolTarget;
		if (stopping) {
			v.amVolTarget = (uint16_t)tgt;
			v.done = tgt == 0;
		}
		// Sunshine's early Zelda DSP uses a Q16 auto-mixer reverb factor.
		// Normalising its high byte to 127 doubled the wet send (and made
		// short footsteps leave an unusually prominent ringing tail).
		double pan = (v.amPan >> 8) / 127.0, fx = v.amFx / 65536.0;
		if (g.enhanced)
			fx *= room_send();
		double gl = cos(pan * M_PI / 2), gr = sin(pan * M_PI / 2);
		// Surround (the option menu's): the low byte is the voice's place front (0) to back (127); the
		// microcode splits it by a sine law between the front pair and the back pair (bus 8 left, bus 9
		// right), as Dolphin's Zelda HLE reads it. In stereo and mono JAudio leaves it 0: all front.
		const double back = (v.amPan & 0x7F) / 127.0, gf = cos(back * M_PI / 2), gb = sin(back * M_PI / 2);
		int32_t lc = (int32_t)(cur * gl), lt = (int32_t)(tgt * gl);
		int32_t rc = (int32_t)(cur * gr), rt = (int32_t)(tgt * gr);
		if (g.enhanced && (v.height & 0x80)) {
			// a sound effect whose place round Mario is known (surround): its own direction on the output's
			// speakers. Pan gives left and right, the front/back byte ahead or behind, the height byte up.
			const double x = pan * 2.0 - 1.0, y = cos(back * M_PI);
			const double az = azimuth_turn(atan2(x, y)), el = (((int)(v.height & 0x7F)) - 64) / 63.0 * (M_PI / 2);
			const double w = v.width / 255.0;
			if (g.atmos && vi < PORT_OBJECTS && w < 0.35) { // its own object (a wide one stays spread): the whole voice, and where it is
				mix_slot(g.obj[vi], dry, n, cur, tgt, 15);
				g.objDist[vi] = v.distance;
				double a = fmod(az / (2 * M_PI), 1.0);
				if (a < 0)
					a += 1.0;
				const int ab = (int)(a * 256.0) & 0xFF, eb = 1 + (int)((el / M_PI + 0.5) * 254.0);
				g.objPos[vi] = (uint16_t)(ab << 8 | (eb < 1 ? 1 : eb > 255 ? 255 : eb));
				g.objOn |= 1ull << vi;
				goto sent;
			}
			double gains[2 + PORT_BED_COUNT];
			place(az, el, gains);
			widen(gains, w);
			mix_slot(g.bus[1], dry, n, (int32_t)(cur * gains[0]), (int32_t)(tgt * gains[0]), 15);
			mix_slot(g.bus[2], dry, n, (int32_t)(cur * gains[1]), (int32_t)(tgt * gains[1]), 15);
			for (int c = 0; c < PORT_BED_COUNT; c++)
				if (gains[2 + c] > 0.001)
					mix_slot(g.bed[c], dry, n, (int32_t)(cur * gains[2 + c]), (int32_t)(tgt * gains[2 + c]), 15);
		} else {
			if (gb > 0.0) {
				mix_slot(g.bus[8], src, n, (int32_t)(lc * gb), (int32_t)(lt * gb), 15);
				mix_slot(g.bus[9], src, n, (int32_t)(rc * gb), (int32_t)(rt * gb), 15);
			}
			mix_slot(g.bus[1], src, n, (int32_t)(lc * gf), (int32_t)(lt * gf), 15);
			mix_slot(g.bus[2], src, n, (int32_t)(rc * gf), (int32_t)(rt * gf), 15);
		}
	sent:
		mix_slot(g.bus[5], src, n, (int32_t)(lc * fx), (int32_t)(lt * fx), 15);
		mix_slot(g.bus[6], src, n, (int32_t)(rc * fx), (int32_t)(rt * fx), 15);
		v.amVolCurrent = (uint16_t)tgt;
	} else {
		bool released = true;
		// Surround Enhanced and Atmos: the music beside and behind you too (Surround Music)
		const bool music = g.enhanced && voice_class(v) == PORT_DSPMIX_CLASS_MUSIC && strength(0) > 0;
		double mf = 1, ms = 0, mr = 0;
		if (music)
			port_music_spread(strength(0), &mf, &ms, &mr);
		for (int s = 0; s < 6; s++) {
			MixSlot& m  = v.slot[s];
			int b       = bus_index(m.bus);
			int32_t tgt = stopping ? (int16_t)m.current / 2 : (int16_t)m.target;
			if (stopping) {
				m.target = (uint16_t)tgt;
				released = released && tgt == 0;
			}
			if (b && music && (b == 1 || b == 2)) { // the music, spread round you (Surround Music)
				const int bl = b == 1 ? PORT_BED_SL : PORT_BED_SR, bb = b == 1 ? PORT_BED_BL : PORT_BED_BR;
				const int32_t c = (int16_t)m.current;
				mix_slot(g.bus[b], src, n, (int32_t)(c * mf), (int32_t)(tgt * mf), g.slotShift);
				mix_slot(g.bed[bl], src, n, (int32_t)(c * ms), (int32_t)(tgt * ms), g.slotShift);
				mix_slot(g.bed[bb], src, n, (int32_t)(c * mr), (int32_t)(tgt * mr), g.slotShift);
			} else if (b)
				mix_slot(g.bus[b], src, n, (int16_t)m.current, tgt, g.slotShift);
			m.current = (uint16_t)tgt;
		}
		if (stopping)
			v.done = released;
	}
	if (v.sourceType == kDirectPcm) {
		// The CPU paces its decoder from these (Get_DirectPCM_*): position of
		// the sample being played, samples left before the ring wraps, and
		// samples left to play. The window reads 3 samples ahead.
		uint32_t ring   = v.endPosition >> 16;
		uint32_t center = ring ? (d.idx + ring * 2 - 3) % ring : 0;
		v.position          = (int32_t)(center << 16);
		v.samplesBeforeLoop = (ring - center) << 16;
		if (v.remaining != 0xFFFFFFFFu)
			v.remaining = d.ended ? 0 : d.remaining + 3;
		d.written = v.remaining;
	} else {
		v.position = (int32_t)d.idx;
	}
	v.posFrac = (int16_t)(is_oscillator(v.sourceType) ? d.phase >> 6 : d.frac & 0xFFFF);
	if (got < n || (d.ended && d.tail > 2)) {
		v.endReached = 1;
		v.done       = 1;
	}
	if (v.done && g.trace)
		fprintf(stderr, "[audio] voice %2d end: %s after %u subframes at sample %u\n", vi,
		        stopping ? "stop request" : "source end", g.traceTick - d.startTick, d.idx);
}

// Reverb is prepared before voices, then their wet sends are written back to
// the game's circular buffers. This lets CPU clears (setFXLine/stage changes)
// take effect instead of keeping an unrelated private copy of the delay.
int16_t* fx_memory(const FxLine& f, uint32_t len)
{
	return g.mram ? g.mram(f.buffer, len) : (int16_t*)(uintptr_t)f.buffer;
}

void prepare_fx(int n)
{
	if (!g.fx || g.fxOff)
		return;
	for (int i = 0; i < 4; i++) {
		const FxLine& f = g.fx[i];
		uint32_t len = (uint32_t)f.length * 80;
		if (!f.mode || !f.buffer || !len) {
			g.fxBuffer[i] = 0;
			continue;
		}
		if (g.fxBuffer[i] != f.buffer || g.fxLength[i] != len) {
			g.fxBuffer[i] = f.buffer;
			g.fxLength[i] = len;
			g.fxPos[i] = 0;
			memset(g.fxHist[i], 0, sizeof g.fxHist[i]);
		}
		const int16_t* delay = fx_memory(f, len);
		if (!delay)
			continue;
		int32_t window[kMaxN + 8];
		memcpy(window, g.fxHist[i], sizeof g.fxHist[i]);
		for (int k = 0; k < n; k++)
			window[k + 8] = delay[(g.fxPos[i] + k) % len];
		memcpy(g.fxHist[i], window + n, sizeof g.fxHist[i]);
		// The history is chronological. Mode bit 0 filters the return; bit
		// 1 filters the feedback after the return has been mixed.
		for (int pass = 0; pass < 2; pass++) {
			if (f.mode & (1 << pass)) {
				for (int k = 0; k < n; k++) {
					int64_t sum = 0;
					for (int t = 0; t < 8; t++)
						sum += (int64_t)window[k + t] * f.taps[t];
					window[k] = sat16((int32_t)(sum >> 15));
				}
			}
			if (pass == 0) {
				int a = bus_index(f.busA), b = bus_index(f.busB);
				for (int k = 0; k < n; k++) {
					if (a)
						g.bus[a][k] += (window[k] * f.gainA) >> 15;
					if (b)
						g.bus[b][k] += (window[k] * f.gainB) >> 15;
				}
				// with speakers behind, the room's reverb comes from behind too (and the sides)
				if (g.enhanced)
					for (int k = 0; k < n; k++) {
						const int32_t wa = a == 1 || a == 2 ? (window[k] * f.gainA) >> 15 : 0;
						const int32_t wb = b == 1 || b == 2 ? (window[k] * f.gainB) >> 15 : 0;
						const int32_t l = (a == 1 ? wa : 0) + (b == 1 ? wb : 0), r = (a == 2 ? wa : 0) + (b == 2 ? wb : 0);
						g.bed[PORT_BED_BL][k] += l * 7 / 10, g.bed[PORT_BED_BR][k] += r * 7 / 10;
						g.bed[PORT_BED_SL][k] += l / 2, g.bed[PORT_BED_SR][k] += r / 2;
					}
			}
		}
		memcpy(g.bus[3 + i], window, sizeof(int32_t) * n);
	}
}

void finish_fx(int n)
{
	if (!g.fx || g.fxOff)
		return;
	for (int i = 0; i < 4; i++) {
		const FxLine& f = g.fx[i];
		uint32_t len = (uint32_t)f.length * 80;
		if (!f.mode || !f.buffer || !len)
			continue;
		int16_t* delay = fx_memory(f, len);
		if (!delay)
			continue;
		for (int k = 0; k < n; k++)
			delay[(g.fxPos[i] + k) % len] = (int16_t)sat16(g.bus[3 + i][k]);
		g.fxPos[i] = (g.fxPos[i] + n) % len;
	}
}


static void compress(int n, int32_t master)
{
	int mode = port_audio_dynamic_range ? port_audio_dynamic_range() : 0;
	mode     = mode < 0 ? 0 : mode > 4 ? 4 : mode;
	if (mode == 0 && g_drGain == 1.0f)
		return;
	// the subframe's power and peak over everything heard, as the output has it (full is 1)
	const double scale = (double)master / (double)(1 << g.masterShift) / 32768.0;
	double power = 0, peak = 0;
	auto look    = [&](const int32_t* b) {
		for (int k = 0; k < n; k++) {
			const double x = b[k] * scale;
			power += x * x;
			peak = fabs(x) > peak ? fabs(x) : peak;
		}
	};
	look(g.bus[1]), look(g.bus[2]);
	if (g.bedWanted) {
		look(g.bus[7]), look(g.bus[8]), look(g.bus[9]);
		for (int c = 0; c < PORT_BED_COUNT; c++)
			look(g.bed[c]);
	}
	if (g.atmos)
		for (int o = 0; o < PORT_OBJECTS; o++)
			if (g.objOn & (1ull << o))
				look(g.obj[o]);
	float want = 1.0f;
	if (mode > 0) {
		const DynamicRange& d = kDynamicRange[mode];
		const float level     = (float)(10.0 * log10(power / n + 1e-12));
		const float dt        = n / 32000.0f;
		const float k         = 1.0f - expf(-dt / (level > g_drLevelDb ? 0.005f : 0.25f));
		g_drLevelDb += (level - g_drLevelDb) * k;
		const float over = g_drLevelDb - d.thresholdDb;
		const float cut  = over > 0 ? over * (1.0f - 1.0f / d.ratio) : 0.0f;
		want             = powf(10.0f, (d.makeupDb - cut) / 20.0f);
	}
	if (mode > 0 && peak * want > 0.98) // no peak past full
		want = (float)(0.98 / peak);
	const float from = g_drGain, to = want;
	g_drGain         = want;
	if (fabsf(from - 1.0f) < 1e-4f && fabsf(to - 1.0f) < 1e-4f)
		return;
	auto apply = [&](int32_t* b) {
		for (int k = 0; k < n; k++)
			b[k] = (int32_t)(b[k] * (from + (to - from) * (k + 1) / n));
	};
	apply(g.bus[1]), apply(g.bus[2]);
	if (g.bedWanted) {
		apply(g.bus[7]), apply(g.bus[8]), apply(g.bus[9]);
		for (int c = 0; c < PORT_BED_COUNT; c++)
			apply(g.bed[c]);
	}
	if (g.atmos)
		for (int o = 0; o < PORT_OBJECTS; o++)
			if (g.objOn & (1ull << o))
				apply(g.obj[o]);
}

} // namespace

extern "C" void port_dspmix_setup(uint32_t nvoices, void* voices, const uint32_t* res_filter,
                                  const uint32_t* adpcm_filter, void* fx_lines)
{
	g.voices  = (Voice*)voices;
	g.nvoices = nvoices > 64 ? 64 : nvoices;
	g.fx      = (FxLine*)fx_lines;
	if (res_filter) {
		for (int i = 0; i < 128; i++) {
			g.res[i * 2]     = (int16_t)(res_filter[i] >> 16);
			g.res[i * 2 + 1] = (int16_t)(res_filter[i] & 0xFFFF);
		}
		for (int i = 0; i < 128; i++) {
			int16_t* p = &g.pattern[0][0] + i * 2;
			p[0]       = (int16_t)(res_filter[128 + i] >> 16);
			p[1]       = (int16_t)(res_filter[128 + i] & 0xFFFF);
		}
	} else {
		build_default_resampler();
		build_default_patterns();
	}
	load_adpcm_table(adpcm_filter ? adpcm_filter : kAdpcmDefault);
	memset(g.dec, 0, sizeof g.dec);
	memset(g.fxBuffer, 0, sizeof g.fxBuffer);
	memset(g.fxHist, 0, sizeof g.fxHist);
	const char* e = getenv("SMS_AUDIO_FX");
	g.fxOff       = e && strcmp(e, "0") == 0;
	e             = getenv("SMS_AUDIO_MASTER_SHIFT");
	g.masterShift = e && *e ? atoi(e) : 15;
	e             = getenv("SMS_AUDIO_SLOT_SHIFT");
	g.slotShift   = e && *e ? atoi(e) : 13;
	e             = getenv("SMS_AUDIO_FILTERS");
	g.filtersOff  = e && strcmp(e, "0") == 0;
	e             = getenv("SMS_AUDIO_TRACE");
	g.trace       = e && *e && strcmp(e, "0") != 0;
}

extern "C" void port_dspmix_set_aram(port_dspmix_aram_fn fn) { g.aram = fn; }
extern "C" void port_dspmix_set_mram(port_dspmix_mram_fn fn) { g.mram = fn; }

extern "C" void port_dspmix_set_class_percent(int cls, int percent)
{
	if (cls >= 0 && cls < PORT_DSPMIX_CLASSES)
		gClassPercent[cls].percent.store(percent < 0 ? 0 : percent > 100 ? 100 : percent, std::memory_order_relaxed);
}

extern "C" int port_dspmix_class_percent(int cls)
{
	return cls >= 0 && cls < PORT_DSPMIX_CLASSES ? gClassPercent[cls].percent.load(std::memory_order_relaxed) : 100;
}

extern "C" int port_dspmix_class_gain(int cls) { return (int)((int64_t)port_dspmix_class_percent(cls) * kUnityGain / 100); }

// ai.cpp: the other speakers of each subframe (PORT_BED_COUNT a sample), by where its front left went
// (NULL: silent); and whether the output plays them
extern "C" void port_audio_bed(const int16_t* outA, const int16_t* bed, int n) __attribute__((weak));
extern "C" int port_audio_bed_wanted(void) __attribute__((weak));
extern "C" int port_surround_enhanced(void) __attribute__((weak)); // the Surround setting (ai.cpp)
// ai.cpp: the Atmos setting's voices of a subframe (n samples each, `on` the ones there), and whether wanted
extern "C" void port_audio_objects(const int16_t* outA, const int16_t* samples, const uint16_t* pos, const uint8_t* dist, uint64_t on, int n)
    __attribute__((weak));
extern "C" int port_audio_objects_wanted(void) __attribute__((weak));

extern "C" void port_dspmix_render(int16_t* outA, int16_t* outB, int n, uint16_t master)
{
	if (n > kMaxN)
		n = kMaxN;
	for (int b = 0; b < kBuses; b++)
		memset(g.bus[b], 0, sizeof(int32_t) * n);
	for (int b = 0; b < PORT_BED_COUNT; b++)
		memset(g.bed[b], 0, sizeof(int32_t) * n);
	g.bedWanted = port_audio_bed_wanted && port_audio_bed_wanted();
	g.enhanced  = g.bedWanted && (!port_surround_enhanced || port_surround_enhanced());
	g.atmos     = g.enhanced && port_audio_objects && port_audio_objects_wanted && port_audio_objects_wanted();
	if (g.atmos) {
		for (int o = 0; o < PORT_OBJECTS; o++)
			if (g.objOn & (1ull << o))
				memset(g.obj[o], 0, sizeof(int32_t) * n);
		g.objOn = 0;
		memset(g.objPos, 0, sizeof g.objPos);
	}
	g.active = 0;
	begin_class_gains();
	prepare_fx(n);
	if (g.voices) {
		for (uint32_t i = 0; i < g.nvoices; i++) {
			Voice& v = g.voices[i];
			if (!v.enabled || v.done) {
				if (!v.enabled)
					g.dec[i].active = false;
				continue;
			}
			render_voice((int)i, n);
		}
	}
	++g.traceTick;
	if (g.trace && g.traceTick % 2000 == 0) { // every 5 s of 80-sample subframes
		int en = 0, stop = 0, silent = 0;
		for (uint32_t i = 0; g.voices && i < g.nvoices; i++) {
			const Voice& v = g.voices[i];
			if (!v.enabled)
				continue;
			en++;
			stop += v.endRequested != 0;
			bool quiet = v.amEnabled ? v.amVolTarget == 0 : true;
			for (int s = 0; !v.amEnabled && s < 6; s++)
				quiet = quiet && (v.slot[s].target == 0 || !bus_index(v.slot[s].bus));
			silent += quiet;
		}
		fprintf(stderr, "[audio] %u subframes: %d voices mixed, %d enabled, %d stopping, %d at zero volume\n",
		        g.traceTick, g.active, en, stop, silent);
	}
	finish_fx(n);
	compress(n, master);
	for (int k = 0; k < n; k++) {
		outA[k] = (int16_t)sat16((int32_t)(((int64_t)g.bus[1][k] * master) >> g.masterShift));
		outB[k] = (int16_t)sat16((int32_t)(((int64_t)g.bus[2][k] * master) >> g.masterShift));
	}
	// The other speakers (surround): the bed the placed voices and the reverb went to, and the back pair the
	// game's own mix sends (bus 8 left; 9 and 0x0CA0, bus 7, right). The GameCube matrixed its back pair
	// into its stereo pair for a Pro Logic II receiver; here they go to the output's speakers (ai.cpp), or
	// are folded into the front on a stereo one.
	if (port_audio_bed) {
		int16_t bed[PORT_BED_COUNT * kMaxN];
		bool any = false;
		for (int k = 0; k < n; k++) {
			g.bed[PORT_BED_BL][k] += g.bus[8][k];
			g.bed[PORT_BED_BR][k] += g.bus[9][k] + g.bus[7][k];
			for (int c = 0; c < PORT_BED_COUNT; c++) {
				const int16_t v       = (int16_t)sat16((int32_t)(((int64_t)g.bed[c][k] * master) >> g.masterShift));
				bed[k * PORT_BED_COUNT + c] = v;
				any = any || v;
			}
		}
		port_audio_bed(outA, any ? bed : NULL, n); // (kept with this subframe's front output)
	}
	if (g.atmos) { // each placed voice, apart (none this subframe: an empty set, so its block has none)
		static int16_t objs[PORT_OBJECTS * kMaxN];
		for (int o = 0; o < PORT_OBJECTS; o++)
			if (g.objOn & (1ull << o))
				for (int k = 0; k < n; k++)
					objs[o * n + k] = (int16_t)sat16((int32_t)(((int64_t)g.obj[o][k] * master) >> g.masterShift));
		port_audio_objects(outA, objs, g.objPos, g.objDist, g.objOn, n);
	}
}

extern "C" int port_dspmix_active_voices(void) { return g.active; }

extern "C" void port_dspmix_decode_wave(int format, uint32_t base, int count, int16_t* out)
{
	static const uint16_t types[4] = { 9, 5, 8, 16 };
	Voice v;
	memset(&v, 0, sizeof v);
	v.sourceType  = types[format & 3];
	v.base        = base;
	v.endPosition = (uint32_t)count;
	Decoder d;
	memset(&d, 0, sizeof d);
	if (!g.coef[1][0])
		load_adpcm_table(kAdpcmDefault);
	for (int i = 0; i < count; i++)
		out[i] = (int16_t)pull(d, v);
}
