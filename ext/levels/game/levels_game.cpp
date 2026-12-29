// Custom levels (ext/levels/README.md): a level made in the World editor, kept in a folder of its
// own, played in a stage slot the disc leaves empty (the developers' "scale" area: its scene files
// are not on the disc), so no stage of the game is replaced. Its Shines, blue coins and coin record
// are its own, kept per save file in a file next to the memory card's, never in the save file.
//
// A level's folder: level.ini (id, name, author, description) and stage0.szs ... stage19.szs, each
// an episode of the slot's area (a level and the levels its stage exits lead to). SMS_LEVEL names
// the folder to open as the game starts (the World editor's Play), port_levels_open one later.
#include "port_ext.h"
#include "sms_mod.h"

extern "C" const char* port_language_code(void);
extern "C" int port_text_in_letters(const char* utf8, char* out, int size); // platform/misc/language.cpp

#include <JSystem/JDrama/JDRNameRefGen.hpp>
#include <System/Application.hpp>
#include <System/FlagManager.hpp>
#include <System/MarDirector.hpp>
#include <MoveBG/Item.hpp>
#include <Player/MarioAccess.hpp>
#include <System/ScenarioArchiveName.hpp>
#include <JSystem/JKernel/JKRHeap.hpp>
#include <dolphin/os.h>
#include <ctype.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/stat.h>
#include <dirent.h>
#ifdef _WIN32
#include <direct.h>
#else
#include <unistd.h>
#endif
#include <algorithm>
#include <set>
#include <string>
#include <vector>

#include "port_host_alloc.h"

// Kept in malloc's memory, not the stage's JKR heap: these outlive stages (port_host_alloc.h).
typedef PortHostString Str;
typedef std::set<int, std::less<int>, PortHostAlloc<int> > IntSet;

extern "C" int port_dvd_lay_file(const char* path, const char* host);
extern "C" int sms_ach_store_eclipse(void); // (ext/achievements) this build is Super Mario Eclipse
extern "C" int port_dvd_exists(const char* path);
extern "C" const char* port_card_dir(void);
extern "C" void port_log(const char* fmt, ...);
extern "C" int port_levels_open(const char* dir);
extern "C" void port_levels_close(void);
extern "C" int port_levels_area(void);
extern "C" int modg_player_set_fludd(int has);

namespace {

struct Level {
	Str dir, id, name, author, description;
	Str title; // its name when `name` is in a language pack's own letters (only the game's font can show those)
	int shines, blues; // how many it has (level.ini's, as the World editor counts them), 0 not known
	// its episodes (level.ini's episodes, episodeN and episodeN_shine): stages 0..episodes-1, each
	// with a name and the Shine that is its own (-1 none); 0 or 1: no episode select
	int episodes;
	Str episodeName[8];
	int episodeShine[8];
	int music; // the world whose music it plays (level.ini's music: its area), -1 the slot's own
	// level.ini's stage_objects: the level uses its stages' own objects, so what the game loads for
	// them only in their own world (Bianco Hills' material table) is loaded in the level too
	int stageObjects;
	// level.ini's no_fludd: the stages (0 its first) where Mario has no FLUDD, as in the secret levels
	unsigned noFludd;
	Level() : shines(0), blues(0), episodes(0), music(-1), stageObjects(0), noFludd(0)
	{
		for (int i = 0; i < 8; i++)
			episodeShine[i] = -1;
	}
};
Level s_level;

// level.ini's music: a world by name, as its area number (the game's music for each, MSoundMainSide)
int musicArea(const Str& name)
{
	static const struct { const char* name; int area; } worlds[] = {
		{"airstrip", 0}, {"plaza", 1}, {"bianco", 2}, {"ricco", 3}, {"gelato", 4}, {"pinna-beach", 5},
		{"sirena", 6}, {"hotel", 7}, {"pianta", 8}, {"noki", 9}, {"pinna", 13}, {"casino", 14},
		{"title", 15}, {"undersea", 16}, {"secret", 31}, {"corona", 52}, {"boss", 55},
	};
	for (size_t i = 0; i < sizeof worlds / sizeof worlds[0]; i++)
		if (name == worlds[i].name)
			return worlds[i].area;
	if (!name.empty())
		port_log("[levels] music: no world named %s (airstrip, plaza, bianco, ricco, gelato, pinna-beach, sirena, hotel, pianta, noki, pinna, casino, title, undersea, secret, corona, boss)\n", name.c_str());
	return -1;
}
bool s_open, s_tried;
int s_area = -2;                  // the slot's area (-1: none found), worked out once
std::vector<Str, PortHostAlloc<Str> > s_scenes; // its episodes' scene files, "/data/scene/scale0.szs"
const int kSlotStages = 20; // how many stages a level can have (the launcher reads this)

// A custom level's area counts as Delfino Plaza's world (SMS_getShineStage), so its Shines take the
// game's Shine flags and its blue coins the plaza's: those flags are the level's own while Mario is
// in it, and the file's are kept aside.
const unsigned kShines = 0x10000, kShineCount = 120;
const unsigned kBlues = 0x10078, kBlueCount = 50;
const unsigned kFirst = kShines, kLast = kBlues + kBlueCount; // [kFirst, kLast)
const unsigned kShineTotal = 0x40000, kBlueTotal = 0x40001;
bool s_in;     // Mario is in the level: its flags in the file's place
bool s_guard;  // this extension is changing flags itself
int s_file[kLast - kFirst], s_fileShines, s_fileBlues, s_fileRecord;
IntSet s_shines, s_blues; // the level's own, for this save file
int s_record;
int s_saveFile = -9;
// after a Shine: the level's next episode (port_levels_set_after_shine, a mod's choice), and whether
// one was got on this stage
bool s_afterShineNext, s_shineHere;
int s_gotCount;      // special Shines got this run (the HUD shows them when one more is)

unsigned recordFlag() { return 0x20005 + (unsigned)s_area; } // TFlagManager::incGoldCoinFlag's

Str trim(Str s)
{
	while (!s.empty() && isspace((unsigned char)s[s.size() - 1]))
		s.erase(s.size() - 1);
	size_t i = 0;
	while (i < s.size() && isspace((unsigned char)s[i]))
		i++;
	return s.substr(i);
}

bool isFile(const Str& p)
{
	struct stat st;
	return stat(p.c_str(), &st) == 0 && !(st.st_mode & S_IFDIR);
}

// The slot: the first area whose episodes' scene files the disc doesn't have, the "scale" area by
// preference (TApplication's stage table, unk30).
void findArea()
{
	if (s_area != -2 || !gpApplication.unk30)
		return;
	s_area = -1;
	TNameRefPtrAryT<TNameRefAryT<TScenarioArchiveName> >& stages = *gpApplication.unk30;
	int fallback = -1;
	for (int a = 0; a < (int)stages.getChildren().size(); a++) {
		TNameRefAryT<TScenarioArchiveName>* episodes = stages.getChildren()[a];
		if (a == 15 || !episodes || episodes->getChildren().size() < 2)
			continue;
		std::vector<Str, PortHostAlloc<Str> > scenes;
		bool missing = true;
		for (size_t e = 0; e < episodes->getChildren().size(); e++) {
			const char* arc = episodes->getChildren()[e].mArcName;
			Str base = arc ? arc : "";
			size_t dot = base.rfind('.');
			if (dot != Str::npos)
				base = base.substr(0, dot);
			if (base.empty() || base == "none" || base == "option") {
				missing = false;
				break;
			}
			const Str p = "/data/scene/" + base;
			if (port_dvd_exists((p + ".szs").c_str()) || port_dvd_exists((p + ".arc").c_str())) {
				missing = false;
				break;
			}
			scenes.push_back(p + ".szs");
		}
		if (!missing)
			continue;
		if (scenes[0].find("/scale") != Str::npos || fallback < 0) {
			fallback = a;
			s_scenes = scenes;
			if (scenes[0].find("/scale") != Str::npos)
				break;
		}
	}
	s_area = fallback;
	// room for kSlotStages stages (a level's episodes and its sublevels' versions), not only the slot's own 10: more
	// episodes in its table, each a scene file the disc doesn't have either (scale10.szs...), laid over like the rest
	if (s_area >= 0 && (int)s_scenes.size() < kSlotStages) {
		TNameRefAryT<TScenarioArchiveName>* episodes = stages.getChildren()[s_area];
		const Str last = s_scenes.back();
		size_t digits = last.rfind('.');
		size_t start = digits;
		while (start > 0 && isdigit((unsigned char)last[start - 1]))
			start--;
		const Str dir = last.substr(0, last.rfind('/') + 1), stem = last.substr(last.rfind('/') + 1, start - last.rfind('/') - 1);
		// (the table lives as long as the game: grown from the system heap, not a stage's)
		JKRHeap* was = JKRHeap::getSystemHeap()->becomeCurrentHeap();
		episodes->reserve(kSlotStages);
		for (int e = (int)s_scenes.size(); e < kSlotStages; e++) {
			char name[64];
			snprintf(name, sizeof name, "%s%d.szs", stem.c_str(), e);
			if (port_dvd_exists((dir + name).c_str()))
				break; // (a disc that has it after all: no more)
			TScenarioArchiveName more = episodes->getChildren()[episodes->size() - 1];
			// its name as the slot's own are written (scale9.arc: the game makes the .szs it loads from that),
			// not "scale10.szs", which the game loaded wrongly (stage 11 of a level crashed as its objects loaded)
			const char* lastArc = more.mArcName ? more.mArcName : "";
			const char* ext = strrchr(lastArc, '.');
			char arc[64];
			snprintf(arc, sizeof arc, "%s%d%s", stem.c_str(), e, ext ? ext : ".szs");
			char* kept = (char*)malloc(strlen(arc) + 1); // (for as long as the game runs)
			strcpy(kept, arc);
			more.mArcName = kept;
			episodes->push_back(more);
			s_scenes.push_back(dir + name);
		}
		was->becomeCurrentHeap();
	}
	if (s_area >= 0)
		port_log("[levels] custom levels play in area %d (%d episodes)\n", s_area, (int)s_scenes.size());
	else
		port_log("[levels] no free stage slot for custom levels\n");
}

// ---------------------------------------------------------------- the level's own save

void makeDir(const Str& dir)
{
#ifdef _WIN32
	_mkdir(dir.c_str());
#else
	mkdir(dir.c_str(), 0755);
#endif
}

// The levels' saves: <memory card folder>-mods/custom-levels, with the mods' saves, so the launcher
// backs them up and syncs them with the card (it allows nothing but card files in the card's own
// folder). Saves an earlier build put in <memory card folder>/levels are moved there once.
Str levelsDir()
{
	const char* card = port_card_dir();
	const Str base = Str(card ? card : ".");
	const Str dir  = base + "-mods/custom-levels";
	static bool s_made;
	if (!s_made) {
		s_made = true;
		makeDir(base + "-mods");
		makeDir(dir);
		const Str old = base + "/levels";
		if (DIR* d = opendir(old.c_str())) {
			while (dirent* e = readdir(d))
				if (e->d_name[0] != '.')
					rename((old + "/" + e->d_name).c_str(), (dir + "/" + e->d_name).c_str());
			closedir(d);
#ifdef _WIN32
			_rmdir(old.c_str());
#else
			rmdir(old.c_str());
#endif
		}
	}
	return dir;
}

// A level's save is the save file's ("<id>-a.txt"), and in Super Mario Eclipse its own beside it
// ("<id>-a.eclipse.txt"): Eclipse's save files are other games than Sunshine's on the same card.
const char* saveTail()
{
	static char tail[24];
	snprintf(tail, sizeof tail, "-%c%s.txt", gpApplication.mSaveFile >= 0 && gpApplication.mSaveFile <= 2 ? 'a' + gpApplication.mSaveFile : 'x',
	         sms_ach_store_eclipse() ? ".eclipse" : "");
	return tail;
}

Str savePath()
{
	return levelsDir() + "/" + s_level.id + saveTail();
}

void loadSave()
{
	s_shines.clear();
	s_blues.clear();
	s_record = 0;
	s_saveFile = gpApplication.mSaveFile;
	FILE* f = fopen(savePath().c_str(), "r");
	if (!f)
		return;
	char word[16];
	int n;
	while (fscanf(f, "%15s %d", word, &n) == 2) {
		if (!strcmp(word, "shine") && n >= 0 && n < (int)kShineCount)
			s_shines.insert(n);
		else if (!strcmp(word, "blue") && n >= 0 && n < (int)kBlueCount)
			s_blues.insert(n);
		else if (!strcmp(word, "coins") && n > s_record)
			s_record = n;
	}
	fclose(f);
}

int s_special = -1; // the special Shines of every custom level, for this save file (-1: count again)
void writeSave()
{
	s_special = -1;
	FILE* f = fopen(savePath().c_str(), "w");
	if (!f)
		return;
	for (IntSet::const_iterator i = s_shines.begin(); i != s_shines.end(); ++i)
		fprintf(f, "shine %d\n", *i);
	for (IntSet::const_iterator i = s_blues.begin(); i != s_blues.end(); ++i)
		fprintf(f, "blue %d\n", *i);
	if (s_record > 0)
		fprintf(f, "coins %d\n", s_record);
	fclose(f);
}

// ---------------------------------------------------------------- in and out

bool levelHas(unsigned flag)
{
	if (flag >= kShines && flag < kShines + kShineCount)
		return s_shines.count((int)(flag - kShines)) != 0;
	if (flag >= kBlues && flag < kBlues + kBlueCount)
		return s_blues.count((int)(flag - kBlues)) != 0;
	return false;
}

void enter()
{
	if (s_in)
		return;
	TFlagManager* fm = TFlagManager::getInstance();
	if (!fm)
		return;
	loadSave();
	s_guard = true;
	for (unsigned f = kFirst; f < kLast; f++) {
		s_file[f - kFirst] = fm->getFlag(f);
		fm->setFlag(f, levelHas(f) ? 1 : 0);
	}
	// (the Shine and blue coin counts stay the file's: the HUD counts the game's own Shines, and the
	// level's on a row of their own, port_levels_special_total)
	s_fileShines = fm->getFlag(kShineTotal);
	s_fileBlues  = fm->getFlag(kBlueTotal);
	s_fileRecord = fm->getFlag(recordFlag());
	fm->setFlag(recordFlag(), s_record);
	s_guard = false;
	s_in    = true;
	port_log("[levels] in %s: %d Shines, %d blue coins of its own\n", s_level.title.c_str(), (int)s_shines.size(), (int)s_blues.size());
}

void leave()
{
	if (!s_in)
		return;
	TFlagManager* fm = TFlagManager::getInstance();
	s_in = false;
	if (!fm)
		return;
	s_guard = true;
	for (unsigned f = kFirst; f < kLast; f++)
		fm->setFlag(f, s_file[f - kFirst]);
	fm->setFlag(kShineTotal, s_fileShines);
	fm->setFlag(kBlueTotal, s_fileBlues);
	fm->setFlag(recordFlag(), s_fileRecord);
	s_guard = false;
	port_log("[levels] left %s: the save file's Shines back\n", s_level.title.c_str());
}

// The file's flags put back for a save to the card and back out after it (TFlagManager::save,
// saveSuccess), so a save made in a custom level saves the file as it is outside.
int s_swap[kLast - kFirst], s_swapShines, s_swapBlues, s_swapRecord;
void flagsSaving(int begin)
{
	if (!s_in)
		return;
	TFlagManager* fm = TFlagManager::getInstance();
	if (begin)
		port_log("[levels] saving in %s: the file's Shines saved, not the level's\n", s_level.title.c_str());
	s_guard = true;
	if (begin) {
		for (unsigned f = kFirst; f < kLast; f++) {
			s_swap[f - kFirst] = fm->getFlag(f);
			fm->setFlag(f, s_file[f - kFirst]);
		}
		s_swapShines = fm->getFlag(kShineTotal), s_swapBlues = fm->getFlag(kBlueTotal), s_swapRecord = fm->getFlag(recordFlag());
		fm->setFlag(kShineTotal, s_fileShines), fm->setFlag(kBlueTotal, s_fileBlues), fm->setFlag(recordFlag(), s_fileRecord);
	} else {
		for (unsigned f = kFirst; f < kLast; f++)
			fm->setFlag(f, s_swap[f - kFirst]);
		fm->setFlag(kShineTotal, s_swapShines), fm->setFlag(kBlueTotal, s_swapBlues), fm->setFlag(recordFlag(), s_swapRecord);
	}
	s_guard = false;
}

// A Shine, blue coin or coin record got in the level: the level's, kept at once.
int flagChange(unsigned flag, int old, int* value)
{
	// (a Shine's flags while a level is open logged, the Shine count too, Super Mario Eclipse's
	// extended Shines (BetterSunshineEngine: 0x60040 on) as well, to see where each one goes)
	if (s_open && !s_guard && ((flag >= kShines && flag < kShines + kShineCount) || flag == kShineTotal || (flag >= 0x60040 && flag < 0x60400)))
		port_log("[levels] Shine flag %#x: %d to %d (%s)\n", flag, old, *value, s_in ? "the level's" : "not in the level: the file's");
	if (!s_in || s_guard)
		return 0;
	if (flag == kShineTotal || flag == kBlueTotal)
		return 1; // a Shine or blue coin of the level's: not one of the file's
	if (flag >= kShines && flag < kShines + kShineCount && *value) {
		s_shineHere = true;
		if (s_shines.insert((int)(flag - kShines)).second) {
			writeSave();
			s_gotCount++; // the HUD shows the special Shines for a while
		}
	} else if (flag >= kBlues && flag < kBlues + kBlueCount && *value) {
		if (s_blues.insert((int)(flag - kBlues)).second)
			writeSave();
	} else if (flag == recordFlag() && *value > s_record) {
		s_record = *value;
		writeSave();
	}
	return 0;
}

int s_lastEpisode; // the episode of the level last played (its sublevels' ways back lead there)
void stageLoading(int area, int episode)
{
	(void)area;
	s_shineHere = false;
	TGameSequence& cur = gpApplication.mCurrArea;
	if (s_open)
		port_log("[levels] stage loading: area %d episode %d (levels' area %d, %s)\n", (int)cur.unk0, (int)cur.unk1, s_area,
		         cur.unk0 == s_area ? "the level" : "not the level");
	if (s_open && s_area >= 0 && cur.unk0 == s_area) {
		if (episode >= 0 && episode < s_level.episodes)
			s_lastEpisode = episode;
		enter();
		// the episode chosen, as the episode select sets it (the title card and the pause menu name it from this):
		// the next episode after a Shine kept the first's name
		if (s_level.episodes > 1 && cur.unk1 < s_level.episodes)
			if (TFlagManager* fm = TFlagManager::getInstance())
				fm->setFlag(0x40003, cur.unk1);
	} else
		leave();
}

// A level with episodes: the way back from one of its sublevels (stage exits to its first stage)
// leads to the episode Mario came from.
void chooseNextStage()
{
	TGameSequence& next = gpApplication.mNextArea;
	const TGameSequence& cur = gpApplication.mCurrArea;
	if (!s_open || s_level.episodes < 2 || cur.unk0 != s_area)
		return;
	// leaving after a Shine, with the next episode chosen: the next one whose Shine Mario lacks (after
	// this one, then from the first), else back as before
	if (s_afterShineNext && s_shineHere && next.unk0 != s_area && cur.unk1 < s_level.episodes) {
		for (int i = 1; i < s_level.episodes; i++) {
			const int e = (cur.unk1 + i) % s_level.episodes;
			if (s_level.episodeShine[e] >= 0 && s_shines.count(s_level.episodeShine[e]))
				continue;
			next.unk0 = (u8)s_area;
			next.unk1 = (u8)e;
			port_log("[levels] after the Shine: episode %d of %s\n", e + 1, s_level.title.c_str());
			return;
		}
		port_log("[levels] after the Shine: every episode of %s got, back\n", s_level.title.c_str());
	}
	if (next.unk0 != s_area)
		return;
	if (next.unk1 == 0 && cur.unk1 >= s_level.episodes && cur.unk1 != 0xFF)
		next.unk1 = (u8)s_lastEpisode;
}

// Its episodes, for the episode select (port_ext.h's areaEpisodes)
int areaEpisodes(int area)
{
	return s_open && area == s_area && s_level.episodes > 1 ? s_level.episodes : 0;
}
// how well a level.ini key's language fits the game's (lower case, without "-eclipse"): 2 the same, 1 the same
// language ("pt" for "pt-br"), 0 not
static int languageFit(const Str& code, const Str& lang)
{
	if (code.empty() || lang.empty())
		return 0;
	if (code == lang)
		return 2;
	return code.substr(0, code.find('-')) == lang.substr(0, lang.find('-')) ? 1 : 0;
}

const char* areaEpisodeName(int area, int episode)
{
	if (!areaEpisodes(area) || episode < 0 || episode >= s_level.episodes)
		return nullptr;
	// none in its sublevels (stages after its episodes)
	const TGameSequence& cur = gpApplication.mCurrArea;
	if (cur.unk0 == s_area && cur.unk1 != 0xFF && cur.unk1 >= s_level.episodes)
		return nullptr;
	return s_level.episodeName[episode].empty() ? nullptr : s_level.episodeName[episode].c_str();
}
// Mario lost a life with lives left (port_ext.h's missNextArea): with the next episode chosen
// (port_levels_set_after_shine) the stage he was on starts again, not Delfino Plaza
void missNextArea()
{
	const TGameSequence& cur = gpApplication.mCurrArea;
	if (!s_afterShineNext || !s_open || s_area < 0 || cur.unk0 != s_area || cur.unk1 == 0xFF)
		return;
	gpApplication.mNextArea.set(cur.unk0, cur.unk1, cur.unk2);
	port_log("[levels] a life lost: stage %d of %s again\n", cur.unk1 + 1, s_level.title.c_str());
}

// Mario lost his last life (port_ext.h's takeGameOver): with the stage again chosen, no game over
// screen: three lives, as the game gives after one, and the stage again (missNextArea)
int takeGameOver()
{
	const TGameSequence& cur = gpApplication.mCurrArea;
	if (!s_afterShineNext || !s_open || s_area < 0 || cur.unk0 != s_area || cur.unk1 == 0xFF)
		return 0;
	if (TFlagManager* fm = TFlagManager::getInstance())
		fm->setFlag(0x20001, 3);
	port_log("[levels] game over in %s: three lives, the stage again\n", s_level.title.c_str());
	return 1;
}

// The world whose music it plays (port_ext.h's areaMusic), its episode's as that world has it
int areaMusic(int area)
{
	return s_open && area == s_area ? s_level.music : -1;
}

int areaEpisodeGot(int area, int episode)
{
	if (!areaEpisodes(area) || episode < 0 || episode >= s_level.episodes || s_level.episodeShine[episode] < 0)
		return 0;
	if (!s_in)
		loadSave(); // the level's own save for this save file
	return s_shines.count(s_level.episodeShine[episode]) != 0;
}

Str s_upper;
const char* stageName(int area)
{
	if (!s_open || area != s_area || s_level.name.empty())
		return nullptr;
	return s_upper.c_str();
}

// The 8 red coins' Shine: a Shine the World editor set to come out after the stage's 8 red coins (named
// シャイン（赤コイン用）, kind "demo": not out until then) comes out over Mario as the eighth is taken (the game's own
// stages do it in their scripts, which a level has none of). The count is a stage flag, so a new stage starts again.
static const char kRedCoinShine[] = "\x83\x56\x83\x83\x83\x43\x83\x93\x81\x69\x90\xd4\x83\x52\x83\x43\x83\x93\x97\x70\x81\x6a";
bool s_redShineOut = false;
void redCoinShine()
{
	if (!s_open || s_area < 0 || gpApplication.mCurrArea.unk0 != s_area || !SMSGetMarDirector() || !gpMarioPos
	    || !JDrama::TNameRefGen::instance || !JDrama::TNameRefGen::instance->getRootNameRef())
		return;
	if (TFlagManager::getInstance()->getFlag(0x60000) < 8) {
		s_redShineOut = false;
		return;
	}
	if (s_redShineOut)
		return;
	s_redShineOut = true;
	TShine* shine = JDrama::TNameRefGen::search<TShine>(kRedCoinShine);
	if (!shine)
		return;
	shine->mPosition.set(gpMarioPos->x, gpMarioPos->y + 250.0f, gpMarioPos->z);
	shine->appearSimple(60);
}

void frame()
{
	// a stage of the open level without FLUDD (no_fludd): taken each frame there (his next stage gives it back)
	if (s_open && s_level.noFludd && s_area >= 0 && gpApplication.mCurrArea.unk0 == s_area && gpApplication.mCurrArea.unk1 < 32
	    && (s_level.noFludd >> gpApplication.mCurrArea.unk1 & 1))
		modg_player_set_fludd(0);
	redCoinShine();
	if (s_tried || !gpApplication.unk30)
		return;
	s_tried = true;
	findArea();
	if (const char* dir = getenv("SMS_LEVEL"))
		if (*dir)
			port_levels_open(dir);
}

PortExtension s_extension;

struct Register {
	Register()
	{
		s_extension.name         = "levels";
		s_extension.frame        = frame;
		s_extension.stageLoading = stageLoading;
		s_extension.flagChange   = flagChange;
		s_extension.flagsSaving  = flagsSaving;
		s_extension.stageName    = stageName;
		s_extension.chooseNextStage = chooseNextStage;
		s_extension.areaEpisodes    = areaEpisodes;
		s_extension.areaEpisodeName = areaEpisodeName;
		s_extension.areaEpisodeGot  = areaEpisodeGot;
		s_extension.areaMusic       = areaMusic;
		s_extension.missNextArea    = missNextArea;
		s_extension.takeGameOver    = takeGameOver;
		port_ext_register(&s_extension);
	}
} s_register;

} // namespace

// Opens the level in folder `dir`: its stages laid over the slot's scene files, for the next
// stage load there. 0 if it has none or there is no slot. A level open before is closed.
extern "C" int port_levels_open(const char* dir)
{
	findArea();
	if (s_area < 0 || !dir || !*dir)
		return 0;
	port_levels_close();
	Level l;
	l.dir = dir;
	while (!l.dir.empty() && (l.dir[l.dir.size() - 1] == '/' || l.dir[l.dir.size() - 1] == '\\'))
		l.dir.erase(l.dir.size() - 1);
	size_t cut = l.dir.find_last_of("/\\");
	l.id = cut == Str::npos ? l.dir : l.dir.substr(cut + 1);
	if (FILE* f = fopen((l.dir + "/level.ini").c_str(), "r")) {
		// the game's language (settings.txt's), lower case, without Eclipse's "-eclipse": a name, description or
		// episode name may be given in it too ("name.sv", "description.pt-br", "episode0.de"), the closest one kept
		Str lang;
		for (const char* c = port_language_code(); c && *c; c++)
			lang += (char)tolower((unsigned char)*c);
		if (lang.size() > 8 && lang.compare(lang.size() - 8, 8, "-eclipse") == 0)
			lang.erase(lang.size() - 8);
		int nameFit = 0, descriptionFit = 0, episodeFit[8] = {0};
		Str ownName;
		char line[1024];
		while (fgets(line, sizeof line, f)) {
			Str s = line;
			size_t eq = s.find('=');
			if (eq == Str::npos || s[0] == '#' || s[0] == ';')
				continue;
			Str k = trim(s.substr(0, eq)), v = trim(s.substr(eq + 1));
			// a text in a language whose letters only its pack's fonts have ("name_ru", "episode0_zh"; an older game
			// doesn't look at these keys): with a pack that has them all, else the text in English
			const size_t under = k.rfind('_');
			if (under != Str::npos && languageFit(k.substr(under + 1), lang)) {
				const Str base = k.substr(0, under);
				char own[1024];
				if (port_text_in_letters(v.c_str(), own, (int)sizeof own) > 0) {
					if (base == "name")
						ownName = own;
					else if (base.size() == 8 && base.compare(0, 7, "episode") == 0 && base[7] >= '0' && base[7] <= '7')
						l.episodeName[base[7] - '0'] = own, episodeFit[base[7] - '0'] = 3;
				}
				continue;
			}
			// UTF-8 as the game's fonts have it (one byte a letter)
			{
				char shown[1024];
				port_text_for_game(v.c_str(), shown, (int)sizeof shown);
				v = shown;
			}
			const size_t dot = k.find('.');
			if (dot != Str::npos) { // a text in a language
				const Str base = k.substr(0, dot);
				const int fit  = languageFit(k.substr(dot + 1), lang);
				if (base == "name" && fit > nameFit)
					l.name = v, nameFit = fit;
				else if (base == "description" && fit > descriptionFit)
					l.description = v, descriptionFit = fit;
				else if (base.size() == 8 && base.compare(0, 7, "episode") == 0 && base[7] >= '0' && base[7] <= '7' &&
				         fit > episodeFit[base[7] - '0'])
					l.episodeName[base[7] - '0'] = v, episodeFit[base[7] - '0'] = fit;
				continue;
			}
			if (k == "id" && !v.empty())
				l.id = v;
			else if (k == "name" && !nameFit)
				l.name = v;
			else if (k == "author")
				l.author = v;
			else if (k == "description" && !descriptionFit)
				l.description = v;
			else if (k == "shines")
				l.shines = atoi(v.c_str());
			else if (k == "blue_coins")
				l.blues = atoi(v.c_str());
			else if (k == "music")
				l.music = musicArea(v);
			else if (k == "no_fludd") {
				for (const char* c = v.c_str(); *c;) {
					const int n = atoi(c);
					if (n >= 0 && n < 32)
						l.noFludd |= 1u << n;
					while (*c && *c != ',')
						c++;
					if (*c == ',')
						c++;
				}
			} else if (k == "stage_objects")
				l.stageObjects = atoi(v.c_str()) ? 1 : 0;
			else if (k == "episodes")
				l.episodes = atoi(v.c_str()) < 0 ? 0 : atoi(v.c_str()) > 8 ? 8 : atoi(v.c_str());
			else if (k.size() >= 8 && k.compare(0, 7, "episode") == 0 && k[7] >= '0' && k[7] <= '7') {
				const int e = k[7] - '0';
				if (k.size() == 8 && !episodeFit[e])
					l.episodeName[e] = v;
				else if (k.compare(8, Str::npos, "_shine") == 0)
					l.episodeShine[e] = atoi(v.c_str());
			}
		}
		fclose(f);
		l.title = l.name;
		if (!ownName.empty())
			l.name = ownName;
	}
	if (l.episodes > (int)s_scenes.size())
		l.episodes = (int)s_scenes.size();
	for (size_t i = 0; i < l.id.size(); i++)
		if (!isalnum((unsigned char)l.id[i]) && l.id[i] != '-' && l.id[i] != '_')
			l.id[i] = '-';
	int stages = 0;
	for (size_t e = 0; e < s_scenes.size(); e++) {
		char name[32];
		snprintf(name, sizeof name, "/stage%d.szs", (int)e);
		const Str host = l.dir + name;
		if (isFile(host) && port_dvd_lay_file(s_scenes[e].c_str(), host.c_str()))
			stages++;
	}
	if (!stages) {
		port_log("[levels] %s: no stage0.szs (or any stage) in it\n", l.dir.c_str());
		return 0;
	}
	// another level opened while Mario is in one (Map Teleport's Custom levels page, from the level itself): the one
	// he was in left first, its Shines and the file's put back, so the next one's are read from its own save (it
	// kept the last one's, so every Shine of it showed as not got, and one got there went to the wrong level's)
	if (s_in)
		leave();
	s_level = l;
	s_open  = true;
	s_upper.clear();
	for (size_t i = 0; i < s_level.name.size(); i++)
		s_upper += (char)toupper((unsigned char)s_level.name[i]);
	port_log("[levels] opened %s (%s): %d stage(s), area %d\n", s_level.title.empty() ? s_level.id.c_str() : s_level.title.c_str(),
	         s_level.dir.c_str(), stages, s_area);
	return 1;
}

extern "C" void port_levels_close(void)
{
	if (!s_open)
		return;
	for (size_t i = 0; i < s_scenes.size(); i++)
		port_dvd_lay_file(s_scenes[i].c_str(), 0);
	s_open = false;
}

// The custom levels' area (-1 if none), for warping there.
extern "C" int port_levels_area(void)
{
	findArea();
	return s_area;
}

// The level Mario is in (1) or not (0); its name; what of its own he has and how many it has.
extern "C" int port_levels_in(void) { return s_in ? 1 : 0; }
// A level whose level.ini asks for its stages' own objects (stage_objects) is being played (1) or not (0).
extern "C" int port_levels_stage_objects(void) { return s_in && s_level.stageObjects ? 1 : 0; }
extern "C" const char* port_levels_name(void) { return s_open ? s_upper.c_str() : ""; }
extern "C" void port_levels_counts(int* shines, int* allShines, int* blues, int* allBlues)
{
	if (shines)
		*shines = (int)s_shines.size();
	if (allShines)
		*allShines = s_level.shines > (int)s_shines.size() ? s_level.shines : (int)s_shines.size();
	if (blues)
		*blues = (int)s_blues.size();
	if (allBlues)
		*allBlues = s_level.blues > (int)s_blues.size() ? s_level.blues : (int)s_blues.size();
}
// A save file flag as the file has it, its own where the level has put its own in their place.
extern "C" int port_levels_file_flag(unsigned flag)
{
	TFlagManager* fm = TFlagManager::getInstance();
	if (s_in && flag >= kFirst && flag < kLast)
		return s_file[flag - kFirst];
	if (s_in && flag == kShineTotal)
		return s_fileShines;
	if (s_in && flag == kBlueTotal)
		return s_fileBlues;
	return fm ? fm->getFlag(flag) : 0;
}

// Every custom level's special Shines got with this save file (the levels' files next to the
// memory card), for the HUD's row of them.
extern "C" int port_levels_special_total(void)
{
	static int s_forFile = -9;
	if (s_forFile != gpApplication.mSaveFile)
		s_special = -1, s_forFile = gpApplication.mSaveFile;
	if (s_special >= 0)
		return s_special;
	s_special = 0;
	const Str dir = levelsDir();
	const Str tailStr = saveTail();
	const char* tail  = tailStr.c_str();
	if (DIR* d = opendir(dir.c_str())) {
		while (dirent* e = readdir(d)) {
			const Str n = e->d_name;
			if (n.size() <= strlen(tail) || n.compare(n.size() - strlen(tail), strlen(tail), tail) != 0)
				continue;
			if (FILE* f = fopen((dir + "/" + n).c_str(), "r")) {
				char word[16];
				int v;
				while (fscanf(f, "%15s %d", word, &v) == 2)
					if (!strcmp(word, "shine"))
						s_special++;
				fclose(f);
			}
		}
		closedir(d);
	}
	return s_special;
}

// How many special Shines were got since the game started: the HUD shows its row of them once the
// HUD is back after one more (the Shine's own scene and the stage it leads to come first).
extern "C" int port_levels_special_got(void) { return s_gotCount; }

// ---------------------------------------------------------------- the levels installed

namespace {

struct Installed {
	Str folder, id, name, author, description;
	int shines, blues;
};
std::vector<Installed, PortHostAlloc<Installed> > s_installed;

bool byName(const Installed& a, const Installed& b) { return a.name < b.name; }

// A level folder's level.ini, or false.
bool readIni(const Str& folder, Installed& out)
{
	if (!isFile(folder + "/stage0.szs"))
		return false;
	out.folder = folder;
	size_t cut = folder.find_last_of("/\\");
	out.id     = cut == Str::npos ? folder : folder.substr(cut + 1);
	out.name   = out.id;
	out.shines = out.blues = 0;
	if (FILE* f = fopen((folder + "/level.ini").c_str(), "r")) {
		char line[512];
		while (fgets(line, sizeof line, f)) {
			Str t = line;
			size_t eq = t.find('=');
			if (eq == Str::npos || t[0] == '#' || t[0] == ';')
				continue;
			const Str k = trim(t.substr(0, eq)), v = trim(t.substr(eq + 1));
			if (k == "id" && !v.empty())
				out.id = v;
			else if (k == "name" && !v.empty())
				out.name = v;
			else if (k == "author")
				out.author = v;
			else if (k == "description")
				out.description = v;
			else if (k == "shines")
				out.shines = atoi(v.c_str());
			else if (k == "blue_coins")
				out.blues = atoi(v.c_str());
		}
		fclose(f);
	}
	return true;
}

// The levels folder (SMS_LEVELS_DIR, the launcher's), looked through again.
void scan()
{
	s_installed.clear();
	const char* root = getenv("SMS_LEVELS_DIR");
	if (!root || !*root)
		return;
	if (DIR* d = opendir(root)) {
		while (dirent* e = readdir(d)) {
			if (e->d_name[0] == '.')
				continue;
			Installed l;
			if (readIni(Str(root) + "/" + e->d_name, l))
				s_installed.push_back(l);
		}
		closedir(d);
	}
	std::sort(s_installed.begin(), s_installed.end(), byName);
}

void copyText(char* to, size_t n, const Str& from)
{
	snprintf(to, n, "%s", from.c_str());
}

// A level's own save for this save file: how many Shines and blue coins.
void savedCounts(const Str& id, int* shines, int* blues)
{
	*shines = *blues = 0;
	Str clean = id;
	for (size_t i = 0; i < clean.size(); i++)
		if (!isalnum((unsigned char)clean[i]) && clean[i] != '-' && clean[i] != '_')
			clean[i] = '-';
	FILE* f = fopen((levelsDir() + "/" + clean + saveTail()).c_str(), "r");
	if (!f)
		return;
	char word[16];
	int n;
	while (fscanf(f, "%15s %d", word, &n) == 2) {
		if (!strcmp(word, "shine"))
			(*shines)++;
		else if (!strcmp(word, "blue"))
			(*blues)++;
	}
	fclose(f);
}

} // namespace

extern "C" int port_levels_count(void)
{
	scan();
	return (int)s_installed.size();
}

extern "C" int port_levels_info(int index, SmsLevelInfo* out)
{
	if (!out || index < 0 || index >= (int)s_installed.size())
		return 0;
	const uint32_t size = out->size && out->size < sizeof(SmsLevelInfo) ? out->size : (uint32_t)sizeof(SmsLevelInfo);
	SmsLevelInfo info;
	memset(&info, 0, sizeof info);
	const Installed& l = s_installed[index];
	info.size = size;
	copyText(info.id, sizeof info.id, l.id);
	copyText(info.name, sizeof info.name, l.name);
	copyText(info.author, sizeof info.author, l.author);
	copyText(info.description, sizeof info.description, l.description);
	copyText(info.folder, sizeof info.folder, l.folder);
	info.shines     = l.shines;
	info.blue_coins = l.blues;
	savedCounts(l.id, &info.got_shines, &info.got_blue_coins);
	memcpy(out, &info, size);
	return 1;
}

// Mario to the index-th level, as a stage exit takes him: the level opened, the next stage its first.
extern "C" int port_levels_enter(int index)
{
	if (index < 0 || index >= (int)s_installed.size() || !gpMarDirector)
		return 0;
	if (!port_levels_open(s_installed[index].folder.c_str()))
		return 0;
	// a level with episodes: its episode select first (no episode chosen), else its first stage
	if (s_level.episodes > 1)
		gpMarDirector->setNextStage((u16)s_area, 0);
	else
		gpMarDirector->setNextStage((u16)(((s_area + 1) << 8) | 0), 0);
	return 1;
}

extern "C" int port_levels_current(void)
{
	if (!s_in)
		return -1;
	for (size_t i = 0; i < s_installed.size(); i++)
		if (s_installed[i].folder == s_level.dir)
			return (int)i;
	return -1;
}

// 1: after a Shine in a level with episodes the next one whose Shine Mario lacks, and a lost life (the last
// one too: no game over) starts the stage again; 0: back where Mario came from for both, as from a world (api->levels).
extern "C" void port_levels_set_after_shine(int next_episode) { s_afterShineNext = next_episode != 0; }
extern "C" int port_levels_after_shine(void) { return s_afterShineNext ? 1 : 0; }

// The open level's name as written (its level.ini's), or "".
extern "C" const char* port_levels_title(void) { return s_open ? s_level.title.c_str() : ""; }
