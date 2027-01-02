/**
 * config_ini.cpp — UE3 .ini Config Parser (Phase 7)
 */
#include "config_ini.h"
#include "file_manager.h"
#include <algorithm>
#include <cctype>
#include <cstdlib>
#include <sstream>

static std::string trim(const std::string& s) {
    size_t b = 0;
    while (b < s.size() && std::isspace((unsigned char)s[b])) b++;
    size_t e = s.size();
    while (e > b && std::isspace((unsigned char)s[e - 1])) e--;
    return s.substr(b, e - b);
}

static std::string to_lower(std::string s) {
    for (char& c : s) c = (char)std::tolower((unsigned char)c);
    return s;
}

bool FConfigIni::load(const std::string& ue3_path) {
    sections_.clear();
    return parse_file(ue3_path, 0);
}

bool FConfigIni::parse_file(const std::string& ue3_path, int depth) {
    if (depth > 8) return false; /* guard against circular BasedOn */

    uint8_t* raw = nullptr;
    size_t raw_sz = 0;
    if (!bs_fs_read_file(ue3_path.c_str(), &raw, &raw_sz)) {
        return false;
    }

    std::string text((const char*)raw, raw_sz);
    std::free(raw);

    std::istringstream iss(text);
    std::string line;
    std::string current_section;

    /* First pass: check BasedOn= before applying overrides */
    std::vector<std::string> lines;
    while (std::getline(iss, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        lines.push_back(line);
        std::string t = trim(line);
        if (t.rfind("BasedOn=", 0) == 0 || t.rfind("basedon=", 0) == 0) {
            std::string base_path = trim(t.substr(8));
            if (!base_path.empty()) {
                parse_file(base_path, depth + 1);
            }
        }
    }

    for (const std::string& raw_line : lines) {
        std::string t = trim(raw_line);
        if (t.empty() || t[0] == ';' || t[0] == '#') continue;

        if (t.front() == '[' && t.back() == ']') {
            current_section = to_lower(trim(t.substr(1, t.size() - 2)));
            continue;
        }

        size_t eq = t.find('=');
        if (eq == std::string::npos || current_section.empty()) continue;

        std::string key = trim(t.substr(0, eq));
        std::string val = trim(t.substr(eq + 1));
        if (val.size() >= 2 && val.front() == '"' && val.back() == '"') {
            val = val.substr(1, val.size() - 2);
        }

        if (!key.empty() && key[0] == '+') {
            std::string k = to_lower(trim(key.substr(1)));
            sections_[current_section][k].push_back(val);
        } else if (!key.empty() && key[0] == '-') {
            std::string k = to_lower(trim(key.substr(1)));
            auto& vec = sections_[current_section][k];
            vec.erase(std::remove(vec.begin(), vec.end(), val), vec.end());
        } else {
            std::string k = to_lower(key);
            sections_[current_section][k] = { val };
        }
    }
    return true;
}

bool FConfigIni::get_string(const std::string& section, const std::string& key, std::string& out) const {
    auto sit = sections_.find(to_lower(section));
    if (sit == sections_.end()) return false;
    auto kit = sit->second.find(to_lower(key));
    if (kit == sit->second.end() || kit->second.empty()) return false;
    out = kit->second.back();
    return true;
}

int FConfigIni::get_int(const std::string& section, const std::string& key, int default_val) const {
    std::string v;
    if (!get_string(section, key, v)) return default_val;
    return std::atoi(v.c_str());
}

bool FConfigIni::get_bool(const std::string& section, const std::string& key, bool default_val) const {
    std::string v;
    if (!get_string(section, key, v)) return default_val;
    std::string lv = to_lower(v);
    if (lv == "true" || lv == "1" || lv == "yes") return true;
    if (lv == "false" || lv == "0" || lv == "no") return false;
    return default_val;
}

std::vector<std::string> FConfigIni::get_list(const std::string& section, const std::string& key) const {
    auto sit = sections_.find(to_lower(section));
    if (sit == sections_.end()) return {};
    auto kit = sit->second.find(to_lower(key));
    if (kit == sit->second.end()) return {};
    return kit->second;
}
