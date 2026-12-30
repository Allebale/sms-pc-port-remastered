// The native mod API's game half (ext/modapi/README.md): an extension whose
// hooks become mod events (modh_dispatch in the host half), and the reads and
// writes of the game that the SmsApi tables offer. Built into the game's
// library with the game's flags and headers (C++03); every function runs on
// the game thread.
//
// Objects reach mods as JDrama::TNameRef pointers, the root of every named
// game object, so modg_object_* can ask what an object is (dynamic_cast)
// before reading it as one.
#include "../modapi_bridge.h"
#include "port_ext.h"
#include "port_framerate.h"

#include <Camera/Camera.hpp>
#include <Camera/CameraBck.hpp>
#include <Camera/CameraMapTool.hpp>
#include <Camera/CubeManagerBase.hpp>
#include <GC2D/MessageUtil.hpp>
#include <GC2D/GCConsole2.hpp>
#include <JSystem/J2D/J2DTextBox.hpp>
#include <JSystem/J2D/J2DWindow.hpp>
#include <JSystem/JSupport/JSUMemoryInputStream.hpp>
#include <JSystem/JSupport/JSUMemoryOutputStream.hpp>
#include <GC2D/ShineTable.hpp>
#include <JSystem/JKernel/JKRFileLoader.hpp>
#include <JSystem/JDrama/JDRNameRefGen.hpp>
#include <JSystem/JDrama/JDRPlacement.hpp>
#include <MSound/MSound.hpp>
#include <Map/Map.hpp>
#include <MoveBG/Item.hpp>
#include <MoveBG/ItemManager.hpp>
#include <NPC/NpcBase.hpp>
#include <Enemy/Enemy.hpp>
#include <Player/Mario.hpp>
#include <Player/MarioAnimeData.hpp>
#include <M3DUtil/M3UModelMario.hpp>
#include <Player/MarioCap.hpp>
#include <Player/WaterGun.hpp>
#include <Player/Yoshi.hpp>
#include <Strategic/HitActor.hpp>
#include <System/Application.hpp>
#include <System/FlagManager.hpp>
#include <System/MarDirector.hpp>
#include <System/SelectDir.hpp>
#include <GC2D/SelectMenu.hpp>
#include <JSystem/J3D/J3DGraphAnimator/J3DModel.hpp>
#include <JSystem/J3D/J3DGraphBase/J3DMaterial.hpp>
#include <JSystem/J3D/J3DGraphLoader/J3DModelLoader.hpp>
#include <M3DUtil/SDLModel.hpp>
#include <Strategic/ObjModel.hpp>
#include <dolphin/dvd.h>

#include <JSystem/J3D/J3DGraphAnimator/J3DJoint.hpp>
#include <math.h>
#include <stdio.h>
#include <string.h>

// ------------------------------------------------------------------ the players (split-screen co-op)
// Co-op (ext/coop) runs player 2's move, camera and view with the game's player globals theirs
// (gpMarioOriginal is Luigi then). For mods, each player is told apart: player 1 (index 0) and
// player 2 (index 1). The player the game runs as now, or one a mod picked (held_fludd's
// select_player), is "the player" of the mod API (api->player and held_fludd).
extern "C" THitActor* port_coop_player2_actor(void);
extern "C" THitActor* port_coop_player1_actor(void);
extern "C" int port_coop_second_entry; // player 2's view is being entered (ext/coop)

int s_selectedPlayer = -1; // a mod's select_player, -1 none

// 2 while a second player plays, else 1
int PortPlayers() { return port_coop_player2_actor() ? 2 : 1; }
// a player's Mario (0 player 1, 1 player 2), or null
TMario* PortPlayerMario(int i)
{
	return i == 1 ? (TMario*)port_coop_player2_actor() : i == 0 ? (TMario*)port_coop_player1_actor() : 0;
}
// which player this Mario is (0 for anything not player 2's)
int PortPlayerIndex(const void* m) { return m && m == (const void*)port_coop_player2_actor() ? 1 : 0; }
// the player now: the one a mod picked, else the one the game runs as
int PortPlayerNow()
{
	if (s_selectedPlayer == 0 || (s_selectedPlayer == 1 && port_coop_player2_actor()))
		return s_selectedPlayer;
	return PortPlayerIndex(gpMarioOriginal);
}
// whose view is being made now (calculated and entered for drawing): player 2's while co-op enters
// it again for its half of the screen, else player 1's
int PortViewer() { return port_coop_second_entry ? 1 : 0; }

extern "C" void modg_select_player(int i) { s_selectedPlayer = i == 0 || i == 1 ? i : -1; }
extern "C" int modg_player_now(void) { return PortPlayerNow(); }
extern "C" int modg_players(void) { return PortPlayers(); }
extern "C" int port_coop_view_rect(int view, float* r);
extern "C" int modg_player_view(int player, float* r) { return port_coop_view_rect(player, r); }

void PortWorldTick();       // modapi_world.cpp: each tick (the water drops kept as far as asked)
static void applyPendingTints(); // game->object_set_tint's asked before the object's model was made
static void clearPendingTints();
void PortWorldStageSetup(); // ...a new stage (its actors' model scales gone)

namespace {

bool s_stageReady; // between a stage's setup and leaving it
uint32_t s_tick;   // ticks since the stage's setup
bool s_started;    // SMS_EV_STAGE_START sent for this stage

// Why the game leaves (SmsEvStage.reason): what asked since the stage was set
// up, read when it goes (chooseNextStage); kept for the next stage's events.
bool s_wayOutAsked, s_warpAsked, s_missAsked, s_stateLoadAsked;
int s_lastReason = SMS_LEAVE_OTHER, s_lastShine = -1;
int s_stageShine = -1; // the last Shine collected in this stage

SmsObject obj(JDrama::TNameRef* p) { return (SmsObject)p; }
JDrama::TNameRef* ref(SmsObject o) { return (JDrama::TNameRef*)o; }

TMario* mario()
{
	if (!s_stageReady)
		return 0;
	if (s_selectedPlayer >= 0) // a player a mod picked (player 1's whatever the game runs as now)
		return s_selectedPlayer == 1 ? PortPlayerMario(1) : PortPlayerMario(0) ? PortPlayerMario(0) : gpMarioOriginal;
	return gpMarioOriginal;
}

int gameMode()
{
	switch (gpApplication.mAppState) {
	case TApplication::APP_STATE_BOOT:
	case TApplication::APP_STATE_NLOGO:
		return SMS_MODE_BOOT;
	case TApplication::APP_STATE_GAMEPLAY:
		return SMS_MODE_STAGE;
	case TApplication::APP_STATE_MOVIE:
		return SMS_MODE_MOVIE;
	case TApplication::APP_STATE_TITLE:
		return SMS_MODE_TITLE;
	case TApplication::APP_STATE_MENU:
		return SMS_MODE_MENU;
	default:
		return SMS_MODE_OTHER;
	}
}

void setVec(SmsVec3* v, f32 x, f32 y, f32 z)
{
	v->x = x;
	v->y = y;
	v->z = z;
}

// ------------------------------------------------------------------ hooks

void stageStart();
void watchModeAndPause();

void frame()
{
	static uint32_t s_frame;
	if (gameMode() != SMS_MODE_STAGE)
		s_stageReady = false;
	applyPendingTints();
	stageStart();
	watchModeAndPause();
	modh_frame(s_frame++, gameMode());
}

// The pause menu, the map and the save screens: the stage stands still (its
// objects get no move cue), though its ticks still run.
bool paused()
{
	if (!s_stageReady || !gpMarDirector)
		return false;
	switch (gpMarDirector->mState) {
	case TMarDirector::STATE_PAUSE_MENU:
	case TMarDirector::STATE_CARD_SAVE:
	case TMarDirector::STATE_UNK12:
	case TMarDirector::STATE_GUIDE:
		return true;
	default:
		return false;
	}
}

void afterMovement()
{
	if (!s_stageReady || paused())
		return;
	SmsEvTick ev;
	ev.tick             = s_tick++;
	ev.ticks_per_second = port_active_frame_rate > 0 ? port_active_frame_rate : 30;
	ev.dt               = 1.0f / (float)ev.ticks_per_second;
	PortWorldTick();
	modh_dispatch(SMS_EV_TICK, &ev, sizeof ev);
}

void stageSetup()
{
	PortWorldStageSetup();
	applyPendingTints();
	s_stageReady  = true;
	s_tick        = 0;
	s_started     = false;
	s_wayOutAsked = s_warpAsked = s_missAsked = s_stateLoadAsked = false;
	s_stageShine  = -1;
	SmsEvStage ev;
	ev.area    = gpApplication.mCurrArea.unk0;
	ev.episode = gpApplication.mCurrArea.unk1;
	ev.reason  = s_lastReason;
	ev.shine   = s_lastShine;
	modh_dispatch(SMS_EV_STAGE_LOADED, &ev, sizeof ev);
}

// The first frame of play after the stage's opening (TMarDirector::changeState
// goes through its opening states to STATE_UNK4, where the game is played).
void stageStart()
{
	if (s_started || !s_stageReady || !gpMarDirector || !gpMarioOriginal
	    || gpMarDirector->mState != TMarDirector::STATE_UNK4)
		return;
	s_started = true;
	SmsEvStage ev;
	ev.area    = gpApplication.mCurrArea.unk0;
	ev.episode = gpApplication.mCurrArea.unk1;
	ev.reason  = s_lastReason;
	ev.shine   = s_lastShine;
	modh_dispatch(SMS_EV_STAGE_START, &ev, sizeof ev);
}

int allowNextStage(unsigned code, void* actor)
{
	// the port's warp menu and a save state's load are not the stage's way
	// out: mods neither refuse them nor see them as one
	if (port_ext_stage_change_by == PORT_STAGE_CHANGE_WARP_MENU) {
		s_warpAsked = true;
		return 1;
	}
	if (port_ext_stage_change_by == PORT_STAGE_CHANGE_STATE_LOAD) {
		s_stateLoadAsked = true;
		return 1;
	}
	if (modh_wants(SMS_EV_STAGE_EXIT_REQUEST)) {
		SmsEvStageExit ev;
		ev.code    = code;
		ev.area    = (int)((code >> 8) & 0xFF) - 1;
		ev.episode = (int)(code & 0xFF);
		ev.actor   = actor ? obj((JDrama::TActor*)actor) : 0;
		if (modh_dispatch(SMS_EV_STAGE_EXIT_REQUEST, &ev, sizeof ev))
			return 0;
	}
	s_wayOutAsked = true;
	return 1;
}

// The Shine that ended the stage: the one the player touched, else the last
// one whose flag was set here (multiplayer's host saving another player's).
int stageShine()
{
	TMarDirector* d = gpMarDirector;
	if (d && d->unk25C)
		return (int)d->unk25C->getEventId();
	return s_stageShine;
}

// Why the game is leaving now (the director's state as it goes).
int leaveReason()
{
	TMarDirector* d = gpMarDirector;
	if (s_stateLoadAsked)
		return SMS_LEAVE_STATE_LOAD;
	if (s_missAsked)
		return SMS_LEAVE_LIFE_LOST;
	if (d && (d->mState == TMarDirector::STATE_UNK7 || (d->mState == TMarDirector::STATE_CARD_SAVE && d->unk261 == 7)))
		return SMS_LEAVE_GAME_OVER;
	if (d && d->mState == TMarDirector::STATE_PAUSE_MENU)
		return SMS_LEAVE_EXIT_AREA;
	if (d && d->checkFlag(TMarDirector::DIRECTOR_FLAG_SHINE_TAKEN))
		return SMS_LEAVE_SHINE;
	if (s_warpAsked)
		return SMS_LEAVE_WARP;
	if (s_wayOutAsked)
		return SMS_LEAVE_WAY_OUT;
	return SMS_LEAVE_OTHER;
}

// A world's way in (TMarDirector::moveStage: with no episode, its select).
bool isWorldEntry(int area)
{
	return area == 2 || area == 3 || area == 4 || area == 5 || area == 6 || area == 8 || area == 9;
}

// An event whose payload is a stage the handlers may change, applied to `seq`.
// Returns 1 when a handler changed it.
int stageEvent(uint32_t type, TGameSequence& seq, int reason, int shine)
{
	if (!modh_wants(type))
		return 0;
	SmsEvStage ev;
	ev.area    = seq.unk0;
	ev.episode = seq.unk1;
	ev.reason  = reason;
	ev.shine   = shine;
	modh_dispatch(type, &ev, sizeof ev);
	if (ev.area < 0 || ev.area > 254 || ev.episode < 0 || ev.episode > 255 || (ev.area == seq.unk0 && ev.episode == seq.unk1))
		return 0;
	seq.unk0 = (u8)ev.area;
	seq.unk1 = (u8)ev.episode;
	return 1;
}

void chooseNextStage()
{
	const int reason = leaveReason();
	const int shine  = reason == SMS_LEAVE_SHINE ? stageShine() : -1;
	TGameSequence& next = gpApplication.mNextArea;
	if (reason == SMS_LEAVE_STATE_LOAD) {
		// a save state goes back to its own stage: told, not changed
		TGameSequence told = next;
		stageEvent(SMS_EV_STAGE_LEAVING, told, reason, shine);
	} else if (stageEvent(SMS_EV_STAGE_LEAVING, next, reason, shine) && next.unk1 != 0xFF && isWorldEntry(next.unk0)) {
		// a mod named a world's episode: as its episode select would have
		// (TSelectDir records the choice), and as a new visit starts, with no coins
		// (TMarDirector::moveStage resets them only on going to another world)
		TFlagManager::getInstance()->setFlag(0x40003, next.unk1);
		const TGameSequence& cur = gpApplication.mCurrArea;
		if (SMS_getShineStage(next.unk0) == SMS_getShineStage(cur.unk0) && next.unk1 != cur.unk1)
			TFlagManager::getInstance()->setFlag(0x40002, 0);
	}
	s_lastReason = reason;
	s_lastShine  = shine;
}

void moveStage() { s_stageReady = false; }

// The stage about to load, its episode chosen (port_ext.h's chooseStageLoad):
// a mod may load another, or have Mario come from elsewhere.
void chooseStageLoad()
{
	port_ext_clear_model_tints(); // game->object_set_tint's: the models go with the stage
	clearPendingTints();          // ...and the actors
	modg_parts_forget();          // api->parts' hidden joints and worn parts, likewise
	if (!modh_wants(SMS_EV_STAGE_LOADING))
		return;
	TGameSequence& cur  = gpApplication.mCurrArea;
	TGameSequence& prev = gpApplication.mPrevArea;
	SmsEvStageLoading ev;
	ev.area         = cur.unk0;
	ev.episode      = cur.unk1;
	ev.reason       = s_lastReason;
	ev.shine        = s_lastShine;
	ev.from_area    = prev.unk0;
	ev.from_episode = prev.unk1;
	modh_dispatch(SMS_EV_STAGE_LOADING, &ev, sizeof ev);
	if (s_lastReason == SMS_LEAVE_STATE_LOAD)
		return; // a save state's own stage: told, not changed
	if (!port_ext_load_instead(ev.area, ev.episode))
		fprintf(stderr, "[mods] SMS_EV_STAGE_LOADING: area %d, episode %d not taken (no such stage, or the title); "
		                "loading area %d, episode %d\n",
		        ev.area, ev.episode, cur.unk0, cur.unk1);
	if (ev.from_area >= 0 && ev.from_area <= 254 && ev.from_episode >= 0 && ev.from_episode <= 255) {
		prev.unk0 = (u8)ev.from_area;
		prev.unk1 = (u8)ev.from_episode;
	}
}

void missNextArea()
{
	s_missAsked = true;
	stageEvent(SMS_EV_LIFE_LOST, gpApplication.mNextArea, SMS_LEAVE_LIFE_LOST, -1);
}

void afterFileSelect()
{
	stageEvent(SMS_EV_FILE_SELECTED, gpApplication.mNextArea, SMS_LEAVE_FILE, -1);
	s_lastReason = SMS_LEAVE_FILE;
	s_lastShine  = -1;
}
int takeGameOver() { return modh_dispatch(SMS_EV_GAME_OVER, 0, 0); }
int keepCoinsOnMiss() { return modh_dispatch(SMS_EV_COINS_RESET, 0, 0); }

void itemTaken(void* item, void* taker)
{
	if (!modh_wants(SMS_EV_ITEM_COLLECTED))
		return;
	TItem* it = (TItem*)item;
	SmsEvItem ev;
	ev.item       = obj(it);
	ev.taker      = taker ? obj((THitActor*)taker) : 0;
	ev.actor_type = it->getActorType();
	ev.kind       = dynamic_cast<TCoinBlue*>(it) ? SMS_ITEM_BLUE_COIN
	                : dynamic_cast<TCoinRed*>(it) ? SMS_ITEM_RED_COIN
	                : dynamic_cast<TCoin*>(it)    ? SMS_ITEM_COIN
	                                              : SMS_ITEM_OTHER;
	setVec(&ev.position, it->mPosition.x, it->mPosition.y, it->mPosition.z);
	modh_dispatch(SMS_EV_ITEM_COLLECTED, &ev, sizeof ev);
}

int allowSaveStates()
{
	SmsEvSaveState ev;
	ev.reason = 0;
	return !modh_dispatch(SMS_EV_SAVE_STATE_REQUEST, &ev, sizeof ev);
}

const char* saveStatesOffReason() { return modh_save_state_reason(); }

// player->set_aim (modg_player_set_aim): whether Mario's body is turned, and which way (each
// player's)
bool s_aimOn[2];
s16 s_aim[2], s_aimTilt[2];
uint32_t s_hiddenParts[2]; // player->set_hidden_parts: every mod's, ORed (SMS_PLAYER_PART_*), each player's

// SMS_PLAYER_PART_* are PORT_PLAYER_PART_*. A player's parts are left out only in their own view
// (co-op: the other player sees all of them).
unsigned hiddenPlayerParts(void* m)
{
	const int i = PortPlayerIndex(m);
	if (!m || m != (void*)PortPlayerMario(i) || i != PortViewer())
		return 0;
	return s_hiddenParts[i];
}

// player->set_ground_tilt: each player's Mario drawn laid along the ground (calcBaseMtx's slide pose)
bool s_groundTilt[2];
int playerGroundTilt(void* m)
{
	const int i = PortPlayerIndex(m);
	return m && m == (void*)PortPlayerMario(i) && s_groundTilt[i] ? 1 : 0;
}

int playerAim(void* m, short* yaw, short* tilt)
{
	const int i = PortPlayerIndex(m);
	if (!s_aimOn[i] || !m || m != (void*)PortPlayerMario(i))
		return 0;
	*yaw  = s_aim[i];
	*tilt = s_aimTilt[i];
	return 1;
}

// player->set_hidden_parts' SMS_PLAYER_PART_CAP: his cap and the hair drawn without it (TMarioCap's first two
// models) left out as he is entered for drawing, in every view, unless he wears the diving helmet. The cap
// shows them again as it works out his next frame, so this is done each time.
void hideCap(void* m)
{
	const int i = PortPlayerIndex(m);
	TMario* mario = (TMario*)m;
	if (!m || i < 0 || i > 1 || m != (void*)PortPlayerMario(i) || !(s_hiddenParts[i] & PORT_PLAYER_PART_CAP))
		return;
	TMarioCap* cap = mario->mCap;
	if (!cap || cap->isModelActive(TMarioCap::E_CAP_MODEL_HELMET))
		return;
	for (int k = 0; k < 2; k++)
		if (cap->unk10[k] && cap->unk10[k]->getModelData())
			cap->unk10[k]->getModelData()->onFlag1OnAllShapes();
}

int hidePlayerModel(void* m)
{
	hideCap(m);
	if (!modh_wants(SMS_EV_HIDE_PLAYER_MODEL))
		return 0;
	if (PortPlayers() == 2 && PortPlayerIndex(m) != PortViewer())
		return 0; // co-op: a player's model is left out (a first-person camera) only in their own view
	SmsEvObject ev;
	ev.object = obj((TMario*)m);
	return modh_dispatch(SMS_EV_HIDE_PLAYER_MODEL, &ev, sizeof ev);
}

void padRead(void* status) { modh_pad_read((SmsPadStatus*)status); }

int demoCamera(const char* name, const float* pos, int frames, float, int, int, void* actor, unsigned)
{
	if (!modh_wants(SMS_EV_CUTSCENE))
		return 0;
	SmsEvCutscene ev;
	ev.name         = name ? name : "";
	ev.has_position = pos != 0;
	if (pos)
		setVec(&ev.position, pos[0], pos[1], pos[2]);
	else
		setVec(&ev.position, 0, 0, 0);
	ev.frames = frames;
	ev.actor  = actor ? obj((JDrama::TActor*)actor) : 0;
	modh_dispatch(SMS_EV_CUTSCENE, &ev, sizeof ev);
	return 0; // mods hear of it; none leaves it out
}

void pollutionClean(float x, float y, float z, float size)
{
	if (!modh_wants(SMS_EV_GOOP_CLEANED))
		return;
	SmsEvGoop ev;
	setVec(&ev.position, x, y, z);
	ev.size = size;
	modh_dispatch(SMS_EV_GOOP_CLEANED, &ev, sizeof ev);
}

void objectMove(void* object, int after)
{
	if (!modh_wants(SMS_EV_OBJECT_MOVE))
		return;
	SmsEvObjectMove ev;
	ev.object = obj((JDrama::TViewObj*)object);
	ev.after  = after;
	modh_dispatch(SMS_EV_OBJECT_MOVE, &ev, sizeof ev);
}

int objectHitNote(void* object, void* sender, unsigned message);

int objectHit(void* object, void* sender, unsigned message)
{
	objectHitNote(object, sender, message);
	if (!modh_wants(SMS_EV_OBJECT_HIT))
		return 0;
	SmsEvHit ev;
	ev.object  = object ? obj((THitActor*)object) : 0;
	ev.sender  = sender ? obj((THitActor*)sender) : 0;
	ev.message = message;
	return modh_dispatch(SMS_EV_OBJECT_HIT, &ev, sizeof ev);
}

// A stomp: as any other of the player's hits, for mods (port_ext.h).
int objectStomp(void* object, void* m) { return objectHit(object, m, HIT_MESSAGE_TRAMPLE); }

// The field of view a mod gave the camera last tick, and the camera's own: the
// camera's mFovy takes the mod's (the culling and the screen effects read it
// too, not only the projection), and gets its own back the next tick unless
// the camera set a new one itself (cutscenes keep theirs from tick to tick).
f32 s_fovyGivenOf[2], s_fovyOwnOf[2]; // each player's camera's (co-op)

void camera(void* cam, float* eye, float* at, float* fovy)
{
	if (cam != (void*)gpCamera)
		return;
	const int who  = PortPlayerIndex(gpMarioOriginal);
	f32& s_fovyGiven = s_fovyGivenOf[who];
	f32& s_fovyOwn   = s_fovyOwnOf[who];
	CPolarSubCamera* c = (CPolarSubCamera*)cam;
	if (s_fovyGiven != 0.0f) {
		if (c->mFovy == s_fovyGiven)
			c->mFovy = s_fovyOwn;
		s_fovyGiven = 0.0f;
		*fovy       = c->mFovy;
	}
	if (!modh_wants(SMS_EV_CAMERA))
		return;
	SmsEvCamera ev;
	setVec(&ev.position, eye[0], eye[1], eye[2]);
	setVec(&ev.target, at[0], at[1], at[2]);
	ev.fovy   = *fovy;
	ev.aspect = c->mAspect;
	ev.roll   = 0;
	modh_dispatch(SMS_EV_CAMERA, &ev, sizeof ev);
	eye[0] = ev.position.x;
	eye[1] = ev.position.y;
	eye[2] = ev.position.z;
	at[0]  = ev.target.x;
	at[1]  = ev.target.y;
	at[2]  = ev.target.z;
	// a field of view the projection can make
	if (ev.fovy > 1.0f && ev.fovy < 179.0f && ev.fovy != *fovy) {
		s_fovyOwn   = c->mFovy;
		s_fovyGiven = ev.fovy;
		c->mFovy    = ev.fovy;
		*fovy       = ev.fovy;
	}
}

int playerStatus(void* m, unsigned* status, unsigned* arg, int force)
{
	if (m != (void*)mario() || !modh_wants(SMS_EV_PLAYER_STATUS))
		return 0;
	SmsEvPlayerStatus ev;
	ev.from   = ((TMario*)m)->mStatus;
	ev.to     = *status;
	ev.arg    = *arg;
	ev.forced = force;
	if (modh_dispatch(SMS_EV_PLAYER_STATUS, &ev, sizeof ev))
		return 1;
	*status = ev.to;
	*arg    = ev.arg;
	return 0;
}

int playerNozzle(void* m, void* box, int* nozzle, int animate, int reason)
{
	// The player's Mario; a box comes as the stage loads, before mario() is
	// there, and a stage's nozzle once the director has placed him.
	if (reason == PORT_NOZZLE_BOX ? !box
	    : reason == PORT_NOZZLE_STAGE_START ? !m || m != (void*)gpMarioOriginal
	                                        : m != (void*)mario())
		return 0;
	if (!modh_wants(SMS_EV_PLAYER_NOZZLE))
		return 0;
	TWaterGun* gun = m ? ((TMario*)m)->mWaterGun : 0;
	SmsEvPlayerNozzle ev;
	ev.from    = reason == PORT_NOZZLE_BOX || !gun ? -1 : gun->getCurrentNozzleIndex();
	ev.to      = *nozzle;
	ev.animate = animate;
	ev.reason  = reason;
	ev.box     = box ? obj((JDrama::TNameRef*)box) : 0;
	if (modh_dispatch(SMS_EV_PLAYER_NOZZLE, &ev, sizeof ev))
		return 1;
	*nozzle = ev.to; // port_ext_player_nozzle keeps only a nozzle FLUDD has
	return 0;
}

// What took the player's health last (for SMS_EV_PLAYER_DEATH), and when.
SmsObject s_lastHurt;
uint32_t s_lastHurtTick;

SmsObject damageSource(TMario* p)
{
	THitActor* a = (THitActor*)port_ext_damage_source;
	return a && a != p->getFloorHitActor() ? obj(a) : 0;
}

int playerDamage(void* m, int* amount)
{
	if (m != (void*)mario())
		return 0;
	TMario* p = (TMario*)m;
	if (p->checkFlag(MARIO_FLAG_GAME_OVER))
		return 0; // he has lost his life: the game goes on taking what is left
	if (!modh_wants(SMS_EV_PLAYER_DAMAGE)) {
		s_lastHurt     = damageSource(p);
		s_lastHurtTick = s_tick;
		return 0;
	}
	SmsEvDamage ev;
	ev.amount     = *amount;
	ev.underwater = p->isUnderWater() || p->checkFlag(MARIO_FLAG_HELMET_FLW_CAMERA);
	ev.source     = ev.underwater ? 0 : damageSource(p);
	if (modh_dispatch(SMS_EV_PLAYER_DAMAGE, &ev, sizeof ev))
		return 1;
	*amount = ev.amount;
	if (ev.amount > 0 && !ev.underwater) {
		s_lastHurt     = ev.source;
		s_lastHurtTick = s_tick;
	}
	return 0;
}

void shineCollected(int shine, int total)
{
	s_stageShine = shine;
	SmsEvShine ev;
	ev.shine = shine;
	ev.total = total;
	modh_dispatch(SMS_EV_SHINE_COLLECTED, &ev, sizeof ev);
}

// ------------------------------------------------------------------ API 1.5 beta 2

// An object the hooks hand over as a THitActor (port_ext.h), as mods get it.
SmsObject hitObj(void* p) { return p ? obj((THitActor*)p) : 0; }

void vecOf(SmsVec3* v, const JGeometry::TVec3<f32>& p) { setVec(v, p.x, p.y, p.z); }

// The game mode and the pause, as they change (SMS_EV_MODE_CHANGED,
// SMS_EV_PAUSE), from the top of each frame.
int s_lastMode = -1, s_pauseKind = -1;
} // namespace
extern "C" void port_music_pause(int paused); // platform/audio/port_clips.cpp
namespace {

int pauseKind()
{
	if (!paused())
		return -1;
	switch (gpMarDirector->mState) {
	case TMarDirector::STATE_PAUSE_MENU:
		return SMS_PAUSE_MENU;
	case TMarDirector::STATE_GUIDE:
		return SMS_PAUSE_MAP;
	default:
		return SMS_PAUSE_SAVE;
	}
}

void watchModeAndPause()
{
	const int mode = gameMode();
	if (mode != s_lastMode) {
		port_ext_clear_model_tints(); // the models went with the stage
		modg_parts_forget();
		if (s_lastMode >= 0 && modh_wants(SMS_EV_MODE_CHANGED)) {
			SmsEvMode ev;
			ev.from = s_lastMode;
			ev.to   = mode;
			modh_dispatch(SMS_EV_MODE_CHANGED, &ev, sizeof ev);
		}
		s_lastMode = mode;
	}
	const int kind = pauseKind();
	if (kind != s_pauseKind) {
		// a close first, then what opened (the pause menu to its save screen)
		if (s_pauseKind >= 0) {
			SmsEvPause ev;
			ev.paused = 0;
			ev.kind   = s_pauseKind;
			modh_dispatch(SMS_EV_PAUSE, &ev, sizeof ev);
		}
		if (kind >= 0) {
			SmsEvPause ev;
			ev.paused = 1;
			ev.kind   = kind;
			modh_dispatch(SMS_EV_PAUSE, &ev, sizeof ev);
		}
		s_pauseKind = kind;
		port_music_pause(kind >= 0); // a mod's music held still while paused (platform/audio/port_clips.cpp)
	}
}

// The jumps SMS_EV_PLAYER_JUMP tells of (MarioStatus.hpp): a status Mario
// leaves the ground with, not the ones he goes on with in the air.
bool isJump(u32 status)
{
	switch (status) {
	case 0x02000880: // jump
	case 0x02000881: // second jump
	case 0x00000882: // triple jump
	case 0x00000883: // back flip
	case 0x00000884: // bounced off a springy floor
	case 0x02000886: // wall jump
	case 0x00000887: // side flip
	case 0x00000888: // long jump
	case 0x02000889: // spinning long jump
	case 0x0080088A: // dive (out of a run)
	case 0x0000088B: // rocket
	case 0x02000890: // a stomp's bounce
	case 0x00000891: // dive
	case 0x00000892: // off a wire
	case 0x00000893: // off a wire, spinning
	case 0x00000894: // pulled up
	case 0x00000895: // spin jump
	case 0x00000896: // spin jump
	case 0x0000089C: // off Yoshi, flying
	case 0x0281089A: // a Blooper's jump
		return true;
	default:
		return false;
	}
}

// MARIO_STATUS_LANDING, MARIO_STATUS_ROCKET_LANDING: on the ground, landing
bool isLanding(u32 status) { return status == 0x88C || status == 0x88D; }

void playerStatusChanged(void* m, unsigned from, unsigned to, unsigned arg)
{
	if (m != (void*)mario())
		return;
	TMario* p = (TMario*)m;
	if (modh_wants(SMS_EV_PLAYER_STATUS_CHANGED)) {
		SmsEvPlayerStatus ev;
		ev.from   = from;
		ev.to     = to;
		ev.arg    = arg;
		ev.forced = 0;
		modh_dispatch(SMS_EV_PLAYER_STATUS_CHANGED, &ev, sizeof ev);
	}
	if (isJump(to) && to != from && modh_wants(SMS_EV_PLAYER_JUMP)) {
		SmsEvPlayerJump ev;
		ev.status = to;
		ev.from   = from;
		vecOf(&ev.position, p->mPosition);
		vecOf(&ev.velocity, p->mVel);
		modh_dispatch(SMS_EV_PLAYER_JUMP, &ev, sizeof ev);
	}
	// out of the air onto the ground (not into the water: SMS_EV_PLAYER_WATER);
	// a landing's own statuses (0x88C, 0x88D) are on the ground already
	if ((from & 0x800) && !isLanding(from) && (!(to & 0x800) || isLanding(to)) && !(to & 0x2000)
	    && !p->checkFlag(MARIO_FLAG_GAME_OVER) && modh_wants(SMS_EV_PLAYER_LAND)) {
		SmsEvPlayerLand ev;
		ev.status = to;
		ev.from   = from;
		ev.fall   = p->unk104 - p->mPosition.y;
		if (ev.fall < 0.0f)
			ev.fall = 0.0f;
		ev.speed = p->unkBC < 0.0f ? -p->unkBC : 0.0f;
		vecOf(&ev.position, p->mPosition);
		modh_dispatch(SMS_EV_PLAYER_LAND, &ev, sizeof ev);
	}
	// off a Blooper: the status leaves its riding ones (bit 0x10000)
	if ((from & 0x10000) && !(to & 0x10000) && modh_wants(SMS_EV_PLAYER_MOUNT)) {
		SmsEvPlayerMount ev;
		ev.mount  = SMS_MOUNT_BLOOPER;
		ev.on     = 0;
		ev.object = 0;
		ev.color  = -1;
		modh_dispatch(SMS_EV_PLAYER_MOUNT, &ev, sizeof ev);
	}
}

int playerHeal(void* m, int* amount, int air)
{
	if (m != (void*)mario() || !modh_wants(SMS_EV_PLAYER_HEAL))
		return 0;
	SmsEvDamage ev;
	ev.amount     = *amount;
	ev.underwater = air;
	ev.source     = 0;
	if (modh_dispatch(SMS_EV_PLAYER_HEAL, &ev, sizeof ev))
		return 1;
	*amount = ev.amount;
	return 0;
}

void playerDeath(void* m, int cause)
{
	if (m != (void*)mario())
		return;
	TMario* p = (TMario*)m;
	SmsEvPlayerDeath ev;
	ev.cause = cause;
	vecOf(&ev.position, p->mPosition);
	ev.source = cause == SMS_DEATH_HEALTH && s_lastHurtTick + 2 >= s_tick ? s_lastHurt : 0;
	modh_dispatch(SMS_EV_PLAYER_DEATH, &ev, sizeof ev);
}

void playerSpawn(float* pos, float* yaw, int* hasPos, int* kind)
{
	if (!modh_wants(SMS_EV_PLAYER_SPAWN))
		return;
	SmsEvPlayerSpawn ev;
	setVec(&ev.position, pos[0], pos[1], pos[2]);
	ev.yaw          = *yaw;
	ev.has_position = *hasPos;
	ev.kind         = *kind;
	modh_dispatch(SMS_EV_PLAYER_SPAWN, &ev, sizeof ev);
	// another start (beta 6): wait, roll or back from a world; none to the coaster
	if (ev.kind >= SMS_START_WAIT && ev.kind <= SMS_START_RETURN)
		*kind = ev.kind;
	if (*kind == SMS_START_COASTER)
		return;
	pos[0]  = ev.position.x;
	pos[1]  = ev.position.y;
	pos[2]  = ev.position.z;
	*yaw    = ev.yaw;
	*hasPos = ev.has_position ? 1 : 0;
}

int playerMessage(void* m, void* sender, unsigned message)
{
	if (m != (void*)mario() || !sender || !modh_wants(SMS_EV_PLAYER_HIT))
		return 0;
	SmsEvHit ev;
	ev.object  = obj((TMario*)m);
	ev.sender  = obj((THitActor*)sender);
	ev.message = message;
	return modh_dispatch(SMS_EV_PLAYER_HIT, &ev, sizeof ev);
}

void playerMount(void* m, int mount, int on, void* object)
{
	if (m != (void*)mario() || !modh_wants(SMS_EV_PLAYER_MOUNT))
		return;
	TMario* p = (TMario*)m;
	SmsEvPlayerMount ev;
	ev.mount  = mount == PORT_MOUNT_YOSHI ? SMS_MOUNT_YOSHI : SMS_MOUNT_BLOOPER;
	ev.on     = on;
	ev.object = mount == PORT_MOUNT_BLOOPER ? hitObj(object) : 0;
	ev.color  = !on                         ? -1
	            : mount == PORT_MOUNT_YOSHI ? (object ? ((TYoshi*)object)->mType : -1)
	                                        : (int)p->mSurfGessoType;
	modh_dispatch(SMS_EV_PLAYER_MOUNT, &ev, sizeof ev);
}

void playerWater(void* m, int entered, float surfaceY)
{
	if (m != (void*)mario() || !modh_wants(SMS_EV_PLAYER_WATER))
		return;
	SmsEvPlayerWater ev;
	ev.entered   = entered;
	ev.surface_y = surfaceY;
	vecOf(&ev.position, ((TMario*)m)->mPosition);
	modh_dispatch(SMS_EV_PLAYER_WATER, &ev, sizeof ev);
}

void yoshi(void* y, int what, unsigned fruit)
{
	const uint32_t type = what == PORT_YOSHI_HATCH ? SMS_EV_YOSHI_HATCH : SMS_EV_YOSHI_EAT;
	if (!y || !modh_wants(type))
		return;
	TYoshi* yo = (TYoshi*)y;
	SmsEvYoshi ev;
	ev.fruit = fruit;
	ev.color = yo->mType;
	vecOf(&ev.position, yo->mTranslation);
	modh_dispatch(type, &ev, sizeof ev);
}

void actorSpawn(void* a)
{
	if (!a || !modh_wants(SMS_EV_ACTOR_SPAWN))
		return;
	THitActor* h = (THitActor*)a;
	SmsEvActor ev;
	ev.object     = obj(h);
	ev.actor_type = h->getActorType();
	vecOf(&ev.position, h->mPosition);
	ev.other  = 0;
	ev.forced = 0;
	modh_dispatch(SMS_EV_ACTOR_SPAWN, &ev, sizeof ev);
}

// The player's hits: an enemy's health before each (SMS_EV_ACTOR_DAMAGE), and
// the last hit on each enemy (SMS_EV_ACTOR_DEATH's `other`), a few of each.
struct HitNote {
	THitActor* object;
	THitActor* sender;
	int health;
};
enum { kHitNotes = 16 };
HitNote s_hits[kHitNotes];
int s_nextHit;

HitNote* hitNote(THitActor* o)
{
	for (int i = 0; i < kHitNotes; i++)
		if (s_hits[i].object == o)
			return &s_hits[i];
	return 0;
}

int objectHitNote(void* object, void* sender, unsigned)
{
	if (!object || !(modh_wants(SMS_EV_ACTOR_DAMAGE) || modh_wants(SMS_EV_ACTOR_DEATH)))
		return 0;
	THitActor* h   = (THitActor*)object;
	TSpineEnemy* e = dynamic_cast<TSpineEnemy*>(h);
	if (!e)
		return 0;
	HitNote* n = hitNote(h);
	if (!n) {
		n = &s_hits[s_nextHit];
		s_nextHit = (s_nextHit + 1) % kHitNotes;
	}
	n->object = h;
	n->sender = (THitActor*)sender;
	n->health = e->getHitPoints();
	return 0; // only noted: modapi's objectHit sends SMS_EV_OBJECT_HIT
}

void objectHitDone(void* object, void* sender, unsigned message, int result)
{
	if (object && modh_wants(SMS_EV_OBJECT_HIT_DONE)) {
		SmsEvHitDone done;
		done.object  = obj((THitActor*)object);
		done.sender  = sender ? obj((THitActor*)sender) : 0;
		done.message = message;
		done.result  = result;
		modh_dispatch(SMS_EV_OBJECT_HIT_DONE, &done, sizeof done);
	}
	if (!object || !modh_wants(SMS_EV_ACTOR_DAMAGE))
		return;
	THitActor* h   = (THitActor*)object;
	HitNote* n     = hitNote(h);
	TSpineEnemy* e = n ? dynamic_cast<TSpineEnemy*>(h) : 0;
	if (!e || e->getHitPoints() >= n->health)
		return;
	SmsEvActorDamage ev;
	ev.object        = obj(h);
	ev.attacker      = sender ? obj((THitActor*)sender) : 0;
	ev.actor_type    = h->getActorType();
	ev.message       = message;
	ev.health_before = n->health;
	ev.health        = e->getHitPoints();
	ev.max_health    = e->getSaveParam() ? (int)e->getSaveParam()->mSLHitPointMax.get() : ev.health_before;
	vecOf(&ev.position, h->mPosition);
	n->health = ev.health;
	modh_dispatch(SMS_EV_ACTOR_DAMAGE, &ev, sizeof ev);
}

void actorDeath(void* a, int forced)
{
	if (!a)
		return;
	THitActor* h = (THitActor*)a;
	HitNote* n   = hitNote(h);
	if (modh_wants(SMS_EV_ACTOR_DEATH)) {
		SmsEvActor ev;
		ev.object     = obj(h);
		ev.actor_type = h->getActorType();
		vecOf(&ev.position, h->mPosition);
		ev.other  = n && n->sender ? obj(n->sender) : 0;
		ev.forced = forced;
		modh_dispatch(SMS_EV_ACTOR_DEATH, &ev, sizeof ev);
	}
	if (n)
		n->object = 0;
}

void shine(void* p, int what)
{
	const uint32_t type = what == PORT_SHINE_APPEAR ? SMS_EV_SHINE_APPEAR : SMS_EV_SHINE_GET;
	if (!p || !modh_wants(type))
		return;
	TShine* sh = (TShine*)(THitActor*)p;
	SmsEvShineActor ev;
	ev.object = obj(sh);
	ev.shine  = (int)sh->getEventId();
	ev.had    = TFlagManager::getInstance()->getShineFlag((u8)ev.shine) ? 1 : 0;
	vecOf(&ev.position, sh->mPosition);
	modh_dispatch(type, &ev, sizeof ev);
}

int flagChange(unsigned flag, int old, int* value)
{
	if (!modh_wants(SMS_EV_FLAG_CHANGED))
		return 0;
	SmsEvFlag ev;
	ev.id    = flag;
	ev.old   = old;
	ev.value = *value;
	if (modh_dispatch(SMS_EV_FLAG_CHANGED, &ev, sizeof ev))
		return 1;
	*value = ev.value;
	return 0;
}

int sound(unsigned* id, const float* pos, int system)
{
	if (!modh_wants(SMS_EV_SOUND))
		return 0;
	SmsEvSound ev;
	ev.id           = *id;
	ev.system       = system;
	ev.has_position = pos != 0;
	if (pos)
		setVec(&ev.position, pos[0], pos[1], pos[2]);
	else
		setVec(&ev.position, 0, 0, 0);
	if (modh_dispatch(SMS_EV_SOUND, &ev, sizeof ev))
		return 1;
	*id = ev.id;
	return 0;
}

int music(unsigned* id, int start)
{
	if (!modh_wants(SMS_EV_MUSIC))
		return 0;
	SmsEvMusic ev;
	ev.id    = *id;
	ev.start = start;
	if (modh_dispatch(SMS_EV_MUSIC, &ev, sizeof ev) && start)
		return 1;
	if (start)
		*id = ev.id;
	return 0;
}

void talk(int what, void* npc, unsigned* message, unsigned flags)
{
	if (!modh_wants(SMS_EV_TALK))
		return;
	SmsEvTalk ev;
	ev.what    = what == PORT_TALK_START ? SMS_TALK_START : what == PORT_TALK_MESSAGE ? SMS_TALK_MESSAGE : SMS_TALK_END;
	ev.npc     = npc ? obj((TBaseNPC*)npc) : 0;
	ev.message = message ? *message : 0;
	ev.last    = what == PORT_TALK_MESSAGE && (flags & 1) ? 1 : 0;
	ev.text    = 0;
	modh_dispatch(SMS_EV_TALK, &ev, sizeof ev);
	if (message)
		*message = ev.message;
	if (what != PORT_TALK_END && ev.text)
		port_ext_set_talk_text(ev.text);
}

void demoCameraEnd(const char* name, void* actor, int forced)
{
	if (!modh_wants(SMS_EV_CUTSCENE_END))
		return;
	SmsEvCutsceneEnd ev;
	ev.name   = name ? name : "";
	ev.actor  = actor ? obj((JDrama::TActor*)actor) : 0;
	ev.forced = forced;
	modh_dispatch(SMS_EV_CUTSCENE_END, &ev, sizeof ev);
}

void gameSaved(int slot)
{
	// the mods' files of the file go with it (api->files)
	modh_files_event(SMS_SAVE_FILE_SAVED, slot, -1);
	SmsEvGameSaved ev;
	ev.file = slot;
	modh_dispatch(SMS_EV_GAME_SAVED, &ev, sizeof ev);
	SmsEvSaveFile sf;
	sf.what = SMS_SAVE_FILE_SAVED;
	sf.file = slot;
	sf.from = -1;
	modh_dispatch(SMS_EV_SAVE_FILE, &sf, sizeof sf);
}

// At file select (port_ext.h saveFile): the mods' files of save files follow
// the card (api->files), then SMS_EV_SAVE_FILE.
void saveFile(int what, int file, int from)
{
	modh_files_event(what, file, from);
	SmsEvSaveFile ev;
	ev.what = what;
	ev.file = file;
	ev.from = from;
	modh_dispatch(SMS_EV_SAVE_FILE, &ev, sizeof ev);
}

int fileStarting(int file, int isNew)
{
	if (!modh_wants(SMS_EV_FILE_STARTING))
		return 0;
	SmsEvFileStarting ev;
	ev.file   = file;
	ev.is_new = isNew;
	return modh_dispatch(SMS_EV_FILE_STARTING, &ev, sizeof ev);
}

void episodeSelect(int area, int* offered, int* first, int maxOffered)
{
	if (!modh_wants(SMS_EV_EPISODE_SELECT))
		return;
	SmsEvEpisodeSelect ev;
	ev.area        = area;
	ev.offered     = *offered;
	ev.first       = *first;
	ev.max_offered = maxOffered;
	modh_dispatch(SMS_EV_EPISODE_SELECT, &ev, sizeof ev);
	if (maxOffered > 0 && ev.offered >= 1 && ev.offered <= maxOffered)
		*offered = ev.offered;
	// the cursor on an episode offered: the mod's, else the game's as near
	if (ev.first >= 0 && ev.first < *offered)
		*first = ev.first;
	else if (*first >= *offered)
		*first = *offered - 1;
}

// SMS_SHINE_TAKE_QUIET: TShine::touchPlayer kills it instead of the Shine Get
int shineTouch(void* m, void* p)
{
	if (!p || m != (void*)mario() || !modh_wants(SMS_EV_SHINE_TOUCH))
		return PORT_SHINE_TOUCH_GET;
	TShine* sh = (TShine*)(THitActor*)p;
	SmsEvShineTouch ev;
	ev.object = obj(sh);
	ev.shine  = (int)sh->getEventId();
	ev.had    = TFlagManager::getInstance()->getShineFlag((u8)ev.shine) ? 1 : 0;
	vecOf(&ev.position, sh->mPosition);
	ev.take = SMS_SHINE_TAKE_GET;
	if (modh_dispatch(SMS_EV_SHINE_TOUCH, &ev, sizeof ev))
		return PORT_SHINE_TOUCH_IGNORE;
	return ev.take == SMS_SHINE_TAKE_QUIET ? PORT_SHINE_TOUCH_QUIET : PORT_SHINE_TOUCH_GET;
}

void fileMenu(int file, int isEmpty, int open, int item)
{
	if (!modh_wants(SMS_EV_FILE_MENU))
		return;
	SmsEvFileMenu ev;
	ev.file     = file;
	ev.is_empty = isEmpty;
	ev.open     = open;
	ev.item     = item;
	modh_dispatch(SMS_EV_FILE_MENU, &ev, sizeof ev);
}

int nozzleFire(void* m, int nozzle, int how)
{
	if (!m || m != (void*)gpMarioOriginal || !modh_wants(SMS_EV_NOZZLE_FIRE))
		return 0;
	SmsEvNozzleFire ev;
	ev.nozzle = nozzle;
	ev.how    = how;
	return modh_dispatch(SMS_EV_NOZZLE_FIRE, &ev, sizeof ev);
}

// A model file of a mod's (SMS_EV_SHINE_SETUP's, SMS_EV_ITEM_SETUP's), loaded
// into an object's model data keeper under its path, once a stage (the keeper
// and the file's bytes live in the stage's heap, as the stage's own models):
// the name the keeper has it by, or null when it can't be loaded.
const char* keepModelFile(void* k, const char* path, const char* event)
{
	TModelDataKeeper* keeper = ((TMActorKeeper*)k)->getModelDataKeeper();
	if (!keeper)
		return 0;
	if (keeper->getIndex(path) >= 0)
		return path;
	FILE* f = fopen(path, "rb");
	if (!f) {
		fprintf(stderr, "[mods] %s: no model %s\n", event, path);
		return 0;
	}
	fseek(f, 0, SEEK_END);
	const long size = ftell(f);
	fseek(f, 0, SEEK_SET);
	u8* data = size > 32 && size < (16 << 20) ? new (0x20) u8[size] : 0;
	const bool read = data && fread(data, 1, (size_t)size, f) == (size_t)size;
	fclose(f);
	if (!read || memcmp(data, "J3D2bmd", 7) != 0) {
		fprintf(stderr, "[mods] %s: %s is not a model (.bmd)\n", event, path);
		return 0;
	}
	port_res_to_native_named(data, (u32)size, path);
	J3DModelData* model = J3DModelLoaderDataBase::load(data, ((TMActorKeeper*)k)->getModelLoaderFlags());
	if (!model)
		return 0;
	const size_t n = strlen(path) + 1;
	char* name     = new char[n];
	memcpy(name, path, n);
	TModelDataNode* node = &keeper->mHead;
	while (node->getNext())
		node = node->getNext();
	node->registerDataAndJoinNewNode(new SDLModelData(model), name);
	return name;
}

// A Shine's model from a mod's file (SMS_EV_SHINE_SETUP).
const char* shineModel(void* p, void* k, int collected)
{
	if (!p || !k || !modh_wants(SMS_EV_SHINE_SETUP))
		return 0;
	TShine* sh = (TShine*)p;
	SmsEvShineSetup ev;
	ev.object    = obj(sh);
	ev.shine     = sh->getEventId() < 120 ? (int)sh->getEventId() : -1;
	ev.collected = collected;
	ev.model     = 0;
	modh_dispatch(SMS_EV_SHINE_SETUP, &ev, sizeof ev);
	if (!ev.model || !ev.model[0])
		return 0;
	return keepModelFile(k, ev.model, "SMS_EV_SHINE_SETUP");
}

// The models SmsEvItemSetup.game_model names (SMS_GAME_MODEL_*), files of the
// stage's map objects' folder. The Shine's has three joints: it shows on a coin
// since a model of several joints is placed whole (patch zzzzz-ext-36).
const char* const kGameModels[] = {0, "coin.bmd", "coin_red.bmd", "coin_blue.bmd", "shine.bmd"};

// A coin makes its model (SMS_EV_ITEM_SETUP): one of a mod's files, another
// coin's, or its own. A blue coin's number and flag as TCoinBlue::load reads
// its flag (TFlagManager::getBlueCoinFlag).
const char* objectModel(void* p, void* k, const char* name)
{
	if (!p || !k || !name || !modh_wants(SMS_EV_ITEM_SETUP))
		return 0;
	TCoin* coin = dynamic_cast<TCoin*>((TMapObjBase*)p);
	if (!coin)
		return 0;
	TCoinBlue* blue = dynamic_cast<TCoinBlue*>(coin);
	SmsEvItemSetup ev;
	memset(&ev, 0, sizeof ev);
	ev.object     = obj(coin);
	ev.kind       = blue ? SMS_ITEM_BLUE_COIN : dynamic_cast<TCoinRed*>(coin) ? SMS_ITEM_RED_COIN : SMS_ITEM_COIN;
	// its actor type is set after it has made its model: its map object data's
	ev.actor_type = coin->getMapObjData() ? coin->getMapObjData()->unk4 : coin->getActorType();
	ev.id         = -1;
	if (blue) {
		const u32 id   = port_ext_coin_event_id >= 0 ? (u32)port_ext_coin_event_id : blue->getEventId();
		ev.id          = id < 50 ? (int)id : 0;
		const u8 area  = gpMarDirector ? gpMarDirector->getCurrentMap() : gpApplication.mCurrArea.unk0;
		u8 world       = SMS_getShineStage(area);
		if (world == 0 || world >= 10)
			world = 1;
		ev.flag = 0x10078 + (world - 1) * 50 + ev.id;
	}
	setVec(&ev.position, coin->mPosition.x, coin->mPosition.y, coin->mPosition.z);
	modh_dispatch(SMS_EV_ITEM_SETUP, &ev, sizeof ev);
	if (ev.model && ev.model[0])
		if (const char* mine = keepModelFile(k, ev.model, "SMS_EV_ITEM_SETUP"))
			return mine;
	if (ev.game_model <= SMS_GAME_MODEL_NONE || ev.game_model > SMS_GAME_MODEL_SHINE)
		return 0;
	const char* file = kGameModels[ev.game_model];
	if (!strcmp(file, name))
		return 0;
	TModelDataKeeper* keeper = ((TMActorKeeper*)k)->getModelDataKeeper();
	if (!keeper)
		return 0;
	if (keeper->getIndex(file) >= 0)
		return file;
	char path[128];
	snprintf(path, sizeof path, "%s/%s", keeper->getFolder(), file);
	if (!JKRGetResource(path)) {
		fprintf(stderr, "[mods] SMS_EV_ITEM_SETUP: this stage has no %s; the coin keeps its own\n", path);
		return 0;
	}
	return file;
}

void yoshiEgg(int kind, void* egg, int* present)
{
	if (!modh_wants(SMS_EV_YOSHI_EGG))
		return;
	SmsEvYoshiEgg ev;
	ev.kind    = kind;
	ev.present = *present ? 1 : 0;
	ev.object  = egg ? obj((TEggYoshi*)egg) : 0;
	modh_dispatch(SMS_EV_YOSHI_EGG, &ev, sizeof ev);
	*present = ev.present ? 1 : 0;
}

int worldArea(int shineStage); // below, with the worlds

void episodeShine(int shineStage, int episode, int* shine)
{
	if (!modh_wants(SMS_EV_EPISODE_SHINE))
		return;
	SmsEvEpisodeShine ev;
	ev.area    = worldArea(shineStage);
	ev.episode = episode;
	ev.shine   = *shine;
	modh_dispatch(SMS_EV_EPISODE_SHINE, &ev, sizeof ev);
	if (ev.shine >= -1 && ev.shine < 120)
		*shine = ev.shine;
}

const char* episodeName(int shineStage, int episode); // below, with the worlds

void timer(int what, int time)
{
	SmsEvTimer ev;
	ev.what = what == PORT_TIMER_START ? SMS_TIMER_STARTED : what == PORT_TIMER_STOP ? SMS_TIMER_STOPPED : SMS_TIMER_OUT;
	ev.time = time;
	modh_dispatch(SMS_EV_TIMER, &ev, sizeof ev);
}

void scriptCall(const char* name, void* owner, int argc)
{
	if (!modh_wants(SMS_EV_SCRIPT_CALL))
		return;
	SmsEvScriptCall ev;
	ev.name  = name ? name : "";
	ev.owner = owner ? obj((JDrama::TNameRef*)owner) : 0;
	ev.argc  = argc;
	modh_dispatch(SMS_EV_SCRIPT_CALL, &ev, sizeof ev);
}

void mapEvent(void* event)
{
	SmsEvObject ev;
	ev.object = event ? obj((JDrama::TNameRef*)event) : 0;
	modh_dispatch(SMS_EV_MAP_EVENT, &ev, sizeof ev);
}

int savePrompt(int kind)
{
	SmsEvSavePrompt ev;
	ev.kind = kind;
	return modh_dispatch(SMS_EV_SAVE_PROMPT, &ev, sizeof ev);
}

// Filled by name, so a hook added to PortExtension anywhere (main's
// particleEmit, before the mod API's) never shifts these into the wrong places.
PortExtension s_extension;

struct Register {
	Register()
	{
		memset(&s_extension, 0, sizeof s_extension);
		PortExtension& e      = s_extension;
		e.name                = "modapi";
		e.frame               = frame;
		e.afterMovement       = afterMovement;
		e.stageSetup          = stageSetup;
		e.allowNextStage      = allowNextStage;
		e.moveStage           = moveStage;
		e.chooseNextStage     = chooseNextStage;
		e.chooseStageLoad     = chooseStageLoad;
		e.missNextArea        = missNextArea;
		e.takeGameOver        = takeGameOver;
		e.keepCoinsOnMiss     = keepCoinsOnMiss;
		e.afterFileSelect     = afterFileSelect;
		e.itemTaken           = itemTaken;
		e.allowSaveStates     = allowSaveStates;
		e.saveStatesOffReason = saveStatesOffReason;
		e.hidePlayerModel     = hidePlayerModel;
		e.padRead             = padRead;
		e.demoCamera          = demoCamera;
		e.pollutionClean      = pollutionClean;
		e.objectMove          = objectMove;
		e.objectHit           = objectHit;
		e.camera              = camera;
		e.playerStatus        = playerStatus;
		e.playerDamage        = playerDamage;
		e.playerNozzle        = playerNozzle;
		e.shineCollected      = shineCollected;
		e.playerStatusChanged = playerStatusChanged;
		e.playerHeal          = playerHeal;
		e.playerDeath         = playerDeath;
		e.playerSpawn         = playerSpawn;
		e.playerMessage       = playerMessage;
		e.playerMount         = playerMount;
		e.playerWater         = playerWater;
		e.yoshi               = yoshi;
		e.actorSpawn          = actorSpawn;
		e.objectHitDone       = objectHitDone;
		e.actorDeath          = actorDeath;
		e.shine               = shine;
		e.flagChange          = flagChange;
		e.sound               = sound;
		e.music               = music;
		e.talk                = talk;
		e.demoCameraEnd       = demoCameraEnd;
		e.gameSaved           = gameSaved;
		e.timer               = timer;
		e.scriptCall          = scriptCall;
		e.mapEvent            = mapEvent;
		e.savePrompt          = savePrompt;
		e.objectStomp         = objectStomp;
		e.saveFile            = saveFile;
		e.nozzleFire          = nozzleFire;
		e.shineModel          = shineModel;
		e.yoshiEgg            = yoshiEgg;
		e.episodeShine        = episodeShine;
		e.episodeName         = episodeName;
		e.fileStarting        = fileStarting;
		e.fileMenu            = fileMenu;
		e.episodeSelect       = episodeSelect;
		e.shineTouch          = shineTouch;
		e.objectModel         = objectModel;
		e.playerAim           = playerAim;
		e.playerGroundTilt    = playerGroundTilt;
		e.hiddenPlayerParts   = hiddenPlayerParts;
		port_ext_register(&s_extension);
	}
} s_register;

} // namespace

// ------------------------------------------------------------------ reads and writes

// A world's episode select while it is up (TSelectDir, the app state the
// decomp calls APP_STATE_TITLE): its world and the episode its cursor is on,
// once TSelectMenu::initData has run (unk38); -1 otherwise.
static void selectCursor(int* area, int* episode)
{
	*area = *episode = -1;
	if (gpApplication.mAppState != TApplication::APP_STATE_TITLE)
		return;
	TSelectDir* dir = (TSelectDir*)gpApplication.mDirector;
	TSelectMenu* menu = dir && dir->unk38 ? dir->getSelectMenu() : 0;
	if (!menu || menu->mSelectedShine >= 8)
		return;
	*area    = menu->mStage;
	*episode = menu->mSelectedShine;
}

extern "C" void modg_state(SmsGameState* out)
{
	SmsGameState s;
	memset(&s, 0, sizeof s);
	s.size             = sizeof s;
	s.mode             = gameMode();
	s.stage_ready      = s_stageReady && gpMarioOriginal;
	s.area             = s.stage_ready ? gpApplication.mCurrArea.unk0 : -1;
	s.episode          = s.stage_ready ? gpApplication.mCurrArea.unk1 : -1;
	s.tick             = s_tick;
	s.ticks_per_second = port_active_frame_rate > 0 ? port_active_frame_rate : 30;
	s.save_file        = gpApplication.mSaveFile;
	s.paused           = paused() ? 1 : 0;
	selectCursor(&s.select_area, &s.select_episode);
	// the host half fills in frame and eclipse
	const uint32_t n = out->size && out->size < sizeof s ? out->size : (uint32_t)sizeof s;
	memcpy(out, &s, n);
	out->size = n;
}

extern "C" int32_t modg_flag_get(uint32_t id) { return TFlagManager::getInstance()->getFlag(id); }

// A mod that sets the save file's flags or warps the player: play after it doesn't earn achievements (ext/achievements).
extern "C" int port_play_unchecked;

extern "C" void modg_flag_set(uint32_t id, int32_t value)
{
	++port_play_unchecked;
	TFlagManager::getInstance()->setFlag(id, value);
}

extern "C" int modg_warp(int area, int episode)
{
	if (!s_stageReady || !gpMarDirector || area < 0 || area > 254 || episode < 0 || episode > 255)
		return 0;
	s_warpAsked = true;
	++port_play_unchecked;
	gpMarDirector->setNextStage((u16)(((area + 1) << 8) | episode), 0);
	return 1;
}

// The stage's cube sets (SmsCubeSet's order).
static TCubeManagerBase* cubeSet(int set)
{
	if (!s_stageReady)
		return nullptr;
	switch (set) {
	case 0: return gpCubeCamera;
	case 1: return gpCubeArea;
	case 2: return gpCubeFastA;
	case 3: return gpCubeFastB;
	case 4: return gpCubeFastC;
	case 5: return gpCubeMirror;
	case 6: return gpCubeWire;
	case 7: return gpCubeStream;
	case 8: return gpCubeShadow;
	case 9: return gpCubeSoundChange;
	case 10: return gpCubeSoundEffect;
	default: return nullptr;
	}
}

extern "C" int modg_cube_count(int set)
{
	TCubeManagerBase* c = cubeSet(set);
	return c ? (int)c->unk10 : 0;
}

extern "C" int modg_in_cube(int set, int index, float x, float y, float z)
{
	TCubeManagerBase* c = cubeSet(set);
	if (!c || index < 0 || index >= (int)c->unk10)
		return -1;
	Vec v = {x, y, z};
	return c->isInCube(v, index) ? 1 : 0;
}

extern "C" SmsObject modg_find_object(const char* name)
{
	if (!name || !s_stageReady || !JDrama::TNameRefGen::getInstance() || !JDrama::TNameRefGen::getInstance()->getRootNameRef())
		return 0;
	return obj(JDrama::TNameRefGen::getInstance()->getRootNameRef()->search(name));
}

extern "C" const char* modg_object_name(SmsObject o)
{
	return o && ref(o)->getName() ? ref(o)->getName() : "";
}

extern "C" int modg_object_position(SmsObject o, SmsVec3* out)
{
	JDrama::TPlacement* p = o ? dynamic_cast<JDrama::TPlacement*>(ref(o)) : 0;
	if (!p || !out)
		return 0;
	setVec(out, p->mPosition.x, p->mPosition.y, p->mPosition.z);
	return 1;
}

extern "C" uint32_t modg_object_type(SmsObject o)
{
	THitActor* h = o ? dynamic_cast<THitActor*>(ref(o)) : 0;
	return h ? h->getActorType() : 0;
}

extern "C" int modg_object_health(SmsObject o, int* max)
{
	TSpineEnemy* e = o ? dynamic_cast<TSpineEnemy*>(ref(o)) : 0;
	if (!e)
		return -1;
	if (max)
		*max = e->getSaveParam() ? (int)e->getSaveParam()->mSLHitPointMax.get() : e->getHitPoints();
	return e->getHitPoints();
}

// The HUD's parts mods hide (game->set_hud_hidden: every mod's ORed by the
// host half): the game leaves them out of the HUD's draw (port_hud_draw).
extern "C" void modg_set_hud_hidden(uint32_t mask)
{
	port_hud_set_hidden(PORT_HUD_BY_MODS, mask);
}

extern "C" uint32_t modg_hud_hidden(void)
{
	return port_hud_hidden();
}

// An object's model, or null: an actor's that has made it (a coin has none yet
// at SMS_EV_ITEM_SETUP; TLiveActor::getModel reads it through the MActor).
static J3DModel* objectModelOf(SmsObject o)
{
	JDrama::TNameRef* r = o ? ref(o) : 0;
	TLiveActor* a       = r ? dynamic_cast<TLiveActor*>(r) : 0;
	return a && a->getMActor() ? a->getMActor()->getModel() : 0;
}

// One colour of every material of an object's model (game->object_set_color).
extern "C" int modg_object_set_color(SmsObject o, int which, SmsColor c)
{
	J3DModel* model = objectModelOf(o);
	if (!model || !model->getModelData() || which < SMS_COLOR_MATERIAL || which > SMS_COLOR_TEV2)
		return 0;
	J3DModelData* data = model->getModelData();
	GXColor gx         = {(u8)(c >> 24), (u8)(c >> 16), (u8)(c >> 8), (u8)c};
	GXColorS10 tevColor = {gx.r, gx.g, gx.b, gx.a};
	J3DGXColorS10 tev(tevColor);
	for (u16 i = 0; i < data->getMaterialNum(); i++) {
		J3DMaterial* m = data->getMaterialNodePointer(i);
		if (!m)
			continue;
		if (which == SMS_COLOR_MATERIAL) {
			if (m->getColorBlock())
				m->getColorBlock()->setMatColor(0, J3DGXColor(gx));
		} else {
			m->setTevColor((u32)(which - SMS_COLOR_TEV0), &tev);
		}
	}
	return 1;
}

// One object drawn in a colour of its own (game->object_set_tint): its
// J3DModel's shape packets, which its model data shares with no one.
static int tintModel(J3DModel* model, SmsColor c, int cover = 0)
{
	if (!model || !model->getModelData() || !model->getShapePacketArray())
		return 0;
	port_ext_set_model_tint_cover(model, model->getShapePacketArray(),
	                              (unsigned)(model->getModelData()->getShapeNum() * sizeof(J3DShapePacket)), c, cover);
	return 1;
}

// Tints asked for an actor that has no model yet (a coin at SMS_EV_ITEM_SETUP):
// kept, and given to its model once it has made it (the stage's setup, the
// next frame), until the stage changes. The stage's actors stay till then.
namespace {
struct PendingTint {
	TLiveActor* actor;
	SmsColor color;
};
const int kMaxPendingTints = 256;
PendingTint s_pendingTints[kMaxPendingTints];
int s_pendingTintCount;
} // namespace

static void applyPendingTints()
{
	int kept = 0;
	for (int i = 0; i < s_pendingTintCount; i++) {
		const PendingTint& t = s_pendingTints[i];
		if (t.actor->getMActor())
			tintModel(t.actor->getMActor()->getModel(), t.color);
		else
			s_pendingTints[kept++] = t;
	}
	s_pendingTintCount = kept;
}

static void clearPendingTints() { s_pendingTintCount = 0; }

static int setTint(SmsObject o, SmsColor c, int cover)
{
	JDrama::TNameRef* r = o ? ref(o) : 0;
	// Mario (or another TMario: Shadow Mario, Il Piantissimo): his body's model and his hands' (each kept
	// tinted, the ones not in his hands now too)
	if (TMario* m = r ? dynamic_cast<TMario*>(r) : 0) {
		int done = m->mModel ? tintModel(m->mModel->getModel(), c, cover) : 0;
		for (int i = 0; i < 2; i++)
			for (int j = 0; j < 2; j++)
				if (m->mHandModels[i][j])
					tintModel(m->mHandModels[i][j], c, cover);
		if (m->mRHand4ndModel)
			tintModel(m->mRHand4ndModel, c, cover);
		if (TMarioCap* cap = m->mCap) { // his head's models: the cap, his hair (on and off)
			if (cap->unkC)
				tintModel(cap->unkC, c, cover);
			for (int i = 0; i < 4; i++)
				if (cap->unk10[i] && cap->unk10[i] != cap->unkC)
					tintModel(cap->unk10[i], c, cover);
		}
		return done;
	}
	TLiveActor* a       = r ? dynamic_cast<TLiveActor*>(r) : 0;
	if (!a)
		return 0;
	if (a->getMActor())
		return tintModel(a->getMActor()->getModel(), c, cover);
	for (int i = 0; i < s_pendingTintCount; i++)
		if (s_pendingTints[i].actor == a) {
			s_pendingTints[i].color = c; // 0 too: it then takes none
			return 1;
		}
	if (!(c & 0xFF) || s_pendingTintCount >= kMaxPendingTints)
		return (c & 0xFF) ? 0 : 1;
	s_pendingTints[s_pendingTintCount].actor = a;
	s_pendingTints[s_pendingTintCount].color = c;
	s_pendingTintCount++;
	return 1;
}

extern "C" int modg_object_set_tint(SmsObject o, SmsColor c) { return setTint(o, c, 0); }

// A coat (game->object_set_coat): the tint over its light parts too
extern "C" int modg_object_set_coat(SmsObject o, SmsColor c) { return setTint(o, c, 1); }

// One actor's model drawn see-through (actor->set_model_alpha), with its tint if it has one: like the tint,
// on its J3DModel's shape packets, kept till set back to 1 or the stage changes
extern "C" int modg_actor_set_model_alpha(SmsObject o, float alpha)
{
	JDrama::TNameRef* r = o ? ref(o) : 0;
	TLiveActor* a       = r ? dynamic_cast<TLiveActor*>(r) : 0;
	J3DModel* model     = a && a->getMActor() ? a->getMActor()->getModel() : 0;
	if (!model || !model->getModelData() || !model->getShapePacketArray())
		return 0;
	port_ext_set_model_alpha(model, model->getShapePacketArray(),
	                         (unsigned)(model->getModelData()->getShapeNum() * sizeof(J3DShapePacket)), alpha);
	return 1;
}

// One actor's model cut by a plane, its halves each moved (actor->set_cut); NULL whole again
extern "C" int modg_actor_set_cut(SmsObject o, const SmsCut* cut)
{
	JDrama::TNameRef* r = o ? ref(o) : 0;
	TLiveActor* a       = r ? dynamic_cast<TLiveActor*>(r) : 0;
	J3DModel* model     = a && a->getMActor() ? a->getMActor()->getModel() : 0;
	if (!model || !model->getModelData() || !model->getShapePacketArray())
		return 0;
	const unsigned bytes = (unsigned)(model->getModelData()->getShapeNum() * sizeof(J3DShapePacket));
	if (!cut) {
		port_ext_set_model_cut(model, model->getShapePacketArray(), bytes, 0, 0, 0, 0, 0);
		return 1;
	}
	const float l = cut->normal.x * cut->normal.x + cut->normal.y * cut->normal.y + cut->normal.z * cut->normal.z;
	if (!(l > 1e-6f))
		return 0;
	const float k = 1.0f / sqrtf(l), n[3] = {cut->normal.x * k, cut->normal.y * k, cut->normal.z * k};
	port_ext_set_model_cut(model, model->getShapePacketArray(), bytes, &cut->at.x, n, &cut->above[0][0], &cut->below[0][0],
	                       cut->inside);
	return 1;
}

// One actor's model with a bite taken out of it (actor->set_bite); NULL whole again
extern "C" int modg_actor_set_bite(SmsObject o, const SmsBite* bite)
{
	JDrama::TNameRef* r = o ? ref(o) : 0;
	TLiveActor* a       = r ? dynamic_cast<TLiveActor*>(r) : 0;
	J3DModel* model     = a && a->getMActor() ? a->getMActor()->getModel() : 0;
	if (!model || !model->getModelData() || !model->getShapePacketArray())
		return 0;
	const unsigned bytes = (unsigned)(model->getModelData()->getShapeNum() * sizeof(J3DShapePacket));
	if (!bite) {
		port_ext_set_model_bite(model, model->getShapePacketArray(), bytes, 0, 0, 0, 0, 0, 0, 0);
		return 1;
	}
	if (!(bite->rough > 0.0f))
		return 0;
	float balls[16];
	for (int i = 0; i < 4; i++) {
		balls[i * 4]     = bite->at[i].x;
		balls[i * 4 + 1] = bite->at[i].y;
		balls[i * 4 + 2] = bite->at[i].z;
		balls[i * 4 + 3] = bite->radius[i];
	}
	const float body[6] = {bite->body.x, bite->body.y, bite->body.z, bite->reach.x, bite->reach.y, bite->reach.z};
	port_ext_set_model_bite(model, model->getShapePacketArray(), bytes, &bite->frame[0][0], balls, body, bite->rough,
	                        bite->thick, bite->loose, bite->inside);
	return 1;
}

// The box a joint's own part of an actor's model fills, in the joint's frame, and that frame as it is posed
extern "C" int modg_actor_joint_box(SmsObject o, int joint, float frame[3][4], SmsVec3* low, SmsVec3* high)
{
	JDrama::TNameRef* r = o ? ref(o) : 0;
	TLiveActor* a       = r ? dynamic_cast<TLiveActor*>(r) : 0;
	J3DModel* model     = a && a->getMActor() ? a->getMActor()->getModel() : 0;
	J3DModelData* data  = model ? model->getModelData() : 0;
	if (!data || joint < 0 || joint >= (int)data->getJointNum() || !frame || !low || !high)
		return 0;
	J3DJoint* j = data->getJointNodePointer((u16)joint);
	if (!j)
		return 0;
	MtxPtr m = model->getAnmMtx(joint);
	for (int y = 0; y < 3; y++)
		for (int x = 0; x < 4; x++)
			frame[y][x] = m[y][x];
	const Vec &lo = j->getMin(), &hi = j->getMax();
	low->x = lo.x, low->y = lo.y, low->z = lo.z;
	high->x = hi.x, high->y = hi.y, high->z = hi.z;
	return lo.x < hi.x || lo.y < hi.y || lo.z < hi.z ? 1 : 0;
}

extern "C" void modg_game_code(char* out)
{
	const DVDDiskID* id = DVDGetCurrentDiskID();
	if (id && id->gameName[0]) {
		memcpy(out, id->gameName, 4);
		memcpy(out + 4, id->company, 2);
	} else {
		memcpy(out, "GMSE01", 6);
	}
	out[6] = 0;
}

extern "C" int modg_object_set_position(SmsObject o, const SmsVec3* pos)
{
	JDrama::TPlacement* p = o ? dynamic_cast<JDrama::TPlacement*>(ref(o)) : 0;
	if (!p || !pos)
		return 0;
	p->mPosition.set(pos->x, pos->y, pos->z);
	return 1;
}

extern "C" int modg_player_get(SmsPlayer* out)
{
	SmsPlayer s;
	memset(&s, 0, sizeof s);
	s.size   = sizeof s;
	TMario* m = mario();
	if (m) {
		s.valid = 1;
		setVec(&s.position, m->mPosition.x, m->mPosition.y, m->mPosition.z);
		setVec(&s.velocity, m->mVel.x, m->mVel.y, m->mVel.z);
		s.forward_speed = m->mForwardVel;
		s.face_angle[0] = m->mFaceAngle.x;
		s.face_angle[1] = m->mFaceAngle.y;
		s.face_angle[2] = m->mFaceAngle.z;
		s.yaw           = (float)m->mFaceAngle.y * (360.0f / 65536.0f);
		s.health        = m->getHealth();
		s.max_health    = m->mDeParams.mHPMax.get();
		s.has_fludd     = m->checkFlag(MARIO_FLAG_HAS_FLUDD) ? 1 : 0;
		if (m->mWaterGun) {
			s.water     = m->mWaterGun->getCurrentWater();
			s.max_water = m->mWaterGun->getMaxWater();
			s.nozzle    = m->mWaterGun->mSecondNozzle;
			s.current_nozzle = m->mWaterGun->getCurrentNozzleIndex();
		}
		s.status       = m->mStatus;
		s.status_timer = m->mStatusTimer;
		s.on_ground    = (m->mStatus & MARIO_STATUS_FLAG_JUMPING) || (m->mStatus & MARIO_STATUS_FLAG_SWIMMING) ? 0 : 1;
		s.in_water     = m->checkFlag(MARIO_FLAG_IN_ANY_WATER) || (m->mStatus & MARIO_STATUS_FLAG_SWIMMING) ? 1 : 0;
		s.on_yoshi     = m->onYoshi() ? 1 : 0;
		setVec(&s.floor, m->mFloorPosition.x, m->mFloorPosition.y, m->mFloorPosition.z);
		s.object = obj(m);
		s.shirt  = m->checkFlag(MARIO_FLAG_HAS_SHIRT) ? 1 : 0;
		if (m->mCap) {
			s.sunglasses = m->mCap->isModelActive(TMarioCap::E_CAP_MODEL_SUNGLASSES) ? 1 : 0;
			s.helmet     = m->mCap->isModelActive(TMarioCap::E_CAP_MODEL_HELMET) ? 1 : 0;
		}
		s.gravity        = m->mJumpParams.mGravity.get();
		s.intended_yaw   = (float)m->mIntendedYaw * (360.0f / 65536.0f);
		s.intended_speed = m->mIntendedMag / 32.0f > 1.0f ? 1.0f : m->mIntendedMag / 32.0f;
		s.invincible     = m->isInvincible() ? 1 : 0;
	}
	const uint32_t n = out->size && out->size < sizeof s ? out->size : (uint32_t)sizeof s;
	memcpy(out, &s, n);
	out->size = n;
	return s.valid;
}

extern "C" int modg_player_set_fall_start(float y)
{
	TMario* m = mario();
	if (!m)
		return 0;
	m->unk104 = y; // (where the game counts his fall from: a landing below it stuns)
	return 1;
}

extern "C" int modg_player_burn(void)
{
	TMario* m = mario();
	if (!m)
		return 0;
	const u32 before = m->mStatus;
	m->checkGraffitoFire(); // as the game's fire goop: burning, a point of health
	return m->mStatus == MARIO_STATUS_FIRE_DOWN && before != MARIO_STATUS_FIRE_DOWN;
}

extern "C" int modg_player_hurt(int points)
{
	TMario* m = mario();
	if (!m || points <= 0)
		return 0;
	if (m->getHealth() <= 0)
		return 1;
	m->decHP(points); // the game's own damage, so 0 health loses a life
	return 1;
}

extern "C" int modg_player_set_position(const SmsVec3* pos)
{
	TMario* m = mario();
	if (!m || !pos)
		return 0;
	m->mPosition.set(pos->x, pos->y, pos->z);
	return 1;
}

extern "C" int modg_player_set_velocity(const SmsVec3* vel)
{
	TMario* m = mario();
	if (!m || !vel)
		return 0;
	m->mVel.set(vel->x, vel->y, vel->z);
	return 1;
}

// player->set_slide_velocity: the game's own slide (doSliding/slideProcess move him by mSlideVelX/Z and stop the slide on
// flat ground once it has died away; mVel and mForwardVel follow it there)
extern "C" int modg_player_set_slide_velocity(const SmsVec3* vel)
{
	TMario* m = mario();
	if (!m || !vel)
		return 0;
	m->mSlideVelX = vel->x;
	m->mSlideVelZ = vel->z;
	m->mVel.x     = vel->x;
	m->mVel.z     = vel->z;
	m->mForwardVel = sqrtf(vel->x * vel->x + vel->z * vel->z);
	return 1;
}

extern "C" int modg_player_set_forward_speed(float speed)
{
	TMario* m = mario();
	if (!m)
		return 0;
	m->mForwardVel = speed;
	return 1;
}

extern "C" int modg_player_set_health(int health)
{
	TMario* m = mario();
	if (!m)
		return 0;
	const int max = m->mDeParams.mHPMax.get();
	m->mHealth    = (s16)(health < 0 ? 0 : health > max ? max : health);
	return 1;
}

extern "C" int modg_player_set_water(int water)
{
	TMario* m = mario();
	if (!m || !m->mWaterGun)
		return 0;
	const int max                  = m->mWaterGun->getMaxWater();
	m->mWaterGun->mCurrentWater = water < 0 ? 0 : water > max ? max : water;
	return 1;
}

extern "C" int modg_player_set_status(uint32_t status, uint32_t arg)
{
	TMario* m = mario();
	return m ? m->changePlayerStatus(status, arg, false) != 0 : 0;
}

extern "C" int modg_player_set_nozzle(int nozzle, int animate)
{
	TMario* m = mario();
	// a nozzle FLUDD has (0 to 5), but Yoshi's: that one comes with him
	if (!m || !m->mWaterGun || !m->checkFlag(MARIO_FLAG_HAS_FLUDD) || m->onYoshi() || nozzle < TWaterGun::Spray
	    || nozzle > TWaterGun::Turbo || nozzle == TWaterGun::Yoshi)
		return 0;
	m->mWaterGun->changeNozzle((TWaterGun::TNozzleType)nozzle, animate != 0); // SMS_EV_PLAYER_NOZZLE may refuse it
	return m->mWaterGun->getCurrentNozzleIndex() == nozzle;
}

extern "C" int modg_player_set_fludd(int has)
{
	TMario* m = mario();
	if (!m)
		return 0;
	if (has)
		m->onFlag(MARIO_FLAG_HAS_FLUDD);
	else
		m->offFlag(MARIO_FLAG_HAS_FLUDD);
	return 1;
}

// player->set_yaw (API 1.5 beta 8): his facing and his model's, at once, so
// FLUDD sprays that way (a first-person camera's aim).
extern "C" int modg_player_set_yaw(float degrees)
{
	TMario* m = mario();
	if (!m)
		return 0;
	const s16 a       = (s16)(int)(degrees * (65536.0f / 360.0f));
	m->mFaceAngle.y   = a;
	m->mModelFaceAngle = a;
	return 1;
}

// player->set_aim (API 1.5 beta 8): his body and FLUDD face this way after
// each tick's control (playerAim), whichever way he moves.
extern "C" int modg_player_set_aim(int on, float yaw, float pitch)
{
	const int i = PortPlayerNow();
	s_aimOn[i]  = on != 0;
	s_aim[i]    = (s16)(int)(yaw * (65536.0f / 360.0f));
	// FLUDD's gun angle: negative tilts it up; within straight up and down
	pitch        = pitch > 89.0f ? 89.0f : pitch < -89.0f ? -89.0f : pitch;
	s_aimTilt[i] = (s16)(int)(-pitch * (65536.0f / 360.0f));
	if (!s_aimOn[i]) {
		if (TMario* m = mario())
			m->mModelFaceAngle = m->mFaceAngle.y; // facing the way he moves again
	}
	return mario() ? 1 : 0;
}

// player->set_ground_tilt: he is drawn laid along the ground, as in the game's own slides
extern "C" int modg_player_set_ground_tilt(int on)
{
	s_groundTilt[PortPlayerNow()] = on != 0;
	return mario() ? 1 : 0;
}

// game->fludd_says: the HUD's FLUDD balloon (TGCConsole2's, as startAppearBalloon opens it for the game's
// own hints) with a mod's text in place of a message's. The balloon's update reads the text from unk3D4
// two letters a tick, so it stays in s_fluddText while it is up; a mod's next text while it is up is written
// over it at once (no closing and opening between: a count of 3, 2, 1). Its priority (unk3F0) is the lowest, so a
// game message wanting the balloon closes it and comes up after (startAppearBalloon's queue, unk3F4).
static char s_fluddText[0x400];
extern "C" int modg_fludd_says(const char* text, float seconds)
{
	TMarDirector* d = s_stageReady ? gpMarDirector : 0;
	TGCConsole2* c  = d ? d->getConsole() : 0;
	if (!c || !text || !c->unk3B0 || !c->unk3B4 || !c->unk3B8 || !c->unk3D4 || !c->unk3D8 || !c->unk3DC
	    || d->mState == TMarDirector::STATE_UNK5)
		return 0;
	// a mod's text up already (appearing, being written or shown, not closing): the new one written over it at once
	const bool over = c->unk10 >= 1 && c->unk10 <= 3 && c->unk3E0 == 0xFFFFFFFE && c->unk3F4 == 0xFFFFFFFF;
	if (c->unk10 != 0 && !over)
		return 0;
	memset(s_fluddText, 0, sizeof s_fluddText);
	size_t n = 0;
	for (const char* q = text; *q && n < sizeof s_fluddText - 2; q++) {
		const unsigned char ch = (unsigned char)*q;
		if (ch == '\n' || (ch >= 0x20 && ch < 0x7F && ch != '@' && ch != '#' && ch != '%' && ch != '$' && ch != '+'
		                    && ch != '<' && ch != '>')) // (the balloon colours a word after those)
			s_fluddText[n++] = (char)ch;
	}
	if (over) {
		memset(c->unk3B4->getStringPtr(), 0, 0x400);
		memset(c->unk3B8->getStringPtr(), 0, 0x400);
		((JSUMemoryOutputStream*)c->unk3D8)->setBuffer(c->unk3B4->getStringPtr(), 0x400);
		((JSUMemoryOutputStream*)c->unk3DC)->setBuffer(c->unk3B8->getStringPtr(), 0x400);
		((JSUMemoryInputStream*)c->unk3D4)->setBuffer(s_fluddText, 0x400);
		int frames = seconds > 0 ? (int)(seconds * 30.0f) : (int)(n * c->unk3EC + c->unk3E8);
		c->unk3E4 = frames > 0 ? frames : 1;
		if (c->unk10 != 1)
			c->unk10 = 2;
		return 1;
	}
	c->unk3F0 = 1;
	c->unk3B0->setAlpha(0);
	c->unk3B0->show();
	JUTRect contents = JUTRect(c->unk3B0->getContentsBounds());
	c->unk3B0->resize(c->unk3BC.getWidth(), c->unk3BC.getHeight() - contents.getHeight());
	c->unk3B0->add(0, contents.getHeight());
	((JSUMemoryOutputStream*)c->unk3D8)->setBuffer(c->unk3B4->getStringPtr(), 0x400);
	((JSUMemoryOutputStream*)c->unk3DC)->setBuffer(c->unk3B8->getStringPtr(), 0x400);
	((JSUMemoryInputStream*)c->unk3D4)->setBuffer(s_fluddText, 0x400);
	c->unk3E0 = 0xFFFFFFFE; // (no message of the game's)
	c->unk3F8 = 1;
	int frames = seconds > 0 ? (int)(seconds * 30.0f) : (int)(n * c->unk3EC + c->unk3E8);
	c->unk3E4 = frames > 0 ? frames : 1;
	c->unk48  = 1;
	c->unk14  = 0;
	c->unk10  = 1;
	SMSGetMSound()->startSoundSystemSE(0x88B0, 0, nullptr, 0); // (FLUDD's voice, as his hints start)
	return 1;
}

// player->set_hidden_parts (API 1.5 beta 8): parts of him left out, the rest drawn
extern "C" int modg_player_set_hidden_parts(uint32_t parts)
{
	s_hiddenParts[PortPlayerNow()] = parts;
	return mario() ? 1 : 0;
}
// ...a given player's (a mod unloading: each player's parts again)
extern "C" int modg_player_set_hidden_parts_of(int player, uint32_t parts)
{
	if (player == 0 || player == 1)
		s_hiddenParts[player] = parts;
	return 1;
}

// A player's head left out (player->set_hidden_parts) is shrunk to a point as his pose is made
// (MarioHeadCtrl, patch zzzzz-ext-30), alone; with two players (co-op) each one's head is left out
// only in their own view, so it is shrunk as each view is worked out instead (port_player_view_parts)
extern "C" int port_player_head_in_calc(void* m)
{
	if (PortPlayers() == 2)
		return 0;
	return (hiddenPlayerParts(m) & PORT_PLAYER_PART_HEAD) ? 1 : 0;
}

// Co-op, as a player's model is worked out for a view (TMario::calcView, patch
// zzzzzzzzzz-coop-heads): before (after 0), in the view of the player whose head is left out, the
// head and all that hangs from it (face, hair, cap's joints) shrunk to a point about the head's
// joint, as MarioHeadCtrl would, and the skin's matrices made again from them; after (1), put back.
namespace {
const int kMostHeadJoints = 128, kMostEnvelopes = 512;
Mtx s_headSaved[kMostHeadJoints];
u16 s_headJoint[kMostHeadJoints];
int s_headCount = -1; // saved now, or -1
Mtx s_envSaved[kMostEnvelopes];
int s_envCount;
J3DModel* s_headModel;

void collectHead(J3DNode* n, bool first)
{
	for (; n; n = first ? 0 : n->getYounger()) {
		if (n->getType() == 'NJNT' && s_headCount < kMostHeadJoints)
			s_headJoint[s_headCount++] = static_cast<J3DJoint*>(n)->getJntNo();
		collectHead(n->getChild(), false);
		if (first)
			break;
	}
}
} // namespace

bool PortFluddHeld(TMario* mario); // modapi_held_fludd.cpp

// Alone (one player): FLUDD held in view shrinks his right arm as his pose is made (patch
// zzzzzzz-held-fludd-2-arm); with two, in his own view only (port_player_view_parts)
extern "C" int port_player_alone(void) { return PortPlayers() == 1 ? 1 : 0; }

namespace {
// the joints from `root` down, added to the saved list
void collectFrom(J3DModel* md, int root)
{
	J3DModelData* data = md->getModelData();
	const int first    = s_headCount;
	collectHead(data->getJointNodePointer((u16)root), true);
	// the shrink about the root's joint: root * scale * root^-1
	Mtx at, inv, scale, shrink, tmp;
	MTXCopy(md->getAnmMtx(root), at);
	if (!MTXInverse(at, inv)) {
		s_headCount = first;
		return;
	}
	MTXScale(scale, 0.001f, 0.001f, 0.001f);
	MTXConcat(at, scale, tmp);
	MTXConcat(tmp, inv, shrink);
	for (int i = first; i < s_headCount; i++) {
		MTXCopy(md->getAnmMtx(s_headJoint[i]), s_headSaved[i]);
		Mtx moved;
		MTXConcat(shrink, md->getAnmMtx(s_headJoint[i]), moved);
		md->setAnmMtx(s_headJoint[i], moved);
	}
}
} // namespace

// Co-op, as a player's model is worked out for a view (TMario::calcView, patch
// zzzzzzzzzz-coop-heads): before (after 0), in the player's own view, his head left out (and all
// that hangs from it: face, hair, the cap's joints) and, with FLUDD held in view, his right arm,
// each shrunk to a point about its joint as MarioHeadCtrl would, the skin's matrices made again
// from them; after (1), put back. The other player sees all of him.
extern "C" void port_player_view_parts(void* m, void* model, int headJoint, int armJoint, int after)
{
	J3DModel* md = (J3DModel*)model;
	if (after) {
		if (s_headCount < 0 || md != s_headModel)
			return;
		for (int i = 0; i < s_headCount; i++)
			md->setAnmMtx(s_headJoint[i], s_headSaved[i]);
		for (int i = 0; i < s_envCount; i++)
			md->setWeightAnmMtx(i, s_envSaved[i]);
		s_headCount = -1;
		return;
	}
	s_headCount = -1;
	if (!md || PortPlayers() != 2)
		return;
	const int who   = PortPlayerIndex(m);
	const bool head = (hiddenPlayerParts(m) & PORT_PLAYER_PART_HEAD) != 0;
	const bool arm  = who == PortViewer() && m == (void*)PortPlayerMario(who) && PortFluddHeld((TMario*)m);
	J3DModelData* data = md->getModelData();
	if ((!head && !arm) || !data || data->getWEvlpMtxNum() > kMostEnvelopes)
		return;
	s_headCount = 0;
	s_headModel = md;
	s_envCount  = data->getWEvlpMtxNum();
	for (int i = 0; i < s_envCount; i++)
		MTXCopy(md->getWeightAnmMtx(i), s_envSaved[i]);
	if (head && headJoint >= 0 && headJoint < data->getJointNum())
		collectFrom(md, headJoint);
	if (arm && armJoint >= 0 && armJoint < data->getJointNum())
		collectFrom(md, armJoint);
	md->calcWeightEnvelopeMtx();
}

extern "C" int modg_player_set_outfit(int shirt, int sunglasses, int helmet)
{
	TMario* m = mario();
	if (!m)
		return 0;
	// each: 1 on, 0 off, -1 as it is
	if (shirt == 1)
		m->onFlag(MARIO_FLAG_HAS_SHIRT);
	else if (shirt == 0)
		m->offFlag(MARIO_FLAG_HAS_SHIRT);
	if (TMarioCap* cap = m->mCap) {
		if (sunglasses == 1)
			cap->setModelActive(TMarioCap::E_CAP_MODEL_SUNGLASSES);
		else if (sunglasses == 0)
			cap->setModelInactive(TMarioCap::E_CAP_MODEL_SUNGLASSES);
		if (helmet == 1)
			cap->setModelActive(TMarioCap::E_CAP_MODEL_HELMET);
		else if (helmet == 0)
			cap->setModelInactive(TMarioCap::E_CAP_MODEL_HELMET);
	}
	return 1;
}

extern "C" int modg_camera_get(SmsCamera* out)
{
	SmsCamera s;
	memset(&s, 0, sizeof s);
	s.size = sizeof s;
	CPolarSubCamera* c = s_stageReady ? gpCamera : 0;
	if (c) {
		s.valid = 1;
		const Vec& eye = c->getUnk124Vec();
		const Vec& at  = c->getUnk148Vec();
		setVec(&s.position, eye.x, eye.y, eye.z);
		setVec(&s.target, at.x, at.y, at.z);
		setVec(&s.up, c->mUp.x, c->mUp.y, c->mUp.z);
		s.fovy   = c->mFovy;
		s.aspect = c->mAspect;
		s.near_z = c->mNear;
		s.far_z  = c->mFar;
		MtxPtr view = c->getUnk1EC();
		MtxPtr proj = c->getUnk16C();
		for (int r = 0; r < 3; r++)
			for (int k = 0; k < 4; k++)
				s.view[r][k] = view[r][k];
		for (int r = 0; r < 4; r++)
			for (int k = 0; k < 4; k++)
				s.proj[r][k] = proj[r][k];
	}
	const uint32_t n = out->size && out->size < sizeof s ? out->size : (uint32_t)sizeof s;
	memcpy(out, &s, n);
	out->size = n;
	return s.valid;
}

extern "C" void modg_play_system_sound(uint32_t id)
{
	if (MSound* sound = SMSGetMSound())
		sound->startSoundSystemSE(id, 0, 0, 0);
}

extern "C" void* modg_native(const char* name)
{
	if (!name)
		return 0;
	if (!strcmp(name, "gpApplication"))
		return &gpApplication;
	if (!strcmp(name, "TFlagManager"))
		return TFlagManager::getInstance();
	if (!s_stageReady)
		return 0;
	if (!strcmp(name, "gpMarioOriginal"))
		return gpMarioOriginal;
	if (!strcmp(name, "gpMarDirector"))
		return gpMarDirector;
	if (!strcmp(name, "gpCamera"))
		return gpCamera;
	if (!strcmp(name, "gpItemManager"))
		return gpItemManager;
	if (!strcmp(name, "gpMap"))
		return gpMap;
	return 0;
}

// ------------------------------------------------------------------ worlds and episodes
//
// The game's own tables (GC2D/ShineTable.hpp, System/StageUtil): an area's
// shine stage is its world (0 the Airstrip, 1 the plaza, 2 to 8 the seven
// worlds, 9 Corona Mountain), and a world's eight episodes are the shines of
// scShineConvTable, as the episode select and the pause menu read them.

namespace {

const int kAreas = 61; // System/StageUtil.cpp's shineStageTable
const int kWorldArea[10] = {0, 1, 2, 3, 4, 5, 6, 8, 9, 52}; // the area each world is entered by

int worldIndex(int area) { return area >= 0 && area < kAreas ? SMS_getShineStage((u8)area) : -1; }
int worldArea(int shineStage) { return shineStage >= 0 && shineStage <= 9 ? kWorldArea[shineStage] : -1; }

// A world with episodes (its shine table), by world index.
const u8* episodeTable(int area)
{
	const int w = worldIndex(area);
	return w >= 2 && w <= 8 && area != 15 ? scShineConvTable[w] : 0;
}

// The overlay's text: the message bank's escape sequences (0x1A, then their
// length) left out, accented letters without their accents, one line (as the
// warp menu's, zzz-warp-01).
int plainText(char* out, int n, const char* msg)
{
	static const char kFold[] = "AAAAAAACEEEEIIIIDNOOOOO OUUUUY saaaaaaaceeeeiiiidnooooo ouuuuy y";
	int len = 0;
	const u8* p = (const u8*)msg;
	while (p && *p && len + 1 < n) {
		u8 c = *p;
		if (c == 0x1A) {
			const u8 size = p[1];
			if (size < 2)
				break;
			for (u8 i = 0; i < size && *p; i++)
				p++;
			continue;
		}
		p++;
		if (c == '\n' || c == '\r' || c == '\t')
			c = ' ';
		else if (c >= 0xC0)
			c = (u8)kFold[c - 0xC0];
		if (c < 0x20 || c >= 0x7F || (c == ' ' && (len == 0 || out[len - 1] == ' ')))
			continue;
		out[len++] = (char)c;
	}
	while (len && out[len - 1] == ' ')
		len--;
	out[len] = 0;
	return len;
}

char s_cutsceneName[64];          // fireStartDemoCamera keeps the pointers it is given
JGeometry::TVec3<f32> s_cutsceneFocus;

} // namespace

extern "C" int modg_world_area_kind(int area)
{
	const int w = worldIndex(area);
	if (w < 0)
		return SMS_AREA_NONE;
	if (area == 15)
		return SMS_AREA_TITLE;
	if (w == 0)
		return SMS_AREA_AIRSTRIP;
	if (w == 9)
		return SMS_AREA_FINAL;
	if (area > 0x14 && area < 0x35) // SMS_isExMap
		return SMS_AREA_SECRET;
	if (w == 1)
		return SMS_AREA_PLAZA;
	return isWorldEntry(area) ? SMS_AREA_WORLD : SMS_AREA_WORLD_PART;
}

extern "C" int modg_world_of(int area)
{
	const int w = worldIndex(area);
	return w >= 0 && w <= 9 && area != 15 ? kWorldArea[w] : -1;
}

extern "C" int modg_world_episode_count(int area) { return episodeTable(area) ? 8 : 0; }

extern "C" int modg_world_episode_shine(int area, int episode)
{
	const u8* t = episodeTable(area);
	return t && episode >= 0 && episode < 8 ? t[episode] : -1;
}

extern "C" int modg_world_next_episode(int area)
{
	// TSelectMenu::initData: the one after the newest whose Shine is had
	const u8* t = episodeTable(area);
	if (!t)
		return -1;
	int next = 0;
	for (int i = 0; i < 8; i++)
		if (TFlagManager::getInstance()->getShineFlag(t[i]))
			next = i + 1;
	return next > 7 ? 7 : next;
}

extern "C" int modg_world_shine_episode(int shine, int* area)
{
	for (int w = 2; w <= 8; w++)
		for (int i = 0; i < 8; i++)
			if (scShineConvTable[w][i] == shine) {
				if (area)
					*area = kWorldArea[w];
				return i;
			}
	return -1;
}

// API 1.8 beta 4 (world->set_episode_name): episodes' names as mods have them,
// in the game's text, by world (SMS_getShineStage's 2..8) and episode. One
// name an episode, the one set last; its mod's until it unloads.
namespace {
enum { kNamedWorlds = 7, kNameBytes = 128 };
char s_episodeNames[kNamedWorlds][8][kNameBytes];
const void* s_episodeNameOwners[kNamedWorlds][8];

// One UTF-8 letter at *p (advanced past it; a broken sequence is one byte):
// its code point, or -1.
long utf8Next(const u8*& p)
{
	const u8 c = *p++;
	if (c < 0x80)
		return c;
	int more  = c >= 0xF8 ? -1 : c >= 0xF0 ? 3 : c >= 0xE0 ? 2 : c >= 0xC2 ? 1 : -1;
	long code = more == 3 ? c & 7 : more == 2 ? c & 15 : c & 31;
	if (more < 0)
		return -1;
	const u8* q = p;
	for (; more > 0; more--, q++) {
		if ((*q & 0xC0) != 0x80)
			return -1; // p stays after the lead byte: the next letter is read as it is
		code = code << 6 | (*q & 0x3F);
	}
	p = q;
	return code;
}

// UTF-8 into the game's text (its message banks' letters are Latin-1): one
// line (line breaks as spaces), no control characters (0x1A starts the
// banks' escapes), letters the font lacks as '?', curly quotes, dashes and
// the ellipsis as plain ones.
void gameText(char* out, int n, const char* utf8)
{
	int len      = 0;
	const u8* p  = (const u8*)utf8;
	while (*p && len + 1 < n) {
		const long c = utf8Next(p);
		const char* put = 0;
		char one[2]     = {0, 0};
		if (c == 0x2018 || c == 0x2019 || c == 0x201A || c == 0x2032)
			put = "'";
		else if (c == 0x201C || c == 0x201D || c == 0x201E || c == 0x2033)
			put = "\"";
		else if (c == 0x2010 || c == 0x2011 || c == 0x2012 || c == 0x2013 || c == 0x2014 || c == 0x2212)
			put = "-";
		else if (c == 0x2026)
			put = "...";
		else if (c == 0xA0 || c == 0x2002 || c == 0x2003 || c == 0x2009 || c == 0x202F)
			put = " ";
		else if (c == '\n' || c == '\r' || c == '\t')
			put = len && out[len - 1] != ' ' ? " " : ""; // one line
		else if (c < 0x20 || (c >= 0x7F && c < 0xA0) || c == 0xAD || c == 0x200B || c == 0xFEFF)
			continue; // other control characters, soft hyphens, zero-width ones
		else if (c >= 0 && c <= 0xFF)
			one[0] = (char)c, put = one;
		else
			put = "?";
		const int k = (int)strlen(put);
		if (len + k + 1 > n)
			break;
		memcpy(out + len, put, k);
		len += k;
	}
	out[len] = 0;
}

// The name slot of a world's episode (any of its areas), or -1.
int episodeSlot(int area, int episode)
{
	const int w = worldIndex(area);
	return episodeTable(area) && w >= 2 && w <= 8 && episode >= 0 && episode < 8 ? (w - 2) * 8 + episode : -1;
}

// PortExtension::episodeName: a mod's name for the episode, or null.
const char* episodeName(int shineStage, int episode)
{
	if (shineStage < 2 || shineStage > 8 || episode < 0 || episode >= 8)
		return 0;
	const char* name = s_episodeNames[shineStage - 2][episode];
	return name[0] ? name : 0;
}
} // namespace

extern "C" int modg_world_set_episode_name(const void* owner, int area, int episode, const char* utf8)
{
	const int slot = episodeSlot(area, episode);
	if (slot < 0)
		return 0;
	char* name         = s_episodeNames[slot / 8][slot % 8];
	const void*& whose = s_episodeNameOwners[slot / 8][slot % 8];
	if (!utf8 || !*utf8) {
		if (name[0] && whose != owner)
			return 0; // another mod's
		name[0] = 0;
		whose   = 0;
		return 1;
	}
	gameText(name, kNameBytes, utf8);
	whose = name[0] ? owner : 0;
	return 1;
}

extern "C" void modg_world_forget_episode_names(const void* owner)
{
	for (int w = 0; w < kNamedWorlds; w++)
		for (int i = 0; i < 8; i++)
			if (s_episodeNameOwners[w][i] == owner) {
				s_episodeNames[w][i][0] = 0;
				s_episodeNameOwners[w][i] = 0;
			}
}

extern "C" int modg_world_episode_name(int area, int episode, char* out, int size)
{
	if (!out || size <= 0)
		return 0;
	out[0]          = 0;
	const int slot  = episodeSlot(area, episode);
	if (slot >= 0 && s_episodeNames[slot / 8][slot % 8][0])
		return plainText(out, size, s_episodeNames[slot / 8][slot % 8]);
	const int shine = modg_world_episode_shine(area, episode);
	void* bmg       = JKRFileLoader::getGlbResource("/common/2d/scenarioname.bmg");
	if (shine < 0 || shine >= (int)(sizeof scScenarioNameTable / sizeof scScenarioNameTable[0]) || !bmg)
		return 0;
	return plainText(out, size, SMSGetMessageData(bmg, SMS_getNormalStage(shine)));
}

extern "C" int modg_world_has_cutscene(const char* name)
{
	if (!name || !*name || !s_stageReady || !gpCamera)
		return 0;
	if (gpCamera->unk2B0 && gpCamera->unk2B0->isFileExist(name))
		return 1;
	return gpCamMapToolTable && gpCamMapToolTable->searchF(JDrama::TNameRef::calcKeyCode(name), name) ? 1 : 0;
}

extern "C" int modg_world_cutscene_playing(void)
{
	TMarDirector* d = s_stageReady ? gpMarDirector : 0;
	return d && (d->isTalkOrDemoModeNow() || d->checkFlag(TMarDirector::DIRECTOR_FLAG_DEMO_PENDING)
	             || (gpCamera && gpCamera->isDemoCamera()))
	           ? 1
	           : 0;
}

extern "C" int modg_world_play_cutscene(const char* name, const SmsVec3* focus, int frames)
{
	TMarDirector* d = s_stageReady ? gpMarDirector : 0;
	if (!d || !gpMarioOriginal || d->mState != TMarDirector::STATE_UNK4 || modg_world_cutscene_playing()
	    || !modg_world_has_cutscene(name)
	    || d->checkFlag(TMarDirector::DIRECTOR_FLAG_SHINE_TAKEN | TMarDirector::DIRECTOR_FLAG_STAGE_TRANSITION_PENDING))
		return 0;
	snprintf(s_cutsceneName, sizeof s_cutsceneName, "%s", name);
	if (focus)
		s_cutsceneFocus.set(focus->x, focus->y, focus->z);
	d->fireStartDemoCamera(s_cutsceneName, focus ? &s_cutsceneFocus : 0, frames, 0.0f, true, 0, 0, 0, 0);
	return 1;
}
