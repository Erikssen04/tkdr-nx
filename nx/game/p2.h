// Local 2-player VS (F3, nx/game/p2.c).
#pragma once
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

extern uint32_t g_buttons2;  // PSP button bits of player 2
extern uint8_t g_analog2_x, g_analog2_y;
extern int g_p2_pad_connected;  // -1 unknown (PC: INPUT2 set, or P2_CONNECTED=0/1); Switch: the frontend
extern int g_p2_active;      // -1 until p2_active() reads TKDR_VS

// F3.12: controller profiles (nx/game/controls.c). ZL / ZR travel as extra bits in g_buttons / g_buttons2 (never
// seen by the game); the frontend says which kind of controller each player holds.
#define TKDR_X_R3 0x20000000u
#define TKDR_X_ZL 0x40000000u
#define TKDR_X_ZR 0x80000000u
enum { TKDR_PAD_SINGLE = 1, TKDR_PAD_DUAL = 2, TKDR_PAD_PRO = 3 };
extern int g_pad_kind[2];  // -1 unknown (PC: TKDR_PAD1 / TKDR_PAD2 = single|dual|pro, Pro by default)
uint32_t controls_frame_begin(void);
void controls_frame_end(uint32_t raw, uint32_t written);
uint32_t controls_p2_buttons(uint32_t raw);
void controls_tables(uint32_t p1side, int p2_on);
uint32_t controls_word_bits(int player);
// F3.15: the ZL / ZR (SL / SR) rows of CONTROL SETTINGS
void controls_init(uint32_t (*alloc)(uint32_t size));
void controls_set_editor(int player);                     // who drives the screen (1: P2 in their own pause)
uint32_t controls_dirs(uint32_t word);                    // F3.16: D-pad and stick both move (no MAIN CONTROL)
int controls_screen(void);                                // CONTROL SETTINGS is visible
uint32_t controls_draw_format(uint32_t ra, uint32_t item);  // f_088E512C's format for a value (0: keep)
struct Ctx;
void controls_draw_extra(const struct Ctx *call);         // F3.16: after the ZL row, "P1" / "P2"
void controls_hold_prompt(struct Ctx *call);              // G14: Practice Hold R3+SCROLL / hide on single Joy-Con

void extras_frame(void);  // block A (nx/game/extras.c): unlocks, Practice
void jinpachi_trace_frame(void);  // G29 debug (nx/game/jinpachi.c, TKDR_JIN_TRACE=1)
void extras_select_frame(void);  // B7: every frame the character select runs (Jinpachi's icon)
void extras_select_after(uint32_t cur);  // S2.37: VS CPU / VS BATTLE stage select trigger
void stagebgm_frame(void);  // B13 (nx/game/stagebgm.c): the SOUND OPTIONS row STAGE BGM
void p2_init(void);    // reserve the second pad in guest memory (after sysmem_init)
int p2_active(void);   // VS local on
int p2_mode(void);     // B7b: the last mode the menu launched (f_0898D4E8; -1 none)
// F3.3: text of player 2's character selector (P2 presses SELECT / Minus), or NULL when nothing to show
const char *p2_overlay_text(void);

#ifdef __cplusplus
}
#endif
