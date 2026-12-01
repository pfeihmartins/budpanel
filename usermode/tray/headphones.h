// headphones.h - which earbuds this machine works with (qcytray and qcycodec).
//
// No address is built in: the earbuds are the ones paired in Windows whose name contains
// "MeloBuds" (else "QCY"), read from Windows' pairing list (readable by every user). An
// explicit choice wins: %ProgramData%\LdacA2dp\device.txt with "AA:BB:CC:DD:EE:FF".
#pragma once
#include <windows.h>

#include <cstdint>
#include <cstdio>
#include <string>

inline std::wstring HeadphonesAddrText(uint64_t a, wchar_t sep = L':')
{
    wchar_t b[24];
    swprintf_s(b, L"%02X%c%02X%c%02X%c%02X%c%02X%c%02X", (unsigned)(a >> 40) & 255, sep, (unsigned)(a >> 32) & 255, sep,
               (unsigned)(a >> 24) & 255, sep, (unsigned)(a >> 16) & 255, sep, (unsigned)(a >> 8) & 255, sep, (unsigned)a & 255);
    return b;
}

inline uint64_t ParseHeadphonesAddr(const wchar_t *s)
{
    uint64_t a = 0;
    int digits = 0;
    for (; *s && digits < 12; s++) {
        int v = *s >= L'0' && *s <= L'9' ? *s - L'0' : (*s | 32) >= L'a' && (*s | 32) <= L'f' ? (*s | 32) - L'a' + 10 : -1;
        if (v < 0)
            continue;   // separators
        a = a << 4 | (unsigned)v;
        digits++;
    }
    return digits == 12 ? a : 0;
}

// The earbuds' BR/EDR address, 0 if none is paired. name (optional) = their Windows name.
inline uint64_t FindHeadphones(std::wstring *name = nullptr)
{
    wchar_t pd[MAX_PATH];
    GetEnvironmentVariableW(L"ProgramData", pd, MAX_PATH);
    std::wstring choice = std::wstring(pd) + L"\\LdacA2dp\\device.txt";
    FILE *f = nullptr;
    if (_wfopen_s(&f, choice.c_str(), L"r, ccs=UTF-8") == 0 && f) {
        wchar_t line[64] = {};
        fgetws(line, 64, f);
        fclose(f);
        if (uint64_t a = ParseHeadphonesAddr(line)) {
            if (name)
                *name = L"QCY MeloBuds";
            return a;
        }
    }
    HKEY k;
    if (RegOpenKeyExW(HKEY_LOCAL_MACHINE, L"SYSTEM\\CurrentControlSet\\Services\\BTHPORT\\Parameters\\Devices", 0, KEY_READ,
                      &k) != ERROR_SUCCESS)
        return 0;
    uint64_t best = 0;
    int bestScore = 0;
    for (DWORD i = 0;; i++) {
        wchar_t sub[64];
        DWORD n = 64;
        if (RegEnumKeyExW(k, i, sub, &n, nullptr, nullptr, nullptr, nullptr) != ERROR_SUCCESS)
            break;
        char raw[256] = {};
        DWORD size = sizeof(raw) - 1;
        if (RegGetValueW(k, sub, L"Name", RRF_RT_REG_BINARY, nullptr, raw, &size) != ERROR_SUCCESS)
            continue;
        wchar_t wname[256] = {};
        MultiByteToWideChar(CP_UTF8, 0, raw, -1, wname, 255);
        std::wstring s = wname;
        int score = s.find(L"MeloBuds") != std::wstring::npos ? 2 : s.find(L"QCY") != std::wstring::npos ? 1 : 0;
        if (score > bestScore) {
            if (uint64_t a = ParseHeadphonesAddr(sub)) {
                best = a;
                bestScore = score;
                if (name)
                    *name = s;
            }
        }
    }
    RegCloseKey(k);
    return best;
}
