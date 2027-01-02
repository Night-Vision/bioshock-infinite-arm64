/**
 * input_sdl2.h — SDL2 Keyboard, Mouse & GameController Input (Phase 9)
 *
 * Replaces Aspyr's Win32DInput_* (DirectInput over macOS IOHIDLib).
 */
#pragma once
#include <stdint.h>
#include <stdbool.h>

#ifdef __cplusplus
extern "C" {
#endif

typedef struct BioShockInputState {
    int32_t  mouse_x;
    int32_t  mouse_y;
    int32_t  mouse_dx;
    int32_t  mouse_dy;
    uint32_t mouse_buttons;
    bool     gamepad_connected;
    float    left_stick_x;   /* -1.0 .. 1.0 */
    float    left_stick_y;   /* -1.0 .. 1.0 */
    float    right_stick_x;  /* -1.0 .. 1.0 */
    float    right_stick_y;  /* -1.0 .. 1.0 */
    float    left_trigger;   /*  0.0 .. 1.0 */
    float    right_trigger;  /*  0.0 .. 1.0 */
} BioShockInputState;

int  bs_input_init(void);
void bs_input_shutdown(void);

/* Snapshot keyboard, relative mouse, and first connected SDL_GameController */
void bs_input_poll(BioShockInputState* out_state);

/* Query SDL_Scancode state (Context7-verified SDL_GetKeyboardState) */
bool bs_input_key_down(int sdl_scancode);

/* Toggle relative mouse mode (false = Main Menu cursor, true = FPS camera) */
void bs_input_set_relative_mouse(bool enable);

#ifdef __cplusplus
}
#endif
