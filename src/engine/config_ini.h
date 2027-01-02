/**
 * config_ini.h — Minimal UE3 .ini Config Parser with BasedOn= inheritance (Phase 7)
 *
 * Supports DefaultEngineSteamworks.ini → BasedOn=DefaultEngine.ini chains,
 * [Section] headers, Key=Value, +Key=Value (array append), and ';' comments.
 */
#pragma once
#include <string>
#include <vector>
#include <unordered_map>

class FConfigIni {
public:
    bool load(const std::string& ue3_path);

    bool get_string(const std::string& section, const std::string& key, std::string& out) const;
    int  get_int(const std::string& section, const std::string& key, int default_val = 0) const;
    bool get_bool(const std::string& section, const std::string& key, bool default_val = false) const;
    std::vector<std::string> get_list(const std::string& section, const std::string& key) const;

private:
    /* section -> key -> values (last value is scalar; full vector for +Key=) */
    std::unordered_map<std::string, std::unordered_map<std::string, std::vector<std::string>>> sections_;
    bool parse_file(const std::string& ue3_path, int depth);
};
