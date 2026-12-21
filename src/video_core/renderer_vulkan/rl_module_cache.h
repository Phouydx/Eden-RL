// SPDX-License-Identifier: GPL-3.0-or-later

#pragma once

#include <cstddef>
#include <cstdint>
#include <functional>
#include <list>
#include <memory>
#include <mutex>
#include <string_view>
#include <vector>

namespace Vulkan {

// One LRU per device session. Only cached keys count against the byte budget;
// pipelines keep their immutable modules alive independently of eviction.
template <typename Module, std::size_t MaxEntries = 256, std::size_t MaxBytes = 16 * 1024 * 1024>
class RLModuleCache {
    static_assert(MaxEntries > 0);
    using Code = std::vector<std::uint32_t>;
    using Handle = std::shared_ptr<const Module>;

    struct Entry {
        std::size_t hash;
        Code code;
        Handle module;
    };

public:
    template <typename Factory>
    Handle GetOrCreate(const Code& code, Factory&& create) {
        if (code.empty() || code.size() > MaxBytes / sizeof(Code::value_type)) {
            return create();
        }
        const auto bytes = code.size() * sizeof(Code::value_type);
        const auto hash = std::hash<std::string_view>{}(
            std::string_view{reinterpret_cast<const char*>(code.data()), bytes});

        // Include creation in the critical section so simultaneous misses build only once.
        std::scoped_lock lock{mutex};
        for (auto it = entries.begin(); it != entries.end(); ++it) {
            if (it->hash == hash && it->code == code) {
                entries.splice(entries.begin(), entries, it);
                return it->module;
            }
        }
        Handle module = create();
        while (entries.size() >= MaxEntries || key_bytes > MaxBytes - bytes) {
            key_bytes -= entries.back().code.size() * sizeof(Code::value_type);
            entries.pop_back();
        }
        entries.push_front(Entry{hash, code, module});
        key_bytes += bytes;
        return module;
    }

private:
    std::mutex mutex;
    std::list<Entry> entries;
    std::size_t key_bytes{};
};

} // namespace Vulkan
