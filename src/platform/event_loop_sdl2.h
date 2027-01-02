/**
 * event_loop_sdl2.h — SDL2 replacement for Carbon HIToolbox event loop (Phase 2)
 *
 * Replaces:
 *   - _RunApplicationEventLoop / _QuitApplicationEventLoop (FUN_00004ab5 / FUN_00004ced)
 *   - _AEInstallEventHandler / _InstallEventHandler (FUN_00003fc9, FUN_00004074, FUN_0000410f)
 *   - _CreateEvent / _PostEventToQueue / _GetCurrentEventTime / _ReceiveNextEvent (FUN_000117e6)
 *
 * Mapped Carbon events from Ghidra decompilation:
 *   - FUN_00004074: HICommand 'Togg' (fullscreen), 'hide', 'quit', 'pref'
 *   - FUN_0000410f: 'appl' focus/hide/show (kinds 1, 2, 0x6c, 0x6f) & 'keyb' Cmd+Tab
 *   - FUN_00003fc9: AppleEvent 'oapp' / 'quit'
 */
#pragma once
#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct SDL_Window SDL_Window;

typedef struct BioShockPlatformCallbacks {
    void (*on_launch)(void);           /* FUN_0067a787 — main engine launch */
    void (*on_quit)(void);             /* FUN_00004034 — clean quit */
    void (*on_toggle_fullscreen)(void);/* FUN_0000839f — Cmd+F / 'Togg' */
    void (*on_app_activate)(void);     /* FUN_000042db — window focus gained */
    void (*on_app_deactivate)(void);   /* FUN_00004350 — window focus lost */
    void (*on_app_hide)(void);         /* FUN_000083a9 — window minimized/hidden */
    void (*on_app_show)(void);         /* FUN_000083df — window restored */
    void (*on_cmd_tab)(void);          /* FUN_000043b8 — Cmd+Tab uncapture */
} BioShockPlatformCallbacks;

/* Initialize SDL2 video + event subsystem and register callbacks */
int  bs_event_loop_init(const BioShockPlatformCallbacks* callbacks);

/* Pump SDL2 events (replacement for _RunApplicationEventLoop / _ReceiveNextEvent) */
void bs_event_loop_run(void);
void bs_event_loop_pump_once(void);
void bs_event_loop_quit(void);

/* Replacement for _GetCurrentEventTime() — returns seconds since init */
double bs_get_current_event_time(void);

/* Accessor for main SDL window (used by Phase 3 OpenGL/Metal layer) */
SDL_Window* bs_get_main_window(void);
void        bs_set_main_window(SDL_Window* window);

#ifdef __cplusplus
}
#endif
