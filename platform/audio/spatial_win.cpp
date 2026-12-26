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
// With the Surround setting's Atmos, each placed sound effect (a voice block of the game's) also comes
// on its own, with its direction (ai.cpp's wide frame): each gets a dynamic object, moved to it every
// update, made when it starts and let go a little after it stops. Should the renderer run out of
// objects, the voice is panned onto the eleven instead.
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
// ai.cpp: `frames` frames from the queue: the eleven channels below (s16), then the Atmos setting's
// PORT_OBJECTS voices, then their places (az << 8 | el; 0 none), then their distances (1 + 40 log2(1 + m))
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
const int kVoices  = 64;                            // PORT_OBJECTS (dsp_mixer.h)
const int kChannels = kObjects + kVoices;           // what is resampled
const int kWide     = kObjects + 3 * kVoices;       // ai.cpp's frame
const AudioObjectType kTypes[kObjects] = {AudioObjectType_FrontLeft, AudioObjectType_FrontRight, AudioObjectType_FrontCenter,
                                          AudioObjectType_SideLeft, AudioObjectType_SideRight, AudioObjectType_BackLeft,
                                          AudioObjectType_BackRight, AudioObjectType_TopFrontLeft, AudioObjectType_TopFrontRight,
                                          AudioObjectType_TopBackLeft, AudioObjectType_TopBackRight};

// A direction's gains on the eleven (as dsp_mixer.cpp's place(): constant power between the two nearest
// ear-level speakers, a part on the two nearest top ones by its height), in kTypes' order
void pan(double az, double el, float* gains)
{
	for (int i = 0; i < kObjects; i++)
		gains[i] = 0.0f;
	static const double ringAz[7] = {0, 30, 90, 150, 210, 270, 330};
	static const int ringCh[7]    = {2, 1, 4, 6, 5, 3, 0};
	static const int topCh[4]     = {8, 10, 9, 7}; // at 45, 135, 225, 315
	double a = fmod(az * 180.0 / M_PI, 360.0);
	if (a < 0)
		a += 360.0;
	const double up = el > 0 ? sin(el) : 0.0, level = el > 0 ? cos(el) : 1.0;
	for (int i = 0; i < 7; i++) {
		const double a0 = ringAz[i], a1 = i + 1 < 7 ? ringAz[i + 1] : 360.0;
		if (a >= a0 && a < a1) {
			const double f = (a - a0) / (a1 - a0);
			gains[ringCh[i]] += (float)(level * cos(f * M_PI / 2));
			gains[ringCh[(i + 1) % 7]] += (float)(level * sin(f * M_PI / 2));
			break;
		}
	}
	if (up > 0.0) {
		double b = a - 45.0;
		if (b < 0)
			b += 360.0;
		const int i    = (int)(b / 90.0) % 4;
		const double f = (b - i * 90.0) / 90.0;
		gains[topCh[i]] += (float)(up * cos(f * M_PI / 2));
		gains[topCh[(i + 1) % 4]] += (float)(up * sin(f * M_PI / 2));
	}
}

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
	p.MaxDynamicObjectCount   = dynamic < (UINT32)kVoices ? dynamic : (UINT32)kVoices; // the Atmos setting's voices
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
	if (FAILED(hr) && p.MaxDynamicObjectCount) { // refused with sounds of their own: the eleven alone (Atmos as Enhanced)
		port_log("[audio] spatial sound: no objects for single sounds (0x%08lx); Atmos plays as Enhanced\n", (unsigned long)hr);
		p.MaxDynamicObjectCount = 0;
		hr = client->ActivateSpatialAudioStream(&pv, kISpatialAudioObjectRenderStream, (void**)&stream);
	}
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
	double t = 0.0;                                           // the point past hist[kTaps / 2 - 1]
	std::vector<int16_t> hist((size_t)kTaps * kChannels, 0);  // the last kTaps input frames, oldest first
	std::vector<int16_t> in;
	std::vector<float> out((size_t)kChannels * 4096);
	// the Atmos setting's voices: each one's object, where it is, how many updates it has been quiet
	ISpatialAudioObject* voice[kVoices] = {NULL};
	uint16_t where[kVoices]             = {0};
	uint8_t away[kVoices]               = {0}; // its distance byte
	int quiet[kVoices]                  = {0};
	bool refused                        = false, made = false; // for the log
	for (;;) {
		if (WaitForSingleObject(event, 200) != WAIT_OBJECT_0)
			continue;
		UINT32 avail = 0, frames = 0;
		if (FAILED(stream->BeginUpdatingAudioObjects(&avail, &frames)))
			break; // the device went away
		if (frames > 4096)
			frames = 4096;
		// the game's frames this update reaches past
		const int need = (int)(t + frames * step);
		in.resize((size_t)(need > 0 ? need : 1) * kWide);
		if (need > 0)
			port_audio_pull(in.data(), need);
		bool heard[kVoices] = {false};
		int used = 0;
		for (UINT32 f = 0; f < frames; f++) {
			while (t >= 1.0) { // the next input frame into the history
				memmove(hist.data(), hist.data() + kChannels, (size_t)(kTaps - 1) * kChannels * 2);
				if (used < need) {
					const int16_t* w = &in[(size_t)used * kWide];
					memcpy(&hist[(size_t)(kTaps - 1) * kChannels], w, kChannels * 2);
					for (int v = 0; v < kVoices; v++)
						if (w[kChannels + v]) // a place: the voice is there
							where[v] = (uint16_t)w[kChannels + v], away[v] = (uint8_t)w[kChannels + kVoices + v], heard[v] = true;
				} else
					memset(&hist[(size_t)(kTaps - 1) * kChannels], 0, kChannels * 2);
				used++;
				t -= 1.0;
			}
			const float* k = g_sinc[(int)(t * kPhases + 0.5)];
			for (int i = 0; i < kChannels; i++) {
				float v = 0;
				for (int tap = 0; tap < kTaps; tap++)
					v += hist[(size_t)tap * kChannels + i] * k[tap];
				out[(size_t)i * frames + f] = v / 32768.0f;
			}
			t += step;
		}
		// the Atmos setting's voices: an object each where it is; none to be had, onto the eleven
		for (int v = 0; v < kVoices; v++) {
			quiet[v] = heard[v] ? 0 : quiet[v] + 1;
			if (!heard[v] && quiet[v] > 50) { // quiet for a while (about half a second): its object let go
				if (voice[v]) {
					voice[v]->SetEndOfStream(0);
					voice[v]->Release();
					voice[v] = NULL;
				}
				continue;
			}
			if (!heard[v] && !voice[v])
				continue;
			if (!voice[v] && avail > 0) {
				if (SUCCEEDED(stream->ActivateSpatialAudioObject(AudioObjectType_Dynamic, &voice[v]))) {
					avail--;
					if (!made) {
						made = true;
						port_log("[audio] Atmos: each sound its own spatial object (up to %u at once)\n", (unsigned)p.MaxDynamicObjectCount);
					}
				}
				else
					voice[v] = NULL;
			}
			const double az = ((where[v] >> 8) & 0xFF) / 256.0 * 2 * M_PI, el = (((where[v] & 0xFF) - 1) / 254.0 - 0.5) * M_PI;
			const float* src = &out[(size_t)(kObjects + v) * frames];
			if (voice[v]) {
				BYTE* buf  = NULL;
				UINT32 len = 0;
				if (SUCCEEDED(voice[v]->GetBuffer(&buf, &len)) && buf) {
					const UINT32 n = len / sizeof(float) < frames ? len / sizeof(float) : frames;
					memcpy(buf, src, n * sizeof(float));
				}
				// as far away as it is (two metres when not known), in its direction (x right, y up, ahead is -z);
				// its loudness stays the game's (the renderer gets the nearness)
				double m = away[v] ? exp2((away[v] - 1) / 40.0) - 1.0 : 2.0;
				m        = m < 0.3 ? 0.3 : m > 60.0 ? 60.0 : m;
				voice[v]->SetPosition((float)(m * sin(az) * cos(el)), (float)(m * sin(el)), (float)(-m * cos(az) * cos(el)));
				voice[v]->SetVolume(1.0f);
			} else if (heard[v]) { // no object for it: panned onto the eleven
				if (!refused) {
					refused = true;
					port_log("[audio] spatial sound: out of objects, a sound placed on the speakers instead\n");
				}
				float gains[kObjects];
				pan(az, el, gains);
				for (int c = 0; c < kObjects; c++)
					if (gains[c] > 0.001f)
						for (UINT32 f = 0; f < frames; f++)
							out[(size_t)c * frames + f] += src[f] * gains[c];
			}
		}
		for (int i = 0; i < kObjects; i++) {
			BYTE* buf  = NULL;
			UINT32 len = 0;
			if (SUCCEEDED(objects[i]->GetBuffer(&buf, &len)) && buf) {
				const UINT32 n = len / sizeof(float) < frames ? len / sizeof(float) : frames;
				memcpy(buf, &out[(size_t)i * frames], n * sizeof(float));
			}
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
	port_log(s.ok ? "[audio] spatial sound output (Windows Sonic, Dolby Atmos or DTS): speakers round you and above, %s; Atmos (the Surround setting) gives each sound its own object\n"
	              : "[audio] no spatial sound output: %s; SDL instead\n",
	         s.why);
	return s.ok ? 1 : 0;
}

#endif
