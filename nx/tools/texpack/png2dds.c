// A4b: converts a PPSSPP texture pack (PNG) into BC7 .dds files, once, on the PC.
//
// The Switch reads BC7 as is (no decoding: the file goes straight to the GPU) and it takes a quarter of the memory
// of the decoded PNG, so the whole pack fits in RAM and can be preloaded. PNGs whose size is not a multiple of 4
// (BC7 works on 4x4 blocks) are copied as they are; textures.ini is copied with the converted names changed to .dds.
// Files already converted (output newer than the input) are skipped.
//
//   png2dds IN_DIR OUT_DIR [threads] [uber 0..4]
//   (nx/tools/texpack/convert.sh does the build and the run in the tkdr-pc container)
#define _GNU_SOURCE
#include <dirent.h>
#include <errno.h>
#include <pthread.h>
#include <stdatomic.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <strings.h>
#include <sys/stat.h>

#define STB_IMAGE_IMPLEMENTATION
#define STBI_ONLY_PNG
#include "../../../third_party/stb/stb_image.h"
#include "../../../third_party/bc7enc/bc7enc.h"

static char **g_files;
static int g_n, g_cap;
static const char *g_in, *g_out;
static atomic_int g_next, g_done, g_conv, g_copied, g_skipped, g_failed;
static atomic_llong g_in_bytes, g_out_bytes;
static bc7enc_compress_block_params g_params;

static void add(const char *rel) {
    if (g_n == g_cap) g_files = realloc(g_files, sizeof *g_files * (size_t)(g_cap = g_cap ? g_cap * 2 : 1024));
    g_files[g_n++] = strdup(rel);
}

static void walk(const char *rel) {
    char dir[4096];
    snprintf(dir, sizeof dir, "%s%s%s", g_in, *rel ? "/" : "", rel);
    DIR *d = opendir(dir);
    if (!d) return;
    struct dirent *de;
    while ((de = readdir(d))) {
        if (de->d_name[0] == '.') continue;
        char r[4096], full[8192];
        snprintf(r, sizeof r, "%s%s%s", rel, *rel ? "/" : "", de->d_name);
        snprintf(full, sizeof full, "%s/%s", g_in, r);
        struct stat st;
        if (stat(full, &st)) continue;
        if (S_ISDIR(st.st_mode)) {
            if (strcmp(de->d_name, "new")) walk(r);
        } else {
            add(r);
        }
    }
    closedir(d);
}

static void mkdirs(const char *path) {  // every directory of path (not the last component)
    char p[8192];
    snprintf(p, sizeof p, "%s", path);
    for (char *s = p + 1; *s; s++)
        if (*s == '/') {
            *s = 0;
            mkdir(p, 0755);
            *s = '/';
        }
}

static int is_png(const char *f) {
    size_t n = strlen(f);
    return n > 4 && !strcasecmp(f + n - 4, ".png");
}

static int newer(const char *out, const char *in) {
    struct stat a, b;
    return !stat(out, &a) && !stat(in, &b) && a.st_mtime >= b.st_mtime && a.st_size > 0;
}

static int copy_file(const char *from, const char *to) {
    FILE *a = fopen(from, "rb");
    if (!a) return 0;
    FILE *b = fopen(to, "wb");
    if (!b) return fclose(a), 0;
    char buf[1 << 16];
    size_t n;
    while ((n = fread(buf, 1, sizeof buf, a)) > 0) fwrite(buf, 1, n, b);
    fclose(a);
    return fclose(b) == 0;
}

// DDS with the DX10 header, DXGI_FORMAT_BC7_UNORM (98), one level
static void put32(uint8_t *p, uint32_t v) { memcpy(p, &v, 4); }
static int write_dds(const char *path, int w, int h, const uint8_t *data, size_t bytes) {
    uint8_t hd[4 + 124 + 20] = {0};
    memcpy(hd, "DDS ", 4);
    uint8_t *H = hd + 4;
    put32(H + 0, 124);
    put32(H + 4, 0x1 | 0x2 | 0x4 | 0x1000 | 0x80000);  // CAPS HEIGHT WIDTH PIXELFORMAT LINEARSIZE
    put32(H + 8, (uint32_t)h);
    put32(H + 12, (uint32_t)w);
    put32(H + 16, (uint32_t)bytes);
    put32(H + 24, 1);                                   // mip levels
    put32(H + 72, 32);                                  // pixel format size
    put32(H + 76, 0x4);                                 // DDPF_FOURCC
    memcpy(H + 80, "DX10", 4);
    put32(H + 104, 0x1000);                             // DDSCAPS_TEXTURE
    uint8_t *X = hd + 128;
    put32(X + 0, 98);                                   // DXGI_FORMAT_BC7_UNORM
    put32(X + 4, 3);                                    // TEXTURE2D
    put32(X + 12, 1);                                   // array size
    FILE *f = fopen(path, "wb");
    if (!f) return 0;
    fwrite(hd, 1, sizeof hd, f);
    fwrite(data, 1, bytes, f);
    return fclose(f) == 0;
}

static void convert(const char *rel) {
    char in[8192], out[8192];
    snprintf(in, sizeof in, "%s/%s", g_in, rel);
    snprintf(out, sizeof out, "%s/%s", g_out, rel);
    mkdirs(out);
    struct stat st;
    if (!stat(in, &st)) g_in_bytes += st.st_size;
    if (!is_png(rel) || !strcasecmp(rel, "textures.ini")) {
        if (strcasecmp(rel, "textures.ini") && !newer(out, in)) copy_file(in, out);
        return;
    }
    char dds[8192];
    snprintf(dds, sizeof dds, "%.*s.dds", (int)(strlen(out) - 4), out);
    if (newer(dds, in)) {
        g_skipped++;
        if (!stat(dds, &st)) g_out_bytes += st.st_size;
        return;
    }
    int w, h, n;
    uint8_t *img = stbi_load(in, &w, &h, &n, 4);
    if (!img) {
        fprintf(stderr, "no se puede leer %s\n", in);
        g_failed++;
        return;
    }
    if (w % 4 || h % 4) {  // BC7 needs whole 4x4 blocks: keep the PNG
        stbi_image_free(img);
        if (!newer(out, in)) copy_file(in, out);
        g_copied++;
        if (!stat(out, &st)) g_out_bytes += st.st_size;
        return;
    }
    size_t bw = (size_t)w / 4, bh = (size_t)h / 4, bytes = bw * bh * 16;
    uint8_t *data = malloc(bytes);
    for (size_t by = 0; by < bh; by++)
        for (size_t bx = 0; bx < bw; bx++) {
            uint8_t px[64];
            for (int y = 0; y < 4; y++) memcpy(px + y * 16, img + ((by * 4 + y) * (size_t)w + bx * 4) * 4, 16);
            bc7enc_compress_block(data + (by * bw + bx) * 16, px, &g_params);
        }
    stbi_image_free(img);
    if (write_dds(dds, w, h, data, bytes)) {
        g_conv++;
        g_out_bytes += (long long)(bytes + 148);
    } else {
        fprintf(stderr, "no se puede escribir %s\n", dds);
        g_failed++;
    }
    free(data);
}

static void *worker(void *arg) {
    (void)arg;
    for (int i; (i = atomic_fetch_add(&g_next, 1)) < g_n;) {
        convert(g_files[i]);
        int d = ++g_done;
        if (d % 200 == 0) fprintf(stderr, "  %d / %d\n", d, g_n);
    }
    return NULL;
}

// textures.ini with "X.png" -> "X.dds" where the .dds exists
static void write_ini(void) {
    char in[8192], out[8192], line[4096];
    snprintf(in, sizeof in, "%s/textures.ini", g_in);
    snprintf(out, sizeof out, "%s/textures.ini", g_out);
    FILE *a = fopen(in, "r");
    if (!a) return;
    FILE *b = fopen(out, "w");
    int changed = 0;
    while (fgets(line, sizeof line, a)) {
        char *eq = strchr(line, '='), *hash = strchr(line, '#');
        char *png = eq ? strcasestr(eq, ".png") : NULL;
        if (png && (!hash || hash > eq)) {
            char *v = eq + 1;
            while (*v == ' ' || *v == '\t') v++;
            char path[8192];
            snprintf(path, sizeof path, "%s/%.*s.dds", g_out, (int)(png - v), v);
            struct stat st;
            if (!stat(path, &st)) {
                memcpy(png, ".dds", 4);
                changed++;
            }
        }
        fputs(line, b);
    }
    fclose(a);
    fclose(b);
    fprintf(stderr, "textures.ini: %d entradas apuntan ahora a .dds\n", changed);
}

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "uso: png2dds DIR_ENTRADA DIR_SALIDA [hilos] [uber 0..4]\n");
        return 1;
    }
    g_in = argv[1];
    g_out = argv[2];
    int threads = argc > 3 ? atoi(argv[3]) : 8, uber = argc > 4 ? atoi(argv[4]) : 0;
    bc7enc_compress_block_init();
    bc7enc_compress_block_params_init(&g_params);
    g_params.m_uber_level = (uint32_t)(uber < 0 ? 0 : uber > 4 ? 4 : uber);
    mkdir(g_out, 0755);
    walk("");
    fprintf(stderr, "%d archivos, %d hilos, uber %d\n", g_n, threads, uber);
    pthread_t t[64];
    if (threads < 1) threads = 1;
    if (threads > 64) threads = 64;
    for (int i = 0; i < threads; i++) pthread_create(&t[i], NULL, worker, NULL);
    for (int i = 0; i < threads; i++) pthread_join(t[i], NULL);
    write_ini();
    fprintf(stderr, "convertidos %d, ya estaban %d, PNG copiados (no multiplos de 4) %d, fallos %d | %lld MB -> %lld MB\n",
            (int)g_conv, (int)g_skipped, (int)g_copied, (int)g_failed, (long long)g_in_bytes >> 20,
            (long long)g_out_bytes >> 20);
    return g_failed ? 2 : 0;
}
