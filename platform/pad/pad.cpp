// PAD: controller 1 from the keyboard, SDL game controllers and/or a GameCube
// adapter (gc_adapter.cpp); controller 2 is split-screen co-op's second player
// (SMS_COOP, below), ports 3-4 are empty. Input arrives as SDL2 events
// through the GX layer's event hook (sms_gx_set_event_callback /
// sms_gx_pump_events, weak here so the port still links and runs without
// platform/gx). Bindings load from bindings.txt
// (see README.md); SMS_BINDINGS=path overrides the location. Controller 1's
// rumble motor drives the controller in use (sms_gx_rumble).
//
// Only SDL2's stable event ABI is used (mirrored below), so this file needs no
// SDL headers or library: the 32-bit build works without i386 SDL packages.
#include "port_compat.h"
#include "port_platform.h"
#include "port_savestate.h"
#include "port_character.h"
#include "gc_adapter.h"
#include "port_setting_list.h"
#include "port_settings.h"
#include "port_hud_settings.h"
#include "port_coop.h"
#include <dolphin/pad.h>
#include <string.h>
#include <strings.h>
#include <ctype.h>
#include <math.h>
#include <dlfcn.h>
#include <algorithm>
#include <chrono>
#include <vector>

// --- SDL2 event ABI (SDL_events.h, SDL_scancode.h, SDL_gamecontroller.h) ---
namespace sdl {
enum {
	QUIT = 0x100, WINDOWEVENT = 0x200, KEYDOWN = 0x300, KEYUP = 0x301, MOUSEMOTION = 0x400,
	MOUSEBUTTONDOWN = 0x401, MOUSEBUTTONUP = 0x402, MOUSEWHEEL = 0x403,
	CAXIS = 0x650, CBUTTONDOWN = 0x651, CBUTTONUP = 0x652, CDEVICEREMOVED = 0x654
};
enum { WINDOWEVENT_FOCUS_GAINED = 12, WINDOWEVENT_FOCUS_LOST = 13 };
struct WindowEvent {
	u32 type, timestamp, windowID;
	u8 event, p1, p2, p3;
	s32 data1, data2;
};
struct MouseMotionEvent {
	u32 type, timestamp, windowID, which, state;
	s32 x, y, xrel, yrel;
};
struct MouseButtonEvent {
	u32 type, timestamp, windowID, which;
	u8 button, state, clicks, p1;
	s32 x, y;
};
struct MouseWheelEvent {
	u32 type, timestamp, windowID, which;
	s32 x, y;
	u32 direction;
};
const u32 TOUCH_MOUSEID = 0xFFFFFFFFu; // a mouse event SDL made from a touch
const u32 MOUSEWHEEL_FLIPPED = 1;
struct KeyboardEvent {
	u32 type, timestamp, windowID;
	u8 state, repeat, pad2, pad3;
	s32 scancode, sym;
	u16 mod;
	u32 unused;
};
struct ControllerAxisEvent {
	u32 type, timestamp;
	s32 which;
	u8 axis, p1, p2, p3;
	s16 value;
	u16 p4;
};
struct ControllerButtonEvent {
	u32 type, timestamp;
	s32 which;
	u8 button, state, p1, p2;
};
struct ControllerDeviceEvent {
	u32 type, timestamp;
	s32 which;
};
} // namespace sdl

extern "C" {
__attribute__((weak)) void sms_gx_set_event_callback(void (*cb)(const union SDL_Event* ev));
__attribute__((weak)) void sms_gx_pump_events(void);
__attribute__((weak)) int sms_gx_rumble(unsigned short strength);
__attribute__((weak)) void sms_gx_rumble_shutdown(void);
__attribute__((weak)) int sms_gx_fludd_trigger(int level);
__attribute__((weak)) int GXPC_IsHeadless(void);
__attribute__((weak)) int GXPC_ControllerCount(void);
__attribute__((weak)) int GXPC_ControllerType(int which);
__attribute__((weak)) int GXPC_MouseCaptured(void);
__attribute__((weak)) int GXPC_GameInputBlocked(void);
__attribute__((weak)) int GXPC_SettingsMenuIsOpen(void);
__attribute__((weak)) int GXPC_RequestQuit(void);
}

// PC camera options, read by the camera code (decomp-patches/zzz-pc-camera.patch):
//   SMS_CAMERA_INVERT_X / _Y   flip the C-stick on that axis, and _Y mouse look's
//                              up and down too (the mouse turns the view left and
//                              right the way it moves, whichever way the C-stick
//                              is set to)
//   SMS_FLUDD_AIM_INVERT_Y     flips the control stick's up and down while Mario
//                              aims FLUDD spraying in place (R all the way down,
//                              or L held to walk sideways); unset, it follows
//                              SMS_CAMERA_INVERT_Y (and the menu's Invert Camera Y
//                              until the menu's own switch is changed)
//                              (decomp-patches/zzz-camera-03-fludd-aim-invert-y.patch)
//   SMS_CAMERA_SPEED=percent   scales manual camera rotation (100 = retail)
//   SMS_FREE_CAMERA=1          the camera stays where it is put (no auto swing-back)
//   SMS_MOUSE_SENSITIVITY=%    mouse look speed, when the GX layer captures the mouse
//   SMS_CLOSE_CAMERA_CSTICK=1  the C-stick turns (and aims FLUDD in) the Y close-up
//                              camera too (decomp-patches/zzz-camera-04-close-camera-cstick.patch),
//                              and turns Mario and tilts FLUDD while he sprays in
//                              place, R all the way down or L held to walk sideways
//                              (decomp-patches/zzz-camera-07-stance-cstick-aim.patch)
//   SMS_CLOSE_CAMERA_MOUSE=0   mouse look leaves the Y close-up camera alone; by
//                              default it turns it, and so aims FLUDD in it
//                              (decomp-patches/zzz-camera-05-close-camera-mouse.patch),
//                              and in the spray-in-place stance it turns Mario and
//                              tilts FLUDD (decomp-patches/zzz-camera-08-stance-mouse-aim.patch)
//   SMS_MOUSE_ORBIT=0          the mouse's up/down acts as the C-stick's again
//                              (nearer and lower, or further and higher) instead
//                              of tilting the camera around Mario
//   SMS_CSTICK_ORBIT=1         the C-stick's up/down tilts the camera around Mario
//                              as the mouse's does, instead of moving it nearer or
//                              further; holding CAMERA_ZOOM (the right stick's
//                              press) moves it nearer or further again
//                              (decomp-patches/zzz-camera-06-cstick-orbit.patch)
// and the mouse wheel zooms the camera in and out (decomp-patches/zzz-camera-02).
extern "C" {
int port_free_camera      = 0;
int port_fludd_aim_invert_y = 0;
int port_close_camera_cstick = 0;
int port_close_camera_mouse  = 1;
// Presses of MAP so far; the radar (src/radar.cpp) opens or closes its full
// map on each.
int port_radar_map_presses = 0;
// 1 while Mario has FLUDD and his stage is running (not paused, not a movie or
// a menu): ext/dualsense sets it for the DualSense's FLUDD trigger (below).
int port_fludd_trigger_ready = 0;
f32 port_camera_speed_x   = 1.0f;
f32 port_camera_speed_y   = 1.0f;
// Mouse orbit (zzz-camera-02): whether the mouse's up/down tilts the camera,
// and the tilt so far in s16 angle units (the camera keeps it in range).
int port_mouse_orbit         = 1;
f32 port_camera_mouse_pitch  = 0.0f;
// C-stick orbit (zzz-camera-06): whether the C-stick's up/down tilts the camera
// this frame (the setting, unless CAMERA_ZOOM is held). The tilt is the mouse's.
int port_cstick_orbit        = 0;
// The camera's distance from Mario as a share of the game's own, which the
// mouse wheel sets: it eases toward the wheel's choice.
f32 port_camera_zoom         = 1.0f;
// Frames left in which the camera follows the mouse as closely as it follows
// the C-stick (the game follows a camera left alone more slowly).
int port_camera_mouse_busy   = 0;
// Mouse aim in the spray-in-place stance (zzz-camera-08): the motion the normal
// camera passed on to Mario instead of turning itself, until TMario::squating
// turns him by it (s16 angle units, as far as it would have turned the camera)
// and TNozzleBase::calcGunAngle tilts FLUDD by it (C-stick units).
int port_stance_mouse_turn   = 0;
f32 port_stance_mouse_tilt   = 0.0f;
}

// SMS_RUMBLE_STRENGTH above 100: how much more often the game runs the motor,
// read by RumbleBase::update (decomp-patches/port-10-rumble-boost.patch).
extern "C" {
f32 port_rumble_boost = 1.0f;
}

namespace {

enum Control {
	C_A, C_B, C_X, C_Y, C_Z, C_L, C_R, C_START,
	C_DUP, C_DDOWN, C_DLEFT, C_DRIGHT,
	C_UP, C_DOWN, C_LEFT, C_RIGHT,
	C_CUP, C_CDOWN, C_CLEFT, C_CRIGHT,
	C_HALF, C_QUIT, C_LSOFT, C_RSOFT, C_SAVESTATE, C_LOADSTATE, C_MAP, C_CZOOM, C_HUD, C_CHARACTER, C_COUNT
};
const char* const kControlNames[C_COUNT] = {
	"A", "B", "X", "Y", "Z", "L", "R", "START",
	"DPAD_UP", "DPAD_DOWN", "DPAD_LEFT", "DPAD_RIGHT",
	"STICK_UP", "STICK_DOWN", "STICK_LEFT", "STICK_RIGHT",
	"CSTICK_UP", "CSTICK_DOWN", "CSTICK_LEFT", "CSTICK_RIGHT",
	"HALF_TILT", "QUIT", "L_SOFT", "R_SOFT", "SAVE_STATE", "LOAD_STATE", "MAP", "CAMERA_ZOOM",
	"HUD_TOGGLE", "CHARACTER_NEXT",
};
// SAVE_STATE / LOAD_STATE are the port's, not the GameCube's: a press saves a
// save state, or loads the newest (port_savestate.h). Their bindings are often
// two buttons held together (PAD_LB+PAD_RB), and holding one of the pair keeps
// the other from the game (combo_masks below).
// MAP is the port's too: a press opens or closes the radar's full map
// (src/radar.cpp), counted in port_radar_map_presses.
// HUD_TOGGLE is the port's too: a press hides or shows the game's HUD, the settings menu's
// HUD page's Hide HUD (port_hud_settings.h). H by default.
// CHARACTER_NEXT is the port's as well: a press plays as the next character
// (port_character.h), counted in port_character_presses.
bool is_port_action(int c) { return c == C_SAVESTATE || c == C_LOADSTATE || c == C_MAP || c == C_HUD || c == C_CHARACTER; }
// CAMERA_ZOOM is the port's as well, and no button of the game's: with C-stick
// orbit on (SMS_CSTICK_ORBIT), holding it gives the C-stick's up and down back
// its own job of moving the camera nearer or further. The right stick's press
// (PAD_RSTICK) by default; no key, as the mouse wheel zooms.
// L_SOFT / R_SOFT press L or R part of the way, analog only (no digital click):
// a light press, as on a GameCube trigger before it clicks. How far, 0..255,
// from SMS_SOFT_TRIGGER (percent, default 95: as far as a trigger goes without
// the click). R_SOFT is the middle mouse button by default; L_SOFT is unbound
// unless bindings.txt gives it a key.
int g_softTrigger = 95 * 255 / 100;
// The sticks' dead zone, in percent of a stick's travel (SMS_STICK_DEADZONE, 0 to 50): how far a
// controller's stick, either one, goes before it moves anything; for a stick that drifts, or one
// that feels slow to start. Each axis on its own, as on the console. The default is PADClamp's
// own (ClampRegion's minStick and minSubstick, 15 of a stick's 100), so the game plays as on hardware.
const int kClampDeadzone = 15;
int g_stickDeadzone = kClampDeadzone;
// DualSense FLUDD trigger (SMS_FLUDD_TRIGGER, percent, 0 or unset off): on a DualSense, R2 gets
// harder to pull along its travel while it is FLUDD's trigger (Mario has FLUDD, his stage runs, the
// window has focus and R is bound to R2), up to this share of the controller's strongest resistance
// at the end. Only the force on the trigger: what R2 reads, and so the game, is the same.
int g_fluddTrigger;

struct KeyName {
	const char* name;
	int code;
};
// SDL scancodes are USB HID usage IDs.
// Mouse buttons follow them, as keys: kMouseBase plus SDL's button number.
const int kMouseBase = 512, kKeyCodes = kMouseBase + 8;
const KeyName kKeys[] = {
	{ "A", 4 }, { "B", 5 }, { "C", 6 }, { "D", 7 }, { "E", 8 }, { "F", 9 }, { "G", 10 }, { "H", 11 },
	{ "I", 12 }, { "J", 13 }, { "K", 14 }, { "L", 15 }, { "M", 16 }, { "N", 17 }, { "O", 18 }, { "P", 19 },
	{ "Q", 20 }, { "R", 21 }, { "S", 22 }, { "T", 23 }, { "U", 24 }, { "V", 25 }, { "W", 26 }, { "X", 27 },
	{ "Y", 28 }, { "Z", 29 }, { "1", 30 }, { "2", 31 }, { "3", 32 }, { "4", 33 }, { "5", 34 }, { "6", 35 },
	{ "7", 36 }, { "8", 37 }, { "9", 38 }, { "0", 39 }, { "ENTER", 40 }, { "RETURN", 40 }, { "ESCAPE", 41 },
	{ "ESC", 41 }, { "BACKSPACE", 42 }, { "TAB", 43 }, { "SPACE", 44 }, { "MINUS", 45 }, { "EQUALS", 46 },
	{ "LBRACKET", 47 }, { "RBRACKET", 48 }, { "SEMICOLON", 51 }, { "APOSTROPHE", 52 }, { "COMMA", 54 },
	{ "PERIOD", 55 }, { "SLASH", 56 }, { "F1", 58 }, { "F2", 59 }, { "F3", 60 }, { "F4", 61 },
	{ "F5", 62 }, { "F6", 63 }, { "F7", 64 }, { "F8", 65 }, { "F9", 66 }, { "F10", 67 }, { "F11", 68 },
	{ "F12", 69 },
	{ "RIGHT", 79 }, { "LEFT", 80 }, { "DOWN", 81 }, { "UP", 82 },
	{ "KP_DIVIDE", 84 }, { "KP_MULTIPLY", 85 }, { "KP_MINUS", 86 }, { "KP_PLUS", 87 }, { "KP_ENTER", 88 },
	{ "KP_1", 89 }, { "KP_2", 90 }, { "KP_3", 91 }, { "KP_4", 92 }, { "KP_5", 93 }, { "KP_6", 94 },
	{ "KP_7", 95 }, { "KP_8", 96 }, { "KP_9", 97 }, { "KP_0", 98 },
	{ "LCTRL", 224 }, { "LSHIFT", 225 }, { "LALT", 226 }, { "RCTRL", 228 }, { "RSHIFT", 229 }, { "RALT", 230 },
	{ "MOUSE_LEFT", kMouseBase + 1 }, { "MOUSE_MIDDLE", kMouseBase + 2 }, { "MOUSE_RIGHT", kMouseBase + 3 },
	{ "MOUSE_BACK", kMouseBase + 4 }, { "MOUSE_FORWARD", kMouseBase + 5 },
	{ "MOUSE_X1", kMouseBase + 4 }, { "MOUSE_X2", kMouseBase + 5 },
};

// Default bindings (documented in README.md), laid out for keyboard and mouse
// with mouse look: WASD moves, the mouse turns the camera, left click jumps (A),
// right click dives (B), Q switches the nozzle (X), E is the close-up "Mario
// cam" (Y), the middle button sprays FLUDD softly (R_SOFT) and Space sprays it
// fully (R), Left Shift is L (ground pound, sidestep) and Tab the game's map (Z).
const char* const kDefaultBindings =
    "A = MOUSE_LEFT\n"
    "B = MOUSE_RIGHT\n"
    "X = Q\n"
    "Y = E\n"
    "Z = TAB\n"
    "L = LSHIFT\n"
    "R = SPACE\n"
    "START = ENTER\n"
    "DPAD_UP = 1 KP_8\n"
    "DPAD_DOWN = 2 KP_2\n"
    "DPAD_LEFT = 3 KP_4\n"
    "DPAD_RIGHT = 4 KP_6\n"
    "STICK_UP = W UP\n"
    "STICK_DOWN = S DOWN\n"
    "STICK_LEFT = A LEFT\n"
    "STICK_RIGHT = D RIGHT\n"
    "CSTICK_UP = I\n"
    "CSTICK_DOWN = K\n"
    "CSTICK_LEFT = J\n"
    "CSTICK_RIGHT = L\n"
    "HALF_TILT = LCTRL\n"
    "QUIT = ESCAPE\n"
    "R_SOFT = MOUSE_MIDDLE\n"
    "SAVE_STATE = F5\n"
    "LOAD_STATE = F6\n"
    "MAP = M\n"
    "HUD_TOGGLE = H\n"
    "CHARACTER_NEXT = F4\n";

// A binding is one key or controller button, or two held together, written
// FIRST+SECOND (PAD_LB+PAD_RB, LCTRL+S): the second's code plus one sits above
// kComboShift.
const int kComboShift = 10;
int combo(int first, int second) { return first | (second + 1) << kComboShift; }
int combo_first(int bind) { return bind & ((1 << kComboShift) - 1); }
int combo_second(int bind) { return (bind >> kComboShift) - 1; }

const int kMaxKeys = 8;
int g_bind[C_COUNT][kMaxKeys];
int g_nbind[C_COUNT];
bool g_key[kKeyCodes];
// Game controller state: what controller 1 reads, every SDL controller's
// state put together except the second player's (split-screen co-op below).
s16 g_axis[6];
bool g_cbtn[21];

// Each SDL controller's own state, by its instance id (SDL's `which`), and
// the PADRead (g_reads) at its last use: a button other than Start, or a
// stick or trigger pushed well past its rest.
struct Ctl {
	bool used;
	s32 which;
	s16 axis[6];
	bool btn[21];
	u32 seen;
	bool startWas;  // Start held at the last PADRead
};
const int kPadStart = 6; // SDL_CONTROLLER_BUTTON_START
const int kMaxCtl = 8;
Ctl g_ctl[kMaxCtl];
u32 g_reads;   // PADRead calls so far
u32 g_keySeen; // the PADRead at the keyboard's or mouse's last use
bool g_coop;   // split-screen co-op (below): on unless SMS_COOP=0

Ctl* ctl_of(s32 which, bool make)
{
	for (int i = 0; i < kMaxCtl; i++)
		if (g_ctl[i].used && g_ctl[i].which == which)
			return &g_ctl[i];
	if (!make)
		return nullptr;
	for (int i = 0; i < kMaxCtl; i++)
		if (!g_ctl[i].used) {
			memset(&g_ctl[i], 0, sizeof g_ctl[i]);
			g_ctl[i].used  = true;
			g_ctl[i].which = which;
			return &g_ctl[i];
		}
	return nullptr;
}

// Controller buttons a control reads, from bindings.txt names starting PAD_:
// SDL_CONTROLLER_BUTTON_* numbers, plus the two triggers (analog axes 4 and 5).
// A line lists keys, controller buttons or both; each part replaces only its
// own defaults, so a keyboard-only line keeps the controller layout.
enum { PAD_SRC_LT = 21, PAD_SRC_RT = 22, PAD_SRC_COUNT = 23 };
const KeyName kPadButtons[] = {
	{ "PAD_A", 0 }, { "PAD_B", 1 }, { "PAD_X", 2 }, { "PAD_Y", 3 }, { "PAD_BACK", 4 }, { "PAD_GUIDE", 5 },
	{ "PAD_START", 6 }, { "PAD_LSTICK", 7 }, { "PAD_RSTICK", 8 }, { "PAD_LB", 9 }, { "PAD_RB", 10 },
	{ "PAD_DPUP", 11 }, { "PAD_DPDOWN", 12 }, { "PAD_DPLEFT", 13 }, { "PAD_DPRIGHT", 14 }, { "PAD_MISC", 15 },
	{ "PAD_PADDLE1", 16 }, { "PAD_PADDLE2", 17 }, { "PAD_PADDLE3", 18 }, { "PAD_PADDLE4", 19 },
	{ "PAD_TOUCHPAD", 20 }, { "PAD_LT", PAD_SRC_LT }, { "PAD_RT", PAD_SRC_RT },
};
const int kMaxPad = 4;
int g_pbind[C_COUNT][kMaxPad];
int g_npbind[C_COUNT];
// The built-in controller layout (the one before PAD_ bindings existed).
const struct { int control, source; } kDefaultPad[] = {
	{ C_A, 0 }, { C_B, 1 }, { C_X, 2 }, { C_Y, 3 }, { C_Z, 10 }, { C_L, PAD_SRC_LT }, { C_R, PAD_SRC_RT },
	{ C_START, 6 }, { C_DUP, 11 }, { C_DDOWN, 12 }, { C_DLEFT, 13 }, { C_DRIGHT, 14 },
	{ C_SAVESTATE, combo(9, 10) }, // L1 + R1 (LB + RB)
	{ C_MAP, 4 },                  // Back (View, Select, Share)
	{ C_CZOOM, 8 },                // the right stick's press
};
bool g_inited;
// SMS_CAMERA_INVERT_X / SMS_CAMERA_INVERT_Y=1 flip the C-stick, which only
// turns the camera.
bool g_invert_cx, g_invert_cy;
// SMS_FLUDD_AIM_INVERT_Y=1 (port_fludd_aim_invert_y): the control stick's up and
// down when aiming FLUDD in place. Unset, it follows Invert camera Y.
bool g_invertFluddY, g_fluddYFollowsCamera = true;
// SMS_CLOSE_CAMERA_CSTICK=1 (port_close_camera_cstick), SMS_CLOSE_CAMERA_MOUSE=0
// (port_close_camera_mouse)
bool g_closeCameraCStick, g_closeCameraMouse = true;
// SMS_CSTICK_ORBIT=1 (port_cstick_orbit, while CAMERA_ZOOM is not held)
bool g_cstickOrbit;
// mouse look (see above): its speed, and the motion not yet given to the camera
float g_mouseSens = 1.0f;
int g_mouseDX, g_mouseDY;
// The same motion for a first-person mod's mouse look (api->held_fludd take_mouse), taken apart
// from the camera's: dropped when nothing takes it (g_lookTaken), as the camera's.
int g_lookDX, g_lookDY;
u32 g_lookTaken;
// The PADRead at which a camera last took the mouse's motion. Motion no camera
// takes (a fixed or talk camera, a cutscene, the pause menu) is dropped once
// kMouseKeepReads go by without one, instead of turning the normal camera by
// all of it at once when it is back.
u32 g_mouseTaken;
const u32 kMouseKeepReads = 2;
// mouse wheel zoom: the share of the game's distance chosen, its limits, and
// how much one notch changes it
float g_zoomGoal = 1.0f;
const float kZoomMin = 0.5f, kZoomMax = 2.5f, kZoomStep = 1.12f;
// The wheel turned: up (positive) brings the camera in, down moves it out.
void zoom_notches(int notches)
{
	for (int i = 0; i < (notches < 0 ? -notches : notches); i++)
		g_zoomGoal = notches < 0 ? g_zoomGoal * kZoomStep : g_zoomGoal / kZoomStep;
	g_zoomGoal = g_zoomGoal < kZoomMin ? kZoomMin : g_zoomGoal > kZoomMax ? kZoomMax : g_zoomGoal;
}
// Input is ignored while another window has focus: SDL still reports
// controllers then (SDL_JOYSTICK_ALLOW_BACKGROUND_EVENTS), so a controller used
// in another app would also play the game. Losing focus releases everything
// held; a button still down when focus returns counts once pressed again.
// SMS_BACKGROUND_INPUT=1 keeps input live without focus (scripted presses too).
// Starts focused, so a window system that never reports focus changes nothing.
bool g_focused = true, g_backgroundInput;

// Rumble. The GameCube's motor is only on or off: the game rumbles weakly by
// running it on some frames only (RumbleMgr). The GameCube adapter plays it
// the same way; other controllers rumble at the share of frames it is on
// (sms_gx_rumble). SMS_RUMBLE=0 turns it off; SMS_RUMBLE_STRENGTH=percent scales it
// (SDL controllers only: the GameCube adapter's motors are on or off too).
// Above 100 the motor is at full strength and the game runs it on more frames
// (port_rumble_boost, decomp-patches/port-10), on every controller.
u16 g_rumbleStrength = 0xFFFF;
bool g_motor; // controller 1's motor, as the game last set it

// The DualSense FLUDD trigger (g_fluddTrigger): its strength at the end of R2's travel, 1 to 8,
// while R2 is FLUDD's trigger, and 0 (no resistance) otherwise. The GX layer sends it to the
// controller in use when it changes, if that is a DualSense.
void update_fludd_trigger(bool blocked)
{
	if (!sms_gx_fludd_trigger)
		return;
	bool r2 = false;
	for (int i = 0; i < g_npbind[C_R]; i++)
		r2 = r2 || g_pbind[C_R][i] == PAD_SRC_RT;
	const bool on = g_fluddTrigger && port_fludd_trigger_ready && g_focused && !blocked && r2;
	sms_gx_fludd_trigger(on ? std::max(1, (g_fluddTrigger * 8 + 50) / 100) : 0);
}

// Sends the motor's state, off while another window has focus.
void update_rumble()
{
	const bool on = g_motor && g_focused && g_rumbleStrength;
	if (sms_gx_rumble)
		sms_gx_rumble(on ? g_rumbleStrength : 0);
	gc_adapter_rumble(on);
}

void stop_rumble_at_exit()
{
	if (sms_gx_fludd_trigger)
		sms_gx_fludd_trigger(0);
	if (sms_gx_rumble_shutdown)
		sms_gx_rumble_shutdown();
	if (!g_motor)
		return;
	g_motor = false;
	update_rumble();
	gc_adapter_flush_rumble();
}

void release_all()
{
	memset(g_key, 0, sizeof g_key);
	memset(g_axis, 0, sizeof g_axis);
	memset(g_cbtn, 0, sizeof g_cbtn);
	for (int i = 0; i < kMaxCtl; i++) {
		memset(g_ctl[i].axis, 0, sizeof g_ctl[i].axis);
		memset(g_ctl[i].btn, 0, sizeof g_ctl[i].btn);
	}
	g_mouseDX = g_mouseDY = 0;
}

bool env_on(const char* name)
{
	const char* e = getenv(name);
	return e && *e && strcmp(e, "0") != 0;
}
float env_percent(const char* name, float lo, float hi)
{
	const char* v = getenv(name);
	if (!v || !*v)
		return 1.0f;
	float f = (float)atof(v) / 100.0f;
	return f < lo ? lo : f > hi ? hi : f;
}

int pad_code(const char* name)
{
	for (size_t i = 0; i < sizeof kPadButtons / sizeof kPadButtons[0]; i++)
		if (strcasecmp(kPadButtons[i].name, name) == 0)
			return kPadButtons[i].code;
	return -1;
}

int key_code(const char* name)
{
	for (size_t i = 0; i < sizeof kKeys / sizeof kKeys[0]; i++)
		if (strcasecmp(kKeys[i].name, name) == 0)
			return kKeys[i].code;
	if (name[0] == '#')
		return atoi(name + 1); // raw scancode
	return -1;
}

void parse_bindings(const char* text, const char* source)
{
	const char* p = text;
	int line      = 0;
	while (*p) {
		line++;
		char buf[256];
		size_t n = strcspn(p, "\n");
		if (n >= sizeof buf)
			n = sizeof buf - 1;
		memcpy(buf, p, n);
		buf[n] = 0;
		p += n + (p[n] == '\n');
		char* hash = strchr(buf, '#');
		if (hash && (hash == buf || hash[-1] == ' ' || hash[-1] == '\t'))
			*hash = 0;
		char* eq = strchr(buf, '=');
		if (!eq)
			continue;
		*eq        = 0;
		char* name = strtok(buf, " \t");
		if (!name)
			continue;
		int c = -1;
		for (int i = 0; i < C_COUNT; i++)
			if (strcasecmp(kControlNames[i], name) == 0)
				c = i;
		if (c < 0) {
			port_log("[pad] %s:%d: unknown control '%s'\n", source, line, name);
			continue;
		}
		int keys[kMaxKeys], nkeys = 0, pads[kMaxPad], npads = 0;
		bool anyKey = false, anyPad = false;
		for (char* k = strtok(eq + 1, " \t,"); k; k = strtok(NULL, " \t,")) {
			// FIRST+SECOND: two keys or two controller buttons held together
			char* second = strchr(k, '+');
			if (second)
				*second++ = 0;
			const bool pad = strncasecmp(k, "PAD_", 4) == 0;
			if (second && (strncasecmp(second, "PAD_", 4) == 0) != pad) {
				port_log("[pad] %s:%d: '%s+%s' mixes a key and a controller button\n", source, line, k, second);
				continue;
			}
			if (pad) {
				anyPad   = true;
				int code = pad_code(k), code2 = second ? pad_code(second) : -1;
				if (code < 0 || (second && code2 < 0))
					port_log("[pad] %s:%d: unknown controller button '%s'\n", source, line, code < 0 ? k : second);
				else if (npads < kMaxPad)
					pads[npads++] = second ? combo(code, code2) : code;
				continue;
			}
			anyKey   = true;
			int code = key_code(k), code2 = second ? key_code(second) : -1;
			if (code < 0 || code >= kKeyCodes || (second && (code2 < 0 || code2 >= kKeyCodes)))
				port_log("[pad] %s:%d: unknown key '%s'\n", source, line, code < 0 || code >= kKeyCodes ? k : second);
			else if (nkeys < kMaxKeys)
				keys[nkeys++] = second ? combo(code, code2) : code;
		}
		// each part replaces only its own defaults; an empty line clears the keys
		if (anyKey || !anyPad) {
			memcpy(g_bind[c], keys, sizeof keys[0] * nkeys);
			g_nbind[c] = nkeys;
		}
		if (anyPad) {
			memcpy(g_pbind[c], pads, sizeof pads[0] * npads);
			g_npbind[c] = npads;
			char list[96] = "";
			for (int i = 0; i < npads; i++)
				for (int part = 0; part < 2; part++)
					for (size_t j = 0; j < sizeof kPadButtons / sizeof kPadButtons[0]; j++)
						if (kPadButtons[j].code == (part ? combo_second(pads[i]) : combo_first(pads[i])))
							snprintf(list + strlen(list), sizeof list - strlen(list), "%s%s",
							         part ? "+" : " ", kPadButtons[j].name);
			port_log("[pad] %s: controller %s =%s\n", source, kControlNames[c], npads ? list : " (none)");
		}
	}
}

void on_event(const union SDL_Event* ev)
{
	u32 type = *(const u32*)ev;
	if (type == sdl::WINDOWEVENT) {
		const sdl::WindowEvent* w = (const sdl::WindowEvent*)ev;
		if (w->event == sdl::WINDOWEVENT_FOCUS_LOST && g_focused && !g_backgroundInput) {
			g_focused = false;
			release_all();
			update_rumble();
			port_log("[pad] window lost focus: ignoring input\n");
		} else if (w->event == sdl::WINDOWEVENT_FOCUS_GAINED && !g_focused) {
			g_focused = true;
			update_rumble();
			port_log("[pad] window has focus: input back on\n");
		}
		return;
	}
	if (!g_focused)
		return;
	switch (type) {
	case sdl::KEYDOWN:
	case sdl::KEYUP: {
		const sdl::KeyboardEvent* k = (const sdl::KeyboardEvent*)ev;
		if (k->scancode >= 0 && k->scancode < 512)
			g_key[k->scancode] = type == sdl::KEYDOWN;
		if (type == sdl::KEYDOWN)
			g_keySeen = g_reads;
		// The quit key asks first, in the window (the quit prompt); a held
		// key's repeats do not ask again.
		if (type == sdl::KEYDOWN && !k->repeat)
			for (int i = 0; i < g_nbind[C_QUIT]; i++)
				if (g_bind[C_QUIT][i] == k->scancode) {
					port_log("[pad] quit key pressed\n");
					if (!(GXPC_RequestQuit && GXPC_RequestQuit()))
						exit(0);
					break;
				}
		break;
	}
	case sdl::MOUSEMOTION: {
		const sdl::MouseMotionEvent* m = (const sdl::MouseMotionEvent*)ev;
		if (GXPC_MouseCaptured && GXPC_MouseCaptured()) {
			g_mouseDX += m->xrel;
			g_mouseDY += m->yrel;
			g_lookDX += m->xrel; // and for a first-person mod's look (port_mouse_take_look)
			g_lookDY += m->yrel;
			g_keySeen = g_reads;
		}
		break;
	}
	// Mouse buttons are keys (MOUSE_LEFT ...). The click that gives mouse look
	// its capture back never gets here (gx_platform.cpp), nor do touches.
	case sdl::MOUSEBUTTONDOWN:
	case sdl::MOUSEBUTTONUP: {
		const sdl::MouseButtonEvent* m = (const sdl::MouseButtonEvent*)ev;
		if (m->which != sdl::TOUCH_MOUSEID && m->button >= 1 && kMouseBase + m->button < kKeyCodes) {
			g_key[kMouseBase + m->button] = type == sdl::MOUSEBUTTONDOWN;
			g_keySeen                     = g_reads;
		}
		break;
	}
	// Scrolling down moves the camera out, up brings it in.
	case sdl::MOUSEWHEEL: {
		const sdl::MouseWheelEvent* w = (const sdl::MouseWheelEvent*)ev;
		const int notches = w->direction == sdl::MOUSEWHEEL_FLIPPED ? -w->y : w->y;
		if (w->which == sdl::TOUCH_MOUSEID || !notches || (GXPC_GameInputBlocked && GXPC_GameInputBlocked()))
			break;
		zoom_notches(notches);
		break;
	}
	case sdl::CAXIS: {
		const sdl::ControllerAxisEvent* a = (const sdl::ControllerAxisEvent*)ev;
		Ctl* c = ctl_of(a->which, true);
		if (c && a->axis < 6) {
			c->axis[a->axis] = a->value;
			if (a->value > 16000 || a->value < -16000)
				c->seen = g_reads;
		}
		break;
	}
	case sdl::CBUTTONDOWN:
	case sdl::CBUTTONUP: {
		const sdl::ControllerButtonEvent* b = (const sdl::ControllerButtonEvent*)ev;
		Ctl* c = ctl_of(b->which, true);
		if (c && b->button < 21) {
			c->btn[b->button] = type == sdl::CBUTTONDOWN;
			if (type == sdl::CBUTTONDOWN && b->button != kPadStart)
				c->seen = g_reads;
		}
		break;
	}
	case sdl::CDEVICEREMOVED: {
		const sdl::ControllerDeviceEvent* d = (const sdl::ControllerDeviceEvent*)ev;
		if (Ctl* c = ctl_of(d->which, false))
			c->used = false;
		break;
	}
	}
}

// How far a trigger is pressed, 0..255.
int trigger(int source) { return g_axis[source == PAD_SRC_LT ? 4 : 5] > 0 ? g_axis[source == PAD_SRC_LT ? 4 : 5] * 255 / 32767 : 0; }

// Keys and controller buttons the game does not see, because the other half
// of a port action's two-button binding is held (combo_masks).
bool g_keyMasked[kKeyCodes], g_padMasked[PAD_SRC_COUNT];

bool pad_down(int s) { return s == PAD_SRC_LT || s == PAD_SRC_RT ? trigger(s) >= 250 : g_cbtn[s]; }
// Pressed at all: a trigger part of the way counts.
bool pad_touched(int s) { return s == PAD_SRC_LT || s == PAD_SRC_RT ? trigger(s) >= 26 : g_cbtn[s]; }

// Holding one half of a port action's two-button binding (LB of LB+RB) hides
// the other half from the game until that is let go, so saving a state with
// L1 + R1 (LB + RB) does not also press Z.
void combo_masks()
{
	bool key[kKeyCodes] = {}, pad[PAD_SRC_COUNT] = {};
	for (int c = 0; c < C_COUNT; c++) {
		if (!is_port_action(c))
			continue;
		for (int i = 0; i < g_nbind[c]; i++) {
			const int a = combo_first(g_bind[c][i]), b = combo_second(g_bind[c][i]);
			if (b >= 0) {
				key[a] = key[a] || g_key[b];
				key[b] = key[b] || g_key[a];
			}
		}
		for (int i = 0; i < g_npbind[c]; i++) {
			const int a = combo_first(g_pbind[c][i]), b = combo_second(g_pbind[c][i]);
			if (b >= 0) {
				pad[a] = pad[a] || pad_touched(b);
				pad[b] = pad[b] || pad_touched(a);
			}
		}
	}
	for (int k = 0; k < kKeyCodes; k++)
		g_keyMasked[k] = key[k] || (g_keyMasked[k] && g_key[k]);
	for (int s = 0; s < PAD_SRC_COUNT; s++)
		g_padMasked[s] = pad[s] || (g_padMasked[s] && pad_touched(s));
}

// A control's bound keys or controller buttons (a trigger counts once it
// clicks); a two-button binding needs both. The game's controls skip what
// combo_masks hides.
bool held(int c)
{
	const bool game = !is_port_action(c);
	for (int i = 0; i < g_nbind[c]; i++) {
		const int a = combo_first(g_bind[c][i]), b = combo_second(g_bind[c][i]);
		if (g_key[a] && !(game && g_keyMasked[a]) && (b < 0 || (g_key[b] && !(game && g_keyMasked[b]))))
			return true;
	}
	for (int i = 0; i < g_npbind[c]; i++) {
		const int a = combo_first(g_pbind[c][i]), b = combo_second(g_pbind[c][i]);
		if (pad_down(a) && !(game && g_padMasked[a]) && (b < 0 || (pad_down(b) && !(game && g_padMasked[b]))))
			return true;
	}
	return false;
}

// L or R's analog pressure: its triggers' own travel, full for a key or button.
int analog_trigger(int c)
{
	int v = 0;
	for (int i = 0; i < g_npbind[c]; i++) {
		const int s = g_pbind[c][i];
		if ((s == PAD_SRC_LT || s == PAD_SRC_RT) && !g_padMasked[s])
			v = std::max(v, trigger(s));
	}
	return held(c) ? 255 : v;
}

// An SDL controller's axis, -32768..32767, as a GameCube stick reads: about -100..100 at the rim.
int axis100(int v) { return std::max(v * 100 / 32767, -100); }

// A stick's axis (axis100, or a GameCube adapter's) with the dead zone (g_stickDeadzone) taken off,
// for PADClamp: what is left past it is spread over the travel past PADClamp's own dead zone, with
// that dead zone added back, so PADClamp's taking it off leaves just that. The rim reads the same at
// any setting, and the default changes nothing.
int dead_zone(int x)
{
	const int m = x < 0 ? -x : x;
	if (m <= g_stickDeadzone)
		return 0;
	const int v = kClampDeadzone + (m - g_stickDeadzone) * (100 - kClampDeadzone) / (100 - g_stickDeadzone);
	return x < 0 ? -std::min(v, 128) : std::min(v, 127);
}

void autopress_init();

void init()
{
	if (g_inited)
		return;
	g_inited = true;
	port_free_camera    = env_on("SMS_FREE_CAMERA");
	port_camera_speed_x = port_camera_speed_y = env_percent("SMS_CAMERA_SPEED", 0.1f, 4.0f);
	g_mouseSens         = env_percent("SMS_MOUSE_SENSITIVITY", 0.05f, 10.0f);
	if (const char* e = getenv("SMS_MOUSE_ORBIT"))
		port_mouse_orbit = !*e || env_on("SMS_MOUSE_ORBIT");
	g_backgroundInput   = env_on("SMS_BACKGROUND_INPUT") || env_on("SMS_AUTOPRESS");
	// co-op is on unless SMS_COOP=0 (an online game never has it)
	if (const char* e = getenv("SMS_COOP"))
		g_coop = !(*e && !env_on("SMS_COOP"));
	else
		g_coop = true;
	if (const char* mp = getenv("SMS_MULTIPLAYER"))
		if (*mp && strcmp(mp, "0") != 0 && strcmp(mp, "off") != 0)
			g_coop = false;
	if (g_backgroundInput)
		port_log("[pad] input stays on while the window is in the background\n");
	if (const char* e = getenv("SMS_SOFT_TRIGGER"))
		if (*e) {
			// stays below the click (250), or it would no longer be a soft press
			const int pct = atoi(e) < 5 ? 5 : atoi(e) > 95 ? 95 : atoi(e);
			g_softTrigger = pct * 255 / 100;
			port_log("[pad] soft L/R press: %d%%\n", pct);
		}
	if (const char* e = getenv("SMS_STICK_DEADZONE"))
		if (*e) {
			g_stickDeadzone = atoi(e) < 0 ? 0 : atoi(e) > 50 ? 50 : atoi(e);
			if (g_stickDeadzone != kClampDeadzone)
				port_log("[pad] stick dead zone: %d%%\n", g_stickDeadzone);
		}
	if (const char* e = getenv("SMS_FLUDD_TRIGGER")) {
		g_fluddTrigger = atoi(e) < 0 ? 0 : atoi(e) > 100 ? 100 : atoi(e);
		if (g_fluddTrigger)
			port_log("[pad] DualSense FLUDD trigger: %d%%\n", g_fluddTrigger);
	}
	if (const char* e = getenv("SMS_RUMBLE"))
		if (*e && !env_on("SMS_RUMBLE")) {
			g_rumbleStrength = 0;
			port_log("[pad] rumble off\n");
		}
	if (const char* e = getenv("SMS_RUMBLE_STRENGTH"))
		if (*e && g_rumbleStrength) {
			const int pct    = atoi(e) < 0 ? 0 : atoi(e) > 200 ? 200 : atoi(e);
			g_rumbleStrength = (u16)((pct < 100 ? pct : 100) * 0xFFFF / 100);
			port_rumble_boost = pct > 100 ? pct / 100.0f : 1.0f;
			port_log("[pad] rumble strength: %d%%\n", pct);
		}
	atexit(stop_rumble_at_exit);
	if (port_free_camera || port_camera_speed_x != 1.0f)
		port_log("[pad] camera: free camera %s, speed %d%%\n", port_free_camera ? "on" : "off",
		         (int)(port_camera_speed_x * 100.0f + 0.5f));
	for (size_t i = 0; i < sizeof kDefaultPad / sizeof kDefaultPad[0]; i++)
		g_pbind[kDefaultPad[i].control][g_npbind[kDefaultPad[i].control]++] = kDefaultPad[i].source;
	parse_bindings(kDefaultBindings, "defaults");
	g_invert_cx = env_on("SMS_CAMERA_INVERT_X");
	g_invert_cy = env_on("SMS_CAMERA_INVERT_Y");
	if (const char* e = getenv("SMS_FLUDD_AIM_INVERT_Y"))
		g_fluddYFollowsCamera = !*e;
	g_invertFluddY = g_fluddYFollowsCamera ? g_invert_cy : env_on("SMS_FLUDD_AIM_INVERT_Y");
	g_closeCameraCStick = env_on("SMS_CLOSE_CAMERA_CSTICK");
	if (g_closeCameraCStick)
		port_log("[pad] the C-stick turns the close-up camera, and aims FLUDD in place\n");
	if (const char* e = getenv("SMS_CLOSE_CAMERA_MOUSE"))
		g_closeCameraMouse = !*e || env_on("SMS_CLOSE_CAMERA_MOUSE");
	if (!g_closeCameraMouse)
		port_log("[pad] mouse look leaves the close-up camera alone\n");
	g_cstickOrbit = env_on("SMS_CSTICK_ORBIT");
	if (g_cstickOrbit)
		port_log("[pad] the C-stick's up and down tilts the camera (CAMERA_ZOOM held: nearer or further)\n");
	if (g_invert_cx || g_invert_cy)
		port_log("[pad] camera inverted:%s%s\n", g_invert_cx ? " X" : "", g_invert_cy ? " Y" : "");
	if (g_invertFluddY)
		port_log("[pad] FLUDD's aim in place inverted: Y\n");
	const char* path = getenv("SMS_BINDINGS");
	if (!path)
		path = "bindings.txt";
	FILE* f = fopen(path, "r");
	if (!f && !getenv("SMS_BINDINGS")) {
		path = "../../bindings.txt"; // running from build/<os>-<arch>/
		f    = fopen(path, "r");
	}
	if (f) {
		static char text[16384];
		size_t n = fread(text, 1, sizeof text - 1, f);
		text[n]  = 0;
		fclose(f);
		parse_bindings(text, path);
		port_log("[pad] loaded key bindings from %s\n", path);
	}
	gc_adapter_start();
	if (sms_gx_set_event_callback)
		sms_gx_set_event_callback(on_event);
	else
		port_log("[pad] no GX/SDL event source linked: controller 1 stays idle\n");
}

// --- Test input: SMS_AUTOPRESS=control@field[+hold],... ------------------------
// e.g. SMS_AUTOPRESS=start@600,a@900+20 presses Start at retrace 600 and A at
// 900 (held for 20 retraces; default 8). With the GX layer's SDL window the
// press goes through the real keyboard path: an SDL key event carrying the
// control's first bound key is pushed with SDL_PushEvent. Without SDL the key
// state is set directly.
struct AutoPress {
	int control;
	u32 at, until;
	bool down, done;
};
std::vector<AutoPress> g_auto;
typedef int (*PushEventFn)(void* ev);
PushEventFn g_push;

void autopress_init()
{
	const char* e = getenv("SMS_AUTOPRESS");
	if (!e || !*e)
		return;
	char buf[1024];
	strncpy(buf, e, sizeof buf - 1);
	buf[sizeof buf - 1] = 0;
	for (char* tok = strtok(buf, ","); tok; tok = strtok(NULL, ",")) {
		char* at = strchr(tok, '@');
		if (!at)
			continue;
		*at        = 0;
		u32 hold   = 8;
		char* plus = strchr(at + 1, '+');
		if (plus)
			hold = (u32)atoi(plus + 1);
		int c = -1;
		for (int i = 0; i < C_COUNT; i++)
			if (strcasecmp(kControlNames[i], tok) == 0)
				c = i;
		if (c < 0 || g_nbind[c] == 0) {
			port_log("[pad] SMS_AUTOPRESS: unknown or unbound control '%s'\n", tok);
			continue;
		}
		AutoPress a = { c, (u32)atoi(at + 1), 0, false, false };
		a.until     = a.at + hold;
		g_auto.push_back(a);
	}
	// Headless runs have no SDL event loop: set the key state directly.
	if (!(GXPC_IsHeadless && GXPC_IsHeadless()))
		g_push = (PushEventFn)dlsym(RTLD_DEFAULT, "SDL_PushEvent");
	port_log("[pad] SMS_AUTOPRESS: %u scripted presses via %s\n", (unsigned)g_auto.size(),
	         g_push ? "SDL_PushEvent (keyboard path)" : "direct key state");
}

void send_key(int scancode, bool down)
{
	if (g_push && scancode < kMouseBase) {
		union {
			sdl::KeyboardEvent k;
			u8 raw[56];
		} ev;
		memset(&ev, 0, sizeof ev);
		ev.k.type     = down ? sdl::KEYDOWN : sdl::KEYUP;
		ev.k.state    = down ? 1 : 0;
		ev.k.scancode = scancode;
		if (g_push(&ev) >= 0)
			return;
	}
	g_key[scancode] = down;
}

// Both keys of a two-key binding, the first pressed first.
void send_binding(int bind, bool down)
{
	send_key(combo_first(bind), down);
	if (combo_second(bind) >= 0)
		send_key(combo_second(bind), down);
}

// --- Test input: SMS_AUTOMOUSE=dx:dy[:wheel]@field[+fields],... -------------
// e.g. SMS_AUTOMOUSE=0:-12@900+20,0:0:-3@1200 moves the mouse 12 pixels up a
// field for 20 fields from field 900 (as mouse look would read it, captured or
// not), then scrolls the wheel 3 notches down (out) at 1200.
struct AutoMouse {
	int dx, dy, wheel;
	u32 at, until;
};
std::vector<AutoMouse> g_autoMouse;

void automouse_init()
{
	const char* e = getenv("SMS_AUTOMOUSE");
	if (!e || !*e)
		return;
	char buf[1024];
	strncpy(buf, e, sizeof buf - 1);
	buf[sizeof buf - 1] = 0;
	for (char* tok = strtok(buf, ","); tok; tok = strtok(NULL, ",")) {
		AutoMouse m = {};
		u32 fields  = 1;
		if (sscanf(tok, "%d:%d:%d@%u+%u", &m.dx, &m.dy, &m.wheel, &m.at, &fields) < 4
		    && sscanf(tok, "%d:%d@%u+%u", &m.dx, &m.dy, &m.at, &fields) < 3) {
			port_log("[pad] SMS_AUTOMOUSE: cannot read '%s'\n", tok);
			continue;
		}
		m.until = m.at + (fields ? fields : 1);
		g_autoMouse.push_back(m);
	}
	port_log("[pad] SMS_AUTOMOUSE: %u scripted mouse moves\n", (unsigned)g_autoMouse.size());
}

// --- Test input: SMS_AUTOCONTROLLER=id:button@field[+fields],id:axis=value@field[+fields],...
// e.g. SMS_AUTOCONTROLLER=7:6@4700,7:3@4800 presses Start, then Y, on a pretend
// SDL controller with instance id 7: the events go through on_event as a real
// controller's would (split-screen co-op's second player). Buttons and axes by
// SDL number (A 0, B 1, X 2, Y 3, Start 6; axes 0-5). id:gone@field unplugs it.
struct AutoCtlEvent {
	s32 which;
	int button, axis, value; // button >= 0, else axis and value
	u32 at, until;
	bool down, done;
};
std::vector<AutoCtlEvent> g_autoCtl;

void autocontroller_init()
{
	const char* e = getenv("SMS_AUTOCONTROLLER");
	if (!e || !*e)
		return;
	char buf[1024];
	strncpy(buf, e, sizeof buf - 1);
	buf[sizeof buf - 1] = 0;
	for (char* tok = strtok(buf, ","); tok; tok = strtok(NULL, ",")) {
		AutoCtlEvent a = {};
		u32 hold       = 8;
		int which      = 0;
		if (sscanf(tok, "%d:gone@%u", &which, &a.at) == 2)
			a.button = -2, hold = 1;
		else if (sscanf(tok, "%d:%d=%d@%u+%u", &which, &a.axis, &a.value, &a.at, &hold) >= 4)
			a.button = -1;
		else if (sscanf(tok, "%d:%d@%u+%u", &which, &a.button, &a.at, &hold) < 3) {
			port_log("[pad] SMS_AUTOCONTROLLER: cannot read '%s'\n", tok);
			continue;
		}
		a.which = which;
		a.until = a.at + (hold ? hold : 1);
		g_autoCtl.push_back(a);
	}
	port_log("[pad] SMS_AUTOCONTROLLER: %u scripted controller inputs\n", (unsigned)g_autoCtl.size());
}

void autocontroller_field(u32 field)
{
	for (size_t i = 0; i < g_autoCtl.size(); i++) {
		AutoCtlEvent& a = g_autoCtl[i];
		if (a.done || field < a.at || (a.down && field < a.until))
			continue;
		const bool down = !a.down;
		a.down          = true;
		a.done          = !down;
		if (a.button == -2) { // unplugged
			a.done = true;
			sdl::ControllerDeviceEvent ev = {};
			ev.type  = sdl::CDEVICEREMOVED;
			ev.which = a.which;
			on_event((const union SDL_Event*)&ev);
			port_log("[pad] autocontroller %d unplugged at field %u\n", (int)a.which, field);
			continue;
		}
		if (a.button >= 0) {
			sdl::ControllerButtonEvent ev = {};
			ev.type   = down ? sdl::CBUTTONDOWN : sdl::CBUTTONUP;
			ev.which  = a.which;
			ev.button = (u8)a.button;
			ev.state  = down ? 1 : 0;
			on_event((const union SDL_Event*)&ev);
		} else {
			sdl::ControllerAxisEvent ev = {};
			ev.type  = sdl::CAXIS;
			ev.which = a.which;
			ev.axis  = (u8)a.axis;
			ev.value = (s16)(down ? a.value : 0);
			on_event((const union SDL_Event*)&ev);
		}
		port_log("[pad] autocontroller %d %s %d %s at field %u\n", (int)a.which, a.button >= 0 ? "button" : "axis",
		         a.button >= 0 ? a.button : a.axis, down ? "down" : "up", field);
	}
}

void automouse_field(u32 field)
{
	for (size_t i = 0; i < g_autoMouse.size(); i++) {
		const AutoMouse& m = g_autoMouse[i];
		if (field < m.at || field >= m.until)
			continue;
		g_mouseDX += m.dx;
		g_mouseDY += m.dy;
		if (m.wheel && field == m.at) {
			zoom_notches(m.wheel);
			port_log("[pad] automouse wheel %+d at field %u: zoom %.2f\n", m.wheel, field, g_zoomGoal);
		}
	}
}

} // namespace

extern "C" void port_pad_autopress_field(u32 field)
{
	automouse_field(field);
	autocontroller_field(field);
	for (size_t i = 0; i < g_auto.size(); i++) {
		AutoPress& a = g_auto[i];
		if (a.done)
			continue;
		if (!a.down && field >= a.at) {
			a.down = true;
			port_log("[pad] autopress %s down at field %u\n", kControlNames[a.control], field);
			send_binding(g_bind[a.control][0], true);
		} else if (a.down && field >= a.until) {
			a.done = true;
			send_binding(g_bind[a.control][0], false);
		}
	}
}

// SAVE_STATE's first binding as the pause menu's hint names it
// (port_savestate.h): the keyboard's key names, or a controller's buttons as
// that kind of controller labels them, indexed by SDL button (kPadButtons).
extern "C" int port_pad_savestate_labels(int style, char labels[2][16])
{
	static const char* const kXbox[PAD_SRC_COUNT] = {
		"A", "B", "X", "Y", "View", "Xbox", "Menu", "LS", "RS", "LB", "RB", "Up", "Down", "Left", "Right",
		"Share", "P1", "P2", "P3", "P4", "Touchpad", "LT", "RT",
	};
	static const char* const kPlayStation[PAD_SRC_COUNT] = {
		"Cross", "Circle", "Square", "Triangle", "Create", "PS", "Options", "L3", "R3", "L1", "R1", "Up", "Down",
		"Left", "Right", "Mic", "P1", "P2", "P3", "P4", "Touchpad", "L2", "R2",
	};
	static const char* const kSteamDeck[PAD_SRC_COUNT] = {
		"A", "B", "X", "Y", "View", "Steam", "Menu", "L3", "R3", "L1", "R1", "Up", "Down", "Left", "Right",
		"...", "L4", "R4", "L5", "R5", "Touchpad", "L2", "R2",
	};
	// by their letters, as SDL reads Switch controllers (and others with SMS_NINTENDO_LAYOUT)
	static const char* const kNintendo[PAD_SRC_COUNT] = {
		"A", "B", "X", "Y", "-", "Home", "+", "LS", "RS", "L", "R", "Up", "Down", "Left", "Right",
		"Capture", "P1", "P2", "P3", "P4", "Touchpad", "ZL", "ZR",
	};
	init();
	labels[0][0] = labels[1][0] = 0;
	const bool keyboard = style == 0;
	if (keyboard ? !g_nbind[C_SAVESTATE] : !g_npbind[C_SAVESTATE])
		return 0;
	const int bind = keyboard ? g_bind[C_SAVESTATE][0] : g_pbind[C_SAVESTATE][0];
	const int parts[2] = { combo_first(bind), combo_second(bind) };
	int n = 0;
	for (int i = 0; i < 2 && parts[i] >= 0; i++, n++) {
		const char* name = nullptr;
		if (keyboard) {
			for (size_t k = 0; k < sizeof kKeys / sizeof kKeys[0] && !name; k++)
				if (kKeys[k].code == parts[i])
					name = kKeys[k].name;
		} else if (parts[i] < PAD_SRC_COUNT) {
			name = (style == 2 ? kPlayStation : style == 3 ? kSteamDeck : style == 4 ? kNintendo : kXbox)[parts[i]];
		}
		if (name)
			snprintf(labels[i], 16, "%s", name);
		else
			snprintf(labels[i], 16, "#%d", parts[i]);
	}
	return n;
}

// The control bindings.txt binds a key (an SDL scancode) to, alone or as
// part of a pair, or null: native mods are warned of keys the controls use
// (ext/modapi).
extern "C" const char* port_pad_key_control(int scancode)
{
	for (int c = 0; c < C_COUNT; c++)
		for (int i = 0; i < g_nbind[c]; i++)
			if (combo_first(g_bind[c][i]) == scancode || combo_second(g_bind[c][i]) == scancode)
				return kControlNames[c];
	return nullptr;
}

extern "C" BOOL PADInit()
{
	init();
	return TRUE;
}
extern "C" int PADReset(unsigned long) { return TRUE; }
extern "C" BOOL PADRecalibrate(u32) { return TRUE; }
extern "C" BOOL PADSync(void) { return TRUE; }
extern "C" void PADSetSpec(u32) {}
extern "C" void PADSetAnalogMode(u32) {}
extern "C" void PADSetSamplingRate(unsigned long) {}
extern "C" void PADControlMotor(s32 chan, u32 command)
{
	if (chan != 0)
		return;
	init();
	g_motor = command == PAD_MOTOR_RUMBLE;
	update_rumble();
}
extern "C" void PADControlAllMotors(const u32* commands) { PADControlMotor(0, commands[0]); }

extern "C" __attribute__((weak)) int port_trace_pad_read(struct PADStatus* status);
// Extensions (ext/, src/port_include/port_ext.h) may change what was read.
extern "C" __attribute__((weak)) void port_ext_pad_read(void* status);

namespace {

// Controller 1's or 2's status from the input state above: the keys and
// controller buttons as bound, and a GameCube adapter port's report.
void fill_status(PADStatus& s, bool haveGc, const GcAdapterInput& gc)
{
	u16 b        = 0;
	static const struct {
		int control;
		u16 bit;
	} map[] = {
		{ C_A, PAD_BUTTON_A },          { C_B, PAD_BUTTON_B },          { C_X, PAD_BUTTON_X },
		{ C_Y, PAD_BUTTON_Y },          { C_Z, PAD_TRIGGER_Z },         { C_START, PAD_BUTTON_START },
		{ C_DUP, PAD_BUTTON_UP },       { C_DDOWN, PAD_BUTTON_DOWN },   { C_DLEFT, PAD_BUTTON_LEFT },
		{ C_DRIGHT, PAD_BUTTON_RIGHT },
	};
	for (size_t i = 0; i < sizeof map / sizeof map[0]; i++)
		if (held(map[i].control))
			b |= map[i].bit;
	// Triggers: analog from the bound triggers; a key or button is a full press
	// (analog 255 plus the digital click).
	int tl = analog_trigger(C_L);
	int tr = analog_trigger(C_R);
	if (held(C_LSOFT))
		tl = std::max(tl, g_softTrigger);
	if (held(C_RSOFT))
		tr = std::max(tr, g_softTrigger);
	if (tl >= 250)
		b |= PAD_TRIGGER_L;
	if (tr >= 250)
		b |= PAD_TRIGGER_R;
	// GameCube adapter (gc_adapter.cpp): buttons, sticks, triggers.
	if (haveGc) {
		if (gc.b1 & 0x01) b |= PAD_BUTTON_A;
		if (gc.b1 & 0x02) b |= PAD_BUTTON_B;
		if (gc.b1 & 0x04) b |= PAD_BUTTON_X;
		if (gc.b1 & 0x08) b |= PAD_BUTTON_Y;
		if (gc.b1 & 0x10) b |= PAD_BUTTON_LEFT;
		if (gc.b1 & 0x20) b |= PAD_BUTTON_RIGHT;
		if (gc.b1 & 0x40) b |= PAD_BUTTON_DOWN;
		if (gc.b1 & 0x80) b |= PAD_BUTTON_UP;
		if (gc.b2 & 0x01) b |= PAD_BUTTON_START;
		if (gc.b2 & 0x02) b |= PAD_TRIGGER_Z;
		if (gc.b2 & 0x04) b |= PAD_TRIGGER_R;
		if (gc.b2 & 0x08) b |= PAD_TRIGGER_L;
		int al = gc.lt, ar = gc.rt; // less a fixed rest margin
		al = al > 30 ? (al - 30) * 255 / 225 : 0;
		ar = ar > 30 ? (ar - 30) * 255 / 225 : 0;
		if (al > tl) tl = al;
		if (ar > tr) tr = ar;
		if (gc.b2 & 0x08) tl = 255;
		if (gc.b2 & 0x04) tr = 255;
	}
	s.triggerLeft  = (u8)tl;
	s.triggerRight = (u8)tr;
	s.analogA      = (b & PAD_BUTTON_A) ? 255 : 0;
	s.analogB      = (b & PAD_BUTTON_B) ? 255 : 0;
	s.button       = b;
	// Sticks are reported raw (a real stick reads about +-100 at the rim);
	// the decomp's PADClamp (libs/dolphin/src/pad/Padclamp.c) then applies the dead
	// zone and the octagon exactly as on hardware. A controller's sticks get the
	// player's dead zone first (dead_zone), which PADClamp's then leaves alone.
	// Keys give full deflection (half with HALF_TILT).
	int full = held(C_HALF) ? 50 : 100;
	int x = held(C_RIGHT) * full - held(C_LEFT) * full;
	int y = held(C_UP) * full - held(C_DOWN) * full;
	if (x && y) {
		x = x * 7 / 10;
		y = y * 7 / 10;
	}
	int sx = dead_zone(axis100(g_axis[0])), sy = dead_zone(axis100(-g_axis[1]));
	int cx = held(C_CRIGHT) * 100 - held(C_CLEFT) * 100;
	int cy = held(C_CUP) * 100 - held(C_CDOWN) * 100;
	int pcx = dead_zone(axis100(g_axis[2])), pcy = dead_zone(axis100(-g_axis[3]));
	// An adapter's stick wins once it is past the dead zone, so one that drifts does not hide the other controller's.
	const int gx = dead_zone(gc.lx), gy = dead_zone(gc.ly), gcx = dead_zone(gc.cx), gcy = dead_zone(gc.cy);
	if (haveGc && (gx || gy)) { sx = gx; sy = gy; }
	if (haveGc && (gcx || gcy)) { pcx = gcx; pcy = gcy; }
	s.stickX    = (s8)(x ? x : sx);
	s.stickY    = (s8)(y ? y : sy);
	cx          = cx ? cx : pcx;
	cy          = cy ? cy : pcy;
	s.substickX = (s8)(g_invert_cx ? -cx : cx);
	s.substickY = (s8)(g_invert_cy ? -cy : cy);
}

// --- Split-screen co-op (ext/coop) ------------------------------------------
// On in every game; SMS_COOP=0 turns it off, and an online game
// (SMS_MULTIPLAYER) never has it. The second player's controller feeds
// controller 2 (channel 1).
//
// Whose controller is whose. The first player has the keyboard and mouse and
// at most one controller, theirs (g_owner): the first one used, in the menus
// (the title, the file select) or a stage, while the keyboard has not been
// used yet. Once the keyboard has, it is the first player's device and
// controllers are guests, so one player on the keyboard and mouse and one on
// a controller works whoever touched what first. Every other controller is a
// guest. In the menus a guest plays as
// controller 1 too, so anyone can pick a file; in a stage it moves no one
// until it joins, so a second player picking one up never moves Mario, and
// anything they press shows how to join (port_coop_status, ext/coop's card):
// - a guest's Start, pressed and let go, joins as the second player: at once
//   while the stage is played, else as soon as it is (a load, a cutscene, the
//   pause menu: g_queued), or as the next area starts when this one has no
//   second player made (ext/coop makes one as a stage loads when a controller
//   other than the first player's is there: port_coop_armed);
// - a guest's Start held for kHold makes it the first player's controller
//   (they moved to it), and the one they had becomes a guest; a queued
//   controller's held Start takes its join back;
// - the second player's Start held for kHold leaves; pressed briefly, it is
//   the pause menu (controller 1's Start);
// - the first player's controller's Start held for kHold in a stage played,
//   once the keyboard has been used and no one else is in, gives the first
//   player to the keyboard and joins as the second (a controller that took
//   the first player before the keyboard was used). Pressed briefly it is the
//   pause menu, on its release. Both played with at once shows how (ownerHint).
// Unplugging the second player's controller keeps their place for kP2Grace:
// a guest used meanwhile takes it (the same controller plugged in again, or
// another), else they leave. Unplugging the first player's makes the next
// controller used theirs.
// One controller seen as two (DS4Windows, BetterJoy, Steam Input beside the
// controller itself) presses the same buttons on both at once: the second is
// the first's twin, plays as it does and never joins.
// The GameCube adapter's ports are controllers of their own, the same way
// (twins aside).
const s32 kNoCtl = -1000, kGcFirst = -3, kGcSecond = -2, kVirtual = -4; // SDL instance ids are >= 0
const double kHold      = 1.5;  // seconds a Start is held to leave, or to take over
const double kHoldShown = 0.25; // seconds held before the card shows it
const double kP2Grace   = 10.0; // seconds the second player's place waits for a controller
const double kGuestShown = 4.0; // seconds the join card stays after a guest was last touched
const double kTwinWindow = 0.15; // seconds apart two controllers' presses are one press
const double kBothInUse = 5.0;   // seconds apart the keyboard and a controller look like two players
const double kHintShown = 6.0;   // seconds that says so on the card
const double kHintAgain = 60.0;  // seconds before it says so again
s32 g_p2 = kNoCtl;
double g_p2StartAt;   // when its Start went down (0: up, or the press that joined)
bool g_p2StartWas;
double g_p2GoneAt;    // when their controller went (0: it is there)
int g_injectStart;     // PADReads left in which controller 1 has Start held for the second player
unsigned g_coopEvents; // PORT_COOP_EVENT_* since port_coop_take_events
int g_mode;            // port_coop_set_mode: 0 the menus, 1 a stage not taking players now, 2 one played
int g_built;           // ...and whether this stage has a second player made
bool g_keyUsed;        // the keyboard has been used (a game control's key, in the menus or a stage)
double g_ownerPlayedAt; // when the first player's controller was last played with
double g_ownerHintAt;   // when the keyboard and that controller were last seen in use together
s32 g_owner = kNoCtl;  // the first player's controller (kNoCtl: the keyboard and mouse alone)
bool g_ownerLost;      // theirs was unplugged: the next controller used is theirs
s32 g_queued = kNoCtl; // a guest whose Start asked to join while the stage could not take them
s32 g_guest = kNoCtl;  // the guest last touched (the join card's)
double g_guestAt;
// the GameCube adapter's ports as controllers: last use, Start at the last read
u32 g_gcSeen[2];
bool g_gcStartWas[2];
GcAdapterInput g_gcLast[2];

// What co-op keeps of each controller (SDL's by instance id, the adapter's ports).
struct Seat {
	bool used;
	s32 id;
	bool startWas;
	double startAt;   // when its Start went down (0: up, or not to count)
	bool waitRelease; // its Start did something already: nothing more until let go
	bool holdBack;    // the first player's Start, kept from controller 1 until it is a press or a hold
	u32 btnWas;       // its buttons at the last read
	double edgeAt;    // when a button last went down
	u32 edgeMask;     // its buttons then
	s32 twinOf;       // the controller it is a second sight of (kNoCtl: none)
};
const int kMaxSeats = kMaxCtl + 2;
Seat g_seats[kMaxSeats];

double now_seconds()
{
	return std::chrono::duration<double>(std::chrono::steady_clock::now().time_since_epoch()).count();
}

Seat* seat_of(s32 id, bool make)
{
	for (int i = 0; i < kMaxSeats; i++)
		if (g_seats[i].used && g_seats[i].id == id)
			return &g_seats[i];
	if (!make)
		return nullptr;
	for (int i = 0; i < kMaxSeats; i++)
		if (!g_seats[i].used) {
			memset(&g_seats[i], 0, sizeof g_seats[i]);
			g_seats[i].used   = true;
			g_seats[i].id     = id;
			g_seats[i].twinOf = kNoCtl;
			return &g_seats[i];
		}
	return nullptr;
}

// Whose the GameCube adapter's port is: its first connected port, its second.
bool gc_used_since(const GcAdapterInput& a, const GcAdapterInput& b)
{
	const int moved = abs(a.lx - b.lx) + abs(a.ly - b.ly) + abs(a.cx - b.cx) + abs(a.cy - b.cy);
	return ((a.b1 & ~b.b1) & 0xFF) || ((a.b2 & ~b.b2) & 0x0E) || (moved > 40 && (abs(a.lx) > 50 || abs(a.ly) > 50 || abs(a.cx) > 50 || abs(a.cy) > 50));
}

// Whether a controller is played with now: a button but Start, a stick pushed, a trigger.
bool ctl_held(const Ctl& c)
{
	for (int k = 0; k < 21; k++)
		if (c.btn[k] && k != kPadStart)
			return true;
	for (int k = 0; k < 4; k++)
		if (abs(c.axis[k]) > 12000)
			return true;
	return c.axis[4] > 8000 || c.axis[5] > 8000;
}

bool gc_held(const GcAdapterInput& a)
{
	return (a.b1 & 0xFF) || (a.b2 & 0x0E) || abs(a.lx) > 50 || abs(a.ly) > 50 || abs(a.cx) > 50 || abs(a.cy) > 50;
}

// The keyboard plays: a key of one of the game's controls (not the port's actions) is down.
bool keys_play()
{
	for (int c = C_A; c <= C_CRIGHT; c++)
		for (int i = 0; i < g_nbind[c]; i++) {
			const int k = combo_first(g_bind[c][i]);
			if (k >= 0 && k < kKeyCodes && g_key[k])
				return true;
		}
	return false;
}

// One controller as co-op reads it this time.
struct Dev {
	s32 id;
	bool start;  // its Start is down
	bool held;   // played with: a button but Start, a stick, a trigger
	u32 buttons; // its buttons (Start included), for twins
	Seat* seat;
};

// The first player's controller: theirs from now on.
void claim(s32 id, const char* why)
{
	if (g_owner == id)
		return;
	port_log("[pad] co-op: player 1 has controller %d now (%s)\n", (int)id, why);
	g_owner     = id;
	g_ownerLost = false;
}

void coop_join(s32 which)
{
	g_p2          = which;
	g_p2StartAt   = 0; // the press that joined is not a pause
	g_p2StartWas  = true;
	g_p2GoneAt    = 0;
	g_coopEvents |= PORT_COOP_EVENT_JOINED;
	if (g_queued == which)
		g_queued = kNoCtl;
	port_log("[pad] co-op: controller %d joined as player 2 (player 1 has %s)\n", (int)which,
	         g_owner == kNoCtl ? "the keyboard" : "another controller");
}

void coop_leave(const char* why, unsigned event)
{
	if (g_p2 == kNoCtl)
		return;
	port_log("[pad] co-op: player 2 left (%s)\n", why);
	if (Seat* s = seat_of(g_p2, false))
		s->waitRelease = true; // their Start that left is no join
	g_p2       = kNoCtl;
	g_p2GoneAt = 0;
	g_coopEvents |= PORT_COOP_EVENT_LEFT | event;
}

// A guest's Start, pressed and let go: in now, or as soon as the stage takes them.
void ask_to_join(s32 id)
{
	if (g_p2 != kNoCtl)
		return;
	if (g_mode == 2 && g_built) {
		coop_join(id);
		return;
	}
	if (g_queued != id) {
		g_queued = id;
		g_coopEvents |= PORT_COOP_EVENT_QUEUED;
		port_log("[pad] co-op: controller %d joins as player 2 once the stage %s\n", (int)id,
		         g_built ? "plays" : "has room (the next area)");
	}
}

// Once a PADRead: who has which controller, joins, leaves, the second
// player's Start. `gc` the adapter's two ports as read this time (have[]
// false when not there).
void coop_update(const bool gcHave[2], const GcAdapterInput gc[2])
{
	bool start[2]  = { gcHave[0] && (gc[0].b2 & 1), gcHave[1] && (gc[1].b2 & 1) };
	bool gcUsed[2] = { false, false };
	for (int p = 0; p < 2; p++) {
		if (gcHave[p] && gc_used_since(gc[p], g_gcLast[p]))
			g_gcSeen[p] = g_reads, gcUsed[p] = true;
		if (gcHave[p])
			g_gcLast[p] = gc[p];
	}
	if (!g_coop)
		return;
	const double t = now_seconds();
	const bool keysPlay = keys_play();
	if (!g_keyUsed && keysPlay) {
		g_keyUsed = true;
		port_log("[pad] co-op: the keyboard is in use: it is player 1's, and other controllers join\n");
	}

	// the controllers there now
	Dev devs[kMaxSeats];
	int n = 0;
	for (int i = 0; i < kMaxCtl; i++) {
		const Ctl& c = g_ctl[i];
		if (!c.used)
			continue;
		u32 mask = 0;
		for (int k = 0; k < 21; k++)
			mask |= c.btn[k] ? 1u << k : 0u;
		devs[n++] = { c.which, c.btn[kPadStart], ctl_held(c), mask, seat_of(c.which, true) };
	}
	for (int p = 0; p < 2; p++)
		if (gcHave[p])
			devs[n++] = { p ? kGcSecond : kGcFirst, start[p], gc_held(gc[p]) && gcUsed[p],
			              (u32)gc[p].b1 | (u32)gc[p].b2 << 8, seat_of(p ? kGcSecond : kGcFirst, true) };
	auto here = [&](s32 id) {
		for (int i = 0; i < n; i++)
			if (devs[i].id == id)
				return true;
		return id == kVirtual;
	};
	for (int i = 0; i < kMaxSeats; i++) // seats of controllers gone
		if (g_seats[i].used && !here(g_seats[i].id))
			g_seats[i].used = false;

	// twins: the same buttons going down on two controllers at once
	for (int i = 0; i < n; i++) {
		Seat* s       = devs[i].seat;
		const u32 now = devs[i].buttons & ~s->btnWas;
		if (!now)
			continue;
		s->edgeAt   = t;
		s->edgeMask = devs[i].buttons;
		for (int j = 0; j < n && devs[i].id >= 0; j++) {
			Seat* o = devs[j].seat;
			if (j == i || devs[j].id < 0 || o->twinOf != kNoCtl || s->twinOf != kNoCtl)
				continue;
			if (o->edgeMask == devs[i].buttons && t - o->edgeAt < kTwinWindow && o->edgeAt > 0) {
				// the second sight is whichever is not the first player's (else the later)
				Seat* twin = devs[j].id == g_owner || devs[j].id == g_p2 ? s : o;
				twin->twinOf = twin == s ? devs[j].id : devs[i].id;
				port_log("[pad] co-op: controller %d presses as controller %d does: one controller seen twice "
				         "(DS4Windows, BetterJoy, Steam Input)? It plays as that one and never joins\n",
				         (int)twin->id, (int)twin->twinOf);
				if (g_queued == twin->id)
					g_queued = kNoCtl;
			}
		}
	}

	// the first player's controller and the second player's gone?
	if (g_owner != kNoCtl && !here(g_owner)) {
		port_log("[pad] co-op: player 1's controller %d is gone; the next controller used is theirs\n", (int)g_owner);
		g_owner     = kNoCtl;
		g_ownerLost = true;
		g_coopEvents |= PORT_COOP_EVENT_OWNER_LOST;
	}
	if (g_p2 != kNoCtl && !here(g_p2) && g_p2GoneAt == 0) {
		port_log("[pad] co-op: player 2's controller is gone; their place waits %.0f seconds\n", kP2Grace);
		g_p2GoneAt = t;
		g_coopEvents |= PORT_COOP_EVENT_P2_GONE;
	}
	if (g_p2GoneAt > 0 && t - g_p2GoneAt >= kP2Grace)
		coop_leave("its controller is gone", PORT_COOP_EVENT_LEFT_GONE);
	if (g_queued != kNoCtl && !here(g_queued))
		g_queued = kNoCtl;
	if (g_queued != kNoCtl && g_p2 != kNoCtl)
		g_queued = kNoCtl;

	// each guest: claimed, a join, a take-over, the card
	for (int i = 0; i < n; i++) {
		Dev& d  = devs[i];
		Seat* s = d.seat;
		const bool startDown = d.start && !s->startWas;
		// a button but Start going down (a GameCube port: used since the last read)
		const bool pressed   = d.id >= 0 ? (d.buttons & ~s->btnWas & ~(1u << kPadStart)) != 0 : d.held;
		if (!d.start)
			s->waitRelease = false;
		if (d.id == g_owner && g_focused) { // their Start, held, gives the keyboard the first player
			if (d.held)
				g_ownerPlayedAt = t;
			if (startDown && g_keyUsed && g_p2 == kNoCtl && g_mode == 2) {
				s->holdBack = true;
				s->startAt  = t;
			}
			if (s->holdBack && !d.start) { // a press: the pause menu
				s->holdBack = false;
				s->startAt  = 0;
				g_injectStart = 4;
			} else if (s->holdBack && t - s->startAt >= kHold) {
				s->holdBack    = false;
				s->startAt     = 0;
				s->waitRelease = true;
				port_log("[pad] co-op: controller %d leaves player 1 to the keyboard (held Start)\n", (int)d.id);
				g_owner = kNoCtl;
				ask_to_join(d.id);
			}
			continue;
		}
		if (d.id == g_owner || d.id == g_p2 || s->twinOf != kNoCtl || !g_focused)
			continue;
		if (g_mode == 0) { // the menus: the first player's, if they have none and the keyboard isn't it
			if (g_owner == kNoCtl && (g_ownerLost || !g_keyUsed) && (pressed || startDown))
				claim(d.id, g_ownerLost ? "theirs was unplugged" : "used in the menus");
			continue;
		}
		if (g_owner == kNoCtl && (g_ownerLost || !g_keyUsed) && (pressed || startDown) && g_p2GoneAt == 0
		    && d.id != g_queued) {
			if (g_ownerLost)
				g_coopEvents |= PORT_COOP_EVENT_OWNER_BACK;
			claim(d.id, g_ownerLost ? "theirs was unplugged" : "the first used in a stage");
			continue;
		}
		if (g_p2GoneAt > 0 && (pressed || startDown)) { // the second player back, on this one
			port_log("[pad] co-op: controller %d takes player 2's place\n", (int)d.id);
			g_p2       = d.id;
			g_p2GoneAt = 0;
			g_p2StartAt = 0;
			g_p2StartWas = d.start;
			g_coopEvents |= PORT_COOP_EVENT_P2_BACK;
			continue;
		}
		if (s->waitRelease)
			continue;
		if (startDown)
			s->startAt = t;
		if (d.start && s->startAt > 0 && t - s->startAt >= kHold) {
			s->startAt     = 0;
			s->waitRelease = true;
			if (d.id == g_queued) {
				g_queued = kNoCtl;
				g_coopEvents |= PORT_COOP_EVENT_CANCELLED;
				port_log("[pad] co-op: controller %d won't join after all (held Start)\n", (int)d.id);
			} else {
				claim(d.id, "held Start");
				g_coopEvents |= PORT_COOP_EVENT_TAKEOVER;
			}
			continue;
		}
		if (!d.start && s->startWas && s->startAt > 0) { // a press let go: a join
			s->startAt = 0;
			ask_to_join(d.id);
		}
		if ((d.held || d.start) && d.id != g_queued) {
			g_guest   = d.id;
			g_guestAt = t;
		}
	}
	if (g_queued != kNoCtl && g_p2 == kNoCtl && g_mode == 2 && g_built)
		coop_join(g_queued);
	// two players on the keyboard and the first player's controller, it looks like
	if (keysPlay && g_owner != kNoCtl && g_p2 == kNoCtl && g_mode == 2 && g_ownerPlayedAt > 0
	    && t - g_ownerPlayedAt < kBothInUse && (g_ownerHintAt == 0 || t - g_ownerHintAt >= kHintAgain))
		g_ownerHintAt = t;
	for (int i = 0; i < n; i++) {
		devs[i].seat->startWas = devs[i].start;
		devs[i].seat->btnWas   = devs[i].buttons;
	}
	for (int p = 0; p < 2; p++)
		g_gcStartWas[p] = start[p];

	// the second player's Start: held, they leave; pressed briefly, the pause menu
	if (g_p2 == kNoCtl || g_p2GoneAt > 0)
		return;
	const Ctl* c    = g_p2 >= 0 ? ctl_of(g_p2, false) : nullptr;
	const bool down = c ? c->btn[kPadStart] : g_p2 == kGcFirst ? start[0] : g_p2 == kGcSecond ? start[1] : false;
	if (down && !g_p2StartWas)
		g_p2StartAt = t;
	if (down && g_p2StartAt > 0 && t - g_p2StartAt >= kHold) {
		coop_leave("held Start", PORT_COOP_EVENT_LEFT_HELD);
		g_p2StartWas = false;
		return;
	}
	if (!down && g_p2StartWas && g_p2StartAt > 0)
		g_injectStart = 4; // a short press: the pause menu
	if (!down)
		g_p2StartAt = 0;
	g_p2StartWas = down;
}

// Whether controller `which` plays as controller 1 now: the first player's
// (and its twin); in the menus every controller but the second player's.
bool feeds_p1(s32 which)
{
	if (which == g_p2)
		return false;
	if (!g_coop || g_mode == 0 || which == g_owner)
		return true;
	const Seat* s = seat_of(which, false);
	return s && s->twinOf != kNoCtl && s->twinOf == g_owner;
}

// Whether a controller's Start, still held, did something of co-op's already
// (took over, left), or may yet (the first player's, held back): no pause now.
bool start_spent(s32 which)
{
	const Seat* s = g_coop ? seat_of(which, false) : nullptr;
	if (s && s->twinOf != kNoCtl) // a second sight of a controller presses as it does
		s = seat_of(s->twinOf, false);
	return s && (s->waitRelease || s->holdBack);
}

// The label on a controller's Start, for the card.
const char* start_label(s32 id)
{
	if (id < 0)
		return "START";
	const int type = GXPC_ControllerType ? GXPC_ControllerType(id) : 0;
	switch (type) {
	case 4: // SDL_CONTROLLER_TYPE_PS4
	case 7: // PS5
		return "OPTIONS";
	case 5:  // SWITCH_PRO
	case 11: // JOYCON_LEFT
	case 12: // JOYCON_RIGHT
	case 13: // JOYCON_PAIR
		return "+";
	case 1: // XBOX360
		return "START";
	case 2: // XBOXONE
		return "MENU";
	default:
		return "START";
	}
}

double hold_of(s32 id, double t)
{
	const Seat* s = seat_of(id, false);
	if (!s || !s->startWas || s->startAt <= 0 || t - s->startAt < kHoldShown)
		return 0;
	return std::min(1.0, (t - s->startAt) / kHold);
}

} // namespace

// What ext/coop asks of the controllers (port_coop.h).
extern "C" int port_coop_enabled(void) { return g_coop; }
extern "C" int port_coop_player2(void) { return g_p2 != kNoCtl; }
extern "C" void port_coop_set_mode(int mode, int built)
{
	if (g_coop && (mode != g_mode || built != g_built))
		port_log("[pad] co-op: %s%s\n", mode == 0 ? "menus" : mode == 1 ? "a stage, not taking players now" : "a stage being played",
		         mode && built ? " (player 2 made)" : mode ? " (no player 2 made)" : "");
	g_mode  = mode;
	g_built = built;
}
extern "C" void port_coop_leave(void) { coop_leave("the game let them go", 0); }
extern "C" unsigned port_coop_take_events(void)
{
	const unsigned e = g_coopEvents;
	g_coopEvents     = 0;
	return e;
}
extern "C" void port_coop_status(PortCoopStatus* out)
{
	memset(out, 0, sizeof *out);
	out->p2Gone = -1;
	if (!g_coop)
		return;
	const double t = now_seconds();
	const Seat* guest = seat_of(g_guest, false);
	if (guest && g_guest != g_owner && g_guest != g_p2 && g_guest != g_queued && guest->twinOf == kNoCtl
	    && t - g_guestAt < kGuestShown) {
		out->guest     = 1;
		out->guestHold = (float)hold_of(g_guest, t);
		out->guestOwnerless = g_owner == kNoCtl;
		snprintf(out->guestStart, sizeof out->guestStart, "%s", start_label(g_guest));
	}
	if (g_queued != kNoCtl) {
		out->queued     = 1;
		out->queuedHold = (float)hold_of(g_queued, t);
		snprintf(out->guestStart, sizeof out->guestStart, "%s", start_label(g_queued));
	}
	if (g_p2 != kNoCtl) {
		snprintf(out->p2Start, sizeof out->p2Start, "%s", start_label(g_p2));
		if (g_p2GoneAt > 0)
			out->p2Gone = (float)std::max(0.0, kP2Grace - (t - g_p2GoneAt));
		else if (g_p2StartWas && g_p2StartAt > 0 && t - g_p2StartAt >= kHoldShown)
			out->p2Hold = (float)std::min(1.0, (t - g_p2StartAt) / kHold);
	}
	out->ownerLost = g_ownerLost;
	if (g_owner != kNoCtl) {
		const Seat* owner = seat_of(g_owner, false);
		snprintf(out->ownerStart, sizeof out->ownerStart, "%s", start_label(g_owner));
		out->ownerHold = owner && owner->holdBack ? (float)hold_of(g_owner, t) : 0;
		out->ownerHint = g_p2 == kNoCtl && g_ownerHintAt > 0 && t - g_ownerHintAt < kHintShown;
	}
}
// Whether a controller other than the first player's is there, so a stage
// loading now makes a second player (ext/coop): a solo player's stages stay
// as they were.
extern "C" int port_coop_armed(void)
{
	if (!g_coop)
		return 0;
	if (g_p2 != kNoCtl || g_queued != kNoCtl)
		return 1;
	// connected (pressed yet or not), or known here by their input (a test's pretend ones too)
	int controllers = GXPC_ControllerCount ? GXPC_ControllerCount() : 0, known = 0;
	for (int i = 0; i < kMaxCtl; i++)
		known += g_ctl[i].used ? 1 : 0;
	controllers = std::max(controllers, known);
	for (int i = 0; i < kMaxSeats; i++) // twins are one controller
		if (g_seats[i].used && g_seats[i].id >= 0 && g_seats[i].twinOf != kNoCtl)
			controllers--;
	// the keyboard in use is a seat too: one player on it, one on the only controller
	if (controllers > (g_owner >= 0 && !g_keyUsed ? 1 : 0))
		return 1;
	GcAdapterInput gc;
	return (gc_adapter_read(&gc) && (g_keyUsed || g_owner != kGcFirst))
	       || (gc_adapter_read_second(&gc) && (g_keyUsed || g_owner != kGcSecond));
}
// A test's second player (SMS_COOP_TEST_JOIN): joined without a controller,
// its input given by the padRead hook.
extern "C" void port_coop_join_virtual(void)
{
	if (g_coop && g_p2 == kNoCtl)
		coop_join(kVirtual);
}

extern "C" u32 PADRead(PADStatus* status)
{
	// A .dtm movie (platform/trace, SMS_MOVIE) replaces live input, and is
	// played as recorded: the game code's own inversion is off too.
	if (port_trace_pad_read && port_trace_pad_read(status)) {
		port_fludd_aim_invert_y  = 0;
		port_close_camera_cstick = 0;
		port_close_camera_mouse  = 0;
		port_cstick_orbit        = 0;
		return PAD_CHAN0_BIT;
	}
	init();
	port_fludd_aim_invert_y  = g_invertFluddY;
	port_close_camera_cstick = g_closeCameraCStick;
	port_close_camera_mouse  = g_closeCameraMouse;
	static bool autoInited;
	if (!autoInited) {
		autoInited = true;
		autopress_init();
		automouse_init();
		autocontroller_init();
	}
	g_reads++;
	if (g_reads - g_mouseTaken > kMouseKeepReads)
		g_mouseDX = g_mouseDY = 0;
	if (g_reads - g_lookTaken > kMouseKeepReads)
		g_lookDX = g_lookDY = 0;
	if (sms_gx_pump_events)
		sms_gx_pump_events();
	// GameCube adapter (gc_adapter.cpp): its first and second ports with a controller
	bool gcHave[2];
	GcAdapterInput gc[2];
	gcHave[0] = g_focused && gc_adapter_read(&gc[0]);
	gcHave[1] = g_focused && gc_adapter_read_second(&gc[1]);
	coop_update(gcHave, gc);
	// controller 1's controller state: every controller's but the second player's
	memset(g_axis, 0, sizeof g_axis);
	memset(g_cbtn, 0, sizeof g_cbtn);
	for (int i = 0; i < kMaxCtl; i++) {
		const Ctl& c = g_ctl[i];
		if (!c.used || !feeds_p1(c.which))
			continue;
		for (int k = 0; k < 6; k++)
			if (abs(c.axis[k]) > abs(g_axis[k]))
				g_axis[k] = c.axis[k];
		for (int k = 0; k < 21; k++) // a Start that took Mario over (held) is no pause
			g_cbtn[k] = g_cbtn[k] || (c.btn[k] && !(k == kPadStart && start_spent(c.which)));
	}
	for (int i = 0; i < 4; i++) {
		memset(&status[i], 0, sizeof status[i]);
		status[i].err = i == 0 ? PAD_ERR_NONE : PAD_ERR_NO_CONTROLLER;
	}
	combo_masks();
	port_cstick_orbit = g_cstickOrbit && !held(C_CZOOM);
	if (port_camera_mouse_busy > 0)
		port_camera_mouse_busy--;
	const bool blocked = GXPC_GameInputBlocked && GXPC_GameInputBlocked();
	// Port actions on their press, not while a menu has the input (the game's settings menu
	// included: it reads the pad, so it is not `blocked`, but a save state under it would
	// open the save state menu behind it, or load one with the settings menu's state).
	static bool wasSave, wasLoad;
	const bool save = held(C_SAVESTATE), load = held(C_LOADSTATE);
	const bool hotkeysBlocked = blocked || (GXPC_SettingsMenuIsOpen && GXPC_SettingsMenuIsOpen());
	if (save && !wasSave && !hotkeysBlocked)
		port_savestate_hotkey(PORT_SAVESTATE_HOTKEY_SAVE);
	if (load && !wasLoad && !hotkeysBlocked)
		port_savestate_hotkey(PORT_SAVESTATE_HOTKEY_LOAD_NEWEST);
	wasSave = save;
	wasLoad = load;
	static bool wasMap;
	const bool mapKey = held(C_MAP);
	if (mapKey && !wasMap && !blocked)
		port_radar_map_presses++;
	wasMap = mapKey;
	static bool wasHud;
	const bool hudKey = held(C_HUD);
	if (hudKey && !wasHud && !hotkeysBlocked)
		port_hud_settings_toggle();
	wasHud = hudKey;
	static bool wasCharacter;
	const bool characterKey = held(C_CHARACTER);
	if (characterKey && !wasCharacter && !hotkeysBlocked) {
		// one player alone only (port_character_switching)
		static bool told;
		if (port_character_switching())
			port_character_presses++;
		else if (!told) {
			told = true;
			port_log("[character] CHARACTER_NEXT switches characters in single player only\n");
		}
	}
	wasCharacter = characterKey;
	update_fludd_trigger(blocked);
	if (blocked)
		return PAD_CHAN0_BIT;
	// controller 1: the keyboard and every controller but the second player's,
	// with the GameCube adapter's first port (its second, when the first is
	// the second player's)
	const bool p2On  = g_p2 != kNoCtl;
	const int p1Port = feeds_p1(kGcFirst) ? 0 : feeds_p1(kGcSecond) ? 1 : -1;
	fill_status(status[0], p1Port >= 0 && gcHave[p1Port], gc[p1Port >= 0 ? p1Port : 0]);
	if (p1Port >= 0 && start_spent(p1Port ? kGcSecond : kGcFirst))
		status[0].button &= ~PAD_BUTTON_START;
	if (g_injectStart > 0) {
		g_injectStart--;
		status[0].button |= PAD_BUTTON_START;
	}
	// controller 2: the second player's controller alone
	if (p2On) { // (nothing from it while their controller is gone: their place waits)
		static bool key[kKeyCodes], keyMasked[kKeyCodes], padMasked[PAD_SRC_COUNT], cbtn[21];
		static s16 axis[6];
		memcpy(key, g_key, sizeof key);
		memcpy(keyMasked, g_keyMasked, sizeof keyMasked);
		memcpy(padMasked, g_padMasked, sizeof padMasked);
		memcpy(cbtn, g_cbtn, sizeof cbtn);
		memcpy(axis, g_axis, sizeof axis);
		memset(g_key, 0, sizeof g_key);
		memset(g_keyMasked, 0, sizeof g_keyMasked);
		memset(g_padMasked, 0, sizeof g_padMasked);
		memset(g_cbtn, 0, sizeof g_cbtn);
		memset(g_axis, 0, sizeof g_axis);
		if (const Ctl* c = g_p2 >= 0 ? ctl_of(g_p2, false) : nullptr) {
			memcpy(g_cbtn, c->btn, sizeof g_cbtn);
			memcpy(g_axis, c->axis, sizeof g_axis);
		}
		const int port = g_p2 == kGcFirst ? 0 : g_p2 == kGcSecond ? 1 : -1;
		fill_status(status[1], port >= 0 && gcHave[port], port >= 0 ? gc[port] : gc[0]);
		status[1].button &= ~PAD_BUTTON_START; // its Start leaves, or pauses through controller 1
		status[1].err = PAD_ERR_NONE;
		memcpy(g_key, key, sizeof key);
		memcpy(g_keyMasked, keyMasked, sizeof keyMasked);
		memcpy(g_padMasked, padMasked, sizeof padMasked);
		memcpy(g_cbtn, cbtn, sizeof cbtn);
		memcpy(g_axis, axis, sizeof axis);
	}
	if (port_ext_pad_read)
		port_ext_pad_read(status);
	return status[1].err == PAD_ERR_NONE ? PAD_CHAN0_BIT | PAD_CHAN1_BIT : PAD_CHAN0_BIT;
}

// Mouse look: the motion since the last call, in C-stick units (1.0 is full
// deflection for one frame), with Invert camera Y applied. Invert camera X is
// left out: it flips the C-stick, whose right turns the view left as on the
// GameCube, so that it turns the view as the mouse does. Returns 0 when the
// mouse has not moved. The cameras the mouse turns (the normal, the Y close-up
// and the coaster's) call it once a frame, which also moves the wheel's zoom
// along; motion they leave is dropped (g_mouseTaken).
// While split-screen co-op runs the second player's camera (ext/coop), the
// mouse is the first player's: it gives that camera nothing.
extern "C" int port_coop_in_p2 = 0;

// A first-person mod's mouse look (api->held_fludd take_mouse, mod_runtime.cpp): the mouse's motion
// in pixels since it last took it (right and down positive), and 1 while the mouse is captured.
// A mouse button (1 left, 2 middle, 3 right, 4 and 5 the side ones) held now, as the bindings see it (the
// click that gives mouse look its capture back is not one): for mods (input->key_down's MOUSE_LEFT ...)
extern "C" int port_mouse_button_down(int button)
{
	return button >= 1 && kMouseBase + button < kKeyCodes && g_key[kMouseBase + button] ? 1 : 0;
}

extern "C" int port_mouse_take_look(float* dx, float* dy)
{
	*dx = (float)g_lookDX;
	*dy = (float)g_lookDY;
	g_lookDX = g_lookDY = 0;
	g_lookTaken = g_reads;
	return GXPC_MouseCaptured && GXPC_MouseCaptured() && !port_coop_in_p2 ? 1 : 0;
}

extern "C" int port_camera_take_mouse(f32* dx, f32* dy)
{
	*dx = *dy = 0.0f;
	if (port_coop_in_p2)
		return 0;
	g_mouseTaken = g_reads;
	if (port_camera_zoom != g_zoomGoal) {
		port_camera_zoom += (g_zoomGoal - port_camera_zoom) * 0.25f;
		if (fabsf(g_zoomGoal - port_camera_zoom) < 0.002f)
			port_camera_zoom = g_zoomGoal;
		port_camera_mouse_busy = 8;
	}
	if (!g_mouseDX && !g_mouseDY)
		return 0;
	port_camera_mouse_busy = 8;
	const float k = 0.02f * g_mouseSens;
	// moving the mouse right turns the view right, as the C-stick pushed left does
	*dx = -(float)g_mouseDX * k;
	*dy = -(float)g_mouseDY * k;
	if (g_invert_cy)
		*dy = -*dy;
	g_mouseDX = g_mouseDY = 0;
	return 1;
}

// --- Settings menu (port_settings.h) ---
// Every pad option lives in state that only the emulated CPU's thread touches: PADRead and
// PADControlMotor, and the window events (they arrive through sms_gx_pump_events, which PADRead
// and the frame present call on that thread). The menu's set() runs on the same thread while the
// game is paused, so a plain store is enough; the camera code reads the globals each frame. The
// GameCube adapter's own thread only reads gcad::g_state, which update_rumble writes atomically.
namespace {

int off_on_count() { return 2; }
const char* off_on_name(int i) { return i ? "On" : "Off"; }

const char* percent_name(const PortValueList& l, int i)
{
	static char text[16];
	snprintf(text, sizeof text, "%d", l.v[i < 0 ? 0 : i >= l.n ? l.n - 1 : i]);
	return text;
}

// The launcher's values come from the standard steps, plus the one the game started with.
PortValueList g_cameraSpeedList, g_mouseSensList, g_softTriggerList, g_deadzoneList, g_rumbleList, g_fluddTriggerList;

int camera_speed_percent() { return (int)(port_camera_speed_x * 100.0f + 0.5f); }
int mouse_sens_percent() { return (int)(g_mouseSens * 100.0f + 0.5f); }
// The press depth is kept as 0..255, from percent * 255 / 100; this undoes that rounding.
int soft_trigger_percent() { return (g_softTrigger * 100 + 127) / 255; }
// In the launcher's units: half of SMS_RUMBLE_STRENGTH's percent, so 50 is the console's rumble and
// 100 runs the motor twice as often (port_rumble_boost). 0 is off (SMS_RUMBLE=0 starts with the
// strength at 0 too, so one number says both).
int rumble_percent()
{
	const int game = port_rumble_boost > 1.0f ? (int)(port_rumble_boost * 100.0f + 0.5f)
	                                           : (int)(((u32)g_rumbleStrength * 100 + 0x7FFF) / 0xFFFF);
	return (game + 1) / 2;
}

const PortValueList& camera_speed_list()
{
	static const int steps[] = { 25, 50, 75, 100, 125, 150, 175, 200, 225, 250, 275, 300 };
	if (!g_cameraSpeedList.built) {
		init(); // the start values come from the environment
		g_cameraSpeedList.build(steps, (int)(sizeof steps / sizeof steps[0]), camera_speed_percent());
	}
	return g_cameraSpeedList;
}

const PortValueList& mouse_sens_list()
{
	static const int steps[] = { 25, 50, 75, 100, 125, 150, 175, 200, 225, 250, 275, 300, 325, 350, 375, 400 };
	if (!g_mouseSensList.built) {
		init();
		g_mouseSensList.build(steps, (int)(sizeof steps / sizeof steps[0]), mouse_sens_percent());
	}
	return g_mouseSensList;
}

const PortValueList& soft_trigger_list()
{
	static const int steps[] = { 5, 10, 15, 20, 25, 30, 35, 40, 45, 50, 55, 60, 65, 70, 75, 80, 85, 90, 95 };
	if (!g_softTriggerList.built) {
		init();
		g_softTriggerList.build(steps, (int)(sizeof steps / sizeof steps[0]), soft_trigger_percent());
	}
	return g_softTriggerList;
}

const PortValueList& deadzone_list()
{
	static const int steps[] = { 0, 5, 10, 15, 20, 25, 30, 35, 40, 45, 50 };
	if (!g_deadzoneList.built) {
		init();
		g_deadzoneList.build(steps, (int)(sizeof steps / sizeof steps[0]), g_stickDeadzone);
	}
	return g_deadzoneList;
}

const PortValueList& rumble_list()
{
	static const int steps[] = { 0, 10, 20, 30, 40, 50, 60, 70, 80, 90, 100 };
	if (!g_rumbleList.built) {
		init();
		g_rumbleList.build(steps, (int)(sizeof steps / sizeof steps[0]), rumble_percent());
	}
	return g_rumbleList;
}

int invert_x_get() { return g_invert_cx; }
int invert_x_set(int v) { g_invert_cx = v != 0; return 1; }
int invert_y_get() { return g_invert_cy; }
int invert_y_set(int v)
{
	g_invert_cy = v != 0;
	if (g_fluddYFollowsCamera)
		g_invertFluddY = g_invert_cy;
	return 1;
}
int invert_fludd_y_get() { return g_invertFluddY; }
int invert_fludd_y_set(int v)
{
	g_invertFluddY        = v != 0;
	g_fluddYFollowsCamera = false;
	return 1;
}
int close_mouse_get() { return g_closeCameraMouse; }
int close_mouse_set(int v) { g_closeCameraMouse = v != 0; return 1; }
int free_camera_get() { return port_free_camera != 0; }
int free_camera_set(int v) { port_free_camera = v != 0; return 1; }
int cstick_orbit_get() { return g_cstickOrbit; }
int cstick_orbit_set(int v) { g_cstickOrbit = v != 0; return 1; }

int camera_speed_count() { return camera_speed_list().n; }
const char* camera_speed_name(int i) { return percent_name(camera_speed_list(), i); }
int camera_speed_get() { return camera_speed_list().indexOf(camera_speed_percent()); }
int camera_speed_set(int i)
{
	const PortValueList& l = camera_speed_list();
	if (i < 0 || i >= l.n)
		return 0;
	port_camera_speed_x = port_camera_speed_y = (f32)l.v[i] / 100.0f;
	return 1;
}

int mouse_sens_count() { return mouse_sens_list().n; }
const char* mouse_sens_name(int i) { return percent_name(mouse_sens_list(), i); }
int mouse_sens_get() { return mouse_sens_list().indexOf(mouse_sens_percent()); }
int mouse_sens_set(int i)
{
	const PortValueList& l = mouse_sens_list();
	if (i < 0 || i >= l.n)
		return 0;
	g_mouseSens = (float)l.v[i] / 100.0f;
	return 1;
}

int soft_trigger_count() { return soft_trigger_list().n; }
const char* soft_trigger_name(int i) { return percent_name(soft_trigger_list(), i); }
int soft_trigger_get() { return soft_trigger_list().indexOf(soft_trigger_percent()); }
int soft_trigger_set(int i)
{
	const PortValueList& l = soft_trigger_list();
	if (i < 0 || i >= l.n)
		return 0;
	g_softTrigger = l.v[i] * 255 / 100; // as init() does
	return 1;
}

int deadzone_count() { return deadzone_list().n; }
const char* deadzone_name(int i) { return percent_name(deadzone_list(), i); }
int deadzone_get() { return deadzone_list().indexOf(g_stickDeadzone); }
const PortValueList& fludd_trigger_list()
{
	static const int steps[] = { 0, 25, 50, 75, 100 };
	if (!g_fluddTriggerList.built) {
		init();
		g_fluddTriggerList.build(steps, (int)(sizeof steps / sizeof steps[0]), g_fluddTrigger);
	}
	return g_fluddTriggerList;
}
int fludd_trigger_count() { return fludd_trigger_list().n; }
const char* fludd_trigger_name(int i)
{
	const PortValueList& l = fludd_trigger_list();
	return i >= 0 && i < l.n && l.v[i] == 0 ? "Off" : percent_name(l, i);
}
int fludd_trigger_get() { return fludd_trigger_list().indexOf(g_fluddTrigger); }
int fludd_trigger_set(int i)
{
	const PortValueList& l = fludd_trigger_list();
	if (i < 0 || i >= l.n)
		return 0;
	g_fluddTrigger = l.v[i];
	return 1;
}

int deadzone_set(int i)
{
	const PortValueList& l = deadzone_list();
	if (i < 0 || i >= l.n)
		return 0;
	g_stickDeadzone = l.v[i];
	return 1;
}

int rumble_count() { return rumble_list().n; }
const char* rumble_name(int i)
{
	const PortValueList& l = rumble_list();
	return i >= 0 && i < l.n && l.v[i] == 0 ? "Off" : percent_name(l, i);
}
int rumble_get() { return rumble_list().indexOf(rumble_percent()); }
int rumble_set(int i)
{
	const PortValueList& l = rumble_list();
	if (i < 0 || i >= l.n)
		return 0;
	// As SMS_RUMBLE_STRENGTH at twice the value (init). A strength above 0 is all it takes to turn
	// the motor back on from Off: update_rumble's only switches are the game's own motor request,
	// focus and this strength. It is sent at once, so a motor the game has running follows it.
	const int game    = l.v[i] * 2;
	g_rumbleStrength  = (u16)((game < 100 ? game : 100) * 0xFFFF / 100);
	port_rumble_boost = game > 100 ? game / 100.0f : 1.0f;
	update_rumble();
	return 1;
}

const PortSetting kPadSettings[] = {
	{ "softTrigger", PORT_SETTINGS_PAGE_CONTROLS, 10, "Soft Trigger Depth",
	  "How far the soft L and R keys press, out of 100. Only if they are bound.", 0, NULL, soft_trigger_count,
	  soft_trigger_name, soft_trigger_get, soft_trigger_set },
	{ "stickDeadzone", PORT_SETTINGS_PAGE_CONTROLS, 15, "Stick Dead Zone",
	  "How far a controller's sticks go before they move anything, out of 100. 15 is the console's.", 0, NULL,
	  deadzone_count, deadzone_name, deadzone_get, deadzone_set },
	{ "rumbleStrength", PORT_SETTINGS_PAGE_CONTROLS, 20, "Rumble Strength",
	  "50 is the console's rumble, more runs it more often. Some adapters are on or off.", 0, NULL, rumble_count,
	  rumble_name, rumble_get, rumble_set },
	{ "fluddTrigger", PORT_SETTINGS_PAGE_CONTROLS, 25, "DualSense FLUDD Trigger",
	  "On a DualSense, R2 gets harder to pull as you press it, while Mario has FLUDD. Off by default.", 0,
	  NULL, fludd_trigger_count, fludd_trigger_name, fludd_trigger_get, fludd_trigger_set },
	{ "invertCameraX", PORT_SETTINGS_PAGE_GAMEPLAY, 50, "Invert Camera X",
	  "Flips the C-stick left and right. The mouse turns the view the way it moves.", 0, NULL, off_on_count, off_on_name, invert_x_get,
	  invert_x_set },
	{ "invertCameraY", PORT_SETTINGS_PAGE_GAMEPLAY, 55, "Invert Camera Y",
	  "Flips the C-stick and mouse look up and down.", 0, NULL, off_on_count, off_on_name, invert_y_get,
	  invert_y_set },
	{ "invertFluddAimY", PORT_SETTINGS_PAGE_GAMEPLAY, 57, "Invert FLUDD Aim Y",
	  "On, up on the control stick aims FLUDD higher when you spray in place.", 0, NULL, off_on_count,
	  off_on_name, invert_fludd_y_get, invert_fludd_y_set },
	{ "freeCamera", PORT_SETTINGS_PAGE_GAMEPLAY, 60, "Free Camera",
	  "The camera stays where you put it instead of swinging back behind Mario.", 0, NULL, off_on_count,
	  off_on_name, free_camera_get, free_camera_set },
	{ "cstickOrbit", PORT_SETTINGS_PAGE_GAMEPLAY, 65, "C-Stick Tilts Camera",
	  "Up and down tilts the camera, as the mouse does. Hold the stick in to zoom.", 0, NULL, off_on_count,
	  off_on_name, cstick_orbit_get, cstick_orbit_set },
	{ "cameraSpeed", PORT_SETTINGS_PAGE_GAMEPLAY, 70, "Camera Speed",
	  "How fast the C-stick turns the camera. 100 is the original speed.", 0, NULL, camera_speed_count,
	  camera_speed_name, camera_speed_get, camera_speed_set },
	{ "closeCameraMouse", PORT_SETTINGS_PAGE_GAMEPLAY, 82, "Mouse Aim in Mario Cam",
	  "With mouse look on, the mouse aims FLUDD in the close-up view Y opens, and when you spray in place.", 0, NULL,
	  off_on_count, off_on_name, close_mouse_get, close_mouse_set },
	{ "mouseSensitivity", PORT_SETTINGS_PAGE_GAMEPLAY, 85, "Mouse Sensitivity",
	  "How fast mouse look turns the camera, when mouse look is on. 100 is normal.", 0, NULL, mouse_sens_count,
	  mouse_sens_name, mouse_sens_get, mouse_sens_set },
};

} // namespace

extern "C" const PortSetting* port_pad_settings(int* count)
{
	*count = (int)(sizeof kPadSettings / sizeof kPadSettings[0]);
	return kPadSettings;
}

// PADClamp comes from the decomp (libs/dolphin/src/pad/Padclamp.c, see CMakeLists.txt).
