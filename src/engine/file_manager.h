/**
 * file_manager.h — ARM64 UE3/Aspyr Asset & Path Resolver (Phase 6)
 *
 * Replaces Aspyr's Win32-to-POSIX path translation (FFileManagerWindows /
 * FUN_0000c15e) for BioShock3.app/Contents/GameData/.
 *
 * Translates UE3 backslash relative paths (e.g. "..\XGame\Movies\Foo.bik",
 * "XGame\Config\DefaultEngineSteamworks.ini") to case-insensitive POSIX paths
 * under the resolved GameData root.
 */
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

/*
 * Initialize the file manager.
 * If gamedata_override is NULL, probes:
 *   1. $BIOSHOCK_GAMEDATA
 *   2. ../GameData (when running inside BioShock3.app/Contents/MacOS/)
 *   3. ~/Library/Application Support/Steam/steamapps/common/BioShock Infinite/BioShock3.app/Contents/GameData
 */
int bs_fs_init(const char* gamedata_override);

const char* bs_fs_gamedata_root(void);

/* Resolve a UE3/Win32 path (e.g. "XGame\\Movies\\AMDLogo720p.bik") to a POSIX path. */
bool bs_fs_resolve(const char* ue3_path, char* out_posix_path, size_t out_size);

bool bs_fs_exists(const char* ue3_path);

/* Read entire file into newly allocated buffer (*out_size bytes). Caller must free(*out_data). */
bool bs_fs_read_file(const char* ue3_path, uint8_t** out_data, size_t* out_size);

#ifdef __cplusplus
}
#endif
