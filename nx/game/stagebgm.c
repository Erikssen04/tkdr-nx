// B13. SOUND OPTIONS row STAGE BGM: ORIGINAL (Tekken 5's stage music, B12) / REDESIGNED (TDR's) / RANDOM (one of the
// two at the start of each stage track, runtime/hle/io.c).
//
// The SOUND OPTIONS screen (constructor f_0898149C, vtable 0x08B32BE0) builds 6 row objects: f_08974144(screen, 0)
// allocates one, f_08980F94 makes the three volume sliders (rows 0..2), f_0898FDFC(item, row) a value selector
// (SUBTITLE, row 3, class vtable 0x08B34264), then DEFAULT and EXIT (rows 4, 5). The row number is item+80, the row
// count screen+268 (f_08991458). The labels come later (f_089817E8, virtual): item+224 the row label, +228 its
// description, +96 + 8 i / +100 + 8 i the label / description of value i, +92 the value count (f_0898FF94 /
// f_0898FFA0); then each row is bound (vtable +40, f_0899090C for the selector) to a setting descriptor
// {vtable, s8, s8 previous, pointer to the s8 value}: the selector reads the value from it, and writes it back with
// f_0880ED68, which stores the byte and calls the descriptor's vtable[1] (the effect; ours is a no-op, f_08804F30).
// Cancel restores the value from item+288 through the same setter.
//
// Here: after the constructor, one more selector at row 4 (DEFAULT and EXIT move to 5 and 6, 7 rows), bound to a byte
// of ours; every frame that byte goes to io_set_stage_bgm() and, when it changes, to stage_bgm.txt (Switch: next to
// the .nro; PC: TKDR_STAGE_BGM_FILE). Without that file the start value is TKDR_STAGE_BGM in config.txt. The texts
// are written over network-mode texts the Switch build never shows (group 0x0A); RANDOM is the game's own (0E:032).
// TKDR_STAGE_BGM_ROW=0 (config.txt) leaves SOUND OPTIONS as it was.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "recomp.h"
#include "p2.h"

uint32_t sysmem_alloc(uint32_t size, int type, uint32_t addr, uint32_t align);
int io_has_t5_bgm(void);
int io_stage_bgm(void);
void io_set_stage_bgm(int mode);
void io_set_stage_bgm_override(int mode);
void f_0898149C_orig(Ctx *c);
void f_089817E8_orig(Ctx *c);
void f_08974144(Ctx *c);
void f_0898FDFC(Ctx *c);
void f_0899090C(Ctx *c);

#define SELECTOR_VT 0x08B34264u  // SUBTITLE's class
#define SUBTITLE_DESC 0x09B77B94u
#define NOOP_FN 0x08804F30u
#define ROW 4u

// row values (game order) <-> io.c modes (0 REDESIGNED [default], 1 ORIGINAL, 2 RANDOM)
static const int k_mode_of_value[3] = {0, 1, 2};
static int value_of_mode(int m) { return (m >= 0 && m <= 2) ? m : 0; }

static uint32_t s_mem;  // descriptor (16 bytes), its vtable copy (16), the value byte (+32); 1: failed
static uint32_t s_item, s_item_id, s_screen;
static int s_last = -1;

static int row_on(void) {
    static int on = -1;
    if (on < 0) {
        // G22: STAGE BGM row hidden by default in SOUND OPTIONS (TDR stages play TDR BGM, T5 stages play T5 BGM).
        // Set TKDR_STAGE_BGM_ROW=1 in config.txt to restore the manual selector.
        const char *e = getenv("TKDR_STAGE_BGM_ROW");
        on = (e && e[0] == '1') && io_has_t5_bgm();
    }
    return on;
}

static const char *file_path(void) {
    const char *e = getenv("TKDR_STAGE_BGM_FILE");
    return e && *e ? e : "stage_bgm.txt";
}

static void load_saved(void) {
    static int done;
    if (done++) return;
    if (!io_has_t5_bgm()) return;
    FILE *f = fopen(file_path(), "r");
    if (!f) return;
    char b[32] = {0};
    if (fgets(b, sizeof b, f)) {
        int m = (b[0] == 'O' || b[0] == 'o') ? 1 : (b[0] == 'R' && b[1] == 'A') || (b[0] == 'r' && b[1] == 'a') ? 2 : 0;
        io_set_stage_bgm(m);
        fprintf(stderr, "musica: STAGE BGM guardado: %s", b);
    }
    fclose(f);
}

static void save(int m) {
    FILE *f = fopen(file_path(), "w");
    if (!f) {
        fprintf(stderr, "musica: no se puede escribir %s\n", file_path());
        return;
    }
    fputs(m == 1 ? "ORIGINAL\n" : m == 2 ? "RANDOM\n" : "REDESIGNED\n", f);
    fclose(f);
}

// text record grp:id (u16 id, u16 group, EF BF B4 xx, string) -> our string (shorter than the original). xx is the
// style: 2 for row and value labels (as the game's), 0 for descriptions.
static void put_text(uint32_t key, int style, const char *orig, const char *mine) {
    for (uint32_t a = 0x08F00000u; a < 0x09100000u; a += 4) {
        if (mem_r32(a) != key || mem_r8(a + 4) != 0xEF || mem_r8(a + 5) != 0xBF || mem_r8(a + 6) != 0xB4) continue;
        char *s = (char *)host(a + 8);
        mem_w8(a + 7, (uint8_t)style);
        if (!strcmp(s, mine)) return;
        if (strncmp(s, orig, strlen(orig)) || strlen(s) < strlen(mine)) {
            fprintf(stderr, "musica: texto %08X inesperado\n", key);
            return;
        }
        memcpy(s, mine, strlen(mine) + 1);
        return;
    }
    fprintf(stderr, "musica: texto %08X no encontrado\n", key);
}

static void texts(void) {
    put_text(0x000A042Au, 2, "Quit Network Battle?", "STAGE BGM");
    put_text(0x000A0463u, 2, "Set the WLAN switch to ON.", "ORIGINAL");
    put_text(0x000A0460u, 2, "Preparing Network Battle...", "REDESIGNED");
    put_text(0x000A03EDu, 0, "Connect to a network", "Select the music of the stages.");
    put_text(0x000A03E8u, 0, "Battle against other players", "Stage music is set to [original] (Tekken 5).");
    put_text(0x000A03ECu, 0, "Trade Ghost and Ranking", "Stage music is set to [redesigned] (Dark Resurrection).");
    put_text(0x000A03EAu, 0, "Trade data with other players", "Stage music is set to [random] (chosen for each stage).");
}

static int item_ok(void) { return s_item && mem_r32(s_item + 12) == s_item_id && mem_r32(s_item) == SELECTOR_VT; }

// The screen's rows are handles {pointer, id} at +88 + 8 k (12 slots up to +183): its layout pass (f_089921EC, x/y at
// item +272/+268) and the cursor go through them. Ours goes to slot 4, DEFAULT and EXIT to 5 and 6 (on: 1); the label
// pass f_089817E8 finds DEFAULT and EXIT at +120 / +128, so while it runs they are put back (on: 0).
static uint32_t s_dflt[2], s_exit[2];

static void rows_shift(int on) {
    const uint32_t *r4 = on ? (const uint32_t[]){s_item, s_item_id} : s_dflt, *r5 = on ? s_dflt : s_exit;
    mem_w32(s_screen + 120, r4[0]), mem_w32(s_screen + 124, r4[1]);
    mem_w32(s_screen + 128, r5[0]), mem_w32(s_screen + 132, r5[1]);
    mem_w32(s_screen + 136, on ? s_exit[0] : 0), mem_w32(s_screen + 140, on ? s_exit[1] : 0);
}

void f_0898149C(Ctx *c) {
    uint32_t screen = c->r[4];
    f_0898149C_orig(c);
    s_item = 0;
    if (!row_on() || s_mem == 1) return;
    uint32_t dflt = mem_r32(screen + 120), exit_ = mem_r32(screen + 128);
    if (mem_r32(screen + 268) != 6 || !dflt || !exit_ || mem_r32(dflt + 80) != 4 || mem_r32(exit_ + 80) != 5) {
        fprintf(stderr, "musica: SOUND OPTIONS inesperado: sin fila STAGE BGM\n");
        return;
    }
    if (!s_mem) {
        if (!(s_mem = sysmem_alloc(64, 1, 0, 0x10))) {
            s_mem = 1;
            return;
        }
        uint32_t vt = mem_r32(SUBTITLE_DESC);
        for (uint32_t k = 0; k < 4; k++) mem_w32(s_mem + 16 + 4 * k, mem_r32(vt + 4 * k));
        mem_w32(s_mem + 20, NOOP_FN);  // vtable[1]: the effect of a change
        mem_w32(s_mem, s_mem + 16);
        mem_w32(s_mem + 4, 0);
        mem_w32(s_mem + 8, s_mem + 32);
    }
    load_saved();
    mem_w8(s_mem + 32, (uint8_t)value_of_mode(io_stage_bgm()));
    s_last = mem_r8(s_mem + 32);
    Ctx save = *c;
    c->r[4] = screen;
    c->r[5] = 0;
    f_08974144(c);
    uint32_t item = c->r[2];
    if (item) {
        c->r[4] = item;
        c->r[5] = ROW;
        f_0898FDFC(c);
        mem_w32(item, SELECTOR_VT);
        for (uint32_t k = 0; k < 3; k++)  // input setup (f_08991460 at the end of the constructor: vt +44)
            mem_w32(item + 252 + 4 * k, mem_r32(screen + 272 + 4 * k));
        mem_w32(dflt + 80, 5);
        mem_w32(exit_ + 80, 6);
        mem_w32(screen + 268, 7);
        s_item = item;
        s_item_id = mem_r32(item + 12);
        s_screen = screen;
        s_dflt[0] = dflt, s_dflt[1] = mem_r32(screen + 124);
        s_exit[0] = exit_, s_exit[1] = mem_r32(screen + 132);
        rows_shift(1);
    }
    *c = save;
    fprintf(stderr, "musica: SOUND OPTIONS con fila STAGE BGM (%08X)\n", item);
}

void f_089817E8(Ctx *c) {
    uint32_t screen = c->r[4];
    int ours = screen == s_screen && item_ok() && mem_r32(screen + 120) == s_item;
    if (ours) rows_shift(0);
    f_089817E8_orig(c);
    if (!ours) return;
    rows_shift(1);
    texts();
    mem_w32(s_item + 224, 0x000A042Au);
    mem_w32(s_item + 228, 0x000A03EDu);
    static const uint32_t lab[3] = {0x000A0460u, 0x000A0463u, 0x000E0032u};
    static const uint32_t desc[3] = {0x000A03ECu, 0x000A03E8u, 0x000A03EAu};
    for (uint32_t i = 0; i < 3; i++) {
        mem_w32(s_item + 96 + 8 * i, lab[i]);
        mem_w32(s_item + 100 + 8 * i, desc[i]);
    }
    mem_w32(s_item + 92, 3);
    Ctx save = *c;
    c->r[4] = s_item;
    c->r[5] = s_mem;
    f_0899090C(c);  // bind (vtable +40)
    *c = save;
}

static int s_music_active = 0;  // frames left before THEATER -> MUSIC counts as closed (override back to -1)

// every frame (p2.c)
void stagebgm_frame(void) {
    load_saved();  // once, before any stage music
    if (s_music_active > 0) {
        if (--s_music_active == 0) io_set_stage_bgm_override(-1);
    }
    if (s_mem <= 1) return;
    int v = mem_r8(s_mem + 32);
    if (v == s_last || v > 2) return;
    s_last = v;
    io_set_stage_bgm(k_mode_of_value[v]);
    save(k_mode_of_value[v]);
}

// G32: THEATER -> MUSIC lists the 15 T5 stage tracks after the TDR ones (one list, no Triangle swap).
// The screen (f_088EE314, every frame) keeps its track count in s2 (27, or 28 with mode 30 unlocked:
// f_089C8064(30)), the cursor at 0x08C38A58 and the scroll at 0x08C38A68 (11 rows). Its rows, the LED marquee
// (f_088EDC08) and Play read the track table 0x08AE51F0 (29 entries of 8 bytes: BGM id, name key) at
// 0x08AE51F0 + 8 * f_088EDA38(list index); those are the only three readers of the table.
// Here: f_0893FF9C, the first call after the count is set (0x088EE3E8), adds 15 to s2; f_088EDA38, called from
// those three places with an index past the TDR tracks, returns an index that lands in a table of ours (same BGM
// id as the TDR track, T5 name). Play sets the io.c override: T5 for our rows, TDR for the game's; leaving the
// screen puts it back to -1, so the music of the rest of the game is not changed. TKDR_MUSIC_SWAP=0 or no
// music/t5: nothing of this runs.
#define MUSIC_TABLE 0x08AE51F0u
#define MUSIC_RA_COUNT 0x088EE3E8u  // f_0893FF9C in f_088EE314, right after the count
#define MUSIC_RA_LED 0x088EDC2Cu    // f_088EDA38 in f_088EDC08
#define MUSIC_RA_ROW 0x088EE638u    // f_088EDA38 in the row loop of f_088EE314
#define MUSIC_RA_PLAY 0x088EE6C4u   // f_088EDA38 before f_0895B9E0 (play)
#define MUSIC_T5_COUNT 15

void f_0893FF9C_orig(Ctx *c);
void f_088EDA38_orig(Ctx *c);

static const struct {
    uint8_t idx;  // entry of the game's table with the same BGM id
    const char *t5_name;
} k_music_t5[MUSIC_T5_COUNT] = {
    { 0, "Dragon's Nest -To those who go"},
    { 1, "Red Hot Fist"},
    { 2, "Formless Like Water"},
    { 3, "Unforgiven"},
    { 4, "Crimson Sunset"},
    { 5, "Moonlit Wilderness"},
    { 6, "Gold Rush"},
    { 7, "Massive Stunner"},
    { 8, "Antares"},
    { 9, "Streets"},
    {10, "Frozen Paradise"},
    {11, "Ka-En-No-Mai"},
    {12, "Orbital Move"},
    {13, "Poolside"},
    {19, "The Finalizer"},
};

static uint32_t s_t5_keys[MUSIC_T5_COUNT], s_t5_addrs[MUSIC_T5_COUNT];
static uint32_t s_t5_tab;  // our table (MUSIC_T5_COUNT entries of 8 bytes); 1: failed
static int s_list_tdr;     // TDR tracks in the list this visit (27 or 28); 0: list not extended

static int music_list_on(void) {
    static int on = -1;
    if (on < 0) {
        const char *e = getenv("TKDR_MUSIC_SWAP");
        on = !(e && e[0] == '0') && io_has_t5_bgm();
    }
    return on;
}

int extras_text_key_used(uint32_t key);

static int key_reserved(uint32_t key, int n_claimed) {
    static const uint32_t k_res[] = {
        0x000A042Au, 0x000A0463u, 0x000A0460u, 0x000A03EDu, 0x000A03E8u,
        0x000A03ECu, 0x000A03EAu, 0x000B0018u, 0x000B0031u,
    };
    for (unsigned i = 0; i < sizeof k_res / sizeof k_res[0]; i++)
        if (key == k_res[i]) return 1;
    if (extras_text_key_used(key)) return 1;
    for (int i = 0; i < n_claimed; i++)
        if (key == s_t5_keys[i]) return 1;
    return 0;
}

static uint32_t claim_text_record(const char *mine, int n_claimed, uint32_t *out_addr) {
    size_t need = strlen(mine);
    for (uint32_t a = 0x08F00000u; a < 0x09100000u; a += 4) {
        uint32_t key = mem_r32(a), grp = key >> 16;
        if (grp != 0x000Au && grp != 0x000Bu) continue;
        if (mem_r8(a + 4) != 0xEF || mem_r8(a + 5) != 0xBF || mem_r8(a + 6) != 0xB4) continue;
        if (key_reserved(key, n_claimed)) continue;
        char *s = (char *)host(a + 8);
        if (strlen(s) < need) continue;
        mem_w8(a + 7, 2);
        memcpy(s, mine, need + 1);
        *out_addr = a;
        return key;
    }
    return 0;
}

// the 15 names (text records taken over) and our table; 1 when ready
static int music_t5_init(void) {
    if (s_t5_tab == 1) return 0;
    int ok = s_t5_tab != 0;
    for (int i = 0; ok && i < MUSIC_T5_COUNT; i++)
        ok = s_t5_keys[i] && mem_r32(s_t5_addrs[i]) == s_t5_keys[i] &&
             !strcmp((const char *)host(s_t5_addrs[i] + 8), k_music_t5[i].t5_name);
    if (ok) return 1;
    if (!s_t5_tab && !(s_t5_tab = sysmem_alloc(8 * MUSIC_T5_COUNT, 1, 0, 0x10))) {
        s_t5_tab = 1;
        fprintf(stderr, "musica: THEATER MUSIC sin memoria: lista sin pistas T5\n");
        return 0;
    }
    int n = 0;
    for (int i = 0; i < MUSIC_T5_COUNT; i++) {
        s_t5_keys[i] = claim_text_record(k_music_t5[i].t5_name, i, &s_t5_addrs[i]);
        n += s_t5_keys[i] != 0;
        mem_w32(s_t5_tab + 8u * i, mem_r32(MUSIC_TABLE + 8u * k_music_t5[i].idx));
        mem_w32(s_t5_tab + 8u * i + 4, s_t5_keys[i] ? s_t5_keys[i] : mem_r32(MUSIC_TABLE + 8u * k_music_t5[i].idx + 4));
    }
    fprintf(stderr, "[MUSICA] THEATER MUSIC: tabla T5 en %08X, nombres %d/%d\n", s_t5_tab, n, MUSIC_T5_COUNT);
    return 1;
}

void f_0893FF9C(Ctx *c) {
    uint32_t ra = c->r[31];
    f_0893FF9C_orig(c);
    if (ra != MUSIC_RA_COUNT || !music_list_on() || !music_t5_init()) return;
    int tdr = (int)c->r[18];
    if (tdr != s_list_tdr) fprintf(stderr, "[MUSICA] THEATER MUSIC: %d TDR + %d T5\n", tdr, MUSIC_T5_COUNT);
    s_list_tdr = tdr;
    c->r[18] = (uint32_t)(tdr + MUSIC_T5_COUNT);
    s_music_active = 4;
}

void f_088EDA38(Ctx *c) {
    uint32_t ra = c->r[31];
    int i = (int)c->r[4];
    if (ra != MUSIC_RA_LED && ra != MUSIC_RA_ROW && ra != MUSIC_RA_PLAY) {
        f_088EDA38_orig(c);
        return;
    }
    int t5 = s_list_tdr > 0 && i >= s_list_tdr && i < s_list_tdr + MUSIC_T5_COUNT && music_t5_init();
    if (!t5) {
        f_088EDA38_orig(c);
    } else {  // 0x08AE51F0 + 8 * r2 = our entry (32-bit wrap)
        int32_t d = (int32_t)(s_t5_tab - MUSIC_TABLE);
        c->r[2] = (uint32_t)(d / 8 + (i - s_list_tdr));
    }
    if (ra == MUSIC_RA_PLAY && s_list_tdr > 0) {
        io_set_stage_bgm_override(t5);
        s_music_active = 4;
        uint32_t e = MUSIC_TABLE + 8u * c->r[2];
        fprintf(stderr, "[MUSICA] play fila %d -> %s id=%u clave=%08X\n", i, t5 ? "T5" : "TDR", mem_r32(e),
                mem_r32(e + 4));
    }
}
