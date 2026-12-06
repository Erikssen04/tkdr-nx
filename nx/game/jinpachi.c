// Bloque 2 (S2.21 + S2.22): Jinpachi Mishima T5DR (PS3) rebalance + native
// Command List.
//
// Hooked on f_08910D18(fighter, ?, motbin, ...), which relocates a fighter's
// motbin upon loading a match.
// - S2.21 (TKDR_JIN_T5DR=0 disables): applies T5DR PS3 damage values, command
// remappings, and hit-level fix
//   (Elkeid Mid->High) in every mode EXCEPT Story Mode (mode == 2) and EXCEPT
//   when CPU Jinpachi fights in Final Stage / Inferno (stage == 35).
// - S2.22 (TKDR_JIN_COMLIST=0 disables): injects a native UTF-16LE Command List
// (motbin + 536 / +540) with
//   T5DR move names and official Tekken button/direction icons
//   (0xE000..0xE023), visible in Pause COMMAND LIST and Practice Mode.
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#include "recomp.h"

uint32_t sysmem_alloc(uint32_t size, int type, uint32_t addr, uint32_t align);
int io_tkp1_read_file_slice(uint32_t file_idx, uint32_t offset, void *dst,
                            uint32_t size, uint32_t *out_total_size);
int t5char_side_on(int side);
void t5char_submit_skel(int side, const float *rows3x4, const uint8_t *valid,
                        int n_bones);

#define G_MODE 0x08B7519Cu
#define G_STAGE 0x08B756D4u
#define FIGHTERS 0x08B75730u
#define JIN_CHAR 34u
#define F_CPU 0x1C0u

static int jin_neckbreaker_on(void) {
  static int on = -1;
  if (on < 0) {
    const char *e = getenv("TKDR_JIN_NECKBREAKER");
    on = !(e && e[0] == '0');
  }
  return on;
}

static int jin_t5dr_on(void) {
  static int on = -1;
  if (on < 0) {
    const char *e = getenv("TKDR_JIN_T5DR");
    on = !(e && e[0] == '0');
  }
  return on;
}

static int jin_comlist_on(void) {
  static int on = -1;
  if (on < 0) {
    const char *e = getenv("TKDR_JIN_COMLIST");
    on = !(e && e[0] == '0');
  }
  return on;
}

static int jin_inner_on(void) {
  static int on = -1;
  if (on < 0) {
    // G30: on by default (user, G29: keep it); TKDR_JIN_INNER=0 removes it
    const char *e = getenv("TKDR_JIN_INNER");
    on = !(e && e[0] == '0');
  }
  return on;
}

static int jin_inferno_on(void) {
  static int on = -1;
  if (on < 0) {
    const char *e = getenv("TKDR_JIN_INFERNO");
    on = !(e && e[0] == '0');
  }
  return on;
}

static int is_cpu_jinpachi_in_inferno(uint32_t fighter) {
  // G22: Keep original PSP boss moveset ONLY for the CPU Final Boss in Story
  // Battle (mode 2) or Time Attack (non-selectable tournament modes) on Inferno
  // (stage 35). Human players (F_CPU == 0) and CPU opponents in VS CPU / VS
  // BATTLE (41), Team Battle (4), Practice (13..19) and Arcade (0) ALWAYS use
  // the T5DR PS3 rebalanced moveset — even on Inferno.
  if (mem_r32(G_STAGE) != 35u)
    return 0;
  if (mem_r8(fighter + F_CPU) == 0)
    return 0;
  uint32_t mode = mem_r32(G_MODE);
  if (mode == 41u || mode == 4u || mode == 0u || (mode >= 13u && mode <= 19u))
    return 0;
  return 1;
}

// ---------------------------------------------------------------- G9: Neck
// Breaker (1+3 / f+1+3) from Heihachi Loads Heihachi's motbin (TKPDATA1.BIN
// file 1811, LZSS) and anim pack (file 1812, item 0) directly from the user's
// ISO once, extracts guri_n / guri_y / Esc_guri_n / Esc_guri_y (mv[894..897]) +
// their 4 animations + extra_props, appends them + a cloned ThrmvCMD_00
// (mv[884]) to playable Jinpachi's moves table (880 -> 885), routes 1+3/f+1+3
// (cn[2630]/cn[2637]) to Neck Breaker (mv[880]), and keeps Condemned Effigy
// exclusively on f,f+1+2 (cn[1541]->mv[884]).
#define HEI_MOTBIN_FILE 1811u
#define HEI_ANIM_FILE 1812u
#define HEI_NB_MV0 894u // guri_n, guri_y, Esc_guri_n, Esc_guri_y

static uint32_t rd32_le(const uint8_t *p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8) | ((uint32_t)p[2] << 16) |
         ((uint32_t)p[3] << 24);
}
static uint16_t rd16_le(const uint8_t *p) {
  return (uint16_t)p[0] | ((uint16_t)p[1] << 8);
}

static size_t tk_lzss_decompress(const uint8_t *src, size_t src_sz,
                                 uint8_t *dst, size_t dst_cap) {
  size_t i = 0, o = 0;
  while (i < src_sz) {
    uint32_t ctrl = src[i++];
    if (ctrl == 0u)
      break;
    while (ctrl >= 2u) {
      if (ctrl & 1u) {
        if (i >= src_sz || o >= dst_cap)
          return 0;
        dst[o++] = src[i++];
      } else {
        if (i + 1u >= src_sz)
          return 0;
        uint32_t v = ((uint32_t)src[i] << 8) | (uint32_t)src[i + 1u];
        i += 2u;
        uint32_t dist = v & 0x7FFu;
        if (dist == 0u)
          dist = 2048u;
        uint32_t len = (v >> 11) & 0x1Fu;
        if (len == 0u)
          len = 32u;
        if (dist > o || o + len > dst_cap)
          return 0;
        for (uint32_t k = 0; k < len; k++) {
          dst[o] = dst[o - dist];
          o++;
        }
      }
      ctrl >>= 1;
    }
  }
  return o;
}

static int s_nb_state;             // 0=uninit, 1=ready, -1=failed
static uint8_t s_nb_hei_mv[4][76]; // raw Heihachi mv[894..897]
static uint32_t s_nb_dmg = 35u;
static uint32_t
    s_nb_anim_ptrs[4];           // PSP RAM ptrs to sahe_guri_n/y, nahe_nuke_f/y
static uint32_t s_nb_ep_ptrs[4]; // PSP RAM ptrs to extra_props
static uint32_t s_nb_name_ptrs[4]; // PSP RAM ptrs to move name strings
static uint32_t
    s_nb_req_6a; // PSP RAM ptr to {0x0000006A, 0x0000014A} (break with 1)

static struct {
  uint32_t mb;
  uint32_t buf;
} s_nb_dyn[2];
static uint32_t s_nb_dyn_next;

static int load_heihachi_nb_once(void) {
  if (s_nb_state != 0)
    return s_nb_state > 0;
  s_nb_state = -1;

  uint32_t comp_sz = 0;
  if (io_tkp1_read_file_slice(HEI_MOTBIN_FILE, 0, NULL, 0, &comp_sz) != 0 ||
      comp_sz < 10000u || comp_sz > 512u * 1024u) {
    fprintf(stderr, "jinpachi: Neck Breaker: no se pudo consultar file %u\n",
            HEI_MOTBIN_FILE);
    return 0;
  }
  uint8_t *comp = (uint8_t *)malloc(comp_sz);
  uint8_t *hei = (uint8_t *)malloc(512u * 1024u);
  if (!comp || !hei) {
    free(comp);
    free(hei);
    return 0;
  }

  size_t hei_sz = 0;
  if (io_tkp1_read_file_slice(HEI_MOTBIN_FILE, 0, comp, comp_sz, NULL) == 0)
    hei_sz = tk_lzss_decompress(comp, comp_sz, hei, 512u * 1024u);
  free(comp);
  if (hei_sz < 100000u || rd32_le(hei + 484) != 1081u) {
    fprintf(stderr,
            "jinpachi: Neck Breaker: motbin Heihachi invalido (sz=%zu)\n",
            hei_sz);
    free(hei);
    return 0;
  }

  const uint32_t B = 628u;
  uint32_t h_mv_off = B + rd32_le(hei + 480);
  uint32_t h_hc_off = B + rd32_le(hei + 408);
  uint32_t h_ep_off = B + rd32_le(hei + 456);
  uint32_t h_ep_cnt = rd32_le(hei + 460);

  uint32_t anim_idx[4];
  uint32_t ep_off_in_hei[4];
  uint32_t ep_cnt[4];
  uint32_t ep_total_bytes = 0;

  for (uint32_t k = 0; k < 4u; k++) {
    const uint8_t *mv = hei + h_mv_off + (HEI_NB_MV0 + k) * 76u;
    memcpy(s_nb_hei_mv[k], mv, 76u);
    uint32_t af = rd32_le(mv + 8u);
    if ((af & 0x4000u) == 0u) {
      free(hei);
      return 0;
    }
    anim_idx[k] = af & 0x3FFFu;
    uint32_t ep_i = rd32_le(mv + 48u);
    uint32_t cnt = 0;
    if (ep_i < h_ep_cnt) {
      ep_off_in_hei[k] = h_ep_off + ep_i * 8u;
      while (ep_i + cnt < h_ep_cnt && cnt < 64u) {
        const uint8_t *ep = hei + h_ep_off + (ep_i + cnt) * 8u;
        cnt++;
        if (rd16_le(ep) == 0u && rd16_le(ep + 2u) == 0u &&
            rd32_le(ep + 4u) == 0u)
          break;
      }
    } else {
      ep_off_in_hei[k] = 0;
    }
    ep_cnt[k] = cnt;
    ep_total_bytes += cnt * 8u;
  }
  uint32_t h_hc0 = rd32_le(s_nb_hei_mv[0] + 32u);
  if (h_hc0 < rd32_le(hei + 412))
    s_nb_dmg = rd32_le(hei + h_hc_off + h_hc0 * 12u + 4u);

  // Read Heihachi anim pack (file 1812) item 0 header + offset table
  uint8_t pk_hdr[16];
  if (io_tkp1_read_file_slice(HEI_ANIM_FILE, 0, pk_hdr, 16u, NULL) != 0) {
    free(hei);
    return 0;
  }
  uint32_t item0_off = rd32_le(pk_hdr + 4u);
  uint32_t item0_sz = rd32_le(pk_hdr + 8u);

  uint8_t a0_hdr[16];
  if (io_tkp1_read_file_slice(HEI_ANIM_FILE, item0_off, a0_hdr, 16u, NULL) !=
      0) {
    free(hei);
    return 0;
  }
  uint32_t n_anims = rd16_le(a0_hdr + 2u);
  int16_t n_hdr = (int16_t)rd16_le(a0_hdr + 4u);
  uint32_t tbl_off = 6u + (uint32_t)n_hdr * 2u + (((n_hdr & 1) == 0) ? 2u : 0u);
  if (n_anims < 400u || n_anims > 2048u) {
    free(hei);
    return 0;
  }

  uint8_t *tbl_raw = (uint8_t *)malloc(n_anims * 4u);
  if (!tbl_raw) {
    free(hei);
    return 0;
  }
  if (io_tkp1_read_file_slice(HEI_ANIM_FILE, item0_off + tbl_off, tbl_raw,
                              n_anims * 4u, NULL) != 0) {
    free(tbl_raw);
    free(hei);
    return 0;
  }

  uint32_t a_off[4], a_sz[4], anim_total_bytes = 0;
  for (uint32_t k = 0; k < 4u; k++) {
    if (anim_idx[k] >= n_anims) {
      free(tbl_raw);
      free(hei);
      return 0;
    }
    uint32_t o = rd32_le(tbl_raw + anim_idx[k] * 4u);
    uint32_t nxt = item0_sz;
    for (uint32_t j = 0; j < n_anims; j++) {
      uint32_t oj = rd32_le(tbl_raw + j * 4u);
      if (oj > o && oj < nxt)
        nxt = oj;
    }
    if (nxt <= o || nxt - o > 65536u) {
      free(tbl_raw);
      free(hei);
      return 0;
    }
    a_off[k] = o;
    a_sz[k] = nxt - o;
    anim_total_bytes += (a_sz[k] + 15u) & ~15u;
  }
  free(tbl_raw);

  uint32_t static_sz = anim_total_bytes + ep_total_bytes + 256u;
  uint32_t sbuf = sysmem_alloc(static_sz, 1, 0, 16u);
  if (!sbuf) {
    free(hei);
    return 0;
  }
  memset(host(sbuf), 0, static_sz);
  uint32_t cur = sbuf;

  for (uint32_t k = 0; k < 4u; k++) {
    if (io_tkp1_read_file_slice(HEI_ANIM_FILE, item0_off + a_off[k], host(cur),
                                a_sz[k], NULL) != 0) {
      free(hei);
      return 0;
    }
    s_nb_anim_ptrs[k] = cur;
    cur += (a_sz[k] + 15u) & ~15u;
  }
  for (uint32_t k = 0; k < 4u; k++) {
    if (ep_cnt[k] > 0u) {
      memcpy(host(cur), hei + ep_off_in_hei[k], ep_cnt[k] * 8u);
      s_nb_ep_ptrs[k] = cur;
      cur += ep_cnt[k] * 8u;
    } else {
      s_nb_ep_ptrs[k] = 0;
    }
  }
  free(hei);

  static const char *k_nb_names[4] = {"guri_n", "guri_y", "Esc_guri_n",
                                      "Esc_guri_y"};
  for (uint32_t k = 0; k < 4u; k++) {
    size_t len = strlen(k_nb_names[k]) + 1u;
    memcpy(host(cur), k_nb_names[k], len);
    s_nb_name_ptrs[k] = cur;
    cur = (cur + (uint32_t)len + 3u) & ~3u;
  }
  s_nb_req_6a = cur;
  mem_w32(s_nb_req_6a + 0u, 0x0000006Au); // throw break with 1
  mem_w32(s_nb_req_6a + 4u, 0x0000014Au); // req terminator

  s_nb_state = 1;
  fprintf(stderr,
          "jinpachi: Neck Breaker de Heihachi cargado (%u B en %08X, dmg=%u)\n",
          static_sz, sbuf, s_nb_dmg);
  return 1;
}

static void apply_jinpachi_neck_breaker(uint32_t mb, uint32_t mv_base,
                                        uint32_t hc_base, uint32_t reac_base,
                                        uint32_t cn_base, uint32_t cn_cnt) {
  if (!jin_neckbreaker_on() || !load_heihachi_nb_once())
    return;
  if (cn_cnt <= 2637u)
    return;

  // Reuse 5 unreferenced move slots (mv[864..868], unused wDm_*Lite*
  // wall-reaction entries) in-place: avoids allocating a 68 KB copy of the
  // 880-move table in tight PSP user RAM (only 512 B needed).
  enum {
    MV_GURI_N = 864u,
    MV_GURI_Y = 865u,
    MV_ESC_N = 866u,
    MV_ESC_Y = 867u,
    MV_CMD_THR = 868u,
  };
  const uint32_t dyn_sz = 512u;
  uint32_t dbuf = 0;
  for (uint32_t i = 0; i < 2u; i++) {
    if (s_nb_dyn[i].mb == mb && s_nb_dyn[i].buf) {
      dbuf = s_nb_dyn[i].buf;
      break;
    }
  }
  if (!dbuf) {
    uint32_t slot = s_nb_dyn_next++ & 1u;
    if (!s_nb_dyn[slot].buf)
      s_nb_dyn[slot].buf = sysmem_alloc(dyn_sz, 1, 0, 16u);
    if (!s_nb_dyn[slot].buf) {
      fprintf(stderr, "jinpachi: Neck Breaker: sysmem_alloc(%u) fallo\n",
              dyn_sz);
      return;
    }
    s_nb_dyn[slot].mb = mb;
    dbuf = s_nb_dyn[slot].buf;
  }

  uint32_t cur = dbuf;

  // Build reactions for guri_n (864 -> defender 865) and Esc_guri_n (866 ->
  // defender 867) Clone Jinpachi's already-relocated B5_ThrBD_n reac[100] and
  // B5_EscBD_n reac[101] so pushback ptrs stay valid.
  uint32_t reac_guri = cur;
  cur += 80u;
  uint32_t reac_esc = cur;
  cur += 80u;
  memcpy(host(reac_guri), host(reac_base + 100u * 80u), 80u);
  memcpy(host(reac_esc), host(reac_base + 101u * 80u), 80u);
  mem_w16(reac_guri + 52u, MV_GURI_Y);
  mem_w16(reac_esc + 52u, MV_ESC_Y);

  // Build hit_conditions for guri_n (dmg=35) and Esc_guri_n (dmg=0)
  uint32_t hc_guri = cur;
  cur += 12u;
  uint32_t hc_esc = cur;
  cur += 12u;
  mem_w32(hc_guri + 0u, mem_r32(hc_base + 272u * 12u +
                                0u)); // relocated req ptr from B5_ThrBD_n
  mem_w32(hc_guri + 4u, s_nb_dmg);
  mem_w32(hc_guri + 8u, reac_guri);
  mem_w32(hc_esc + 0u, mem_r32(hc_base + 273u * 12u +
                               0u)); // relocated req ptr from B5_EscBD_n
  mem_w32(hc_esc + 4u, 0u);
  mem_w32(hc_esc + 8u, reac_esc);

  // Build cancels for guri_n, guri_y, Esc_guri_n, Esc_guri_y, and ThrmvCMD_00
  // (f,f+1+2)
  uint32_t cn_guri_n = cur;
  cur += 24u;
  uint32_t cn_guri_y = cur;
  cur += 48u;
  uint32_t cn_esc_n = cur;
  cur += 24u;
  uint32_t cn_esc_y = cur;
  cur += 24u;
  uint32_t cn_cmd_th = cur;
  cur += 48u;

  memcpy(host(cn_guri_n), host(cn_base + 3086u * 24u),
         24u); // B5_ThrBD_n terminator (0x8000 -> GRP_8001)

  // guri_y: escape with 1 (frames 1..15) -> Esc_guri_n (866), then terminator
  // GRP_8004
  memcpy(host(cn_guri_y), host(cn_base + 3087u * 24u),
         24u); // B5_ThrBD_y escape cancel (relocated ce & flags)
  mem_w32(cn_guri_y + 4u, s_nb_req_6a);
  mem_w32(cn_guri_y + 8u, MV_ESC_N);
  memcpy(host(cn_guri_y + 24u), host(cn_base + 3088u * 24u), 24u);
  mem_w32(cn_guri_y + 24u + 8u, 0x8004u);

  memcpy(host(cn_esc_n), host(cn_base + 3084u * 24u),
         24u); // B5_EscCMD00_n terminator
  mem_w16(cn_esc_n + 16u, 0u);
  mem_w16(cn_esc_n + 18u, 0u);
  mem_w16(cn_esc_n + 20u, 66u);
  memcpy(host(cn_esc_y), host(cn_base + 3085u * 24u),
         24u); // B5_EscCMD00_y terminator

  // ThrmvCMD_00 (mv[868]) cancels: copy original cn[2630] (dst=675 Condemned
  // Effigy) + cn[2631] (terminator)
  memcpy(host(cn_cmd_th), host(cn_base + 2630u * 24u), 24u);
  memcpy(host(cn_cmd_th + 24u), host(cn_base + 2631u * 24u), 24u);

  // Populate mv[864..867] in-place
  const uint32_t cn_ptrs[4] = {cn_guri_n, cn_guri_y, cn_esc_n, cn_esc_y};
  const uint32_t hc_ptrs[4] = {hc_guri, hc_base, hc_esc, hc_base};
  for (uint32_t k = 0; k < 4u; k++) {
    uint32_t m = mv_base + (MV_GURI_N + k) * 76u;
    memcpy(host(m), s_nb_hei_mv[k], 76u);
    mem_w32(m + 0u, s_nb_name_ptrs[k]);
    mem_w32(m + 4u, s_nb_name_ptrs[k]);
    mem_w32(m + 8u, s_nb_anim_ptrs[k]);
    mem_w32(m + 20u, cn_ptrs[k]);
    mem_w32(m + 32u, hc_ptrs[k]);
    mem_w16(m + 36u, mem_r16(s_nb_anim_ptrs[k]));
    mem_w32(m + 44u, 0u); // no Heihachi voiceclip
    mem_w32(m + 48u, s_nb_ep_ptrs[k]);
    mem_w32(m + 52u, 0u);
    mem_w32(m + 56u, 0u);
  }

  // Populate mv[868] = ThrmvCMD_00 (clone of Jinpachi's relocated mv[500]
  // ThrmvLB2_00, dedicated to f,f+1+2)
  uint32_t m_cmd = mv_base + MV_CMD_THR * 76u;
  memcpy(host(m_cmd), host(mv_base + 500u * 76u), 76u);
  mem_w32(m_cmd + 20u, cn_cmd_th);

  // Route 1+3 (cn[2630]) and f+1+3 (cn[2637]) to Neck Breaker (864), and
  // f,f+1+2 (cn[1541]) to ThrmvCMD_00 (868)
  if (mem_r32(cn_base + 2630u * 24u + 8u) == 675u)
    mem_w32(cn_base + 2630u * 24u + 8u, MV_GURI_N);
  if (mem_r32(cn_base + 2637u * 24u + 8u) == 675u)
    mem_w32(cn_base + 2637u * 24u + 8u, MV_GURI_N);
  if (mem_r32(cn_base + 1541u * 24u + 8u) == 500u)
    mem_w32(cn_base + 1541u * 24u + 8u, MV_CMD_THR);

  fprintf(stderr,
          "jinpachi: Neck Breaker (1+3/f+1+3 -> mv[%u]) y Condemned Effigy "
          "(f,f+1+2 -> mv[%u]) activos\n",
          MV_GURI_N, MV_CMD_THR);
}

// ---------------------------------------------------------------- G29
// Commands the user found broken in G28 (Command List positions 42 and 48).
// Group cancels (mb+440, 24 B: +0 cmd, +4 req list, +8 dst move) are a table
// shared by every character: an entry whose req is 0x00NN008F only applies to
// character NN (Jinpachi, 34 = 0x22, never appears), and a group ends with cmd
// 0x8006. Commands: 0x20000000 | buttons << 16 (1=1 2=2 3=4 4=8) | numpad
// direction bit (d=0x4, n=0x20, f=0x40, b=0x10).
static int jin_env_on(const char *name, int def) {
  const char *e = getenv(name);
  return e ? e[0] == '1' : def;
}

static struct {
  uint32_t mb, buf;
} s_g29_dyn[2];
static uint32_t s_g29_dyn_next;

static void apply_jinpachi_g29(uint32_t mb) {
  uint32_t req_base = mem_r32(mb + 400);
  uint32_t cn_base = mem_r32(mb + 432), cn_cnt = mem_r32(mb + 436);
  uint32_t gc_base = mem_r32(mb + 440), gc_cnt = mem_r32(mb + 444);
  uint32_t mv_base = mem_r32(mb + 480);
  if (cn_cnt <= 3387u || mem_r32(cn_base + 2625u * 24u + 8u) != 506u ||
      mem_r32(cn_base + 3387u * 24u + 8u) != 458u)
    return;

  // Foot Launch (T5DR: crouching opponent, d+1+3 or d+2+4). TDR has the throw
  // (ThrmvLOW_00, mv[506] -> tomo_n) but only reaches it from a plain 1+3 that
  // finds a crouching opponent (cn[2625], frames 1..8 of ThrmvLB2_00): d+1+3
  // had no entry and came out as d+1. In every group, the first d+1+3 and the
  // first d+2+4 entry of another character (req 0x0003008F) becomes Jinpachi's
  // d+1+3 / d+2+4 -> mv[506]. G30 (user, G29): the attempt must come out
  // always, not only against a crouching opponent, so the entry has no
  // requirement; mv[506] itself only goes on to tomo_n when the throw connects
  // (cn[2665], req 0x09E80006). TKDR_JIN_FOOTLAUNCH_REQ=1 = G29 (cn[2625]'s
  // requirement list: crouching opponent in range, otherwise d+1 / d+2).
  int n_foot = 0;
  if (jin_env_on("TKDR_JIN_FOOTLAUNCH", 1)) {
    uint32_t req_low = jin_env_on("TKDR_JIN_FOOTLAUNCH_REQ", 0)
                           ? mem_r32(cn_base + 2625u * 24u + 4u)
                           : req_base;
    int done13 = 0, done24 = 0;
    for (uint32_t i = 0; i < gc_cnt; i++) {
      uint32_t c = gc_base + i * 24u;
      uint32_t cmd = mem_r32(c), req = mem_r32(c + 4u);
      if (cmd == 0x8006u) {
        done13 = done24 = 0;
        continue;
      }
      if (req < 0x08800000u || req >= 0x0A000000u || mem_r32(req) != 0x0003008Fu)
        continue;
      if ((cmd == 0x20050004u && !done13) || (cmd == 0x200A0004u && !done24)) {
        mem_w32(c + 4u, req_low);
        mem_w32(c + 8u, 506u);
        if (cmd == 0x20050004u)
          done13 = 1;
        else
          done24 = 1;
        n_foot++;
      }
    }
  }

  // G30 (user, G29): plain 3 must be the kick TDR has on f+3 (B5_lk00F,
  // mv[386]); TDR's 3 (B5_lk00, mv[355], Kendatsu Kick) stays on while rising.
  // Standing 3 lives in the group cancels (n+3 0x20040020, any+3 0x20040000,
  // turn 0x200403F0, all generic, req[0] = 0); f+3 keeps mv[386]. The
  // crouch-release group (cr2st) has while-rising 3 -> B5_s_tlk00 (mv[440])
  // first and a later 3 -> mv[355]: from a 3 -> mv[440] on, the rest of that
  // group is left alone, and so are the get-up cancels (cn, sOKI_*).
  // TKDR_JIN_K3=0 keeps TDR's 3.
  int n_k3 = 0;
  if (jin_env_on("TKDR_JIN_K3", 1) &&
      !strcmp((const char *)host(mem_r32(mv_base + 355u * 76u)), "B5_lk00") &&
      !strcmp((const char *)host(mem_r32(mv_base + 386u * 76u)), "B5_lk00F")) {
    int rising = 0;
    for (uint32_t i = 0; i < gc_cnt; i++) {
      uint32_t c = gc_base + i * 24u;
      uint32_t cmd = mem_r32(c), req = mem_r32(c + 4u), dst = mem_r32(c + 8u);
      if (cmd == 0x8006u) {
        rising = 0;
        continue;
      }
      if (cmd == 0x20040000u && dst == 440u)
        rising = 1;
      if (rising || dst != 355u ||
          (cmd != 0x20040020u && cmd != 0x20040000u && cmd != 0x200403F0u))
        continue;
      if (req < 0x08800000u || req >= 0x0A000000u || mem_r32(req) != 0u)
        continue;
      mem_w32(c + 8u, 386u);
      n_k3++;
    }
  }

  // Neck Breaker on f+1+3 (user, G28: 1+3 works, f+1+3 does nothing). f+1+3
  // is ThrmvLB2_00F (mv[501]), the throw with a step forward: its front throws
  // connect on frames 15..17 (cn[2633] / cn[2634]), but the inherited cancel
  // to Neck Breaker (cn[2637], once Condemned Effigy) kept 1+3's 12..14, when
  // the step has not reached the opponent yet, so it always whiffed.
  int nb_fix = 0;
  if (jin_env_on("TKDR_JIN_NB_F13", 1) && mem_r32(cn_base + 2637u * 24u + 8u) == 864u &&
      mem_r32(cn_base + 2633u * 24u + 8u) == 689u) {
    mem_w16(cn_base + 2637u * 24u + 16u, mem_r16(cn_base + 2633u * 24u + 16u));
    mem_w16(cn_base + 2637u * 24u + 18u, mem_r16(cn_base + 2633u * 24u + 18u));
    mem_w16(cn_base + 2637u * 24u + 20u, mem_r16(cn_base + 2633u * 24u + 20u));
    nb_fix = 1;
  }

  // Sanjiva Naga (T5DR: on the back, 1+2). TDR has no move or animation for
  // it (all 292 animations of Jinpachi's pack are used by other moves), so the
  // lying face-up idles (dwKAM_00U mv[35], dwKAM_FFU mv[38]) get a 1+2 cancel
  // to Enma's Fury (B5_fire00, mv[458]) as the first entry of a copy of their
  // cancel list. TKDR_JIN_SANJIVA=0 disables it.
  int n_san = 0;
  if (jin_env_on("TKDR_JIN_SANJIVA", 1)) {
    static const uint32_t k_lying[2] = {35u, 38u};
    uint32_t len[2], total = 0;
    for (int k = 0; k < 2; k++) {
      uint32_t l = mem_r32(mv_base + k_lying[k] * 76u + 20u);
      len[k] = 0;
      if (l < cn_base || l >= cn_base + cn_cnt * 24u)
        continue;
      while (len[k] < 128u && mem_r32(l + len[k] * 24u) != 0x8000u)
        len[k]++;
      len[k]++;  // the terminator
      total += (len[k] + 1u) * 24u;
    }
    uint32_t buf = 0;
    for (uint32_t i = 0; i < 2u; i++)
      if (s_g29_dyn[i].mb == mb && s_g29_dyn[i].buf)
        buf = s_g29_dyn[i].buf;
    if (!buf && total && total <= 8192u) {
      uint32_t slot = s_g29_dyn_next++ & 1u;
      if (!s_g29_dyn[slot].buf)
        s_g29_dyn[slot].buf = sysmem_alloc(8192u, 1, 0, 16u);
      s_g29_dyn[slot].mb = mb;
      buf = s_g29_dyn[slot].buf;
    }
    uint32_t cur = buf;
    for (int k = 0; buf && k < 2; k++) {
      uint32_t m = mv_base + k_lying[k] * 76u;
      uint32_t l = mem_r32(m + 20u);
      if (!len[k] || len[k] > 128u)
        continue;
      // the new first entry: a copy of Supercharger's 1+2 -> Enma's Fury
      // (cn[3387], input cancel, opt 0x50), from frame 1 of the idle
      memcpy(host(cur), host(cn_base + 3387u * 24u), 24u);
      mem_w32(cur + 4u, req_base);  // req[0]: no requirement
      mem_w16(cur + 16u, 1u);
      mem_w16(cur + 18u, 255u);
      mem_w16(cur + 20u, 1u);
      memcpy(host(cur + 24u), host(l), len[k] * 24u);
      mem_w32(m + 20u, cur);
      cur += (len[k] + 1u) * 24u;
      n_san++;
    }
  }
  fprintf(stderr,
          "jinpachi: G29 Foot Launch d+1+3/d+2+4 (%d entradas), Neck Breaker "
          "f+1+3 en frames 15..17 (%d) y Sanjiva Naga (%d estados tumbado); "
          "G30 Foot Launch sin requisito=%d, 3 -> B5_lk00F (%d entradas)\n",
          n_foot, nb_fix, n_san, !jin_env_on("TKDR_JIN_FOOTLAUNCH_REQ", 0),
          n_k3);
}

// ---------------------------------------------------------------- S2.21: T5DR
// PS3 damages + commands + hit level
static void apply_jinpachi_t5dr(uint32_t mb, uint32_t fighter) {
  uint32_t hc_base = mem_r32(mb + 408), hc_cnt = mem_r32(mb + 412);
  uint32_t cn_base = mem_r32(mb + 432), cn_cnt = mem_r32(mb + 436);
  uint32_t gc_base = mem_r32(mb + 440), gc_cnt = mem_r32(mb + 444);
  uint32_t ep_base = mem_r32(mb + 456), ep_cnt = mem_r32(mb + 460);
  uint32_t mv_base = mem_r32(mb + 480), mv_cnt = mem_r32(mb + 484);
  uint32_t sq_base = mem_r32(mb + 496), sq_cnt = mem_r32(mb + 500);

  if (mv_cnt != 880 || hc_cnt != 336 || gc_cnt != 1385 || cn_cnt != 4446 ||
      ep_cnt != 2363 || sq_cnt != 140)
    return;

  // Sentinel: if Flash Punch 1st hit (hc[145]) is already 10, this motbin
  // instance is already patched.
  if (mem_r32(hc_base + 145u * 12u + 4u) == 10u)
    return;

  // 1. Damage adjustments (PSP -> T5DR PS3) in hit_conditions (+4 = damage)
  static const struct {
    uint16_t idx;
    uint16_t dmg;
  } hc_patch[] = {
      {145, 10},            // Flash Punch Combo 1st hit (15 -> 10)
      {150, 12},            // Demon Backhand Spin 1st hit (15 -> 12)
      {224, 60}, {225, 60}, // Enma's Fury B5_fire00 (80 -> 60)
      {226, 60}, {227, 60}, // Enma's Fury B5_fire00B (80 -> 60)
      {228, 60}, {229, 60}, // Enma's Fury B5_fire01 (80 -> 60)
      {230, 60}, {231, 60}, // Enma's Inferno B5_flame00 (80 -> 60)
      {166, 21},            // Heaven's Rift 1st hit (30 -> 21)
      {168, 22},            // Susano's Wrath 1st hit (30 -> 22)
      {169, 21},            // Susano's Wrath 2nd hit (30 -> 21)
      {170, 25}, {171, 25}, // Susano's Wrath 3rd hit (30 -> 25)
      {194, 21}, {195, 21}, // False Idol d+1 (25 -> 21)
      {203, 24},            // Oni Claw d+3 (30 -> 24)
      {205, 21},            // Koumoku Kick d/b+4 (30 -> 21)
      {197, 18}, {198, 18}, // Dark Resurrection b+2 (30 -> 18)
      {237, 25}, {238, 25}, // Skull Crack b+1+2 (30 -> 25)
      {213, 24},            // Jikoku Kick WS+4 (30 -> 24)
      {249, 18},            // Down Strike grounded d+2 (16 -> 18)
  };
  for (size_t i = 0; i < sizeof(hc_patch) / sizeof(hc_patch[0]); i++)
    mem_w32(hc_base + (uint32_t)hc_patch[i].idx * 12u + 4u, hc_patch[i].dmg);

  // Raging Tempest aerial throw (mv[684] B5_ThrAIR00_y): ep[1344]=10,
  // ep[1345]=20 (id 0x803c) -> 7, 14 (21 total)
  if (mem_r16(ep_base + 1344u * 8u + 2u) == 0x803Cu &&
      mem_r16(ep_base + 1345u * 8u + 2u) == 0x803Cu) {
    mem_w32(ep_base + 1344u * 8u + 4u, 7u);
    mem_w32(ep_base + 1345u * 8u + 4u, 14u);
  }

  // 2. Hit-level fix: Elkeid (mv[494] B5_t_slrpF, d/f+1+2) Mid (0x217) -> High
  // (0x512)
  uint32_t mv_elkeid = mv_base + 494u * 76u;
  if (mem_r32(mv_elkeid + 16u) == 0x217u)
    mem_w32(mv_elkeid + 16u, 0x512u);

  // 3. Command remappings in group_cancels (24 bytes each, +0 cmd, +8 dst_move)
  for (uint32_t i = 0; i < gc_cnt; i++) {
    uint32_t c = gc_base + i * 24u;
    uint32_t cmd = mem_r32(c);
    uint32_t dst = mem_r32(c + 8u);
    if (cmd == 0 || cmd == 0x8000u)
      continue;

    if (dst == 500u && cmd == 0x20050000u && jin_inner_on())
      mem_w32(c, 0x20050020u); // 1+3 neutral only, so b+1+3 reaches Inner
                               // Torment below
    else if (dst == 435u)
      mem_w32(c + 8u, 482u); // d/f+2: Serpent Lash -> Rising Uppercut
    else if (dst == 482u)
      mem_w32(c + 8u, 435u); // WS+2:  Rising Uppercut -> Serpent Lash
    else if (dst == 436u)
      mem_w32(c + 8u, 491u); // d/f+3: generic -> Tamon Kick (B5_lowlk00)
    else if (dst == 352u)
      mem_w32(c + 8u, 420u); // b+2:   Violent Undertow -> Dark Resurrection
    else if (dst == 420u)
      mem_w32(c + 8u, 352u); // d/b+2: Dark Resurrection -> Violent Undertow
    else if (dst == 340u)
      mem_w32(c + 8u, 486u); // b+1:   Tengu Hammer -> Orochi's Bite
    else if (dst == 452u)
      mem_w32(c + 8u, 476u); // b+1+2: broken stun (B5_heaven00) -> Skull Crack
    else if (dst == 476u) {
      // old d/b+1+2 Skull Crack moved to b+1+2. Slot reused for Inner Torment
      // (b+1+3) if enabled
      if (jin_inner_on()) {
        mem_w32(c, 0x20050010u);
        mem_w32(c + 8u, 452u);
      } else {
        mem_w16(c + 16u, 0x7FFFu);
        mem_w16(c + 18u, 0);
      }
    }
  }

  // 4. Command remappings in cancels (24 bytes each):
  // - f, f+1 (cmd 0x8089 and dash cn[1541]): Orochi's Bite (486) -> Tengu
  // Hammer (340)
  // - dash cn[1543] (old f, f+3 Tamon Kick, now on d/f+3): repurpose to f,
  // f+1+2 -> Condemned Effigy (500)
  for (uint32_t i = 0; i < cn_cnt; i++) {
    uint32_t c = cn_base + i * 24u;
    uint32_t cmd = mem_r32(c);
    uint32_t dst = mem_r32(c + 8u);
    if (dst == 486u && (cmd == 0x8089u || cmd == 0x20010040u))
      mem_w32(c + 8u, 340u);
  }

  // S2.24: Condemned Effigy on f, f+1+2. In the dash B5_sDASHF the cancels f+1
  // (cn[1541]), f+2, f+3 (cn[1543]) and f+4 are evaluated in index order, so
  // f+1 would swallow f+1+2. The f+1+2 -> ThrmvLB2_00 (500) cancel goes FIRST
  // (cn[1541]); f+1 (Tengu Hammer) moves to the old Tamon Kick f+3 slot
  // (cn[1543]), which was already moved to d/f+3.
  if (cn_cnt > 1543u) {
    uint32_t c1 = cn_base + 1541u * 24u, c3 = cn_base + 1543u * 24u;
    if (mem_r32(c3) == 0x20040040u && mem_r32(c3 + 8u) == 491u) {
      mem_w32(c1, 0x20030040u);
      mem_w32(c1 + 8u, 500u);
      mem_w32(c3, 0x20010040u);
      mem_w32(c3 + 8u, 340u);
    }
  }

  // S2.24: Enma's Inferno for a human player: [1+2 ~ 1+2 ~ 1+2 ~ 1+2 ~ 1+2].
  // The original B5_fire00 -> B5_flame00 cancel (cn[2480]) is automatic and
  // only works for the AI (req 151 == 1). It becomes an input sequence (free
  // iseq[120]) of five 1+2 presses with an empty requirement list. The AI keeps
  // cn[2481] (also dst 462).
  if (mem_r8(fighter + F_CPU) == 0 && jin_inferno_on() && cn_cnt > 2484u &&
      sq_cnt > 120u) {
    uint32_t c = cn_base + 2480u * 24u;
    if (mem_r32(c + 8u) == 462u && mem_r32(c) == 0) {
      uint32_t seq = sysmem_alloc(64u, 1, 0, 16u);
      if (seq) {
        for (uint32_t k = 0; k < 10u; k++)
          mem_w32(seq + 4u * k, (k & 1u) ? 0x20030020u : 0x40000020u);
        // Reset B5_flame00's shot counter (action 0x804E=0, checked by cn[2496]
        // via 0x000800B5/0x0001804F) so Enma's Inferno fires the full
        // multi-fireball barrage every time, not only the first time.
        uint32_t req = seq + 48u;
        mem_w32(req, 0x0000804Eu);
        mem_w32(req + 4u, 0x0000014Au);
        uint32_t is = sq_base + 120u * 8u;
        mem_w16(is, 0x50u);
        mem_w16(is + 2u, 10u);
        mem_w32(is + 4u, seq);
        mem_w32(c, 0x8000u | 127u); // iseq[120] -> cmd = 0x8007 + 120 = 0x807F
        mem_w32(c + 4u, req);
        mem_w16(c + 16u, 1u);
        mem_w16(c + 18u, 0x3Cu);
        mem_w16(c + 22u,
                0x0050u); // input-triggered cancel (0x0041 was auto-cancel)
        fprintf(stderr, "jinpachi: Enma's Inferno humano (iseq 120 en %08X)\n",
                seq);
      }
    }
  }
  // 5. Nebula Strike (iseq[138], cmd 0x8091): b, f+1 -> f, b+1
  uint32_t sq = sq_base + 138u * 8u;
  uint32_t steps = mem_r32(sq + 4u);
  if (mem_r16(sq + 2u) == 4u && steps >= 0x08800000u && steps < 0x0A000000u &&
      mem_r32(steps + 4u) == 0x40000010u &&
      mem_r32(steps + 12u) == 0x20010040u) {
    mem_w32(steps + 4u, 0x40000040u);  // f
    mem_w32(steps + 12u, 0x20010010u); // b+1
  }

  // 6. G9: 1+3 / f+1+3 Neck Breaker copied from Heihachi; Condemned Effigy
  // exclusive to f,f+1+2
  apply_jinpachi_neck_breaker(mb, mv_base, hc_base, mem_r32(mb + 392u), cn_base,
                              cn_cnt);

  // 7. G29: Foot Launch on d+1+3 / d+2+4, Sanjiva Naga on the back 1+2
  apply_jinpachi_g29(mb);

  fprintf(stderr,
          "jinpachi: rebalanceo T5DR PS3 aplicado (motbin %08X, modo %u, "
          "escenario %u)\n",
          mb, mem_r32(G_MODE), mem_r32(G_STAGE));
}

// ---------------------------------------------------------------- S2.22:
// Native Command List (T5DR PS3)
typedef struct {
  const char *name;
  const char *cmd;
} JinClEntry;

static const JinClEntry k_jin_cl[] = {
    {"Flash Punch Combo", "{1}{2}"},
    {"Demon Backhand Spin", "{2}{2}"},
    {"Enma's Fury", "{1+2}"},
    {"Enma's Inferno", "{1+2}~{1+2}~{1+2}~{1+2}~{1+2}"},
    {"Heaven's Rift", "{f}{1}{2}"},
    {"Susano's Wrath", "{f}{2}{1}{1+2}"},
    {"Right Splits Kick", "{f}{4}"},
    {"Wicked Purification", "{f}{1+2}"},
    {"Astral Projection", "{f}{3+4}(or {b}{3+4})"},
    {"Dark Purification", "During Astral Projection {1+2}"},
    {"Rising Uppercut", "{d/f}{2}"},
    {"Tamon Kick", "{d/f}{3}"},
    {"Rakan Kick", "{d/f}{4}"},
    {"Elkeid", "{d/f}{1+2}"},
    {"False Idol", "{d}{1}"},
    {"Oni Claw", "{d}{3}"},
    {"Fallen Kingdom", "{d}{1+2}"},
    {"Violent Undertow", "{d/b}{2}"},
    {"Koumoku Kick", "{d/b}{4}"},
    {"Orochi's Bite", "{b}{1}"},
    {"Dark Resurrection", "{b}{2}"},
    {"Cursed Land", "{b}{3}"},
    {"Zoushou Kick", "{b}{4}"},
    {"Skull Crack", "{b}{1+2}"},
    {"Vajra Kick", "{u/f}{3}"},
    {"Spinning Rakan Kick", "{u/f}{4}"},
    {"Tengu Hammer", "{f}{F}{1}"},
    {"Scorching Impale", "{f}{F}{2}"},
    {"Ryumyaku Thrust", "{f}{F}{4}"},
    {"Nebula Strike", "{f}{b}{1}"},
    {"Leaping Side Kick", "{f}{f}{F}{3}"},
    {"Serpent Lash", "While rising {2}"},
    {"Kendatsu Kick", "While rising {3}"},
    {"Jikoku Kick", "While rising {4}"},
    {"Demon Snare", "While crouching {d/f}{1}"},
    {"Down Strike", "With opponent down {d}{2}"},
    {"Geta Stomp", "With opponent down {d}{4}"},
    {"Taunt", "{1+2+3}"},
    {"Supercharger", "{1+2+3+4}"},
    {"Dragon Uppercut", "During Supercharger {1}"},
    {"Rising Uppercut", "During Supercharger {2}"},
    {"Sanjiva Naga", "On the back {1+2}"},
    {"Neck Breaker", "Approach enemy {1+3}(or {f}{1+3})"},
    {"Twisted Mandala", "Approach enemy {2+4}(or {f}{2+4})"},
    {"Dragon Screw", "Approach from left side {1+3}(or {2+4})"},
    {"Fall Away", "Approach from right side {1+3}(or {2+4})"},
    {"Branded Infidel", "Approach from behind {1+3}(or {2+4})"},
    {"Foot Launch", "Crouching enemy {d}{1+3}(or {d}{2+4})"},
    {"Condemned Effigy", "Approach enemy {f}{F}{1+2}"},
    {"Raging Tempest", "Enemy in air {1+3}(or {2+4})"},
    {"Inner Torment", "{b}{1+3}"},
};

static uint16_t token_to_icon(const char *s, size_t len) {
  static const struct {
    const char *k;
    uint16_t v;
  } map[] = {
      {"d/b", 0xE000}, {"d", 0xE001},   {"d/f", 0xE002},   {"b", 0xE003},
      {"f", 0xE004},   {"u/b", 0xE005}, {"u", 0xE006},     {"u/f", 0xE007},
      {"D/B", 0xE008}, {"D", 0xE009},   {"D/F", 0xE00A},   {"B", 0xE00B},
      {"F", 0xE00C},   {"U/B", 0xE00D}, {"U", 0xE00E},     {"U/F", 0xE00F},
      {"1", 0xE015},   {"2", 0xE016},   {"1+2", 0xE017},   {"3", 0xE018},
      {"1+3", 0xE019}, {"2+3", 0xE01A}, {"1+2+3", 0xE01B}, {"4", 0xE01C},
      {"1+4", 0xE01D}, {"2+4", 0xE01E}, {"3+4", 0xE020},   {"1+2+3+4", 0xE023},
  };
  for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++)
    if (strlen(map[i].k) == len && !memcmp(s, map[i].k, len))
      return map[i].v;
  return 0;
}

static uint32_t emit_utf16(uint32_t *cur, uint32_t end, const char *src) {
  uint32_t start = *cur;
  while (*src && *cur + 4 <= end) {
    if (*src == '{') {
      const char *cl = strchr(src + 1, '}');
      if (cl) {
        uint16_t ic = token_to_icon(src + 1, (size_t)(cl - (src + 1)));
        if (ic) {
          mem_w16(*cur, ic);
          *cur += 2;
          src = cl + 1;
          continue;
        }
      }
    }
    mem_w16(*cur, (uint16_t)(unsigned char)*src++);
    *cur += 2;
  }
  if (*cur + 2 <= end) {
    mem_w16(*cur, 0);
    *cur += 2;
  }
  return start;
}

#define DEMO_SUPER_WAIT 42u  // PC sweep: 38 and 46 give the uppercut, 30 and 54 miss
#define DEMO_TEMPEST_WAIT 35u  // PC sweep: 32 and 38 catch the dummy in the air, 26 is too early
#define DEMO_SANJIVA_WAIT 80u

static uint32_t s_cl_buf, s_cl_cnt;
static uint32_t s_cl_demo_idx, s_cl_demo_rec, s_cl_demo_cnt;

// G13: encode a Command List command string (e.g. "{f}{F}{1+2}") into Tekken
// demo playback RLE steps: { uint16_t input; uint8_t frames; uint8_t pad; }
// using f_0894B444's 16-bit input word layout (f=0x2000, b=0x8000, u=0x1000,
// d=0x4000, 1=0x0080, 2=0x0010, 3=0x0040, 4=0x0020).
static uint16_t demo_token_bits(const char *s, size_t len, int *hold_frames) {
  *hold_frames = 3;
  static const struct {
    const char *k;
    uint16_t bits;
    int frames;
  } map[] = {
      {"d/b", 0xC000u, 4},     {"d", 0x4000u, 4},     {"d/f", 0x6000u, 4},
      {"b", 0x8000u, 4},       {"f", 0x2000u, 4},     {"u/b", 0x9000u, 4},
      {"u", 0x1000u, 4},       {"u/f", 0x3000u, 4},   {"D/B", 0xC000u, 14},
      {"D", 0x4000u, 14},      {"D/F", 0x6000u, 14},  {"B", 0x8000u, 14},
      {"F", 0x2000u, 14},      {"U/B", 0x9000u, 14},  {"U", 0x1000u, 14},
      {"U/F", 0x3000u, 14},    {"1", 0x0080u, 3},     {"2", 0x0010u, 3},
      {"1+2", 0x0090u, 4},     {"3", 0x0040u, 3},     {"1+3", 0x00C0u, 4},
      {"2+3", 0x0050u, 4},     {"1+2+3", 0x00D0u, 4}, {"4", 0x0020u, 3},
      {"1+4", 0x00A0u, 4},     {"2+4", 0x0030u, 4},   {"3+4", 0x0060u, 4},
      {"1+2+3+4", 0x00F0u, 5},
  };
  for (size_t i = 0; i < sizeof(map) / sizeof(map[0]); i++) {
    if (strlen(map[i].k) == len && !memcmp(s, map[i].k, len)) {
      *hold_frames = map[i].frames;
      return map[i].bits;
    }
  }
  return 0;
}

static uint32_t emit_demo_step(uint32_t *cur, uint32_t end, uint16_t bits,
                               uint8_t frames, uint8_t hl) {
  if (*cur + 4u > end)
    return 0;
  mem_w16(*cur, bits);
  mem_w8(*cur + 2u, frames);
  mem_w8(*cur + 3u, hl);
  *cur += 4u;
  return 1u;
}

static uint32_t emit_demo_wait(uint32_t *cur, uint32_t end, uint32_t frames) {
  uint32_t cnt = 0;
  while (frames > 0u) {
    uint8_t chunk = (frames > 240u) ? 240u : (uint8_t)frames;
    cnt += emit_demo_step(cur, end, 0, chunk, 0);
    frames -= chunk;
  }
  return cnt;
}

// G29: frames cut from the recovery tail of each Play Demo, by Command List
// position (1-based), as the user asked after G28: half a second off
// 1,2,3,5-8,11-27,35-39 and a second off the side / back throws 44-47.
static uint32_t demo_tail_trim(uint32_t pos) {
  if (pos >= 44u && pos <= 47u)
    return 60u;
  if ((pos >= 1u && pos <= 3u) || (pos >= 5u && pos <= 8u) ||
      (pos >= 11u && pos <= 27u) || (pos >= 35u && pos <= 39u))
    return 30u;
  return 0u;
}

// G29: rec+0 of a demo record is the dummy's starting behaviour, measured with
// TKDR_JIN_P2ST_CYCLE: 0/3/4/13 standing, 2 crouching, 5 lying face up, 6 face
// down, 7..10 the dummy attacks first (Jinpachi ends lying face up), 12 jumps.
#define DEMO_P2_CROUCH 2u
#define DEMO_P2_DOWN 5u
#define DEMO_P2_HITS_FIRST 7u

static uint32_t build_demo_steps(uint32_t *cur, uint32_t end, const char *name,
                                 const char *cmd, uint32_t pos,
                                 uint32_t *out_ptr, uint16_t *out_dist,
                                 uint16_t *out_p2_st) {
  *out_ptr = *cur;
  int is_throw = strstr(cmd, "Approach") != NULL ||
                 strstr(cmd, "Crouching enemy") != NULL ||
                 strstr(cmd, "Enemy in air") != NULL ||
                 strstr(cmd, "On the back") != NULL ||
                 strcmp(cmd, "{b}{1+3}") == 0;
  if (strstr(cmd, "{f}{f}{F}"))
    *out_dist = 2000u;
  else if (strstr(cmd, "{f}{F}{1+2}"))
    *out_dist = 1850u;
  else if (strstr(cmd, "{f}{F}"))
    *out_dist = 1750u;
  else if (is_throw)
    *out_dist = 1150u;
  else if (strstr(cmd, "{d}") || strstr(cmd, "{d/b}") ||
           strstr(cmd, "While crouching"))
    *out_dist = 1250u;
  else
    *out_dist = 1450u;

  // rec+0 (field[0]): P2 initial state (5 = grounded / opponent down, from Heihachi Geta Stomp)
  *out_p2_st = strstr(cmd, "With opponent down") ? DEMO_P2_DOWN : 0u;
  if (strstr(cmd, "Crouching enemy"))
    *out_p2_st = DEMO_P2_CROUCH;  // G29: Foot Launch needs a crouching dummy
  else if (strstr(cmd, "On the back"))
    *out_p2_st = DEMO_P2_HITS_FIRST;  // G29: the dummy knocks Jinpachi onto his back

  uint32_t cnt = 0;
  cnt += emit_demo_step(cur, end, 0, 2, 0);

  // G29: fully scripted demos (the generic parser below can't express them)
  if (!strcmp(name, "Leaping Side Kick")) {
    // f,f,F+3: the three taps must be quick or the dash ends and only 3 comes
    // out (user, G28). 2 frames each, the third f held into the 3.
    cnt += emit_demo_step(cur, end, 0x2000u, 2, 1);
    cnt += emit_demo_step(cur, end, 0, 2, 0);
    cnt += emit_demo_step(cur, end, 0x2000u, 2, 1);
    cnt += emit_demo_step(cur, end, 0, 2, 0);
    cnt += emit_demo_step(cur, end, 0x2000u, 2, 1);
    cnt += emit_demo_step(cur, end, 0x2040u, 5, 1);
    cnt += emit_demo_step(cur, end, 0, 8, 0);
    cnt += emit_demo_wait(cur, end, 140u - demo_tail_trim(pos));
    return cnt;
  }
  if (!strcmp(name, "Raging Tempest")) {
    // launch with d/f+2 (Rising Uppercut), then 1+3 while the dummy is in the
    // air: the air throw (B5_ThrAIR00_n) is a cancel of the 1+3 throw at its
    // frames 12..14 that needs an airborne opponent.
    cnt += emit_demo_step(cur, end, 0x6000u, 2, 0);
    cnt += emit_demo_step(cur, end, 0x6010u, 5, 0);
    cnt += emit_demo_step(cur, end, 0, DEMO_TEMPEST_WAIT, 0);
    cnt += emit_demo_step(cur, end, 0x00C0u, 5, 1);
    cnt += emit_demo_step(cur, end, 0, 8, 0);
    cnt += emit_demo_wait(cur, end, 320u);
    return cnt;
  }
  if (!strcmp(name, "Sanjiva Naga")) {
    // the dummy hits first and Jinpachi lands face up (dwKAM_00U), then 1+2
    cnt += emit_demo_step(cur, end, 0, DEMO_SANJIVA_WAIT, 0);
    cnt += emit_demo_step(cur, end, 0x0090u, 5, 1);
    cnt += emit_demo_step(cur, end, 0, 8, 0);
    cnt += emit_demo_wait(cur, end, 240u);
    return cnt;
  }

  // Prefix setups for situational moves (hl=0 so only the actual command lights up)
  if (strstr(cmd, "While rising")) {
    cnt += emit_demo_step(cur, end, 0x4000u, 14, 0); // crouch
    cnt += emit_demo_step(cur, end, 0, 3, 0);        // release to WS
  } else if (strstr(cmd, "While crouching")) {
    cnt += emit_demo_step(cur, end, 0x4000u, 16, 0);
  } else if (strstr(cmd, "During Astral Projection")) {
    // G29: Dark Purification (cn[1480]) only takes 1+2 on frames 1..20 of
    // Astral Projection (mv[221]); with 16 frames here it came at ~21.
    cnt += emit_demo_step(cur, end, 0x2060u, 5, 0); // f+3+4
    cnt += emit_demo_step(cur, end, 0, 4, 0);
  } else if (strstr(cmd, "During Supercharger")) {
    // G29: Dragon Uppercut / Rising Uppercut (cn[3388] / cn[3389]) only take
    // 1 / 2 on frames 40..55 of B5_SUPER_0 (mv[802]); 20 frames was too early.
    cnt += emit_demo_step(cur, end, 0x00F0u, 6, 0); // 1+2+3+4
    cnt += emit_demo_step(cur, end, 0, DEMO_SUPER_WAIT, 0);
  } else if (strstr(cmd, "Approach from left side")) {
    cnt += emit_demo_step(cur, end, 0x4000u, 4, 0);
    cnt += emit_demo_step(cur, end, 0, 4, 0);
    cnt += emit_demo_step(cur, end, 0x4000u, 46, 0);
    cnt += emit_demo_step(cur, end, 0, 4, 0);
  } else if (strstr(cmd, "Approach from right side")) {
    cnt += emit_demo_step(cur, end, 0x1000u, 5, 0);
    cnt += emit_demo_step(cur, end, 0, 4, 0);
    cnt += emit_demo_step(cur, end, 0x1000u, 48, 0);
    cnt += emit_demo_step(cur, end, 0, 5, 0);
  } else if (strstr(cmd, "Approach from behind")) {
    cnt += emit_demo_step(cur, end, 0x4000u, 3, 0);
    cnt += emit_demo_step(cur, end, 0, 4, 0);
    cnt += emit_demo_step(cur, end, 0x4000u, 104, 0);
    cnt += emit_demo_step(cur, end, 0, 3, 0);
  }

  // Stop before "(or ...)" alternative text
  const char *stop = strstr(cmd, "(or ");
  const char *p = cmd;
  uint16_t pending_dir = 0;
  int pending_dir_frames = 0;
  int quick_next = 0;
  int n_hits = 0;

  while (*p && (!stop || p < stop)) {
    if (*p == '~') {
      quick_next = 1;
      p++;
      continue;
    }
    if (*p == '{') {
      const char *cl = strchr(p + 1, '}');
      if (cl) {
        int hf = 4;
        uint16_t bits = demo_token_bits(p + 1, (size_t)(cl - (p + 1)), &hf);
        p = cl + 1;
        if (!bits)
          continue;
        int is_dir = (bits & 0xF000u) != 0;
        int is_btn = (bits & 0x00FFu) != 0;
        if (is_dir && !is_btn) {
          if (pending_dir) {
            // Double tap (e.g. f,F or f,b)
            cnt += emit_demo_step(cur, end, pending_dir,
                                  (uint8_t)pending_dir_frames, 1);
            cnt += emit_demo_step(cur, end, 0, 4, 0);
          }
          pending_dir = bits;
          pending_dir_frames = hf;
        } else {
          uint16_t combined = pending_dir | bits;
          if (pending_dir) {
            // Emit direction step first (hl=1) so the direction icon lights up
            // separately before the button icon (like Heihachi's Geta Stomp).
            uint8_t dir_f = (pending_dir_frames > 10) ? 6u : 2u;
            cnt += emit_demo_step(cur, end, pending_dir, dir_f, 1);
          }
          cnt += emit_demo_step(cur, end, combined, (uint8_t)(hf < 5 ? 5 : hf), 1);
          cnt += emit_demo_step(cur, end, 0, quick_next ? 2 : 8, 0);
          pending_dir = 0;
          pending_dir_frames = 0;
          quick_next = 0;
          n_hits++;
        }
        continue;
      }
    }
    p++;
  }
  if (pending_dir)
    cnt += emit_demo_step(cur, end, pending_dir, (uint8_t)pending_dir_frames, 1);

  // Full recovery tail (>255 frames split into multiple steps) so throws &
  // multi-hit moves play completely from start to finish.
  uint32_t trim = demo_tail_trim(pos);
  if (is_throw) {
    cnt += emit_demo_wait(cur, end, 320u - trim);
  } else if (n_hits >= 3 || strstr(cmd, "{1+2}") || strstr(cmd, "{1+2+3}") ||
             strstr(cmd, "{1+2+3+4}")) {
    cnt += emit_demo_wait(cur, end, 200u - trim);
  } else {
    cnt += emit_demo_wait(cur, end, 140u - trim);
  }
  return cnt;
}

static void build_jin_comlist(void) {
  if (s_cl_buf)
    return;
  const uint32_t n = (uint32_t)(sizeof(k_jin_cl) / sizeof(k_jin_cl[0])) -
                     (jin_inner_on() ? 0u : 1u);
  const uint32_t total_entries =
      n + 1u; // [0] = terminator (t38=12), [1..n] = moves
  const uint32_t buf_sz = 24576u;
  s_cl_buf = sysmem_alloc(buf_sz, 1, 0, 0x100);
  if (!s_cl_buf) {
    s_cl_buf = 1;
    return;
  }
  memset(host(s_cl_buf), 0, buf_sz);

  // Layout inside s_cl_buf:
  //   [0..]         Command List entries (total_entries * 44 B)
  //   [demo_idx..]  uint16_t demo index map (n * 2 B, aligned 16)
  //   [demo_rec..]  20-byte demo records (n * 20 B, aligned 16)
  //   [demo_steps..] RLE 4-byte input steps for all n moves
  //   [str_cur..]   UTF-16LE strings
  uint32_t off = (total_entries * 44u + 15u) & ~15u;
  s_cl_demo_idx = s_cl_buf + off;
  off = (off + n * 2u + 15u) & ~15u;
  s_cl_demo_rec = s_cl_buf + off;
  off = (off + n * 20u + 15u) & ~15u;
  uint32_t step_cur = s_cl_buf + off;
  uint32_t step_end = s_cl_buf + off + 8192u;
  uint32_t str_cur = step_end;
  uint32_t str_end = s_cl_buf + buf_sz;
  uint32_t empty_s = emit_utf16(&str_cur, str_end, "");

  // Entry 0: standard terminator / header entry (same as Lili [0])
  uint32_t e0 = s_cl_buf;
  mem_w32(e0 + 0, empty_s);
  mem_w32(e0 + 4, empty_s);
  for (uint32_t k = 0; k < 5; k++)
    mem_w32(e0 + 8 + 4 * k, empty_s);
  mem_w16(e0 + 28, 0xFFFFu);
  mem_w16(e0 + 30, 0);
  mem_w16(e0 + 32, 0xFFFFu);
  mem_w16(e0 + 34, 0xFFFFu);
  mem_w16(e0 + 36, 0);
  mem_w16(e0 + 38, 12u);
  mem_w16(e0 + 40, 0);

  for (uint32_t i = 0; i < n; i++) {
    uint32_t e = s_cl_buf + (i + 1u) * 44u;
    uint32_t s_name = emit_utf16(&str_cur, str_end, k_jin_cl[i].name);
    uint32_t s_cmd = emit_utf16(&str_cur, str_end, k_jin_cl[i].cmd);
    uint32_t d_ptr = 0;
    uint16_t d_dist = 1800u;
    uint16_t d_p2st = 0;
    uint32_t d_len = build_demo_steps(&step_cur, step_end, k_jin_cl[i].name,
                                      k_jin_cl[i].cmd, i + 1u, &d_ptr, &d_dist,
                                      &d_p2st);

    mem_w16(s_cl_demo_idx + i * 2u, (uint16_t)i);
    uint32_t rec = s_cl_demo_rec + i * 20u;
    mem_w16(rec + 0, d_p2st);
    mem_w16(rec + 2, d_dist);
    mem_w16(rec + 4, 0);
    mem_w16(rec + 6, 0);
    mem_w16(rec + 8, 0);
    mem_w16(rec + 10, 0);
    mem_w16(rec + 12, 0);
    mem_w16(rec + 14, (uint16_t)d_len);
    mem_w32(rec + 16, d_ptr);

    mem_w32(e + 0, s_name);
    mem_w32(e + 4, empty_s);
    mem_w32(e + 8, s_cmd);
    for (uint32_t k = 1; k < 5; k++)
      mem_w32(e + 8 + 4 * k, empty_s);
    mem_w16(e + 28, (uint16_t)i); // demo index for X Play Demo & Triangle Hold
    mem_w16(e + 30, 1u);          // 1 command line
    mem_w16(e + 32, 0xFFFFu);
    mem_w16(e + 34, 0);
    mem_w16(e + 36, 1u);
    mem_w16(e + 38, 0);  // normal move row
    mem_w16(e + 40, 1u); // enable Command Training / Hold
  }
  s_cl_cnt = total_entries;
  s_cl_demo_cnt = n;
  fprintf(stderr,
          "jinpachi: Command List nativa + Play Demo/Hold construida (%u "
          "entradas, %u B en %08X)\n",
          n, str_cur - s_cl_buf, s_cl_buf);
}

void f_08910D18_orig(Ctx *c);
void jinpachi_trace_note(uint32_t fighter, uint32_t mb);
void f_08910D18(Ctx *c) {
  uint32_t fighter = c->r[4];
  uint32_t mb = c->r[6];
  f_08910D18_orig(c);

  if (fighter < 0x08800000u || fighter >= 0x0A000000u || mb < 0x08800000u ||
      mb >= 0x0A000000u)
    return;
  if (mem_r16(fighter + 64) != JIN_CHAR)
    return;

  // S2.22 + G13: Inject native Command List + Play Demo / Hold tables
  if (jin_comlist_on() && mem_r32(mb + 540) <= 1u) {
    build_jin_comlist();
    if (s_cl_buf > 1u) {
      mem_w32(mb + 512, s_cl_demo_idx);
      mem_w32(mb + 516, s_cl_demo_cnt);
      mem_w32(mb + 520, s_cl_demo_rec);
      mem_w32(mb + 524, s_cl_demo_cnt);
      mem_w32(mb + 536, s_cl_buf);
      mem_w32(mb + 540, s_cl_cnt);
    }
  }

  // S2.21 / G22: Apply T5DR PS3 rebalance for all players and randomized CPU
  // opponents; keep original PSP moveset only for CPU Final Boss Jinpachi in
  // Story Battle (mode 2) / Time Attack on Inferno (stage 35).
  uint32_t mode = mem_r32(G_MODE);
  if (jin_t5dr_on() && !is_cpu_jinpachi_in_inferno(fighter)) {
    apply_jinpachi_t5dr(mb, fighter);
  } else if (jin_t5dr_on()) {
    fprintf(
        stderr,
        "jinpachi: mantenido original PSP (modo %u, escenario %u, cpu %u)\n",
        mode, mem_r32(G_STAGE), mem_r8(fighter + F_CPU));
  }
  jinpachi_trace_note(fighter, mb);
}

// ---------------------------------------------------------------------------
// G10: Tekken 5 purple Jinpachi (stomach mouth + purple aura) NDPP intercept
// ---------------------------------------------------------------------------
// PSP Jinpachi demon (TKPDATA1 file 2568, costume 81):
//   body NDPP: tot_sz == 0x00025250, nobj == 5
//   head NDPP: tot_sz == 0x000043C0, nobj == 1
static uint32_t s_t5_ndpp_body[2];
static uint32_t s_t5_ndpp_head[2];
static uint32_t s_skip_ndpp;

static int jin_t5_match_side(uint32_t ndpp, int is_body) {
  uint32_t *seen = is_body ? s_t5_ndpp_body : s_t5_ndpp_head;
  if (seen[0] == ndpp)
    return t5char_side_on(0) ? 0 : -1;
  if (seen[1] == ndpp)
    return t5char_side_on(1) ? 1 : -1;

  int on0 = t5char_side_on(0), on1 = t5char_side_on(1);
  if (!on0 && !on1)
    return -1;

  int is_jin[2] = {0, 0};
  for (int s = 0; s < 2; s++) {
    uint32_t f = mem_r32(FIGHTERS + 4u * (uint32_t)s);
    if (f >= 0x08800000u && f < 0x0A000000u && mem_r16(f + 64) == JIN_CHAR)
      is_jin[s] = 1;
  }

  int slot = -1;
  if (is_jin[0] && !is_jin[1]) {
    slot = 0;
  } else if (is_jin[1] && !is_jin[0]) {
    slot = 1;
  } else {
    if (seen[0] == 0u || mem_r32(seen[0]) != 0x5050444Eu)
      slot = 0;
    else if (seen[1] == 0u || mem_r32(seen[1]) != 0x5050444Eu)
      slot = 1;
    else {
      seen[0] = ndpp;
      seen[1] = 0u;
      slot = 0;
    }
  }
  if (slot >= 0) {
    seen[slot] = ndpp;
    return t5char_side_on(slot) ? slot : -1;
  }
  return -1;
}

static int jin_t5_try_intercept(Ctx *c) {
  s_skip_ndpp = 0;
  if (!t5char_side_on(0) && !t5char_side_on(1))
    return 0;
  if (mem_r32(G_MODE) == 2u)
    return 0; // never in Story Mode
  if (mem_r32(G_STAGE) == 35u) {
    for (int s = 0; s < 2; s++) {
      uint32_t f = mem_r32(FIGHTERS + 4u * (uint32_t)s);
      if (f >= 0x08800000u && f < 0x0A000000u && mem_r16(f + 64) == JIN_CHAR &&
          mem_r8(f + F_CPU) != 0)
        return 0; // never override Final Stage CPU boss
    }
  }
  uint32_t ndpp = c->r[4] & 0x1FFFFFFFu;
  if (ndpp < 0x00010000u || ndpp >= 0x09FFFF80u || (ndpp & 3u))
    return 0;
  if (mem_r32(ndpp) != 0x5050444Eu)
    return 0; // "NDPP"

  uint32_t tot_sz = mem_r32(ndpp + 4u);
  uint16_t nobj = mem_r16(ndpp + 10u);
  int is_body = -1;
  if ((tot_sz == 0x00025250u && nobj == 5u) ||
      (tot_sz == 0x000304E0u && nobj == 14u))
    is_body = 1;
  else if (tot_sz == 0x000043C0u && nobj == 1u)
    is_body = 0;
  else
    return 0;

  int side = jin_t5_match_side(ndpp, is_body);
  if (side < 0)
    return 0;

  s_skip_ndpp = ndpp;
  return 1;
}

// f_089F6234(ndpp, ge_bone_cmds) sets up a fighter's bones; f_089F63CC (opaque)
// and f_089F6428 (alpha) draw it. The PSP mesh is skipped, the T5 one is drawn.
void f_089F6234_orig(Ctx *c);
void f_089F6234(Ctx *c) {
  jin_t5_try_intercept(c);
  f_089F6234_orig(c);
}

void f_089F63CC_orig(Ctx *c);
void f_089F63CC(Ctx *c) {
  if (s_skip_ndpp && (c->r[4] & 0x1FFFFFFFu) == s_skip_ndpp) {
    s_skip_ndpp = 0;
    return;
  }
  f_089F63CC_orig(c);
}

void f_089F6428_orig(Ctx *c);
void f_089F6428(Ctx *c) {
  if (s_skip_ndpp && (c->r[4] & 0x1FFFFFFFu) == s_skip_ndpp) {
    s_skip_ndpp = 0;
    return;
  }
  f_089F6428_orig(c);
}

// G11: read the exact float32 skeleton matrices (world * inverse bind) of the
// 150 bones from skel_obj in f_089A8E80(skel, fighter).
void f_089A8E80_orig(Ctx *c);
void f_089A8E80(Ctx *c) {
  uint32_t skel = c->r[4] & 0x1FFFFFFFu;
  uint32_t f = c->r[5] & 0x1FFFFFFFu;
  int t5_side = -1;
  if ((t5char_side_on(0) || t5char_side_on(1)) && skel >= 0x08800000u &&
      skel < 0x09FFF000u && f >= 0x08800000u && f < 0x09FFF000u &&
      mem_r32(G_MODE) != 2u && mem_r16(f + 64u) == JIN_CHAR &&
      (mem_r16(f + 66u) == 81u || mem_r16(f + 66u) == 82u ||
       mem_r16(f + 66u) == 83u)) {
    int side = (int)(int16_t)mem_r16(f + 0x12u);
    if (side >= 0 && side <= 1 && t5char_side_on(side) &&
        !(mem_r32(G_STAGE) == 35u && mem_r8(f + F_CPU) != 0))
      t5_side = side;
  }

  f_089A8E80_orig(c);

  if (t5_side < 0)
    return;

  uint32_t n_bones = mem_r32(skel + 48u);
  uint32_t nodes = mem_r32(skel + 52u) & 0x1FFFFFFFu;
  uint32_t inv_bind = mem_r32(skel + 68u) & 0x1FFFFFFFu;
  if (n_bones == 0u || n_bones > 150u || nodes < 0x08800000u ||
      inv_bind < 0x08800000u)
    return;

  float org[3] = {0.f, 0.f, 0.f};
  memcpy(org, host(0x08B64090u), sizeof org);
  for (int k = 0; k < 3; k++)
    if (org[k] != org[k])
      org[k] = 0.f;

  float mats[150 * 12];
  uint8_t valid[150];
  int face_anim = mem_r8(skel + 145u) != 0;
  for (uint32_t b = 0; b < n_bones; b++) {
    valid[b] = 0;
    // Facial bones 85..110 are only valid in W[] when skel+145 != 0
    if (!face_anim && b >= 85u && b <= 110u)
      continue;
    // Cloth/skirt/ribbon bones 111..149 have different bind poses/physics in
    // PSP; inherit their rigid body parent.
    if (b >= 111u)
      continue;
    uint32_t wptr = mem_r32(nodes + b * 32u + 16u) & 0x1FFFFFFFu;
    if (wptr < 0x08800000u || wptr >= 0x09FFFFC0u)
      continue;
    float W[16], B[12];
    memcpy(W, host(wptr), sizeof W);
    float n2 = W[0] * W[0] + W[1] * W[1] + W[2] * W[2];
    if (!(n2 > 0.05f && n2 < 20.0f))
      continue;
    memcpy(B, host(inv_bind + b * 48u), sizeof B);
    float *dst = mats + b * 12u;
    // W: 4x4 column-major; B: 3x4 row-major. M = W * B, minus floating origin.
    for (int r = 0; r < 3; r++) {
      dst[r * 4 + 0] = W[0 + r] * B[0] + W[4 + r] * B[4] + W[8 + r] * B[8];
      dst[r * 4 + 1] = W[0 + r] * B[1] + W[4 + r] * B[5] + W[8 + r] * B[9];
      dst[r * 4 + 2] = W[0 + r] * B[2] + W[4 + r] * B[6] + W[8 + r] * B[10];
      dst[r * 4 + 3] = W[0 + r] * B[3] + W[4 + r] * B[7] + W[8 + r] * B[11] +
                       W[12 + r] - org[r];
    }
    valid[b] = 1;
  }
  static int logged_sk;
  if (!logged_sk++) {
    int nv = 0;
    for (uint32_t b = 0; b < n_bones; b++)
      if (valid[b])
        nv++;
    fprintf(stderr, "t5char: skel n=%u valid=%d skel145=%u\n", n_bones, nv,
            (unsigned)mem_r8(skel + 145u));
  }
  t5char_submit_skel(t5_side, mats, valid, (int)n_bones);
}

// G12: f_088AC9AC is the TCB controller that spawns and updates TDR demon
// Jinpachi's (code 81/82) orange body-fire particle emitters (f_088AC92C /
// f_088AC970). When T5 purple Jinpachi is active on that fighter's side,
// return 2 (terminate TCB) so zero orange body fire is emitted while keeping
// code 81's exact 150-bone skeleton and intro/win poses.
void f_088AC9AC_orig(Ctx *c);
void f_088AC9AC(Ctx *c) {
  uint32_t obj = c->r[4] & 0x1FFFFFFFu;
  if ((t5char_side_on(0) || t5char_side_on(1)) && obj >= 0x08800000u &&
      obj < 0x09FFF000u && mem_r32(G_MODE) != 2u) {
    uint32_t f = mem_r32(obj + 248u) & 0x1FFFFFFFu;
    if (f >= 0x08800000u && f < 0x09FFF000u && mem_r16(f + 64u) == JIN_CHAR) {
      int side = (int)(int16_t)mem_r16(f + 0x12u);
      if (side >= 0 && side <= 1 && t5char_side_on(side) &&
          !(mem_r32(G_STAGE) == 35u && mem_r8(f + F_CPU) != 0)) {
        static int logged_fire;
        if (!logged_fire++)
          fprintf(stderr,
                  "t5char: fuego naranja TDR apagado en lado %d (f_088AC9AC)\n",
                  side);
        c->r[2] = 2u;
        return;
      }
    }
  }
  f_088AC9AC_orig(c);
}

// G12: f_0882A5B8 (every frame) and f_0882D168 (every 10 frames), called from
// f_0882C8D4 (L_0882CB3C) only for Jinpachi demon (costume < 2), spawn TDR's
// orange body flames and dark smoke around code 81. Skip both when T5 purple
// Jinpachi is active on that fighter's side.
static int jin_t5_is_fighter_active(uint32_t f) {
  if ((!t5char_side_on(0) && !t5char_side_on(1)) || f < 0x08800000u ||
      f >= 0x09FFF000u || mem_r32(G_MODE) == 2u)
    return 0;
  if (mem_r16(f + 64u) != JIN_CHAR)
    return 0;
  int side = (int)(int16_t)mem_r16(f + 0x12u);
  if (side < 0 || side > 1 || !t5char_side_on(side))
    return 0;
  if (mem_r32(G_STAGE) == 35u && mem_r8(f + F_CPU) != 0)
    return 0;
  return 1;
}

void f_0882A5B8_orig(Ctx *c);
void f_0882A5B8(Ctx *c) {
  if (jin_t5_is_fighter_active(c->r[4] & 0x1FFFFFFFu)) {
    static int logged_a5;
    if (!logged_a5++)
      fprintf(stderr, "t5char: llamas naranjas TDR apagadas (f_0882A5B8)\n");
    return;
  }
  f_0882A5B8_orig(c);
}

void f_0882D168_orig(Ctx *c);
void f_0882D168(Ctx *c) {
  if (jin_t5_is_fighter_active(c->r[4] & 0x1FFFFFFFu)) {
    static int logged_d1;
    if (!logged_d1++)
      fprintf(stderr, "t5char: humo/llamaradas TDR apagadas (f_0882D168)\n");
    return;
  }
  f_0882D168_orig(c);
}

// ---------------------------------------------------------------------------
// G29 debug (TKDR_JIN_TRACE=1, off by default): log every change of the fields
// in Jinpachi's fighter struct that point into his moves table (current move,
// previous move...), with the move's name, so a Play Demo can be checked from
// the log. TKDR_JIN_DUMP=path writes PSP RAM (0x08800000, 24 MB) once, right
// after the motbin is patched, for offline motbin analysis.
// ---------------------------------------------------------------------------
static uint32_t s_tr_mb, s_tr_f;
static int jin_trace_on(void) {
  static int on = -1;
  if (on < 0) {
    const char *e = getenv("TKDR_JIN_TRACE");
    on = e && e[0] == '1';
  }
  return on;
}

void jinpachi_trace_note(uint32_t fighter, uint32_t mb) {
  if (!jin_trace_on())
    return;
  s_tr_mb = mb;
  s_tr_f = fighter;
  fprintf(stderr, "jtrace: fighter %08X motbin %08X mv %08X x%u\n", fighter,
          mb, mem_r32(mb + 480), mem_r32(mb + 484));
  const char *d = getenv("TKDR_JIN_DUMP");
  static int dumped;
  if (d && !dumped) {
    FILE *f = fopen(d, "wb");
    if (f) {
      fwrite(host(0x08800000u), 1, 0x01800000u, f);
      fclose(f);
      dumped = 1;
      fprintf(stderr, "jtrace: RAM volcada en %s\n", d);
    }
  }
}

void jinpachi_trace_frame(void) {
  if (!s_tr_mb)
    return;
  static uint32_t offs[64], last[2][64];
  static int n_offs = -1;
  static uint32_t frame;
  frame++;
  for (uint32_t side = 0; side < 2u; side++) {
    uint32_t f = mem_r32(FIGHTERS + 4u * side);
    if (f < 0x08800000u || f >= 0x0A000000u)
      return;
  }
  {  // TKDR_JIN_P2ST_CYCLE=<demo index>: that demo's rec+0 (P2 state) goes 0..13, one value every 480 frames
    static int cyc = -2;
    if (cyc == -2) {
      const char *e = getenv("TKDR_JIN_P2ST_CYCLE");
      cyc = e ? atoi(e) : -1;
    }
    if (cyc >= 0 && s_cl_demo_rec) {
      const char *oe = getenv("TKDR_JIN_P2ST_OFS");
      uint32_t v = (frame / 480u + (oe ? (uint32_t)atoi(oe) : 0u)) % 14u;
      if (mem_r16(s_cl_demo_rec + (uint32_t)cyc * 20u) != v)
        fprintf(stderr, "jtrace: f%u demo %d rec+0=%u\n", frame, cyc, v);
      mem_w16(s_cl_demo_rec + (uint32_t)cyc * 20u, (uint16_t)v);
    }
  }
  {  // TKDR_JIN_DEMO_SWEEP=idx,step,base,inc,n: frames of that demo step = base + k*inc, k = 0..n-1 every 480 frames
    static int sw[5] = {-2};
    if (sw[0] == -2) {
      const char *e = getenv("TKDR_JIN_DEMO_SWEEP");
      if (!e || sscanf(e, "%d,%d,%d,%d,%d", &sw[0], &sw[1], &sw[2], &sw[3], &sw[4]) != 5)
        sw[0] = -1;
    }
    if (sw[0] >= 0 && s_cl_demo_rec && sw[4] > 0) {
      uint32_t st = mem_r32(s_cl_demo_rec + (uint32_t)sw[0] * 20u + 16u) + 4u * (uint32_t)sw[1];
      uint32_t v = (uint32_t)sw[2] + (frame / 480u) % (uint32_t)sw[4] * (uint32_t)sw[3];
      if (mem_r8(st + 2u) != v)
        fprintf(stderr, "jtrace: f%u demo %d paso %d = %u frames\n", frame, sw[0], sw[1], v);
      mem_w8(st + 2u, (uint8_t)v);
    }
  }
  uint32_t f0 = mem_r32(FIGHTERS);
  uint32_t mv_base = mem_r32(s_tr_mb + 480), mv_cnt = mem_r32(s_tr_mb + 484);
  if (f0 != s_tr_f)
    return;
  if (n_offs <= 0 && (frame % 30u) == 0u) {
    n_offs = 0;
    for (uint32_t o = 0; o < 0x2000u && n_offs < 64; o += 4u) {
      uint32_t v = mem_r32(f0 + o);
      if (v >= mv_base && v < mv_base + mv_cnt * 76u &&
          (v - mv_base) % 76u == 0u)
        offs[n_offs++] = o;
    }
    if (!n_offs)
      return;
    fprintf(stderr, "jtrace: %d campos con puntero a movimiento:", n_offs);
    for (int i = 0; i < n_offs; i++)
      fprintf(stderr, " +%X", offs[i]);
    fprintf(stderr, "\n");
  }
  for (uint32_t side = 0; side < 2u && n_offs > 0; side++) {
    uint32_t f = mem_r32(FIGHTERS + 4u * side);
    for (int i = 0; i < n_offs && i < 4; i++) {
      uint32_t v = mem_r32(f + offs[i]);
      if (v == last[side][i])
        continue;
      last[side][i] = v;
      uint32_t base = side == 0 ? mv_base : 0;
      char name[40] = "?";
      if (v >= 0x08800000u && v < 0x0A000000u) {
        uint32_t np = mem_r32(v);
        if (np >= 0x08800000u && np < 0x0A000000u)
          snprintf(name, sizeof name, "%s", (const char *)host(np));
      }
      if (base)
        fprintf(stderr, "jtrace: f%u P%u +%X mv[%u] %s\n", frame, side + 1u,
                offs[i], (v - base) / 76u, name);
      else
        fprintf(stderr, "jtrace: f%u P%u +%X %08X %s\n", frame, side + 1u,
                offs[i], v, name);
    }
  }
}
