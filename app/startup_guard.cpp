// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

// The exe's entry point, before the C runtime starts. The rest of the exe is built for
// x86-64-v3 (AVX2, FMA, BMI2), and on a processor without those it would die on its first such
// instruction with no window and no log. This file is built for plain x86-64 and uses only
// Windows calls: it checks the processor first and either hands over to the C runtime, starts
// the compatibility build (InfamousSecondSon-compat.exe, built for x86-64-v2) when one sits next
// to the exe, or says what is missing.

#include <intrin.h>
#include <windows.h>

extern "C" int mainCRTStartup();

namespace {

unsigned long long ReadXcr0() {
    unsigned int lo = 0, hi = 0;
    __asm__ volatile("xgetbv" : "=a"(lo), "=d"(hi) : "c"(0));
    return (static_cast<unsigned long long>(hi) << 32) | lo;
}

struct Feature {
    const wchar_t* name;
    bool present;
};

void Append(wchar_t* out, int capacity, int& length, const wchar_t* text) {
    while (*text && length < capacity - 1) {
        out[length++] = *text++;
    }
    out[length] = 0;
}

/// Starts the compatibility build next to this exe with the same arguments. False if there is
/// none or it could not start.
bool StartCompatBuild() {
    wchar_t path[MAX_PATH * 2];
    const DWORD length = GetModuleFileNameW(nullptr, path, MAX_PATH * 2);
    if (length == 0 || length >= MAX_PATH * 2 - 16) {
        return false;
    }
    int slash = static_cast<int>(length);
    while (slash > 0 && path[slash - 1] != L'\\') {
        --slash;
    }
    int end = slash;
    Append(path, MAX_PATH * 2, end, L"InfamousSecondSon-compat.exe");
    // Not this exe itself (a compat build renamed to the main name would loop).
    wchar_t self[MAX_PATH * 2];
    GetModuleFileNameW(nullptr, self, MAX_PATH * 2);
    if (lstrcmpiW(self, path) == 0) {
        return false;
    }
    if (GetFileAttributesW(path) == INVALID_FILE_ATTRIBUTES) {
        return false;
    }
    // The command line without this exe's own name.
    const wchar_t* args = GetCommandLineW();
    if (*args == L'"') {
        ++args;
        while (*args && *args != L'"') {
            ++args;
        }
        if (*args) {
            ++args;
        }
    } else {
        while (*args && *args != L' ' && *args != L'\t') {
            ++args;
        }
    }
    static wchar_t command[32768];
    int command_length = 0;
    Append(command, 32768, command_length, L"\"");
    Append(command, 32768, command_length, path);
    Append(command, 32768, command_length, L"\"");
    Append(command, 32768, command_length, args);
    path[slash] = 0;
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION process{};
    if (!CreateProcessW(nullptr, command, nullptr, nullptr, FALSE, 0, nullptr, path, &startup,
                        &process)) {
        return false;
    }
    CloseHandle(process.hThread);
    CloseHandle(process.hProcess);
    return true;
}

} // Anonymous namespace

extern "C" int InfamousEntry() {
    int r1[4]{}, r7[4]{}, r81[4]{};
    __cpuid(r1, 0);
    const int max_leaf = r1[0];
    __cpuid(r1, 1);
    if (max_leaf >= 7) {
        __cpuidex(r7, 7, 0);
    }
    __cpuid(r81, 0x80000001);
    const unsigned ecx1 = static_cast<unsigned>(r1[2]);
    const unsigned ebx7 = static_cast<unsigned>(r7[1]);
    const unsigned ecx81 = static_cast<unsigned>(r81[2]);
    const bool osxsave = (ecx1 >> 27) & 1;
    // Windows saves the SSE and AVX registers on a thread switch (XCR0 bits 1 and 2).
    const bool os_avx = osxsave && (ReadXcr0() & 6) == 6;

    // x86-64-v2, and AVX, which the game's own code uses (the PS4's processor has it).
    const Feature base[] = {
        {L"SSE3", (ecx1 >> 0) & 1},     {L"SSSE3", (ecx1 >> 9) & 1},
        {L"SSE4.1", (ecx1 >> 19) & 1},  {L"SSE4.2", (ecx1 >> 20) & 1},
        {L"POPCNT", (ecx1 >> 23) & 1},  {L"CMPXCHG16B", (ecx1 >> 13) & 1},
        {L"AVX", ((ecx1 >> 28) & 1) && os_avx},
    };
    // The rest of x86-64-v3.
    const Feature v3[] = {
        {L"AVX2", (ebx7 >> 5) & 1}, {L"FMA", (ecx1 >> 12) & 1},  {L"F16C", (ecx1 >> 29) & 1},
        {L"BMI1", (ebx7 >> 3) & 1}, {L"BMI2", (ebx7 >> 8) & 1},  {L"LZCNT", (ecx81 >> 5) & 1},
        {L"MOVBE", (ecx1 >> 22) & 1},
    };

    static wchar_t missing[512];
    int length = 0;
    bool base_ok = true;
    for (const Feature& f : base) {
        if (!f.present) {
            base_ok = false;
            Append(missing, 512, length, length ? L", " : L"");
            Append(missing, 512, length, f.name);
        }
    }
    bool v3_ok = true;
    for (const Feature& f : v3) {
        if (!f.present) {
            v3_ok = false;
            if (base_ok) {
                Append(missing, 512, length, length ? L", " : L"");
                Append(missing, 512, length, f.name);
            }
        }
    }

#ifdef INFAMOUS_CPU_COMPAT
    v3_ok = true; // This build needs only the base set.
#endif
    if (base_ok && v3_ok) {
        return mainCRTStartup();
    }
    if (base_ok && StartCompatBuild()) {
        ExitProcess(0);
    }

    static wchar_t text[1024];
    int text_length = 0;
    if (base_ok) {
        Append(text, 1024, text_length,
               L"This processor lacks instructions this build of the game needs: ");
        Append(text, 1024, text_length, missing);
        Append(text, 1024, text_length,
               L".\n\nPut InfamousSecondSon-compat.exe (from the same download) next to "
               L"InfamousSecondSon.exe and start the game again: it is started automatically "
               L"on processors like this one.");
    } else {
        Append(text, 1024, text_length,
               L"This processor can't run the game. It lacks: ");
        Append(text, 1024, text_length, missing);
        Append(text, 1024, text_length,
               L".\n\nThe game's own code needs AVX (the PS4's processor has it): Intel Core "
               L"2nd generation (Sandy Bridge) or later, or AMD FX / Ryzen or later.");
    }
    MessageBoxW(nullptr, text, L"inFAMOUS Second Son", MB_OK | MB_ICONERROR);
    ExitProcess(1);
}
