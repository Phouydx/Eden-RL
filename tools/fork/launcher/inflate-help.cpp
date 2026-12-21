// SPDX-License-Identifier: GPL-3.0-or-later
//
// Thin wrapper over zlib's uncompress() for the launcher's payload extraction.

#include <cstddef>

#include "zlib.h"

namespace {

// Inflates the full src buffer into dst, expecting exactly dst_len bytes out.
bool InflateAllImpl(const unsigned char* src, size_t src_len, unsigned char* dst,
                    size_t dst_len) {
    uLongf out = static_cast<uLongf>(dst_len);
    const int rc = uncompress(dst, &out, src, static_cast<uLong>(src_len));
    return rc == Z_OK && out == dst_len;
}

} // namespace

// The launcher calls this through a plain namespace-less forward declaration;
// keep the linkage simple and C++-mangled in both places.
bool InflateAll(const unsigned char* src, size_t src_len, unsigned char* dst, size_t dst_len) {
    return InflateAllImpl(src, src_len, dst, dst_len);
}
