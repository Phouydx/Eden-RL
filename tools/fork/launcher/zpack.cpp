// SPDX-License-Identifier: GPL-3.0-or-later
//
// zpack — compresses a file with zlib level 9 for embedding into the launcher.
// Usage: zpack <input> <output>

#include <cstdio>
#include <cstdlib>
#include <vector>

#include "zlib.h"

int main(int argc, char** argv) {
    if (argc != 3) {
        fprintf(stderr, "usage: zpack <input> <output>\n");
        return 2;
    }
    FILE* in = fopen(argv[1], "rb");
    if (!in) {
        fprintf(stderr, "cannot open %s\n", argv[1]);
        return 1;
    }
    fseek(in, 0, SEEK_END);
    const long len = ftell(in);
    fseek(in, 0, SEEK_SET);
    if (len <= 0) {
        fprintf(stderr, "empty or unreadable input\n");
        fclose(in);
        return 1;
    }
    std::vector<unsigned char> src(static_cast<size_t>(len));
    if (fread(src.data(), 1, src.size(), in) != src.size()) {
        fprintf(stderr, "short read\n");
        fclose(in);
        return 1;
    }
    fclose(in);

    uLongf bound = compressBound(static_cast<uLong>(src.size()));
    std::vector<unsigned char> dst(bound);
    const int rc = compress2(dst.data(), &bound, src.data(), static_cast<uLong>(src.size()),
                             Z_BEST_COMPRESSION);
    if (rc != Z_OK) {
        fprintf(stderr, "compress2 failed: %d\n", rc);
        return 1;
    }

    FILE* out = fopen(argv[2], "wb");
    if (!out) {
        fprintf(stderr, "cannot write %s\n", argv[2]);
        return 1;
    }
    fwrite(dst.data(), 1, bound, out);
    fclose(out);
    printf("%s -> %s: %zu -> %lu bytes\n", argv[1], argv[2], src.size(),
           static_cast<unsigned long>(bound));
    return 0;
}
