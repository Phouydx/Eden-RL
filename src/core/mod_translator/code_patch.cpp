// SPDX-FileCopyrightText: Copyright 2026 Eden-RL Project
// SPDX-License-Identifier: GPL-3.0-or-later

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>

#include "core/mod_translator/code_patch.h"

namespace ModTranslator {
namespace {

constexpr std::uint32_t NsoHeaderSize = 0x100;

int HexDigit(char c) {
    if (c >= '0' && c <= '9')
        return c - '0';
    if (c >= 'a' && c <= 'f')
        return c - 'a' + 10;
    if (c >= 'A' && c <= 'F')
        return c - 'A' + 10;
    return -1;
}

std::optional<std::vector<std::uint8_t>> ParseHexBytes(std::string_view text) {
    if (text.empty() || text.size() % 2 != 0)
        return std::nullopt;
    std::vector<std::uint8_t> out;
    out.reserve(text.size() / 2);
    for (std::size_t i = 0; i < text.size(); i += 2) {
        const int hi = HexDigit(text[i]);
        const int lo = HexDigit(text[i + 1]);
        if (hi < 0 || lo < 0)
            return std::nullopt;
        out.push_back(static_cast<std::uint8_t>(hi << 4 | lo));
    }
    return out;
}

std::string Unescape(std::string_view in) {
    std::string out;
    for (std::size_t i = 0; i < in.size(); ++i) {
        if (in[i] != '\\' || i + 1 == in.size()) {
            out += in[i];
            continue;
        }
        switch (in[++i]) {
        case 'a':
            out += '\a';
            break;
        case 'b':
            out += '\b';
            break;
        case 'f':
            out += '\f';
            break;
        case 'n':
            out += '\n';
            break;
        case 'r':
            out += '\r';
            break;
        case 't':
            out += '\t';
            break;
        case 'v':
            out += '\v';
            break;
        default:
            out += in[i];
            break;
        }
    }
    return out;
}

} // Anonymous namespace

std::string NormalizeBuildId(std::string_view text) {
    std::string out;
    for (const char c : text) {
        if (HexDigit(c) < 0)
            break;
        out += static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    }
    const auto last = out.find_last_not_of('0');
    out.resize(last == std::string::npos ? 0 : last + 1);
    return out;
}

std::optional<CodePatch> ReadIps(std::span<const std::uint8_t> data, std::string_view build_id) {
    const auto starts = [&](std::string_view magic) {
        return data.size() >= magic.size() && std::equal(magic.begin(), magic.end(), data.begin());
    };
    const bool ips32 = starts("IPS32");
    if (!ips32 && !starts("PATCH"))
        return std::nullopt;

    const std::size_t offset_size = ips32 ? 4 : 3;
    const std::string_view eof = ips32 ? "EEOF" : "EOF";
    CodePatch patch{NormalizeBuildId(build_id), {}};

    std::size_t pos = 5;
    const auto remaining = [&] { return data.size() - pos; };
    const auto read_be = [&](std::size_t count) {
        std::uint32_t value = 0;
        for (std::size_t i = 0; i < count; ++i)
            value = value << 8 | data[pos++];
        return value;
    };

    while (remaining() >= offset_size) {
        if (std::equal(eof.begin(), eof.end(), data.subspan(pos).begin()))
            return patch;
        const std::uint32_t offset = read_be(offset_size);
        if (remaining() < 2)
            return std::nullopt;
        std::size_t size = read_be(2);
        const bool rle = size == 0;
        if (rle) {
            if (remaining() < 3)
                return std::nullopt;
            size = read_be(2);
        } else if (remaining() < size) {
            return std::nullopt;
        }
        // Changes to the NSO header itself are meaningless once the module is loaded.
        for (std::size_t i = 0; i < size; ++i) {
            const std::uint64_t at = std::uint64_t{offset} + i;
            if (at >= NsoHeaderSize && at <= 0xFFFFFFFFu)
                patch.bytes[static_cast<std::uint32_t>(at) - NsoHeaderSize] =
                    data[rle ? pos : pos + i];
        }
        pos += rle ? 1 : size;
    }
    return std::nullopt; // no end marker: truncated file
}

std::optional<CodePatch> ReadPchtxt(std::string_view text) {
    CodePatch patch;
    std::int64_t shift = 0;
    bool little_endian = false;
    bool in_section = false;
    bool enabled = false;

    while (!text.empty()) {
        const auto end = text.find('\n');
        std::string_view line = text.substr(0, end);
        text.remove_prefix(end == std::string_view::npos ? text.size() : end + 1);
        if (!line.empty() && line.back() == '\r')
            line.remove_suffix(1);

        if (line.starts_with("//") || line.starts_with("#"))
            continue;
        if (line.starts_with("@stop"))
            break;
        if (line.starts_with("@nsobid-")) {
            patch.build_id = NormalizeBuildId(line.substr(8));
        } else if (line.starts_with("@enabled")) {
            in_section = enabled = true;
        } else if (line.starts_with("@disabled")) {
            in_section = true;
            enabled = false;
        } else if (line.starts_with("@flag offset_shift ")) {
            shift = std::strtoll(std::string{line.substr(19)}.c_str(), nullptr, 0);
        } else if (line.starts_with("@little-endian")) {
            little_endian = true;
        } else if (line.starts_with("@big-endian")) {
            little_endian = false;
        } else if (!line.starts_with("@") && in_section) {
            if (line.size() < 11) { // a short line ends the section, as in IPSwitchCompiler
                in_section = false;
                continue;
            }
            if (!enabled)
                continue;
            const auto offset_bytes = ParseHexBytes(line.substr(0, 8));
            if (!offset_bytes)
                return std::nullopt;
            std::int64_t offset = 0;
            for (const auto byte : *offset_bytes)
                offset = offset << 8 | byte;
            offset += shift - NsoHeaderSize;

            std::vector<std::uint8_t> value;
            if (line[9] == '"') {
                std::size_t close = line.find('"', 10);
                while (close != std::string_view::npos && line[close - 1] == '\\')
                    close = line.find('"', close + 1);
                if (close == std::string_view::npos)
                    return std::nullopt;
                const auto string = Unescape(line.substr(10, close - 10));
                value.assign(string.begin(), string.end());
            } else {
                const auto stop = line.find_first_of(" /\t", 9);
                const auto parsed =
                    ParseHexBytes(line.substr(9, stop == std::string_view::npos ? stop : stop - 9));
                if (!parsed)
                    return std::nullopt;
                value = *parsed;
                if (little_endian)
                    std::reverse(value.begin(), value.end());
            }
            for (std::size_t i = 0; i < value.size(); ++i) {
                const std::int64_t at = offset + static_cast<std::int64_t>(i);
                if (at >= 0 && at <= 0xFFFFFFFFll)
                    patch.bytes[static_cast<std::uint32_t>(at)] = value[i];
            }
        }
    }
    if (patch.build_id.empty())
        return std::nullopt;
    return patch;
}

std::string WritePchtxt(const CodePatch& patch, std::string_view title) {
    std::string out = "@nsobid-" + patch.build_id + "\n@flag offset_shift 0x100\n\n// ";
    out.append(title);
    out += "\n@enabled\n";
    char buffer[16];
    for (auto it = patch.bytes.begin(); it != patch.bytes.end();) {
        std::uint32_t next = it->first;
        std::snprintf(buffer, sizeof(buffer), "%08X ", next);
        out += buffer;
        // One instruction per line keeps the file readable and easy to compare.
        do {
            std::snprintf(buffer, sizeof(buffer), "%02X", it->second);
            out += buffer;
            ++it;
            ++next;
        } while (it != patch.bytes.end() && it->first == next && next % 4 != 0);
        out += '\n';
    }
    return out + "@stop\n";
}

std::optional<std::string> ReadNsoBuildId(std::span<const std::uint8_t> data) {
    constexpr std::string_view magic = "NSO0";
    if (data.size() < NsoHeaderSize || !std::equal(magic.begin(), magic.end(), data.begin()))
        return std::nullopt;
    std::string hex;
    char buffer[4];
    for (std::size_t i = 0x40; i < 0x60; ++i) {
        std::snprintf(buffer, sizeof(buffer), "%02x", data[i]);
        hex += buffer;
    }
    return NormalizeBuildId(hex);
}

} // namespace ModTranslator
