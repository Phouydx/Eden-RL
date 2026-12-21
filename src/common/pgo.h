// SPDX-License-Identifier: GPL-2.0-or-later
// PGO training support (v10). Compiled in only when EDEN_PGO_INSTRUMENTED is defined
// (the instrumented "gen" build); in every other build these are empty inline no-ops.
//
// Why: the LLVM profile runtime normally writes counters only at a clean process exit.
// Long sessions can end in a freeze + force-kill, so the instrumented build also
// flushes when emulation stops and every 2 minutes. Counters are reset after each
// write so the merge-mode (%m) profile file never double-counts.

#pragma once

#ifdef EDEN_PGO_INSTRUMENTED
#include <chrono>
#include <mutex>
#include <thread>

extern "C" int __llvm_profile_write_file(void);
extern "C" void __llvm_profile_reset_counters(void);

namespace Common::Pgo {

inline std::mutex& FlushMutex() {
    static std::mutex m;
    return m;
}

inline void Flush() {
    std::scoped_lock lk{FlushMutex()};
    if (__llvm_profile_write_file() == 0) {
        __llvm_profile_reset_counters();
    }
}

inline void StartPeriodicFlush() {
    static std::once_flag once;
    std::call_once(once, [] {
        std::thread([] {
            while (true) {
                std::this_thread::sleep_for(std::chrono::minutes(2));
                Flush();
            }
        }).detach();
    });
}

} // namespace Common::Pgo

#else

namespace Common::Pgo {
inline void Flush() {}
inline void StartPeriodicFlush() {}
} // namespace Common::Pgo

#endif
