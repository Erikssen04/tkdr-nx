// Local 2-player VS for Tekken: Dark Resurrection (F3, ARQUITECTURA_NX.md 3.4). Research tools: p2_debug.c.
//
// What the game does (generated C, ULUS-10139 v1.00):
// - f_08A1EC60 refreshes the global pad 0x09BA53C0 once per frame (f_08A1ED74: +8 pressed, +12 released,
//   +16 held PSP bits, +20 ~held, +24/+26 analog s16, +28 "active").
// - f_0894B188 fills the per-side source table 0x09B108C4 (2 x 8 bytes): offline, local side = global pad,
//   the other side = NULL; with an ad-hoc session each side gets its network source.
// - f_0894B63C(side) returns the engine's input word for a side: it converts the side's source with
//   f_0894B444 only when ad-hoc is active or the side is the local one (f_0882F788); otherwise 0.
// - The fighter objects (pointers at 0x08B75730 / +4) hold their side at +0x12 (s16) and a "driven by the CPU"
//   byte at +0x1C0 (1 for the dummy / CPU side).
// - f_08832F20(fighter, code) loads a fighter: code (+0x42) indexes the table 0x08ACA27C (86 x 36 bytes:
//   +0 model | costume << 16, +4 name index into the pointer table 0x08AFAFE0, +8 character id).
//   Quick Battle passes the player's own code for the opponent (a mirror match); Practice, the dummy's.
// With VS on: a second pad object (same layout) is filled from g_buttons2 at the same instant as pad 1, put in
// the table for the non-local side, that side's input goes through the network converter, its fighter's CPU
// byte is cleared. (Test tool, off since F3.16: TKDR_P2_PICKER=1 lets P2 pick the character with SELECT / Minus.)
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "recomp.h"
#include "p2.h"

void f_08A1EC60_orig(Ctx *c);
void f_0894B188_orig(Ctx *c);
void f_0894B63C_orig(Ctx *c);
void f_08832F20_orig(Ctx *c);
void f_0894B73C_orig(Ctx *c);
void f_0894B444(Ctx *c);
void f_0882F788(Ctx *c);
uint32_t sysmem_alloc(uint32_t size, int type, uint32_t addr, uint32_t align);
uint64_t hle_time_us(void);
void p2_debug_frame(void);
int p2_debug_trace(void);

#define SIDE_TABLE 0x09B108C4u
#define FIGHTERS 0x08B75730u
#define F_SIDE 0x12u
#define F_CPU 0x1C0u
#define CODE_TABLE 0x08ACA27Cu
#define CODE_COUNT 85u  // entry 85 is a special one
#define NAME_PTRS 0x08AFAFE0u
#define FLOW_IDX 0x08B756BCu      // F3.8: the game's flow (f_08832244 runs method [FLOW_IDX]); 0 in the menus
#define MATCH_STATE 0x08B786D4u   // f_08823A20(): 9 while fighting (and during the KO replay)
#define F_HP 0x6AEu               // fighter health (s16)

// F3.9: player 2 only plays inside a match flow (character select, fight, results); in the menus the game sees
// nothing from pad 2 (the menus are player 1's; P2 in the menus is an optional improvement for later)
static int in_flow(void) { return mem_r32(FLOW_IDX) != 0; }
static int side_hp(uint32_t side) {  // -32768: no such fighter
    for (uint32_t k = 0; k < 2; k++) {
        uint32_t f = mem_r32(FIGHTERS + 4u * k);
        if (f >= 0x08800000u && f < 0x0A000000u && (uint32_t)(int16_t)mem_r16(f + 0x12) == side)
            return (int16_t)mem_r16(f + F_HP);
    }
    return -32768;
}

extern uint32_t g_buttons;  // player 1 (runtime/hle/display.c)
uint32_t g_buttons2;                          // PSP button bits of player 2 (frontend / INPUT2 script)
uint8_t g_analog2_x = 128, g_analog2_y = 128;
int g_p2_active = -1;                         // -1: read TKDR_VS on first use
int g_p2_pad_connected = -1;                  // the Switch frontend keeps it; PC: INPUT2 / P2_CONNECTED
static int s_forced = -1;                     // TKDR_VS: 1 always on (tests), 0 never (no VS BATTLE either), -1 unset
static int s_vsp;                             // the session was started from VS BATTLE (2 players from the menu)
static int s_joined;                          // a challenger joined this session (F3.6: VS CPU, Arcade, Tekken Bowl)
static uint32_t s_mode = 0xFFFFFFFFu;         // the last mode the menu launched (f_0898D4E8)
static uint32_t s_frame, s_sel_frame;         // frame counter; last frame the character select ran
static uint32_t s_swallow;                    // buttons kept from the game until released (the joining START)
static int s_pauser;                          // F3.11: 1 when player 2 pressed START last (the pause is theirs)
static uint32_t s_pad2;                       // guest address of the second pad object
static void comlist_side_restore(void);  // F3.11
static int player_input_ok(int player, uint32_t side), vs_turns_on(void), paused(void);  // F3.13
static void pause_frame(void), cpu_text_frame(int vs);                        // F3.14
static uint32_t s_rows_orig, s_rows_vs;
static uint32_t s_rows_arc, s_rows_arc_orig;  // G33: Arcade's pause without GHOST UPDATE (copy, game's)
#define PAUSE_ROW 24u
static uint32_t s_calls[2], s_nonzero[2], s_frames, s_last_word[2];

// Player 2 plays only in a session started from VS BATTLE (Quick Battle) or after a challenger joined; the session
// ends when the menu launches another mode. TKDR_VS=1 forces it on (tests), TKDR_VS=0 turns the whole VS off.
static void p2_env(void) {
    if (s_forced != -1) return;
    const char *e = getenv("TKDR_VS");
    s_forced = !e ? 2 : e[0] == '1' ? 1 : 0;
    fprintf(stderr, "p2: VS local %s\n", s_forced == 1 ? "siempre activo (TKDR_VS=1)"
                                         : s_forced ? "con VS BATTLE (Quick Battle)" : "desactivado (TKDR_VS=0)");
}
static int p2_vs_enabled(void) {
    p2_env();
    return s_forced != 0;
}
static int s_dummy;  // A2 (extras.c): Practice with TRAINING DUMMY = PLAYER 2
void p2_set_dummy(int on) {
    if (on != s_dummy) fprintf(stderr, "p2: Practica: maniqui %s\n", on ? "= PLAYER 2 (mando 2)" : "del juego");
    s_dummy = on;
    if (on) s_pauser = 0;  // A2b: the pause stays player 1's
}
int p2_mode(void) { return (int)s_mode; }  // B7b: the last mode launched (-1 none)

int p2_active(void) {
    p2_env();
    g_p2_active = s_forced == 1 || (s_forced && (s_vsp || s_joined || s_dummy));
    return g_p2_active;
}

static char s_overlay[96];
static double s_overlay_until;

static uint32_t guest_alloc(uint32_t size) { return sysmem_alloc(size, 1, 0, 0x100); }
void p2_init(void) {  // after sysmem_init, before the game runs
    s_pad2 = sysmem_alloc(32, 1, 0, 0x100);
    if (!s_pad2) return;
    memset(host(s_pad2), 0, 32);
    mem_w32(s_pad2 + 28, 1);
    fprintf(stderr, "p2: pad 2 en %08X\n", s_pad2);
    s_rows_vs = sysmem_alloc(4 * PAUSE_ROW, 1, 0, 0x100);  // F3.14: the pause rows without DIFFICULTY LEVEL
    s_rows_arc = sysmem_alloc(5 * PAUSE_ROW, 1, 0, 0x100);  // G33: Arcade's pause rows without GHOST UPDATE
    controls_init(guest_alloc);                             // F3.15
}

static uint32_t local_side(Ctx *c) {  // f_0882F788 clobbers caller-saved registers only
    f_0882F788(c);
    return c->r[2] & 1;
}

// ---------------------------------------------------------------- player 2's character (F3.3)

typedef struct {
    char name[20];
    uint16_t code;      // first code (costume 0)
    uint8_t costumes;
} Fighter;
static Fighter s_roster[48];
static int s_nroster;
static int s_sel_open, s_sel = -1, s_costume;
static int s_rematch;                                   // F3.8: REMATCH chosen in the VS BATTLE results menu
static uint32_t s_last_code[2] = {0xFFFFFFFFu, 0xFFFFFFFFu};  // the code each side loaded last  // s_sel = -1: the game decides
static uint32_t s_prev2;

static void roster_build(void) {  // from the game's own tables (no character data in the port)
    if (s_nroster) return;
    int last_name = -1;
    for (uint32_t k = 0; k < CODE_COUNT && s_nroster < 48; k++) {
        uint32_t e = CODE_TABLE + 36u * k, name_idx = mem_r32(e + 4);
        if (name_idx > 40) continue;
        if ((int)name_idx == last_name) {
            s_roster[s_nroster - 1].costumes++;
            continue;
        }
        last_name = (int)name_idx;
        Fighter *f = &s_roster[s_nroster++];
        uint32_t p = mem_r32(NAME_PTRS + 4u * name_idx);
        snprintf(f->name, sizeof f->name, "%s", (p >= 0x08800000u && p < 0x0A000000u) ? (const char *)host(p) : "?");
        f->code = (uint16_t)k;
        f->costumes = 1;
    }
    fprintf(stderr, "p2: %d luchadores leidos de la tabla del juego\n", s_nroster);
}

static void overlay_update(void) {
    if (s_sel < 0) snprintf(s_overlay, sizeof s_overlay, "P2: (el juego decide)   < >  ^ v traje   - cerrar");
    else
        snprintf(s_overlay, sizeof s_overlay, "P2: %s  (traje %d/%d)   < >  ^ v   - cerrar", s_roster[s_sel].name,
                 s_costume + 1, s_roster[s_sel].costumes);
}

// F3.16: the selector was a test tool (the character select of F3.5 replaced it): off unless TKDR_P2_PICKER=1. Off,
// Minus reaches the game like SELECT (CANCEL in CONTROL SETTINGS of P2's pause).
static int picker_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("TKDR_P2_PICKER");
        on = e && e[0] == '1';
    }
    return on;
}
// P2's own buttons drive the selector while it is open (the game then sees nothing from P2)
static uint32_t selector_input(uint32_t b) {
    if (!picker_on()) return b;
    uint32_t down = b & ~s_prev2;
    s_prev2 = b;
    if (down & 0x0001u) {  // SELECT / Minus: open or close
        roster_build();
        s_sel_open = !s_sel_open && s_nroster > 0;
        overlay_update();
        if (!s_sel_open) s_overlay_until = (double)hle_time_us() / 1e6 + 2.0;  // show the choice briefly
        if (!s_sel_open && s_sel >= 0)
            fprintf(stderr, "p2: elige %s traje %d (codigo %d)\n", s_roster[s_sel].name, s_costume + 1,
                    s_roster[s_sel].code + s_costume);
        return 0;
    }
    if (!s_sel_open) return b & ~0x0001u;  // Minus never reaches the game with VS on
    if (down & 0x0020u) s_sel = s_sel + 1 >= s_nroster ? -1 : s_sel + 1;             // RIGHT
    if (down & 0x0080u) s_sel = s_sel < 0 ? s_nroster - 1 : s_sel - 1;                // LEFT
    if (down & (0x0020u | 0x0080u)) s_costume = 0;
    if (s_sel >= 0 && (down & 0x0010u)) s_costume = (s_costume + 1) % s_roster[s_sel].costumes;  // UP
    if (s_sel >= 0 && (down & 0x0040u))
        s_costume = (s_costume + s_roster[s_sel].costumes - 1) % s_roster[s_sel].costumes;       // DOWN
    overlay_update();
    return 0;
}

const char *p2_overlay_text(void) {
    if (s_sel_open || (double)hle_time_us() / 1e6 < s_overlay_until) return s_overlay;
    return NULL;
}

// the fighter loader: the non-local side gets player 2's pick
void f_08832F20(Ctx *c) {
    uint32_t fighter = c->r[4], code = c->r[5];
    if (p2_active() && s_sel >= 0 && s_mode != 4) {  // F3.10: a team has several members: the game's select only
        uint32_t other = local_side(c) ^ 1u;
        if ((uint32_t)(int16_t)mem_r16(fighter + F_SIDE) == other) {
            code = s_roster[s_sel].code + (uint32_t)s_costume;
            fprintf(stderr, "p2: lado %u carga %s (codigo %u en vez de %u)\n", other, s_roster[s_sel].name, code,
                    c->r[5]);
        }
    }
    // F3.8: REMATCH in VS BATTLE loads again what each side had (the game's NEXT BATTLE picks a new opponent)
    uint32_t side = (uint32_t)(int16_t)mem_r16(fighter + F_SIDE);
    if (side < 2 && s_vsp && s_rematch && s_last_code[side] != 0xFFFFFFFFu && code != s_last_code[side]) {
        fprintf(stderr, "p2: REMATCH: lado %u carga otra vez el codigo %u (no %u)\n", side, s_last_code[side], code);
        code = s_last_code[side];
    }
    if (side < 2) s_last_code[side] = code;
    c->r[4] = fighter;
    c->r[5] = code;
    f_08832F20_orig(c);
}

// ---------------------------------------------------------------- input path

static void pad2_fill(uint32_t now) {  // f_08A1ED74's update
    uint32_t p = s_pad2, old = mem_r32(p + 16), changed = now ^ old;
    mem_w32(p + 8, changed & now);
    mem_w32(p + 12, changed & ~now);
    mem_w32(p + 16, now);
    mem_w32(p + 20, ~now);
    mem_w16(p + 24, (uint16_t)(((int)g_analog2_x << 1) - 256));
    mem_w16(p + 26, (uint16_t)((128 - (int)g_analog2_y) << 1));
}

static void p2_take_fighter(uint32_t side) {  // the CPU stops driving that side
    for (uint32_t k = 0; k < 2; k++) {
        uint32_t f = mem_r32(FIGHTERS + 4u * k);
        if (f < 0x08800000u || f >= 0x0A000000u) continue;
        if ((uint32_t)(int16_t)mem_r16(f + F_SIDE) == side && mem_r8(f + F_CPU)) mem_w8(f + F_CPU, 0);
    }
}

// B6: Tekken Bowl (mode 30) has its own hot-seat modes (2 PLAYERS; TOURNAMENT, 3 to 8 players on one PSP): the
// game reads only the global pad and the players pass the console. While Tekken Bowl runs (any flow but 0, the
// menus), pad 2 drives the global pad on player 2's turn. TKDR_BOWL_P2=0 turns it off.
// B6b: each pad only on its own turn (B6 merged both all the time, so either player moved the other).
// - Bowling (flow 19): BOWL_TURN is the bowler (0 player 1, 1 player 2; seen alternating every two balls, with
//   the "PLAYER n" label's x at 0x08B822F4: 200 / 340). From 2 on (TOURNAMENT) both pads count, as in B6.
// - Before (the select, flow 3): the cursor records' +12 is the code picked (-1 until then): player 1 picks
//   first, then player 2 (the blue cursor); once both have picked, both pads count.
#define BOWL_TURN 0x08B822CCu
static int pad2_connected(void);
static int bowl_whose(void) {  // 0 pad 1 only, 1 pad 2 only, 2 both
    if (mem_r32(FLOW_IDX) == 19) {
        uint32_t t = mem_r32(BOWL_TURN);
        return t > 1 ? 2 : (int)t;
    }
    int picked = (mem_r32(0x08B78970u + 12) != 0xFFFFFFFFu) + (mem_r32(0x08B78970u + 120 + 12) != 0xFFFFFFFFu);
    return picked;
}
static void bowl_frame(uint32_t b2) {
    static int on = -1;
    static uint32_t prev;
    if (on < 0) {
        const char *e = getenv("TKDR_BOWL_P2");
        on = !(e && e[0] == '0');
    }
    int active = on && s_mode == 30 && in_flow() && pad2_connected();
    static int was = -1, whose_was = -1;
    if (active != was) {
        if (active || was == 1) fprintf(stderr, "p2: Tekken Bowl: mando 2 %s\n", active ? "por turnos" : "fuera");
        was = active;
    }
    int whose = active ? bowl_whose() : -1;
    if (whose != whose_was) {
        if (active) fprintf(stderr, "p2: Tekken Bowl: turno de %s (flujo %u)\n",
                            whose == 0 ? "P1" : whose == 1 ? "P2" : "los dos", mem_r32(FLOW_IDX));
        whose_was = whose;
    }
    if (!active || whose == 0) {
        prev = 0;
        return;
    }
    b2 &= ~0x30000u;  // HOME / HOLD
    uint32_t p = 0x09BA53C0u, held1 = whose == 2 ? mem_r32(p + 16) : 0, held = held1 | b2;
    uint32_t pr1 = whose == 2 ? mem_r32(p + 8) : 0, rl1 = whose == 2 ? mem_r32(p + 12) : 0;
    mem_w32(p + 8, pr1 | (b2 & ~prev));
    mem_w32(p + 12, rl1 | (prev & ~b2 & ~held1));
    mem_w32(p + 16, held);
    mem_w32(p + 20, ~held);
    prev = b2;
    int ax = (int16_t)mem_r16(p + 24), ay = (int16_t)mem_r16(p + 26);
    int bx = ((int)g_analog2_x << 1) - 256, by = (128 - (int)g_analog2_y) << 1;
    if (whose == 1 || (abs(ax) < 64 && abs(ay) < 64 && (abs(bx) >= 64 || abs(by) >= 64))) {
        mem_w16(p + 24, (uint16_t)bx);
        mem_w16(p + 26, (uint16_t)by);
    }
}

// once per frame: refresh pad 1, then pad 2 at the same instant
void f_08A1EC60(Ctx *c) {
#ifdef __SWITCH__
    void tkdr_input_game_refresh(void);  // G31 (runtime/frontend.c): read the pads now, not a frame ago
    tkdr_input_game_refresh();
#endif
    uint32_t raw1 = controls_frame_begin(), wr1 = g_buttons;  // F3.12: ZL / ZR leave the PSP pad
    f_08A1EC60_orig(c);
    controls_frame_end(raw1, wr1);
    // F3.13: some skips (the round pose, state 12) read the global pad itself: when it is not player 1's turn
    // (player 2's intro, replay, pose or pause), the game sees pad 1 idle
    if (s_pad2 && p2_active() && vs_turns_on() && in_flow()) {
        Ctx save = *c;
        uint32_t p1side = local_side(c);
        *c = save;
        if (!player_input_ok(0, p1side)) {
            uint32_t p = 0x09BA53C0u, held = mem_r32(p + 16);
            mem_w32(p + 8, 0);
            mem_w32(p + 12, held);  // what was held counts as released
            mem_w32(p + 16, 0);
            mem_w32(p + 20, 0xFFFFFFFFu);
        }
    }
    uint32_t b2raw = controls_p2_buttons(g_buttons2);
    bowl_frame(b2raw);  // B6
    s_frame++;
    if (!p2_active()) s_prev2 = b2raw;  // a press made before joining is not a selector press
    if (s_pad2 && p2_active()) {
        uint32_t b = selector_input(b2raw);
        // A2b: in Practice player 2 only drives the dummy: no START (pause) nor SELECT; the menus are P1's
        if (s_dummy) b &= ~0x9u;
        if (s_swallow) {
            if (g_buttons2 & s_swallow) b &= ~s_swallow;
            else s_swallow = 0;
        }
        static int was_in = -1;
        if (in_flow() != was_in) {
            was_in = in_flow();
            fprintf(stderr, "p2: %s (flujo %u)\n", was_in ? "P2 juega" : "menus: P2 sin control", mem_r32(FLOW_IDX));
        }
        pad2_fill(in_flow() ? b : 0);
        p2_take_fighter(local_side(c) ^ 1u);
    }
    if (p2_debug_trace() && ++s_frames % 60 == 0) {
        fprintf(stderr, "p2t: local=%u tabla=[%08X %08X] pad1=%08X pad2=%08X B63C lado0 %u (!=0 %u, ult %08X) lado1 %u (!=0 %u, ult %08X)\n",
                local_side(c), mem_r32(SIDE_TABLE), mem_r32(SIDE_TABLE + 8), mem_r32(0x09BA53C0u + 16),
                s_pad2 ? mem_r32(s_pad2 + 16) : 0, s_calls[0], s_nonzero[0], s_last_word[0], s_calls[1],
                s_nonzero[1], s_last_word[1]);
        s_calls[0] = s_calls[1] = s_nonzero[0] = s_nonzero[1] = 0;
    }
    static int stlog = -1;  // tests: P2_STLOG=1 logs the match state and the pause as they change
    if (stlog < 0) stlog = getenv("P2_STLOG") != NULL;
    static uint32_t last_st = 0xFFFFFFFFu;
    uint32_t st_now = mem_r32(MATCH_STATE) | (mem_r32(0x08B78344u) ? 0x100u : 0);
    if (stlog && st_now != last_st) {
        fprintf(stderr, "p2st t=%.2f estado %u%s vida %d %d\n", (double)hle_time_us() / 1e6, st_now & 0xFF,
                st_now & 0x100 ? " (pausa)" : "", side_hp(0), side_hp(1));
        last_st = st_now;
    }
    pause_frame();           // F3.14
    cpu_text_frame(p2_active());
    comlist_side_restore();  // F3.11 (defined below)
    // F3.15: in player 2's pause, CONTROL SETTINGS (driven by P2) edits P2's profile
    controls_set_editor(s_pad2 && p2_active() && vs_turns_on() && paused() && s_pauser == 1);
    controls_tables(local_side(c), s_pad2 && p2_active());  // F3.12: each side with its player's profile
    p2_debug_frame();
    extras_frame();  // block A: everything unlocked, Practice (extras.c)
    stagebgm_frame();  // B13
}

// per-side sources: the non-local side reads pad 2 (offline only: with ad-hoc the game set both)
void f_0894B188(Ctx *c) {
    f_0894B188_orig(c);
    if (!s_pad2 || !p2_active()) return;
    uint32_t other = local_side(c) ^ 1u, slot = SIDE_TABLE + other * 8u;
    if (!mem_r32(slot) && !(mem_r32(s_pad2 + 16) & 0x30000u)) mem_w32(slot, s_pad2);  // HOME/HOLD: no input
}

// ---------------------------------------------------------------- the game's character select (F3.5)
// TKDR_P2_SEL=0 (config.txt) keeps the game's one-player flow; otherwise, with VS on:
// - f_0894B73C(side) = "which pad drives this side" (-1: none; offline only the local side gets 0). Its callers
//   (f_0894B7A0 counts them; f_0883F488 keeps the mask of human sides at 0x08C39B8C) now see a pad on player 2's
//   side too: the menus also obey pad 2 and Quick Battle shows the game's own side-2 cursor (blue).
// - The select runs f_08960F44(obj, cursors, flag) once per frame: two cursor records of 120 bytes, and for each k
//   f_0896012C(obj, cur[k], cur[1-k], flag), a state machine on +32/+33 (red 0x03 picking -> 0x1E done; blue 0x14
//   waiting for red -> 0x16 picking -> 0x1F done). +35 is the record's input side (0x09B108DC + 4 * side).
//   One-player quirks undone here: in some states the update reads the OTHER record's +35 (P1 picks both), the
//   blue cursor waits for the red one, and when blue confirms the game also writes 0x1E into the red record.
static int p2_sel_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("TKDR_P2_SEL");
        on = !(e && e[0] == '0');
    }
    return on && s_pad2 && p2_active() && !s_dummy;  // A2b: in Practice P1 picks the dummy (the game's flow)
}

// only while the character select runs: elsewhere (the menus) the game keeps listening to player 1 alone
void f_0894B73C(Ctx *c) {
    uint32_t side = c->r[4];
    f_0894B73C_orig(c);
    if (p2_sel_on() && side < 2 && c->r[2] == 0xFFFFFFFFu && s_frame - s_sel_frame < 3) {
        c->r[2] = 1;
        static int said;
        if (!said++) fprintf(stderr, "p2: lado %u con mando\n", side);
    }
}

void p2_debug_sel(uint32_t obj, uint32_t cur);
void f_08960F44_orig(Ctx *c);
void f_08960F44(Ctx *c) {
    uint32_t cur = c->r[5];
    s_sel_frame = s_frame;
    extras_select_frame();  // B7
    p2_debug_sel(c->r[4], cur);
    if (p2_sel_on() && mem_r8(cur + 120 + 33) == 0x14) mem_w8(cur + 120 + 33, 0x16);  // blue picks at once
    // F3.10: Team Battle (mode 4): blue waits in 0x1C for red's team (0x01 size, 0x02 members, 0x1D done), then
    // 0x17 (its team size) and 0x15 (its members)
    if (p2_sel_on() && s_mode == 4 && mem_r8(cur + 120 + 33) == 0x1C) mem_w8(cur + 120 + 33, 0x17);
    f_08960F44_orig(c);
    extras_select_after(cur);
}

void f_0896012C_orig(Ctx *c);
void f_0896012C(Ctx *c) {
    if (!p2_sel_on()) {
        f_0896012C_orig(c);
        return;
    }
    uint32_t cur = c->r[5], other = c->r[6];
    uint8_t cs = mem_r8(cur + 33), os = mem_r8(other + 33), side = mem_r8(other + 35);
    int keep = (cs == 0x15 || cs == 0x16) && os != 0x1E && os != 0x1F;
    mem_w8(other + 35, mem_r8(cur + 35));  // each record reads its own side
    f_0896012C_orig(c);
    mem_w8(other + 35, side);
    if (keep && mem_r8(cur + 33) == 0x1F && mem_r8(other + 33) != os) {  // red keeps picking
        fprintf(stderr, "p2: P2 elige; P1 sigue eligiendo (%02X, no %02X)\n", os, mem_r8(other + 33));
        mem_w8(other + 33, os);
    }
}

// ---------------------------------------------------------------- VS BATTLE in Quick Battle (F3.6)
// The Quick Battle menu (constructors f_08988A94 / f_08988CA0 (menu, ...), vtable 0x08B3200C) keeps its items in
// 8-byte slots at +88 (item, item+12), their count at +268: VS CPU (item_battle, mode 41), TEAM BATTLE (mode 4) and
// EXIT (index +80 = 2). The game ships an unused item_vsbattle (f_08986AB8(item, index, mode), vtable 0x08B32440)
// whose update (f_08986B58) only enables it with two pads, and the texts for it: "VS BATTLE" (group 0x14, id 16) and
// "VS mode in which 2 players compete on the same PSP (...)" (group 9, id 1002). It goes in as the third item, with
// a private mode id that the launcher turns into 41 (the VS CPU session) plus "player 2 plays" (s_vsp).
// TKDR_VS=0 leaves the menu as it was.
#define VSB_VTABLE 0x08B32440u
#define VSB_MODE 0x7F29u  // private: never reaches the game (f_0898D4E8 below)
#define VTB_MODE 0x7F04u  // F3.10: VS TEAM BATTLE, private too: mode 4 with two players
void f_08988A94_orig(Ctx *c);
void f_08988CA0_orig(Ctx *c);
void f_08988EAC_orig(Ctx *c);
void f_08986B58_orig(Ctx *c);
void f_08974144(Ctx *c);
void f_08986AB8(Ctx *c);
void f_08991460(Ctx *c);
void f_0885176C(Ctx *c);
void f_0885178C(Ctx *c);
void f_0898FF94(Ctx *c);

static uint32_t vs_item_new(Ctx *c, uint32_t menu, uint32_t mode) {
    c->r[4] = menu;  // allocate the item as the constructor does
    c->r[5] = 0;
    f_08974144(c);
    uint32_t item = c->r[2];
    if (!item) return 0;
    c->r[4] = item;
    c->r[5] = 0;
    c->r[6] = mode;
    f_08986AB8(c);
    return item;
}

#define QB_ITEMS 5  // VS BATTLE, VS TEAM BATTLE, VS CPU, TEAM BATTLE, EXIT (4 without VS TEAM BATTLE)
// TKDR_VS_TEAM=0 (config.txt): no VS TEAM BATTLE (the menu as in F3.9)
static int vs_team_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("TKDR_VS_TEAM");
        on = !(e && e[0] == '0');
    }
    return on;
}
static void qb_menu_add(Ctx *c, uint32_t menu) {
    if (!p2_vs_enabled() || mem_r32(menu + 268) != 3 || mem_r32(menu + 112)) return;
    Ctx save = *c;
    uint32_t item = vs_item_new(c, menu, VSB_MODE), team = item && vs_team_on() ? vs_item_new(c, menu, VTB_MODE) : 0;
    uint32_t add = team ? 2 : 1, n = 3 + add;
    if (item) {
        // F3.7: VS BATTLE first and (F3.10) VS TEAM BATTLE second; the game's three move down one slot per new item
        // (highlight and description follow +80)
        for (int k = 2; k >= 0; k--) {
            mem_w32(menu + 88 + 8 * (k + add), mem_r32(menu + 88 + 8 * k));
            mem_w32(menu + 92 + 8 * (k + add), mem_r32(menu + 92 + 8 * k));
        }
        mem_w32(menu + 88, item);
        mem_w32(menu + 92, mem_r32(item + 12));
        if (team) {
            mem_w32(menu + 96, team);
            mem_w32(menu + 100, mem_r32(team + 12));
        }
        for (uint32_t k = 0; k < n; k++) {
            uint32_t it = mem_r32(menu + 88 + 8 * k);
            if (it) mem_w32(it + 80, k);
        }
        mem_w32(menu + 268, n);
        f_0885176C(c);  // the layout pass the constructor ends with, now over the new count
        uint32_t a = c->r[2];
        f_0885178C(c);
        c->r[6] = a;
        c->r[7] = c->r[2];
        c->r[4] = menu;
        c->r[5] = 2;
        f_08991460(c);
        fprintf(stderr, "p2: Quick Battle: VS BATTLE anadido (item %08X)%s\n", item, team ? " y VS TEAM BATTLE" : "");
    }
    *c = save;
}
void f_08988A94(Ctx *c) {
    uint32_t menu = c->r[4];
    f_08988A94_orig(c);
    qb_menu_add(c, menu);
}
void f_08988CA0(Ctx *c) {
    uint32_t menu = c->r[4];
    f_08988CA0_orig(c);
    qb_menu_add(c, menu);
}

// f_08988EAC(menu) gives each slot its texts with f_0898FF94(item, label, description) (group << 16 | id):
// +88 VS CPU (0x140002, 0x1403E9), +96 TEAM BATTLE (0x140003, 0x1403EA), +104 EXIT (0xE0006, 0xE03EE).
// With VS BATTLE in +88 everything moved one slot down. VS BATTLE has no description (the game's mentions the PSP).
// F3.10: the game has no "VS TEAM BATTLE" text (its unused two-player label, group 0x14 id 17, says TEAM BATTLE
// again). It goes into an ad-hoc text record that the Switch never shows (group 0x0B id 49, "1 PLAYER ON A TEAM",
// long enough), rewritten in place in the loaded text resource each time the menu takes its texts.
#define VSB_DESC 0u
#define VTB_LABEL 0x000B0031u
#define VTB_FALLBACK 0x00140011u
static uint32_t vtb_label(void) {
    static const char orig[] = "\x31\x00\x0b\x00\xef\xbf\xb4\x02" "1 PLAYER ON A TEAM";
    static const char mine[] = "\xef\xbf\xb4\x02" "VS TEAM BATTLE";  // the NUL included
    static uint32_t at;
    if (at && !memcmp(host(at), orig, 8) && !memcmp(host(at + 8), mine + 4, sizeof mine - 4)) return VTB_LABEL;
    at = 0;
    for (uint32_t a = 0x08800000u; a < 0x09FF0000u && !at; a += 4)  // the text resource (found at 0x08F7xxxx)
        if (mem_r32(a) == 0x000B0031u && !memcmp(host(a), orig, sizeof orig)) at = a;
    if (!at) {
        fprintf(stderr, "p2: texto de VS TEAM BATTLE no encontrado: sale TEAM BATTLE\n");
        return VTB_FALLBACK;
    }
    memcpy(host(at + 4), mine, sizeof mine);
    fprintf(stderr, "p2: texto VS TEAM BATTLE en %08X\n", at);
    return VTB_LABEL;
}
void f_08988EAC(Ctx *c) {
    uint32_t menu = c->r[4], n = mem_r32(menu + 268);
    f_08988EAC_orig(c);
    if ((n != QB_ITEMS && n != QB_ITEMS - 1) || mem_r32(mem_r32(menu + 88)) != VSB_VTABLE) return;
    uint32_t txt[QB_ITEMS][2] = {{0x00140010u, VSB_DESC},    {0, VSB_DESC},                {0x00140002u, 0x001403E9u},
                                 {0x00140003u, 0x001403EAu}, {0x000E0006u, 0x000E03EEu}};
    const uint32_t(*t)[2] = txt;
    if (n == QB_ITEMS) txt[1][0] = vtb_label();
    else t = txt + 1;  // without VS TEAM BATTLE, rows 1.. take the next texts
    Ctx save = *c;
    c->r[4] = mem_r32(menu + 88), c->r[5] = txt[0][0], c->r[6] = txt[0][1];
    f_0898FF94(c);
    for (uint32_t k = 1; k < n; k++) {
        c->r[4] = mem_r32(menu + 88 + 8 * k), c->r[5] = t[k][0], c->r[6] = t[k][1];
        f_0898FF94(c);
    }
    *c = save;
}

// F3.14: the pause menu (f_0890AF2C) takes its rows from a static table chosen by mode: PAUSE_TYPES + 8 * type =
// {rows, count}, 24-byte rows with the label at +4 (group 0x0F: 1 RETURN TO GAME, 2 COMMAND LIST, 3 DIFFICULTY LEVEL,
// 9 CONTROL SETTINGS, 0xA RETURN TO MODE SELECT, 0xB GHOST UPDATE, 0xC RESTART). Type 1 (modes 2, 3, 4, 32 and 41:
// VS CPU, Team Battle...) is RETURN TO GAME, COMMAND LIST, DIFFICULTY LEVEL, CONTROL SETTINGS, RETURN TO MODE SELECT.
// In a VS session there is no CPU: type 1 points to a copy without the difficulty row while the session lasts.
// TKDR_VS_NODIFF=0 (config.txt) keeps it.
#define PAUSE_TYPES 0x08AE9F70u
// s_rows_orig, s_rows_vs (declared above): type 1's own rows; the copy (guest memory, p2_init)
// G33: type 0 is Arcade's alone (mode 0; the mode -> type jump table of f_0890AF2C): RETURN TO GAME, COMMAND LIST,
// DIFFICULTY LEVEL, CONTROL SETTINGS, GHOST UPDATE (0x000F000B, row 4), RETURN TO MODE SELECT. It points to a copy
// without GHOST UPDATE for good (ghosts are a network feature); f_0880E534 skips the row. TKDR_ARCADE_GHOST=1
// (config.txt) keeps it.
#define ARC_GHOST_ROW 4u
static void arcade_pause_once(void) {
    static int done;
    if (done) return;
    done = 1;
    const char *e = getenv("TKDR_ARCADE_GHOST");
    uint32_t rows = mem_r32(PAUSE_TYPES);
    if ((e && e[0] == '1') || !s_rows_arc) return;
    if (mem_r32(PAUSE_TYPES + 4) != 6 || mem_r32(rows + ARC_GHOST_ROW * PAUSE_ROW + 4) != 0x000F000Bu) {
        fprintf(stderr, "p2: pausa de Arcade inesperada (%08X, %u filas): GHOST UPDATE se queda\n", rows,
                mem_r32(PAUSE_TYPES + 4));
        return;
    }
    for (uint32_t k = 0, n = 0; k < 6; k++)
        if (k != ARC_GHOST_ROW) memcpy(host(s_rows_arc + PAUSE_ROW * n++), host(rows + PAUSE_ROW * k), PAUSE_ROW);
    s_rows_arc_orig = rows;
    mem_w32(PAUSE_TYPES, s_rows_arc);
    mem_w32(PAUSE_TYPES + 4, 5);
    fprintf(stderr, "p2: pausa de Arcade sin GHOST UPDATE\n");
}
static void pause_frame(void) {
    arcade_pause_once();
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("TKDR_VS_NODIFF");
        on = !(e && e[0] == '0');
    }
    uint32_t t = PAUSE_TYPES + 8u, rows = mem_r32(t);
    if (!s_rows_orig) {  // the game's table, checked once: 5 rows with DIFFICULTY LEVEL third
        if (!on || !s_rows_vs || mem_r32(t + 4) != 5 || mem_r32(rows + 2 * PAUSE_ROW + 4) != 0x000F0003u) {
            fprintf(stderr, "p2: tabla de la pausa inesperada (%08X, %u filas): DIFFICULTY LEVEL se queda\n", rows,
                    mem_r32(t + 4));
            s_rows_vs = 0;
            return;
        }
        s_rows_orig = rows;
        for (uint32_t k = 0, n = 0; k < 5; k++)
            if (k != 2) memcpy(host(s_rows_vs + PAUSE_ROW * n++), host(rows + PAUSE_ROW * k), PAUSE_ROW);
    }
    uint32_t want = s_vsp ? s_rows_vs : s_rows_orig;
    if (rows != want) {
        mem_w32(t, want);
        mem_w32(t + 4, s_vsp ? 4 : 5);
        fprintf(stderr, "p2: pausa %s DIFFICULTY LEVEL\n", s_vsp ? "sin (VS)" : "con");
    }
}
// F3.14: the character select shows "SELECT CPU CHARACTER" (group 0x14, id 14) at the bottom right for side 2. In a
// VS session the record's text is emptied (first byte 0) and given back when the session ends. The record is looked
// up in the loaded text resource (0x08F7xxxx) at most every 2 s while it is not found or moved. TKDR_VS_NOCPU=0
// (config.txt) keeps the text.
static void cpu_text_frame(int vs) {
    static const char tail[] = "ELECT CPU CHARACTER";
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("TKDR_VS_NOCPU");
        on = !(e && e[0] == '0');
    }
    if (!on) return;
    static uint32_t at, last_scan;
    static int blank;
    if (at && (mem_r32(at) != 0x0014000Eu || memcmp(host(at + 9), tail, sizeof tail))) at = 0;
    if (!at) {
        if (s_frame - last_scan < 120 && last_scan) return;
        last_scan = s_frame;
        for (uint32_t a = 0x08F00000u; a < 0x09100000u && !at; a += 4)
            if (mem_r32(a) == 0x0014000Eu && mem_r32(a + 4) == 0x02B4BFEFu && !memcmp(host(a + 9), tail, sizeof tail))
                at = a;
        if (!at) return;
        blank = mem_r8(at + 8) == 0;
    }
    if (vs != blank) {
        mem_w8(at + 8, vs ? 0 : 'S');
        blank = vs;
        fprintf(stderr, "p2: SELECT CPU CHARACTER %s (%08X)\n", vs ? "oculto" : "devuelto", at);
    }
}

// The pause's input (f_0880E534) acts by mode type and cursor row (PAUSE_CURSOR, jump tables per type), not by the
// row records: around it the cursor is the game's own row (0..4), elsewhere (the drawing) the shown one (0..3). The
// difficulty row (2) is skipped in the direction the cursor came from.
#define PAUSE_CURSOR 0x08B7837Cu
void f_0880E534_orig(Ctx *c);
void f_0880E534(Ctx *c) {
    uint32_t mode = mem_r32(0x08B7519Cu);  // G_STATE (below): the game's mode
    // the hidden row: DIFFICULTY LEVEL (2) in a VS session, GHOST UPDATE (4) in Arcade (G33)
    uint32_t skip = 0;
    if (s_rows_vs && s_rows_orig && mem_r32(PAUSE_TYPES + 8u) == s_rows_vs && (mode == 4 || mode == 41)) skip = 2;
    else if (s_rows_arc_orig && mem_r32(PAUSE_TYPES) == s_rows_arc && mode == 0) skip = ARC_GHOST_ROW;
    uint32_t shown = mem_r32(PAUSE_CURSOR), game = skip && shown >= skip ? shown + 1 : shown;
    if (skip) mem_w32(PAUSE_CURSOR, game);
    f_0880E534_orig(c);
    if (!skip) return;
    uint32_t now = mem_r32(PAUSE_CURSOR);
    if (now == skip) now = game < skip ? skip + 1 : skip - 1;
    mem_w32(PAUSE_CURSOR, now > skip ? now - 1 : now);
}

// item_vsbattle's update: the game greys it out unless both sides have a pad (offline only one does); here it
// follows player 2's real pad (F3.7: greyed out and unreachable while it is disconnected)
static int pad2_connected(void);
int p2_pad2_connected(void) { return pad2_connected(); }  // A2 (extras.c)
static int pad2_connected(void) {
    if (g_p2_pad_connected >= 0) return g_p2_pad_connected;
    const char *e = getenv("P2_CONNECTED");
    return e ? e[0] == '1' : getenv("INPUT2") != NULL;
}
void f_08986B58(Ctx *c) {
    uint32_t item = c->r[4];
    f_08986B58_orig(c);
    if (!p2_vs_enabled()) return;
    int on = pad2_connected();
    mem_w32(item + 84, on ? 2 : 1);  // 2 = enabled, 1 = greyed out
    c->r[2] = on;                    // it also returns "enabled"
}

// The mode menu launches a mode with f_0898D4E8(obj, id) (id -> obj+88). Known: 0 Arcade, 4 Team Battle,
// 10 Gold Rush, 13 Practice, 30 Tekken Bowl, 41 Quick Battle > VS CPU; -1 and 19 come from other callers.
// Every launch ends the previous VS session. Research: P2_MODE_MAP="from=to" swaps one id (and logs the stack).
void f_0898D4E8_orig(Ctx *c);
void f_0898D4E8(Ctx *c) {
    uint32_t id = c->r[5];
    if (id == VSB_MODE) c->r[5] = 41;
    if (id == VTB_MODE) c->r[5] = 4;
    s_vsp = id == VSB_MODE || id == VTB_MODE;
    s_rematch = 0;
    s_joined = 0;
    s_mode = c->r[5];
    p2_active();
    fprintf(stderr, "p2: modo %d%s\n", (int)s_mode, !s_vsp ? "" : s_mode == 4 ? " (VS TEAM BATTLE: 2 jugadores)"
                                                                               : " (VS BATTLE: 2 jugadores)");
    const char *m = getenv("P2_MODE_MAP");
    if (m) {
        unsigned from, to;
        if (sscanf(m, "%u=%u", &from, &to) == 2 && id == from) c->r[5] = to;
        fprintf(stderr, "p2: modo %u -> %u (obj %08X) pila:", id, c->r[5], c->r[4]);
        for (uint32_t o = 0; o < 256; o += 4) {
            uint32_t w = mem_r32(c->r[29] + o);
            if (w >= 0x08804000u && w < 0x08AA0000u && !(w & 3)) fprintf(stderr, " +%u:%08X", o, w);
        }
        fprintf(stderr, "\n");
    }
    f_0898D4E8_orig(c);
}

// ---------------------------------------------------------------- end of the match in VS BATTLE (F3.7, F3.8)
// f_08823D90(fighterA, fighterB) announces the result: r16 = "A lost" (fighter +146: 1 won / -1 lost; both -1:
// draw, 12). Normally r16 is compared with f_0882F7D0() (the player's side); when G+38 == 1, with G+40. Equal:
// 10 (YOU WIN, voice 43), else 11 (YOU LOSE, voice 44), stored in 0x08B78714. In a VS BATTLE session there is no
// loser to punish: G+40 is set to "A lost" so that the comparison always says YOU WIN.
#define G_STATE 0x08B7519Cu
// TKDR_VS_RESULTS=0 (config.txt) keeps the game's own ending in VS BATTLE (YOU LOSE, CONTINUE, GAME OVER).
static int vs_results(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("TKDR_VS_RESULTS");
        on = !(e && e[0] == '0');
    }
    return on && s_vsp;
}
// F3.10: the CHARACTER SELECT / REMATCH / EXIT menu is VS BATTLE's (mode 41); VS TEAM BATTLE keeps the game's own
// TEAM BATTLE RESULTS screen (cross RETRY, triangle CHARACTER SELECT, START EXIT), which already suits two players
static int vs_results_menu(void) { return vs_results() && s_mode == 41; }
void f_08823D90_orig(Ctx *c);
void f_08823D90(Ctx *c) {
    uint32_t a = c->r[4], b = c->r[5];
    if (!vs_results() || (int16_t)mem_r16(a + 146) == (int16_t)mem_r16(b + 146)) {
        f_08823D90_orig(c);
        return;
    }
    uint8_t g38 = mem_r8(G_STATE + 38), g40 = mem_r8(G_STATE + 40);
    mem_w8(G_STATE + 38, 1);
    mem_w8(G_STATE + 40, (int16_t)mem_r16(a + 146) < 1);
    f_08823D90_orig(c);
    mem_w8(G_STATE + 38, g38);
    mem_w8(G_STATE + 40, g40);
    fprintf(stderr, "p2: fin del combate en VS BATTLE: resultado %u (10 = YOU WIN) G+40 %u G+45 %u\n",
            mem_r32(0x08B78714u), g40, mem_r8(G_STATE + 45));
}

// After the winner's pose, in VS CPU (mode 41), f_088F4224(G) runs the results menu (cursor 0x08C38DB0, moved with
// the input of side G+40, the player's) and f_088F4098(G) acts on it: 0 NEXT BATTLE (a new opponent for side
// G+41), 1 CHARACTER SELECT, 2 EXIT. Both take
// G+45 (the side that lost) == G+40 as "the player lost": no menu, and the cursor forced to 3 = CONTINUE (flow
// index 24 at 0x08B756C0, f_088358CC, scene 8) and then GAME OVER. Found with a store watch on 0x08B756BC (PC ww1).
// In a VS BATTLE session the menu always comes up (G+45 is made different from G+40 during those two calls) and
// it reads CHARACTER SELECT / REMATCH / EXIT: row 0 does what row 1 did, and row 1 is NEXT BATTLE keeping both
// characters (the labels are swapped where f_08900D3C draws them).
#define CURSOR_RESULTS 0x08C38DB0u
// G33/G35: after REMATCH the game (NEXT BATTLE) shows only side 1's intro (it sets state 2 with f_08823810(3);
// scene index: 2 -> state 1 (side 0's intro), 3 -> state 2 (side 1's), 4..7 -> 4; f_08823AA0 asks for the next
// state from inside a state). G+22 / G+23 = side 0's / side 1's intro already seen: the end of state 1 asks for 2
// unless G+23 is set, then for 4 READY (measured in PC). The user wants both intros in a VS BATTLE rematch, as in
// the first fight: scene 2 is set instead and G+22 / G+23 are cleared, so 1 -> 2 -> 4 as the first time.
// TKDR_VS_REMATCH_INTRO=0 (config.txt): as the game does.
// G36: that gave state 1 with side 1's intro (console and PC, captures): the intro's camera scene is chosen
// before, from G+22 (f_08823C68 and 0x08834D50: G+22 set -> f_08806BA4(3), side 1's; clear -> 2, side 0's), and
// the scene's script points the camera at that side (0x08B78730 = side 1's record in state 1). Now G+22 / G+23 are
// cleared as soon as REMATCH is confirmed, before the game picks the scene; the hook below stays as a backstop.
static int rematch_intro_on(void) {
    static int on = -1;
    if (on < 0) on = !(getenv("TKDR_VS_REMATCH_INTRO") && getenv("TKDR_VS_REMATCH_INTRO")[0] == '0');
    return on;
}
static int s_intro_pending;  // a REMATCH was chosen in the VS BATTLE results menu (G35)
void f_08823810_orig(Ctx *c);
void f_08823810(Ctx *c) {
    int on = rematch_intro_on();
    uint32_t n = c->r[4];  // scene index
    if (s_intro_pending && n == 2 && on && vs_results_menu()) {
        fprintf(stderr, "p2: REMATCH: estado 1 (presentacion del lado 0) pedido por el juego\n");
        s_intro_pending = 0;
    } else if (s_intro_pending && n == 3 && on && vs_results_menu()) {
        fprintf(stderr, "p2: REMATCH: las dos presentaciones (G+21..23 = %u %u %u; estado 1 en vez de 2)\n",
                mem_r8(G_STATE + 21), mem_r8(G_STATE + 22), mem_r8(G_STATE + 23));
        c->r[4] = 2;
        mem_w8(G_STATE + 22, 0);
        mem_w8(G_STATE + 23, 0);
        s_intro_pending = 0;
    } else if (n >= 2 && n <= 7) {
        s_intro_pending = 0;
    }
    f_08823810_orig(c);
}
void f_088F4224_orig(Ctx *c);
void f_088F4098_orig(Ctx *c);
static void results_menu_call(Ctx *c, void (*orig)(Ctx *), int confirm) {
    uint32_t g = c->r[4];
    uint8_t g45 = mem_r8(g + 45), g40 = mem_r8(g + 40);
    int vs = vs_results_menu() && g == G_STATE, fix = vs && g45 == g40;
    if (fix) mem_w8(g + 45, g40 ^ 1u);
    static int opened;
    if (vs && !confirm && !opened++ && getenv("P2_RESROW"))  // tests: start on that row (the timer confirms it)
        mem_w32(CURSOR_RESULTS, (uint32_t)atoi(getenv("P2_RESROW")));
    if (!vs) opened = 0;
    uint32_t row = mem_r32(CURSOR_RESULTS);
    orig(c);
    if (vs && confirm && row < 2) {
        s_rematch = (row == 0);  // S2.12: row 0 = REMATCH (1 line), row 1 = CHARACTER\nSELECT (2 lines), native alignment
        s_intro_pending = s_rematch;  // G35
        if (s_rematch && rematch_intro_on()) {  // G36: before the game picks the intro scene
            fprintf(stderr, "p2: REMATCH: G+21..23 = %u %u %u -> G+22 y G+23 a 0\n", mem_r8(G_STATE + 21),
                    mem_r8(G_STATE + 22), mem_r8(G_STATE + 23));
            mem_w8(G_STATE + 22, 0);
            mem_w8(G_STATE + 23, 0);
        }
        fprintf(stderr, "p2: VS BATTLE: resultados -> %s\n", row == 0 ? "REMATCH" : "CHARACTER SELECT");
    }
    if (fix) mem_w8(g + 45, g45);
    static int said;
    if (fix && !said++) fprintf(stderr, "p2: VS BATTLE: menu de resultados en vez de CONTINUE (pierde el lado %u)\n", g45);
    if (!fix) said = 0;
}
void f_088F4224(Ctx *c) { results_menu_call(c, f_088F4224_orig, 0); }
void f_088F4098(Ctx *c) { results_menu_call(c, f_088F4098_orig, 1); }

// labels: f_08900D3C draws the three rows with f_088E512C(format, ...), the label (group << 16 | id) being the
// argument at the caller's sp+0: 0x14001B NEXT BATTLE, 0x14001C CHARACTER\nSELECT, 0x140020 EXIT
void f_08900D3C_orig(Ctx *c);
void f_088E512C_orig(Ctx *c);
static int s_results_draw;
void f_08900D3C(Ctx *c) {
    s_results_draw = vs_results_menu();
    f_08900D3C_orig(c);
    s_results_draw = 0;
}
#define HUD_MODE_RA 0x0883FE50u  // return address of the HUD's mode-name draw (label 0x140002 = VS CPU)
void f_088E512C(Ctx *c) {
    static int hud_on = -1;
    if (hud_on < 0) hud_on = !getenv("TKDR_VS_HUD") || atoi(getenv("TKDR_VS_HUD")) != 0;  // TKDR_VS_HUD=0: as the original
    if (hud_on && s_vsp && c->r[31] == HUD_MODE_RA) {
        // B8 / S2.9: the mode name at the top right of the combat HUD (drawn by f_0883FDF4 -> f_088E512C at 0x0883FE50):
        // VS CPU uses 0x00140002 (case 24 of f_08840470); TEAM BATTLE uses 0x0006008F (case 8, via f_088408D4).
        uint32_t sp = c->r[29], l = mem_r32(sp), dst = 0;
        if (l == 0x00140002u) dst = 0x00140010u;                      // VS CPU -> VS BATTLE
        else if (l == 0x0006008Fu && s_mode == 4) dst = vtb_label();  // TEAM BATTLE -> VS TEAM BATTLE
        if (dst) {
            static uint32_t logged;
            mem_w32(sp, dst);
            if (logged != l) {
                logged = l;
                fprintf(stderr, "p2: HUD combate %08X -> %08X (modo %u)\n", l, dst, s_mode);
            }
        }
    }
    if (s_results_draw) {
        uint32_t sp = c->r[29], l = mem_r32(sp);
        if (l == 0x0014001Bu) mem_w32(sp, 0x0014001Eu);  // row 0: NEXT BATTLE -> REMATCH (row 1 stays CHARACTER\nSELECT)
    }
    controls_hold_prompt(c);  // G14: R3+SCROLL on full pad, hide SCROLL on single Joy-Con
    uint32_t fmt = controls_draw_format(c->r[31], c->r[16]);  // F3.15: "ZL LP+RP" in CONTROL SETTINGS
    if (!fmt) {
        f_088E512C_orig(c);
        return;
    }
    c->r[4] = fmt;
    Ctx call = *c;
    f_088E512C_orig(c);
    controls_draw_extra(&call);  // F3.16: "P1" / "P2"
}

static void note_word(uint32_t side, uint32_t w) {
    if (side > 1) return;
    s_calls[side]++;
    if (w) {
        s_nonzero[side]++;
        s_last_word[side] = w;
    }
}

// F3.9 / F3.13: what each player may do, by match state (MATCH_STATE: 1 side 0's intro, 2 side 1's intro, 4 READY,
// 5 fighting, 6 and 8 the KO, 9 its replay, 12 round won, 10 match won, 37/38 poses, 39 results menu; P2_STLOG=1
// logs them). The game lets side 0 skip everything (some skips read the global pad itself): in a VS session each
// player only skips their own intro, and the replay and the poses only after knocking the other out (P1 also after
// a time-out or a double KO, as the game does). The pause (PAUSED, read by f_0880DA5C) belongs to whoever paused:
// the other player does nothing until it ends. Outside a match flow, P2 does nothing.
#define PAUSED 0x08B78344u
static int paused(void) { return mem_r32(PAUSED) != 0; }
// the side that won the round by KO, kept from the KO on (in state 12 the game already refilled the health)
static int ko_winner(void) {
    static int winner = -1;
    uint32_t st = mem_r32(MATCH_STATE);
    if ((st == 6 || st == 8 || st == 9) && winner < 0) {
        int h0 = side_hp(0), h1 = side_hp(1);
        if (h0 <= 0 && h1 > 0) winner = 1;
        else if (h1 <= 0 && h0 > 0) winner = 0;
    } else if (st != 6 && st != 8 && st != 9 && st != 10 && st != 12 && st != 37 && st != 38)
        winner = -1;
    return winner;
}
static int player_input_ok(int player, uint32_t side) {
    if (s_frame - s_sel_frame < 3) return 1;  // character select
    if (paused()) return s_pauser == player;
    uint32_t st = mem_r32(MATCH_STATE);
    int w = ko_winner();
    if (st == 1 || st == 2) return side == st - 1;
    if (st == 6 || st == 8 || st == 9) return side_hp(0) > 0 && side_hp(1) > 0 ? 1 : w < 0 ? player == 0 : w == (int)side;
    if (st == 10 || st == 12 || st == 37 || st == 38) return w < 0 ? player == 0 : w == (int)side;
    if (st == 5) return 1;
    if (st == 17 && s_dummy) return 1;  // A2: Practice's fight state, with PLAYER 2 as the dummy
    return player == 0;  // 4 READY, 39 results: player 1 as in the game
}
static int p2_input_ok(uint32_t p2side) { return in_flow() && player_input_ok(1, p2side); }
static int p2_start_ok(uint32_t p2side) { return s_frame - s_sel_frame >= 3 && p2_input_ok(p2side); }
// TKDR_VS_TURNS=0 (config.txt): player 1 skips and drives the pause as before F3.13
static int vs_turns_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("TKDR_VS_TURNS");
        on = !(e && e[0] == '0');
    }
    return on;
}

// combat input per side: the non-local side converts pad 2 like the network path does
void f_0894B63C(Ctx *c) {
    uint32_t side = c->r[4];
    if (s_pad2 && p2_active()) {
        uint32_t other = local_side(c) ^ 1u;
        if (side == other && mem_r32(SIDE_TABLE + side * 8u) == s_pad2) {
            c->r[4] = s_pad2;
            f_0894B444(c);  // result in r2
            if (!p2_input_ok(side)) c->r[2] = 0;
            else c->r[2] = controls_dirs(c->r[2]) | controls_word_bits(1);  // F3.12: player 2's ZL / ZR
            note_word(side, c->r[2]);
            return;
        }
    }
    c->r[4] = side;
    f_0894B63C_orig(c);
    // local_side clobbers r2 (before F3.12 the word got lost here); F3.16: D-pad and stick both move
    uint32_t word = controls_dirs(c->r[2]), local = local_side(c);
    // F3.12: player 1's ZL / ZR in a match; F3.15: also in CONTROL SETTINGS from OPTIONS (holding them picks their box)
    if (side == local && (in_flow() || controls_screen())) word |= controls_word_bits(0);
    // F3.7/F3.9: the pause, skipping the replay and the poses read side 0 only (0x09B108DC...). In a VS session
    // player 2's START (engine bit 0x800) also reaches side 0 when player_input_ok lets P2 (pause while both fight,
    // P2's own intro, the replay and the poses after P2 won by KO). F3.13: P1's word is cleared when it is not P1's
    // turn, and in P2's pause side 0 (the pause menu) reads pad 2 instead (TKDR_VS_TURNS=0: as before).
    if (side == 0 && s_pad2 && p2_active()) {
        // F3.11: who pressed START last (the pause belongs to them: COMMAND LIST shows their character); only
        // outside the pause (F3.13: inside it the other player is muted)
        int p1 = (word & 0x800u) != 0;
        int p2 = (mem_r32(s_pad2 + 16) & 0x8u) && p2_start_ok(local ^ 1u);
        static int was1, was2;
        if (!paused() && p1 && !was1) s_pauser = 0;
        else if (!paused() && p2 && !was2 && !p1) s_pauser = 1;
        was1 = p1, was2 = p2;
        if (vs_turns_on() && in_flow()) {
            if (!player_input_ok(0, local)) word = 0;  // P1 does not skip P2's intro, replay or pose
            if (paused() && s_pauser == 1) {           // P2's pause: side 0 (the pause menu) reads P2's pad
                Ctx save = *c;
                c->r[4] = s_pad2;
                f_0894B444(c);
                word = controls_dirs(c->r[2]) | controls_word_bits(1);  // F3.15: P2's ZL / ZR in their CONTROL SETTINGS
                *c = save;
            }
        }
        if (p2) word |= 0x800u;
    } else if (side == local && s_pad2 && p2_active() && vs_turns_on() && in_flow() && !player_input_ok(0, local))
        word = 0;
    c->r[2] = word;
    note_word(side, c->r[2]);
}

// ---------------------------------------------------------------- player 2's COMMAND LIST (F3.11)
// The pause menu's COMMAND LIST (tcb_swg_comlist_t, vtable 0x08AEAA9C, constructors f_0890B980 / f_0890BA5C) takes
// the character and the "When character is facing ..." text from the player's side, f_0882F7D0(): its update
// f_0890C124 passes that side to f_0890BC78 (the list) and reads the facing at +450 of the side's fighter
// (0x08B75730[side]). When player 2 paused, the update sees player 2's side. TKDR_P2_COMLIST=0 keeps P1's list.
static int s_comlist;
static int comlist_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("TKDR_P2_COMLIST");
        on = !(e && e[0] == '0');
    }
    return on;
}
void f_0890C124_orig(Ctx *c);
// The list itself is drawn by f_0880EA4C -> f_0880F750(fighter[s], fighter[s ^ 1]) with s = the halfword at
// COMLIST_SIDE (+48 of the command list state 0x08B7833C; +28 = list open). It stays 0 (player 1) in the pause, so
// it is set to player 2's side while P2's list is open and given back when the list closes (f_08A1EC60 hook).
#define COMLIST_SIDE 0x08B7836Cu
static uint32_t s_comlist_frame;
static int s_comlist_saved = -1;
static void comlist_side_restore(void) {
    if (s_comlist_saved < 0 || s_frame - s_comlist_frame < 3) return;
    mem_w16(COMLIST_SIDE, (uint16_t)s_comlist_saved);
    s_comlist_saved = -1;
}
void f_0890C124(Ctx *c) {
    s_comlist = comlist_on() && s_pad2 && p2_active() && s_pauser;
    static int said;
    if (s_comlist && !said++) fprintf(stderr, "p2: COMMAND LIST de P2 (ha pausado P2)\n");
    if (!s_comlist) said = 0;
    if (s_comlist) {
        if (s_comlist_saved < 0) s_comlist_saved = mem_r16(COMLIST_SIDE);
        Ctx save = *c;  // local_side clobbers the argument registers
        uint32_t p2side = local_side(c) ^ 1u;
        *c = save;
        mem_w16(COMLIST_SIDE, (uint16_t)p2side);
        s_comlist_frame = s_frame;
    } else if (s_comlist_saved >= 0) {
        s_comlist_frame = s_frame - 3;  // player 1's list: give the side back at once
        comlist_side_restore();
    }
    f_0890C124_orig(c);
    s_comlist = 0;
}
void f_0882F7D0_orig(Ctx *c);
// the two calls in f_0890C124: the facing for "When character is facing ..." (0x0890C3A0) and the highlighted row
// (0x0890C26C, f_0890BC78 / f_0890BD54). The list scrolls and cancels with the input of COMLIST_SIDE: player 2.
void f_0882F7D0(Ctx *c) {
    uint32_t ra = c->r[31];
    f_0882F7D0_orig(c);
    if (s_comlist && (ra == 0x0890C3A8u || ra == 0x0890C284u)) c->r[2] ^= 1u;
}
