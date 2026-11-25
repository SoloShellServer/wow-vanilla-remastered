// The client's CVars (wvr_cvars.h). Taken over from Comfy Atmosphere's src\cvars.cpp (aloofbit, GPL-3.0, commit
// 3d8ac3b), which found the two functions by disassembling the Lua RegisterCVar at 0x00488B00:
//
//   0x0063DEC0  CVar* __fastcall Lookup(const char* name)
//               0 for an unknown name, and also for an entry not registered yet (flag 0x80000000 clear at +0x1C),
//               which is what a Config.wtf line for a later CVar leaves.
//   0x0063DB90  CVar* __fastcall Register(name, help, flags, default, callback, category, arg5, cbArg), ret 0x18.
//               The Lua RegisterCVar calls Register(name, 0, 0, default, 0, 9, 0, 0) when Lookup misses; so here.
//               A Config.wtf line for the name gives the new CVar the saved value; the default stays as given.
//
// Registering as soon as the CVar table existed was too early for Comfy: it fell on the client's first frame and
// the client drew nothing after it (a white window). So it waits until the client's Lua has been up for a second,
// where an addon's RegisterCVar would be. All of it runs on the client's main thread (Present), as Lua does.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>

#include "wvr_cvars.h"

#include <cstring>
#include <deque>
#include <string>

namespace
{
    constexpr DWORD kLookup         = 0x0063DEC0;
    constexpr DWORD kRegister       = 0x0063DB90;
    constexpr DWORD kHashMask       = 0x00C4EDB8;   // -1 until the client's CVar table exists
    constexpr DWORD kCategory       = 9;            // what the Lua RegisterCVar passes
    constexpr DWORD kLuaStateGetter = 0x007040D0;   // "mov eax, [0x00CEEF74]; ret"
    constexpr DWORD kLuaState       = 0x00CEEF74;   // 0 until the client's Lua is up
    constexpr DWORD kLuaSettleMs    = 1000;

    // The first bytes of each function; -1 skips the four bytes of an absolute address.
    const int kLookupHead[]   = { 0x83, 0x3D, -1, -1, -1, -1, 0xFF, 0x53, 0x56, 0x57, 0x8B, 0xF9 };
    const int kRegisterHead[] = { 0x55, 0x8B, 0xEC, 0x51, 0x83, 0x3D, -1, -1, -1, -1, 0xFF, 0x53 };
    const int kGetterHead[]   = { 0xA1, -1, -1, -1, -1, 0xC3 };

    using LookupFn   = void* (__fastcall*)(const char* name);
    using RegisterFn = void* (__fastcall*)(const char* name, const char* help, DWORD flags, const char* dflt,
                                           void* callback, DWORD category, DWORD arg5, void* cbArg);

    std::deque<std::string> g_kept;   // names and defaults handed to Register
    int   g_checked = 0;              // 0 not asked, 1 fine, -1 another build
    DWORD g_luaSince = 0;             // GetTickCount when the Lua state was first seen, 0 while it is not there

    intptr_t Slide()
    {
        static const intptr_t slide = reinterpret_cast<intptr_t>(GetModuleHandleW(nullptr)) - 0x00400000;
        return slide;
    }

    bool SafeCopy(uintptr_t src, void* dst, size_t n)
    {
        __try { memcpy(dst, reinterpret_cast<const void*>(src), n); return true; }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }

    bool SafeWrite(uintptr_t dst, const void* src, size_t n)
    {
        __try { memcpy(reinterpret_cast<void*>(dst), src, n); return true; }
        __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
    }

    // One byte at a time, so a short string near the end of a page does not fault.
    bool SafeString(uintptr_t src, char* out, size_t cap)
    {
        __try
        {
            const char* s = reinterpret_cast<const char*>(src);
            size_t i = 0;
            for (; i + 1 < cap && s[i]; ++i)
                out[i] = s[i];
            out[i] = 0;
            return s[i] == 0;         // false when it did not fit
        }
        __except (EXCEPTION_EXECUTE_HANDLER) { out[0] = 0; return false; }
    }

    bool HeadMatches(DWORD addr, const int* head, size_t n)
    {
        unsigned char b[16] = {};
        if (n > sizeof(b) || !SafeCopy(addr + Slide(), b, n))
            return false;
        for (size_t i = 0; i < n; ++i)
            if (head[i] >= 0 && b[i] != head[i])
                return false;
        return true;
    }

    bool ValueAddress(void* cvar, DWORD* str)
    {
        *str = 0;
        return cvar && SafeCopy(reinterpret_cast<uintptr_t>(cvar) + 0x20, str, 4) && *str;
    }
}

bool WcCheck()
{
    if (g_checked == 0)
        g_checked = HeadMatches(kLookup, kLookupHead, sizeof(kLookupHead) / sizeof(int)) &&
                    HeadMatches(kRegister, kRegisterHead, sizeof(kRegisterHead) / sizeof(int)) &&
                    HeadMatches(kLuaStateGetter, kGetterHead, sizeof(kGetterHead) / sizeof(int)) ? 1 : -1;
    return g_checked > 0;
}

bool WcLuaSettled()
{
    if (!WcCheck())
        return false;
    DWORD state = 0, mask = 0xFFFFFFFF;
    if (!SafeCopy(kLuaState + Slide(), &state, 4) || !state)
    {
        g_luaSince = 0;
        return false;
    }
    if (!g_luaSince)
        g_luaSince = GetTickCount() | 1;
    if (GetTickCount() - g_luaSince < kLuaSettleMs)
        return false;
    return SafeCopy(kHashMask + Slide(), &mask, 4) && mask != 0xFFFFFFFF;
}

void* WcLookup(const char* name)
{
    if (!WcCheck())
        return nullptr;
    return reinterpret_cast<LookupFn>(kLookup + Slide())(name);
}

void* WcRegister(const char* name, const char* dflt)
{
    if (void* cv = WcLookup(name))
        return cv;
    if (!WcCheck())
        return nullptr;
    g_kept.push_back(name);
    const char* n = g_kept.back().c_str();
    g_kept.push_back(dflt);
    const char* d = g_kept.back().c_str();
    return reinterpret_cast<RegisterFn>(kRegister + Slide())(n, nullptr, 0, d, nullptr, kCategory, 0, nullptr);
}

bool WcRead(void* cvar, char* out, size_t cap)
{
    DWORD str = 0;
    if (!ValueAddress(cvar, &str))
    {
        if (cap) out[0] = 0;
        return false;
    }
    return SafeString(str, out, cap);
}

bool WcWriteInPlace(void* cvar, const char* text)
{
    const size_t len = strlen(text);
    char probe[1024];
    DWORD str = 0;
    if (len + 2 > sizeof(probe) || !ValueAddress(cvar, &str) || !SafeString(str, probe, len + 2) || strlen(probe) != len)
        return false;
    return SafeWrite(str, text, len);
}
