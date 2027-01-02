/* tests/test_steam_getters_contract.c \u2014 pins Phase 1 default-NULL Steam getters (Phase 4.2). */
#include <stdio.h>
#include <string.h>
#include <stdlib.h>

/* Source-contract assertions (argv[1] = src/recomp/thunk_bridge.c). The default is now
 * a set of guest-dereferenceable Steam interfaces (needed to clear Login Failed / save
 * gates); BS_RSTORAGE=0 or BS_STEAM_IFACES=0 remains the diagnostic opt-out. Fails if
 * the opt-out control, the P79 logging-only ruling comment, or the [steam#] log lines
 * drift. argv[2] (optional) = src/recomp/thunk_table_gen.c, used by the
 * RestartAppIfNecessary assertion (Step 3 of the Phase 4.2 brief). */
int main(int argc, char** argv) {
    const char* path = argc > 1 ? argv[1] : "src/recomp/thunk_bridge.c";
    FILE* f = fopen(path, "rb");
    if (!f) { fprintf(stderr, "FAIL cannot open %s\n", path); return 2; }
    static char buf[1 << 20];
    size_t n = fread(buf, 1, sizeof(buf) - 1, f); fclose(f); buf[n] = 0;
    struct { const char* needle; const char* why; } checks[] = {
        { "[steam#] mocks off (BS_SUSER unset): interface getters return NULL",
          "opt-out log line drifted" },
        { "[steam#] guest interfaces on by default (BS_RSTORAGE=0 disables)",
          "default-on log line drifted" },
        { "static int bs_steam_ifaces_enabled(void)",
          "default-on opt-out helper missing" },
        { "getenv(\"BS_STEAM_IFACES\")",
          "BS_STEAM_IFACES opt-out missing" },
        { "[steam#] mocks on (BS_SUSER=1): interface getters return objects (init_ok=%d)",
          "BS_SUSER log line drifted" },
        { "s_suser_on ? (void*)thunk_steam_user : (void*)thunk_ret0",
          "BS_SUSER wrapper shape drifted" },
        { "s_suser_on ? (void*)thunk_steam_user_stats : (void*)thunk_ret0",
          "BS_SUSER stats wrapper shape drifted" },
        { "s_suser_on ? (void*)thunk_steam_utils : (void*)thunk_ret0",
          "BS_SUSER utils wrapper shape drifted" },
        { "g_steam_init_ok is retained for LOGGING only",
          "logging-only ruling comment drifted" },
    };
    int fails = 0;
    for (size_t i = 0; i < sizeof(checks)/sizeof(checks[0]); i++) {
        if (!strstr(buf, checks[i].needle)) {
            fprintf(stderr, "FAIL %s (missing: %s)\n", checks[i].why, checks[i].needle);
            fails++;
        }
    }
    const char* path2 = argc > 2 ? argv[2] : NULL;
    if (path2) {
        FILE* f2 = fopen(path2, "rb");
        if (!f2) { fprintf(stderr, "FAIL cannot open %s\n", path2); fails++; }
        else {
            static char buf2[1 << 20];
            size_t n2 = fread(buf2, 1, sizeof(buf2) - 1, f2); fclose(f2); buf2[n2] = 0;
            /* Step 3 stop-branch (see task-2 report): no _SteamAPI_RestartAppIfNecessary
             * import stub exists in analysis/import_stubs.txt or imports_undefined.txt,
             * so gen_SteamAPI_RestartAppIfNecessary is never registered \u2014 registering at
             * an invented address would be wrong. Pin the definition instead. */
            const char* needle = "static uint32_t gen_SteamAPI_RestartAppIfNecessary(uint32_t id)";
            size_t count = 0; const char* p = buf2;
            while ((p = strstr(p, needle))) { count++; p += strlen(needle); }
            if (count != 1) {
                fprintf(stderr, "FAIL expected exactly 1 definition of gen_SteamAPI_RestartAppIfNecessary, saw %zu\n", count);
                fails++;
            }
        }
    }
    printf(fails ? "FAIL steam_getters_contract (%d)\n" : "PASS steam_getters_contract\n", fails);
    return fails ? 1 : 0;
}
