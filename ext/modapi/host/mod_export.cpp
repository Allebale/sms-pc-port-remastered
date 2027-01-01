// The Mods menu's "Export all settings" and "Import settings": every setting of every mod that is on, changed or not,
// in one text file on the desktop (Windows; elsewhere where mods' settings are kept), and read back from the newest one.
//
//   == FLUDD Weapons 1.7.0 (fludd-weapons)
//   Rifle fire rate (tenths of a second): 12   [rifle_rate = 12]   (default: 10)
//
// Only the mods' ids and the brackets are read back: the rest is for people.
#include "mod_host.h"

#include <math.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include <algorithm>

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <windows.h>
#include <shlobj.h>
#else
#include <dirent.h>
#include <sys/stat.h>
#endif

using namespace modhost;

namespace {

const char* const kFile = "Sunshine mod settings"; // then a number, from the second on, and .txt

struct Place {
	bool desktop = false;
#ifdef _WIN32
	std::wstring path;
#else
	std::string path;
#endif
};

std::vector<Place> folders()
{
	std::vector<Place> out;
	Place f;
#ifdef _WIN32
	wchar_t w[MAX_PATH];
	if (SUCCEEDED(SHGetFolderPathW(nullptr, CSIDL_DESKTOPDIRECTORY, nullptr, 0, w)))
		f.desktop = true, f.path = w, out.push_back(f);
	if (MultiByteToWideChar(CP_ACP, 0, settingsFolder().c_str(), -1, w, MAX_PATH))
		f.desktop = false, f.path = w, out.push_back(f);
#else
	f.path = settingsFolder();
	out.push_back(f);
#endif
	return out;
}

FILE* openIn(const Place& d, const std::string& name, bool write)
{
#ifdef _WIN32
	return _wfopen((d.path + L"/" + std::wstring(name.begin(), name.end())).c_str(), write ? L"wb" : L"rb");
#else
	return fopen((d.path + "/" + name).c_str(), write ? "wb" : "rb");
#endif
}

// the newest export there ("Sunshine mod settings", whatever follows it: " 2", " (1)"...)
FILE* openNewest(const Place& d, std::string* name)
{
#ifdef _WIN32
	const std::string like = std::string(kFile) + "*.txt";
	WIN32_FIND_DATAW e;
	const HANDLE h = FindFirstFileW((d.path + L"/" + std::wstring(like.begin(), like.end())).c_str(), &e);
	if (h == INVALID_HANDLE_VALUE)
		return nullptr;
	std::wstring best;
	FILETIME when = {};
	do {
		if (!(e.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) && (best.empty() || CompareFileTime(&e.ftLastWriteTime, &when) > 0))
			best = e.cFileName, when = e.ftLastWriteTime;
	} while (FindNextFileW(h, &e));
	FindClose(h);
	if (best.empty())
		return nullptr;
	name->clear();
	for (wchar_t c : best)
		*name += c < 128 ? (char)c : '_';
	return _wfopen((d.path + L"/" + best).c_str(), L"rb");
#else
	DIR* dir = opendir(d.path.c_str());
	std::string best;
	time_t when = 0;
	while (dirent* e = dir ? readdir(dir) : nullptr) {
		const std::string n = e->d_name;
		struct stat st;
		if (n.compare(0, strlen(kFile), kFile) != 0 || n.size() < 4 || n.compare(n.size() - 4, 4, ".txt") != 0
		    || stat((d.path + "/" + n).c_str(), &st) != 0 || !S_ISREG(st.st_mode))
			continue;
		if (best.empty() || st.st_mtime > when || (st.st_mtime == when && n.size() > best.size()))
			best = n, when = st.st_mtime;
	}
	if (dir)
		closedir(dir);
	*name = best;
	return best.empty() ? nullptr : openIn(d, best, false);
#endif
}

ModOption* optionOf(SmsMod* m, const std::string& key)
{
	for (ModOption& o : m->options)
		if (o.key == key)
			return &o;
	return nullptr;
}

// a setting's value as the Mods menu writes it
std::string written(const ModOption& o, float v)
{
	char buf[32];
	if (o.desc.type == SMS_OPTION_FLOAT)
		snprintf(buf, sizeof buf, "%g", v);
	else
		snprintf(buf, sizeof buf, "%d", (int)lroundf(v));
	return buf;
}

float valueOf(SmsMod* m, const ModOption& o)
{
	bool found;
	const std::string v = settingGet(m, o.key, "", &found);
	return found && !v.empty() ? (float)strtod(v.c_str(), nullptr) : o.desc.def;
}

std::string shown(const ModOption& o, float v)
{
	const int i = (int)lroundf(v);
	if (o.desc.type == SMS_OPTION_BOOL)
		return i ? "ON" : "OFF";
	if (o.desc.type == SMS_OPTION_CHOICE && i >= 0 && i < (int)o.choices.size())
		return o.choices[i];
	return written(o, v);
}

// what the menu lets a setting be
float kept(const ModOption& o, float v)
{
	switch (o.desc.type) {
	case SMS_OPTION_BOOL:
		return v != 0 ? 1.0f : 0.0f;
	case SMS_OPTION_CHOICE:
		return std::max(0.0f, std::min((float)o.choices.size() - 1.0f, roundf(v)));
	default:
		if (o.desc.type == SMS_OPTION_INT)
			v = roundf(v);
		return o.desc.max > o.desc.min ? std::max(o.desc.min, std::min(o.desc.max, v)) : v;
	}
}

std::string trimmed(const std::string& s)
{
	const size_t a = s.find_first_not_of(" \t\r"), b = s.find_last_not_of(" \t\r");
	return a == std::string::npos ? std::string() : s.substr(a, b - a + 1);
}

struct Setting {
	SmsMod* mod;
	std::string key, value;
};

} // namespace

namespace modhost {

std::string exportText(int* settings, int* mods)
{
	std::string out = "Super Mario Sunshine, every mod's settings\r\n"
	                  "Import settings in the Mods menu reads what is in the [brackets].\r\n";
	*settings = *mods = 0;
	for (SmsMod* m : g_mods) {
		if (m->state != SmsMod::LOADED)
			continue;
		std::string part;
		for (const ModOption& o : m->options) {
			if (o.desc.type == SMS_OPTION_ACTION)
				continue; // a button
			const float v = valueOf(m, o);
			part += o.label + ": " + shown(o, v) + "   [" + o.key + " = " + written(o, v) + "]";
			if (written(o, v) != written(o, o.desc.def))
				part += "   (default: " + shown(o, o.desc.def) + ")";
			part += "\r\n";
			++*settings;
		}
		// what it keeps besides (its keys, choices made in menus of its own)
		settingGet(m, "", ""); // (read, if they are not yet)
		for (const auto& e : m->settings)
			if (!optionOf(m, e.first))
				part += "[" + e.first + " = " + e.second + "]\r\n", ++*settings;
		if (part.empty())
			continue;
		out += "\r\n== " + m->name + " " + m->version + " (" + m->id + ")\r\n" + part;
		++*mods;
	}
	return out;
}

void importText(const std::string& text, int* had, int* changed, int* missing)
{
	*had = *changed = *missing = 0;
	std::vector<Setting> set;
	SmsMod* mod = nullptr;
	for (size_t at = 0; at < text.size();) {
		size_t end = text.find('\n', at);
		end        = end == std::string::npos ? text.size() : end;
		const std::string line = trimmed(text.substr(at, end - at));
		at                     = end + 1;
		if (line.compare(0, 3, "== ") == 0) { // a mod, its id in the last brackets
			const size_t a = line.rfind('('), b = line.rfind(')');
			const std::string id = a != std::string::npos && b != std::string::npos && b > a ? line.substr(a + 1, b - a - 1) : std::string();
			mod = nullptr;
			for (SmsMod* m : g_mods)
				if (m->id == id && m->state == SmsMod::LOADED)
					mod = m;
			if (!mod)
				++*missing;
			continue;
		}
		if (!mod)
			continue;
		// "[key = value]": a setting's label may have brackets too, so each is tried
		for (size_t a = line.find('['); a != std::string::npos; a = line.find('[', a + 1)) {
			const size_t eq       = line.find(" =", a);
			const std::string key = eq == std::string::npos ? std::string() : line.substr(a + 1, eq - a - 1);
			if (key.empty() || key.find_first_of(" []") != std::string::npos)
				continue;
			const ModOption* o = optionOf(mod, key);
			// (a value of the mod's own may have brackets in it: up to the line's last)
			const size_t b = o || a > 0 ? line.find(']', eq) : line.rfind(']');
			if (b == std::string::npos || b < eq)
				continue;
			std::string value = trimmed(line.substr(eq + 2, b - eq - 2));
			if (o) {
				char* rest    = nullptr;
				const float v = (float)strtod(value.c_str(), &rest);
				if (o->desc.type == SMS_OPTION_ACTION || value.empty() || *rest || !(fabsf(v) < 1e9f))
					break;
				value = written(*o, kept(*o, v));
			} else if (a > 0)
				break; // a setting this version of the mod has no more
			set.push_back(Setting{mod, key, value});
			break;
		}
	}
	*had = (int)set.size();
	// all of them first, and only then the mods told: one may look at its others as it is (a preset's row)
	std::vector<Setting> told;
	for (const Setting& s : set) {
		const ModOption* o = optionOf(s.mod, s.key);
		bool found;
		const std::string was = settingGet(s.mod, s.key, "", &found);
		if (o ? written(*o, valueOf(s.mod, *o)) == s.value : found && was == s.value)
			continue;
		settingSet(s.mod, s.key, s.value);
		++*changed;
		if (o)
			told.push_back(s);
	}
	for (const Setting& s : told)
		if (const ModOption* o = optionOf(s.mod, s.key)) // (looked for each time: a mod may offer its settings anew)
			if (o->desc.on_change) {
				const SmsOption d     = o->desc;
				const std::string key = s.key;
				SmsMod* prev          = setCurrent(s.mod);
				d.on_change(s.mod, key.c_str(), d.user);
				setCurrent(prev);
			}
	for (const Setting& s : set) // (and what a mod changed back as it was told)
		if (const ModOption* o = optionOf(s.mod, s.key)) {
			if (written(*o, valueOf(s.mod, *o)) != s.value)
				settingSet(s.mod, s.key, s.value);
		}
}

std::string exportSettings()
{
	int settings, mods;
	const std::string text = exportText(&settings, &mods);
	for (const Place& d : folders())
		for (int n = 1; n < 1000; n++) { // never over an earlier one
			const std::string name = std::string(kFile) + (n > 1 ? " " + std::to_string(n) : std::string()) + ".txt";
			if (FILE* there = openIn(d, name, false)) {
				fclose(there);
				continue;
			}
			FILE* f = openIn(d, name, true);
			if (!f)
				break;
			const bool all = fwrite(text.data(), 1, text.size(), f) == text.size();
			if (fclose(f) != 0 || !all)
				break;
			log(nullptr, SMS_LOG_INFO, "%d settings of %d mods exported to \"%s\"%s%s", settings, mods, name.c_str(), d.desktop ? " on the desktop" : " in ", d.desktop ? "" : settingsFolder().c_str());
			return std::to_string(settings) + " settings of " + std::to_string(mods) + " mods saved " + (d.desktop ? "on the desktop: " : "with the mods' settings: ") + name;
		}
	return "The settings could not be saved";
}

std::string importSettings()
{
	for (const Place& d : folders()) {
		std::string name, text;
		FILE* f = openNewest(d, &name);
		if (!f)
			continue;
		char part[4096];
		size_t n;
		while ((n = fread(part, 1, sizeof part, f)) > 0 && text.size() < 4000000)
			text.append(part, n);
		fclose(f);
		int had, changed, missing;
		importText(text, &had, &changed, &missing);
		std::string said = had ? std::to_string(changed) + " of " + std::to_string(had) + " settings changed, from " + name : "No settings of these mods in " + name;
		if (missing)
			said += " (" + std::to_string(missing) + (missing > 1 ? " mods" : " mod") + " not on here)";
		log(nullptr, SMS_LOG_INFO, "settings imported: %s", said.c_str());
		return said;
	}
	return "No exported settings found on the desktop";
}

} // namespace modhost
