// The Mods menu (F1, or SMS_NATIVE_MODS_MENU_KEY): every native mod found,
// whether it loaded (and why not), a switch for each, and the settings mods
// offer (config->add_option). It is drawn with the mods' own drawing, over
// theirs, and has the keyboard and controllers while it is open, so mods need
// no menus or keys of their own for their settings. Its first two rows export
// every mod's settings to a file and import them from one. Typing searches: only the
// mods and settings whose names hold what is typed are listed.
#include "mod_host.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>

#include <algorithm>
#include <string>

using namespace modhost;

namespace {

bool s_open = false;
int s_sel   = 0;   // the selected row
float s_scroll = 0;
uint16_t s_prevButtons = 0;
int s_stickDir = 0, s_stickHeld = 0; // the stick as a d-pad, with repeat
std::string s_said;                   // what the export or the import did, in place of the keys' line
std::string s_search;                 // typed on the keyboard: lists only what matches
// menuPad comes once per displayed frame (the pads are read once a frame), so
// the repeat counts 30 fps frames scaled to the frame rate in force: the first
// repeat after 0.7 s, then every 1/6 s, at 30, 60 and 120 alike.
extern "C" int port_active_frame_rate;
int stickFrames(int frames30) { return frames30 * (port_active_frame_rate > 30 ? port_active_frame_rate / 30 : 1); }

// SDL scancodes (USB HID usages)
enum { kRight = 79, kLeft = 80, kDown = 81, kUp = 82, kReturn = 40, kEscape = 41, kBackspace = 42, kSpace = 44,
       kKpEnter = 88 };

struct Row {
	SmsMod* mod;    // null: one of the menu's own rows
	ModOption* opt; // null: the mod's own row
	int own;        // kOwnRows
};
const char* const kOwnRows[] = {"Export all settings (to a file on the desktop)", "Import settings (the newest exported file)"};

float rowExtra(const Row& r) { return r.mod && !r.opt ? 11.0f : 0.0f; } // a mod's own row: a second line

// `text` holds `query`, letters' case aside (ASCII; other bytes as they are)
bool holds(const std::string& text, const std::string& query)
{
	auto low = [](unsigned char c) { return (char)(c >= 'A' && c <= 'Z' ? c + 32 : c); };
	if (query.size() > text.size())
		return false;
	for (size_t i = 0; i + query.size() <= text.size(); i++) {
		size_t k = 0;
		while (k < query.size() && low(text[i + k]) == low(query[k]))
			k++;
		if (k == query.size())
			return true;
	}
	return false;
}

// Every mod and its settings; while searching, only the settings that match (by
// their name or their choices) under their mod's row. A mod that itself matches
// keeps its row with none of them: by its name, with all its settings when none
// of them match or its whole name is typed.
std::vector<Row> rows()
{
	std::vector<Row> out;
	for (int i = 0; i < 2 && !g_mods.empty(); i++)
		if (s_search.empty() || holds(kOwnRows[i], s_search))
			out.push_back(Row{nullptr, nullptr, i});
	for (SmsMod* m : g_mods) {
		const bool all = s_search.empty() || (holds(m->name, s_search) && holds(s_search, m->name));
		const bool nameHit = all || holds(m->name, s_search);
		std::vector<Row> opts;
		for (int pass = 0; pass < 2 && opts.empty(); pass++) {
			if (pass == 1 && !nameHit)
				break;
			if (m->state == SmsMod::LOADED)
				for (ModOption& o : m->options) {
					bool hit = all || pass == 1 || holds(o.label, s_search);
					for (size_t c = 0; !hit && c < o.choices.size(); c++)
						hit = holds(o.choices[c], s_search);
					if (hit)
						opts.push_back(Row{m, &o, 0});
				}
		}
		if (opts.empty() && !nameHit && !holds(m->description, s_search))
			continue;
		out.push_back(Row{m, nullptr, 0});
		out.insert(out.end(), opts.begin(), opts.end());
	}
	return out;
}

float optionValue(SmsMod* m, const ModOption& o)
{
	bool found;
	const std::string v = settingGet(m, o.key, "", &found);
	return found && !v.empty() ? (float)strtod(v.c_str(), nullptr) : o.desc.def;
}

std::string optionText(SmsMod* m, const ModOption& o)
{
	const float v = optionValue(m, o);
	char buf[64];
	switch (o.desc.type) {
	case SMS_OPTION_BOOL:
		return v != 0 ? "ON" : "OFF";
	case SMS_OPTION_INT:
		snprintf(buf, sizeof buf, "%d", (int)lroundf(v));
		return buf;
	case SMS_OPTION_FLOAT:
		snprintf(buf, sizeof buf, "%.2f", v);
		return buf;
	case SMS_OPTION_CHOICE: {
		const int i = (int)lroundf(v);
		return i >= 0 && i < (int)o.choices.size() ? o.choices[i] : "?";
	}
	case SMS_OPTION_ACTION:
		return "[ GO ]";
	}
	return "";
}

void changed(SmsMod* m, ModOption& o)
{
	if (!o.desc.on_change)
		return;
	SmsMod* prev = setCurrent(m);
	o.desc.on_change(m, o.key.c_str(), o.desc.user);
	setCurrent(prev);
}

// Left (-1), right (+1) or Enter (0) on a row.
void act(const Row& r, int dir)
{
	SmsMod* m = r.mod;
	if (!m) {
		if (!dir) // (Enter only)
			s_said = r.own ? importSettings() : exportSettings();
		return;
	}
	if (!r.opt) {
		// the mod's switch
		setModOff(m, m->state == SmsMod::LOADED);
		return;
	}
	ModOption& o = *r.opt;
	float v      = optionValue(m, o);
	switch (o.desc.type) {
	case SMS_OPTION_BOOL:
		v = v != 0 ? 0 : 1;
		break;
	case SMS_OPTION_INT:
	case SMS_OPTION_FLOAT: {
		if (!dir)
			return;
		const float step = o.desc.step > 0 ? o.desc.step : 1;
		v += dir * step;
		if (o.desc.max > o.desc.min)
			v = std::max(o.desc.min, std::min(o.desc.max, v));
		if (o.desc.type == SMS_OPTION_INT)
			v = roundf(v);
		break;
	}
	case SMS_OPTION_CHOICE: {
		const int n = (int)o.choices.size();
		if (n <= 0)
			return;
		int i = ((int)lroundf(v) + (dir < 0 ? n - 1 : 1)) % n;
		v     = (float)i;
		break;
	}
	case SMS_OPTION_ACTION:
		changed(m, o);
		return;
	}
	char buf[32];
	if (o.desc.type == SMS_OPTION_FLOAT)
		snprintf(buf, sizeof buf, "%g", v);
	else
		snprintf(buf, sizeof buf, "%d", (int)lroundf(v));
	settingSet(m, o.key, buf);
	changed(m, o);
}

void move(int dy)
{
	const int n = (int)rows().size();
	if (n)
		s_sel = (s_sel + dy + n) % n;
}

void press(int what) // 0 up, 1 down, 2 left, 3 right, 4 enter, 5 close
{
	std::vector<Row> r = rows();
	if (s_sel >= (int)r.size())
		s_sel = 0;
	s_said.clear();
	switch (what) {
	case 0: move(-1); break;
	case 1: move(1); break;
	case 2: if (!r.empty()) act(r[s_sel], -1); break;
	case 3: if (!r.empty()) act(r[s_sel], 1); break;
	case 4: if (!r.empty()) act(r[s_sel], 0); break;
	case 5: s_open = false; break;
	}
}

const char* stateText(const SmsMod* m)
{
	switch (m->state) {
	case SmsMod::LOADED: return "ON";
	case SmsMod::OFF: return "OFF";
	case SmsMod::FAILED: return "FAILED";
	default: return "...";
	}
}

} // namespace

namespace modhost {

bool menuOpen() { return s_open; }

void menuToggle()
{
	s_open = !s_open;
	s_said.clear();
	s_search.clear();
	s_prevButtons = 0xFFFF; // what is held as it opens does nothing
}

void menuKey(int sc, int down, int)
{
	if (!down)
		return;
	// letters, digits and (once searching) spaces search; Backspace takes the
	// last one back, and Escape clears the search before it closes the menu
	char typed = 0;
	if (sc >= 4 && sc <= 29)
		typed = (char)('a' + sc - 4);
	else if (sc >= 30 && sc <= 38)
		typed = (char)('1' + sc - 30);
	else if (sc == 39)
		typed = '0';
	else if (sc == kSpace && !s_search.empty())
		typed = ' ';
	if (typed && s_search.size() < 40) {
		s_search += typed;
		s_sel = 0, s_scroll = 0;
		return;
	}
	if (!s_search.empty() && (sc == kBackspace || sc == kEscape)) {
		if (sc == kBackspace)
			s_search.pop_back();
		else
			s_search.clear();
		s_sel = 0, s_scroll = 0;
		return;
	}
	switch (sc) {
	case kUp: press(0); break;
	case kDown: press(1); break;
	case kLeft: press(2); break;
	case kRight: press(3); break;
	case kReturn: case kKpEnter: case kSpace: press(4); break;
	case kEscape: case kBackspace: press(5); break;
	}
}

void menuPad(const SmsPadStatus* raw)
{
	const SmsPadStatus& p = raw[0];
	const uint16_t held = p.err == 0 ? p.buttons : 0;
	const uint16_t pressed = (uint16_t)(held & ~s_prevButtons);
	s_prevButtons = held;
	if (pressed & SMS_PAD_UP) press(0);
	if (pressed & SMS_PAD_DOWN) press(1);
	if (pressed & SMS_PAD_LEFT) press(2);
	if (pressed & SMS_PAD_RIGHT) press(3);
	if (pressed & SMS_PAD_A) press(4);
	if (pressed & SMS_PAD_B) press(5);
	// the stick, with a repeat while held
	int dir = 0;
	if (p.err == 0) {
		if (p.stick_y > 60) dir = 1;
		else if (p.stick_y < -60) dir = 2;
		else if (p.stick_x < -60) dir = 3;
		else if (p.stick_x > 60) dir = 4;
	}
	if (dir && (dir != s_stickDir || ++s_stickHeld > stickFrames(20))) {
		press(dir == 1 ? 0 : dir == 2 ? 1 : dir == 3 ? 2 : 3);
		if (dir == s_stickDir)
			s_stickHeld = stickFrames(16);
		else
			s_stickHeld = 0;
	}
	if (!dir)
		s_stickHeld = 0;
	s_stickDir = dir;
}

void menuDraw()
{
	if (!s_open)
		return;
	const SmsDrawApi* d = &g_drawApi;
	float cw, ch;
	d->canvas(&cw, &ch);
	const SmsColor bg = SMS_RGBA(14, 16, 22, 235), title = SMS_RGBA(41, 74, 122, 255), text = SMS_RGB(255, 255, 255),
	               dim = SMS_RGB(140, 140, 150), sel = SMS_RGBA(250, 190, 40, 60), accent = SMS_RGB(250, 190, 40),
	               bad = SMS_RGB(255, 110, 100), good = SMS_RGB(120, 230, 140);
	const float w = std::min(cw - 40, 560.0f), rowH = 16, x = (cw - w) * 0.5f;
	std::vector<Row> r = rows();
	if (s_sel >= (int)r.size())
		s_sel = (int)r.size() - 1;
	if (s_sel < 0)
		s_sel = 0;
	// one line a row, and a second under a mod's own for its error or description
	float listH = 0;
	for (const Row& row : r)
		listH += rowH + rowExtra(row);
	const float headH = 26, footH = 22, maxH = ch - 60;
	const float h     = std::min(maxH, headH + listH + footH + 8);
	const float y     = (ch - h) * 0.5f;
	d->rect(x, y, w, h, bg);
	d->rect(x, y, w, headH, title);
	d->text(x + 10, y + 6, 16, text, SMS_TEXT_SHADOW, "MODS");
	char count[64];
	int loaded = 0;
	for (SmsMod* m : g_mods)
		loaded += m->state == SmsMod::LOADED;
	snprintf(count, sizeof count, "%d of %d on", loaded, (int)g_mods.size());
	d->text(x + w - 10, y + 8, 12, dim, SMS_TEXT_RIGHT, count);
	// the search, after the title
	{
		std::string shown = s_search.empty() ? std::string("Type to search") : "Search  " + s_search + "_";
		d->text(x + 70, y + 8, 12, s_search.empty() ? dim : accent, 0, shown.c_str());
	}
	// the list, scrolled to keep the selected row in view
	const float top = y + headH + 4, viewH = h - headH - footH - 8;
	float selY = 0, at = 0;
	for (int i = 0; i < (int)r.size(); i++) {
		if (i == s_sel)
			selY = at;
		at += rowH + rowExtra(r[i]);
	}
	if (selY - s_scroll > viewH - 30)
		s_scroll = selY - viewH + 30;
	if (selY < s_scroll)
		s_scroll = selY;
	d->clip_push(x, top, w, viewH);
	float ry = top - s_scroll;
	for (int i = 0; i < (int)r.size(); i++) {
		const Row& row = r[i];
		SmsMod* m      = row.mod;
		const float lh = rowH + rowExtra(row);
		if (i == s_sel)
			d->rect(x + 2, ry, w - 4, rowH, sel);
		if (!m) {
			d->text(x + 10, ry + 3, 12, i == s_sel ? accent : text, 0, kOwnRows[row.own]);
			d->text(x + w - 12, ry + 3, 12, i == s_sel ? accent : text, SMS_TEXT_RIGHT, "[ GO ]");
		} else if (!row.opt) {
			char head[160];
			snprintf(head, sizeof head, "%s  %s", m->name.c_str(), m->version.c_str());
			d->text(x + 10, ry + 3, 12, text, 0, head);
			const SmsColor sc = m->state == SmsMod::LOADED ? good : m->state == SmsMod::FAILED ? bad : dim;
			d->text(x + w - 12, ry + 3, 12, sc, SMS_TEXT_RIGHT, stateText(m));
			const std::string& sub = m->state == SmsMod::LOADED || m->error.empty()
			                             ? (m->description.empty() ? m->author : m->description)
			                             : m->error;
			d->text(x + 18, ry + rowH, 9, m->state == SmsMod::FAILED ? bad : dim, 0, sub.c_str());
		} else {
			d->text(x + 26, ry + 3, 12, i == s_sel ? accent : text, 0, row.opt->label.c_str());
			const std::string v = optionText(m, *row.opt);
			d->text(x + w - 12, ry + 3, 12, i == s_sel ? accent : text, SMS_TEXT_RIGHT, v.c_str());
		}
		ry += lh;
	}
	d->clip_pop();
	if (g_mods.empty())
		d->text(x + 10, top + 4, 12, dim, 0, "No native mods in mods/.");
	else if (r.empty())
		d->text(x + 10, top + 4, 12, dim, 0, "No mod or setting matches the search.");
	d->rect(x, y + h - footH, w, 1, SMS_RGBA(80, 80, 92, 240));
	d->text(x + w * 0.5f, y + h - footH + 6, 10, s_said.empty() ? dim : accent, SMS_TEXT_CENTER,
	        !s_said.empty() ? s_said.c_str() : s_search.empty() ? "UP/DOWN choose   LEFT/RIGHT change   ENTER switch   TYPE search   ESC close"
	                         : "UP/DOWN choose   LEFT/RIGHT change   BACKSPACE delete   ESC clear search");
}

} // namespace modhost
