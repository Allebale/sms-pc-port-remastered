// The extension registry (src/port_include/port_ext.h): the game's hooks call
// each registered extension in the order they registered. Built into the
// game's library with the game's own flags, so it keeps to C++03 and fixed
// arrays (no allocation: the game's operator new is its JKR heaps').
#include "port_ext.h"

#include <stdio.h>
#include <stdint.h>
#include <string.h>

namespace {

// Room for every extension (ext/*/game has 19, co-op's only with SMS_COOP)
// and more to come. A full registry says so on stderr: it once held 16 and
// dropped the rest without a word, and which were dropped depended on the
// order the platform runs static constructors in (link order on Linux, the
// reverse with MinGW), so Windows lost the achievements' banner and Linux
// Customize Mario's outfit.
enum { kMaxExtensions = 64 };
const PortExtension* s_ext[kMaxExtensions];
int s_count;

} // namespace

// The file chosen at file select, for fileStarting: as saveFile last said;
// none (-1, a new game) for one played without a memory card.
static int s_startFile = -1, s_startNew = 1;
// The save file whose menu is open at file select, for fileMenu; -1 none.
static int s_menuFile = -1, s_menuEmpty;

extern "C" void port_ext_register(const PortExtension* ext)
{
	if (!ext)
		return;
	for (int i = 0; i < s_count; i++)
		if (s_ext[i] == ext)
			return;
	if (s_count >= kMaxExtensions) {
		fprintf(stderr, "[ext] no room for extension %s: %d are registered, raise kMaxExtensions (ext/core/port_ext.cpp)\n",
		        ext->name ? ext->name : "(unnamed)", s_count);
		return;
	}
	s_ext[s_count++] = ext;
}

extern "C" const PortExtension* port_ext_find(const char* name)
{
	for (int i = 0; i < s_count; i++)
		if (s_ext[i]->name && name && !strcmp(s_ext[i]->name, name))
			return s_ext[i];
	return 0;
}

#define EACH(hook) \
	for (int i = 0; i < s_count; i++) \
		if (s_ext[i]->hook)

extern "C" void port_ext_frame(void)
{
	EACH(frame) s_ext[i]->frame();
}

extern "C" void port_ext_draw(float width, float height)
{
	EACH(draw) s_ext[i]->draw(width, height);
}

extern "C" void port_ext_after_movement(void)
{
	EACH(afterMovement) s_ext[i]->afterMovement();
}

extern "C" void port_ext_stage_setup(void)
{
	EACH(stageSetup) s_ext[i]->stageSetup();
}

extern "C" int port_ext_allow_next_stage(unsigned code, void* actor)
{
	EACH(allowNextStage) if (!s_ext[i]->allowNextStage(code, actor)) return 0;
	return 1;
}

extern "C" void port_ext_move_stage(void)
{
	EACH(chooseNextStage) s_ext[i]->chooseNextStage();
	EACH(moveStage) s_ext[i]->moveStage();
}

extern "C" void port_ext_choose_stage_load(int area, int episode)
{
	EACH(chooseStageLoad) s_ext[i]->chooseStageLoad();
	EACH(stageLoading) s_ext[i]->stageLoading(area, episode);
}

extern "C" void port_ext_miss_next_area(void)
{
	EACH(missNextArea) s_ext[i]->missNextArea();
}

extern "C" int port_ext_take_game_over(void)
{
	EACH(takeGameOver) if (s_ext[i]->takeGameOver()) return 1;
	return 0;
}

extern "C" int port_ext_keep_coins_on_miss(void)
{
	EACH(keepCoinsOnMiss) if (s_ext[i]->keepCoinsOnMiss()) return 1;
	return 0;
}

extern "C" void port_ext_after_file_select(void)
{
	s_startFile = -1; // the next game's file comes with its own saveFile
	s_startNew  = 1;
	EACH(afterFileSelect) s_ext[i]->afterFileSelect();
}

extern "C" void port_ext_item_taken(void* item, void* taker)
{
	EACH(itemTaken) s_ext[i]->itemTaken(item, taker);
}

extern "C" int port_ext_allow_save_states(const char** reason)
{
	EACH(allowSaveStates) if (!s_ext[i]->allowSaveStates()) {
		if (reason)
			*reason = s_ext[i]->saveStatesOffReason ? s_ext[i]->saveStatesOffReason() : "Save states are off";
		return 0;
	}
	return 1;
}

extern "C" int port_ext_hide_player_model(void* mario)
{
	EACH(hidePlayerModel) if (s_ext[i]->hidePlayerModel(mario)) return 1;
	return 0;
}

extern "C" unsigned port_ext_hidden_player_parts(void* mario)
{
	unsigned parts = 0;
	EACH(hiddenPlayerParts) parts |= s_ext[i]->hiddenPlayerParts(mario);
	return parts;
}

extern "C" int port_ext_player_aim(void* mario, short* yaw, short* tilt)
{
	EACH(playerAim) if (s_ext[i]->playerAim(mario, yaw, tilt)) return 1;
	return 0;
}

extern "C" int port_ext_player_ground_tilt(void* mario)
{
	EACH(playerGroundTilt) if (s_ext[i]->playerGroundTilt(mario)) return 1;
	return 0;
}

extern "C" int port_ext_player_anim(void* mario, int id, float* rate)
{
	EACH(playerAnim) id = s_ext[i]->playerAnim(mario, id, rate);
	return id;
}

extern "C" void port_ext_pad_read(void* status)
{
	EACH(padRead) s_ext[i]->padRead(status);
}

extern "C" int port_ext_demo_camera(const char* name, const float* pos, int frames, float angle, int option,
                                    int hasCallback, void* actor, unsigned flags)
{
	int skip = 0;
	EACH(demoCamera) skip |= s_ext[i]->demoCamera(name, pos, frames, angle, option, hasCallback, actor, flags);
	return skip;
}

extern "C" void port_ext_pollution_clean(float x, float y, float z, float size)
{
	EACH(pollutionClean) s_ext[i]->pollutionClean(x, y, z, size);
}

extern "C" void port_ext_object_move(void* object, int after)
{
	EACH(objectMove) s_ext[i]->objectMove(object, after);
}

extern "C" void port_ext_particle_emit(int how, int id, const void* at, int rx, int ry, int rz, int group,
                                       const void* owner)
{
	EACH(particleEmit) s_ext[i]->particleEmit(how, id, at, rx, ry, rz, group, owner);
}

extern "C" int port_ext_object_hit(void* object, void* sender, unsigned message)
{
	EACH(objectHit) if (s_ext[i]->objectHit(object, sender, message)) return 1;
	return 0;
}

extern "C" void port_ext_camera(void* camera, float* eye, float* at, float* fovy)
{
	EACH(camera) s_ext[i]->camera(camera, eye, at, fovy);
}

extern "C" int port_ext_player_status(void* mario, unsigned* status, unsigned* arg, int force)
{
	EACH(playerStatus) if (s_ext[i]->playerStatus(mario, status, arg, force)) return 1;
	return 0;
}

int port_ext_nozzle_asked; // C linkage: declared so in port_ext.h

extern "C" int port_ext_player_nozzle(void* mario, void* box, int* nozzle, int animate, int reason)
{
	const int asked = *nozzle;
	EACH(playerNozzle) if (s_ext[i]->playerNozzle(mario, box, nozzle, animate, reason)) {
		*nozzle = asked;
		return 1;
	}
	// A nozzle FLUDD has (TWaterGun::mNozzleList holds 0 to 5); Yoshi's (3)
	// only for getting on him, and nothing else then.
	if (*nozzle != asked && (*nozzle < 0 || *nozzle > 5 || (*nozzle == 3) != (asked == 3)))
		*nozzle = asked;
	return 0;
}

extern "C" int port_ext_player_damage(void* mario, int* amount)
{
	EACH(playerDamage) if (s_ext[i]->playerDamage(mario, amount)) return 1;
	return 0;
}

extern "C" void port_ext_shine_collected(int shine, int total)
{
	EACH(shineCollected) s_ext[i]->shineCollected(shine, total);
}

extern "C" int port_ext_save_prompt(int kind)
{
	EACH(savePrompt) if (s_ext[i]->savePrompt(kind)) return 1;
	return 0;
}

extern "C" void port_ext_player_status_changed(void* mario, unsigned from, unsigned to, unsigned arg)
{
	EACH(playerStatusChanged) s_ext[i]->playerStatusChanged(mario, from, to, arg);
}

extern "C" int port_ext_player_heal(void* mario, int* amount, int air)
{
	EACH(playerHeal) if (s_ext[i]->playerHeal(mario, amount, air)) return 1;
	return 0;
}

extern "C" void port_ext_player_death(void* mario, int cause)
{
	EACH(playerDeath) s_ext[i]->playerDeath(mario, cause);
}

extern "C" void port_ext_player_spawn(float* pos, float* yaw, int* hasPos, int* kind)
{
	EACH(playerSpawn) s_ext[i]->playerSpawn(pos, yaw, hasPos, kind);
}

int port_ext_no_coaster_start;

extern "C" void port_ext_save_file(int what, int file, int from)
{
	if (what == PORT_SAVE_FILE_LOADED || what == PORT_SAVE_FILE_NEW) {
		s_startFile = file;
		s_startNew  = what == PORT_SAVE_FILE_NEW;
	}
	EACH(saveFile) s_ext[i]->saveFile(what, file, from);
}

extern "C" int port_ext_file_starting(void)
{
	EACH(fileStarting) if (s_ext[i]->fileStarting(s_startFile, s_startNew)) return 1;
	return 0;
}

extern "C" void port_ext_file_menu(int file, int isEmpty, int item)
{
	if (file == s_menuFile)
		return;
	if (s_menuFile >= 0) {
		const int closed = s_menuFile;
		s_menuFile       = -1;
		EACH(fileMenu) s_ext[i]->fileMenu(closed, s_menuEmpty, 0, item);
	}
	if (file >= 0) {
		s_menuFile  = file;
		s_menuEmpty = isEmpty;
		EACH(fileMenu) s_ext[i]->fileMenu(file, isEmpty, 1, item);
	}
}

extern "C" int port_ext_nozzle_fire(void* mario, int nozzle, int how)
{
	EACH(nozzleFire) if (s_ext[i]->nozzleFire(mario, nozzle, how)) return 1;
	return 0;
}

extern "C" int port_ext_fludd_refill(void* mario, int source, void* from)
{
	EACH(fluddRefill) if (s_ext[i]->fluddRefill(mario, source, from)) return 1;
	return 0;
}

extern "C" const char* port_ext_shine_model(void* shine, void* keeper, int collected)
{
	EACH(shineModel) if (const char* name = s_ext[i]->shineModel(shine, keeper, collected)) return name;
	return 0;
}

extern "C" void port_ext_yoshi_egg(int kind, void* egg, int* present)
{
	EACH(yoshiEgg) s_ext[i]->yoshiEgg(kind, egg, present);
}

extern "C" void port_ext_episode_shine(int shineStage, int episode, int* shine)
{
	EACH(episodeShine) s_ext[i]->episodeShine(shineStage, episode, shine);
}

extern "C" void port_ext_flags_saving(int begin)
{
	EACH(flagsSaving) s_ext[i]->flagsSaving(begin);
}

extern "C" const char* port_ext_stage_name(int area)
{
	EACH(stageName) if (const char* n = s_ext[i]->stageName(area)) return n;
	return nullptr;
}

extern "C" int port_ext_area_episodes(int area)
{
	EACH(areaEpisodes) if (int n = s_ext[i]->areaEpisodes(area)) return n;
	return 0;
}

extern "C" const char* port_ext_area_episode_name(int area, int episode)
{
	EACH(areaEpisodes) if (s_ext[i]->areaEpisodes(area) && s_ext[i]->areaEpisodeName)
		return s_ext[i]->areaEpisodeName(area, episode);
	return nullptr;
}

extern "C" int port_ext_area_episode_got(int area, int episode)
{
	EACH(areaEpisodes) if (s_ext[i]->areaEpisodes(area) && s_ext[i]->areaEpisodeGot)
		return s_ext[i]->areaEpisodeGot(area, episode);
	return 0;
}

extern "C" int port_ext_area_music(int area)
{
	EACH(areaMusic) {
		int music = s_ext[i]->areaMusic(area);
		if (music >= 0)
			return music;
	}
	return -1;
}

extern "C" void port_ext_episode_select(int area, int* offered, int* first, int maxOffered)
{
	EACH(episodeSelect) s_ext[i]->episodeSelect(area, offered, first, maxOffered);
}

extern "C" int port_ext_shine_touch(void* mario, void* shine)
{
	EACH(shineTouch) if (int take = s_ext[i]->shineTouch(mario, shine)) return take;
	return PORT_SHINE_TOUCH_GET;
}

extern "C" const char* port_ext_object_model(void* object, void* keeper, const char* name)
{
	EACH(objectModel) if (const char* other = s_ext[i]->objectModel(object, keeper, name)) return other;
	return 0;
}

extern "C" int port_ext_player_message(void* mario, void* sender, unsigned message)
{
	EACH(playerMessage) if (s_ext[i]->playerMessage(mario, sender, message)) return 1;
	return 0;
}

extern "C" void port_ext_player_mount(void* mario, int mount, int on, void* object)
{
	EACH(playerMount) s_ext[i]->playerMount(mario, mount, on, object);
}

extern "C" void port_ext_player_water(void* mario, int entered, float surfaceY)
{
	EACH(playerWater) s_ext[i]->playerWater(mario, entered, surfaceY);
}

extern "C" void port_ext_yoshi(void* yoshi, int what, unsigned fruit)
{
	EACH(yoshi) s_ext[i]->yoshi(yoshi, what, fruit);
}

extern "C" void port_ext_actor_spawn(void* actor)
{
	EACH(actorSpawn) s_ext[i]->actorSpawn(actor);
}

extern "C" void port_ext_object_hit_done(void* object, void* sender, unsigned message, int result)
{
	EACH(objectHitDone) s_ext[i]->objectHitDone(object, sender, message, result);
}

extern "C" void port_ext_actor_death(void* actor, int forced)
{
	EACH(actorDeath) s_ext[i]->actorDeath(actor, forced);
}

extern "C" void port_ext_shine(void* shine, int what)
{
	EACH(shine) s_ext[i]->shine(shine, what);
}

extern "C" int port_ext_flag_change(unsigned flag, int old, int* value)
{
	const int asked = *value;
	EACH(flagChange) if (s_ext[i]->flagChange(flag, old, value)) {
		*value = asked;
		return 1;
	}
	return 0;
}

extern "C" int port_ext_sound(unsigned* id, const float* pos, int system)
{
	EACH(sound) if (s_ext[i]->sound(id, pos, system)) return 1;
	return 0;
}

extern "C" int port_ext_music(unsigned* id, int start)
{
	EACH(music) if (s_ext[i]->music(id, start)) return 1;
	return 0;
}

// A message's text given by an extension (port_ext_set_talk_text): the talk balloon shows it in place of
// the message's own, its words wrapped to the balloon's 30-character lines; for this message only.
static char s_talkText[1024];
static int s_talkTextOn;

extern "C" const char* port_language_code(void);
extern "C" int port_font_two_byte(void); // game/port_hud.cpp

extern "C" int port_text_in_letters(const char* utf8, char* out, int size); // platform/misc/language.cpp

extern "C" int port_text_for_game(const char* utf8, char* out, int size)
{
	// a language whose letters only its pack's fonts have: the text in those, when they have it all
	const int own = port_text_in_letters(utf8, out, size);
	if (own > 0)
		return own;
	// Polish letter, its slot in the Polish pack's fonts (scripts/translation-kit/extra_letters.py), the plain one
	static const struct {
		uint32_t cp;
		unsigned char slot;
		char plain;
	} kPolish[] = {{0x105, 0xB9, 'a'}, {0x107, 0xE6, 'c'}, {0x119, 0xEA, 'e'}, {0x142, 0xB3, 'l'}, {0x144, 0xF1, 'n'},
	               {0x15B, 0x9C, 's'}, {0x17A, 0x9F, 'z'}, {0x17C, 0xBF, 'z'}, {0x104, 0x81, 'A'}, {0x106, 0xC6, 'C'},
	               {0x118, 0xCA, 'E'}, {0x141, 0xA3, 'L'}, {0x143, 0xD1, 'N'}, {0x15A, 0x8C, 'S'}, {0x179, 0x8F, 'Z'},
	               {0x17B, 0xAF, 'Z'}};
	const char* lang  = port_language_code();
	const bool polish = lang && lang[0] == 'p' && lang[1] == 'l' && (lang[2] == 0 || lang[2] == '-');
	const bool twoByte = port_font_two_byte() != 0;
	int n             = 0;
	if (size <= 0)
		return 0;
	const unsigned char* u = (const unsigned char*)(utf8 ? utf8 : "");
	while (*u && n < size - 1) {
		uint32_t cp = *u;
		int more    = cp >= 0xF0 ? 3 : cp >= 0xE0 ? 2 : cp >= 0xC0 ? 1 : 0;
		bool ok     = cp < 0x80 || more > 0;
		for (int i = 1; i <= more && ok; i++)
			ok = (u[i] & 0xC0) == 0x80;
		if (ok && more) {
			cp &= more == 3 ? 7 : more == 2 ? 15 : 31;
			for (int i = 1; i <= more; i++)
				cp = cp << 6 | (u[i] & 63);
			u += more + 1;
		} else {
			u++;
			if (!ok)
				cp = '?';
		}
		const char* plain = 0;
		unsigned char b   = '?';
		if (cp < 0x80)
			b = (unsigned char)cp;
		else if ((cp >= 0xC0 && cp <= 0xFF && cp != 0xC6 && cp != 0xE6 && cp != 0xD7 && cp != 0xF7) || cp == 0xA1 || cp == 0xBF)
			b = (unsigned char)cp;
		else if (cp == 0x2018 || cp == 0x2019 || cp == 0x201A)
			b = '\'';
		else if (cp == 0x201C || cp == 0x201D || cp == 0x201E || cp == 0xAB || cp == 0xBB)
			b = '"';
		else if (cp == 0x2013 || cp == 0x2014)
			b = '-';
		else if (cp == 0xA0)
			b = ' ';
		else if (cp == 0x2026)
			plain = "...";
		else if (cp == 0x153)
			plain = "oe";
		else if (cp == 0x152)
			plain = "OE";
		else if (cp == 0xE6)
			plain = "ae";
		else if (cp == 0xC6)
			plain = "AE";
		else
			for (size_t i = 0; i < sizeof kPolish / sizeof kPolish[0]; i++)
				if (kPolish[i].cp == cp)
					b = polish ? kPolish[i].slot : (unsigned char)kPolish[i].plain;
		if (plain)
			for (; *plain && n < size - 1; plain++)
				out[n++] = *plain;
		else {
			// a font with two-byte characters has no accented letters of one byte: the plain ones
			static const char kPlain[] = "AAAAAAACEEEEIIIIDNOOOOOxOUUUUYPsaaaaaaaceeeeiiiidnooooo/ouuuuypy";
			if (b >= 0x80 && twoByte)
				b = b >= 0xC0 ? (unsigned char)kPlain[b - 0xC0] : b == 0xA1 ? '!' : '?';
			out[n++] = (char)b;
		}
	}
	out[n] = 0;
	return n;
}

extern "C" void port_ext_set_talk_text(const char* text)
{
	s_talkTextOn = 0;
	if (!text || !*text)
		return;
	static char given[1024];
	port_text_for_game(text, given, (int)sizeof given);
	int at = 0, col = 0;
	const int kWidth = 30, kEnd = (int)sizeof s_talkText - 3;
	const bool twoByte = port_font_two_byte() != 0;
	// a letter's bytes: two in a font with two-byte characters, for its lead bytes
	#define PORT_LETTER(p) (twoByte && ((unsigned char)*(p) >= 0x81 && (unsigned char)*(p) <= 0x9F || (unsigned char)*(p) >= 0xE0) && (p)[1] ? 2 : 1)
	// a text whose own lines fit already is shown as it is (its spaces too: Arabic lines are set to the right by them)
	bool fits = strchr(given, '\n') != 0;
	for (const char* p = given; *p && fits; p += PORT_LETTER(p)) {
		col  = *p == '\n' ? 0 : col + 1;
		fits = col <= kWidth;
	}
	col = 0;
	if (fits) {
		for (const char* p = given; *p && at < kEnd; p++)
			s_talkText[at++] = (unsigned char)*p >= 0x20 && *p != 0x7f || *p == '\n' ? *p : '?';
		s_talkText[at] = 0;
		s_talkTextOn   = 1;
		return;
	}
	for (const char* p = given; *p && at < kEnd;) {
		if (*p == '\n') { // a line of the text's own
			s_talkText[at++] = '\n', col = 0, p++;
			continue;
		}
		if (*p == ' ') {
			p++;
			continue;
		}
		int word = 0, bytes = 0; // (its letters, and their bytes)
		while (word < kWidth && p[bytes] && p[bytes] != ' ' && p[bytes] != '\n')
			bytes += PORT_LETTER(p + bytes), word++;
		if (col > 0 && col + 1 + word > kWidth)
			s_talkText[at++] = '\n', col = 0;
		else if (col > 0)
			s_talkText[at++] = ' ', col++;
		for (int k = 0; k < bytes && at < kEnd; k++) {
			const unsigned char c = (unsigned char)p[k];
			s_talkText[at++] = c >= 0x20 && c != 0x7f ? (char)c : '?';
		}
		col += word;
		p += bytes;
	}
	#undef PORT_LETTER
	s_talkText[at] = 0;
	s_talkTextOn   = at > 0;
}

extern "C" const char* port_ext_talk_text(void) { return s_talkTextOn ? s_talkText : 0; }

extern "C" void port_ext_talk(int what, void* npc, unsigned* message, unsigned flags)
{
	if (what != PORT_TALK_START) // a new message, or the talk's end: its own text unless told again (the
		s_talkTextOn = 0;            // start may come after the first message is set up)
	EACH(talk) s_ext[i]->talk(what, npc, message, flags);
	if (what == PORT_TALK_START && s_talkTextOn)
		port_talk_show_given_text(); // its balloon set up with the text now (Talk2D2.cpp)
}

extern "C" void port_ext_demo_camera_end(const char* name, void* actor, int forced)
{
	EACH(demoCameraEnd) s_ext[i]->demoCameraEnd(name, actor, forced);
}

extern "C" void port_ext_game_saved(int slot)
{
	EACH(gameSaved) s_ext[i]->gameSaved(slot);
}

extern "C" void port_ext_timer(int what, int time)
{
	EACH(timer) s_ext[i]->timer(what, time);
}

extern "C" void port_ext_script_call(const char* name, void* owner, int argc)
{
	EACH(scriptCall) s_ext[i]->scriptCall(name, owner, argc);
}

extern "C" void port_ext_map_event(void* event)
{
	EACH(mapEvent) s_ext[i]->mapEvent(event);
}

extern "C" int port_ext_object_stomp(void* object, void* mario)
{
	EACH(objectStomp) if (s_ext[i]->objectStomp(object, mario)) return 1;
	return 0;
}

extern "C" void port_ext_scene_loaded(void)
{
	EACH(sceneLoaded) s_ext[i]->sceneLoaded();
}

extern "C" int port_ext_draw_stage(void* director, void* graphics)
{
	EACH(drawStage) if (s_ext[i]->drawStage(director, graphics)) return 1;
	return 0;
}

// ------------------------------------------------------------------ one model's tint

extern "C" void GXPC_SetObjectTint(uint32_t rgba) __attribute__((weak));
extern "C" void GXPC_SetObjectAlpha(float alpha) __attribute__((weak));
extern "C" void GXPC_SetObjectTintCover(int cover) __attribute__((weak));
extern "C" void GXPC_SetObjectCut(const float plane[4], const float move[12], uint32_t inside) __attribute__((weak));
extern "C" void GXPC_SetObjectBite(const float space[12], const float balls[16], const float body[6], float rough, float thick,
                                   float loose, uint32_t inside) __attribute__((weak));
extern "C" void port_view_matrix(float out[12]); // game/port_hud.cpp

namespace {
// a fixed table (no allocation here): more tinted models than this are left untinted
enum { kMaxTints = 512 };
struct ModelTint {
	const void* model;
	const char *begin, *end; // its shape packets
	unsigned rgba;
	float alpha; // drawn see-through (1 not)
	int cover;   // the tint a coat: over its light parts too
	int cut;     // its place in s_cuts and 1; 0 whole
	int bite;    // its place in s_bites and 1; 0 none
};
ModelTint s_tints[kMaxTints];
int s_tintCount;
// models cut by a plane (actor->set_cut), in world space
enum { kMaxCuts = 32 };
struct ModelCut {
	bool used;
	float at[3], normal[3], half[2][12]; // half 0: the side the normal points to
	unsigned inside;
};
ModelCut s_cuts[kMaxCuts];
// models with a bite taken out of them (actor->set_bite)
struct ModelBite {
	bool used;
	float frame[12]; // its own space to the world
	float balls[16], body[6], rough, thick, loose;
	unsigned inside;
};
ModelBite s_bites[kMaxCuts];
bool s_biteNow;
const ModelCut* s_cutNow; // the shape being drawn now's, and which half
int s_cutHalf;
} // namespace

// one model's entry (made when asked to), or null
static ModelTint* tintOf(const void* model, const void* packets, unsigned bytes, bool make)
{
	for (int i = 0; i < s_tintCount; i++)
		if (s_tints[i].model == model)
			return &s_tints[i];
	if (!make || !model || !packets || !bytes || s_tintCount >= kMaxTints)
		return 0;
	ModelTint& t = s_tints[s_tintCount++];
	t.model      = model;
	t.begin      = (const char*)packets;
	t.end        = t.begin + bytes;
	t.rgba       = 0;
	t.alpha      = 1.0f;
	t.cover      = 0;
	t.cut        = 0;
	t.bite       = 0;
	return &t;
}
// nothing asked of it any more: gone from the table
static void tintTidy(ModelTint* t)
{
	if (t && !(t->rgba & 0xFF) && t->alpha >= 1.0f && !t->cut && !t->bite)
		*t = s_tints[--s_tintCount];
}

extern "C" void port_ext_set_model_tint_cover(const void* model, const void* packets, unsigned bytes, unsigned rgba, int cover)
{
	ModelTint* t = tintOf(model, packets, bytes, (rgba & 0xFF) != 0);
	if (!t)
		return;
	t->rgba  = (rgba & 0xFF) ? rgba : 0;
	t->cover = cover;
	tintTidy(t);
}

extern "C" void port_ext_set_model_tint(const void* model, const void* packets, unsigned bytes, unsigned rgba)
{
	port_ext_set_model_tint_cover(model, packets, bytes, rgba, 0);
}

// one model drawn see-through (alpha 1 as it was), with its tint if it has one
extern "C" void port_ext_set_model_alpha(const void* model, const void* packets, unsigned bytes, float alpha)
{
	ModelTint* t = tintOf(model, packets, bytes, alpha < 1.0f);
	if (!t)
		return;
	t->alpha = alpha < 0.0f ? 0.0f : alpha > 1.0f ? 1.0f : alpha;
	tintTidy(t);
}

extern "C" void port_ext_clear_model_tints(void)
{
	s_tintCount = 0;
	memset(s_cuts, 0, sizeof s_cuts);
	memset(s_bites, 0, sizeof s_bites);
}

extern "C" void port_ext_set_model_cut(const void* model, const void* packets, unsigned bytes, const float* at,
                                       const float* normal, const float* above, const float* below, unsigned inside)
{
	ModelTint* t = tintOf(model, packets, bytes, at != 0);
	if (!t)
		return;
	if (!at) {
		if (t->cut)
			s_cuts[t->cut - 1].used = false;
		t->cut = 0;
		tintTidy(t);
		return;
	}
	for (int i = 0; i < kMaxCuts && !t->cut; i++)
		if (!s_cuts[i].used)
			t->cut = i + 1;
	if (!t->cut) { // no room: whole
		tintTidy(t);
		return;
	}
	ModelCut& c = s_cuts[t->cut - 1];
	c.used      = true;
	c.inside    = inside;
	memcpy(c.at, at, sizeof c.at);
	memcpy(c.normal, normal, sizeof c.normal);
	memcpy(c.half[0], above, sizeof c.half[0]);
	memcpy(c.half[1], below, sizeof c.half[1]);
}

extern "C" void port_ext_set_model_bite(const void* model, const void* packets, unsigned bytes, const float* frame,
                                        const float* balls, const float* body, float rough, float thick, float loose, unsigned inside)
{
	ModelTint* t = tintOf(model, packets, bytes, frame != 0);
	if (!t)
		return;
	if (!frame) {
		if (t->bite)
			s_bites[t->bite - 1].used = false;
		t->bite = 0;
		tintTidy(t);
		return;
	}
	for (int i = 0; i < kMaxCuts && !t->bite; i++)
		if (!s_bites[i].used)
			t->bite = i + 1;
	if (!t->bite) { // no room: whole
		tintTidy(t);
		return;
	}
	ModelBite& b = s_bites[t->bite - 1];
	b.used       = true;
	b.rough = rough, b.thick = thick, b.loose = loose, b.inside = inside;
	memcpy(b.frame, frame, sizeof b.frame);
	memcpy(b.balls, balls, sizeof b.balls);
	memcpy(b.body, body, sizeof b.body);
}

// the bite for the draws that follow: view space to its own (its frame and the view are turns and offsets)
static void biteBegin(const ModelBite& b)
{
	if (!GXPC_SetObjectBite)
		return;
	float v[12], m[12], space[12];
	port_view_matrix(v);
	for (int r = 0; r < 3; r++) // view * frame
		for (int c = 0; c < 4; c++)
			m[r * 4 + c] = v[r * 4] * b.frame[c] + v[r * 4 + 1] * b.frame[4 + c] + v[r * 4 + 2] * b.frame[8 + c] + (c == 3 ? v[r * 4 + 3] : 0.0f);
	for (int r = 0; r < 3; r++) { // turned back
		for (int c = 0; c < 3; c++)
			space[r * 4 + c] = m[c * 4 + r];
		space[r * 4 + 3] = -(m[r] * m[3] + m[4 + r] * m[7] + m[8 + r] * m[11]);
	}
	GXPC_SetObjectBite(space, b.balls, b.body, b.rough, b.thick, b.loose, b.inside);
	s_biteNow = true;
}

// the half `s_cutHalf` of s_cutNow for the draws that follow: its plane and move in view space
static void cutBegin(void)
{
	if (!GXPC_SetObjectCut)
		return;
	float v[12], plane[4], move[12], tmp[12];
	port_view_matrix(v); // rotation and offset: world to view
	const float side = s_cutHalf ? -1.0f : 1.0f;
	float atView[3];
	for (int r = 0; r < 3; r++) {
		const float* m = v + r * 4;
		plane[r]  = side * (m[0] * s_cutNow->normal[0] + m[1] * s_cutNow->normal[1] + m[2] * s_cutNow->normal[2]);
		atView[r] = m[0] * s_cutNow->at[0] + m[1] * s_cutNow->at[1] + m[2] * s_cutNow->at[2] + m[3];
	}
	plane[3] = -(plane[0] * atView[0] + plane[1] * atView[1] + plane[2] * atView[2]);
	// view * half * (view turned back)
	const float* h = s_cutNow->half[s_cutHalf];
	for (int r = 0; r < 3; r++)
		for (int c = 0; c < 4; c++)
			tmp[r * 4 + c] = v[r * 4] * h[c] + v[r * 4 + 1] * h[4 + c] + v[r * 4 + 2] * h[8 + c] + (c == 3 ? v[r * 4 + 3] : 0.0f);
	for (int r = 0; r < 3; r++) {
		for (int c = 0; c < 3; c++) // (the view's turn is a rotation: its inverse is it turned over)
			move[r * 4 + c] = tmp[r * 4] * v[c * 4] + tmp[r * 4 + 1] * v[c * 4 + 1] + tmp[r * 4 + 2] * v[c * 4 + 2];
		move[r * 4 + 3] = tmp[r * 4 + 3] - (move[r * 4] * v[3] + move[r * 4 + 1] * v[7] + move[r * 4 + 2] * v[11]);
	}
	GXPC_SetObjectCut(plane, move, s_cutNow->inside);
}

extern "C" int port_ext_shape_again(void)
{
	if (!s_cutNow || s_cutHalf)
		return 0;
	s_cutHalf = 1;
	cutBegin();
	return 1;
}

extern "C" int port_ext_shape_tint_begin(const void* packet)
{
	if (!s_tintCount || !GXPC_SetObjectTint)
		return 0;
	const char* p = (const char*)packet;
	for (int i = 0; i < s_tintCount; i++) {
		if (p >= s_tints[i].begin && p < s_tints[i].end) {
			if (GXPC_SetObjectTintCover)
				GXPC_SetObjectTintCover(s_tints[i].cover);
			GXPC_SetObjectTint(s_tints[i].rgba);
			if (GXPC_SetObjectAlpha)
				GXPC_SetObjectAlpha(s_tints[i].alpha);
			if (s_tints[i].cut) {
				s_cutNow  = &s_cuts[s_tints[i].cut - 1];
				s_cutHalf = 0;
				cutBegin();
			}
			if (s_tints[i].bite)
				biteBegin(s_bites[s_tints[i].bite - 1]);
			return 1;
		}
	}
	return 0;
}

extern "C" void port_ext_shape_tint_end(void)
{
	if (s_cutNow && GXPC_SetObjectCut)
		GXPC_SetObjectCut(0, 0, 0);
	s_cutNow = 0;
	if (s_biteNow && GXPC_SetObjectBite)
		GXPC_SetObjectBite(0, 0, 0, 0, 0, 0, 0);
	s_biteNow = false;
	if (GXPC_SetObjectTint)
		GXPC_SetObjectTint(0);
	if (GXPC_SetObjectTintCover)
		GXPC_SetObjectTintCover(0);
	if (GXPC_SetObjectAlpha)
		GXPC_SetObjectAlpha(1.0f);
}

void* port_ext_damage_source; // C linkage: declared so in port_ext.h
int port_ext_death_cause;      // C linkage: declared so in port_ext.h
int port_ext_stage_change_by;  // C linkage: declared so in port_ext.h
int port_ext_coin_event_id = -1; // C linkage: declared so in port_ext.h
