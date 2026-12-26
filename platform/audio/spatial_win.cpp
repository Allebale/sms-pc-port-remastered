// Windows' spatial sound (Settings, Sound, the device, Spatial sound: Windows Sonic, Dolby Atmos for
// Headphones, DTS Headphone:X) as the game's output, in place of SDL, when the user has it on.
//
// A device with spatial sound on still tells ordinary output (WASAPI, so SDL) it has two channels, and
// plays what it gets as plain stereo: the game's surround option (its back pair, ai.cpp) never reached
// the spatial renderer. Here the output is eleven static spatial audio objects (ISpatialAudioClient: a
// 7.1.4 bed without its low-frequency channel: front left, right, centre, sides, backs, four above) that
// the renderer places round the listener. The samples come from ai.cpp's queue (port_audio_pull, 32 kHz,
// those eleven) and are resampled to the objects' rate (usually 48 kHz) through a windowed sinc.
//
// SMS_AUDIO_SPATIAL=0 keeps SDL. With spatial sound off (no dynamic objects offered), or anything here
// failing, SDL is used as before.
#ifdef _WIN32

#include <windows.h>
#include <mmdeviceapi.h>
#include <spatialaudioclient.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <math.h>
#include <vector>

extern "C" void port_log(const char* fmt, ...);
// ai.cpp: `frames` frames of the eleven channels below (s16) from the queue
extern "C" void port_audio_pull(int16_t* out, int frames);

namespace {

// (their GUIDs written out: no import library needed)
const CLSID kMMDeviceEnumerator = {0xBCDE0395, 0xE52F, 0x467C, {0x8E, 0x3D, 0xC4, 0x57, 0x92, 0x91, 0x69, 0x2E}};
const IID kIMMDeviceEnumerator  = {0xA95664D2, 0x9614, 0x4F35, {0xA7, 0x46, 0xDE, 0x8D, 0xB6, 0x36, 0x17, 0xE6}};
const IID kISpatialAudioClient  = {0xbbf8e066, 0xaaaa, 0x49be, {0x9a, 0x4d, 0xfd, 0x2a, 0x85, 0x8e, 0xa2, 0x7f}};
const IID kISpatialAudioObjectRenderStream = {0xbab5f473, 0xb423, 0x477b, {0x85, 0xf5, 0xb5, 0xa3, 0x32, 0xa0, 0x41, 0x53}};

// ole32's functions, looked up (the game links no COM library)
typedef HRESULT(WINAPI* PFN_CoInitializeEx)(LPVOID, DWORD);
typedef HRESULT(WINAPI* PFN_CoCreateInstance)(REFCLSID, LPUNKNOWN, DWORD, REFIID, LPVOID*);

struct Spatial {
	int rate; // the game's (32000)
	HANDLE ready;
	bool ok;
	volatile bool abandoned; // the game stopped waiting: this thread gives up
	char why[160];
} s;

// in ai.cpp's frame order: the front pair, then PORT_BED_* (dsp_mixer.h)
const int kObjects = 11;
const AudioObjectType kTypes[kObjects] = {AudioObjectType_FrontLeft, AudioObjectType_FrontRight, AudioObjectType_FrontCenter,
                                          AudioObjectType_SideLeft, AudioObjectType_SideRight, AudioObjectType_BackLeft,
                                          AudioObjectType_BackRight, AudioObjectType_TopFrontLeft, AudioObjectType_TopFrontRight,
                                          AudioObjectType_TopBackLeft, AudioObjectType_TopBackRight};

// The resampler: a windowed sinc (Blackman, 16 taps) at 64 phases, cut at the game's Nyquist frequency
const int kTaps = 16, kPhases = 64;
float g_sinc[kPhases + 1][kTaps];
void build_sinc(double cut) // cut: of the input's rate (0.5 at most)
{
	for (int p = 0; p <= kPhases; p++) {
		double sum = 0;
		for (int t = 0; t < kTaps; t++) {
			const double x = (t - (kTaps / 2 - 1)) - (double)p / kPhases; // distance from the point
			const double s = x == 0 ? 2 * cut : sin(2 * M_PI * cut * x) / (M_PI * x);
			const double w = 0.42 + 0.5 * cos(M_PI * x / (kTaps / 2)) + 0.08 * cos(2 * M_PI * x / (kTaps / 2));
			g_sinc[p][t]   = (float)(s * (fabs(x) < kTaps / 2 ? w : 0));
			sum += g_sinc[p][t];
		}
		for (int t = 0; t < kTaps; t++)
			g_sinc[p][t] = (float)(g_sinc[p][t] / sum);
	}
}

void fail(const char* what, HRESULT hr)
{
	snprintf(s.why, sizeof s.why, "%s (0x%08lx)", what, (unsigned long)hr);
	SetEvent(s.ready);
}

DWORD WINAPI spatial_thread(LPVOID)
{
	HMODULE ole = LoadLibraryA("ole32.dll");
	PFN_CoInitializeEx coInit   = ole ? (PFN_CoInitializeEx)(void*)GetProcAddress(ole, "CoInitializeEx") : NULL;
	PFN_CoCreateInstance coMake = ole ? (PFN_CoCreateInstance)(void*)GetProcAddress(ole, "CoCreateInstance") : NULL;
	if (!coInit || !coMake) {
		fail("no ole32", 0);
		return 0;
	}
	coInit(NULL, COINIT_MULTITHREADED);
	IMMDeviceEnumerator* devices = NULL;
	IMMDevice* device            = NULL;
	ISpatialAudioClient* client  = NULL;
	HRESULT hr = coMake(kMMDeviceEnumerator, NULL, CLSCTX_ALL, kIMMDeviceEnumerator, (void**)&devices);
	if (FAILED(hr)) {
		fail("no device enumerator", hr);
		return 0;
	}
	hr = devices->GetDefaultAudioEndpoint(eRender, eConsole, &device);
	if (FAILED(hr)) {
		fail("no default output", hr);
		return 0;
	}
	hr = device->Activate(kISpatialAudioClient, CLSCTX_INPROC_SERVER, NULL, (void**)&client);
	if (FAILED(hr)) {
		fail("no spatial sound on this device", hr);
		return 0;
	}
	UINT32 dynamic = 0;
	client->GetMaxDynamicObjectCount(&dynamic);
	if (dynamic == 0) { // spatial sound is off for this device (its objects would only be folded to stereo)
		fail("spatial sound is off for this device", 0);
		return 0;
	}
	IAudioFormatEnumerator* formats = NULL;
	WAVEFORMATEX* fmt               = NULL;
	hr = client->GetSupportedAudioObjectFormatEnumerator(&formats);
	if (SUCCEEDED(hr))
		hr = formats->GetFormat(0, &fmt);
	if (FAILED(hr) || !fmt) {
		fail("no object format", hr);
		return 0;
	}
	const int outRate = (int)fmt->nSamplesPerSec;
	HANDLE event      = CreateEventA(NULL, FALSE, FALSE, NULL);
	SpatialAudioObjectRenderStreamActivationParams p;
	memset(&p, 0, sizeof p);
	p.ObjectFormat            = fmt;
	int mask = 0;
	for (int i = 0; i < kObjects; i++)
		mask |= kTypes[i];
	p.StaticObjectTypeMask    = (AudioObjectType)mask;
	p.MinDynamicObjectCount   = 0;
	p.MaxDynamicObjectCount   = 0;
	p.Category                = AudioCategory_GameEffects;
	p.EventHandle             = event;
	p.NotifyObject            = NULL;
	PROPVARIANT pv;
	memset(&pv, 0, sizeof pv);
	pv.vt             = VT_BLOB;
	pv.blob.cbSize    = sizeof p;
	pv.blob.pBlobData = (BYTE*)&p;
	ISpatialAudioObjectRenderStream* stream = NULL;
	hr = client->ActivateSpatialAudioStream(&pv, kISpatialAudioObjectRenderStream, (void**)&stream);
	if (FAILED(hr)) {
		fail("the spatial stream did not start", hr);
		return 0;
	}
	ISpatialAudioObject* objects[kObjects] = {NULL};
	for (int i = 0; i < kObjects; i++) {
		hr = stream->ActivateSpatialAudioObject(kTypes[i], &objects[i]);
		if (FAILED(hr)) {
			fail("a speaker object was refused", hr);
			return 0;
		}
	}
	hr = stream->Start();
	if (FAILED(hr)) {
		fail("the spatial stream did not play", hr);
		return 0;
	}
	if (s.abandoned) {
		stream->Stop();
		return 0;
	}
	snprintf(s.why, sizeof s.why, "%d Hz objects, %u dynamic offered", outRate, (unsigned)dynamic);
	s.ok = true;
	SetEvent(s.ready);

	// The game's rate to the objects': each output frame from the kTaps input frames round its point
	const double step = (double)s.rate / (double)outRate;
	build_sinc(step < 1.0 ? 0.45 : 0.45 / step);
	double t = 0.0;                                         // the point past hist[kTaps / 2 - 1]
	std::vector<int16_t> hist((size_t)kTaps * kObjects, 0); // the last kTaps input frames, oldest first
	std::vector<int16_t> in;
	for (;;) {
		if (WaitForSingleObject(event, 200) != WAIT_OBJECT_0)
			continue;
		UINT32 avail = 0, frames = 0;
		if (FAILED(stream->BeginUpdatingAudioObjects(&avail, &frames)))
			break; // the device went away
		BYTE* buf[kObjects]  = {NULL};
		UINT32 len[kObjects] = {0};
		for (int i = 0; i < kObjects; i++)
			objects[i]->GetBuffer(&buf[i], &len[i]);
		// the game's frames this update reaches past
		const int need = (int)(t + frames * step);
		in.resize((size_t)(need > 0 ? need : 1) * kObjects);
		if (need > 0)
			port_audio_pull(in.data(), need);
		int used = 0;
		for (UINT32 f = 0; f < frames; f++) {
			while (t >= 1.0) { // the next input frame into the history
				memmove(hist.data(), hist.data() + kObjects, (size_t)(kTaps - 1) * kObjects * 2);
				if (used < need)
					memcpy(&hist[(size_t)(kTaps - 1) * kObjects], &in[(size_t)used * kObjects], kObjects * 2);
				used++;
				t -= 1.0;
			}
			const float* k = g_sinc[(int)(t * kPhases + 0.5)];
			for (int i = 0; i < kObjects; i++) {
				float v = 0;
				for (int tap = 0; tap < kTaps; tap++)
					v += hist[(size_t)tap * kObjects + i] * k[tap];
				if (buf[i] && (f + 1) * sizeof(float) <= len[i])
					((float*)buf[i])[f] = v / 32768.0f;
			}
			t += step;
		}
		stream->EndUpdatingAudioObjects();
	}
	port_log("[audio] spatial sound stopped (the device changed or went away): restart the game for sound\n");
	stream->Stop();
	return 0;
}

} // namespace

// Starts the spatial output at the game's `rate`: 1 when it plays (port_audio_pull4 is then called from
// its own thread), 0 when SDL should be used (why, in the log).
extern "C" int port_spatial_start(int rate)
{
	const char* e = getenv("SMS_AUDIO_SPATIAL");
	if (e && strcmp(e, "0") == 0)
		return 0;
	s.rate  = rate;
	s.ready = CreateEventA(NULL, TRUE, FALSE, NULL);
	HANDLE th = CreateThread(NULL, 0, spatial_thread, NULL, 0, NULL);
	if (!th)
		return 0;
	SetThreadPriority(th, THREAD_PRIORITY_TIME_CRITICAL);
	CloseHandle(th);
	if (WaitForSingleObject(s.ready, 3000) != WAIT_OBJECT_0) {
		s.abandoned = true;
		port_log("[audio] spatial sound did not answer: SDL instead\n");
		return 0;
	}
	port_log(s.ok ? "[audio] spatial sound output (Windows Sonic, Dolby Atmos or DTS): speakers round you and above, %s\n"
	              : "[audio] no spatial sound output: %s; SDL instead\n",
	         s.why);
	return s.ok ? 1 : 0;
}

#endif
