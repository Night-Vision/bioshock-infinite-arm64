/* tests/test_steam_init_contract.c — pins Phase 1 E2/E3. */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

/* Source-contract assertions (path passed as argv[1]). Fails loudly if anyone
 * makes SteamAPI_Init return g_steam_init_ok, removes the BS_NO_STEAM early
 * return, or changes the two log lines. */
int main(int argc, char** argv) {
    const char* path = argc > 1 ? argv[1] : "src/recomp/thunk_table_gen.c";
    FILE* f = fopen(path, "rb");
    if (!f) { fprintf(stderr, "FAIL cannot open %s\n", path); return 2; }
    static char buf[1 << 20];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f); fclose(f); buf[n] = 0;
    struct { const char* needle; const char* why; } checks[] = {
        { "[steam] BS_NO_STEAM=1 -> SteamAPI_Init returns 0 (failure path)",
          "BS_NO_STEAM log line drifted" },
        { "[steam] SteamAPI_InitSafe failed; returning 1 for offline boot",
          "offline-boot log line drifted" },
        { "g_steam_init_ok = SteamAPI_InitSafe() ? 1 : 0;",
          "InitSafe must be recorded, not returned" },
        { "return 1u;", "wrapper must hard-return 1 by default" },
    };
    int fails = 0;
    for (size_t i = 0; i < sizeof(checks)/sizeof(checks[0]); i++) {
        if (!strstr(buf, checks[i].needle)) {
            fprintf(stderr, "FAIL %s (missing: %s)\n", checks[i].why, checks[i].needle);
            fails++;
        }
    }
    /* exactly one zero return in the wrapper body: the BS_NO_STEAM path */
    const char* init = strstr(buf, "gen_SteamAPI_Init");
    const char* end  = init ? strstr(init, "gen_SteamAPI_Shutdown") : NULL;
    if (init && end) {
        size_t zeros = 0; const char* p = init;
        while ((p = strstr(p, "return 0u;")) && p < end) { zeros++; p += 9; }
        if (zeros != 1) { fprintf(stderr, "FAIL expected exactly 1 zero return, saw %zu\n", zeros); fails++; }
    }
    printf(fails ? "FAIL steam_init_contract (%d)\n" : "PASS steam_init_contract\n", fails);
    return fails ? 1 : 0;
}
