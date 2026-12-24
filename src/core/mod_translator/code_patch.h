// SPDX-FileCopyrightText: Copyright 2026 Eden-RL Project
// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstdint>
#include <map>
#include <optional>
#include <span>
#include <string>
#include <string_view>
#include <vector>

namespace ModTranslator {

// Lower-case hex without trailing zero padding, so 20-byte and 32-byte spellings compare equal.
std::string NormalizeBuildId(std::string_view text);

// A set of byte changes to one program module. Keys are offsets from the module's load address,
// i.e. without the 0x100 NSO header that .ips files count.
struct CodePatch {
    std::string build_id;
    std::map<std::uint32_t, std::uint8_t> bytes;
};

std::optional<CodePatch> ReadIps(std::span<const std::uint8_t> data, std::string_view build_id);

// Same rules as FileSys::IPSwitchCompiler: only @enabled sections count.
std::optional<CodePatch> ReadPchtxt(std::string_view text);

std::string WritePchtxt(const CodePatch& patch, std::string_view title);

// Reads the build ID of an NSO, or nothing if the data is not an NSO.
std::optional<std::string> ReadNsoBuildId(std::span<const std::uint8_t> data);

} // namespace ModTranslator
