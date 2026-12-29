// The other players' voices (multiplayer's voice chat, platform/gx/src/gx_chat.cpp): 16-bit mono pieces as
// they arrive, each player's in a short queue of its own that waits for a little to be there before it
// plays (pieces come unevenly over the internet) and starts over after a gap; mixed over the game's sound.
#include <mutex>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

namespace {

const int kPlayers = 8;
const int kRing    = 16000 * 2; // two seconds at 16 kHz
struct Voice {
	int16_t pcm[kRing];
	uint32_t in, out; // samples written, and played (whole ones)
	double part;      // and the part of the next
	int rate;
	bool playing;
};
Voice g_voice[kPlayers];
int g_volume = 256; // 256 as spoken
std::mutex g_mu;

} // namespace

extern "C" void port_voice_volume(int percent)
{
	std::lock_guard<std::mutex> lk(g_mu);
	g_volume = (percent < 0 ? 0 : percent > 200 ? 200 : percent) * 256 / 100;
}

extern "C" void port_voice_play(int slot, const int16_t* pcm, int frames, int rate)
{
	if (slot < 0 || slot >= kPlayers || !pcm || frames <= 0 || rate <= 0)
		return;
	std::lock_guard<std::mutex> lk(g_mu);
	Voice& v = g_voice[slot];
	v.rate   = rate;
	for (int i = 0; i < frames; i++)
		v.pcm[v.in++ % kRing] = pcm[i];
	// too far behind (the game stood still): on with what is newest
	if (v.in - v.out > (uint32_t)(rate / 2))
		v.out = v.in - (uint32_t)(rate / 10), v.part = 0;
}

// Mixed into a block of the output (interleaved stereo, `frames` long at `outRate`).
extern "C" void port_voice_mix(int16_t* lr, size_t frames, uint32_t outRate)
{
	if (!lr || !outRate)
		return;
	std::lock_guard<std::mutex> lk(g_mu);
	for (int k = 0; k < kPlayers; k++) {
		Voice& v = g_voice[k];
		if (v.in == v.out)
			continue;
		if (!v.playing) { // a tenth of a second there first
			if (v.in - v.out < (uint32_t)(v.rate / 10))
				continue;
			v.playing = true, v.part = 0;
		}
		const double step = (double)v.rate / (double)outRate;
		for (size_t i = 0; i < frames; i++) {
			if (v.in - v.out < 2) {
				v.out = v.in, v.playing = false; // run dry: waits again
				break;
			}
			const int16_t a = v.pcm[v.out % kRing], b = v.pcm[(v.out + 1) % kRing];
			const int32_t s = (int32_t)(a + (b - a) * v.part) * g_volume >> 8;
			for (int c = 0; c < 2; c++) {
				const int32_t m = lr[i * 2 + c] + s;
				lr[i * 2 + c]   = (int16_t)(m > 32767 ? 32767 : m < -32768 ? -32768 : m);
			}
			v.part += step;
			while (v.part >= 1.0)
				v.part -= 1.0, v.out++;
		}
	}
}
