#define STB_IMAGE_IMPLEMENTATION
#include "stb_image.h"
#define STB_IMAGE_WRITE_IMPLEMENTATION
#include "stb_image_write.h"

#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>

int main(int argc, char **argv) {
    if (argc < 3) {
        fprintf(stderr, "usage: img2icon <in.png|jpg> <out_256.jpg>\n");
        return 1;
    }
    int w = 0, h = 0, ch = 0;
    unsigned char *src = stbi_load(argv[1], &w, &h, &ch, 3);
    if (!src || w <= 0 || h <= 0) {
        fprintf(stderr, "ERROR: failed to decode icon image\n");
        return 1;
    }
    unsigned char *dst = (unsigned char *)malloc(256 * 256 * 3);
    if (!dst) {
        stbi_image_free(src);
        return 1;
    }
    for (int y = 0; y < 256; y++) {
        float sy = ((float)y + 0.5f) * (float)h / 256.0f - 0.5f;
        int y0 = (int)sy;
        if (y0 < 0) y0 = 0;
        int y1 = y0 + 1 < h ? y0 + 1 : y0;
        float fy = sy - (float)y0;
        if (fy < 0.0f) fy = 0.0f;
        for (int x = 0; x < 256; x++) {
            float sx = ((float)x + 0.5f) * (float)w / 256.0f - 0.5f;
            int x0 = (int)sx;
            if (x0 < 0) x0 = 0;
            int x1 = x0 + 1 < w ? x0 + 1 : x0;
            float fx = sx - (float)x0;
            if (fx < 0.0f) fx = 0.0f;
            for (int c = 0; c < 3; c++) {
                float p00 = src[(y0 * w + x0) * 3 + c];
                float p10 = src[(y0 * w + x1) * 3 + c];
                float p01 = src[(y1 * w + x0) * 3 + c];
                float p11 = src[(y1 * w + x1) * 3 + c];
                float v = (p00 * (1.0f - fx) + p10 * fx) * (1.0f - fy) +
                          (p01 * (1.0f - fx) + p11 * fx) * fy;
                int iv = (int)(v + 0.5f);
                dst[(y * 256 + x) * 3 + c] = (unsigned char)(iv < 0 ? 0 : iv > 255 ? 255 : iv);
            }
        }
    }
    int ok = stbi_write_jpg(argv[2], 256, 256, 3, dst, 92);
    free(dst);
    stbi_image_free(src);
    if (!ok) {
        fprintf(stderr, "ERROR: failed to write 256x256 JPEG icon\n");
        return 1;
    }
    return 0;
}
