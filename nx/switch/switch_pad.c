// Nintendo Switch libnx pad input for tkdr-nx (F1.3; the Plus+Minus exit chord was removed in F3.9).

#ifdef __SWITCH__

#include "switch_pad.h"
#include "p2.h"

#include <switch.h>
#include <limits.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

static PadState s_pad_p1;
static PadState s_pad_p2;  // F3.2
static int s_last_connected2 = -1;
static int s_inited = 0;
static int s_exit_req = 0;
static int s_last_connected = -1;
static u32 s_last_style = 0;

static uint8_t stick_to_u8(int32_t val) {
    int32_t norm = (val + 32768) >> 8;
    if (norm < 0) norm = 0;
    if (norm > 255) norm = 255;
    return (uint8_t)norm;
}

// F3.12: what each button does is the player's profile, kept by the game side (nx/game/controls.c) and edited in
// the game's CONTROL SETTINGS. Here: which kind of controller each player holds, and ZL / ZR as extra bits
// (TKDR_X_ZL / TKDR_X_ZR) that never reach the PSP pad as such. TKDR_BTN_L/R/ZL/ZR in config.txt only seed the
// profiles when controles.txt does not exist yet.
static int pad_kind(u32 style) {
    if (style & HidNpadStyleTag_NpadFullKey) return TKDR_PAD_PRO;
    if (style & (HidNpadStyleTag_NpadHandheld | HidNpadStyleTag_NpadJoyDual)) return TKDR_PAD_DUAL;
    if (style & (HidNpadStyleTag_NpadJoyLeft | HidNpadStyleTag_NpadJoyRight)) return TKDR_PAD_SINGLE;
    return -1;
}
static uint32_t stick_dirs(HidAnalogStickState st) {
    const int32_t dz = 16384;  // half deflection
    uint32_t m = 0;
    if (st.x > dz) m |= 0x0020u;
    if (st.x < -dz) m |= 0x0080u;
    if (st.y > dz) m |= 0x0010u;
    if (st.y < -dz) m |= 0x0040u;
    return m;
}

// F3.4: PSP buttons for one controller. A single Joy-Con held sideways is turned 90 degrees: its four face buttons
// are mapped by position (top = TRIANGLE, left = SQUARE, right = CIRCLE, bottom = CROSS), the stick gives the
// directions, SL/SR are L/R (F3.12; F3.9 had them as ZL/ZR) and either +/- is START.
static uint32_t pad_to_psp(PadState *pad) {
    u64 k = padGetButtons(pad);
    u32 style = padGetStyleSet(pad);
    int full = (style & (HidNpadStyleTag_NpadFullKey | HidNpadStyleTag_NpadHandheld | HidNpadStyleTag_NpadJoyDual)) != 0;
    int joy_l = !full && (style & HidNpadStyleTag_NpadJoyLeft);
    int joy_r = !full && (style & HidNpadStyleTag_NpadJoyRight);
    uint32_t m = 0;
    if (joy_l || joy_r) {
        if (joy_l) {  // rail up, stick on the left: Right arrow on top, Up on the left, Down on the right, Left below
            if (k & HidNpadButton_Right) m |= 0x1000u;  // TRIANGLE
            if (k & HidNpadButton_Up) m |= 0x8000u;     // SQUARE
            if (k & HidNpadButton_Down) m |= 0x2000u;   // CIRCLE
            if (k & HidNpadButton_Left) m |= 0x4000u;   // CROSS
        } else {      // Y on top, B on the left, X on the right, A below
            if (k & HidNpadButton_Y) m |= 0x1000u;
            if (k & HidNpadButton_B) m |= 0x8000u;
            if (k & HidNpadButton_X) m |= 0x2000u;
            if (k & HidNpadButton_A) m |= 0x4000u;
        }
        // F3.15: SL / SR have their own entries in the single Joy-Con profile (the extra bits, as ZL / ZR on the
        // other controllers; F3.12 made them the PSP L / R, F3.9 ZL / ZR)
        if (k & HidNpadButton_AnySL) m |= TKDR_X_ZL;
        if (k & HidNpadButton_AnySR) m |= TKDR_X_ZR;
        if (k & (HidNpadButton_Plus | HidNpadButton_Minus)) m |= 0x0008u;  // START
        // S2.6: single Joy-Con held sideways (HidNpadJoyHoldType_Horizontal): F3.9 rotated (r.x=-st.y, r.y=st.x),
        // which inverted both axes (up<->down, left<->right) on both P1 and P2 in console testing; negate both.
        // G36: that was right for a RIGHT Joy-Con only. Held sideways, the left one is turned the other way (rail
        // up, stick on the left), so it needs the opposite turn: G35 console, P1 right Joy-Con (style 0x10) fine,
        // P2 left Joy-Con (style 0x8) with both axes inverted.
        HidAnalogStickState st = padGetStickPos(pad, joy_l ? 0 : 1), r = st;
        if (joy_l) {
            r.x = st.y == INT32_MIN ? INT32_MAX : -st.y;
            r.y = st.x;
        } else {
            r.x = st.y;
            r.y = st.x == INT32_MIN ? INT32_MAX : -st.x;
        }
        return m | stick_dirs(r);
    }
    if (k & HidNpadButton_Minus) m |= 0x0001u;  // SELECT
    if (k & HidNpadButton_Plus) m |= 0x0008u;   // START
    if (k & HidNpadButton_Up) m |= 0x0010u;
    if (k & HidNpadButton_Right) m |= 0x0020u;
    if (k & HidNpadButton_Down) m |= 0x0040u;
    if (k & HidNpadButton_Left) m |= 0x0080u;
    if (k & HidNpadButton_L) m |= 0x0100u;
    if (k & HidNpadButton_R) m |= 0x0200u;
    if (k & HidNpadButton_ZL) m |= TKDR_X_ZL;  // F3.12: their own profile entries
    if (k & HidNpadButton_ZR) m |= TKDR_X_ZR;
    if (k & HidNpadButton_StickR) m |= TKDR_X_R3;  // G14: Practice Hold R3+Up/Down scroll
    if (k & HidNpadButton_X) m |= 0x1000u;  // TRIANGLE
    if (k & HidNpadButton_A) m |= 0x2000u;  // CIRCLE
    if (k & HidNpadButton_B) m |= 0x4000u;  // CROSS
    if (k & HidNpadButton_Y) m |= 0x8000u;  // SQUARE
    return m;
}


void tkdr_switch_pad_init(void) {
    if (s_inited) return;
    padConfigureInput(2, HidNpadStyleSet_NpadStandard);
    hidSetNpadJoyHoldType(HidNpadJoyHoldType_Horizontal);  // F3.2: one Joy-Con per player, held sideways
    padInitializeDefault(&s_pad_p1);
    padInitialize(&s_pad_p2, HidNpadIdType_No2);
    s_inited = 1;
    s_exit_req = 0;
    fprintf(stderr, "[nx] pad P1 libnx inicializado (HidNpadStyleSet_NpadStandard)\n");
}

uint32_t tkdr_switch_pad_poll(uint8_t *out_ax, uint8_t *out_ay) {
    if (out_ax) *out_ax = 128;
    if (out_ay) *out_ay = 128;
    if (!s_inited) return 0;

    padUpdate(&s_pad_p1);
    int connected = (padIsConnected(&s_pad_p1) || padIsHandheld(&s_pad_p1)) ? 1 : 0;
    u32 style = connected ? padGetStyleSet(&s_pad_p1) : 0;
    if (connected != s_last_connected || style != s_last_style) {
        s_last_connected = connected;
        s_last_style = style;
        fprintf(stderr, "[nx] pad P1 estado: conectado=%d handheld=%d style=0x%X\n",
                connected, padIsHandheld(&s_pad_p1) ? 1 : 0, (unsigned)style);
    }
    if (!connected) {
        s_exit_req = 0;
        g_pad_kind[0] = -1;
        return 0;
    }

    s_exit_req = 0;  // F3.9: no Plus+Minus exit any more (the user always leaves with HOME)

    HidAnalogStickState stick = padGetStickPos(&s_pad_p1, 0);
    int32_t inv_y = (stick.y == INT32_MIN) ? INT32_MAX : -stick.y;
    if (out_ax) *out_ax = stick_to_u8(stick.x);
    if (out_ay) *out_ay = stick_to_u8(inv_y);

    g_pad_kind[0] = pad_kind(style);  // F3.12: player 1's profile
    uint32_t m = pad_to_psp(&s_pad_p1);
    if (!(style & (HidNpadStyleTag_NpadFullKey | HidNpadStyleTag_NpadHandheld | HidNpadStyleTag_NpadJoyDual))) {
        if (out_ax) *out_ax = 128;  // single Joy-Con: the stick already drives the d-pad
        if (out_ay) *out_ay = 128;
    }
    return m;
}

// G31: the game's own read, on the game thread right before it refreshes its pad (nx/game/p2.c), with PadState
// objects of its own (the GL thread's s_pad_p1 / s_pad_p2 keep the menu edges and the connection log). Before,
// the game used what the GL thread had read at the start of its frame: up to one frame old.
static PadState s_pad_g1, s_pad_g2;
static int s_g_inited;
uint32_t tkdr_switch_pad_poll_game(uint8_t *out_ax, uint8_t *out_ay, uint32_t *out_b2) {
    *out_ax = *out_ay = 128;
    *out_b2 = 0;
    if (!s_inited) return 0;
    if (!s_g_inited) {
        padInitializeDefault(&s_pad_g1);
        padInitialize(&s_pad_g2, HidNpadIdType_No2);
        s_g_inited = 1;
    }
    uint32_t m = 0;
    padUpdate(&s_pad_g1);
    if (padIsConnected(&s_pad_g1) || padIsHandheld(&s_pad_g1)) {
        u32 style = padGetStyleSet(&s_pad_g1);
        m = pad_to_psp(&s_pad_g1);
        if (style & (HidNpadStyleTag_NpadFullKey | HidNpadStyleTag_NpadHandheld | HidNpadStyleTag_NpadJoyDual)) {
            HidAnalogStickState stick = padGetStickPos(&s_pad_g1, 0);
            *out_ax = stick_to_u8(stick.x);
            *out_ay = stick_to_u8(stick.y == INT32_MIN ? INT32_MAX : -stick.y);
        }
    }
    padUpdate(&s_pad_g2);
    if (padIsConnected(&s_pad_g2)) {
        u32 style2 = padGetStyleSet(&s_pad_g2);
        uint32_t m2 = pad_to_psp(&s_pad_g2);
        if (style2 & (HidNpadStyleTag_NpadFullKey | HidNpadStyleTag_NpadHandheld | HidNpadStyleTag_NpadJoyDual))
            m2 |= stick_dirs(padGetStickPos(&s_pad_g2, 0));
        *out_b2 = m2;
    }
    return m;
}

uint32_t tkdr_switch_pad_poll2(void) {
    if (!s_inited) return 0;
    padUpdate(&s_pad_p2);
    int connected = padIsConnected(&s_pad_p2) ? 1 : 0;
    g_p2_pad_connected = connected;  // F3.7: VS BATTLE is greyed out without it
    static u32 s_last_style2;
    u32 style2 = connected ? padGetStyleSet(&s_pad_p2) : 0;
    if (connected != s_last_connected2 || style2 != s_last_style2) {
        s_last_connected2 = connected;
        s_last_style2 = style2;
        fprintf(stderr, "[nx] pad P2 estado: conectado=%d style=0x%X\n", connected,
                connected ? (unsigned)padGetStyleSet(&s_pad_p2) : 0u);
    }
    if (!connected) return 0;
    g_pad_kind[1] = pad_kind(style2);  // F3.12: player 2's profile
    // the P2 side reads no analog input (network converter), so the stick always drives the d-pad (a single Joy-Con
    // already did it in pad_to_psp, turned)
    uint32_t m = pad_to_psp(&s_pad_p2);
    if (style2 & (HidNpadStyleTag_NpadFullKey | HidNpadStyleTag_NpadHandheld | HidNpadStyleTag_NpadJoyDual))
        m |= stick_dirs(padGetStickPos(&s_pad_p2, 0));
    return m;
}

void tkdr_switch_pad_assign2(void) {
    HidLaControllerSupportArg arg;
    hidLaCreateControllerSupportArg(&arg);
    arg.hdr.player_count_min = 2;
    arg.hdr.player_count_max = 2;
    Result rc = hidLaShowControllerSupportForSystem(NULL, &arg, false);
    fprintf(stderr, "[nx] applet de mandos (2 jugadores) rc=0x%X\n", (unsigned)rc);
}

uint32_t tkdr_switch_nav_buttons(void) {
    if (!s_inited) return 0;
    u64 k = padGetButtons(&s_pad_p1);
    uint32_t m = 0;
    if (k & (HidNpadButton_Up | HidNpadButton_StickLUp)) m |= TKDR_NAV_UP;
    if (k & (HidNpadButton_Down | HidNpadButton_StickLDown)) m |= TKDR_NAV_DOWN;
    if (k & (HidNpadButton_Left | HidNpadButton_StickLLeft)) m |= TKDR_NAV_LEFT;
    if (k & (HidNpadButton_Right | HidNpadButton_StickLRight)) m |= TKDR_NAV_RIGHT;
    if (k & HidNpadButton_A) m |= TKDR_NAV_OK;
    if (k & HidNpadButton_B) m |= TKDR_NAV_BACK;
    if (k & HidNpadButton_X) m |= TKDR_NAV_X;
    if (k & HidNpadButton_Y) m |= TKDR_NAV_Y;
    if (k & (HidNpadButton_L | HidNpadButton_ZL | HidNpadButton_AnySL)) m |= TKDR_NAV_L;
    if (k & (HidNpadButton_R | HidNpadButton_ZR | HidNpadButton_AnySR)) m |= TKDR_NAV_R;
    if (k & HidNpadButton_Plus) m |= TKDR_NAV_PLUS;
    return m;
}

int tkdr_switch_menu_toggle(void) {
    static u64 prev;
    if (!s_inited) return 0;
    u64 k = padGetButtons(&s_pad_p1), press = k & ~prev;
    prev = k;
    u32 style = padGetStyleSet(&s_pad_p1);
    u64 want = HidNpadButton_StickR;
    if ((style & HidNpadStyleTag_NpadJoyLeft) && !(style & (HidNpadStyleTag_NpadFullKey | HidNpadStyleTag_NpadHandheld |
                                                             HidNpadStyleTag_NpadJoyDual)))
        want = HidNpadButton_StickL;  // a single left Joy-Con has only that stick
    return (press & want) != 0;
}

int tkdr_switch_pad_exit_requested(void) {
    return s_exit_req;
}

#endif
