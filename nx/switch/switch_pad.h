// Nintendo Switch P1 libnx pad input for tkdr-nx (F1.3).
#pragma once

#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

void tkdr_switch_pad_init(void);
uint32_t tkdr_switch_pad_poll(uint8_t *out_ax, uint8_t *out_ay);
int tkdr_switch_pad_exit_requested(void);
// F3.2: player 2 (HidNpadIdType_No2): PSP button bits, the stick also drives the d-pad (a single Joy-Con
// held sideways has no d-pad). tkdr_switch_pad_assign2 opens the system controller applet (1-2 players).
uint32_t tkdr_switch_pad_poll2(void);
// G31: both players' PSP bits read now, from the game thread (its own PadState objects)
uint32_t tkdr_switch_pad_poll_game(uint8_t *out_ax, uint8_t *out_ay, uint32_t *out_b2);
void tkdr_switch_pad_assign2(void);
// A5: settings overlay. Player 1's buttons for menu navigation (TKDR_NAV_*, after tkdr_switch_pad_poll) and
// whether the open / close button was just pressed (right stick click; a single Joy-Con: its stick click).
enum {
    TKDR_NAV_UP = 1, TKDR_NAV_DOWN = 2, TKDR_NAV_LEFT = 4, TKDR_NAV_RIGHT = 8, TKDR_NAV_OK = 16, TKDR_NAV_BACK = 32,
    TKDR_NAV_X = 64, TKDR_NAV_Y = 128, TKDR_NAV_L = 256, TKDR_NAV_R = 512, TKDR_NAV_PLUS = 1024
};
uint32_t tkdr_switch_nav_buttons(void);
int tkdr_switch_menu_toggle(void);

#ifdef __cplusplus
}
#endif
