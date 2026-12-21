// SPDX-License-Identifier: GPL-3.0-or-later
//
// eden.exe — single-file CPU-dispatching launcher for the Eden RL fork.
//
// Both core binaries (Zen 4/5 and x86-64-v3) are embedded inside this executable as
// deflate-compressed resources. On launch the launcher:
//   1. reads the CPU's actual features through CPUID (plus OS xsave state),
//   2. reads [Core] cpu_core_selection from qt-config.ini (0 auto / 1 zen4 / 2 compatible),
//   3. picks the best core the machine can run,
//   4. inflates that core into a cache folder (only the one needed, only when missing or
//      outdated), and
//   5. starts it with the original command line, propagating the exit code.
//
// Build with tools\fork\build-launcher.ps1 — the payloads are compressed and embedded by
// that script. The launcher itself must be built without any -march flags: it has to run
// on every x64 CPU, because picking the right core is its job.

#ifndef UNICODE
#define UNICODE
#endif
#ifndef _UNICODE
#define _UNICODE
#endif

#include <intrin.h>
#include <windows.h>

#include <cstdio>
#include <cstring>
#include <cwchar>
#include <new>
#include <string>

#include "payload_info.h"

// zlib inflate of one compressed payload, implemented in inflate-help.cpp
bool InflateAll(const unsigned char* src, size_t src_len, unsigned char* dst, size_t dst_len);

namespace {

struct CpuFeatures {
    bool avx2 = false;
    bool zen4 = false;
};

bool HasOsAvxSupport() {
    int regs[4]{};
    __cpuid(regs, 1);
    const bool xsave = (regs[2] & (1 << 26)) != 0;
    const bool osxsave = (regs[2] & (1 << 27)) != 0;
    const bool avx = (regs[2] & (1 << 28)) != 0;
    if (!xsave || !osxsave || !avx) {
        return false;
    }
    const unsigned long long xcr0 = _xgetbv(0);
    return (xcr0 & 0x6) == 0x6; // SSE + AVX state enabled by the OS
}

bool HasOsAvx512Support() {
    const unsigned long long xcr0 = _xgetbv(0);
    return (xcr0 & 0xE0) == 0xE0; // opmask, ZMM_Hi256, Hi16_ZMM enabled by the OS
}

CpuFeatures DetectCpu() {
    CpuFeatures out{};

    int r1[4]{};
    __cpuid(r1, 1);
    const int ecx1 = r1[2];
    const bool sse42 = (ecx1 & (1 << 20)) != 0;
    const bool popcnt = (ecx1 & (1 << 23)) != 0;
    const bool fma = (ecx1 & (1 << 12)) != 0;
    const bool f16c = (ecx1 & (1 << 29)) != 0;
    const bool movbe = (ecx1 & (1 << 22)) != 0;
    const bool aes = (ecx1 & (1 << 25)) != 0;

    int rx[4]{};
    __cpuid(rx, 0x80000001);
    const bool lzcnt = (rx[2] & (1 << 5)) != 0;

    int r7[4]{};
    __cpuidex(r7, 7, 0);
    const int ebx7 = r7[1];
    const int ecx7 = r7[2];
    const bool bmi1 = (ebx7 & (1 << 3)) != 0;
    const bool bmi2 = (ebx7 & (1 << 8)) != 0;
    const bool avx2 = (ebx7 & (1 << 5)) != 0;

    // x86-64-v3: AVX2, BMI1/2, FMA, F16C, LZCNT, MOVBE, POPCNT (plus SSE4.2 family)
    out.avx2 = sse42 && popcnt && fma && f16c && movbe && lzcnt && bmi1 && bmi2 && avx2 &&
               HasOsAvxSupport();

    if (!out.avx2) {
        return out;
    }

    // znver4 additions: AES, SHA, GFNI, VAES, VPCLMULQDQ, and the AVX-512 suite
    const bool avx512f = (ebx7 & (1 << 16)) != 0;
    const bool avx512dq = (ebx7 & (1 << 17)) != 0;
    const bool avx512ifma = (ebx7 & (1 << 21)) != 0;
    const bool avx512cd = (ebx7 & (1 << 28)) != 0;
    const bool sha = (ebx7 & (1 << 29)) != 0;
    const bool avx512bw = (ebx7 & (1 << 30)) != 0;
    const bool avx512vl = (ebx7 & (1 << 31)) != 0;

    const bool avx512vbmi = (ecx7 & (1 << 1)) != 0;
    const bool avx512vbmi2 = (ecx7 & (1 << 6)) != 0;
    const bool gfni = (ecx7 & (1 << 8)) != 0;
    const bool vaes = (ecx7 & (1 << 9)) != 0;
    const bool vpclmulqdq = (ecx7 & (1 << 10)) != 0;
    const bool avx512vnni = (ecx7 & (1 << 11)) != 0;
    const bool avx512bitalg = (ecx7 & (1 << 12)) != 0;
    const bool avx512vpopcntdq = (ecx7 & (1 << 14)) != 0;

    int r71[4]{};
    __cpuidex(r71, 7, 1);
    const bool avx512bf16 = (r71[0] & (1 << 5)) != 0;

    out.zen4 = aes && sha && gfni && vaes && vpclmulqdq && avx512f && avx512dq && avx512ifma &&
               avx512cd && avx512bw && avx512vl && avx512vbmi && avx512vbmi2 && avx512vnni &&
               avx512bitalg && avx512vpopcntdq && avx512bf16 && HasOsAvx512Support();
    return out;
}

std::wstring SelfDir() {
    wchar_t path[MAX_PATH]{};
    GetModuleFileNameW(nullptr, path, MAX_PATH);
    std::wstring s(path);
    const size_t slash = s.find_last_of(L'\\');
    return slash == std::wstring::npos ? std::wstring(L".") : s.substr(0, slash);
}

// Parses [Core] cpu_core_selection out of one qt-config.ini.
// 0 auto / 1 zen4 / 2 compatible. Missing file or key means no override.
int ParseForcedMode(const std::wstring& path) {
    FILE* f = _wfopen(path.c_str(), L"rb");
    if (!f) {
        return -1;
    }
    bool in_core = false;
    int mode = -1;
    char line[512];
    while (fgets(line, sizeof(line), f)) {
        if (line[0] == '[') {
            in_core = strncmp(line, "[Core]", 6) == 0;
            continue;
        }
        if (in_core && strncmp(line, "cpu_core_selection=", 19) == 0) {
            const int v = atoi(line + 19);
            if (v >= 0 && v <= 2) {
                mode = v;
            }
            break;
        }
    }
    fclose(f);
    return mode;
}

// Portable installs (a "user" folder next to the exe) win over %APPDATA%, matching how
// Eden itself resolves its config. Missing everywhere means auto.
int ReadForcedMode(const std::wstring& dir) {
    int mode = ParseForcedMode(dir + L"\\user\\config\\qt-config.ini");
    if (mode >= 0) {
        return mode;
    }
    wchar_t appdata[MAX_PATH]{};
    const DWORD len = GetEnvironmentVariableW(L"APPDATA", appdata, MAX_PATH);
    if (len == 0 || len >= MAX_PATH) {
        return 0;
    }
    mode = ParseForcedMode(std::wstring(appdata) + L"\\eden\\config\\qt-config.ini");
    return mode < 0 ? 0 : mode;
}

[[noreturn, maybe_unused]] void Fatal(const wchar_t* msg) {
    MessageBoxW(nullptr, msg, L"Eden RL", MB_ICONERROR | MB_OK);
    ExitProcess(1);
}

// ---------------------------------------------------------------------------
// Payload extraction
// ---------------------------------------------------------------------------

struct Payload {
    const wchar_t* resource_name;
    const wchar_t* file_name;
    const char* stamp; // content hash prefix, from payload_info.h
    unsigned long long plain_size;
};

// Instances built from the generated payload_info.h constants.
const Payload ZEN4_PAYLOAD{L"ZEN4CORE", L"eden-zen4.exe", ZEN4_STAMP, ZEN4_PLAIN_SIZE};
const Payload V3_PAYLOAD{L"V3CORE", L"eden-v3.exe", V3_STAMP, V3_PLAIN_SIZE};

// Reads the compressed resource into memory; caller frees with delete[].
unsigned char* LoadResource(const wchar_t* name, size_t& out_size) {
    HMODULE self = GetModuleHandleW(nullptr);
    HRSRC res = FindResourceW(self, name, RT_RCDATA);
    if (!res) {
        return nullptr;
    }
    HGLOBAL mem = LoadResource(self, res);
    if (!mem) {
        return nullptr;
    }
    void* ptr = LockResource(mem);
    const DWORD size = SizeofResource(self, res);
    if (!ptr || size == 0) {
        return nullptr;
    }
    unsigned char* copy = new unsigned char[size];
    memcpy(copy, ptr, size);
    out_size = size;
    return copy;
}

bool WriteFileBytes(const std::wstring& path, const unsigned char* data, size_t len) {
    HANDLE h = CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                           FILE_ATTRIBUTE_NORMAL, nullptr);
    if (h == INVALID_HANDLE_VALUE) {
        return false;
    }
    DWORD written = 0;
    const bool ok = WriteFile(h, data, static_cast<DWORD>(len), &written, nullptr) &&
                    written == len;
    CloseHandle(h);
    return ok;
}

// Extracts the payload to cache_dir if the exe or its stamp is missing/outdated.
// Returns the full path of the extracted exe, or empty on failure.
std::wstring EnsureExtracted(const Payload& payload, const std::wstring& cache_dir) {
    const std::wstring exe = cache_dir + L"\\" + payload.file_name;
    // Legacy stamps may describe a fallback exe rather than the canonical file.
    const std::wstring stamp_path = exe + L".stamp-v2";

    // Fresh enough? The stamp file holds the payload hash prefix.
    bool fresh = false;
    WIN32_FILE_ATTRIBUTE_DATA attrs{};
    if (GetFileAttributesExW(exe.c_str(), GetFileExInfoStandard, &attrs) &&
        !(attrs.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) &&
        ((static_cast<unsigned long long>(attrs.nFileSizeHigh) << 32) | attrs.nFileSizeLow) ==
            payload.plain_size) {
        if (FILE* f = _wfopen(stamp_path.c_str(), L"rb")) {
            char buf[64]{};
            const size_t n = fread(buf, 1, sizeof(buf) - 1, f);
            fclose(f);
            fresh = n > 0 && strncmp(buf, payload.stamp, strlen(payload.stamp)) == 0;
        }
    }
    if (fresh) {
        return exe;
    }

    size_t packed_size = 0;
    unsigned char* packed = LoadResource(payload.resource_name, packed_size);
    if (!packed) {
        return L"";
    }
    unsigned char* plain = new (std::nothrow) unsigned char[payload.plain_size];
    bool ok = plain != nullptr &&
              InflateAll(packed, packed_size, plain, static_cast<size_t>(payload.plain_size));
    delete[] packed;
    if (!ok) {
        delete[] plain;
        return L"";
    }

    CreateDirectoryW(cache_dir.c_str(), nullptr);

    // Write to a temp name, then move over the target so a crash mid-write never leaves
    // a truncated exe behind. If the target is locked by a running instance, fall back to
    // a unique name — better a duplicate than a failure.
    const std::wstring pid = std::to_wstring(GetCurrentProcessId());
    const std::wstring tmp = exe + L".new." + pid;
    ok = WriteFileBytes(tmp, plain, static_cast<size_t>(payload.plain_size));
    delete[] plain;
    if (!ok) {
        return L"";
    }
    if (!MoveFileExW(tmp.c_str(), exe.c_str(), MOVEFILE_REPLACE_EXISTING)) {
        const std::wstring alt = exe + L"." + pid + L".exe";
        if (MoveFileExW(tmp.c_str(), alt.c_str(), MOVEFILE_REPLACE_EXISTING)) {
            return alt;
        }
        DeleteFileW(tmp.c_str());
        return L"";
    }

    if (FILE* f = _wfopen(stamp_path.c_str(), L"wb")) {
        fwrite(payload.stamp, 1, strlen(payload.stamp), f);
        fclose(f);
    }
    return exe;
}

// Cache location: next to the exe when writable (portable), else %LOCALAPPDATA%.
std::wstring CacheDir(const std::wstring& self_dir) {
    const std::wstring beside = self_dir + L"\\.eden-rl-bin";
    CreateDirectoryW(beside.c_str(), nullptr);
    const std::wstring probe = beside + L"\\~w";
    if (FILE* f = _wfopen(probe.c_str(), L"wb")) {
        fclose(f);
        DeleteFileW(probe.c_str());
        return beside;
    }
    wchar_t local[MAX_PATH]{};
    if (GetEnvironmentVariableW(L"LOCALAPPDATA", local, MAX_PATH) > 0) {
        return std::wstring(local) + L"\\eden-rl\\bin";
    }
    return beside; // hopeless either way, but try
}

bool IsCompanionFile(const wchar_t* name) {
    if (!name || wcscmp(name, L".") == 0 || wcscmp(name, L"..") == 0) {
        return false;
    }
    const wchar_t* ext = wcsrchr(name, L'.');
    if (!ext) {
        return false;
    }
    return _wcsicmp(ext, L".dll") == 0 || _wcsicmp(ext, L".json") == 0 ||
           _wcsicmp(ext, L".yml") == 0 || _wcsicmp(ext, L".yaml") == 0 ||
           _wcsicmp(ext, L".addon64") == 0 || _wcsicmp(ext, L".ini") == 0;
}

bool SameFileOnDisk(const std::wstring& a, const std::wstring& b) {
    HANDLE ha = CreateFileW(a.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (ha == INVALID_HANDLE_VALUE) {
        return false;
    }
    HANDLE hb = CreateFileW(b.c_str(), 0, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE,
                            nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hb == INVALID_HANDLE_VALUE) {
        CloseHandle(ha);
        return false;
    }
    BY_HANDLE_FILE_INFORMATION ia{};
    BY_HANDLE_FILE_INFORMATION ib{};
    const bool same = GetFileInformationByHandle(ha, &ia) && GetFileInformationByHandle(hb, &ib) &&
                      ia.dwVolumeSerialNumber == ib.dwVolumeSerialNumber &&
                      ia.nFileIndexHigh == ib.nFileIndexHigh && ia.nFileIndexLow == ib.nFileIndexLow;
    CloseHandle(hb);
    CloseHandle(ha);
    return same;
}

void SyncCompanionFiles(const std::wstring& src_dir, const std::wstring& dst_dir) {
    if (_wcsicmp(src_dir.c_str(), dst_dir.c_str()) == 0) {
        return;
    }

    WIN32_FIND_DATAW fd{};
    HANDLE find = FindFirstFileW((dst_dir + L"\\*").c_str(), &fd);
    if (find != INVALID_HANDLE_VALUE) {
        do {
            if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 || !IsCompanionFile(fd.cFileName)) {
                continue;
            }
            const std::wstring name(fd.cFileName);
            if (GetFileAttributesW((src_dir + L"\\" + name).c_str()) == INVALID_FILE_ATTRIBUTES) {
                DeleteFileW((dst_dir + L"\\" + name).c_str());
            }
        } while (FindNextFileW(find, &fd));
        FindClose(find);
    }

    find = FindFirstFileW((src_dir + L"\\*").c_str(), &fd);
    if (find == INVALID_HANDLE_VALUE) {
        return;
    }
    do {
        if ((fd.dwFileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0 || !IsCompanionFile(fd.cFileName)) {
            continue;
        }
        const std::wstring name(fd.cFileName);
        const std::wstring src = src_dir + L"\\" + name;
        const std::wstring dst = dst_dir + L"\\" + name;
        if (SameFileOnDisk(src, dst)) {
            continue;
        }
        const bool same_drive = src.size() >= 2 && dst.size() >= 2 &&
                                src[1] == L':' && dst[1] == L':' &&
                                _wcsnicmp(src.c_str(), dst.c_str(), 2) == 0;
        if (same_drive) {
            if (GetFileAttributesW(dst.c_str()) != INVALID_FILE_ATTRIBUTES) {
                DeleteFileW(dst.c_str());
            }
            if (CreateHardLinkW(dst.c_str(), src.c_str(), nullptr)) {
                continue;
            }
        }

        WIN32_FILE_ATTRIBUTE_DATA si{};
        WIN32_FILE_ATTRIBUTE_DATA di{};
        const bool same_copy = GetFileAttributesExW(src.c_str(), GetFileExInfoStandard, &si) &&
                               GetFileAttributesExW(dst.c_str(), GetFileExInfoStandard, &di) &&
                               si.nFileSizeHigh == di.nFileSizeHigh &&
                               si.nFileSizeLow == di.nFileSizeLow &&
                               si.ftLastWriteTime.dwHighDateTime == di.ftLastWriteTime.dwHighDateTime &&
                               si.ftLastWriteTime.dwLowDateTime == di.ftLastWriteTime.dwLowDateTime;
        if (!same_copy) {
            CopyFileW(src.c_str(), dst.c_str(), FALSE);
        }
    } while (FindNextFileW(find, &fd));
    FindClose(find);
}

} // namespace

#ifdef TEST_MAIN
#include <cstdio>
int main(int argc, char** argv) {
    if (argc == 4 && strcmp(argv[1], "--test-sync") == 0) {
        wchar_t src[MAX_PATH]{}, dst[MAX_PATH]{};
        if (!MultiByteToWideChar(CP_UTF8, 0, argv[2], -1, src, MAX_PATH) ||
            !MultiByteToWideChar(CP_UTF8, 0, argv[3], -1, dst, MAX_PATH)) return 2;
        SyncCompanionFiles(src, dst);
        puts("synced");
        return 0;
    }
    (void)&ZEN4_PAYLOAD; (void)&V3_PAYLOAD; (void)&EnsureExtracted; (void)&CacheDir;
    const CpuFeatures cpu = DetectCpu();
    printf("avx2-path: %s\nzen4-path: %s\nforced-mode: %d\n", cpu.avx2 ? "yes" : "no",
           cpu.zen4 ? "yes" : "no", ReadForcedMode(SelfDir()));
    return 0;
}
#endif

#ifndef TEST_MAIN
int WINAPI WinMain(HINSTANCE, HINSTANCE, LPSTR, int) {
    const std::wstring dir = SelfDir();
    const CpuFeatures cpu = DetectCpu();
    const int mode = ReadForcedMode(dir);

    bool use_zen4 = false;
    switch (mode) {
    case 1:
        use_zen4 = true; // forced by the user — honored unconditionally
        break;
    case 2:
        use_zen4 = false;
        break;
    default:
        use_zen4 = cpu.zen4;
        break;
    }

    if (!cpu.avx2 && !use_zen4) {
        Fatal(L"This CPU does not support AVX2, which this build of Eden requires.\n"
              L"Please use upstream Eden instead.");
    }

    const Payload& payload = use_zen4 ? ZEN4_PAYLOAD : V3_PAYLOAD;
    const std::wstring cache = CacheDir(dir);
    const std::wstring exe = EnsureExtracted(payload, cache);
    if (exe.empty()) {
        Fatal(L"Eden could not unpack its emulator core.\n"
              L"Check that the drive is not full and the folder is writable.");
    }
    SyncCompanionFiles(dir, cache);

    // Pass our command line through, swapping the executable name for the core binary.
    std::wstring cmdline = L"\"" + exe + L"\"";
    const wchar_t* args = GetCommandLineW();
    if (args) {
        if (args[0] == L'"') {
            const wchar_t* end = wcschr(args + 1, L'"');
            args = end ? end + 1 : nullptr;
        } else {
            const wchar_t* end = wcschr(args, L' ');
            args = end;
        }
        if (args) {
            cmdline += args;
        }
    }

    STARTUPINFOW si{};
    si.cb = sizeof(si);
    PROCESS_INFORMATION pi{};
    // Companion files are synced into cache so exe-dir DLL side-loading beats System32
    // under SafeDllSearchMode; lpCurrentDirectory stays dir so relative paths and logs
    // resolve in the launcher's folder.
    if (!CreateProcessW(exe.c_str(), &cmdline[0], nullptr, nullptr, TRUE, 0, nullptr,
                        dir.c_str(), &si, &pi)) {
        Fatal(L"Failed to start Eden.");
    }
    CloseHandle(pi.hThread);
    WaitForSingleObject(pi.hProcess, INFINITE);
    DWORD code = 0;
    GetExitCodeProcess(pi.hProcess, &code);
    CloseHandle(pi.hProcess);
    return static_cast<int>(code);
}
#endif
