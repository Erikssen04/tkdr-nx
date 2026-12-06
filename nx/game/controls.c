// F3.12: controller profiles edited in the game's own CONTROL SETTINGS
// (tkdr-nx).
//
// What the game does (generated C, ULUS-10139 v1.00):
// - f_08805730(word, side) turns a side's engine word into actions with a table
// per side: KC_TABLE + 32 * side,
//   16 u16 entries, entry k = the action bits that engine bit k gives (bit 2 L,
//   3 R, 4 TRIANGLE, 5 CIRCLE, 6 CROSS, 7 SQUARE; bits 0 and 1 are never set by
//   the pad converter f_0894B444 and their entries are 0). Actions: LP 0x80, RP
//   0x10, LK 0x40, RK 0x20 (PSP layout: SQUARE LP, TRIANGLE RP, CROSS LK,
//   CIRCLE RK).
// - CONTROL SETTINGS (tcb_confmenu_controller_t, vtable 0x08B34C88, built with
// the pause menu by f_08995518 /
//   f_089958CC) edits side 0's table only: hold a button and press LEFT/RIGHT.
//   It has 8 tcb_confitem_keyconfig_t (vtable 0x08B34CD8; a list: menu +328 the
//   first, item +28 the next), +80 = engine bit 0..7, +84 = 2 shown (bits 0 and
//   1 are hidden), +88 = index into the action list (also kept as a byte of the
//   game's options, see item_show) ACT_LIST (OFF, LP, RP, LK, RK, LP+RP, LK+RK,
//   LP+LK, RP+RK, LP+RK, RP+LK). Its method f_08997FCC runs every frame while
//   the screen is visible (the menu itself lives as long as the match).
// Here (decisions of the user):
// - one profile per player and kind of controller (single Joy-Con, Joy-Con
// pair, Pro Controller; G33: before, per kind only, so P1 and P2 with the same
// kind shared it); each player plays with their profile for the controller
// they hold, written into their side's table every frame;
// - the screen edits player 1's profile. ZL and ZR (pair and Pro; SL and SR on
// a single Joy-Con) have their own
//   entries, in the hidden bits 0 and 1: they reach the engine as bits 0x1 /
//   0x2. F3.15: the screen shows them as two more boxes with their name ("ZL
//   LP+RP"), edited like the others (hold the button, LEFT / RIGHT). F3.12 had
//   them edited by holding them over the L / R boxes (TKDR_KC_ROWS=0 keeps
//   that);
// - the profiles live in controles.txt (Switch: sdmc:/switch/tkdr-nx/; PC:
// TKDR_CONTROLS_FILE or the working
//   directory). Without the file they start from the game's defaults
//   (TKDR_BTN_L/R/ZL/ZR in config.txt, if set).
// TKDR_PROFILES=0 (config.txt) leaves the game's single table alone (ZL / ZR
// then act as L / R, as before F3.12).
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>

#include "p2.h"
#include "recomp.h"


extern uint32_t g_buttons;

#define KC_TABLE 0x08B48B8Cu
#define ACT_LIST 0x08AC5D54u
#define ACT_COUNT 11
#define KC_MENU_VT 0x08B34C88u
#define KC_ITEM_VT 0x08B34CD8u

int g_pad_kind[2] = {-1, -1}; // TKDR_PAD_*: set by switch_pad.c; PC: TKDR_PAD1
                              // / TKDR_PAD2 = single|dual|pro

static const char *const s_kind_name[4] = {"?", "JOYCON_SUELTO", "JOYCON_DOBLE",
                                           "MANDO_PRO"};
static const char *const s_btn_name[8] = {
    "ZL", "ZR", "L", "R", "TRIANGLE", "CIRCLE", "CROSS", "SQUARE"};
// the extra entries 0 and 1 are ZL / ZR on a Joy-Con pair or a Pro Controller,
// SL / SR on a single Joy-Con
static const char *btn_name(int kind, int slot) {
  return kind == TKDR_PAD_SINGLE && slot < 2 ? (slot ? "SR" : "SL")
                                             : s_btn_name[slot];
}
static const uint16_t s_default[8] = {0, 0, 0, 0, 0x10, 0x20, 0x40, 0x80};
static uint16_t s_prof[2][4][8]; // [player][kind][engine bit 0..7] (G33)
static int s_on = -1, s_loaded, s_dirty;
static uint32_t s_frame, s_kc_frame, s_kc_menu;
static uint32_t s_items[8];
static uint32_t s_x[2]; // ZL / ZR held, per player (TKDR_X_ZL / TKDR_X_ZR)

static int profiles_on(void) {
  if (s_on < 0) {
    const char *e = getenv("TKDR_PROFILES");
    s_on = !(e && e[0] == '0');
  }
  return s_on;
}

static int kind_of(int player) {
  int k = g_pad_kind[player];
  if (k < 0) { // PC
    const char *e = getenv(player ? "TKDR_PAD2" : "TKDR_PAD1");
    k = !e                         ? TKDR_PAD_PRO
        : !strcasecmp(e, "single") ? TKDR_PAD_SINGLE
        : !strcasecmp(e, "dual")   ? TKDR_PAD_DUAL
                                   : TKDR_PAD_PRO;
  }
  return k >= TKDR_PAD_SINGLE && k <= TKDR_PAD_PRO ? k : TKDR_PAD_PRO;
}

// "LP+RP", "OFF", or the old config.txt style (PSP buttons / Tekken numbers:
// SQUARE = 1 = LP ...)
static int parse_action(const char *v, uint16_t *out) {
  static const struct {
    const char *n;
    uint16_t a;
  } k[] = {
      {"OFF", 0},      {"NONE", 0},      {"LP", 0x80},     {"RP", 0x10},
      {"LK", 0x40},    {"RK", 0x20},     {"SQUARE", 0x80}, {"TRIANGLE", 0x10},
      {"CROSS", 0x40}, {"CIRCLE", 0x20}, {"1", 0x80},      {"2", 0x10},
      {"3", 0x40},     {"4", 0x20},      {"L", 0},         {"R", 0}};
  char buf[64];
  snprintf(buf, sizeof buf, "%s", v);
  char *nl = strpbrk(buf, "\r\n");
  if (nl)
    *nl = 0;
  uint16_t m = 0;
  for (char *t = strtok(buf, "+ "); t; t = strtok(NULL, "+ ")) {
    unsigned i = 0;
    while (i < sizeof k / sizeof k[0] && strcasecmp(t, k[i].n))
      i++;
    if (i == sizeof k / sizeof k[0])
      return 0;
    m |= k[i].a;
  }
  *out = m;
  return 1;
}
static const char *action_name(uint16_t a, char *buf, size_t n) {
  buf[0] = 0;
  static const struct {
    uint16_t a;
    const char *n;
  } k[] = {{0x80, "LP"}, {0x10, "RP"}, {0x40, "LK"}, {0x20, "RK"}};
  for (unsigned i = 0; i < 4; i++)
    if (a & k[i].a)
      snprintf(buf + strlen(buf), n - strlen(buf), "%s%s", buf[0] ? "+" : "",
               k[i].n);
  if (!buf[0])
    snprintf(buf, n, "OFF");
  return buf;
}

static const char *file_path(void) {
  const char *e = getenv("TKDR_CONTROLS_FILE");
  return e && *e ? e : "controles.txt";
}

static void profiles_load(void) {
  if (s_loaded)
    return;
  s_loaded = 1;
  uint16_t base[8];
  memcpy(base, s_default, sizeof base);
  static const char *const env[4] = {"TKDR_BTN_ZL", "TKDR_BTN_ZR", "TKDR_BTN_L",
                                     "TKDR_BTN_R"}; // before F3.12
  for (int b = 0; b < 4; b++) {
    const char *v = getenv(env[b]);
    if (v)
      parse_action(v, &base[b]);
  }
  for (int pl = 0; pl < 2; pl++)
    for (int k = 1; k <= 3; k++)
      memcpy(s_prof[pl][k], base, sizeof base);
  FILE *f = fopen(file_path(), "r");
  int n = 0;
  if (f) {
    // G33: "P1.MANDO_PRO.L=RP+RK" (one player); the old "MANDO_PRO.L=..." (before G33) is read for both, and a
    // later P1. / P2. line wins
    char line[160];
    while (fgets(line, sizeof line, f)) {
      char *name = line;
      int pl0 = 0, pl1 = 1;
      if ((line[0] == 'P' || line[0] == 'p') && (line[1] == '1' || line[1] == '2') && line[2] == '.') {
        pl0 = pl1 = line[1] - '1';
        name = line + 3;
      }
      char *eq = strchr(name, '='), *dot = strchr(name, '.');
      if (line[0] == '#' || !eq || !dot || dot > eq)
        continue;
      *dot = *eq = 0;
      for (int k = 1; k <= 3; k++)
        for (int b = 0; b < 8; b++) {
          uint16_t v;
          if (strcasecmp(name, s_kind_name[k]) || strcasecmp(dot + 1, btn_name(k, b)) ||
              !parse_action(eq + 1, &v))
            continue;
          for (int pl = pl0; pl <= pl1; pl++)
            s_prof[pl][k][b] = v;
          n++;
        }
    }
    fclose(f);
  }
  fprintf(stderr, "ctl: perfiles de mando %s (%s, %d valores)\n",
          f ? "leidos" : "por defecto", file_path(), n);
}

static void profiles_save(void) {
  FILE *f = fopen(file_path(), "w");
  if (!f) {
    fprintf(stderr, "ctl: no se pudo escribir %s\n", file_path());
    return;
  }
  fprintf(f, "# tkdr-nx: perfiles de mando, uno por jugador y tipo de mando (los cambia CONTROL SETTINGS del "
             "juego;\n# P1 desde cualquier pausa u OPTIONS, P2 desde su pausa en VS).\n"
             "# Valores: OFF, LP, RP, LK, RK o combinaciones (LP+RP). SL y SR: "
             "Joy-Con suelto; ZL y ZR: doble y Pro.\n");
  char a[24];
  for (int pl = 0; pl < 2; pl++)
    for (int k = 1; k <= 3; k++)
      for (int b = 0; b < 8; b++)
        fprintf(f, "P%d.%s.%s=%s\n", pl + 1, s_kind_name[k], btn_name(k, b),
                action_name(s_prof[pl][k][b], a, sizeof a));
  fclose(f);
  fprintf(stderr, "ctl: perfiles guardados en %s\n", file_path());
}

// ---------------------------------------------------------------- the CONTROL
// SETTINGS screen F3.15: the items of the hidden bits 0 and 1 are shown (+84 =
// 2) for ZL / ZR (SL / SR on a single Joy-Con), at the right of DEFAULT and
// EXIT (+0x128 / +0x12C: centre x / y of the value, PSP pixels). The value is
// drawn by f_08995494 with f_088E512C("%C%A%F%v%h%Z", colour, ..., x, y, text
// id) (call returning to 0x08995508): for these two the format gets the
// button's name in front ("ZL %Z"). Holding the button (engine bit 0x1 / 0x2,
// as in a match) and pressing LEFT / RIGHT changes it, like the other boxes.
#define KC_DRAW_RA 0x08995508u
static int s_editor; // F3.15: who drives the screen (1: player 2, in their own
                     // pause; p2.c)
void controls_set_editor(int player) { s_editor = player; }
static uint32_t s_fmt; // guest memory: four formats of 24 bytes (ZL, ZR, SL,
                       // SR), controls_init

void controls_init(uint32_t (*alloc)(uint32_t size)) {
  s_fmt = alloc(288);
  if (!s_fmt)
    return;
  static const char *const f[12] = {
      "%C%A%F%v%hZL  %Z", "%C%A%F%v%hZR  %Z", "%C%A%F%v%hSL    %Z",
      "%C%A%F%v%hSR    %Z", "%C%A%F%v%hP1",     "%C%A%F%v%hP2",
      "%CR3+%Z  %Z  %Z",  "%C%Z %Z",          "%CR3+%Z  %Z",
      "%C%Z",             "%F",               "",
  };
  for (int k = 0; k < 12; k++)
    memcpy(host(s_fmt + 24u * k), f[k], strlen(f[k]) + 1);
}

// F3.16: the ZL / ZR rows sit just above the L / R boxes (the boxes are
// background: centres x 200 / 382, y 111), the player whose profile is edited
// shows at the top right ("P1" / "P2", drawn after the ZL row) and the CANCEL
// hint (text group 6 id 15, ":CANCEL": U+E037 is the SELECT icon) says "-"
// (Minus). TKDR_KC_LOOK=0 (config.txt): as in F3.15.
static int new_look(void) {
  static int on = -1;
  if (on < 0) {
    const char *e = getenv("TKDR_KC_LOOK");
    on = !(e && e[0] == '0');
  }
  return on;
}
static void
cancel_text(void) { // in the loaded text resource (0x08F7xxxx), once per screen
  static const char orig[] = "\xef\xbf\xb4\x02\xee\x80\xb7:CANCEL",
                    mine[] = "\xef\xbf\xb4\x02"
                             "SEL:CANCEL";
  if (!new_look())
    return;
  for (uint32_t a = 0x08F00000u; a < 0x09100000u; a += 4) {
    if (mem_r32(a) != 0x0006000Fu)
      continue;
    if (!memcmp(host(a + 4), mine, sizeof mine))
      return;
    if (!memcmp(host(a + 4), orig, sizeof orig)) {
      memcpy(host(a + 4), mine, sizeof mine);
      fprintf(stderr, "ctl: CANCEL con - (%08X)\n", a);
      return;
    }
  }
}
void f_088E512C_orig(Ctx *c);
// after f_088E512C drew a row's value (call: its registers; r9 x, r8 y): with
// the ZL row, the editor's tag
void controls_draw_extra(const Ctx *call) {
  if (!new_look() || mem_r32(call->r[16] + 80) != 0)
    return;
  Ctx k = *call;
  k.r[4] = s_fmt + 24u * (s_editor ? 5 : 4);
  k.r[5] = s_editor ? 0x80FF8000u : 0x8000FF00u; // P2 blue, P1 green
  k.r[9] = 446;
  k.r[8] = 17;
  f_088E512C_orig(&k);
}

static int extra_rows(void) { // TKDR_KC_ROWS=0 (config.txt): no ZL / ZR rows
                              // (as in F3.12, hold ZL to edit L)
  static int on = -1;
  if (on < 0) {
    const char *e = getenv("TKDR_KC_ROWS");
    on = !(e && e[0] == '0');
  }
  return on && profiles_on();
}

// G36: CONTROL SETTINGS edited from a single Joy-Con, with the new look and the extra rows: only SL / SR,
// where L / R are. TKDR_KC_SINGLE=0 (config.txt): as in G35 (SL / SR above, L / R in their boxes).
static int single_look(void) {
  static int on = -1;
  if (on < 0) {
    const char *e = getenv("TKDR_KC_SINGLE");
    on = !(e && e[0] == '0');
  }
  return on && new_look() && extra_rows() && kind_of(s_editor) == TKDR_PAD_SINGLE;
}

void f_08997FCC_orig(Ctx *c);
void f_08997FCC(Ctx *c) {
  uint32_t menu = c->r[4];
  if (mem_r32(menu) == KC_MENU_VT && menu != s_kc_menu) {
    // F3.16: its items are a list (menu +328 the first, item +28 the next;
    // f_08997898 walks it). Before, they were looked for after the menu in
    // memory: on the Switch they were not always there (no ZL / ZR rows)
    memset(s_items, 0, sizeof s_items);
    uint32_t a = mem_r32(menu + 328);
    for (int n = 0; n < 8 && a >= 0x08800000u && a < 0x0A000000u;
         n++, a = mem_r32(a + 28))
      if (mem_r32(a) == KC_ITEM_VT && mem_r32(a + 80) < 8 &&
          !s_items[mem_r32(a + 80)])
        s_items[mem_r32(a + 80)] = a;
    s_kc_menu = menu;
    fprintf(stderr,
            "ctl: CONTROL SETTINGS %08X, ZL %08X ZR %08X L %08X R %08X\n", menu,
            s_items[0], s_items[1], s_items[2], s_items[3]);
    cancel_text();
  }
  if (s_frame - s_kc_frame > 2)
    cancel_text(); // the screen opens again (the resource may have been
                   // reloaded)
  s_kc_frame = s_frame;
  if (extra_rows() && s_fmt)
    for (int b = 0; b < 2; b++)
      if (s_items[b] && mem_r32(s_items[b]) == KC_ITEM_VT) {
        mem_w32(s_items[b] + 84, 2);
        mem_w32(s_items[b] + 0x128, new_look() ? (b ? 382 : 200) : 377);
        // G36: a single Joy-Con has no L / R: SL / SR go inside the L / R boxes (y 106: the text is drawn below its y, so 111 left it hanging off the bottom of the box) and the L / R
        // values are not drawn (controls_draw_format)
        mem_w32(s_items[b] + 0x12C, !new_look() ? (b ? 88 : 72) : single_look() ? 106 : 84);
      }
  f_08997FCC_orig(c);
}
static int kc_active(void) { return s_kc_menu && s_frame - s_kc_frame < 3; }

// F3.16: no MAIN CONTROL row. Its constructors (f_08995518, f_089958CC (menu,
// ...)) put four rows in 8-byte slots at +88 (item, item +12), their count at
// +268, item +80 = row: SETTINGS, MAIN CONTROL (vtable 0x08B34264; the option:
// which of the D-pad and the analog stick moves, the other one going elsewhere,
// "only in Practice"), DEFAULT, EXIT. MAIN CONTROL leaves the slots (the items
// belong to the menu's allocator, f_08974144(menu): nothing is lost) and both
// the D-pad and the stick move in every mode (controls_dirs). TKDR_KC_MAIN=1
// (config.txt) keeps it.
#define KC_MAIN_VT 0x08B34264u
static int main_row_off(void) {
  static int off = -1;
  if (off < 0) {
    const char *e = getenv("TKDR_KC_MAIN");
    off = !(e && e[0] == '1');
  }
  return off;
}
// The texts go by slot (f_08995C80, the menu's vtable +8, gives +88..+112 their
// labels and DEFAULT its values): while it runs, MAIN CONTROL is put back in
// its slot.
static struct {
  uint32_t menu, item;
} s_trim[4];
static void kc_menu_untrim(uint32_t menu) {
  for (int k = 0; k < 4; k++)
    if (s_trim[k].menu == menu && mem_r32(menu + 268) == 3 &&
        mem_r32(s_trim[k].item) == KC_MAIN_VT) {
      for (uint32_t s = 3; s > 1; s--) {
        mem_w32(menu + 88 + 8 * s, mem_r32(menu + 80 + 8 * s));
        mem_w32(menu + 92 + 8 * s, mem_r32(menu + 84 + 8 * s));
      }
      mem_w32(menu + 96, s_trim[k].item);
      mem_w32(menu + 100, mem_r32(s_trim[k].item + 12));
      for (uint32_t s = 0; s < 4; s++)
        mem_w32(mem_r32(menu + 88 + 8 * s) + 80, s);
      mem_w32(menu + 268, 4);
    }
}
static void kc_menu_trim(uint32_t menu) {
  if (!main_row_off() || mem_r32(menu) != KC_MENU_VT ||
      mem_r32(menu + 268) != 4)
    return;
  uint32_t it = mem_r32(menu + 96);
  if (it < 0x08800000u || it >= 0x0A000000u || mem_r32(it) != KC_MAIN_VT)
    return;
  int slot = 0;
  for (int k = 0; k < 4; k++)
    if (s_trim[k].menu == menu)
      slot = k;
  static int next;
  if (s_trim[slot].menu != menu)
    slot = next++ & 3;
  s_trim[slot].menu = menu, s_trim[slot].item = it;
  for (uint32_t k = 1; k < 3; k++) {
    mem_w32(menu + 88 + 8 * k, mem_r32(menu + 96 + 8 * k));
    mem_w32(menu + 92 + 8 * k, mem_r32(menu + 100 + 8 * k));
  }
  mem_w32(menu + 88 + 24, 0);
  mem_w32(menu + 92 + 24, 0);
  for (uint32_t k = 0; k < 3; k++) {
    uint32_t row = mem_r32(menu + 88 + 8 * k);
    if (row)
      mem_w32(row + 80, k);
  }
  mem_w32(menu + 268, 3);
  mem_w32(it + 84, 0); // hidden, in case anything else draws it
  static int said;
  if (!said++)
    fprintf(stderr, "ctl: CONTROL SETTINGS sin MAIN CONTROL (%08X)\n", menu);
}
void f_08995518_orig(Ctx *c);
void f_089958CC_orig(Ctx *c);
void f_08995518(Ctx *c) {
  uint32_t menu = c->r[4];
  f_08995518_orig(c);
  kc_menu_trim(menu);
}
void f_089958CC(Ctx *c) {
  uint32_t menu = c->r[4];
  f_089958CC_orig(c);
  kc_menu_trim(menu);
}
void f_08995C80_orig(Ctx *c);
void f_08995C80(Ctx *c) {
  uint32_t menu = c->r[4];
  kc_menu_untrim(menu);
  f_08995C80_orig(c);
  kc_menu_trim(menu);
}

static int s_r3_held; // G14: R3 held on P1 (Pro/Handheld/Dual only)

// f_0894B25C (end of the pad converter f_0894B444) puts the main control's
// direction (bits 12..15 = up 1, right 2, down 4, left 8) in bits 12..15
// and 16..19, and the other control's in bits 20..23; MAIN CONTROL (a byte of
// the options, side's entry at 0x09B77C84 + 12 * side + 8) picks which is
// which. Here both are the main one — except in Practice Hold when R3 is held
// on a full controller, where Up/Down route to bits 20/22 for Hold SCROLL.
uint32_t controls_dirs(uint32_t w) {
  if (!main_row_off())
    return w;
  uint32_t d = ((w >> 12) | (w >> 20)) & 0xFu;
  uint32_t mode = mem_r32(0x08B7519Cu);
  if (s_r3_held && kind_of(0) != TKDR_PAD_SINGLE &&
      mode >= 13u && mode <= 19u && mem_r32(0x08B75700u) != 0u) {
    uint32_t ud = d & 0x5u;
    uint32_t lr = d & ~0x5u;
    return (w & ~0x00FFF000u) | (lr << 12) | (lr << 16) | (ud << 20);
  }
  return (w & ~0x00FFF000u) | d << 12 | d << 16;
}

// G14/G15: Practice Mode Hold bar prompt (f_088E512C from 0x088105B0 / 0x088110EC
// for cursor+align, and 0x08810614 / 0x08811148 for text):
// center the wider "R3+[D-pad] SCROLL ..." line at x=240 on full controllers,
// and hide SCROLL completely on single Joy-Con where R3+D-pad scroll is unavailable.
void controls_hold_prompt(Ctx *c) {
  if (!s_fmt)
    return;
  uint32_t ra = c->r[31];
  if (ra == 0x088105B0u || ra == 0x088110ECu) {
    if (kind_of(0) != TKDR_PAD_SINGLE) {
      c->r[5] = 240u; // center of 480 px PSP screen
      c->r[7] = 1u;   // center align (%A = 1)
    }
    return;
  }
  if (ra == 0x08810614u) {
    if (kind_of(0) == TKDR_PAD_SINGLE) {
      c->r[4] = s_fmt + 24u * 7u; // "%C%Z %Z"
      c->r[6] = c->r[7];          // SELECT+SQUARE:RELEASE
      c->r[7] = c->r[8];          // SELECT+TRIANGLE:PLAY DEMO
    } else {
      // G17: switch to upright UI font (2, same as \xef\xbf\xb4\x02 inside %Z)
      // before drawing "R3+" so it matches the baseline and style of [u/d]:SCROLL.
      Ctx ff = *c;
      ff.r[4] = s_fmt + 24u * 10u; // "%F"
      ff.r[5] = 2u;
      f_088E512C_orig(&ff);
      c->r[4] = s_fmt + 24u * 6u; // "%CR3+%Z  %Z  %Z"
    }
  } else if (ra == 0x08811148u) {
    if (kind_of(0) == TKDR_PAD_SINGLE) {
      c->r[4] = s_fmt + 24u * 9u; // "%C%Z"
      c->r[6] = c->r[7];          // SELECT+TRIANGLE:PLAY DEMO
    } else {
      Ctx ff = *c;
      ff.r[4] = s_fmt + 24u * 10u; // "%F"
      ff.r[5] = 2u;
      f_088E512C_orig(&ff);
      c->r[4] = s_fmt + 24u * 8u; // "%CR3+%Z  %Z"
    }
  }
}
int controls_screen(void) { return profiles_on() && kc_active(); }

// f_088E512C's format for a value being drawn: the button's name for the two
// extra rows (0: leave it)
uint32_t controls_draw_format(uint32_t ra, uint32_t item) {
  if (ra != KC_DRAW_RA || !s_fmt || !extra_rows() || !kc_active())
    return 0;
  if (item < 0x08800000u || item >= 0x0A000000u || mem_r32(item) != KC_ITEM_VT)
    return 0;
  uint32_t bit = mem_r32(item + 80);
  if ((bit == 2 || bit == 3) && single_look())
    return s_fmt + 24u * 11u; // G36: "" (no L / R on a single Joy-Con)
  if (bit > 1)
    return 0;
  return s_fmt + 24u * (bit + (kind_of(s_editor) == TKDR_PAD_SINGLE ? 2u : 0u));
}

static void item_show(int bit, uint16_t action) { // the box shows this action
  uint32_t it = s_items[bit];
  if (!it || mem_r32(it) != KC_ITEM_VT || mem_r32(it + 80) != (uint32_t)bit)
    return;
  // the index lives in the game's options (descriptor at item +248, byte
  // pointer at descriptor +8; the options block was at 0x09B5BB80, key config
  // bytes from +14) and in the item (+88)
  uint32_t desc = mem_r32(it + 248),
           opt = desc >= 0x08800000u && desc < 0x0A000000u ? mem_r32(desc + 8)
                                                           : 0;
  for (uint32_t i = 0; i < ACT_COUNT; i++)
    if (mem_r16(ACT_LIST + 2 * i) == action) {
      mem_w32(it + 88, i);
      if (opt >= 0x08800000u && opt < 0x0A000000u)
        mem_w8(opt, (uint8_t)i);
    }
}

// ---------------------------------------------------------------- once per
// frame (f_08A1EC60 hook, p2.c)

static uint16_t s_written[2][8];
static int s_wrote[2] = {-1,
                         -1}; // profile written last per side: player * 4 + kind (-1: nothing yet)
static int s_repr_l,
    s_repr_r; // TKDR_KC_ROWS=0: the L / R box stands for ZL / ZR while held
static int s_kc_shown =
    -1; // profile (player * 4 + kind) the screen was last shown with (-1: screen not visible)

// screen: this is the side whose table CONTROL SETTINGS edits (player 1's side; the editor's profile is in it
// while the screen is open)
static void table_sync(uint32_t side, int player, int kind, int screen) {
  uint32_t t = KC_TABLE + 32u * side;
  int key = player * 4 + kind;
  int rows = extra_rows(),
      opening = screen && kc_active() && s_kc_shown != key;
  // what the screen changed goes to the editor's profile (other writers, such as
  // the game loading its options, are simply overwritten). On the frame the
  // screen opens it has just written its own values: not edits.
  if (screen && s_wrote[side] == key && kc_active() && !opening) {
    for (int k = rows ? 0 : 2; k < 8;
         k++) { // without the rows, the screen rewrites the hidden 0 and 1
                // (OFF)
      uint16_t v = mem_r16(t + 2u * k);
      if (v == s_written[side][k])
        continue;
      int slot = rows ? k : k == 2 && s_repr_l ? 0 : k == 3 && s_repr_r ? 1 : k;
      char a[24];
      fprintf(stderr, "ctl: P%d %s.%s = %s\n", player + 1, s_kind_name[kind],
              btn_name(kind, slot), action_name(v, a, sizeof a));
      s_prof[player][kind][slot] = v;
      s_dirty = 1;
    }
  }
  uint16_t want[8];
  memcpy(want, s_prof[player][kind], sizeof want);
  if (screen) {
    if (opening)
      for (int k = 0; k < 8; k++)
        item_show(k, want[k]);
    if (!rows) {
      int dual = kind != TKDR_PAD_SINGLE,
          l = kc_active() && dual && (s_x[s_editor] & TKDR_X_ZL),
          r = kc_active() && dual && (s_x[s_editor] & TKDR_X_ZR);
      if (l)
        want[2] = s_prof[player][kind][0];
      if (r)
        want[3] = s_prof[player][kind][1];
      if (kc_active() && (l != s_repr_l || s_wrote[side] != key))
        item_show(2, want[2]);
      if (kc_active() && (r != s_repr_r || s_wrote[side] != key))
        item_show(3, want[3]);
      s_repr_l = l, s_repr_r = r;
    }
    s_kc_shown = kc_active() ? key : -1;
  }
  for (int k = 0; k < 8; k++)
    if (mem_r16(t + 2u * k) != want[k])
      mem_w16(t + 2u * k, want[k]);
  memcpy(s_written[side], want, sizeof want);
  if (s_wrote[side] != key)
    fprintf(stderr, "ctl: lado %u con el perfil P%d %s\n", side, player + 1,
            s_kind_name[kind]);
  s_wrote[side] = key;
}

// before the game refreshes its pad: the extra bits leave g_buttons
// (TKDR_KC_ROWS=0: in the screen they are L / R)
uint32_t controls_frame_begin(void) {
  s_frame++;
  uint32_t raw = g_buttons;
  s_r3_held = (raw & TKDR_X_R3) != 0;
  s_x[0] = raw & (TKDR_X_ZL | TKDR_X_ZR);
  if (!s_x[0] && !s_r3_held)
    return raw;
  uint32_t b = raw & ~(TKDR_X_R3 | TKDR_X_ZL | TKDR_X_ZR);
  if (!profiles_on() || (kc_active() && !extra_rows()))
    b |= (s_x[0] & TKDR_X_ZL ? 0x100u : 0) | (s_x[0] & TKDR_X_ZR ? 0x200u : 0);
  g_buttons = b;
  return raw;
}
void controls_frame_end(
    uint32_t raw,
    uint32_t written) { // the frontend or the script may have changed it
  if (g_buttons == written)
    g_buttons = raw;
}

// player 2's buttons: same extra bits
uint32_t controls_p2_buttons(uint32_t raw) {
  s_x[1] = raw & (TKDR_X_ZL | TKDR_X_ZR);
  uint32_t b = raw & ~(TKDR_X_R3 | TKDR_X_ZL | TKDR_X_ZR);
  if (!profiles_on())
    b |= (s_x[1] & TKDR_X_ZL ? 0x100u : 0) | (s_x[1] & TKDR_X_ZR ? 0x200u : 0);
  return b;
}

void controls_tables(uint32_t p1side, int p2_on) {
  if (!profiles_on())
    return;
  profiles_load();
  // the screen edits the table of player 1's side; F3.15: with player 2's pause
  // it shows and edits P2's profile
  int ed = kc_active() ? s_editor : 0;
  table_sync(p1side, ed, kind_of(ed), 1);
  if (p2_on)
    table_sync(p1side ^ 1u, 1, kind_of(1), 0);
  if (s_dirty && !kc_active()) {
    s_dirty = 0;
    profiles_save();
  }
}

// engine bits 0x1 (ZL / SL) and 0x2 (ZR / SR) for a player's word (entries 0
// and 1 of their table); with the rows also in the screen, where holding them
// picks their box
uint32_t controls_word_bits(int player) {
  if (!profiles_on() || (kc_active() && !extra_rows()))
    return 0;
  return (s_x[player] & TKDR_X_ZL ? 0x1u : 0) |
         (s_x[player] & TKDR_X_ZR ? 0x2u : 0);
}
