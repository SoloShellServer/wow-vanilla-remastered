// The client's CVars, for the WoWVanillaRemastered addon's controls (cm-369, see the addon's design notes).
// The way in is Comfy Atmosphere's (src\cvars.cpp, GPL-3.0): two functions of this WoW.exe (1.12.1, build 5875)
// register and look up a CVar, and a CVar's value string lies at +0x20 of what they return.
#pragma once

#include <stddef.h>

bool  WcCheck();                                      // the functions are where this WoW.exe keeps them (asked once)
bool  WcLuaSettled();                                 // the client's Lua has been up for a second, its CVar table exists
void* WcLookup(const char* name);                     // 0 for a CVar not registered (also a bare Config.wtf line)
void* WcRegister(const char* name, const char* dflt); // registers it if missing; the two strings are kept for good
bool  WcRead(void* cvar, char* out, size_t cap);      // the value as the client holds it now
bool  WcWriteInPlace(void* cvar, const char* text);   // only while the value has text's length: never outgrows it
