/**
 * event_loop_sdl2.c — SDL2 implementation of Carbon HIToolbox event loop (Phase 2)
 */
#include "event_loop_sdl2.h"
#include <SDL.h>
#include <string.h>
#ifdef __APPLE__
#include <CoreFoundation/CoreFoundation.h>
#endif

static BioShockPlatformCallbacks g_callbacks;
static SDL_Window* g_main_window = NULL;
static bool g_running = false;
static bool g_hidden = false;
static uint64_t g_start_ticks = 0;

int bs_event_loop_init(const BioShockPlatformCallbacks* callbacks) {
    if (callbacks) {
        g_callbacks = *callbacks;
    } else {
        memset(&g_callbacks, 0, sizeof(g_callbacks));
    }

#ifdef __APPLE__
    /* Disable macOS Press-and-Hold character accent picker before AppKit/SDL initializes
     * so holding WASD keys during gameplay never pops up the letter suggestion box. */
    CFPreferencesSetAppValue(CFSTR("ApplePressAndHoldEnabled"),
                             kCFBooleanFalse,
                             kCFPreferencesCurrentApplication);
#endif
    if (SDL_Init(SDL_INIT_VIDEO | SDL_INIT_EVENTS | SDL_INIT_GAMECONTROLLER) != 0) {
        SDL_LogError(SDL_LOG_CATEGORY_APPLICATION, "SDL_Init failed: %s", SDL_GetError());
        return -1;
    }

    g_start_ticks = SDL_GetPerformanceCounter();
    g_running = true;
    return 0;
}

static void handle_sdl_event(const SDL_Event* ev) {
    switch (ev->type) {
    case SDL_QUIT:
        g_running = false;
        if (g_callbacks.on_quit) g_callbacks.on_quit();
        break;

    case SDL_WINDOWEVENT:
        switch (ev->window.event) {
        case SDL_WINDOWEVENT_FOCUS_GAINED:
            SDL_StopTextInput();
            if (g_callbacks.on_app_activate) g_callbacks.on_app_activate();
            break;
        case SDL_WINDOWEVENT_FOCUS_LOST:
            if (g_callbacks.on_app_deactivate) g_callbacks.on_app_deactivate();
            break;
        case SDL_WINDOWEVENT_HIDDEN:
        case SDL_WINDOWEVENT_MINIMIZED:
            if (!g_hidden) {
                g_hidden = true;
                if (g_callbacks.on_app_hide) g_callbacks.on_app_hide();
            }
            break;
        case SDL_WINDOWEVENT_SHOWN:
        case SDL_WINDOWEVENT_RESTORED:
            if (g_hidden) {
                g_hidden = false;
                if (g_callbacks.on_app_show) g_callbacks.on_app_show();
            }
            break;
        default:
            break;
        }
        break;

    case SDL_KEYDOWN: {
        SDL_Keymod mod = SDL_GetModState();
        bool cmd_held = (mod & KMOD_GUI) != 0;
        if (cmd_held && ev->key.keysym.sym == SDLK_TAB) {
            if (g_callbacks.on_cmd_tab) g_callbacks.on_cmd_tab();
        } else if (cmd_held && ev->key.keysym.sym == SDLK_q) {
            g_running = false;
            if (g_callbacks.on_quit) g_callbacks.on_quit();
        } else if (cmd_held && ev->key.keysym.sym == SDLK_f) {
            if (g_callbacks.on_toggle_fullscreen) g_callbacks.on_toggle_fullscreen();
        }
        break;
    }

    default:
        break;
    }
}

void bs_event_loop_pump_once(void) {
    SDL_Event ev;
    while (SDL_PollEvent(&ev)) {
        handle_sdl_event(&ev);
    }
}

void bs_event_loop_run(void) {
    if (g_callbacks.on_launch) {
        g_callbacks.on_launch();
    }

    SDL_Event ev;
    while (g_running && SDL_WaitEvent(&ev)) {
        handle_sdl_event(&ev);
        bs_event_loop_pump_once();
    }
}

void bs_event_loop_quit(void) {
    g_running = false;
    SDL_Event quit_ev;
    memset(&quit_ev, 0, sizeof(quit_ev));
    quit_ev.type = SDL_QUIT;
    SDL_PushEvent(&quit_ev);
}

double bs_get_current_event_time(void) {
    uint64_t now = SDL_GetPerformanceCounter();
    uint64_t freq = SDL_GetPerformanceFrequency();
    if (freq == 0) return 0.0;
    return (double)(now - g_start_ticks) / (double)freq;
}

SDL_Window* bs_get_main_window(void) {
    return g_main_window;
}

void bs_set_main_window(SDL_Window* window) {
    g_main_window = window;
}
