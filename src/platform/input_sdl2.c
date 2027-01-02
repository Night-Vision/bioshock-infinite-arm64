/**
 * input_sdl2.c — SDL2 Keyboard, Mouse & GameController Input (Phase 9)
 */
#include "input_sdl2.h"
#include <SDL.h>
#include <string.h>

static SDL_GameController* g_controller = NULL;
static const Uint8*        g_key_state = NULL;
static int                 g_num_keys = 0;

static float norm_axis(Sint16 v) {
    return (v < 0) ? ((float)v / 32768.0f) : ((float)v / 32767.0f);
}

static void open_first_controller(void) {
    if (g_controller) return;
    int n = SDL_NumJoysticks();
    for (int i = 0; i < n; i++) {
        if (SDL_IsGameController(i)) {
            g_controller = SDL_GameControllerOpen(i);
            if (g_controller) break;
        }
    }
}

int bs_input_init(void) {
    g_key_state = SDL_GetKeyboardState(&g_num_keys);
    open_first_controller();
    return 0;
}

void bs_input_shutdown(void) {
    if (g_controller) {
        SDL_GameControllerClose(g_controller);
        g_controller = NULL;
    }
    g_key_state = NULL;
    g_num_keys = 0;
}

void bs_input_poll(BioShockInputState* out_state) {
    g_key_state = SDL_GetKeyboardState(&g_num_keys);
    if (!out_state) return;
    memset(out_state, 0, sizeof(*out_state));

    out_state->mouse_buttons = SDL_GetMouseState(&out_state->mouse_x, &out_state->mouse_y);
    SDL_GetRelativeMouseState(&out_state->mouse_dx, &out_state->mouse_dy);

    if (!g_controller || !SDL_GameControllerGetAttached(g_controller)) {
        if (g_controller) {
            SDL_GameControllerClose(g_controller);
            g_controller = NULL;
        }
        open_first_controller();
    }

    if (g_controller) {
        out_state->gamepad_connected = true;
        out_state->left_stick_x  = norm_axis(SDL_GameControllerGetAxis(g_controller, SDL_CONTROLLER_AXIS_LEFTX));
        out_state->left_stick_y  = norm_axis(SDL_GameControllerGetAxis(g_controller, SDL_CONTROLLER_AXIS_LEFTY));
        out_state->right_stick_x = norm_axis(SDL_GameControllerGetAxis(g_controller, SDL_CONTROLLER_AXIS_RIGHTX));
        out_state->right_stick_y = norm_axis(SDL_GameControllerGetAxis(g_controller, SDL_CONTROLLER_AXIS_RIGHTY));
        out_state->left_trigger  = norm_axis(SDL_GameControllerGetAxis(g_controller, SDL_CONTROLLER_AXIS_TRIGGERLEFT));
        out_state->right_trigger = norm_axis(SDL_GameControllerGetAxis(g_controller, SDL_CONTROLLER_AXIS_TRIGGERRIGHT));
    }
}

bool bs_input_key_down(int sdl_scancode) {
    if (!g_key_state || sdl_scancode < 0 || sdl_scancode >= g_num_keys) return false;
    return g_key_state[sdl_scancode] != 0;
}

void bs_input_set_relative_mouse(bool enable) {
    SDL_SetRelativeMouseMode(enable ? SDL_TRUE : SDL_FALSE);
}
