/**
 * file_manager.cpp — ARM64 UE3/Aspyr Asset & Path Resolver (Phase 6)
 */
#include "file_manager.h"
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <dirent.h>
#include <sys/stat.h>
#include <strings.h>
#include <string>
#include <vector>

static std::string g_gamedata_root;

static bool dir_exists(const char* path) {
    struct stat st{};
    return path && stat(path, &st) == 0 && S_ISDIR(st.st_mode);
}

static bool file_exists_posix(const char* path) {
    struct stat st{};
    return path && stat(path, &st) == 0 && S_ISREG(st.st_mode);
}

int bs_fs_init(const char* gamedata_override) {
    if (gamedata_override && dir_exists(gamedata_override)) {
        g_gamedata_root = gamedata_override;
        return 0;
    }

    const char* env = std::getenv("BIOSHOCK_GAMEDATA");
    if (env && dir_exists(env)) {
        g_gamedata_root = env;
        return 0;
    }

    if (dir_exists("../GameData")) {
        g_gamedata_root = "../GameData";
        return 0;
    }

    const char* home = std::getenv("HOME");
    if (home) {
        std::string steam_path = std::string(home) +
            "/Library/Application Support/Steam/steamapps/common/"
            "BioShock Infinite/BioShock3.app/Contents/GameData";
        if (dir_exists(steam_path.c_str())) {
            g_gamedata_root = steam_path;
            return 0;
        }
    }

    g_gamedata_root.clear();
    return -1;
}

const char* bs_fs_gamedata_root(void) {
    return g_gamedata_root.empty() ? nullptr : g_gamedata_root.c_str();
}

static std::string find_case_insensitive_component(const std::string& parent, const std::string& name) {
    std::string direct = parent + "/" + name;
    struct stat st{};
    if (stat(direct.c_str(), &st) == 0) {
        return name;
    }
    DIR* dir = opendir(parent.c_str());
    if (!dir) return name;
    struct dirent* ent;
    std::string matched = name;
    while ((ent = readdir(dir)) != nullptr) {
        if (strcasecmp(ent->d_name, name.c_str()) == 0) {
            matched = ent->d_name;
            break;
        }
    }
    closedir(dir);
    return matched;
}

bool bs_fs_resolve(const char* ue3_path, char* out_posix_path, size_t out_size) {
    if (g_gamedata_root.empty() || !ue3_path || !out_posix_path || out_size == 0) {
        return false;
    }

    std::string normalized = ue3_path;
    for (char& c : normalized) {
        if (c == '\\') c = '/';
    }

    /* Split into path components, skipping leading "." or ".." relative to Binaries/Mac */
    std::vector<std::string> parts;
    size_t start = 0;
    while (start < normalized.size()) {
        size_t slash = normalized.find('/', start);
        if (slash == std::string::npos) slash = normalized.size();
        std::string seg = normalized.substr(start, slash - start);
        if (!seg.empty() && seg != "." && seg != "..") {
            parts.push_back(seg);
        }
        start = slash + 1;
    }

    std::string cur = g_gamedata_root;
    for (const std::string& seg : parts) {
        std::string actual = find_case_insensitive_component(cur, seg);
        cur += "/" + actual;
    }

    if (cur.size() + 1 > out_size) return false;
    std::memcpy(out_posix_path, cur.c_str(), cur.size() + 1);
    return true;
}

bool bs_fs_exists(const char* ue3_path) {
    char buf[1024];
    if (!bs_fs_resolve(ue3_path, buf, sizeof(buf))) return false;
    struct stat st{};
    return stat(buf, &st) == 0;
}

bool bs_fs_read_file(const char* ue3_path, uint8_t** out_data, size_t* out_size) {
    if (!out_data || !out_size) return false;
    *out_data = nullptr;
    *out_size = 0;

    char buf[1024];
    if (!bs_fs_resolve(ue3_path, buf, sizeof(buf)) || !file_exists_posix(buf)) {
        return false;
    }

    FILE* f = std::fopen(buf, "rb");
    if (!f) return false;
    std::fseek(f, 0, SEEK_END);
    long sz = std::ftell(f);
    std::fseek(f, 0, SEEK_SET);
    if (sz < 0) { std::fclose(f); return false; }

    uint8_t* data = (uint8_t*)std::malloc((size_t)sz + 1);
    if (!data) { std::fclose(f); return false; }
    size_t n = std::fread(data, 1, (size_t)sz, f);
    std::fclose(f);
    data[n] = 0;
    *out_data = data;
    *out_size = n;
    return true;
}
