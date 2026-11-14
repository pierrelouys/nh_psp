/* Mutation fuzz of vp8fast under ASan/UBSan.  usage: fuzz file.webp... */
#include "../src/vp8fast.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
int main(int argc, char **argv) {
    unsigned long runs = 0, ok = 0; srand(1);
    for (int a = 1; a < argc; ++a) {
        FILE *f = fopen(argv[a], "rb"); fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
        unsigned char *d = malloc(n), *m = malloc(n); if (fread(d, 1, n, f) != (size_t)n) return 2; fclose(f);
        for (int it = 0; it < 600; ++it) {
            long len = n; memcpy(m, d, n);
            int flips = 1 + rand() % 8;
            for (int k = 0; k < flips; ++k) m[rand() % n] ^= (unsigned char)(1u << (rand() % 8));
            if (it % 3 == 0) len = 1 + rand() % n;                    /* truncation */
            if (it % 7 == 0 && n > 40) { m[20 + rand() % 12] = (unsigned char)rand(); }
            Vp8WebpInfo info; Vp8Frame fr;
            if (vp8f_webp_info(m, (size_t)len, &info) && info.width * (long)info.height < 4000000) {
                ++runs; if (vp8f_decode(info.vp8, info.vp8_size, it & 1, &fr)) { ++ok; vp8f_free(&fr); }
            }
        }
        free(d); free(m);
    }
    printf("fuzz runs=%lu decoded=%lu (no crashes/UB)\n", runs, ok); return 0;
}
