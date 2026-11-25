WoW Vanilla Remastered (cmproxy.dll) - source code
==================================================

This is the source of release cm-382. Since then, tools\proxy.py also signs what it publishes.

WoW Vanilla Remastered is the graphics mod of the SoloShell launcher (Mods tab) for the World of Warcraft 1.12.1
client (build 5875). It is a Direct3D 9 proxy: it draws water, haze and fog, sky and clouds, far land, impostors,
colour grading and more over what the client draws.

Since cm-368 it contains parts of Comfy Atmosphere by aloofbit (https://github.com/aloofbit/comfyatmosphere,
commit 3d8ac3b, GPL-3.0): the sun shadows, the volumetric light, the lamps and darker nights, the sun rays and the
grass in the wind. Because of that, WoW Vanilla Remastered as a whole is distributed under the GNU General Public
License version 3 (see LICENSE). This repository is its complete source.

Since cm-369 its settings are an in-game addon, WoWVanillaRemastered (a window under /wvr, a page under Video Options,
key bindings), in place of the list on the screen and the Ctrl+Shift keys. The addon travels inside cmproxy.dll and
the DLL writes it into Interface\AddOns at start. The way the DLL registers the CVars the addon sets is Comfy
Atmosphere's (its src\cvars.cpp), and the addon's window follows Comfy Atmosphere's addon.

Contents
- cmproxy\cmproxy.cpp, cmproxy.def, build.bat     the proxy itself
- cmproxy\comfy_bridge.cpp/.h                     drives Comfy Atmosphere's parts from the proxy's hooks (it takes
                                                  the place of Comfy's own comfyatmos.cpp, which is not used)
- cmproxy\comfy\                                  Comfy Atmosphere's source files that are used. Twelve of them are
                                                  changed, and each says so in its first lines with the date:
                                                  bodymask.cpp/.h, config.cpp/.h, grass.cpp, lampglow.cpp,
                                                  lamps.cpp, mapterrain.cpp, mapwmo.cpp, rays.cpp, volume.cpp/.h.
                                                  All changes against the original are in
                                                  CHANGES-vs-comfyatmosphere-3d8ac3b.diff.
- cmproxy\wvr_cvars.cpp/.h                        the client's CVars for the addon (after Comfy's src\cvars.cpp)
- cmproxy\addon\WoWVanillaRemastered\             the addon (Lua, XML); cmproxy\addon.rc puts it into the DLL
- cmproxy\shaders\                                the proxy's HLSL shaders (Comfy's are inside its .cpp files and
                                                  are compiled when the game starts, with Windows' d3dcompiler_47)
- tools\proxy.py, tools\cmdir.py                  compile the shaders (fxc) and put the files together as the
                                                  launcher carries them (bundle / publish)
- tools\bls.py                                    reads, disassembles and rebuilds the client's shader containers
                                                  (.bls); proxy.py imports it

Building (Windows, Visual Studio 2022 with C++, Windows 10 SDK)
1. Run cmproxy\build.bat: cmproxy\out\cmproxy.dll (32-bit, the client is x86), with the addon inside it.
2. The shaders: fxc from the Windows SDK, as tools\proxy.py lists them in SHADERS (e.g. fxc /T ps_3_0 /E main
   /Fo cmproxy_air_ps.bin air_ps.hlsl). proxy.py expects the source folder as _ClientModding\proxy or the folder
   named by the environment variable CM_PROXY_DIR.

The mod also reads data files of its own (cmproxy_*.bin: far land maps and heights, impostor atlases, the far meshes
of the largest buildings). They are made from the game's own map files by tools of the SoloShell project, are not
program code and are not in this repository.

SoloShell, 2026-11-25.
