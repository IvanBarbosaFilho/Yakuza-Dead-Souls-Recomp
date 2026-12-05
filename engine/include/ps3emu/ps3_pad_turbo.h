/*
 * ps3_pad_turbo -- "hold instead of mashing" (libs/input/cellPad.c): the buttons in
 * g_pad_turbo_mask read pressed and released in turn while they are held, g_pad_turbo_hz
 * presses a second (1..30, default 15), by the clock. Port 0 only. The mask is the pad's
 * digital words packed as (DIGITAL2 << 8) | DIGITAL1 (CELL_PAD_CTRL_*): CIRCLE 0x2000,
 * CROSS 0x4000, SQUARE 0x8000, TRIANGLE 0x1000. 0 = off (the default). A title's own code
 * (its cheats / accessibility options) sets them, from any thread.
 */
#ifndef PS3EMU_PS3_PAD_TURBO_H
#define PS3EMU_PS3_PAD_TURBO_H
#include <stdint.h>
#ifdef __cplusplus
extern "C" {
#endif
extern volatile uint32_t g_pad_turbo_mask;
extern volatile int      g_pad_turbo_hz;
/* Port 0's digital buttons as the player holds them (same packing), every read, before turbo and injection. */
extern volatile uint32_t g_pad_held_mask;
/* Buttons the title's code presses itself (e.g. an automatic QTE): pressed then released at g_pad_turbo_hz,
 * on top of what the player holds. 0 = none. */
extern volatile uint32_t g_pad_inject_mask;
#ifdef __cplusplus
}
#endif
#endif
