// The multiplayer host's options in the game's settings menu (port_settings.h,
// on the Gameplay page while hosting): Player Collision, the host's word on
// whether players collide (mpg_collision; a server mod may override it).
// Started from SMS Launcher, the menu's change is saved as `mpCollision`
// for the launcher's next host (SMS_MULTIPLAYER_COLLISION).
#include "port_settings.h"

#include "../mp_game_api.h"

// The chat's (platform/gx/src/gx_chat.cpp): 0 text chat on, 1 the voice chat (off, push to talk, open), 2 its volume
extern "C" int GXPC_ChatGet(int what) __attribute__((weak));
extern "C" void GXPC_ChatSet(int what, int value) __attribute__((weak));

namespace {

int inGame() { return mpg_role() != MPG_ROLE_OFF && GXPC_ChatGet && GXPC_ChatSet; }
int chatGet() { return GXPC_ChatGet(0); }
int chatSet(int v) { GXPC_ChatSet(0, v); return 1; }
int voiceCount() { return 3; }
const char* voiceName(int i) { return i == 2 ? "Open Microphone" : i == 1 ? "Push to Talk" : "Off"; }
int voiceGet() { return GXPC_ChatGet(1); }
int voiceSet(int v) { GXPC_ChatSet(1, v); return 1; }
int volumeCount() { return 9; }
const char* volumeName(int i)
{
	static const char* const kNames[] = {"Off", "25", "50", "75", "100", "125", "150", "175", "200"};
	return i >= 0 && i < 9 ? kNames[i] : "";
}
int volumeGet() { return (GXPC_ChatGet(2) + 12) / 25; }
int volumeSet(int v) { GXPC_ChatSet(2, v * 25); return 1; }

int hosting() { return mpg_role() == MPG_ROLE_HOST; }
int offOnCount() { return 2; }
const char* offOnName(int i) { return i ? "On" : "Off"; }
int collisionGet() { return mpg_collision_setting() ? 1 : 0; }
int collisionSet(int v) { return mpg_set_collision_setting(v != 0); }

const PortSetting kSettings[] = {
	{"mpCollision", PORT_SETTINGS_PAGE_GAMEPLAY, 60, "Player Collision",
	 "Hosting: players bump into each other and bounce off heads, in every game.", 0, hosting, offOnCount,
	 offOnName, collisionGet, collisionSet},
	{"mpChat", PORT_SETTINGS_PAGE_GAMEPLAY, 61, "Chat",
	 "What the players type. T opens the line, Enter sends it.", 0, inGame, offOnCount, offOnName, chatGet, chatSet},
	{"mpVoice", PORT_SETTINGS_PAGE_GAMEPLAY, 62, "Voice Chat",
	 "Uses your microphone. Push to Talk sends your voice while you hold C.", 0, inGame, voiceCount, voiceName, voiceGet,
	 voiceSet},
	{"mpVoiceVolume", PORT_SETTINGS_PAGE_GAMEPLAY, 63, "Voice Volume",
	 "How loud the other players' voices are. Off mutes them.", 0, inGame, volumeCount, volumeName, volumeGet, volumeSet},
};

} // namespace

extern "C" const PortSetting* mp_port_settings(int* count)
{
	*count = (int)(sizeof kSettings / sizeof kSettings[0]);
	return kSettings;
}
