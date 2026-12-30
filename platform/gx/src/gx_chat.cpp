// Multiplayer's chat (ext/multiplayer): what players type and say to each other.
//
// Text: the chat key (T; SMS_CHAT_KEY names another) opens a line at the bottom left while in a
// multiplayer game, Enter sends it, Escape closes it. The last lines show for a while, and all the
// recent ones while the line is open. SMS_MULTIPLAYER_CHAT=0 (or the settings menu) turns it off:
// nothing is shown or sent.
//
// Voice: off unless the player turns it on (SMS_VOICE_CHAT=push or open, or the settings menu). The
// microphone is opened only then, and only in a multiplayer game. With "push" it is sent while the
// voice key is held (C; SMS_VOICE_KEY), with "open" whenever someone speaks. 16 kHz mono, 40 ms at a
// time as IMA ADPCM (330 bytes, about 8 KB a second), each piece whole in itself so a lost one is only
// a gap. The host passes each player's on. Others are heard through the game's own output
// (platform/audio/port_voice.cpp), whether or not this player's microphone is on; volume 0 mutes them.
#include "gx_chat.h"
#include "gx_internal.h"

#include "sms_gx/gx_pc.h"

#include <SDL.h>

#include <math.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <deque>
#include <string>
#include <vector>

extern "C" {
// ext/multiplayer (weak: the renderer's own tests link without it)
int mpg_role(void) __attribute__((weak));
int mpg_slot(void) __attribute__((weak));
const char* mpg_display_name(int slot) __attribute__((weak));
int mpg_chat_send(const char* text) __attribute__((weak));
int mpg_next_chat(int* slot, char* out, int size) __attribute__((weak));
int mpg_voice_send(const void* data, int size) __attribute__((weak));
int mpg_next_voice(int* slot, void* data, int size) __attribute__((weak));
// platform/audio/port_voice.cpp
void port_voice_play(int slot, const int16_t* pcm, int frames, int rate) __attribute__((weak));
void port_voice_volume(int percent) __attribute__((weak));
}

namespace {

const size_t kMostText = 160;      // bytes a line may have (mpg_chat_send's limit)
const int kMostKept = 40;          // lines remembered
const int kShownOpen = 12, kShownClosed = 6;
const uint32_t kShowMs = 12000;    // how long a line shows by itself

struct Line {
    int slot;  // -1: the chat's own word
    std::string text;
    uint32_t at;
};
std::deque<Line> s_lines;
bool s_open = false, s_skipText = false;
std::string s_typed;
std::string s_panel;  // as last given to the overlay

// each player's colour (their character's)
const char* const kColours[8] = {"#ff8080", "#80e080", "#f0e060", "#c8c8d4", "#ffb060", "#c898ff", "#ffa040", "#98dcff"};

SDL_Scancode keyNamed(const char* env, SDL_Scancode def) {
    const char* e = getenv(env);
    const SDL_Scancode k = e && *e ? SDL_GetScancodeFromName(e) : SDL_SCANCODE_UNKNOWN;
    return k != SDL_SCANCODE_UNKNOWN ? k : def;
}
SDL_Scancode chatKey() {
    static const SDL_Scancode k = keyNamed("SMS_CHAT_KEY", SDL_SCANCODE_T);
    return k;
}
SDL_Scancode voiceKey() {
    static const SDL_Scancode k = keyNamed("SMS_VOICE_KEY", SDL_SCANCODE_C);
    return k;
}

int s_chatOn = -1;     // the settings (-1: not read yet)
int s_voiceMode = -1;  // 0 off, 1 push to talk, 2 open
int s_voiceVolume = -1;

bool chatOn() {
    if (s_chatOn < 0) {
        const char* e = getenv("SMS_MULTIPLAYER_CHAT");
        s_chatOn = !e || !*e || strcmp(e, "0") ? 1 : 0;
    }
    return s_chatOn != 0;
}
int voiceMode() {
    if (s_voiceMode < 0) {
        const char* e = getenv("SMS_VOICE_CHAT");
        s_voiceMode = !e ? 0 : !strcmp(e, "push") ? 1 : !strcmp(e, "open") ? 2 : 0;
    }
    return s_voiceMode;
}
int voiceVolume() {
    if (s_voiceVolume < 0) {
        const char* e = getenv("SMS_VOICE_VOLUME");
        const int v = e && *e ? atoi(e) : 100;
        s_voiceVolume = v < 0 ? 0 : v > 200 ? 200 : v;
        if (port_voice_volume) port_voice_volume(s_voiceVolume);
    }
    return s_voiceVolume;
}

bool online() { return mpg_role && mpg_role() != 0; }

// The overlay's font has ASCII only: accented Latin letters as plain ones, others as '?'.
std::string shown(const std::string& utf8) {
    static const char kPlain[] = "AAAAAAACEEEEIIIIDNOOOOOxOUUUUYPsaaaaaaaceeeeiiiidnooooo/ouuuuypy";
    std::string out;
    for (size_t i = 0; i < utf8.size();) {
        const uint8_t c = uint8_t(utf8[i]);
        if (c < 0x80) {
            out += c >= 0x20 && c < 0x7F ? char(c) : ' ';
            i++;
            continue;
        }
        uint32_t cp = c >= 0xF0 ? c & 7 : c >= 0xE0 ? c & 15 : c & 31;
        i++;
        while (i < utf8.size() && (uint8_t(utf8[i]) & 0xC0) == 0x80) cp = cp << 6 | (uint8_t(utf8[i++]) & 63);
        if (cp >= 0xC0 && cp <= 0xFF) out += kPlain[cp - 0xC0];
        else if (cp == 0x2018 || cp == 0x2019) out += '\'';
        else if (cp == 0x201C || cp == 0x201D) out += '"';
        else if (cp == 0x2013 || cp == 0x2014) out += '-';
        else if (cp == 0x2026) out += "...";
        else out += '?';
    }
    return out;
}

void close() {
    if (!s_open) return;
    s_open = false;
    s_typed.clear();
    SDL_StopTextInput();
}

void open() {
    s_open = true;
    s_skipText = true;  // the key that opened it types nothing
    s_typed.clear();
    SDL_StartTextInput();
}

void dropLast(std::string& s) {
    while (!s.empty() && (uint8_t(s.back()) & 0xC0) == 0x80) s.pop_back();
    if (!s.empty()) s.pop_back();
}

// ---------------------------------------------------------------- voice

const int kRate = 16000, kFrame = 640;            // 40 ms
const int kPacket = 4 + kFrame / 2;               // number, predictor (2), step index, the samples
SDL_AudioDeviceID s_mic = 0;
bool s_micFailed = false;
uint8_t s_voiceNumber = 0;
uint32_t s_speechUntil = 0;
bool s_talking = false;
uint32_t s_heardAt[8] = {};

const int16_t kSteps[89] = {
    7,     8,     9,     10,    11,    12,    13,    14,    16,    17,    19,    21,    23,    25,    28,
    31,    34,    37,    41,    45,    50,    55,    60,    66,    73,    80,    88,    97,    107,   118,
    130,   143,   157,   173,   190,   209,   230,   253,   279,   307,   337,   371,   408,   449,   494,
    544,   598,   658,   724,   796,   876,   963,   1060,  1166,  1282,  1411,  1552,  1707,  1878,  2066,
    2272,  2499,  2749,  3024,  3327,  3660,  4026,  4428,  4871,  5358,  5894,  6484,  7132,  7845,  8630,
    9493,  10442, 11487, 12635, 13899, 15289, 16818, 18500, 20350, 22385, 24623, 27086, 29794, 32767};
const int8_t kIndexMove[8] = {-1, -1, -1, -1, 2, 4, 6, 8};

int clampIndex(int i) { return i < 0 ? 0 : i > 88 ? 88 : i; }
int clampSample(int v) { return v < -32768 ? -32768 : v > 32767 ? 32767 : v; }

// One 4-bit code's step from the predictor.
int stepBy(int code, int step) {
    int d = step >> 3;
    if (code & 4) d += step;
    if (code & 2) d += step >> 1;
    if (code & 1) d += step >> 2;
    return code & 8 ? -d : d;
}

int s_encodeIndex = 0;  // kept from one piece to the next, so each starts near the right step

void encode(const int16_t* pcm, uint8_t* out) {
    int pred = pcm[0], index = s_encodeIndex;
    out[0] = s_voiceNumber++;
    out[1] = uint8_t(pred), out[2] = uint8_t(pred >> 8);
    out[3] = uint8_t(index);
    for (int i = 0; i < kFrame; i++) {
        const int step = kSteps[index];
        int diff = pcm[i] - pred, code = 0;
        if (diff < 0) code = 8, diff = -diff;
        if (diff >= step) code |= 4, diff -= step;
        if (diff >= step >> 1) code |= 2, diff -= step >> 1;
        if (diff >= step >> 2) code |= 1;
        pred = clampSample(pred + stepBy(code, step));
        index = clampIndex(index + kIndexMove[code & 7]);
        if (i & 1) out[4 + i / 2] |= uint8_t(code << 4);
        else out[4 + i / 2] = uint8_t(code);
    }
    s_encodeIndex = index;
}

void decode(const uint8_t* in, int16_t* pcm) {
    int pred = int16_t(uint16_t(in[1] | in[2] << 8)), index = clampIndex(in[3]);
    for (int i = 0; i < kFrame; i++) {
        const int code = (in[4 + i / 2] >> (i & 1 ? 4 : 0)) & 15;
        pred = clampSample(pred + stepBy(code, kSteps[index]));
        index = clampIndex(index + kIndexMove[code & 7]);
        pcm[i] = int16_t(pred);
    }
}

void closeMic() {
    if (!s_mic) return;
    SDL_CloseAudioDevice(s_mic);
    s_mic = 0;
    s_talking = false;
}

void openMic() {
    if (s_mic || s_micFailed) return;
    if (!SDL_WasInit(SDL_INIT_AUDIO) && SDL_InitSubSystem(SDL_INIT_AUDIO) != 0) {
        s_micFailed = true;
        gx::logmsg("voice chat: no audio (%s)", SDL_GetError());
        return;
    }
    SDL_AudioSpec want, got;
    memset(&want, 0, sizeof want);
    want.freq = kRate, want.format = AUDIO_S16SYS, want.channels = 1, want.samples = 512;
    s_mic = SDL_OpenAudioDevice(nullptr, 1, &want, &got, 0);  // converted to what was asked for
    if (!s_mic) {
        s_micFailed = true;
        gx::logmsg("voice chat: the microphone could not be opened (%s)", SDL_GetError());
        s_lines.push_back({-1, "The microphone could not be opened.", SDL_GetTicks()});
        return;
    }
    SDL_PauseAudioDevice(s_mic, 0);
    gx::logmsg("voice chat: the microphone is open");
}

void voiceTick(uint32_t now) {
    // the others', heard
    int slot = 0;
    uint8_t data[400];
    int16_t pcm[kFrame];
    voiceVolume();
    for (int n = 0; mpg_next_voice && n < 64; n++) {
        const int size = mpg_next_voice(&slot, data, sizeof data);
        if (size <= 0) break;
        if (size != kPacket || slot < 0 || slot >= 8 || slot == (mpg_slot ? mpg_slot() : -1)) continue;
        if (!s_voiceVolume) continue;
        decode(data, pcm);
        if (port_voice_play) port_voice_play(slot, pcm, kFrame, kRate);
        s_heardAt[slot] = now ? now : 1;
    }
    // ours, sent
    if (!voiceMode()) {
        closeMic();
        return;
    }
    openMic();
    if (!s_mic) return;
    const bool held = !s_open && SDL_GetKeyboardFocus() && SDL_GetKeyboardState(nullptr)[voiceKey()];
    // a game that stood still (loading): what was said meanwhile is old
    if (SDL_GetQueuedAudioSize(s_mic) > Uint32(kRate)) SDL_ClearQueuedAudio(s_mic);
    s_talking = false;
    while (SDL_GetQueuedAudioSize(s_mic) >= kFrame * 2) {
        if (SDL_DequeueAudio(s_mic, pcm, kFrame * 2) != kFrame * 2) break;
        bool send = held;
        if (voiceMode() == 2) {  // when someone speaks, and a moment after
            double sum = 0;
            for (int i = 0; i < kFrame; i++) sum += double(pcm[i]) * pcm[i];
            if (sqrt(sum / kFrame) > 500.0) s_speechUntil = now + 400;
            send = int32_t(s_speechUntil - now) > 0;
        }
        if (!send) continue;
        uint8_t out[kPacket];
        encode(pcm, out);
        if (mpg_voice_send) mpg_voice_send(out, kPacket);
        s_talking = true;
    }
    if (held || (voiceMode() == 2 && int32_t(s_speechUntil - now) > 0)) s_talking = true;
}

// ---------------------------------------------------------------- shown

void show(uint32_t now) {
    std::string text;
    const auto add = [&](const std::string& line) { text += (text.empty() ? "" : "\n") + line; };
    if (chatOn()) {
        const int most = s_open ? kShownOpen : kShownClosed;
        std::vector<const Line*> rows;
        for (auto it = s_lines.rbegin(); it != s_lines.rend() && int(rows.size()) < most; ++it)
            if (s_open || now - it->at < kShowMs) rows.push_back(&*it);
        for (auto it = rows.rbegin(); it != rows.rend(); ++it) {
            const Line& l = **it;
            if (l.slot < 0) add("#b0b0b0 " + l.text);
            else add(std::string(kColours[l.slot & 7]) + " " + shown(mpg_display_name ? mpg_display_name(l.slot) : "") + ": " + l.text);
        }
    } else
        for (const Line& l : s_lines)
            if (l.slot < 0 && now - l.at < kShowMs) add("#b0b0b0 " + l.text);
    // who is speaking
    std::string speaking;
    for (int i = 0; i < 8; i++)
        if (s_heardAt[i] && now - s_heardAt[i] < 400)
            speaking += (speaking.empty() ? "" : ", ") + shown(mpg_display_name ? mpg_display_name(i) : "");
    if (!speaking.empty()) add("#90e0a0 Speaking: " + speaking);
    if (s_talking) add("#90e0a0 Your microphone is on");
    if (s_open) {
        // the end of a long line, so what is typed is always seen
        std::string typed = shown(s_typed);
        if (typed.size() > 60) typed = "..." + typed.substr(typed.size() - 57);
        add("#ffffff Say: " + typed + (now / 500 % 2 ? "_" : " "));
    }
    if (text == s_panel) return;
    s_panel = text;
    GXPC_ExtOverlaySet(GXPC_EXT_OVERLAY_CHAT, text.c_str());
}

}  // namespace

namespace gx {

bool chatOpen() { return s_open; }

bool chatHandleEvent(const SDL_Event& ev) {
    if (ev.type == SDL_KEYUP && ev.key.keysym.scancode == chatKey()) s_skipText = false;
    if (!s_open) {
        if (ev.type != SDL_KEYDOWN || ev.key.repeat || ev.key.keysym.scancode != chatKey() ||
            (ev.key.keysym.mod & (KMOD_CTRL | KMOD_ALT | KMOD_GUI)) || !online() || !chatOn())
            return false;
        open();
        return true;
    }
    switch (ev.type) {
    case SDL_TEXTINPUT:
        if (s_skipText) {
            s_skipText = false;
            return true;
        }
        if (s_typed.size() + strlen(ev.text.text) <= kMostText) s_typed += ev.text.text;
        return true;
    case SDL_TEXTEDITING:
        return true;
    case SDL_KEYDOWN:
        s_skipText = s_skipText && ev.key.keysym.scancode == chatKey() && ev.key.repeat;
        switch (ev.key.keysym.sym) {
        case SDLK_RETURN:
        case SDLK_KP_ENTER: {
            size_t a = s_typed.find_first_not_of(' '), b = s_typed.find_last_not_of(' ');
            if (a != std::string::npos && mpg_chat_send && !mpg_chat_send(s_typed.substr(a, b - a + 1).c_str()))
                s_lines.push_back({-1, "Not sent: a moment between lines, please.", SDL_GetTicks()});
            close();
            break;
        }
        case SDLK_ESCAPE:
            close();
            break;
        case SDLK_BACKSPACE:
            dropLast(s_typed);
            break;
        case SDLK_v:
            if (ev.key.keysym.mod & (KMOD_CTRL | KMOD_GUI)) {
                char* clip = SDL_GetClipboardText();
                for (const char* p = clip; p && *p && s_typed.size() < kMostText; p++)
                    if (uint8_t(*p) >= 0x20) s_typed += *p;
                while (s_typed.size() >= kMostText) dropLast(s_typed);
                SDL_free(clip);
            }
            break;
        default:
            break;
        }
        return true;
    default:
        return false;  // (keys let go reach the game: none stays held)
    }
}

void chatTick() {
    static bool was = false;
    if (!online()) {
        if (was) {
            close();
            closeMic();
            s_lines.clear();
            s_micFailed = false;
            memset(s_heardAt, 0, sizeof s_heardAt);
            s_panel.clear();
            GXPC_ExtOverlaySet(GXPC_EXT_OVERLAY_CHAT, "");
        }
        was = false;
        return;
    }
    was = true;
    const uint32_t now = SDL_GetTicks();
    if (s_open && !chatOn()) close();
    int slot = 0;
    char text[256];
    while (mpg_next_chat && mpg_next_chat(&slot, text, sizeof text))
        if (chatOn()) s_lines.push_back({slot < 0 || slot > 7 ? 0 : slot, shown(text), now});
    while (int(s_lines.size()) > kMostKept) s_lines.pop_front();
    voiceTick(now);
    show(now);
}

void chatShutdown() { closeMic(); }

}  // namespace gx

// The settings menu's (ext/multiplayer/sync/mp_settings.cpp)
extern "C" int GXPC_ChatGet(int what) { return what == 0 ? (chatOn() ? 1 : 0) : what == 1 ? voiceMode() : voiceVolume(); }
extern "C" void GXPC_ChatSet(int what, int value) {
    if (what == 0) s_chatOn = value != 0;
    else if (what == 1) s_voiceMode = value < 0 || value > 2 ? 0 : value, s_micFailed = false;
    else {
        s_voiceVolume = value < 0 ? 0 : value > 200 ? 200 : value;
        if (port_voice_volume) port_voice_volume(s_voiceVolume);
    }
}
