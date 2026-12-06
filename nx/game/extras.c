// Block A extras (2026-11-17): everything unlocked from the start (A1). Called
// once per frame from the pad hook (f_08A1EC60, p2.c).
//
// A1. The game data (pointer at SAVE_PTR, the struct the save file is loaded
// into) keeps the unlocks:
// - one word per mode at +10688..+10704 (0 locked, 1 just unlocked: the main
// menu's tcb_unlock_msg_t announces it and
//   sets 2, 2 available). f_089C8064(mode) reads them, f_089C7FE8(mode, v)
//   writes them: 30 TEKKEN BOWL (+10688), 10 GOLD RUSH (+10692), 11 COMMAND
//   ATTACK (+10696), 42 THEATER (+10700), 43 BONUS GAMES (+10704). Mode 32
//   (TEKKEN BALL) is always "locked" in this version: left alone.
// - the MOVIES (f_089C7EB4(id) / f_089C7E78(id, v)): a byte per id at +10648 +
// id, ids 1..4 (the table 0x08B4D134).
// - the items for sale: the count of the first 28 already announced, byte
// +10721 (f_089C8FB0 / f_089C8F90). Writing 2 (and 28) before the message
// object looks at them leaves nothing to announce. The game saves them like any
// unlock, so they stay in the save file. TKDR_UNLOCK_ALL=0 (config.txt) leaves
// the game's own progression (what was already saved stays unlocked).
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "p2.h"
#include "recomp.h"

uint32_t sysmem_alloc(uint32_t size, int type, uint32_t addr, uint32_t align);
void texrep_set_alias(uint32_t addr, uint64_t cachekey, uint32_t hash);
int t5stage_has_stage(int stage_id);
void t5stage_set_active(int stage_id);
int io_has_t5_bgm(void);
void io_set_stage_bgm_override(int mode);
void io_t5_mho_select(int tdr_stage);  // claude-s2 E8b: T5 walls for this TDR stage's pack (-1: none)

#define SAVE_PTR 0x09B7B4E0u

static int unlock_on(void) {
  static int on = -1;
  if (on < 0) {
    const char *e = getenv("TKDR_UNLOCK_ALL");
    on = !(e && e[0] == '0');
  }
  return on;
}

static void unlock_frame(void) {
  if (!unlock_on())
    return;
  uint32_t s = mem_r32(SAVE_PTR);
  if (s < 0x08800000u || s >= 0x0A000000u - 0x3000u)
    return;
  int n = 0;
  for (uint32_t o = 10688; o <= 10704; o += 4)
    if (mem_r32(s + o) != 2)
      mem_w32(s + o, 2), n++;
  for (uint32_t id = 1; id <= 4; id++)
    if (mem_r8(s + 10648 + id) != 2)
      mem_w8(s + 10648 + id, 2), n++;
  if (mem_r8(s + 10721) < 28)
    mem_w8(s + 10721, 28), n++;
  static uint32_t last;
  if (n && s != last)
    fprintf(stderr, "extras: todo desbloqueado (datos %08X, %d valores)\n", s,
            n);
  if (n)
    last = s;
}

// A2. Practice > FREESTYLE pause, TRAINING DUMMY = PLAYER 2 (only with pad 2
// connected). The pause (input f_08828370, drawing f_0890B3AC) shows rows from
// static records: the TRAINING DUMMY one (DUMMY_ROW) has +8 the value labels
// (10, the first one with bit 31 = the default), +12 their count (byte), +16
// the descriptions, +20 their count. The setting is G+1012 (DUMMY_VAL), 0..9:
// the handler cycles it with a hard-coded 10 and copies it into G+100 / +104
// (the dummy's action, which also takes other values: 11, 13) when play
// resumes. PLAYER 2 is an extra state kept here: the game's value stays 0
// (STAND, harmless, the CPU byte of the dummy is cleared by p2.c) and, while it
// is on, the row points to copies of its tables whose entry 0 reads PLAYER 2
// (group 9 id 0x0B, the game's own text) with a description of ours (written
// over group 9 id 0x3EA, the text of the unused ad-hoc VS BATTLE item).
// Cycling:
// ... QUICK ROLL BACK (9) -> PLAYER 2 -> STAND (0) -> ..., seen as the game's
// value changing between frames. With it on, p2.c runs the VS input path in
// Practice (pad 2 drives side 2 with its profile, D-pad and stick; the blue
// cursor in CHARACTER SELECT). TKDR_P2_DUMMY=0 (config.txt) leaves the row as
// it was.
#define G_MODE 0x08B7519Cu
#define DUMMY_ROW 0x08AEA208u
#define DUMMY_VAL (0x08B751F4u + 1012u)
#define PRACTICE_MODE 13u
int p2_pad2_connected(void);
void p2_set_dummy(int on);
static uint32_t s_vals, s_descs, s_orig_vals, s_orig_descs;
static int s_p2dummy;

static int dummy_on(void) {
  static int on = -1;
  if (on < 0) {
    const char *e = getenv("TKDR_P2_DUMMY");
    on = !(e && e[0] == '0');
  }
  return on;
}

static void dummy_desc_text(void) { // "Set training dummy to [player 2's
                                    // controller]." over 9:0x3EA (once found)
  static const char orig[] =
      "VS mode in which 2 players compete"; // after "EF BF B4 00"
  static const char mine[] = "Set training dummy to [player 2's controller].";
  static uint32_t at;
  if (at && mem_r32(at) == 0x000903EAu &&
      !memcmp(host(at + 8), mine, sizeof mine))
    return;
  at = 0;
  for (uint32_t a = 0x08F00000u; a < 0x09100000u && !at; a += 4)
    if (mem_r32(a) == 0x000903EAu &&
        !memcmp(host(a + 8), orig, sizeof orig - 1))
      at = a;
  if (at)
    memcpy(host(at + 8), mine, sizeof mine); // shorter than the original
}

static void dummy_tables(int p2) {
  if (!s_vals) {
    s_orig_vals = mem_r32(DUMMY_ROW + 8);
    s_orig_descs = mem_r32(DUMMY_ROW + 16);
    if (mem_r32(DUMMY_ROW + 4) != 0x00110048u || mem_r8(DUMMY_ROW + 12) != 10 ||
        mem_r8(DUMMY_ROW + 20) != 10 || mem_r32(s_orig_vals) != 0x80110049u ||
        !(s_vals = sysmem_alloc(80, 1, 0, 0x100))) {
      fprintf(stderr, "extras: fila TRAINING DUMMY inesperada: sin PLAYER 2\n");
      s_vals = 1; // never again
      return;
    }
    s_descs = s_vals + 40;
    memcpy(host(s_vals), host(s_orig_vals), 40);
    memcpy(host(s_descs), host(s_orig_descs), 40);
    mem_w32(s_vals, 0x8009000Bu);  // PLAYER 2 (default colour, as STAND)
    mem_w32(s_descs, 0x000903EAu); // our description
  }
  if (s_vals == 1)
    return;
  if (p2)
    dummy_desc_text();
  uint32_t v = p2 ? s_vals : s_orig_vals, d = p2 ? s_descs : s_orig_descs;
  if (mem_r32(DUMMY_ROW + 8) != v)
    mem_w32(DUMMY_ROW + 8, v);
  if (mem_r32(DUMMY_ROW + 16) != d)
    mem_w32(DUMMY_ROW + 16, d);
}

static void dummy_frame(void) {
  static uint32_t prev = 0xFFFFFFFFu;
  int practice = mem_r32(G_MODE) == PRACTICE_MODE, pad = p2_pad2_connected();
  if (!dummy_on() || !practice || !pad) {
    if (s_p2dummy || !practice) {
      if (s_p2dummy)
        fprintf(stderr, "extras: PLAYER 2 fuera (%s)\n",
                !pad ? "sin mando 2" : "fin de Practica");
      s_p2dummy = 0;
      if (s_vals > 1)
        dummy_tables(0);
    }
    p2_set_dummy(0);
    prev = 0xFFFFFFFFu;
    return;
  }
  uint32_t v = mem_r32(DUMMY_VAL);
  if (prev <= 9 && v != prev) {
    if (!s_p2dummy && ((prev == 9 && v == 0) ||
                       (prev == 0 && v == 9))) { // past either end: PLAYER 2
      s_p2dummy = 1;
      mem_w32(DUMMY_VAL, 0);
    } else if (s_p2dummy && v == 1) { // RIGHT from PLAYER 2: STAND
      s_p2dummy = 0;
      mem_w32(DUMMY_VAL, 0);
    } else if (s_p2dummy) // LEFT from PLAYER 2 (9), or any other change: the
                          // game's value
      s_p2dummy = 0;
    v = mem_r32(DUMMY_VAL);
  }
  prev = v;
  dummy_tables(s_p2dummy);
  p2_set_dummy(s_p2dummy);
}

// A3. Practice on any stage. When the character select ends, f_0895F258(select)
// opens a list window (f_0885515C: title label at +100, row count +176, row
// labels +180, kept at select+260) if G+12 (byte 0x08B751A8) is set: in the
// Practice modes (13..19, f_0883659C) "STAGE WALL" with WALL ON / OFF,
// otherwise (the ad-hoc VS) "STAGE SELECT" with 21 rows from 0x08B2F604 (row 0
// empty, rows 1..20 = the stages, group 6 ids 0x26B, 0x258..0x26A). f_0895ED30
// reads the pick v (1-based) into the stage id 0x08B756D4: Practice 38 + v (39
// walls, 40 no walls), otherwise 14 + v. In Practice the window becomes STAGE
// SELECT with 22 rows: WALL ON, WALL OFF (the Practice stage, as before) and
// the 20 stages; rows 3.. turn into stage 14 + (v - 1) = the ad-hoc row v - 2.
// TKDR_PRACTICE_STAGES=0 (config.txt): as it was.
#define STAGE_ID 0x08B756D4u
#define STAGE_LABELS 0x08B2F604u
#define STAGE_POPUP_FLAG 0x08B751A8u
#define VS_CPU_MODE 41u
#define PRACTICE_BASE_ROWS 22u
#define VS_BASE_ROWS 20u
#define T5_STAGE_MAX 15u
void f_0895F258_orig(Ctx *c);
void f_0895ED30_orig(Ctx *c);
static uint32_t s_stage_rows;
static uint32_t s_vs_stage_rows;
static int s_stage_popup;
static int s_vs_stage_popup;
static int s_vs_stage_done;

// S2.39: Classic Tekken 5 stages (extracted to stages/t5/stage_XX.bin) appended
// as independent selectable entries in STAGE SELECT (Practice, VS CPU, VS BATTLE)
// without replacing any original TDR stage.
static const struct {
  uint8_t t5_id;
  uint8_t tdr_pair;
  const char *name;
} k_t5_stages[T5_STAGE_MAX] = {
    {0,  17, "DRAGON'S NEST (T5)"},
    {1,  18, "BURNING TEMPLE (T5)"},
    {2,  19, "WATERFALL (T5)"},
    {3,  20, "URBAN JUNGLE (T5)"},
    {4,  21, "CITY AT SUNSET (T5)"},
    {5,  22, "MOONLIT WILDERNESS (T5)"},
    {6,  23, "PIRATE'S COVE (T5)"},
    {7,  24, "SECRET GARDEN (T5)"},
    {8,  25, "CATHEDRAL (T5)"},
    {9,  26, "ACID RAIN (T5)"},
    {10, 27, "POLAR PARADISE (T5)"},
    {11, 28, "HELL'S GATE (T5)"},
    {12, 29, "FINAL FRONTIER (T5)"},
    {13, 30, "POOLSIDE (T5)"},
    {15, 35, "FINAL STAGE (T5)"},
};

static uint32_t s_t5_keys[T5_STAGE_MAX];
static uint32_t s_t5_addrs[T5_STAGE_MAX];
static uint8_t s_t5_avail[T5_STAGE_MAX]; // index into k_t5_stages
static uint32_t s_t5_n;
static int s_t5_inited;
static int s_selected_t5 = -1;
static uint32_t s_selected_tdr_pair;
static int s_t5_from_random;
static int s_t5_bgm_forced;

// claude-s2 E10e / gemini-s3 G4: stages played on a different TDR pair keep their original T5 music slot
// (BGM_FILE_TABLE, id = stage - 13). Final Stage (15, native 35 Inferno) defaults to 16 Ground Zero (TKDR_T5_FS_PAIR).
#define T5_FS_INFERNO 35u
#define BGM_FILE_TABLE 0x08B62870u
static uint32_t t5_native_pair(int t5_id) {
  for (uint32_t i = 0; i < T5_STAGE_MAX; i++)
    if (k_t5_stages[i].t5_id == (uint8_t)t5_id) return k_t5_stages[i].tdr_pair;
  return 0;
}
static uint32_t t5_pair_of(uint8_t idx) {
  if (k_t5_stages[idx].t5_id == 15) {
    static int pair = -1;
    if (pair < 0) {
      const char *e = getenv("TKDR_T5_FS_PAIR");
      pair = e ? atoi(e) : 16;
      if (pair < 16 || pair > 35) pair = 16;
      fprintf(stderr, "extras: Final Stage (T5) sobre el escenario TDR %d\n", pair);
    }
    return (uint32_t)pair;
  }
  return k_t5_stages[idx].tdr_pair;
}

static int t5_stages_on(void) {
  static int on = -1;
  if (on < 0) {
    const char *e = getenv("TKDR_T5_STAGES");
    on = !(e && e[0] == '0');
  }
  return on;
}

int extras_text_key_used(uint32_t key) {
  for (uint32_t i = 0; i < T5_STAGE_MAX; i++)
    if (s_t5_keys[i] && s_t5_keys[i] == key)
      return 1;
  return 0;
}

static int t5_key_reserved(uint32_t key) {
  static const uint32_t k_res[] = {
      0x000A042Au, 0x000A0463u, 0x000A0460u, 0x000A03EDu, 0x000A03E8u,
      0x000A03ECu, 0x000A03EAu, 0x000B0018u, 0x000B0031u,
  };
  for (unsigned i = 0; i < sizeof k_res / sizeof k_res[0]; i++)
    if (key == k_res[i])
      return 1;
  return extras_text_key_used(key);
}

// Claim unused network text records (groups 0x000A/0x000B) scanning top-down
// so they never collide with stagebgm.c's bottom-up scan.
// gemini-s3 G8: cursor avoids re-scanning 2 MB of guest RAM 15 times (29 ms -> ~2 ms).
static uint32_t t5_claim_text(const char *mine, uint32_t *out_addr, uint32_t *cursor) {
  size_t need = strlen(mine);
  uint32_t start = (cursor && *cursor >= 0x08F00000u && *cursor <= 0x090FFFFCu) ? *cursor : 0x090FFFFCu;
  for (uint32_t a = start; a >= 0x08F00000u; a -= 4) {
    uint32_t key = mem_r32(a), grp = key >> 16;
    if (grp != 0x000Au && grp != 0x000Bu)
      continue;
    if (mem_r8(a + 4) != 0xEF || mem_r8(a + 5) != 0xBF || mem_r8(a + 6) != 0xB4)
      continue;
    if (t5_key_reserved(key))
      continue;
    char *s = (char *)host(a + 8);
    if (strlen(s) < need)
      continue;
    mem_w8(a + 7, 2);
    memcpy(s, mine, need + 1);
    *out_addr = a;
    if (cursor) *cursor = (a >= 0x08F00004u) ? (a - 4u) : 0x08F00000u;
    return key;
  }
  return 0;
}

static void t5_stages_init(void) {
  if (!t5_stages_on()) {
    s_t5_n = 0;
    return;
  }
  // Re-verify claimed text records in case the text bank was reloaded
  int ok = s_t5_inited;
  if (ok) {
    for (uint32_t k = 0; k < s_t5_n; k++) {
      uint8_t idx = s_t5_avail[k];
      if (!s_t5_keys[idx] || !s_t5_addrs[idx] ||
          mem_r32(s_t5_addrs[idx]) != s_t5_keys[idx] ||
          strcmp((const char *)host(s_t5_addrs[idx] + 8), k_t5_stages[idx].name) != 0) {
        ok = 0;
        break;
      }
    }
  }
  if (ok)
    return;
  memset(s_t5_keys, 0, sizeof s_t5_keys);
  memset(s_t5_addrs, 0, sizeof s_t5_addrs);
  s_t5_n = 0;
  extern uint64_t hle_time_us(void);
  const uint64_t t0 = hle_time_us(); // claude-s2 E24b
  uint32_t cursor = 0x090FFFFCu;
  for (uint32_t i = 0; i < T5_STAGE_MAX; i++) {
    if (!t5stage_has_stage(k_t5_stages[i].t5_id))
      continue;
    uint32_t addr = 0;
    uint32_t key = t5_claim_text(k_t5_stages[i].name, &addr, &cursor);
    if (!key) {
      cursor = 0x090FFFFCu;  // fallback if a longer name needs an earlier skipped slot
      key = t5_claim_text(k_t5_stages[i].name, &addr, &cursor);
    }
    if (!key) {
      fprintf(stderr, "t5stage: sin registro de texto libre para %s\n",
              k_t5_stages[i].name);
      continue;
    }
    s_t5_keys[i] = key;
    s_t5_addrs[i] = addr;
    s_t5_avail[s_t5_n++] = (uint8_t)i;
  }
  s_t5_inited = 1;
  fprintf(stderr, "t5stage: %u/%u escenarios T5 disponibles en STAGE SELECT (%.1f ms)\n",
          s_t5_n, T5_STAGE_MAX, (double)(hle_time_us() - t0) / 1000.0);
}

static int stages_on(void) {
  static int on = -1;
  if (on < 0) {
    const char *e = getenv("TKDR_PRACTICE_STAGES");
    on = !(e && e[0] == '0');
  }
  return on;
}

static int vs_stages_on(void) {
  static int on = -1;
  if (on < 0) {
    const char *e = getenv("TKDR_VS_STAGES");
    on = !(e && e[0] == '0');
  }
  return on;
}

void f_0895F258(Ctx *c) {
  uint32_t sel = c->r[4], mode = mem_r32(G_MODE);
  s_stage_popup = 0;
  s_vs_stage_popup = 0;
  if (vs_stages_on() && mode == VS_CPU_MODE) {
    uint8_t prev = mem_r8(STAGE_POPUP_FLAG);
    mem_w8(STAGE_POPUP_FLAG, 1);
    f_0895F258_orig(c);
    mem_w8(STAGE_POPUP_FLAG, prev);
    uint32_t win = mem_r32(sel + 260);
    if (win && mem_r32(win + 176) == 21 &&
        mem_r32(STAGE_LABELS + 4) == 0x0006026Bu) {
      t5_stages_init();
      uint32_t total = VS_BASE_ROWS + s_t5_n;
      if (s_t5_n > 0) {
        if (!s_vs_stage_rows)
          s_vs_stage_rows =
              sysmem_alloc(4 * (VS_BASE_ROWS + T5_STAGE_MAX), 1, 0, 0x100);
        if (s_vs_stage_rows) {
          for (uint32_t k = 0; k < VS_BASE_ROWS; k++)
            mem_w32(s_vs_stage_rows + 4 * k,
                    mem_r32(STAGE_LABELS + 4 + 4 * k));
          for (uint32_t k = 0; k < s_t5_n; k++)
            mem_w32(s_vs_stage_rows + 4 * (VS_BASE_ROWS + k),
                    s_t5_keys[s_t5_avail[k]]);
          mem_w32(win + 176, total);
          mem_w32(win + 180, s_vs_stage_rows);
        } else {
          total = VS_BASE_ROWS;
          mem_w32(win + 176, VS_BASE_ROWS);
          mem_w32(win + 180, STAGE_LABELS + 4);
        }
      } else {
        mem_w32(win + 176, VS_BASE_ROWS);
        mem_w32(win + 180, STAGE_LABELS + 4);
      }
      s_vs_stage_popup = 1;
      fprintf(stderr, "extras: VS CPU/BATTLE: STAGE SELECT con %u filas (%u T5)\n",
              total, total - VS_BASE_ROWS);
    }
    return;
  }
  f_0895F258_orig(c);
  uint32_t win = mem_r32(sel + 260);
  if (!stages_on() || mode < 13 || mode > 19 || !win ||
      mem_r32(win + 176) != 2 || mem_r32(win + 100) != 0x00110004u)
    return;
  t5_stages_init();
  if (!s_stage_rows) {
    if (mem_r32(STAGE_LABELS + 4) != 0x0006026Bu ||
        mem_r32(STAGE_LABELS + 80) != 0x0006026Au ||
        !(s_stage_rows =
              sysmem_alloc(4 * (PRACTICE_BASE_ROWS + T5_STAGE_MAX), 1, 0, 0x100))) {
      fprintf(
          stderr,
          "extras: tabla de escenarios inesperada: Practica como siempre\n");
      s_stage_rows = 1;
    } else {
      mem_w32(s_stage_rows, 0x00110005u);     // STAGE WALL ON
      mem_w32(s_stage_rows + 4, 0x00110006u); // STAGE WALL OFF
      for (uint32_t k = 1; k <= 20; k++)
        mem_w32(s_stage_rows + 4 + 4 * k, mem_r32(STAGE_LABELS + 4 * k));
    }
  }
  if (s_stage_rows == 1)
    return;
  for (uint32_t k = 0; k < s_t5_n; k++)
    mem_w32(s_stage_rows + 4 * (PRACTICE_BASE_ROWS + k),
            s_t5_keys[s_t5_avail[k]]);
  uint32_t total = PRACTICE_BASE_ROWS + s_t5_n;
  mem_w32(win + 100, 0x000B0018u); // STAGE SELECT
  mem_w32(win + 176, total);
  mem_w32(win + 180, s_stage_rows);
  s_stage_popup = 1;
  fprintf(stderr, "extras: Practica: STAGE SELECT con %u filas (%u T5)\n",
          total, s_t5_n);
}

void f_0895ED30(Ctx *c) {
  uint32_t sel = c->r[4], before = mem_r32(STAGE_ID);
  if (s_vs_stage_popup) {
    uint8_t prev = mem_r8(STAGE_POPUP_FLAG);
    mem_w8(STAGE_POPUP_FLAG, 1);
    f_0895ED30_orig(c);
    mem_w8(STAGE_POPUP_FLAG, prev);
    if (!mem_r32(sel + 260)) {
      uint32_t now = mem_r32(STAGE_ID);
      if (now >= 15u + VS_BASE_ROWS && now < 15u + VS_BASE_ROWS + s_t5_n) {
        uint8_t idx = s_t5_avail[now - (15u + VS_BASE_ROWS)];
        s_selected_t5 = k_t5_stages[idx].t5_id;
        s_selected_tdr_pair = t5_pair_of(idx);
        s_t5_from_random = 0;
        mem_w32(STAGE_ID, s_selected_tdr_pair);
        fprintf(stderr, "extras: VS CPU/BATTLE en escenario T5 %d (%s, par TDR %u)\n",
                s_selected_t5, k_t5_stages[idx].name, s_selected_tdr_pair);
      } else {
        s_selected_t5 = -1;
        s_selected_tdr_pair = 0;
        s_t5_from_random = 0;
        fprintf(stderr, "extras: VS CPU/BATTLE en el escenario %u\n", now);
      }
      s_vs_stage_popup = 0;
    }
    return;
  }
  f_0895ED30_orig(c);
  uint32_t now = mem_r32(STAGE_ID);
  if (!s_stage_popup || mem_r32(sel + 260))
    return; // still open (the pick clears select+260)
  (void)before;
  if (now >= 39u + PRACTICE_BASE_ROWS &&
      now < 39u + PRACTICE_BASE_ROWS + s_t5_n) {
    uint8_t idx = s_t5_avail[now - (39u + PRACTICE_BASE_ROWS)];
    s_selected_t5 = k_t5_stages[idx].t5_id;
    s_selected_tdr_pair = t5_pair_of(idx);
    s_t5_from_random = 0;
    mem_w32(STAGE_ID, s_selected_tdr_pair);
    fprintf(stderr, "extras: Practica en escenario T5 %d (%s, par TDR %u)\n",
            s_selected_t5, k_t5_stages[idx].name, s_selected_tdr_pair);
  } else if (now >= 41u && now < 39u + PRACTICE_BASE_ROWS) {
    s_selected_t5 = -1;
    s_selected_tdr_pair = 0;
    s_t5_from_random = 0;
    mem_w32(STAGE_ID, now - 25u); // row v = now - 38 >= 3: stage 14 + (v - 2)
    fprintf(stderr, "extras: Practica en el escenario %u (fila %u)\n", now - 25u,
            now - 38u);
  } else if (now == 39u || now == 40u) {
    s_selected_t5 = -1;
    s_selected_tdr_pair = 0;
    s_t5_from_random = 0;
    fprintf(stderr, "extras: Practica: escenario de Practica, paredes %s\n",
            now == 39u ? "si" : "no");
  }
  s_stage_popup = 0;
}

// G22: Include available T5 stages in the random stage pool for all modes
// (Arcade, Quick Battle, VS, Team Battle, Survival, Time Attack, Story Battle).
// Story Battle rules:
// - Fixed stages (Devil Jin = Winter Palace 25, Jinpachi = Inferno 35, story
//   dialogue/interlude fights) bypass f_0883A9C8 because r17+312 != -1; our
//   f_0883B9D8 wrapper clears s_selected_t5 first so fixed fights always stay TDR.
// - Random Story fights call f_0883A9C8: Winter Palace (25) & Inferno (35) are
//   excluded from TDR picks, while any available T5 stage can appear.
static int t5_random_on(void) {
  static int on = -1;
  if (on < 0) {
    const char *e = getenv("TKDR_T5_RANDOM");
    on = t5_stages_on() && !(e && e[0] == '0');
  }
  return on;
}

static uint32_t s_t5_rng = 0x5A3C961Du;
static uint32_t t5_rand(void) {
  extern uint64_t hle_time_us(void);
  uint32_t x = s_t5_rng ^ (uint32_t)(hle_time_us() & 0xFFFFFFFFu);
  x ^= x << 13;
  x ^= x >> 17;
  x ^= x << 5;
  s_t5_rng = x ? x : 0x5A3C961Du;
  return s_t5_rng;
}

static int t5_random_pick(uint32_t tdr_pool, const char *src) {
  if (!t5_random_on()) return 0;
  uint8_t avail[T5_STAGE_MAX];
  uint32_t n = 0;
  for (uint32_t i = 0; i < T5_STAGE_MAX; i++) {
    if (t5stage_has_stage(k_t5_stages[i].t5_id)) avail[n++] = (uint8_t)i;
  }
  if (n == 0) return 0;
  if ((t5_rand() % (tdr_pool + n)) >= n) {
    s_selected_t5 = -1;
    s_selected_tdr_pair = 0;
    s_t5_from_random = 0;
    return 0;
  }
  static int hist[4] = {-1, -1, -1, -1};
  static int hpos;
  uint8_t pick = avail[t5_rand() % n];
  if (n > 4) {
    for (int tries = 0; tries < 12; tries++) {
      int dup = 0;
      for (int h = 0; h < 4; h++)
        if (hist[h] == k_t5_stages[pick].t5_id) dup = 1;
      if (!dup) break;
      pick = avail[t5_rand() % n];
    }
  }
  hist[hpos] = k_t5_stages[pick].t5_id;
  hpos = (hpos + 1) & 3;
  s_selected_t5 = k_t5_stages[pick].t5_id;
  s_selected_tdr_pair = t5_pair_of(pick);
  s_t5_from_random = 1;
  fprintf(stderr, "extras: aleatorio (%s, modo %u) -> T5 %d (%s, par TDR %u)\n",
          src, mem_r32(G_MODE), s_selected_t5, k_t5_stages[pick].name, s_selected_tdr_pair);
  return 1;
}

// claude-s3 G26: rematch (CONTINUE after a loss) keeps the T5 stage. f_0883B9D8(a0 = match setup struct) only
// draws a stage (f_0883A9C8, stored at a0+312) while a0+312 == -1; on a rematch the stage is already set, so there
// was no draw and the wrapper below, which clears the T5 choice for fixed Story fights, left its TDR pair (Dragon's
// Nest -> Western Gate). Now: no draw in this call + a0+312 still the pair of the last random T5 + the same fight of
// the ladder (a0+52, the game's fight index) => it is the same fight again: keep the T5 stage.
static int s_in_b9d8, s_a9c8_ran;
static uint32_t s_b9d8_base, s_t5_pick_fight = 0xFFFFFFFFu;

void f_0883B9D8_orig(Ctx *c);
void f_0883B9D8(Ctx *c) {
  uint32_t base = c->r[4];
  int prev_t5 = s_selected_t5, prev_rand = s_t5_from_random;
  uint32_t prev_pair = s_selected_tdr_pair;
  // Clear before Story/Arcade match setup so predetermined stages (interludes,
  // Devil Jin in Winter Palace, Jinpachi in Inferno) stay on their TDR stage.
  s_selected_t5 = -1;
  s_selected_tdr_pair = 0;
  s_t5_from_random = 0;
  s_in_b9d8 = 1;
  s_a9c8_ran = 0;
  s_b9d8_base = base;
  f_0883B9D8_orig(c);
  s_in_b9d8 = 0;
  if (!s_a9c8_ran && prev_rand && prev_t5 >= 0 && prev_pair != 0u && mem_r32(base + 312u) == prev_pair &&
      mem_r32(base + 52u) == s_t5_pick_fight) {
    s_selected_t5 = prev_t5;
    s_selected_tdr_pair = prev_pair;
    s_t5_from_random = 1;
    fprintf(stderr, "extras: revancha en el mismo combate (%u): se mantiene el escenario T5 %d (par TDR %u)\n",
            s_t5_pick_fight, prev_t5, prev_pair);
  }
}

void f_0883A9C8_orig(Ctx *c);
void f_0883A9C8(Ctx *c) {
  s_a9c8_ran = 1;
  f_0883A9C8_orig(c);
  uint32_t mode = mem_r32(G_MODE);
  uint32_t tdr_pool = (mode == 2u) ? 18u : 20u;
  if (t5_random_pick(tdr_pool, "A9C8")) {
    s_t5_pick_fight = s_in_b9d8 ? mem_r32(s_b9d8_base + 52u) : 0xFFFFFFFFu;
    fprintf(stderr, "extras: escenario T5 sorteado para el combate %u\n", s_t5_pick_fight);
    c->r[2] = s_selected_tdr_pair;
  } else if (mode == 2u && (c->r[2] == 25u || c->r[2] == 35u)) {
    // Story random fight: never pick Winter Palace (25) or Inferno (35)
    c->r[2] = 17u + (t5_rand() % 8u);
  }
}

void f_08841DBC_orig(Ctx *c);
void f_08841DBC(Ctx *c) {
  f_08841DBC_orig(c);
  uint32_t st = mem_r32(STAGE_ID);
  if (st == 35u) {
    // Rival is Jinpachi (char 34) -> game forced Inferno (35), keep TDR
    s_selected_t5 = -1;
    s_selected_tdr_pair = 0;
    s_t5_from_random = 0;
    return;
  }
  if (st >= 16u && st <= 34u && t5_random_pick(19u, "41DBC")) {
    mem_w32(STAGE_ID, s_selected_tdr_pair);
    c->r[2] = s_selected_tdr_pair;
  }
}

// B7. Jinpachi in the character select, in the top-right cell (the right "?" /
// random one; the left "?" stays).
// - The grid is layout 0 of the table at GRID_LAYOUTS ({cells, count} per
// layout; f_0895EAEC(cell) picks it from
//   select+252): 36 cells of 6 bytes, u16 character (35 = random) and the cells
//   up / down / left / right. The middle row is 0..11, the bottom one 12..23,
//   the top one 24..35; 24 and 35 are the two "?". Jinpachi is character 34:
//   his model, costumes (codes 81..84 of 0x08ACA27C), name and icon are in the
//   game, and the availability mask (0x08B78950, f_08837D28) already has bit 34
//   set. Writing 34 into cell 35 makes the select load him, but the game also
//   treats cells 24 and 35 as random by their index: f_0895F688(cursor) returns
//   the roulette's character (cursor +4) for them. Its hook returns the cell's
//   character when it is Jinpachi's cell.
// - The icons are a model: every frame each cell's quad is queued with
// f_08A2768C(queue, texture object, geometry)
//   (the palette object comes from the texture, +0x30) and f_08A27728 emits the
//   GE calls. The texture objects (vtable TEX_VT) carry the resource's texture
//   id at +4 and themselves at +0x14. The "?" is 0x400000DD, queued twice (the
//   left cell first, then the right one); Jinpachi's icon (his devil form, red)
//   is 0x400000DF, in the select's resource but queued by no cell. The hook of
//   f_08A2768C gives the top-right "?" quad (found by its position) Jinpachi's
//   icon. TKDR_JINPACHI=0 (config.txt) keeps the game's grid.
// - B7b: the icon is the "?" id + 2, looked up when the "?" is queued (TEAM
// BATTLE's select has its own set: "?"
//   0x40000047, Jinpachi 0x49), with no tie to the select's frame (B7 lost it
//   while the CPU or P2 picked, and found it up to 30 frames late). TEAM
//   BATTLE's members' boxes show it too. STORY BATTLE (2) and TEKKEN BOWL (30,
//   where he breaks the game) keep the random cell. B7c: the code that counts
//   is at cursor +72 (not +12 / +16, which JIN_CODE=n changes, tests): 83 there
//   is the human Jinpachi (see extras_select_frame).
#define GRID_LAYOUTS 0x08B2FA0Cu
#define GRID_CELLS 0x08B2FA1Cu // layout 0
#define AVAIL_MASK_HI                                                          \
  0x08B78954u // characters 32..63 availability mask (bit 2 = char 34, Jinpachi)
#define JIN_CELL 35u
#define JIN_CHAR 34u
#define CURSORS 0x08B78970u // the two cursor records (120 bytes each)
#define RANDOM_CHAR 35u
#define TEX_VT 0x08B43940u
#define PAL_VT 0x08B445F0u
#define ID_RANDOM 0x400000DDu
#define ID_JIN 0x400000DFu
#define ID_RANDOM_TEAM 0x40000047u // B7b: the "?" of TEAM BATTLE's select
#define TEX_PAL 0x30u              // a texture object's palette object
#define HEAP_LO 0x08C00000u
#define HEAP_HI 0x0A000000u
void f_0895F688_orig(Ctx *c);
void f_0895EAEC(Ctx *c);

static int jin_on(void) {
  static int on = -1;
  if (on < 0) {
    const char *e = getenv("TKDR_JINPACHI");
    on = !(e && e[0] == '0');
    if (on && (mem_r32(GRID_LAYOUTS) != GRID_CELLS ||
               mem_r32(GRID_LAYOUTS + 4) != 36u ||
               mem_r16(GRID_CELLS + 6u * JIN_CELL) != RANDOM_CHAR)) {
      fprintf(stderr,
              "extras: rejilla de seleccion inesperada: sin Jinpachi\n");
      on = 0;
    }
  }
  return on;
}

// B7b: not in STORY BATTLE (mode 2) nor in TEKKEN BOWL (30, where he breaks the
// game): there the cell stays random
static int jin_here(void) {
  int m = p2_mode();
  return jin_on() && m != 2 && m != 30;
}

// the cursor's character: the cell's, except on the random cells (the
// roulette's)
void f_0895F688(Ctx *c) {
  uint32_t cur = c->r[4];
  if (jin_here() && mem_r32(cur) == JIN_CELL) {
    Ctx save = *c;
    c->r[4] = JIN_CELL;
    f_0895EAEC(c); // the cell in the select's current layout
    uint32_t ch = mem_r16(c->r[2]);
    *c = save;
    if (ch == JIN_CHAR) {
      c->r[2] = JIN_CHAR;
      return;
    }
  }
  f_0895F688_orig(c);
}

static uint32_t s_frame;
static uint32_t s_rtex,
    s_jtex; // the "?" texture object and its Jinpachi one (0: not found)
static uint32_t s_scan_frame;              // last heap scan
static uint32_t s_jcard_rtex, s_jcard_tex; // S2.27: Jinpachi top-left card
                                           // (face_name_jnp) in Practice/Team
static uint32_t
    s_rank_ui; // S2.28: active PROFILE -> RANKING UI object (vtable 0x08AD9900)
static int32_t s_rank_badge[5]; // S2.28: badge_id per visible ranking row 0..4
                                // (-1 = hidden, 35 = Jinpachi)
static float s_rank_row_x[5],
    s_rank_row_y[5]; // S2.28: (x, y) of each ranking row portrait
static uint32_t s_jrank_src, s_jrank_tex; // S2.28: cloned Jinpachi portrait
                                          // texture for PROFILE -> RANKING

static int obj_is(uint32_t o, uint32_t vt, uint32_t id) {
  return o >= HEAP_LO && o < HEAP_HI && !(o & 3) && mem_r32(o) == vt &&
         mem_r32(o + 4) == id && mem_r32(o + 0x14) == o;
}

int t5char_available(void);
void t5char_set_side(int side, int on);
extern uint32_t g_buttons;
extern uint32_t g_buttons2;

// G34: TKDR_JIN_NO_MIRROR=0 (config.txt) lets both sides have the same form
static int no_mirror_on(void) {
  static int on = -1;
  if (on < 0)
    on = !(getenv("TKDR_JIN_NO_MIRROR") && getenv("TKDR_JIN_NO_MIRROR")[0] == '0');
  return on;
}

// every frame the character select runs (from p2.c's f_08960F44)
void extras_select_frame(void) {
  static int force =
      -1; // tests: JIN_CODE=n turns a picked Jinpachi (81 / 82) into code n
  if (force < 0)
    force = getenv("JIN_CODE") ? atoi(getenv("JIN_CODE")) : 0;
  // B7c. Human Jinpachi: the chosen fighters' codes are at cursor +72 + 4k (the
  // user's CWCheat writes 83 at P1's +72). Code 83 is his human form (before he
  // turns into the demon); 81 / 82 are the demon. Picking him with CROSS /
  // CIRCLE (82) gives 83. TKDR_JIN_HUMAN=0: the demon.
  // G10: Picking Jinpachi with SQUARE (0x8000 -> code 81) activates the T5
  // purple Jinpachi model (stomach mouth + purple aura); TRIANGLE (0x1000 -> 81)
  // keeps the TDR demon model.
  static int human = -1;
  if (human < 0)
    human = jin_on() &&
            !(getenv("TKDR_JIN_HUMAN") && getenv("TKDR_JIN_HUMAN")[0] == '0');
  static int s_jin_pick_btn[2]; // 0=none, 1=SQUARE (T5), 2=TRIANGLE (TDR fire), 3=X/O (human)
  // G34 (user's rule): the two sides never get the same form. The side that picks Jinpachi second, with the
  // form the other side already has, gets the other one (demon <-> human); s_flip marks it until it leaves him.
  static int s_flip[2];
  static uint32_t s_prev_c0[2];
  uint32_t b0 = g_buttons | mem_r32(0x09BA53C0u + 16u);
  uint32_t b1 = g_buttons2;
  int allow_t5 = jin_here();
  if (getenv("JIN_CURLOG")) { // tests: cursor cells and codes as they change
    static uint32_t last[2][2] = {{99, 0}, {99, 0}};
    for (uint32_t s = 0; s < 2; s++) {
      uint32_t cell = mem_r32(CURSORS + 120u * s), code = mem_r32(CURSORS + 120u * s + 72u);
      if (cell != last[s][0] || code != last[s][1])
        fprintf(stderr, "jincur: lado %u casilla %u codigo %u\n", s, cell, code);
      last[s][0] = cell, last[s][1] = code;
    }
  }
  for (uint32_t s = 0; s < 2; s++) {
    if (!allow_t5) {
      s_jin_pick_btn[s] = 0;
      s_prev_c0[s] = 0;
      t5char_set_side((int)s, 0);
      continue;
    }
    uint32_t c0 = mem_r32(CURSORS + 120u * s + 72u);
    if (c0 != 81u && c0 != 82u && c0 != 83u) {
      // G33: the button is kept while the cursor is on Jinpachi's cell. Before, a previous fighter's code in +72
      // cleared it every frame, so the form was guessed from the code when it arrived: when both sides took the
      // same demon costume the game gives the second one the other colour (82), and 82 was taken for CROSS /
      // CIRCLE (human). Now SQUARE / TRIANGLE stay demon and CROSS / CIRCLE human on both sides.
      if (mem_r32(CURSORS + 120u * s) == JIN_CELL) {
        uint32_t btn = (s == 0) ? b0 : (b1 ? b1 : b0);
        if (btn & 0x8000u)
          s_jin_pick_btn[s] = 1; // SQUARE -> T5 purple Jinpachi
        else if (btn & 0x1000u)
          s_jin_pick_btn[s] = 2; // TRIANGLE -> TDR fire demon
        else if (btn & 0x6000u)
          s_jin_pick_btn[s] = 3; // CROSS / CIRCLE -> human
      } else if (c0 > 0u && c0 < 0x100u) {
        s_jin_pick_btn[s] = 0;
        t5char_set_side((int)s, 0);
      }
      s_flip[s] = 0;
    } else if (c0 == 81u || c0 == 82u) {
      if (s_prev_c0[s] != c0) {
        uint32_t btn = (s == 0) ? b0 : (b1 ? b1 : b0);
        if (btn & 0x8000u)
          s_jin_pick_btn[s] = 1;
        else if (btn & 0x1000u)
          s_jin_pick_btn[s] = 2;
        else if (btn & 0x6000u)
          s_jin_pick_btn[s] = 3;
        uint32_t oc = mem_r32(CURSORS + 120u * (s ^ 1u) + 72u);
        int prev_jin = s_prev_c0[s] == 81u || s_prev_c0[s] == 82u || s_prev_c0[s] == 83u;
        if (!prev_jin) { // just picked: the other side already has Jinpachi in the same form -> the other form
          int mine_h = s_jin_pick_btn[s] == 3 || (s_jin_pick_btn[s] == 0 && c0 == 82u);
          int other_jin = oc == 81u || oc == 82u || oc == 83u;
          s_flip[s] = no_mirror_on() && other_jin && mine_h == (oc == 83u);
        }
        fprintf(stderr, "extras: Jinpachi lado %u codigo %u boton %d (1 cuadrado, 2 triangulo, 3 X/O)%s\n", s, c0,
                s_jin_pick_btn[s], s_flip[s] ? ": el otro lado ya tiene esa forma, cambia" : "");
        if (s_jin_pick_btn[s] == 1 && t5char_available())
          fprintf(stderr, "extras: Jinpachi T5 morado (base %u) para el lado %u\n",
                  c0, s);
      }
      if (s_jin_pick_btn[s] == 1) {
        t5char_set_side((int)s, 1);
      } else {
        t5char_set_side((int)s, 0);
      }
    } else {
      t5char_set_side((int)s, 0);
    }
    s_prev_c0[s] = c0;
  }
  for (uint32_t s = 0; human && s < 2; s++)
    for (uint32_t k = 0; k < 4; k++) {
      uint32_t a = CURSORS + 120u * s + 72u + 4u * k;
      uint32_t code = mem_r32(a);
      int want_human = (k == 0)
                           ? ((s_jin_pick_btn[s] == 3 ||
                               (s_jin_pick_btn[s] == 0 && code == 82u)) ^ s_flip[s])
                           : (code == 82u);
      if ((code == 81u || code == 82u) && want_human) {
        mem_w32(a, 83);
        if (k == 0)
          t5char_set_side((int)s, 0);
        fprintf(stderr, "extras: Jinpachi humano para el lado %u (puesto %u)\n",
                s, k);
      } else if (k == 0 && code == 83u && !want_human && s_flip[s]) { // G34: human taken -> demon
        mem_w32(a, mem_r32(CURSORS + 120u * (s ^ 1u) + 72u) == 81u ? 82u : 81u);
        fprintf(stderr, "extras: Jinpachi demonio para el lado %u (el otro ya es humano)\n", s);
      }
    }
  for (uint32_t s = 0; force && s < 2; s++)
    for (uint32_t o = 12; o <= 16; o += 4) {
      uint32_t v = mem_r32(CURSORS + 120u * s + o);
      if (v == 81 || v == 82)
        mem_w32(CURSORS + 120u * s + o, (uint32_t)force);
    }
}

// Jinpachi's icon for the "?" texture object rtex: the texture with the "?" id
// + 2 in the same resource (normal select: "?" 0x400000DD, OTHERS 0xDE,
// Jinpachi 0xDF; TEAM BATTLE: "?" 0x40000047, Jinpachi 0x49). Kept while it is
// valid; else the heap is scanned (nearest first), at most once every 20
// frames.
static uint32_t jin_tex(uint32_t rtex) {
  uint32_t id = mem_r32(rtex + 4) + 2;
  if (rtex == s_rtex && obj_is(s_jtex, TEX_VT, id))
    return s_jtex;
  if (rtex != s_rtex)
    s_scan_frame = s_frame - 100; // another "?" (another screen): look at once
  s_rtex = rtex;
  s_jtex = 0;
  if (s_frame - s_scan_frame < 20)
    return 0;
  s_scan_frame = s_frame;
  uint32_t lo = rtex > HEAP_LO + 0x200000u ? rtex - 0x200000u : HEAP_LO;
  uint32_t hi = rtex < HEAP_HI - 0x200040u ? rtex + 0x200000u : HEAP_HI - 0x40u;
  for (int pass = 0; pass < 2 && !s_jtex; pass++) {
    for (uint32_t a = lo & ~3u; a < hi; a += 4) {
      if (mem_r32(a) != TEX_VT || mem_r32(a + 4) != id ||
          mem_r32(a + 0x14) != a)
        continue;
      if (obj_is(mem_r32(a + TEX_PAL), PAL_VT, id)) {
        s_jtex = a;
        break;
      }
    }
    lo = HEAP_LO, hi = HEAP_HI - 0x40u;
  }
  fprintf(stderr,
          "extras: Jinpachi: icono %08X para el \"?\" %08X (id %08X)%s\n",
          s_jtex, rtex, id, s_jtex ? "" : ": no encontrado");
  return s_jtex;
}

// Clone a UI texture object with its own GE display list + pixel buffer aliased
// to Jinpachi's HD card ("JNP").
static uint32_t clone_tex_as_jnp(uint32_t src, uint32_t *buf_slot,
                                 const char *tag) {
  if (!src || src < HEAP_LO || src >= HEAP_HI - 0x80)
    return 0;
  uint32_t src_dl = mem_r32(src + 28);
  if (src_dl < HEAP_LO || src_dl >= HEAP_HI - 64)
    return src;
  if (!*buf_slot)
    *buf_slot = sysmem_alloc(0x80 + 0x100 + 0x4000, 1, 0, 0x100);
  if (!*buf_slot)
    return src;
  uint32_t clone_tex = *buf_slot;
  uint32_t clone_dl = *buf_slot + 0x80u;
  uint32_t clone_pix = *buf_slot + 0x180u;
  memcpy(host(clone_tex), host(src), 0x80);
  mem_w32(clone_tex + 0x14, clone_tex);
  mem_w32(clone_tex + 28, clone_dl);
  uint32_t orig_lo = 0, orig_hi = 0;
  int got_lo = 0, got_hi = 0, dl_len = 0;
  for (int i = 0; i < 64; i++) {
    uint32_t cmd = mem_r32(src_dl + 4u * (uint32_t)i);
    uint32_t op = cmd >> 24;
    if (op == 0xA0u) {
      orig_lo = cmd & 0xFFFFFFu;
      got_lo = 1;
      cmd = 0xA0000000u | (clone_pix & 0xFFFFFFu);
    } else if (op == 0xA8u) {
      orig_hi = (cmd >> 16) & 0xFFu;
      got_hi = 1;
      cmd = (cmd & 0xFF00FFFFu) | (((clone_pix >> 24) & 0xFFu) << 16);
    }
    mem_w32(clone_dl + 4u * (uint32_t)i, cmd);
    dl_len = i + 1;
    if (op == 0x0Bu)
      break; // GE_CMD_RET
  }
  if (got_lo && got_hi && dl_len < 64) {
    uint32_t orig_pix = (orig_hi << 24) | orig_lo;
    if (orig_pix >= 0x08800000u && orig_pix < HEAP_HI - 0x4000u)
      memcpy(host(clone_pix), host(orig_pix), 0x4000);
    else
      memset(host(clone_pix), 0, 0x4000);
    texrep_set_alias(clone_pix, 0x0000000028cbd8c2ULL, 0x97c3bad2u);
    fprintf(stderr, "extras: Jinpachi: %s %08X (pix %08X -> alias JNP HD)\n",
            tag, clone_tex, clone_pix);
    return clone_tex;
  }
  return src;
}

static uint32_t jin_card_tex(uint32_t rtex) {
  // S2.27: Practice / Team Battle select top-left card has 35 character
  // textures (0x40000003 AMK .. 0x40000025 YOS) plus the blank box
  // (0x40000026). Clone 0x40000026 with its own GE display list + pixel copy so
  // texrep_set_alias maps it cleanly to Jinpachi's HD card
  // (GAMEART/portraits/0000000028cbd8c297c3bad2.png = "JNP") without affecting
  // Armor King or Random, and shows the clean blank box when no HD pack is
  // loaded.
  const uint32_t id = 0x40000026u;
  static uint32_t s_clone_buf;
  if (rtex == s_jcard_rtex && (!s_jcard_tex || obj_is(s_jcard_tex, TEX_VT, id)))
    return s_jcard_tex;
  s_jcard_rtex = rtex;
  s_jcard_tex = 0;
  uint32_t src = 0;
  uint32_t lo = rtex > HEAP_LO + 0x200000u ? rtex - 0x200000u : HEAP_LO;
  uint32_t hi = rtex < HEAP_HI - 0x200040u ? rtex + 0x200000u : HEAP_HI - 0x40u;
  for (uint32_t a = lo & ~3u; a < hi; a += 4) {
    if (mem_r32(a) == TEX_VT && mem_r32(a + 4) == id &&
        mem_r32(a + 0x14) == a && obj_is(mem_r32(a + TEX_PAL), PAL_VT, id)) {
      src = a;
      break;
    }
  }
  if (!src)
    return 0;
  s_jcard_tex = clone_tex_as_jnp(src, &s_clone_buf, "tarjeta JNP");
  return s_jcard_tex;
}

static int tex_is_rank_card(uint32_t t) {
  uint32_t dl = mem_r32(t + 28);
  if (dl < HEAP_LO || dl >= HEAP_HI - 64)
    return 0;
  for (int i = 0; i < 64; i++) {
    uint32_t cmd = mem_r32(dl + 4u * (uint32_t)i);
    uint32_t op = cmd >> 24;
    if (op == 0xB8u) { // GE_CMD_TEXSIZE0: (log2(h) << 8) | log2(w)
      uint32_t tw = cmd & 0xFu;
      uint32_t th = (cmd >> 8) & 0xFu;
      return (tw == 6u || tw == 7u) &&
             (th == 5u || th == 6u); // 64x32, 64x64, 128x32, 128x64
    }
    if (op == 0x0Bu)
      break;
  }
  return 0;
}

static uint32_t jin_rank_tex(uint32_t src) {
  static uint32_t s_rank_buf;
  if (!src || src < HEAP_LO || src >= HEAP_HI - 0x80)
    return 0;
  if (src == s_jrank_src && s_jrank_tex && mem_r32(s_jrank_tex) == TEX_VT)
    return s_jrank_tex;
  s_jrank_src = src;
  s_jrank_tex = clone_tex_as_jnp(src, &s_rank_buf, "ranking JNP");
  return s_jrank_tex;
}

// the quad's position: its geometry list is VTYPE, BASE, CALL matrix (12 GE
// commands: 0x3A + eleven 0x3B, the world matrix; the 10th value is x, the 11th
// y, in PSP pixels), ...
static int geom_xy(uint32_t g, float *x, float *y) {
  if (g < HEAP_LO || g >= HEAP_HI - 16 || mem_r32(g) >> 24 != 0x12 ||
      mem_r32(g + 4) >> 24 != 0x10 || mem_r32(g + 8) >> 24 != 0x0A)
    return 0;
  uint32_t m =
      ((mem_r32(g + 4) & 0x0F0000u) << 8) | (mem_r32(g + 8) & 0xFFFFFFu);
  if (m < HEAP_LO || m >= HEAP_HI - 48 || mem_r32(m) >> 24 != 0x3A ||
      mem_r32(m + 40) >> 24 != 0x3B || mem_r32(m + 44) >> 24 != 0x3B)
    return 0;
  uint32_t vx = mem_r32(m + 40) << 8, vy = mem_r32(m + 44) << 8;
  memcpy(x, &vx, 4);
  memcpy(y, &vy, 4);
  return 1;
}

// TEAM BATTLE: the members' boxes (y 41) of P1 (x 86 + 34k, empty 0x40000066)
// and of P2 / the CPU (x 291 + 34k, empty 0x40000067). Each side's cursor
// record (CURSORS + 120 * side) keeps how many were picked (+64) and their
// codes (+72 + 4k; Jinpachi 81..84); the next box shows the character under the
// cursor (+8). Jinpachi has no icon of his own there: the game leaves the box
// empty.
static int team_slot_is_jin(float x, uint32_t t) {
  uint32_t id = t >= HEAP_LO && t < HEAP_HI ? mem_r32(t + 4) : 0;
  if (id != 0x40000066u && id != 0x40000067u)
    return 0;
  uint32_t side = x < 240.0f ? 0 : 1, cur = CURSORS + 120u * side;
  int k = (int)((x - (side ? 291.0f : 86.0f)) / 34.0f + 0.5f);
  uint32_t n = mem_r32(cur + 64);
  if (k < 0 || k > 7 || n > 8)
    return 0;
  if ((uint32_t)k < n) {
    uint32_t code = mem_r32(cur + 72 + 4u * (uint32_t)k);
    return code >= 81 && code <= 84;
  }
  return (uint32_t)k == n && mem_r32(cur + 8) == JIN_CHAR;
}

static int is_random_tex(uint32_t t) {
  return obj_is(t, TEX_VT, ID_RANDOM) || obj_is(t, TEX_VT, ID_RANDOM_TEAM);
}

// f_08A2768C(queue, texture, geometry): queues a draw row (the palette comes
// from the texture, +0x30). The "?" in the top-right cell (x 426, y 161; the
// left one is at x 52) is drawn with Jinpachi's icon. Positions and textures
// only (B7b): it holds while the CPU or P2 picks, and in TEAM BATTLE.
void f_08A2768C_orig(Ctx *c);
void f_08A2768C(Ctx *c) {
  float x, y;
  static int qlog =
      -1; // tests: JIN_QLOG=1 logs each new (texture id, x, y) queued
  if (qlog < 0)
    qlog = getenv("JIN_QLOG") != NULL;
  int rank_active = (s_rank_ui >= HEAP_LO && s_rank_ui < HEAP_HI &&
                     mem_r32(s_rank_ui) == 0x08AD9900u);
  if ((qlog || jin_here() || rank_active) && geom_xy(c->r[6], &x, &y)) {
    uint32_t t = c->r[5];
    if (qlog && p2_mode() == PRACTICE_MODE) {
      static uint32_t seen[512];
      static int ns;
      uint32_t id = t >= HEAP_LO && t < HEAP_HI ? mem_r32(t + 4) : 0;
      uint32_t k =
          id * 31u ^ (uint32_t)x * 977u ^ (uint32_t)y * 7u ^ mem_r32(t);
      int s = 0;
      for (int i = 0; i < ns && !s; i++)
        s = seen[i] == k;
      if (!s && ns < 512) {
        seen[ns++] = k;
        fprintf(stderr, "qlog f%u tex %08X vt %08X id %08X x %.0f y %.0f\n",
                s_frame, t, mem_r32(t), id, x, y);
      }
    }
    if (jin_here() && y > 150.0f && y < 175.0f && x > 400.0f && x < 450.0f &&
        is_random_tex(t)) {
      uint32_t j = jin_tex(t);
      if (j)
        c->r[5] = j;
    } else if (jin_here() && y > 36.0f && y < 46.0f && team_slot_is_jin(x, t) &&
               obj_is(s_rtex, TEX_VT, ID_RANDOM_TEAM)) {
      uint32_t j = jin_tex(s_rtex);
      if (j)
        c->r[5] = j;
    } else if (jin_here() && y > 46.0f && y < 58.0f &&
               (x < 100.0f || x > 380.0f) &&
               obj_is(s_rtex, TEX_VT, ID_RANDOM_TEAM)) {
      uint32_t id = t >= HEAP_LO && t < HEAP_HI ? mem_r32(t + 4) : 0;
      uint32_t side = x < 240.0f ? 0 : 1;
      if (id >= 0x40000003u && id <= 0x40000025u &&
          mem_r32(CURSORS + 120u * side + 8) == JIN_CHAR) {
        uint32_t jc = jin_card_tex(s_rtex);
        if (jc)
          c->r[5] = jc;
      }
    } else if (rank_active && t >= HEAP_LO && t < HEAP_HI - 0x40u &&
               mem_r32(t) == TEX_VT && tex_is_rank_card(t)) {
      for (int r = 0; r < 5; r++) {
        if (s_rank_badge[r] != 35)
          continue;
        // s_rank_row_x/y is the top-left of the 64x32 portrait slot; geom_xy is
        // its center (~+32, +16)
        float dx = x - s_rank_row_x[r];
        float dy = y - s_rank_row_y[r];
        if (dx >= -4.0f && dx <= 68.0f && dy >= -4.0f && dy <= 34.0f) {
          uint32_t jr = jin_rank_tex(t);
          if (jr) {
            static int rlog;
            if (rlog++ < 5)
              fprintf(stderr,
                      "extras: Ranking: swap fila %d tex %08X -> %08X (xy "
                      "%.1f,%.1f)\n",
                      r, t, jr, x, y);
            c->r[5] = jr;
          }
          break;
        }
      }
    }
  }
  f_08A2768C_orig(c);
}

// B7d. Jinpachi's big portrait. Two of the select's display routines also test
// the cell number for 24 / 35 (the
// "?") on their own: f_08902874 starts a random cell's portrait at frame 15 (no
// slide-in: P1 hovering him saw it pop in) and f_089089A4 picks the portrait by
// character, but 36 (the right "?", none) for cell 35 (the CPU / P2 hovering
// him saw nothing). Each loops over both cursors and uses the cell number only
// for those tests. While they run, a cursor on Jinpachi's cell holds
// JIN_CELL_FAKE instead (neither 24 nor 35); it is put back after.
// TKDR_JIN_PORTRAIT=0: as B7c.
#define JIN_CELL_FAKE 0x123u
static int s_jin_fake[2];
static void jin_cells_fake(void) {
  static int on = -1;
  if (on < 0)
    on =
        !(getenv("TKDR_JIN_PORTRAIT") && getenv("TKDR_JIN_PORTRAIT")[0] == '0');
  s_jin_fake[0] = s_jin_fake[1] = 0;
  if (!on || !jin_here())
    return;
  // B7e: not in the TEAM-style select (TEAM BATTLE, PRACTICE: its "?" is
  // ID_RANDOM_TEAM): there these routines also place the cursor's frame, and
  // the fake cell drew it (and moved it) on Armor King's cell
  if (obj_is(s_rtex, TEX_VT, ID_RANDOM_TEAM))
    return;
  for (uint32_t s = 0; s < 2; s++) {
    uint32_t cur = CURSORS + 120u * s;
    if (mem_r32(cur) != JIN_CELL || mem_r32(cur + 8) != JIN_CHAR)
      continue;
    mem_w32(cur, JIN_CELL_FAKE);
    s_jin_fake[s] = 1;
  }
}
static void jin_cells_back(void) {
  for (uint32_t s = 0; s < 2; s++)
    if (s_jin_fake[s] && mem_r32(CURSORS + 120u * s) == JIN_CELL_FAKE)
      mem_w32(CURSORS + 120u * s, JIN_CELL);
}
void f_08902874_orig(Ctx *c);
void f_08902874(Ctx *c) {
  jin_cells_fake();
  f_08902874_orig(c);
  jin_cells_back();
}
void f_089089A4_orig(Ctx *c);
void f_089089A4(Ctx *c) {
  jin_cells_fake();
  f_089089A4_orig(c);
  jin_cells_back();
}

// S2.5: TKDR_JINPACHI_RANDOM=0 (or TKDR_JINPACHI=0) clears bit 34 of the
// availability mask (0x08B78954) so Jinpachi never appears as a random CPU
// opponent or in the "?" roulette. With TKDR_JINPACHI=0, cell 35 stays "?"
// (random).
static int jin_random_on(void) {
  static int on = -1;
  if (on < 0) {
    const char *e = getenv("TKDR_JINPACHI_RANDOM");
    on = jin_on() && !(e && e[0] == '0');
  }
  return on;
}

void extras_select_after(uint32_t cur) {
  if (!vs_stages_on() || mem_r32(G_MODE) != VS_CPU_MODE) {
    s_vs_stage_done = 0;
    return;
  }
  uint8_t s0 = mem_r8(cur + 33), s1 = mem_r8(cur + 120 + 33);
  if (s0 < 13 || s1 < 22)
    s_vs_stage_done = 0;
  if (!s_vs_stage_done && s0 == 30 && s1 == 31) {
    mem_w8(cur + 33, 13);
    s_vs_stage_done = 1;
    fprintf(stderr,
            "extras: VS CPU/BATTLE: entrando a STAGE SELECT (cur0 30->13)\n");
  }
}

// claude-s2 E0b (debug, visual checks in Ryujinx): TKDR_T5_FORCE=NN puts T5 stage NN in every fight, the
// attract demo included, so no menu has to be scripted; TKDR_T5_FORCE=all cycles the 15 stages every
// TKDR_T5_FORCE_SECS (default 6) seconds of fight. Off (and no cost) unless set in config.txt.
// claude-s2 E8b: TKDR_T5_FORCE=pair draws the T5 stage paired with the TDR stage the game loaded and also serves its
// T5 walls (as a real selection would), to test them with the attract demo.
extern uint64_t hle_time_us(void);
uint32_t t5stage_frames(void);
static int t5_force_mode(void) {
  static int mode = -2;  // -2 unread, -1 off, 0..31 fixed stage, 100 cycle, 200 pair
  if (mode == -2) {
    const char *e = getenv("TKDR_T5_FORCE");
    mode = (!e || !*e) ? -1 : (strcmp(e, "all") == 0 ? 100 : strcmp(e, "pair") == 0 ? 200 : atoi(e));
  }
  return mode;
}
static int t5_paired_with(uint32_t tdr) {
  for (uint32_t k = 0; k < T5_STAGE_MAX; k++)
    if (k_t5_stages[k].tdr_pair == tdr) return k_t5_stages[k].t5_id;
  return -1;
}
static int t5_force_pick(int in_fight) {
  static int mode = -2;  // -2 unread, -1 off, 0..31 fixed stage, 100 cycle, 200 pair
  static int secs;
  static int last = -1;
  if (mode == -2) {
    mode = t5_force_mode();
    const char *s = getenv("TKDR_T5_FORCE_SECS");
    secs = s ? atoi(s) : 6;
    if (secs < 1) secs = 6;
  }
  if (mode < 0 || !in_fight) return -1;
  int id = mode;
  if (mode == 100)
    id = k_t5_stages[(t5stage_frames() / (uint32_t)(secs * 60)) % T5_STAGE_MAX].t5_id;
  if (mode == 200 && (id = t5_paired_with(mem_r32(STAGE_ID))) < 0) return -1;
  if (id != last) {
    last = id;
    fprintf(stderr, "t5force: escenario T5 %02d desde t=%.1fs\n", id, (double)hle_time_us() / 1e6);
  }
  return id;
}

void extras_frame(void) {
  s_frame++;
  jinpachi_trace_frame();
  {
    // S2.39: Activate native GLES3 T5 stage renderer ONLY when a T5 stage was
    // explicitly chosen in STAGE SELECT (Practice / VS CPU / VS BATTLE), keeping
    // all 20 original TDR stages untouched.
    uint32_t mode = mem_r32(G_MODE);
    int in_selectable_mode = (mode == VS_CPU_MODE) || (mode >= 13u && mode <= 19u);
    if (s_selected_t5 >= 0 && !s_t5_from_random && !in_selectable_mode) {
      s_selected_t5 = -1;
      s_selected_tdr_pair = 0;
    }
    uint32_t cur_st = mem_r32(STAGE_ID);
    int want_t5 = t5_stages_on() && s_selected_t5 >= 0 &&
                  cur_st != 35u && cur_st == s_selected_tdr_pair &&
                  t5stage_has_stage(s_selected_t5);
    uint32_t cur_vt = mem_r32(0x08B30E34u);
    int forced = t5_force_pick(cur_vt == 0x0897930Cu || cur_vt == 0x08804F30u);
    if (forced >= 0 && t5stage_has_stage(forced)) {
      want_t5 = 1;
      s_selected_t5 = forced;
    }
    t5stage_set_active(want_t5 ? s_selected_t5 : -1);
    // claude-s2 E8b: while a T5 stage is selected (or TKDR_T5_FORCE=pair finds a pair), its TDR pair's pack is read
    // with the T5 walls (io.c); set before the fight so the stage load already sees it
    int mho_tdr = (t5_stages_on() && s_selected_t5 >= 0 && forced < 0) ? (int)s_selected_tdr_pair : -1;
    if (t5_force_mode() == 200 && t5_paired_with(mem_r32(STAGE_ID)) >= 0) mho_tdr = (int)mem_r32(STAGE_ID);
    io_t5_mho_select(mho_tdr);
    // claude-s2 E10e / gemini-s3 G6: any T5 stage played on another TDR stage keeps its native pair's music slot
    {
      static int bgm_slot = -1;
      static uint32_t bgm_orig;
      uint32_t nat = (t5_stages_on() && s_selected_t5 >= 0 && forced < 0) ? t5_native_pair(s_selected_t5) : 0;
      int slot = (nat >= 16u && s_selected_tdr_pair != nat && s_selected_tdr_pair >= 16u)
                     ? (int)s_selected_tdr_pair - 13
                     : -1;
      if (slot != bgm_slot) {
        if (bgm_slot >= 0) mem_w32(BGM_FILE_TABLE + 4u * (uint32_t)bgm_slot, bgm_orig);
        if (slot >= 0) {
          bgm_orig = mem_r32(BGM_FILE_TABLE + 4u * (uint32_t)slot);
          uint32_t target = mem_r32(BGM_FILE_TABLE + 4u * (nat - 13u));
          mem_w32(BGM_FILE_TABLE + 4u * (uint32_t)slot, target);
          fprintf(stderr, "extras: musica de T5 %d: id %d -> archivo %u (era %u)\n", s_selected_t5, slot, target, bgm_orig);
        } else {
          fprintf(stderr, "extras: musica del id %d restaurada (%u)\n", bgm_slot, bgm_orig);
        }
        bgm_slot = slot;
      }
    }
    if (want_t5 && cur_vt == 0x0897930Cu) {
      mem_w32(0x08B30E34u, 0x08804F30u);  // hide PSP stage layers (no-op)
      fprintf(stderr, "t5stage: escenario T5 %d activo (par TDR %u, capas PSP ocultas)\n",
              s_selected_t5, s_selected_tdr_pair);
    } else if (!want_t5 && cur_vt == 0x08804F30u) {
      mem_w32(0x08B30E34u, 0x0897930Cu);  // restore PSP stage layers
    }
    if (want_t5 && io_has_t5_bgm()) {
      if (!s_t5_bgm_forced) {
        io_set_stage_bgm_override(1);
        s_t5_bgm_forced = 1;
      }
    } else if (s_t5_bgm_forced) {
      io_set_stage_bgm_override(-1);
      s_t5_bgm_forced = 0;
    }
  }
  if (jin_on())
    mem_w16(GRID_CELLS + 6u * JIN_CELL,
            jin_here() ? JIN_CHAR : RANDOM_CHAR); // B7b: by mode
  if (!jin_random_on()) {
    uint32_t hi = mem_r32(AVAIL_MASK_HI);
    if (hi & 4u) {
      mem_w32(AVAIL_MASK_HI, hi & ~4u);
      static int logged;
      if (!logged++)
        fprintf(stderr,
                "extras: Jinpachi desactivado como rival al azar (mascara %08X "
                "-> %08X, %s)\n",
                hi, hi & ~4u,
                jin_on() ? "seleccionable en casilla 35" : "casilla 35 = ?");
    }
  }
  // S2.30: f_089A4DAC updates stage mesh camera-fade/visibility across 4
  // ring-buffer buckets, only 1 per frame when 0x08B64088 == 1 (f_089A4D98),
  // leaving roofs/walls/spectators invisible for 1-3 frames on abrupt camera
  // cuts. Keep it at 4 (f_089A4D84's own "all 4 buckets per frame" mode).
  // TKDR_STAGE_CULL_ALL=0 disables.
  {
    static int all_buckets = -1;
    if (all_buckets < 0) {
      const char *e = getenv("TKDR_STAGE_CULL_ALL");
      all_buckets = !(e && e[0] == '0');
    }
    if (all_buckets && mem_r32(0x08B64088u) == 1u)
      mem_w32(0x08B64088u, 4u);
  }
  unlock_frame();
  dummy_frame();
}

// B9. 60 fps in the scenes the game runs at 30 (the fighters' intros and win
// poses, part of the attract demo). f_088516D8(on) is the game's "30 fps mode":
// it sets bit 0 of 0x08B7CBD4 and calls f_08921B7C(on ? 30 : 60), which keeps
// the target frame rate (byte 0x08B60AE4) and the time step 0x3C000 / fps
// (0x08B60ADC / 0x08B60AE8: 4096 at 60, 8192 at 30). The scenes read the byte
// when they start (steps of 2 at 30) and f_08804D78 holds every frame at 30
// until 1.1 periods have passed (sceKernelDelayThreadCB(100) in a loop).
// Overwriting the byte later only lifts the limit (the scene then runs twice as
// fast); asking for 60 in the call keeps the scenes' length. TKDR_60FPS=0
// (config.txt) leaves the game's 30.
void f_088516D8_orig(Ctx *c);
static int s_scene_req,
    s_scene30; // B9b: the game asked for a 30 fps scene; B9 made it 60
void f_088516D8(Ctx *c) {
  static int on = -1;
  if (on < 0) {
    const char *e = getenv("TKDR_60FPS");
    on = !(e && e[0] == '0');
  }
  s_scene_req = c->r[4] != 0;
  if (on && c->r[4]) {
    static int n;
    if (n++ < 4)
      fprintf(stderr, "extras: modo 30 fps pedido: 60\n");
    c->r[4] = 0;
  }
  s_scene30 = on && s_scene_req;
  f_088516D8_orig(c);
}

// B9c (S2.26). Story/intro/win subtitles (f_088E972C) assume 30 fps and advance
// their 60 Hz clock (0x08B5E7F8) by +2 per call (+1 before and +1 after
// drawing). When B9 runs the scene at 60 fps (s_scene30), step back by 1 so
// subtitles advance at +1/frame = 60 Hz (1.0x speed, synced with voices and
// scene) while keeping 60 fps.
#define SUB_CLOCK 0x08B5E7F8u
void f_088E972C_orig(Ctx *c);
void f_088E972C(Ctx *c) {
  uint32_t before = ((int32_t)c->r[4] >= 0) ? c->r[4] : mem_r32(SUB_CLOCK);
  f_088E972C_orig(c);
  if (s_scene30 && mem_r32(SUB_CLOCK) == before + 2u) {
    mem_w32(SUB_CLOCK, before + 1u);
  }
}

// B9b. The scene bit (bit 0 of SCENE_FLAGS) that B9 clears is read by ~20
// functions: some halve frame counts (they want it clear at 60 fps), others
// pick another routine. f_0899DD2C (each fighter's state, every frame) runs
// f_0899BE7C with it and f_0899C038 without: with B9 the fighters did not move
// their mouths when talking in the intros and win poses. It runs with the bit
// set while the game is in a 30 fps scene. TKDR_60FPS_FACE=0: as B9.
#define SCENE_FLAGS 0x08B7CBD4u
void f_0899DD2C_orig(Ctx *c);
void f_0899DD2C(Ctx *c) {
  static int on = -1;
  if (on < 0)
    on = !(getenv("TKDR_60FPS_FACE") && getenv("TKDR_60FPS_FACE")[0] == '0');
  uint32_t fl = mem_r32(SCENE_FLAGS);
  if (!on || !s_scene30 || (fl & 1u)) {
    f_0899DD2C_orig(c);
    return;
  }
  static int n;
  if (!n++)
    fprintf(stderr, "extras: B9b: bit de escena puesto para f_0899DD2C\n");
  mem_w32(SCENE_FLAGS, fl | 1u);
  f_0899DD2C_orig(c);
  mem_w32(SCENE_FLAGS, mem_r32(SCENE_FLAGS) & ~1u);
}

// S2.18. Hide NETWORK from the main menu (f_0898BF40 assigns the 11 labels to
// slots +88..+168). Nothing is deleted; TKDR_HIDE_NETWORK=0 (config.txt) keeps
// NETWORK visible.
static int hide_network_on(void) {
  static int on = -1;
  if (on < 0) {
    const char *e = getenv("TKDR_HIDE_NETWORK");
    on = !(e && e[0] == '0');
  }
  return on;
}

static uint32_t find_network_key(void) {
  static uint32_t key;
  if (key)
    return key;
  for (uint32_t a = 0x08F00000u; a < 0x09100000u; a += 4) {
    uint32_t k = mem_r32(a);
    if ((k >> 16) != 0x0017u)
      continue;
    if (mem_r8(a + 4) != 0xEF || mem_r8(a + 5) != 0xBF || mem_r8(a + 6) != 0xB4)
      continue;
    if (!strcmp((const char *)host(a + 8), "NETWORK")) {
      key = k;
      return key;
    }
  }
  return 0;
}

static struct {
  uint32_t menu, item;
  int slot;
} s_net_trim;

static void main_menu_untrim(uint32_t menu) {
  if (s_net_trim.menu != menu || !s_net_trim.item || mem_r32(menu + 268) != 10)
    return;
  for (int s = 10; s > s_net_trim.slot; s--) {
    mem_w32(menu + 88 + 8 * (uint32_t)s, mem_r32(menu + 80 + 8 * (uint32_t)s));
    mem_w32(menu + 92 + 8 * (uint32_t)s, mem_r32(menu + 84 + 8 * (uint32_t)s));
  }
  mem_w32(menu + 88 + 8 * (uint32_t)s_net_trim.slot, s_net_trim.item);
  mem_w32(menu + 92 + 8 * (uint32_t)s_net_trim.slot,
          mem_r32(s_net_trim.item + 12));
  for (uint32_t s = 0; s < 11; s++) {
    uint32_t row = mem_r32(menu + 88 + 8 * s);
    if (row)
      mem_w32(row + 80, s);
  }
  mem_w32(menu + 268, 11);
}

// S2.27. Jinpachi in RECORDS rankings (Time Attack, Survival, Gold Rush,
// Command Attack, etc.). f_08858D78(mgr, mode, rec_id, score) dispatches to the
// 6 ranking check methods (f_088579BC..f_08858564), each of which only uses
// rec_id to reject 34 (Jinpachi) with -1. Passing 0 during the check lets
// Jinpachi qualify; the caller then stores rec_id=34, which the display code
// already renders as "JNP" + face_rank_jnp. TKDR_JIN_RECORDS=0 disables this.
void f_08858D78_orig(Ctx *c);
void f_08858D78(Ctx *c) {
  static int on = -1;
  if (on < 0) {
    const char *e = getenv("TKDR_JIN_RECORDS");
    on = jin_on() && !(e && e[0] == '0');
  }
  if (on && c->r[6] == JIN_CHAR) {
    c->r[6] = 0;
    f_08858D78_orig(c);
    c->r[6] = JIN_CHAR;
    return;
  }
  f_08858D78_orig(c);
}

void f_0898BF40_orig(Ctx *c);
void f_0898BF40(Ctx *c) {
  uint32_t menu = c->r[4];
  main_menu_untrim(menu);
  f_0898BF40_orig(c);
  if (!hide_network_on() || mem_r32(menu + 268) != 11)
    return;
  uint32_t nk = find_network_key();
  if (!nk)
    return;
  for (int s = 0; s < 11; s++) {
    uint32_t it = mem_r32(menu + 88 + 8 * (uint32_t)s);
    if (it < 0x08800000u || it >= 0x0A000000u)
      continue;
    if (mem_r32(it + 224) != nk)
      continue;
    s_net_trim.menu = menu;
    s_net_trim.item = it;
    s_net_trim.slot = s;
    for (int k = s; k < 10; k++) {
      mem_w32(menu + 88 + 8 * (uint32_t)k,
              mem_r32(menu + 96 + 8 * (uint32_t)k));
      mem_w32(menu + 92 + 8 * (uint32_t)k,
              mem_r32(menu + 100 + 8 * (uint32_t)k));
    }
    mem_w32(menu + 88 + 80, 0);
    mem_w32(menu + 92 + 80, 0);
    for (uint32_t k = 0; k < 10; k++) {
      uint32_t row = mem_r32(menu + 88 + 8 * k);
      if (row)
        mem_w32(row + 80, k);
    }
    mem_w32(menu + 268, 10);
    mem_w32(it + 84, 0);
    static int said;
    if (!said++)
      fprintf(stderr, "extras: menu principal sin NETWORK (slot %d, %08X)\n", s,
              menu);
    break;
  }
}

// S2.28. Guard Fight Money per-character update (f_08859384) against rec_id >=
// 34 (Jinpachi): the save data array for per-character Fight Money has exactly
// 34 uint32 entries (0..33), so writing index 34 would overwrite 4 bytes past
// the array.
void f_08859384_orig(Ctx *c);
void f_08859384(Ctx *c) {
  if (c->r[5] >= 34u)
    return;
  f_08859384_orig(c);
}

// S2.28. PROFILE -> RANKING row portrait (f_088AF540):
// face_rank_jnp is missing in the ranking layout (-1) or falls back to Paul
// (face_rank_pau). Track each visible row's badge_id and exact UI node (x, y)
// via f_089CC300; if face_rank_jnp is -1, pass badge 0 so the slot stays
// visible, and swap its texture to jin_rank_tex ("JNP" HD) in f_08A2768C.
void f_089CC300(Ctx *c);
void f_088AF540_orig(Ctx *c);
void f_088AF540(Ctx *c) {
  uint32_t ui = c->r[4];
  uint32_t row = c->r[5];
  int32_t badge = (int32_t)c->r[6];
  s_rank_ui = ui;
  if (row < 5u) {
    s_rank_badge[row] = badge;
    uint32_t scene = (ui >= HEAP_LO && ui < HEAP_HI) ? mem_r32(ui + 88) : 0;
    uint32_t obj19 = (ui >= HEAP_LO && ui < HEAP_HI) ? mem_r32(ui + 152) : 0;
    if (scene >= HEAP_LO && scene < HEAP_HI && obj19 >= HEAP_LO &&
        obj19 < HEAP_HI) {
      int16_t slot_id = (int16_t)mem_r16(obj19 + row * 14u + 82u);
      if (slot_id >= 0) {
        Ctx sub = *c;
        sub.r[4] = scene;
        sub.r[5] = (uint32_t)(int32_t)slot_id;
        f_089CC300(&sub);
        uint32_t node = sub.r[2];
        if (node >= HEAP_LO && node < HEAP_HI - 260u) {
          uint32_t base = mem_r32(node + 252);
          if (base >= HEAP_LO && base < HEAP_HI - 64u) {
            uint32_t bx = mem_r32(base + 48), by = mem_r32(base + 52);
            uint32_t ox = mem_r32(node + 128), oy = mem_r32(node + 132);
            float fbx, fby, fox, foy;
            memcpy(&fbx, &bx, 4);
            memcpy(&fby, &by, 4);
            memcpy(&fox, &ox, 4);
            memcpy(&foy, &oy, 4);
            s_rank_row_x[row] = fbx + fox;
            s_rank_row_y[row] = fby + foy;
          }
        }
      }
      if (badge == 35) {
        int16_t sp_jnp = (int16_t)mem_r16(obj19 + 184u + 35u * 2u);
        static int logged;
        if (!logged++)
          fprintf(stderr,
                  "extras: Ranking: fila %u Jinpachi (face_rank_jnp=%d, pos "
                  "%.1f,%.1f)\n",
                  row, (int)sp_jnp, s_rank_row_x[row], s_rank_row_y[row]);
        if (sp_jnp < 0) {
          c->r[6] = 0;
          f_088AF540_orig(c);
          c->r[6] = 35;
          return;
        }
      }
    }
  }
  f_088AF540_orig(c);
}

// S2.28. Hide GHOST LIST (0x000C0051, slot 4 of 6) from PROFILE menu
// (f_0898A7B8), since ad-hoc is not implemented. Same untrim/trim pattern as
// f_0898BF40 (NETWORK). TKDR_HIDE_GHOST_LIST=0 keeps GHOST LIST visible.
static int hide_ghost_list_on(void) {
  static int on = -1;
  if (on < 0) {
    const char *e = getenv("TKDR_HIDE_GHOST_LIST");
    on = !(e && e[0] == '0');
  }
  return on;
}

static struct {
  uint32_t menu, item;
  int slot;
} s_ghost_trim;

static void profile_menu_untrim(uint32_t menu) {
  if (s_ghost_trim.menu != menu || !s_ghost_trim.item ||
      mem_r32(menu + 268) != 5)
    return;
  for (int s = 5; s > s_ghost_trim.slot; s--) {
    mem_w32(menu + 88 + 8 * (uint32_t)s, mem_r32(menu + 80 + 8 * (uint32_t)s));
    mem_w32(menu + 92 + 8 * (uint32_t)s, mem_r32(menu + 84 + 8 * (uint32_t)s));
  }
  mem_w32(menu + 88 + 8 * (uint32_t)s_ghost_trim.slot, s_ghost_trim.item);
  mem_w32(menu + 92 + 8 * (uint32_t)s_ghost_trim.slot,
          mem_r32(s_ghost_trim.item + 12));
  for (uint32_t s = 0; s < 6; s++) {
    uint32_t row = mem_r32(menu + 88 + 8 * s);
    if (row)
      mem_w32(row + 80, s);
  }
  mem_w32(menu + 268, 6);
}

void f_0898A7B8_orig(Ctx *c);
void f_0898A7B8(Ctx *c) {
  uint32_t menu = c->r[4];
  profile_menu_untrim(menu);
  f_0898A7B8_orig(c);
  if (!hide_ghost_list_on() || mem_r32(menu + 268) != 6)
    return;
  for (int s = 0; s < 6; s++) {
    uint32_t it = mem_r32(menu + 88 + 8 * (uint32_t)s);
    if (it < 0x08800000u || it >= 0x0A000000u)
      continue;
    if (mem_r32(it + 224) != 0x000C0051u)
      continue;
    s_ghost_trim.menu = menu;
    s_ghost_trim.item = it;
    s_ghost_trim.slot = s;
    for (int k = s; k < 5; k++) {
      mem_w32(menu + 88 + 8 * (uint32_t)k,
              mem_r32(menu + 96 + 8 * (uint32_t)k));
      mem_w32(menu + 92 + 8 * (uint32_t)k,
              mem_r32(menu + 100 + 8 * (uint32_t)k));
    }
    mem_w32(menu + 88 + 40, 0);
    mem_w32(menu + 92 + 40, 0);
    for (uint32_t k = 0; k < 5; k++) {
      uint32_t row = mem_r32(menu + 88 + 8 * k);
      if (row)
        mem_w32(row + 80, k);
    }
    mem_w32(menu + 268, 5);
    mem_w32(it + 84, 0);
    static int said;
    if (!said++)
      fprintf(stderr, "extras: PROFILE sin GHOST LIST (slot %d, %08X)\n", s,
              menu);
    break;
  }
}

// S2.28. Stage structure/spectator culling (f_0894CE3C):
// The game time-slices visibility/LOD updates across 2 frames (even/odd index),
// causing brief 1-frame pop-in of background structures and spectators on
// camera cuts (Story dialogues, Dragunov intro in Pool Party, etc.). Run the
// remaining parity immediately after orig so all groups update every frame.
// TKDR_STAGE_CULL_ALL=0 disables.
void f_0894CDD8(Ctx *c);
void f_0894CB0C(Ctx *c);
void f_0894CE3C_orig(Ctx *c);
void f_0894CE3C(Ctx *c) {
  static int on = -1;
  if (on < 0) {
    const char *e = getenv("TKDR_STAGE_CULL_ALL");
    on = !(e && e[0] == '0');
  }
  f_0894CE3C_orig(c);
  if (!on)
    return;
  uint32_t mgr = 0x09B10948u;
  int32_t count = (int32_t)mem_r32(mgr + 8);
  uint32_t parity =
      mem_r32(mgr + 12) & 1u; // already incremented by orig -> opposite parity
  for (int32_t i = (int32_t)parity; i < count; i += 2) {
    uint32_t grp = mgr + 48u + (uint32_t)i * 56u;
    Ctx sub = *c;
    sub.r[4] = grp;
    f_0894CDD8(&sub);
    int32_t idx = (int32_t)mem_r32(grp + 52);
    if (idx >= 0) {
      sub = *c;
      sub.r[4] = mem_r32(grp + (uint32_t)idx * 4u);
      sub.r[5] = grp;
      f_0894CB0C(&sub);
    }
  }
}

// S2.29. Disable dynamic stage-load culling (f_0894ADCC):
// In the original PSP game, f_0894ADCC checks (SCENE_FLAGS & 1) and always
// writes 1 (no dynamic culling) during 30 fps scenes (intros, win poses, Story
// dialogues). With B9 (60 fps), SCENE_FLAGS & 1 is cleared, so f_0894ADCC
// enabled PSP load-based stage culling (writing state 2) on abrupt camera cuts,
// making stage buildings/trees/spectators vanish for 1-2 frames. Writing 1
// matches the game's own SCENE_FLAGS & 1 branch and prevents stage geometry
// from ever disappearing on camera cuts. TKDR_NO_DYN_CULL=0 restores PSP
// culling.
void f_0894ADCC_orig(Ctx *c);
void f_0894ADCC(Ctx *c) {
  static int on = -1;
  if (on < 0) {
    const char *e = getenv("TKDR_NO_DYN_CULL");
    on = !(e && e[0] == '0');
  }
  if (on) {
    mem_w32(c->r[4], 1);
    return;
  }
  f_0894ADCC_orig(c);
}
