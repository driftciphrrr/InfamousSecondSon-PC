// SPDX-FileCopyrightText: Copyright 2026 inFAMOUS Second Son PC port
// SPDX-License-Identifier: GPL-2.0-or-later

// The exe's entry point, before the C runtime starts. The rest of the exe is built for
// x86-64-v3 (AVX2, FMA, BMI1/2, LZCNT, MOVBE), and the game's own code uses BMI1, LZCNT, MOVBE,
// F16C and AVX (the PS4's processor has them). On a processor without those the exe died on its
// first such instruction with no window and no log (Xeon E5 v1/v2, Core 2nd-3rd generation, AMD
// FX). This file is built for plain x86-64 and uses only Windows calls: it checks the processor
// and either hands over to the C runtime or says what is missing.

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

bool Bit(int value, int bit) {
    return ((static_cast<unsigned>(value) >> bit) & 1u) != 0;
}

} // Anonymous namespace

extern "C" int InfamousEntry() {
    int r0[4]{}, r1[4]{}, r7[4]{}, r81[4]{};
    __cpuid(r0, 0);
    __cpuid(r1, 1);
    if (r0[0] >= 7) {
        __cpuidex(r7, 7, 0);
    }
    __cpuid(r81, 0x80000001);
    const int ecx1 = r1[2];
    const int ebx7 = r7[1];
    const int ecx81 = r81[2];
    // Windows saves the SSE and AVX registers on a thread switch (XCR0 bits 1 and 2).
    const bool os_avx = Bit(ecx1, 27) && (ReadXcr0() & 6) == 6;

    const Feature needed[] = {
        {L"SSE4.2", Bit(ecx1, 20)}, {L"POPCNT", Bit(ecx1, 23)},
        {L"AVX", Bit(ecx1, 28) && os_avx}, {L"AVX2", Bit(ebx7, 5) && os_avx},
        {L"FMA", Bit(ecx1, 12)},    {L"F16C", Bit(ecx1, 29)},
        {L"BMI1", Bit(ebx7, 3)},    {L"BMI2", Bit(ebx7, 8)},
        {L"LZCNT", Bit(ecx81, 5)},  {L"MOVBE", Bit(ecx1, 22)},
    };

    static wchar_t missing[256];
    int length = 0;
    for (const Feature& f : needed) {
        if (!f.present) {
            Append(missing, 256, length, length ? L", " : L"");
            Append(missing, 256, length, f.name);
        }
    }
    if (length == 0) {
        return mainCRTStartup();
    }

    static wchar_t text[1024];
    int text_length = 0;
    Append(text, 1024, text_length, L"This processor lacks instructions the game needs: ");
    Append(text, 1024, text_length, missing);
    Append(text, 1024, text_length,
           L".\n\nThe game needs an Intel Core 4th generation (Haswell) / Xeon E5 v3 or later, "
           L"or an AMD Ryzen or later.");
    MessageBoxW(nullptr, text, L"inFAMOUS Second Son", MB_OK | MB_ICONERROR);
    ExitProcess(1);
}
