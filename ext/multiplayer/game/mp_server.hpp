// Servers' game side (mp_game_api.h's "servers"): server commands carried out
// in this game, and a dedicated server's own ways. Game code: C++03.
#ifndef SMS_MP_SERVER_HPP
#define SMS_MP_SERVER_HPP

class TMarDirector;
class TMpPuppet;
class TLiveActor;
struct MpgCmd;

// mp_game.cpp's, for the commands
TMpPuppet* MpPuppet(int slot);
bool MpWatchable(int slot);

// Each stage set up (before it plays).
void MpServerStageSetup();
// Each frame, multiplayer on: the commands due, the HUD's clock, the banner;
// a dedicated server's title and its player kept out of play; a stage a
// server mod asked for. `arrived`: playing a stage just loaded.
void MpServerFrame(TMarDirector* dir, bool arrived, bool playing);
// The window black, under the notices (a joining game's title), or as the
// commands have it.
void MpServerCover(bool black);
// After each movement tick in a stage: the player held, watching.
void MpServerTick();
// The controllers as read: nothing from a player held.
void MpServerPadRead(void* status);
// May this game's own way out (a pipe, a door, Exit Area) go there? 0 while
// the host keeps the player in its stage (MPG_CMD_STAY).
int MpServerAllowLeave(int area);
// The host is setting off for a stage a server mod asked for (not a lost
// life's reload, though it is the same stage).
bool MpServerLoading();
// A dedicated server's own Mario (out of play, unseen) and title.
bool MpServerDedicated();
// The standing line (MPG_CMD_STATUS) shown when there is no news; "" none.
const char* MpServerStatusLine();
// Host, after the file select: a stage a server mod asked for instead (1).
int MpServerAfterFileSelect();
// MPG_RULE_NO_DAMAGE in force: this game's player loses no health.
int MpServerNoDamage();
// The MPG_RULE_* bits in force (MPG_CMD_RULES).
unsigned MpServerRules();
// Marker i (MPG_CMD_MARKER) over a place, where (test aids).
bool MpServerMarker(int i, float* at);
// The game camera's eye and the point it looks at, about to be used: shaken (MPG_CMD_SHAKE).
void MpServerCamera(float* eye, float* at);

// mp_goop.cpp: MPG_CMD_GOOP, the stage's goop painted, cleaned and tinted.
struct MpgGoop;
void MpGoopStageSetup();
// A new session: every tint the goop's own colour again.
void MpGoopSessionStart();
// A server mod's paint or clean (MPG_GOOP_PAINT, MPG_GOOP_CLEAN) carried out;
// false when the stage's stamps are full this frame (try it again next frame).
bool MpGoopApply(const MpgGoop& op);
// Tint `tint` (0..MPG_GOOP_TINTS-1) drawn in `colour` (0xRRGGBBAA; 0 the goop's own).
void MpGoopTint(int tint, unsigned colour);
extern "C" int port_goop_kind_tint(int kind, unsigned colour); // game->goop_kind_tint
// Each frame: the layers whose tints changed, to the renderer.
void MpGoopFrame();

// mp_spawn.cpp: MPG_CMD_SPAWN's copies of the stage's objects and its items.
// The stage's records (scene.bin), as its loader made each object from one.
void MpSpawnRecord(void* object, const void* record, unsigned size);
void MpSpawnStageSetup();
void MpSpawn(const MpgCmd& c);
// The copy with that id (MPG_CMD_SPAWN's i[3]), or null.
TLiveActor* MpSpawned(int id);
// Spawned copy i (0 up) where it is (test aids).
bool MpSpawnedPos(int i, float* at);
// Its id, or 0: the stage's own.
int MpSpawnedId(const TLiveActor* actor);

#endif
