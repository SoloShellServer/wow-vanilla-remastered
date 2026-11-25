// cmproxy.dll: sits between WoW.exe (1.12) and the real Direct3D 9 (DXVK as d3d9.dll next to the
// exe, or the system's). RESEARCH BUILD of the Client Modding topic.
//
// How it gets in: a line in dlls.txt that names it (since 2026-10-12 "cmproxy\cmproxy.dll": the DLL, its
// shaders, its settings and its log lie together in the folder cmproxy of the game folder - every
// path below is taken from where this DLL itself lies). ssloader.dll loads it at the client's start and
// calls the export Load, which bends the exe's import of LoadLibraryA: when the client asks for
// "d3d9.dll" it is handed this DLL, takes Direct3DCreate9 from it, and that function loads the real
// d3d9.dll. Nothing next to the exe is replaced - the launcher moves a foreign d3d9.dll aside before
// every start when its DXVK switch is on (packsCore.ts guardMod), which is why the first cut of this
// proxy (itself named d3d9.dll, DXVK renamed dxvk_d3d9.dll) could not be used in a played client.
//
// Stage 1: pass everything through and, on request, write down what the client draws
//          (cmproxy.log, cmproxy_frame_<n>.txt).
// Stage 2: draw the terrain water with shaders of its own. For every draw whose pixel shader is the
//          client's ocean shader the proxy
//            - once per frame copies the picture so far and the depth buffer into textures,
//            - binds its own vertex and pixel shader (files next to this DLL) and hands them the
//              matrices, the sun, the fog and those two textures plus a wave normal map,
//            - puts the client's state back afterwards.
// Settings come from cmproxy.ini next to this DLL (see ReadSettings).
//
// The file is re-read while the game runs (about twice a second). Keys switch while playing: one
// ([water] toggleKey, default Scroll Lock) everything of the proxy off and on again, and one per
// effect ([keys], default Ctrl + Shift + F1..F8). A list on the screen says what is on.
//
// How it hooks: Direct3DCreate9 is the only export WoW.exe asks for (LoadLibraryA through its import
// table, then its own lazily bound GetProcAddress pointer at 0x88249C, both in the function at
// 0x598E40). The IDirect3D9 and IDirect3DDevice9 objects stay the real ones; their vtable pointer is
// swapped for a copy in which the methods of interest point here. No COM wrapper classes, so every
// other object (textures, surfaces) and every unhooked method behaves exactly as before.
#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <initguid.h>
#include <d3d9.h>
#include <math.h>
#include <stdio.h>
#include <stdarg.h>
#include <stdlib.h>
#include <string.h>
#include <wchar.h>
#include <intrin.h>
#include <psapi.h>
#include <algorithm>
#include <unordered_map>
#include <unordered_set>
#include <vector>
#include "comfy_bridge.h"     // the parts of Comfy Atmosphere built in (comfy\, GPL-3.0; 2026-10-19, the Comfy design notes)
#include "comfy/mapmemory.h"  // what Comfy's map from the files holds, for [log] memory = 3 (2026-10-27)
#include "wvr_cvars.h"        // the client's CVars, for the WoWVanillaRemastered addon's controls (cm-369, the addon's design notes)

// ---- vtable slots (d3d9.h order) ----
enum { D3D_GetAdapterIdentifier = 5, D3D_CreateDevice = 16 };
enum {
	DEV_Reset = 16, DEV_Present = 17, DEV_CreateTexture = 23, DEV_CreateVertexBuffer = 26, DEV_CreateIndexBuffer = 27,
	DEV_CreateDepthStencilSurface = 29, DEV_StretchRect = 34, DEV_SetRenderTarget = 37,
	DEV_SetDepthStencilSurface = 39, DEV_BeginScene = 41, DEV_EndScene = 42, DEV_Clear = 43,
	DEV_SetTransform = 44, DEV_SetViewport = 47, DEV_SetMaterial = 49, DEV_SetLight = 51, DEV_LightEnable = 53,
	DEV_SetRenderState = 57, DEV_SetTexture = 65, DEV_SetTextureStageState = 67, DEV_SetSamplerState = 69,
	DEV_DrawPrimitive = 81, DEV_DrawIndexedPrimitive = 82, DEV_DrawPrimitiveUP = 83,
	DEV_DrawIndexedPrimitiveUP = 84, DEV_SetVertexDeclaration = 87, DEV_SetFVF = 89,
	DEV_CreateVertexShader = 91, DEV_SetVertexShader = 92, DEV_SetVertexShaderConstantF = 94, DEV_SetStreamSource = 100,
	DEV_SetIndices = 104, DEV_CreatePixelShader = 106, DEV_SetPixelShader = 107, DEV_SetPixelShaderConstantF = 109,
	// How much of a table is copied. The COM methods (119 for the device, 134 with the Ex interface,
	// 17 or 22 for IDirect3D9) are followed by the object's other virtual functions - in a GCC build
	// (DXVK) the destructors come right after them and Release() calls them through the table. A copy
	// that ended with the COM methods crashed at the first Release (run cm-030). Copying further than
	// the real table only copies bytes nobody calls.
	DEV_VTABLE_SIZE = 256, D3D_VTABLE_SIZE = 64,
};
#define FOURCC_INTZ ((D3DFORMAT)MAKEFOURCC('I', 'N', 'T', 'Z'))
#define FOURCC_RESZ ((D3DFORMAT)MAKEFOURCC('R', 'E', 'S', 'Z'))
#define RESZ_CODE 0x7FA05000u
#define TUNES 28

static HMODULE g_self;
static HMODULE g_real;
static bool g_realIsDxvk;
static char g_dir[MAX_PATH];
static char g_ini[MAX_PATH];
static FILETIME g_iniTime;
static FILE* g_log;
static FILE* g_frameLog;

// ---- settings ----
static int g_captureEvery = 0;   // write down one frame every N presents (0 = never)
static int g_captureMax = 8;     // at most this many frame files
static int g_captures;
static int g_dumpVerts;          // [log] dumpVerts: write down the vertices of this many water draws
static int g_skyLog;             // [log] sky: every so many frames the sky dome's make-up is written down (research)
static int g_terrainEvery;       // [log] terrain: every so many frames one frame's terrain chunks are counted (research)
static int g_perfEvery;          // [log] perf: every so many frames a table of what the frame's parts cost (see "What a frame costs"); 0 = off
static int g_logMemory = 1;      // [log] memory: 1 = the game's address space every 600 frames (see MemoryReport); 0 = off
static int g_profEvery;          // [log] prof: seconds between reports of where the client's thread spends its time (see ProfThread); 0 = off
static int g_water = 0;          // 1 = draw terrain water with the proxy's shaders
static int g_debugMode = 0;      // handed to the pixel shader (what to show instead of the water)
// How the pixel shader gets the depth buffer (measured 2026-10-09, DXVK 3.1.1 on an NVIDIA card):
//   1 (default) = the client's own depth buffer is made an INTZ texture when the client creates it
//       and is bound as it is - no copy, any graphics card, but only without multisampling. With
//       multisampling the client draws into the back buffer's own depth buffer, which cannot be a
//       texture; then the proxy falls back to the copy below, frame by frame.
//   0 = always the "RESZ" copy into an INTZ texture. DXVK honours RESZ only when it reports an AMD
//       card (dxvk.conf: d3d9.customVendorId = 1002); otherwise the copy silently stays empty.
// StretchRect from the depth buffer is refused (D3DERR_INVALIDCALL).
static int g_depthMode = 1;
static int g_geometry = 1;       // [water] geometry: 1 = waves as real geometry on a finer grid of the proxy's own, 0 = in the lighting only
static float g_tune[TUNES];      // numbers for the shaders, [water] tune0..tune19 (tools\proxy.py says what each is)
static int g_spectrum = 1;       // [water] spectrum: 1 = the wave spectrum and the glint of the sun's or the moon's disc (cut 7, see "the wave spectrum"), 0 = the water as until cm-347
static float g_specTune[14] = { 2.5f, 4.0f, 0.35f, 0.004f, 0.003f, 0.0004f, 0.5f, 50.0f, 0.6f, 8.0f, 4.0f, 4.37f, 0.75f, 150.0f };   // [water] sunSize, moonSize, longLight, chopA, chopB, rough, sparkle, wind, moonLight, spreadA, spreadB, clearDepth, clear, clearReach
static int g_far = 0;            // [far] enable: 1 = the proxy shades the client's far-terrain mesh itself (research)
static int g_air = 0;            // [air] enable: 1 = a pass over the finished world lays low haze over it that glows toward the sun (research)
static int g_farWaterMap = 1;    // [far] waterMap: 1 = the far land is water only where the terrain tiles have water, at its own height (see FarWater); 0 = everything below height 0, as until 2026-10-15
static int g_farTilesTest = 0;   // [far] tiles, for test runs: that many far tiles whatever the reach (3 = the game's own choice behind the proxy's far plane); 0 = by the reach (see FarTiles)
static int g_farHd = 1;          // [far] hd: 1 = the HD tiles (Blackrock Mountain, tools\hdtiles.py) stand in place of the coarse far mesh at the .adt's own detail (see HdDraw); 0 = the far mesh there too
static int g_farHdTest = 0;      // [far] hdTest, for test runs: 1 = the HD tiles in a signal colour (cyan), 2 = their picture alone (no light, no fog)
static int g_farCover = 1;       // [far] cover: 1 = where the client has not made its chunk of ground yet, the far land hides the buildings and trees behind it (see MadePrepare); 0 = it lies behind all of the world, as until cm-374
static int g_farCoverTest = 0;   // [far] coverTest, for test runs: 1 = the far land in signal colours - red where it covers (no chunk of the client's), green where the client has its chunk, blue beyond the world's end
static int g_testDropLand = 0;   // [test] dropLand = D, for test runs of [far] cover: the client's terrain chunks farther than D yards are not drawn, and the far land counts them as not made - the state of a fast flight, at a standing camera
static int g_farHdLand = 1;      // [far] hdLand: 1 = the HD far land - the tiles round the camera at the .adt's own heights in place of the .wdl mesh (see HfDraw); 0 = the .wdl mesh as until cm-362
static int g_farHdRing = 6;      // [far] hdRing: how many tiles round the camera's tile (1..6; the ground map's ring holds 7, the seventh loads ahead)
static float g_farHdFull = 2500.0f; // [far] hdFull: up to how many yards a tile is drawn with a corner every 4.17 yards; farther every 8.33
static int g_cloudLod = 0;       // [sky] cloudLod, research: 2..4 = the console variable SkyCloudLOD is taken up to that level (see SkyCloudDetail)
static int g_dome = 0;           // [sky] dome: 1 = the sky's colour is worked out for every pixel, with the sun's light in it (see DomeBegin)
static float g_domeTune[4] = { 1.0f, 1.0f, 5.0f, 1.0f };   // [sky] domeGlow, domeArch, domeSmooth, domeGrain
static float g_domeSoft[2] = { 0.5f, 0.6f };   // [sky] domeSoft, domeTop: the sun's light goes onto the sky in full up to domeSoft, above it softly up to domeTop (dome_ps.hlsl SoftOnto); domeSoft 0 = cut off at white as until cm-375
static int g_clouds = 0;         // [sky] clouds: 1 = the proxy's own clouds, a layer with depth, in place of the client's flat sheet (see CloudPass)
static float g_cloudTune[10] = { 1.0f, 1.0f, 600.0f, 1100.0f, 0.5f, 10.0f, 4.0f, 1.0f, 1.0f, 7000.0f };   // [sky] cloudCover, cloudDensity, cloudBase, cloudTop, cloudTint, cloudWind, cloudPart, cloudSize, cloudLight, cloudFade
static float g_cloudChange = 240.0f;   // [sky] cloudChange: over so many seconds the clouds follow another zone's cloud data (see CloudPass)
static int g_shadows = 0;        // [sky] shadows: 1 = the proxy's clouds throw shadows on the land (only with [sky] clouds; see AirPass)
static float g_shadowDark = 0.45f;   // [sky] shadowDark: how dark a full shadow is
static int g_ao = 0, g_hills = 0;   // [shade] ao, hills: tests, see the shade module
static int g_aoHalf = 1;          // [shade] aoHalf: 1 = the corners worked out at half the picture's size (a quarter of the GPU's work), 0 = at its own size as until then (2026-10-19, the 60 fps)
static int g_aoSmooth = 1;        // [shade] aoSmooth: with aoHalf, 1 = the half size evened out before it is laid (shade_ps.hlsl Smooth; the owner's grass flicker, 2026-10-27), 0 = as cm-374..cm-380
static int g_sm = 0;             // [shadow] enable: 1 = the sun's shadows by a shadow map (see ShadowRender)
static int g_smDump, g_smDumpSeen;   // [shadow] dump: a new number = one picture of the sun's far depth picture (see ShadowDump)
static int g_readable = 1;         // [shadow] readable: the client's buffers for refilling are made without "write only" (see H_CreateVertexBuffer)
static float g_smTune[16] = { 150.0f, 4096.0f, 0.30f, 1.5f, 0.10f, 0.0f, 1.0f, 25.0f, 0.0f, 0.0f, 0.0f, 1.0f, 1.0f, 150.0f, 25.0f, 1.0f };   // [shadow] range, size, dark, soft, bias, log, landCasts, near, blob, turned, what, casters, baked, around, lowest, moon
static float g_vsConst[256][4];  // the vertex shader constants as the client last set them
static UINT g_vsBonesTop;        // one past the last register of the bones the client last set (they begin at c31)
static long g_vsWrites;          // research (frame log): writes of vertex shader constants since the draw before, and the last four (register, count)
static UINT g_vsLast[4][2];
static UINT g_logStart; static INT g_logBase;   // the indexed draw at hand, for the frame log
static long g_vsBoneCalls[4];    // research ([shadow] log): writes that begin at c31, begin above it, begin below and reach over it; the longest
static float g_shadeTune[7] = { 0.7f, 1.2f, 0.4f, 1.0f, 0.4f, 2.5f, 0.0f };   // [shade] aoDark, aoSize, (unused), (unused), hillsDark, aoWide, test
static int g_fog = 0;            // [fog] enable: 1 = the zone's fog reaches [fog] reach times as far (see FogReach)
static float g_fogReach = 1.5f;  // [fog] reach
static int g_atmo = 1;           // [fog] atmo: 1 = one haze for everything (see the end of ReadSettings)
// [fog] atmo, the look of 2026-10-16 (the owner's reference picture of Thunder Bluff, colour way b): the most haze on land,
// how much of the sky's colour the haze keeps, how much brighter it makes far land, how much the zone's own fog end counts
static float g_atmoMost = 1.0f, g_atmoSat = 1.0f, g_atmoLift = 1.0f, g_atmoZone = -1.0f;
// ... and with the zone's weather (the owner, 2026-10-16: "variable with the area's weather: in rain interpolate by the
// strength 1-3, not in snow for now, in a sandstorm please too"): at the strongest rain / sandstorm the haze is this
// many times as dense, may take this much of the land, keeps this much of the sky's colour; a sandstorm takes on this much
// of the zone's fog colour. In between by the weather's strength (see AirWeather).
static float g_atmoRain = 1.0f, g_atmoRainMost = 1.0f, g_atmoRainSat = 1.0f, g_atmoSand = 1.0f, g_atmoSandMost = 1.0f, g_atmoSandColour = 0.0f;
// ... and the zone's own fog in it, the look F12 gave before cm-361 (the owner, 2026-10-16, with a picture of Thunder Bluff's
// far mountains almost wholly in the zone's cyan: "rebuild it in the haze"): land and sea go from the fog's start to its end
// into the zone's fog colour, up to [fog] atmoFogMost; [fog] atmoFogSky takes that much of the haze's sky colour instead;
// high up it fades as the rest of the look (atmoAloft). See AirPass (c105) and air_ps.hlsl.
// ONLY IN RAIN (2026-10-17, the owner, after cm-365 made Arathi thick at its own 417 yards: "I need the zone fog
// always at 1333y BUT ONLY when it rains (at rain strength 1 it should be 1333 and at 3 417y). Otherwise when rain is off
// (aka clear day, then as with zone fog off)."): its end is [fog] atmoFogRainLight yards in light rain (up to the
// server's 0.40, [sky] rainFrom) and atmoFogRainHeavy in heavy rain (from 0.70, [sky] rainFull), in between by the
// strength - the stages the sky closes over; times atmoFogReach. Its start keeps the zone's share of the end (the light
// data, 0xCE9C54). No rain: none.
static int g_atmoFog = 0; static float g_atmoFogMost = 0.9f, g_atmoFogReach = 1.0f, g_atmoFogSky = 0.0f;
static float g_atmoFogRainLight = 1333.0f, g_atmoFogRainHeavy = 417.0f;
static float g_airRain, g_airSand;  // the rain's and the sandstorm's share as the haze has it now (0..1, followed smoothly)
static float g_airRainNow;         // the rain's grade as the client has it this frame (AirPass)
static float g_zoneFogOn;          // the zone fog's share: whether it rains, followed over [fog] atmoFogFade seconds (AirPass)
static float g_atmoFogFade = 8.0f; // [fog] atmoFogFade: seconds the zone fog takes to come up when rain begins and to go when it ends
// ... and with the camera's height (the owner, 2026-10-16, after the water session's flight: "haze from the air weaker,
// the sea's horizon without a line and with a sheen"): the look above goes back to cm-360's over atmoAloft yards of height above the ground
// under the camera; from atmoMostFar yards on the cap on land and sea lets go (see AirPass, air_ps.hlsl)
static float g_atmoAloft = 100.0f, g_atmoMostFar = 0.0f;
static float g_airLow = 1.0f;       // how much of the look near the ground the camera has now (1 = on the ground, 0 = high up), followed smoothly
static float g_zoneFogEnd;        // the light data's own fog end (0xCE9C50), before [fog] reach: Thunder Bluff 1333, Durotar 417
static int g_glowSoft = 1;        // [post] glowSoft: the game's glow runs softly into white instead of cutting off (see GlowSwap)
static float g_glowSun = 1.0f;    // [post] glowSun: round the sun the game's glow lifts the bright sky less (see GlowSunConst)
static float g_bloomSun = 1.0f;   // [post] bloomSun: round the sun the open sky gets less of the bloom (see PostPass)
static float g_sunRadius = 1.0f;  // [post] sunRadius: both reach that far from the sun (screen heights; see SunCutConst)
static int g_fogBlend = 0;       // [fog] blend: 1 = the stretched fog still begins where the game's own begins (see FogReach)
static float g_fogBlendStart = 1.0f;   // [fog] blendStart: ... at this many times the game's own start
static float g_fogLow[8] = { 0.003f, 25.0f, 400.0f, 100.0f, 0.92f, 0.0f, 0.0f, 0.3f };   // [fog] low, lowHeight, lowRise, lowFrom, lowMost, lowBase, lowTest, lowSky: the blend's low fog (see fog_ps.hlsl)
static int g_objects = 0;        // [world] objects: 1 = small and middling objects stay in sight [world] objectsReach times as far (see ObjectsReach)
static float g_objectsReach = 3.0f;   // [world] objectsReach
static int g_stars = 0;          // [sky] stars: 1 = the stars show by the proxy's hours instead of the game's (see SkyStars)
static int g_moon = 1;           // [sky] moon: 1 = with the stars on, the moon is up while they are (see SkyMoon)
static float g_starsTune[4] = { 20.5f, 21.5f, 4.5f, 5.5f };   // [sky] starsFrom, starsFull, starsUntil, starsGone: hours of the day
static int g_world = 0;          // [world] reach: 1 = the client draws its real terrain and objects as far as the render distance says, not only 1067 yards deep (see WorldReach)
static int g_rays = 0;           // [rays] enable: 1 = sun rays past whatever stands in front of the sky, in the same pass (research)
static float g_raysTune[10] = { 0.33f, 1.0f, 0.98f, 400.0f, 0.0f, 0.0f, 0.5f, 0.4f, 8.0f, 12.0f };  // [rays] strength, length, keep, tight, debug, test, testX, testY, gain, near
static float g_airTune[18] = { 0.0012f, 35.0f, 20.0f, 1.0f, 0.82f, 0.45f, 0.85f, 30.0f, 120.0f, 0.0f, 10.0f, 1.0f, 0.5f, 0.0002f, 1.0f, 0.08f, 1.0f, 1.0f };  // [air] density, height, below, follow, sun, sky, most, nearFrom, nearTo, debug, lift, layer, fill, far, tint, rise, zone, skyFrom
static int g_burstWant, g_burstLeft;   // [log] burst, test: write the next N frames as pictures (see BurstDump)
static int g_logAir = 0;         // [log] air, research: 1 = every measure of the haze's ground height goes into the log (else every tenth)
static float g_airZone = 1.0f;   // how much of the haze the zone at hand gets (see AirPass)
static int g_logAirZone = 0;      // [log] airZone, research 2026-10-16 (Thunder Bluff: the haze far too thick): every so many frames a line with the haze's factor, the fog ends the client set and the world's projections
static float g_farTune[25] = { 1.0f, 60.0f, 0.5f, 0.42f, 0.34f, 0.28f, 1.0f, 2500.0f, 0.0f, 1.0f, 0.10f, 0.26f, 0.33f, 1.0f, 1.0f, 1.0f, 0.4f, 1.0f, 0.7f, 0.25f, 1.0f, 2000.0f, 1.0f, 1.0f, 0.0f };  // [far] relief, mistHeight, mist, groundR, groundG, groundB, fogAtClip, hazeLength, reach, sea, seaR, seaG, seaB, probe, near, map, mapRelief, mapBright, mapRock, mapKeep, ring, mapFade, ground, groundRelief, groundRock
// The key that switches between the proxy's water and the client's own while playing, as a Windows
// virtual-key number (145 = Scroll Lock, 0 = none). Lock keys use their light, others flip on a press.
static int g_toggleKey = VK_SCROLL;
static bool g_paused;            // the key's state: true = nothing of the proxy is drawn
static float g_nearClip = 1.0f;  // [depth] nearPlane (was nearclip): the near plane the proxy keeps in the game (NearClip; 0 = the game's)
static int g_cloudFront = 1;     // [sky] cloudsFront: 1 = the proxy's clouds also in front of what stands behind them (cloudfront_ps.hlsl; see AirPass)
static int g_labels = 1;         // [world] names: 1 = the names over heads stay clear of the pass over the world (see LabelBind)
static int g_classes = 1;        // [shade] classes: 1 = the proxy notes for every pixel what light the game drew it in (see ClassMark); takes effect at the next start
static int g_landWhole = 1;      // [shadow] land: 1 = the land takes the sun's shadows whole, whichever way it faces (see ClassOf)
static float g_rainFrom = 0.40f, g_rainFull = 0.70f, g_rainCover = 2.0f;   // [sky] rainFrom, rainFull, rainCover: rain closes the sky (see CloudPass)
static int g_testNoDeviceFog;     // [test] deviceFog = 0: the device's fog off for every draw (research, see H_SetRenderState)
static int g_testNoModelFog;      // [test] modelFog = 0: every model without its fog (research, see H_SetVertexShaderConstantF)
static int g_testShortFade;       // [test] shortFade = 1: objectsReach stretches only the distances, the fade lengths stay the game's (see ObjectsReach)
static int g_testDoodads;         // [test] doodads = N: every N frames the client's doodad list into a file (see DoodadNote)
static int g_testReachFlip;       // [test] reachFlip = N: objectsReach 20 in every other window of N seconds (see ObjectsReach)
static int g_testImpProbe;        // [test] impProbe = 1: 4096 squares in one instanced draw with their own depth (see ImpProbe)
static int g_imp = 0;             // [impostor] enable: 1 = the placements of the continent in memory, a list round the camera, boxes in a test mode (see ImpPass)
static int g_impTest = 0;         // [impostor] test: 0 the pictures (zone A under the fading models, zone B behind the end of the client's world), 1 boxes for zones A and B instead, 2 also round what the client draws, 3 the pictures and one beside every model the client draws whole (see ImpNear)
static int g_impShortFade = 1;    // [impostor] shortFade: decision 10 (the owner, 2026-10-15: both, to switch) - 1 = A: where pictures stand under the fading models the fade lengths stay the game's (10 / 25 / 50 yards; objectsReach stretches only the distances); 0 = B: stretched with them, as without impostors (see ObjectsReach)
static int g_testImpVs20;         // [test] impVs20 = 1: with [test] impCycle, the windows without pictures have objectsReach 20 (the measure: 5 with impostors against 20 without)
static int g_testImpFadeAB;       // [test] impFadeAB = 1: with [test] impCycle, the pictures stay and the windows switch the fade band instead - even ones short (A), odd ones long (B)
static int g_testMeshCycle;       // [test] meshCycle = N: the far meshes alone drawn and not drawn by turns, N seconds each, with the frame time for each (see ImpTimes; impCycle goes first)
static int g_testImpNoCap;        // [test] impNoCap = 1: far pictures lifted onto the .wdl's surface whole, as until 2026-10-16 (see IMP_LIFT)
static int g_impFogTest;          // [impostor] fogTest = 1: pictures and far land show their fog share as grey (pictures with blue 1, land 0), no haze, no post effects (the fog self-test)
static int g_impMeshes = 1;       // [impostor] meshes: decision 8 (the owner, 2026-10-19, "real 3D shape") - 1 = the largest buildings (Stormwind and the like) behind the end of the client's world as the geometry of their outside (cmproxy_farmesh_<map>.bin, see ImpMeshes); 0 = as pictures like the rest
static int g_impMeshTest;         // [impostor] meshTest = 1: the far meshes in the world's range too, coloured by their normals, with the depth test - over the client's own building they flicker where they lie right (the placement check); 2: drawn as always (behind the end of the client's world), coloured by their normals - what they add to the picture
static float g_impReach = 4000.0f;    // [impostor] reach: yards on the ground from the camera
static float g_impMinSize = 3.0f;     // [impostor] minSize: radius times scale in yards below which a model is left out (the owner, 2026-10-15: 3)
static int g_impMost = 200000;    // [impostor] most: at most so many in the list (the nearest; the log says how many fell off)
static int g_testImpCycle;        // [test] impCycle = N: the boxes drawn and not drawn by turns, N seconds each, with the frame time for each (see ImpTimes)
static int g_testReachCycle;      // [test] reachCycle = N: the objects' reach as the file says / with short fades / 20, N seconds each (see ObjectsReach)
static int g_farMapTest;          // [test] farMap: 1 = the far terrain shows the map's colour alone, no light, no fog (research)
static char g_weatherTest[128];   // [test] weather: "type grade; ..." the proxy sets in the client (research, see WeatherTest)
static float g_weatherEvery = 8.0f; // [test] weatherEvery: seconds per entry
static int g_weatherFade = 0;     // [test] weatherFade: 1 = set it as the server does (.wchange: the client fades over), 0 = at once
static int g_weatherLog;          // [log] weather: every so many frames the weather object
static float g_testNearGround = -1.0f; // [test] nearGround 0..1: the haze's share of the look near the ground as if the camera stood that high (0 = high up; -1 = as measured); research 2026-10-16
static float g_cloudNight = 3.0f; // [sky] cloudNight: at night a cloud covers what lies behind it this much more (1 - (1 - cover) ^ (1 + this)); 0 = as by day
static float g_moverSpeed = 3.0f; // [shadow] moving: with casters = 1, what moves faster than this many yards a second throws the sun's shadow too (0 = nothing; see ShadowMovers)
static bool g_stencilHas;        // the client's depth buffer was made with a stencil part for that
static int g_grade = 1, g_sharpen = 1, g_bloom = 1;     // [post] grade, sharpen, bloom: the picture's finish (see PostPass)
static int g_sharpenEdges = 1;     // [post] sharpenEdges: 1 = no sharpening across edges in depth (blades, leaves); 0 = as until cm-377 (2026-10-27)
static float g_postTune[11] = { 0.05f, 0.12f, 1.0f, 1.0f, 1.0f, 0.4f, 0.8f, 0.82f, 0.15f, 0.0f, 0.015f };   // [post] contrast, colour, gamma, bright, grain, sharpness, bloomStrength, bloomFrom, bloomKnee, test, black
static bool g_postBroken;
// The switches, numbered for the test runs ([keys] press below). Until cm-368 each had a key held with Ctrl and Shift
// and a list on the screen; since cm-369 (the owner, 2026-10-19) the WoWVanillaRemastered addon switches them and its
// keys are the game's own key bindings (see "the addon's controls"). What Switch() switches is written into
// cmproxy.ini, as the keys did.
// (K_SPECTRUM came last, 2026-10-14, so the test numbers of the others stay; K_IMPOSTOR after it, 2026-10-15
// in proxy_imp; K_IMPFADE after it, 2026-10-15; K_GRASS after it, 2026-10-19 (Comfy's grass): the key for everything is now KEYS + 1 = 29.
// K_LIST, the list's own key, switches nothing since the list is gone.)
enum { K_WATER, K_FAR, K_SEA, K_PROBE, K_AIR, K_RAYS, K_TEST, K_LIST, K_WORLD, K_STARS, K_OBJECTS, K_FOG, K_DOME, K_CLOUDS, K_SHADOWS, K_AO, K_HILLS, K_FOGBLEND, K_SUNSHADOW, K_SUNALL, K_AROUND, K_GRADE, K_SHARPEN, K_BLOOM, K_SPECTRUM, K_IMPOSTOR, K_IMPFADE, K_GRASS, KEYS };
static const char* const KEY_NAMES[KEYS] = { "water", "far", "sea", "probe", "air", "rays", "test", "list", "world", "stars", "objects", "fog", "dome", "clouds", "shadows", "ao", "hills", "fogblend", "sunshadow", "sunall", "around", "grade", "sharpen", "bloom", "spectrum", "impostor", "impfade", "grass" };
// For the unattended test runs, which cannot press keys: when [keys] pressNo changes, the key with
// the number [keys] press (1 = the first of the list above, 9 = the key for everything) counts as pressed.
static int g_press, g_pressNo, g_pressSeen;
// Also for them ([keys] anywhere = 1): the keys count while another window is in front. A test run's
// client is not in front, and a made-up key press goes to whatever is - so the test presses a key
// no program listens to (F24) and names it in [keys].
static int g_keysAnywhere;
// [dxvk] amd=1: DXVK is told to report an AMD card, because it copies a multisampled depth buffer
// ("RESZ") only for one (see g_depthMode). The client is still told the card's true maker.
static int g_forceAmd = 1;
static bool g_amdForced;
// [dxvk] gpuWait (2026-10-19, the owner's 60 fps): 0 = the client no longer waits after every frame until the GPU has finished
// it (see GpuWait); 1 = it does, as the game always did. [dxvk] frameLatency: how many frames DXVK lets the CPU prepare ahead
// of the GPU (d3d9.maxFrameLatency, set once at the start; 0 = DXVK's own choice). Both new keys: a player's existing ini
// gets the defaults.
static int g_gpuWait = 0, g_frameLatency = 1;
// [dxvk] latencySleep: 1 = DXVK's own pacing (dxvk.latencySleep) holds the CPU back so that a frame starts just in time for
// the GPU - the answer to a key press about as quick as with the client's own wait, at the same frame rate (run perf-8:
// 14.3 ms a frame with and without); 0 = without. Set at the start. On by default (the owner, 2026-10-19, cm-374).
static int g_latencySleep = 1;
static std::unordered_set<unsigned> g_oceanHashes;

static void Log(const char* fmt, ...) {
	if (!g_log) return;
	va_list a; va_start(a, fmt); vfprintf(g_log, fmt, a); va_end(a);
	fputc('\n', g_log); fflush(g_log);
}
static void F(const char* fmt, ...) {
	if (!g_frameLog) return;
	va_list a; va_start(a, fmt); vfprintf(g_frameLog, fmt, a); va_end(a);
	fputc('\n', g_frameLog);
}

// What the pixel shader gets when the file does not name a value (the same numbers as tools\proxy.py).
static const float TUNE_DEFAULT[TUNES] = { 1.5f, 1.0f, 1.0f, 0.4f, 0.65f, 1.0f, 0.6f, 0.8f, 0.65f, 0.08f, 0.36f, 0.50f, 1.3f, 1.0f, 0.75f, 0.3f,
	0.35f, 4.0f, 1.0f, 0.9f, 0.07f, 6.0f, 1.0f, 0.0f,
	1.0f, 0.0f, 0.0f, 0.0f };

static bool IniTime(FILETIME* t) {
	WIN32_FILE_ATTRIBUTE_DATA a;
	if (!GetFileAttributesExA(g_ini, GetFileExInfoStandard, &a)) return false;
	*t = a.ftLastWriteTime;
	return true;
}

static void ComfyTakesOver();
static void ReadSettings() {
	const char* ini = g_ini;
	char buf[512];
	IniTime(&g_iniTime);
	g_captureEvery = GetPrivateProfileIntA("log", "captureEvery", g_captureEvery, ini);
	g_captureMax = GetPrivateProfileIntA("log", "captureMax", g_captureMax, ini);
	g_dumpVerts = GetPrivateProfileIntA("log", "dumpVerts", 0, ini);
	g_terrainEvery = GetPrivateProfileIntA("log", "terrain", 0, ini);
	g_skyLog = GetPrivateProfileIntA("log", "sky", 0, ini);
	g_perfEvery = GetPrivateProfileIntA("log", "perf", 0, ini);
	g_profEvery = GetPrivateProfileIntA("log", "prof", 0, ini);
	g_water = GetPrivateProfileIntA("water", "enable", g_water, ini);
	g_debugMode = GetPrivateProfileIntA("water", "debug", g_debugMode, ini);
	g_depthMode = GetPrivateProfileIntA("water", "depth", g_depthMode, ini);
	g_geometry = GetPrivateProfileIntA("water", "geometry", g_geometry, ini);
	g_toggleKey = GetPrivateProfileIntA("water", "toggleKey", g_toggleKey, ini);
	g_forceAmd = GetPrivateProfileIntA("dxvk", "amd", g_forceAmd, ini);
	g_gpuWait = GetPrivateProfileIntA("dxvk", "gpuWait", 0, ini);
	g_frameLatency = GetPrivateProfileIntA("dxvk", "frameLatency", 1, ini);
	g_latencySleep = GetPrivateProfileIntA("dxvk", "latencySleep", 1, ini);
	g_far = GetPrivateProfileIntA("far", "enable", g_far, ini);
	g_air = GetPrivateProfileIntA("air", "enable", g_air, ini);
	g_rays = GetPrivateProfileIntA("rays", "enable", g_rays, ini);
	g_world = GetPrivateProfileIntA("world", "reach", g_world, ini);
	g_stars = GetPrivateProfileIntA("sky", "stars", g_stars, ini);
	g_moon = GetPrivateProfileIntA("sky", "moon", 1, ini);
	g_farTilesTest = GetPrivateProfileIntA("far", "tiles", 0, ini);
	g_farWaterMap = GetPrivateProfileIntA("far", "waterMap", 1, ini);
	g_farHd = GetPrivateProfileIntA("far", "hd", 1, ini);
	g_farHdTest = GetPrivateProfileIntA("far", "hdTest", 0, ini);
	g_farCover = GetPrivateProfileIntA("far", "cover", 1, ini);
	g_farCoverTest = GetPrivateProfileIntA("far", "coverTest", 0, ini);
	g_logMemory = GetPrivateProfileIntA("log", "memory", 1, ini);
	g_farHdLand = GetPrivateProfileIntA("far", "hdLand", 1, ini);
	g_farHdRing = GetPrivateProfileIntA("far", "hdRing", 6, ini);
	g_farHdRing = g_farHdRing < 1 ? 1 : g_farHdRing > 6 ? 6 : g_farHdRing;
	{ char hv[32]; GetPrivateProfileStringA("far", "hdFull", "2500", hv, sizeof hv, ini); g_farHdFull = (float)atof(hv); }
	// [depth] nearPlane (cm-372; cm-371 had nearclip = 0.33): a new name, since the launcher keeps a player's values
	// and only adds the keys his file lacks - under the old name every cm-371 player would have kept 0.33
	{ char nc[32]; GetPrivateProfileStringA("depth", "nearPlane", "1.0", nc, sizeof nc, ini); g_nearClip = (float)atof(nc); }
	g_cloudLod = GetPrivateProfileIntA("sky", "cloudLod", 0, ini);
	g_dome = GetPrivateProfileIntA("sky", "dome", g_dome, ini);
	g_clouds = GetPrivateProfileIntA("sky", "clouds", g_clouds, ini);
	g_cloudFront = GetPrivateProfileIntA("sky", "cloudsFront", g_cloudFront, ini);
	g_shadows = GetPrivateProfileIntA("sky", "shadows", g_shadows, ini);
	g_ao = GetPrivateProfileIntA("shade", "ao", g_ao, ini);
	g_aoHalf = GetPrivateProfileIntA("shade", "aoHalf", 1, ini);
	g_aoSmooth = GetPrivateProfileIntA("shade", "aoSmooth", 1, ini);
	g_hills = GetPrivateProfileIntA("shade", "hills", g_hills, ini);
	g_sm = GetPrivateProfileIntA("shadow", "enable", g_sm, ini);
	g_readable = GetPrivateProfileIntA("shadow", "readable", g_readable, ini);
	g_landWhole = GetPrivateProfileIntA("shadow", "land", g_landWhole, ini);
	{ char v[32]; GetPrivateProfileStringA("shadow", "moving", "3", v, sizeof v, ini); g_moverSpeed = (float)atof(v); }
	{ char v[32]; GetPrivateProfileStringA("sky", "cloudNight", "3", v, sizeof v, ini); g_cloudNight = (float)atof(v); }
	{ char v[32]; GetPrivateProfileStringA("sky", "rainFrom", "0.4", v, sizeof v, ini); g_rainFrom = (float)atof(v); }
	{ char v[32]; GetPrivateProfileStringA("sky", "rainFull", "0.7", v, sizeof v, ini); g_rainFull = (float)atof(v); }
	{ char v[32]; GetPrivateProfileStringA("sky", "rainCover", "2", v, sizeof v, ini); g_rainCover = (float)atof(v); }
	GetPrivateProfileStringA("test", "weather", "", g_weatherTest, sizeof g_weatherTest, ini);
	g_farMapTest = GetPrivateProfileIntA("test", "farMap", 0, ini);
	g_testNoModelFog = GetPrivateProfileIntA("test", "modelFog", 1, ini) == 0 ? 1 : 0;
	g_testNoDeviceFog = GetPrivateProfileIntA("test", "deviceFog", 1, ini) == 0 ? 1 : 0;
	g_testShortFade = GetPrivateProfileIntA("test", "shortFade", 0, ini);
	g_testDoodads = GetPrivateProfileIntA("test", "doodads", 0, ini);
	g_testReachFlip = GetPrivateProfileIntA("test", "reachFlip", 0, ini);
	g_testImpProbe = GetPrivateProfileIntA("test", "impProbe", 0, ini);
	g_testDropLand = GetPrivateProfileIntA("test", "dropLand", 0, ini);
	g_testImpCycle = GetPrivateProfileIntA("test", "impCycle", 0, ini);
	g_testImpVs20 = GetPrivateProfileIntA("test", "impVs20", 0, ini);
	g_testImpFadeAB = GetPrivateProfileIntA("test", "impFadeAB", 0, ini);
	g_testImpNoCap = GetPrivateProfileIntA("test", "impNoCap", 0, ini);
	g_testMeshCycle = GetPrivateProfileIntA("test", "meshCycle", 0, ini);
	g_imp = GetPrivateProfileIntA("impostor", "enable", g_imp, ini);
	g_impTest = GetPrivateProfileIntA("impostor", "test", 0, ini);
	g_impShortFade = GetPrivateProfileIntA("impostor", "shortFade", 1, ini);
	g_impFogTest = GetPrivateProfileIntA("impostor", "fogTest", 0, ini);
	g_impMeshes = GetPrivateProfileIntA("impostor", "meshes", 1, ini);
	g_impMeshTest = GetPrivateProfileIntA("impostor", "meshTest", 0, ini);
	g_impMost = GetPrivateProfileIntA("impostor", "most", 200000, ini);
	{ char v[32]; GetPrivateProfileStringA("impostor", "reach", "4000", v, sizeof v, ini); g_impReach = (float)atof(v); }
	{ char v[32]; GetPrivateProfileStringA("impostor", "minSize", "3", v, sizeof v, ini); g_impMinSize = (float)atof(v); }
	if (g_impReach < 0.0f) g_impReach = 0.0f; else if (g_impReach > 30000.0f) g_impReach = 30000.0f;
	g_testReachCycle = GetPrivateProfileIntA("test", "reachCycle", 0, ini);
	{ char v[32]; GetPrivateProfileStringA("test", "weatherEvery", "8", v, sizeof v, ini); g_weatherEvery = (float)atof(v); }
	g_weatherLog = GetPrivateProfileIntA("log", "weather", 0, ini);
	g_weatherFade = GetPrivateProfileIntA("test", "weatherFade", 0, ini);
	{ char v[32]; GetPrivateProfileStringA("test", "nearGround", "-1", v, sizeof v, ini); g_testNearGround = (float)atof(v); }
	// [shadow] terrain was the name of [shadow] landCasts until cm-338, with 0 as its value in every ini: left
	// there, the line would say the opposite of what happens now. Taken out once.
	{ char old[8]; if (GetPrivateProfileStringA("shadow", "terrain", "", old, sizeof old, ini)) WritePrivateProfileStringA("shadow", "terrain", nullptr, ini); }
	{
		static const char* names[16] = { "range", "size", "dark", "soft", "bias", "log", "landCasts", "near", "blob", "turned", "what", "casters", "baked", "around", "lowest", "moon" };
		static const float defaults[16] = { 150.0f, 4096.0f, 0.30f, 1.5f, 0.10f, 0.0f, 1.0f, 25.0f, 0.0f, 0.0f, 0.0f, 1.0f, 1.0f, 150.0f, 25.0f, 1.0f };
		for (int i = 0; i < 16; i++) {
			char def[32]; snprintf(def, sizeof def, "%g", defaults[i]);
			GetPrivateProfileStringA("shadow", names[i], def, buf, sizeof buf, ini);
			g_smTune[i] = (float)atof(buf);
		}
	}
	{
		static const char* names[7] = { "aoDark", "aoSize", "spare2", "spare3", "hillsDark", "aoWide", "test" };
		static const float defaults[7] = { 0.7f, 1.2f, 0.4f, 1.0f, 0.4f, 2.5f, 0.0f };
		for (int i = 0; i < 7; i++) {
			char def[32]; snprintf(def, sizeof def, "%g", defaults[i]);
			GetPrivateProfileStringA("shade", names[i], def, buf, sizeof buf, ini);
			g_shadeTune[i] = (float)atof(buf);
		}
	}
	GetPrivateProfileStringA("sky", "shadowDark", "0.45", buf, sizeof buf, ini); g_shadowDark = (float)atof(buf);
	GetPrivateProfileStringA("sky", "cloudChange", "240", buf, sizeof buf, ini); g_cloudChange = (float)atof(buf);
	{
		static const char* names[10] = { "cloudCover", "cloudDensity", "cloudBase", "cloudTop", "cloudTint", "cloudWind", "cloudPart", "cloudSize", "cloudLight", "cloudFade" };
		static const float defaults[10] = { 1.0f, 1.0f, 600.0f, 1100.0f, 0.5f, 10.0f, 4.0f, 1.0f, 1.0f, 7000.0f };
		for (int i = 0; i < 10; i++) {
			char def[32]; snprintf(def, sizeof def, "%g", defaults[i]);
			GetPrivateProfileStringA("sky", names[i], def, buf, sizeof buf, ini);
			g_cloudTune[i] = (float)atof(buf);
		}
	}
	{
		static const char* names[4] = { "domeGlow", "domeArch", "domeSmooth", "domeGrain" };
		static const float defaults[4] = { 1.0f, 1.0f, 5.0f, 1.0f };
		for (int i = 0; i < 4; i++) {
			char def[32]; snprintf(def, sizeof def, "%g", defaults[i]);
			GetPrivateProfileStringA("sky", names[i], def, buf, sizeof buf, ini);
			g_domeTune[i] = (float)atof(buf);
		}
		GetPrivateProfileStringA("sky", "domeSoft", "0.5", buf, sizeof buf, ini); g_domeSoft[0] = (float)atof(buf);
		GetPrivateProfileStringA("sky", "domeTop", "0.6", buf, sizeof buf, ini); g_domeSoft[1] = (float)atof(buf);
	}
	g_objects = GetPrivateProfileIntA("world", "objects", g_objects, ini);
	g_labels = GetPrivateProfileIntA("world", "names", g_labels, ini);
	g_classes = GetPrivateProfileIntA("shade", "classes", g_classes, ini);
	g_grade = GetPrivateProfileIntA("post", "grade", g_grade, ini);
	g_glowSoft = GetPrivateProfileIntA("post", "glowSoft", 1, ini);
	GetPrivateProfileStringA("post", "glowSun", "1.0", buf, sizeof buf, ini); g_glowSun = (float)atof(buf);
	GetPrivateProfileStringA("post", "bloomSun", "1.0", buf, sizeof buf, ini); g_bloomSun = (float)atof(buf);
	GetPrivateProfileStringA("post", "sunRadius", "1.0", buf, sizeof buf, ini); g_sunRadius = (float)atof(buf);
	g_sharpen = GetPrivateProfileIntA("post", "sharpen", g_sharpen, ini);
	g_sharpenEdges = GetPrivateProfileIntA("post", "sharpenEdges", 1, ini);
	g_bloom = GetPrivateProfileIntA("post", "bloom", g_bloom, ini);
	{
		static const char* names[11] = { "contrast", "colour", "gamma", "bright", "grain", "sharpness", "bloomStrength", "bloomFrom", "bloomKnee", "test", "black" };
		static const float defaults[11] = { 0.05f, 0.12f, 1.0f, 1.0f, 1.0f, 0.4f, 0.8f, 0.82f, 0.15f, 0.0f, 0.015f };
		for (int i = 0; i < 11; i++) {
			char def[32]; snprintf(def, sizeof def, "%g", defaults[i]);
			GetPrivateProfileStringA("post", names[i], def, buf, sizeof buf, ini);
			g_postTune[i] = (float)atof(buf);
		}
	}
	GetPrivateProfileStringA("world", "objectsReach", "3", buf, sizeof buf, ini); g_objectsReach = (float)atof(buf);
	g_fog = GetPrivateProfileIntA("fog", "enable", g_fog, ini);
	GetPrivateProfileStringA("fog", "reach", "1.5", buf, sizeof buf, ini); g_fogReach = (float)atof(buf);
	g_fogBlend = GetPrivateProfileIntA("fog", "blend", g_fogBlend, ini);
	GetPrivateProfileStringA("fog", "blendStart", "1", buf, sizeof buf, ini); g_fogBlendStart = (float)atof(buf);
	{
		static const char* names[8] = { "low", "lowHeight", "lowRise", "lowFrom", "lowMost", "lowBase", "lowTest", "lowSky" };
		static const float defaults[8] = { 0.003f, 25.0f, 400.0f, 100.0f, 0.92f, 0.0f, 0.0f, 0.3f };
		for (int i = 0; i < 8; i++) {
			char def[32]; snprintf(def, sizeof def, "%g", defaults[i]);
			GetPrivateProfileStringA("fog", names[i], def, buf, sizeof buf, ini);
			g_fogLow[i] = (float)atof(buf);
		}
	}
	{
		static const char* names[4] = { "starsFrom", "starsFull", "starsUntil", "starsGone" };
		static const float defaults[4] = { 20.5f, 21.5f, 4.5f, 5.5f };
		for (int i = 0; i < 4; i++) {
			char def[32]; snprintf(def, sizeof def, "%g", defaults[i]);
			GetPrivateProfileStringA("sky", names[i], def, buf, sizeof buf, ini);
			g_starsTune[i] = (float)atof(buf);
		}
	}
	g_press = GetPrivateProfileIntA("keys", "press", 0, ini);
	g_pressNo = GetPrivateProfileIntA("keys", "pressNo", 0, ini);
	g_keysAnywhere = GetPrivateProfileIntA("keys", "anywhere", 0, ini);
	{
		static const char* names[10] = { "strength", "length", "keep", "tight", "debug", "test", "testX", "testY", "gain", "near" };
		static const float defaults[10] = { 0.33f, 1.0f, 0.98f, 400.0f, 0.0f, 0.0f, 0.5f, 0.4f, 8.0f, 12.0f };
		for (int i = 0; i < 10; i++) {
			char def[32]; snprintf(def, sizeof def, "%g", defaults[i]);
			GetPrivateProfileStringA("rays", names[i], def, buf, sizeof buf, ini);
			g_raysTune[i] = (float)atof(buf);
		}
	}
	{
		static const char* names[18] = { "density", "height", "below", "follow", "sun", "sky", "most", "nearFrom", "nearTo", "debug", "lift", "layer", "fill", "far", "tint", "rise", "zone", "skyFrom" };
		static const float defaults[18] = { 0.0012f, 35.0f, 20.0f, 1.0f, 0.82f, 0.45f, 0.85f, 30.0f, 120.0f, 0.0f, 10.0f, 1.0f, 0.5f, 0.0002f, 1.0f, 0.08f, 1.0f, 1.0f };
		g_logAir = GetPrivateProfileIntA("log", "air", 0, ini);
		g_logAirZone = GetPrivateProfileIntA("log", "airZone", 0, ini);
		g_burstWant = GetPrivateProfileIntA("log", "burst", 0, ini);
		g_smDump = GetPrivateProfileIntA("shadow", "dump", 0, ini);
		for (int i = 0; i < 18; i++) {
			char def[32]; snprintf(def, sizeof def, "%g", defaults[i]);
			GetPrivateProfileStringA("air", names[i], def, buf, sizeof buf, ini);
			g_airTune[i] = (float)atof(buf);
		}
	}
	{
		static const char* names[25] = { "relief", "mistHeight", "mist", "groundR", "groundG", "groundB", "fogAtClip", "hazeLength", "reach", "sea", "seaR", "seaG", "seaB", "probe", "near", "map", "mapRelief", "mapBright", "mapRock", "mapKeep", "ring", "mapFade", "ground", "groundRelief", "groundRock" };
		static const float defaults[25] = { 1.0f, 60.0f, 0.5f, 0.42f, 0.34f, 0.28f, 1.0f, 2500.0f, 0.0f, 1.0f, 0.10f, 0.26f, 0.33f, 1.0f, 1.0f, 1.0f, 0.4f, 1.0f, 0.7f, 0.25f, 1.0f, 2000.0f, 1.0f, 1.0f, 0.0f };
		for (int i = 0; i < 25; i++) {
			char def[32]; snprintf(def, sizeof def, "%g", defaults[i]);
			GetPrivateProfileStringA("far", names[i], def, buf, sizeof buf, ini);
			g_farTune[i] = (float)atof(buf);
		}
	}
	for (int i = 0; i < TUNES; i++) {
		char key[16], def[32]; snprintf(key, sizeof key, "tune%d", i); snprintf(def, sizeof def, "%g", TUNE_DEFAULT[i]);
		GetPrivateProfileStringA("water", key, def, buf, sizeof buf, ini);
		g_tune[i] = (float)atof(buf);
	}
	g_spectrum = GetPrivateProfileIntA("water", "spectrum", g_spectrum, ini);
	{
		// clearDepth, clear: the owner, 2026-10-15 - "semi-transparent down to a depth of 4 metres" (4.37 yards)
		static const char* names[14] = { "sunSize", "moonSize", "longLight", "chopA", "chopB", "rough", "sparkle", "wind", "moonLight", "spreadA", "spreadB", "clearDepth", "clear", "clearReach" };
		static const float defaults[14] = { 2.5f, 4.0f, 0.35f, 0.004f, 0.003f, 0.0004f, 0.5f, 50.0f, 0.6f, 8.0f, 4.0f, 4.37f, 0.75f, 150.0f };
		for (int i = 0; i < 14; i++) {
			char def[32]; snprintf(def, sizeof def, "%g", defaults[i]);
			GetPrivateProfileStringA("water", names[i], def, buf, sizeof buf, ini);
			g_specTune[i] = (float)atof(buf);
		}
	}
	// [fog] atmo (cm-352, 2026-10-15): one haze for everything, near and far. The owner, with a picture
	// of ridges that fade one behind the other into a bright sky: "with the fog as a whole, a look like
	// in the last screenshot", and, standing on a hill in Gilneas: "the fog still breaks off". Five fogs
	// lay on the land each its own way - the game's (full at the render distance), the blend's, its low
	// fog (doubling its height every 400 yards: the valley a flat wall), the far terrain's own with the
	// map's cap - and the haze was off in his file. The near valley drowned while the ridges behind it
	// stood out clear (runs gilA2 / gilB / gilC at his place). With atmo the game's and the far
	// terrain's fog step back almost wholly (6 % at the render distance), the blend and its low fog
	// are off, and the haze ([air]) lies over all of it - sky-coloured far off, brighter toward the sun,
	// thinner with height - so that every ridge is a little paler than the one in front of it. It sets
	// those values over what the file says (a file keeps its old values when a default changes - this
	// way his game gets it with the update); atmo = 0 gives the file's own values back.
	//   [fog] atmoHeight (120): over how many yards of height the haze near the ground falls to a third.
	// 2026-10-16 (the owner's reference picture of Thunder Bluff, "do all three, but with b)"): the densities are new
	// keys (atmoFar / atmoDensity keep their place in old files but count no more). Measured before at the north edge of
	// Thunder Bluff's central rise (haze run tb3): ridges at 500-800 yards 6-9 %, the mesa at 1800 13-15 %, the far land
	// 33-45 %; the reference wants about 20-25 / 25-35 / 55-60 %. Until then the zone's share was 417 / the CLIENT's fog end,
	// and under atmo that is always the render distance: 0.21 in every zone at 2000, 0.54 at 777 - the haze went with the
	// player's render distance and not with the zone. Now it goes with the light data's own fog end (TB 1333, Durotar 417).
	//   [fog] atmoAir (0.0002): the thin air over everything, a yard, before the zone's share
	//   [fog] atmoGround (0.0008): the haze near the ground, a yard, before the zone's share
	//   [fog] atmoZone (0.5): how much the zone's own fog counts - share = (417 / its fog end) ^ atmoZone
	//         (0 = the same haze everywhere; 0.5: Thunder Bluff 0.56, Durotar 1.0; 1 = fully)
	//   [fog] atmoMost (0.5): the most haze on land and on what stands on it (the sky keeps its own)
	//   [fog] atmoSat (0.85): how much of the sky's colour the haze keeps (1 = the sky's, 0 = grey of its brightness)
	//   [fog] atmoLift (1.1): the light the haze brings against the light it takes (1 = a plain mix as before; more =
	//         far land gets brighter and keeps its relief, as in the reference)
	//   [fog] atmoRise (0.17): how far above the horizon the haze takes the sky's colour (0.17 = about 10 degrees)
	// Chosen in haze runs new1 / tune1 at Thunder Bluff (state d) against the reference.
	//   [fog] atmoRain (3), atmoRainMost (0.85), atmoRainSat (0.4): at the strongest rain the haze is atmoRain times as
	//         dense, takes at most atmoRainMost of the land and keeps atmoRainSat of the sky's colour; in between by the
	//         rain's strength (the owner: "in rain interpolate by the strength 1-3"); its light comes to 1.
	//   [fog] atmoSand (4), atmoSandMost (0.9), atmoSandColour (0.7): the same for a sandstorm, which also takes on
	//         that much of the zone's fog colour (the dust). Snow changes nothing ("not in snow for now").
	g_atmo = GetPrivateProfileIntA("fog", "atmo", 1, ini);
	g_atmoMost = 1.0f; g_atmoSat = 1.0f; g_atmoLift = 1.0f; g_atmoZone = -1.0f; g_atmoFog = 0;
	if (g_atmo) {
		char v[32];
		GetPrivateProfileStringA("fog", "atmoAir", "0.0002", v, sizeof v, ini); const float thin = (float)atof(v);
		GetPrivateProfileStringA("fog", "atmoGround", "0.0008", v, sizeof v, ini); const float dens = (float)atof(v);
		GetPrivateProfileStringA("fog", "atmoHeight", "120", v, sizeof v, ini); const float high = (float)atof(v);
		GetPrivateProfileStringA("fog", "atmoZone", "0.5", v, sizeof v, ini); g_atmoZone = (float)atof(v);
		GetPrivateProfileStringA("fog", "atmoMost", "0.5", v, sizeof v, ini); g_atmoMost = (float)atof(v);
		GetPrivateProfileStringA("fog", "atmoSat", "0.85", v, sizeof v, ini); g_atmoSat = (float)atof(v);
		GetPrivateProfileStringA("fog", "atmoLift", "1.1", v, sizeof v, ini); g_atmoLift = (float)atof(v);
		GetPrivateProfileStringA("fog", "atmoRise", "0.17", v, sizeof v, ini); const float rise = (float)atof(v);
		GetPrivateProfileStringA("fog", "atmoAloft", "100", v, sizeof v, ini); g_atmoAloft = (float)atof(v);
		GetPrivateProfileStringA("fog", "atmoMostFar", "8000", v, sizeof v, ini); g_atmoMostFar = (float)atof(v);
		g_atmoAloft = g_atmoAloft < 10.0f ? 10.0f : g_atmoAloft;
		g_atmoMostFar = g_atmoMostFar < 0.0f ? 0.0f : g_atmoMostFar;
		GetPrivateProfileStringA("fog", "atmoRain", "3", v, sizeof v, ini); g_atmoRain = (float)atof(v);
		GetPrivateProfileStringA("fog", "atmoRainMost", "0.85", v, sizeof v, ini); g_atmoRainMost = (float)atof(v);
		GetPrivateProfileStringA("fog", "atmoRainSat", "0.4", v, sizeof v, ini); g_atmoRainSat = (float)atof(v);
		GetPrivateProfileStringA("fog", "atmoSand", "4", v, sizeof v, ini); g_atmoSand = (float)atof(v);
		GetPrivateProfileStringA("fog", "atmoSandMost", "0.9", v, sizeof v, ini); g_atmoSandMost = (float)atof(v);
		GetPrivateProfileStringA("fog", "atmoSandColour", "0.7", v, sizeof v, ini); g_atmoSandColour = (float)atof(v);
		g_atmoRain = g_atmoRain < 0.0f ? 0.0f : g_atmoRain > 20.0f ? 20.0f : g_atmoRain;
		g_atmoSand = g_atmoSand < 0.0f ? 0.0f : g_atmoSand > 20.0f ? 20.0f : g_atmoSand;
		g_atmoRainMost = g_atmoRainMost < 0.0f ? 0.0f : g_atmoRainMost > 1.0f ? 1.0f : g_atmoRainMost;
		g_atmoSandMost = g_atmoSandMost < 0.0f ? 0.0f : g_atmoSandMost > 1.0f ? 1.0f : g_atmoSandMost;
		g_atmoRainSat = g_atmoRainSat < 0.0f ? 0.0f : g_atmoRainSat > 2.0f ? 2.0f : g_atmoRainSat;
		g_atmoSandColour = g_atmoSandColour < 0.0f ? 0.0f : g_atmoSandColour > 1.0f ? 1.0f : g_atmoSandColour;
		g_atmoZone = g_atmoZone < 0.0f ? 0.0f : g_atmoZone > 2.0f ? 2.0f : g_atmoZone;
		g_atmoMost = g_atmoMost < 0.0f ? 0.0f : g_atmoMost > 1.0f ? 1.0f : g_atmoMost;
		g_atmoSat = g_atmoSat < 0.0f ? 0.0f : g_atmoSat > 2.0f ? 2.0f : g_atmoSat;
		g_atmoLift = g_atmoLift < 0.5f ? 0.5f : g_atmoLift > 3.0f ? 3.0f : g_atmoLift;
		// the zone's own fog in the haze (2026-10-16, see AirPass and air_ps.hlsl)
		g_atmoFog = GetPrivateProfileIntA("fog", "atmoFog", 1, ini);
		GetPrivateProfileStringA("fog", "atmoFogMost", "0.9", v, sizeof v, ini); g_atmoFogMost = (float)atof(v);
		GetPrivateProfileStringA("fog", "atmoFogReach", "1", v, sizeof v, ini); g_atmoFogReach = (float)atof(v);
		GetPrivateProfileStringA("fog", "atmoFogRainLight", "1333", v, sizeof v, ini); g_atmoFogRainLight = (float)atof(v);
		GetPrivateProfileStringA("fog", "atmoFogRainHeavy", "417", v, sizeof v, ini); g_atmoFogRainHeavy = (float)atof(v);
		GetPrivateProfileStringA("fog", "atmoFogFade", "8", v, sizeof v, ini); g_atmoFogFade = (float)atof(v);
		GetPrivateProfileStringA("fog", "atmoFogSky", "0", v, sizeof v, ini); g_atmoFogSky = (float)atof(v);
		g_atmoFogMost = g_atmoFogMost < 0.0f ? 0.0f : g_atmoFogMost > 1.0f ? 1.0f : g_atmoFogMost;
		g_atmoFogReach = g_atmoFogReach < 0.2f ? 0.2f : g_atmoFogReach > 10.0f ? 10.0f : g_atmoFogReach;
		g_atmoFogRainLight = g_atmoFogRainLight < 50.0f ? 50.0f : g_atmoFogRainLight > 20000.0f ? 20000.0f : g_atmoFogRainLight;
		g_atmoFogRainHeavy = g_atmoFogRainHeavy < 50.0f ? 50.0f : g_atmoFogRainHeavy > 20000.0f ? 20000.0f : g_atmoFogRainHeavy;
		g_atmoFogSky = g_atmoFogSky < 0.0f ? 0.0f : g_atmoFogSky > 1.0f ? 1.0f : g_atmoFogSky;
		g_fog = 1; g_fogReach = 10.0f;            // the game's fog reaches the render distance in every zone ...
		// [test] gameFog = 1: the game's own fog of the zone as F12 gave it before cm-361 (the aim of the zone's fog in the
		// haze, for test runs; the haze is drawn too)
		if (GetPrivateProfileIntA("test", "gameFog", 0, ini)) g_fog = 0;
		g_farTune[6] = 0.06f;                     // ... where only 6 % of it are reached (fogAtClip) ...
		g_farTune[7] = 60000.0f;                  // ... and it hardly grows on over the far terrain (hazeLength)
		g_farTune[2] = 0.0f;                      // the far terrain's ground mist
		g_farTune[19] = 0.0f;                     // mapKeep: nothing to keep through, the haze is the one fog
		g_fogBlend = 0; g_fogLow[0] = 0.0f;       // the blend and its low fog
		g_air = 1;
		g_airTune[0] = dens > 0.0f ? dens : 0.0f; g_airTune[1] = high > 1.0f ? high : 1.0f;
		g_airTune[6] = 1.0f;                      // most: the far land may go all the way into the sky's colour
		g_airTune[13] = thin > 0.0f ? thin : 0.0f;
		g_airTune[15] = rise > 0.0f ? rise : 0.0f;    // where the haze takes the sky's colour: about 10 degrees up (at 5 the zone's lowest band, in Thunder Bluff a warm grey)
	}
	// the client's ocean pixel shader, as hashes of its ps_2_0 token stream (comma separated, hex)
	GetPrivateProfileStringA("water", "ps", "0481220a", buf, sizeof buf, ini);
	for (char* t = strtok(buf, ", "); t; t = strtok(nullptr, ", ")) g_oceanHashes.insert((unsigned)strtoul(t, nullptr, 16));
	ComfyTakesOver();
}

// What Comfy's parts replace (the owner, 2026-10-19: "replace the old shadow maps, sun rays and maybe other things
// there that overlap"): the proxy's own sun shadows and hill shadows go with Comfy's shadows, its rays with Comfy's.
static void ComfyTakesOver() {
	const int stage = CfStage();
	if (stage >= 1) { g_sm = 0; g_hills = 0; }
	if (stage >= 3) g_rays = 0;
}

static unsigned Fnv(const void* p, size_t n) {
	unsigned h = 2166136261u;
	for (size_t i = 0; i < n; i++) { h ^= ((const unsigned char*)p)[i]; h *= 16777619u; }
	return h;
}
// a D3D9 shader token stream ends with 0x0000FFFF
static size_t ShaderBytes(const DWORD* code) {
	size_t n = 0;
	while (n < 65536 && code[n] != 0x0000FFFF) n++;
	return (n + 1) * 4;
}

// ---- what the proxy remembers about the device ----
struct ShaderInfo { unsigned hash; unsigned bytes; DWORD version; int serial; bool ocean; struct IDirect3DPixelShader9* plain;      // plain: a terrain shader's copy without the baked shadows
	struct IDirect3DPixelShader9* beyond; float beyondRange; int beyondTex; bool beyondFailed; };   // ... and its copy with them beyond the sun's pictures only (BakedBeyond), made for that range
struct TexInfo { UINT w, h, levels; DWORD usage; D3DFORMAT fmt; D3DPOOL pool; int serial; };
static std::unordered_map<void*, ShaderInfo> g_ps, g_vs;
static std::unordered_map<void*, TexInfo> g_tex;
static int g_serial;

static struct State {
	IDirect3DPixelShader9* ps; IDirect3DVertexShader9* vs; IDirect3DVertexDeclaration9* decl; DWORD fvf;
	IDirect3DBaseTexture9* tex[8];
	DWORD rs[256];
	D3DMATRIX world, view, proj;
	D3DVIEWPORT9 vp;
	D3DLIGHT9 light0; BOOL light0On; D3DMATERIAL9 material;
	IDirect3DVertexBuffer9* vb0; UINT offset0, stride0;   // stream 0 as the client bound it
	IDirect3DIndexBuffer9* ib;
	bool psOcean;
	bool vsLit;                          // the bound vertex shader reads the model's light (c10..c12)
	IDirect3DPixelShader9* psPlain;     // the bound pixel shader's copy without the terrain's baked shadows, or null
	ShaderInfo* psInfo;                 // what is known of the bound pixel shader, or null
} S;

static long g_frame;
static float g_frameMs;          // the time a frame took, as a mean over the last second (for the list)
static int g_drawInFrame;
static void** g_devOrig;
static void* g_devTable[DEV_VTABLE_SIZE + 2];
static void** g_d3dOrig;
static void* g_d3dTable[D3D_VTABLE_SIZE + 2];

template <typename T> static T DevOrig(int slot) { return (T)g_devOrig[slot]; }
// the real methods, by-passing the hooks and the remembered state
static HRESULT O_SetRenderState(IDirect3DDevice9* d, D3DRENDERSTATETYPE s, DWORD v) { return DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DRENDERSTATETYPE, DWORD)>(DEV_SetRenderState)(d, s, v); }
static HRESULT O_SetTexture(IDirect3DDevice9* d, DWORD stage, IDirect3DBaseTexture9* t) { return DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, DWORD, IDirect3DBaseTexture9*)>(DEV_SetTexture)(d, stage, t); }
static HRESULT O_SetPixelShader(IDirect3DDevice9* d, IDirect3DPixelShader9* s) { return DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, IDirect3DPixelShader9*)>(DEV_SetPixelShader)(d, s); }
static HRESULT O_SetVertexShader(IDirect3DDevice9* d, IDirect3DVertexShader9* s) { return DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, IDirect3DVertexShader9*)>(DEV_SetVertexShader)(d, s); }
static HRESULT O_SetSamplerState(IDirect3DDevice9* d, DWORD s, D3DSAMPLERSTATETYPE t, DWORD v) { return DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, DWORD, D3DSAMPLERSTATETYPE, DWORD)>(DEV_SetSamplerState)(d, s, t, v); }
static HRESULT O_SetVSConst(IDirect3DDevice9* d, UINT reg, const float* v, UINT n) { return DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, const float*, UINT)>(DEV_SetVertexShaderConstantF)(d, reg, v, n); }
static HRESULT O_SetPSConst(IDirect3DDevice9* d, UINT reg, const float* v, UINT n) { return DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, const float*, UINT)>(DEV_SetPixelShaderConstantF)(d, reg, v, n); }
static HRESULT O_SetStreamSource(IDirect3DDevice9* d, UINT n, IDirect3DVertexBuffer9* vb, UINT offset, UINT stride) { return DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, IDirect3DVertexBuffer9*, UINT, UINT)>(DEV_SetStreamSource)(d, n, vb, offset, stride); }
static HRESULT O_SetIndices(IDirect3DDevice9* d, IDirect3DIndexBuffer9* ib) { return DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, IDirect3DIndexBuffer9*)>(DEV_SetIndices)(d, ib); }
static HRESULT O_SetVertexDeclaration(IDirect3DDevice9* d, IDirect3DVertexDeclaration9* v) { return DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, IDirect3DVertexDeclaration9*)>(DEV_SetVertexDeclaration)(d, v); }
static HRESULT O_SetFVF(IDirect3DDevice9* d, DWORD fvf) { return DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, DWORD)>(DEV_SetFVF)(d, fvf); }

static const char* FmtName(D3DFORMAT f, char* buf) {
	if ((DWORD)f > 0xFFFF) { memcpy(buf, &f, 4); buf[4] = 0; return buf; }
	snprintf(buf, 8, "%d", (int)f); return buf;
}

// =====================================================================================
// What a frame costs, part by part ([log] perf; 2026-10-19, the owner: "somehow back to 60fps ... without lowering
// the visual quality noticeably"). [log] perf = N: every N frames a table goes into the log; 0 = off (nothing
// is timed, no query is made).
//   GPU: a time stamp at every border between the frame's parts (the client's own draws, the water, the far land, each
//        pass of the proxy and of Comfy); the time between two stamps belongs to the part the GPU was in before the
//        second. Read five frames late, so the GPU is never waited for. A GPU that waits for the CPU waits inside some
//        part too - the CPU lines say which side is the limit.
//   CPU: the time stamp counter (a few nanoseconds a read) around every hook (the outermost only), around the client's
//        draws as DXVK takes them, around the proxy's passes, around buffer locks and around Present (where the client
//        waits for the GPU or the screen). The client's own work is the rest of the frame.
// =====================================================================================
enum PerfPart { PF_CLIENT, PF_WATER, PF_FAR, PF_HD, PF_HF, PF_IMP, PF_DOME, PF_CLOUDS, PF_SKYKEEP, PF_GRASS, PF_CFWORLD, PF_CFMAPS,
	PF_CFSUN, PF_CFVOL, PF_AIR, PF_SHADE, PF_SHADEAPPLY, PF_HAZE, PF_FRONT, PF_CFAFTER, PF_POST, PF_LABEL, PF_LATE, PF_PARTS };
static const char* const PERF_NAMES[PF_PARTS] = { "client world", "water", "far land (.wdl)", "HD tiles", "HD far land", "impostors",
	"sky dome", "clouds", "Comfy sky copy", "Comfy grass", "Comfy world end", "Comfy shadow maps", "Comfy sun shadows",
	"Comfy light march", "haze pass: copies", "haze pass: AO gather", "haze pass: AO apply", "haze pass: haze", "haze pass: clouds in front",
	"Comfy light+lamps+rays", "post", "names", "client glow+UI" };
enum { PERF_RING = 6, PERF_MARKS = 200 };
struct PerfFrame { IDirect3DQuery9* q[PERF_MARKS]; unsigned char part[PERF_MARKS]; int n; IDirect3DQuery9* freq; bool used, capped; };
static bool g_perfOn;                     // this frame is timed ([log] perf)
static PerfFrame g_pf[PERF_RING];
static int g_pfSlot;
static bool g_pfFailed;
static int g_pfCur = PF_CLIENT;           // the part the GPU is in now
static long g_pfCapped, g_pfLate;         // frames that ran out of marks / whose stamps had not come back
static double g_pfGpu[PF_PARTS], g_pfGpuMax, g_pfGpuAll;
static long g_pfGpuFrames;
static unsigned long long g_pfCpu[PF_PARTS];   // the proxy's passes on the CPU, per part
enum { PC_HOOKS, PC_DRAWS, PC_PRESENT, PC_LOCKS_CLIENT, PC_LOCKS_PROXY, PC_WATER, PC_KINDS };
static unsigned long long g_pcTicks[PC_KINDS];
static int g_pcDepth;                     // hooks inside hooks: only the outermost counts
static long g_pcDraws, g_pcFrames;
static double g_pcWorst;                  // the longest frame since the last table (ms)
static long g_pcSlow, g_pcVerySlow;       // frames longer than a 60 Hz screen allows (17.5 ms) / than two of its frames (34 ms)
static unsigned long long g_pcTickAt; static LARGE_INTEGER g_pcQpcAt, g_pcQpcFrame;

static void PerfRelease() {
	for (PerfFrame& f : g_pf) {
		for (int i = 0; i < PERF_MARKS; i++) if (f.q[i]) { f.q[i]->Release(); f.q[i] = nullptr; }
		if (f.freq) { f.freq->Release(); f.freq = nullptr; }
		f.n = 0; f.used = f.capped = false;
	}
}
static bool PerfMake(IDirect3DDevice9* d) {
	if (g_pf[0].freq) return true;
	if (g_pfFailed) return false;
	for (PerfFrame& f : g_pf) {
		bool ok = SUCCEEDED(d->CreateQuery(D3DQUERYTYPE_TIMESTAMPFREQ, &f.freq));
		for (int i = 0; i < PERF_MARKS && ok; i++) ok = SUCCEEDED(d->CreateQuery(D3DQUERYTYPE_TIMESTAMP, &f.q[i]));
		if (!ok) { PerfRelease(); g_pfFailed = true; Log("perf: no time stamp queries on this device - no GPU times"); return false; }
	}
	return true;
}
// The GPU's time since the last mark belongs to the part it was in; from here on it is in `next`.
static void PerfMark(IDirect3DDevice9* d, int next) {
	if (g_perfOn) {
		PerfFrame& f = g_pf[g_pfSlot];
		if (f.n > 0 && f.n < PERF_MARKS - 1) { f.q[f.n]->Issue(D3DISSUE_END); f.part[f.n] = (unsigned char)g_pfCur; f.n++; }
		else if (f.n > 0) f.capped = true;
	}
	(void)d;
	g_pfCur = next;
}
// One of the proxy's passes: its own GPU part between two marks, and its CPU time.
struct PerfPass {
	IDirect3DDevice9* d; int part, was; unsigned long long t;
	PerfPass(IDirect3DDevice9* dev, int p) : d(dev), part(p), was(g_pfCur), t(0) { if (g_perfOn) { PerfMark(d, p); t = __rdtsc(); } }
	~PerfPass() { if (t) { g_pfCpu[part] += __rdtsc() - t; PerfMark(d, was); } }
};
// Every hook: the outermost counts (the proxy's passes call the real methods; Comfy's go through the device's own table).
struct PerfHook {
	unsigned long long t;
	PerfHook() : t(0) { if (g_pcDepth++ == 0 && g_perfOn) t = __rdtsc(); }
	~PerfHook() { if (--g_pcDepth == 0 && t) g_pcTicks[PC_HOOKS] += __rdtsc() - t; }
};
struct PerfTicks {
	int k; unsigned long long t;
	explicit PerfTicks(int kind) : k(kind), t(g_perfOn ? __rdtsc() : 0) {}
	~PerfTicks() { if (t) g_pcTicks[k] += __rdtsc() - t; }
};
// A client draw's kind (the client's own, the water, Comfy's grass): a mark where the kind changes.
static inline void PerfDrawKind(IDirect3DDevice9* d, int part) { if (g_perfOn && part != g_pfCur) PerfMark(d, part); }
// Comfy's lock hooks (comfy_bridge.cpp): the time inside a buffer's Lock, the client's own or the proxy's (inside a hook).
bool CmPerfOn() { return g_perfOn; }
// The locks by who locked (the Lock's return address): the slowest callers go into the table.
enum { PERF_LOCKERS = 128 };
static struct { UINT_PTR at; unsigned long long ticks; long n; } g_pfLockers[PERF_LOCKERS];
void CmPerfLock(unsigned long long ticks, void* caller) {
	g_pcTicks[g_pcDepth > 0 ? PC_LOCKS_PROXY : PC_LOCKS_CLIENT] += ticks;
	const UINT_PTR at = (UINT_PTR)caller;
	unsigned h = (unsigned)(at >> 2) * 2654435761u % PERF_LOCKERS;
	for (int k = 0; k < 8; k++, h = (h + 1) % PERF_LOCKERS)
		if (g_pfLockers[h].at == at || !g_pfLockers[h].at) { g_pfLockers[h].at = at; g_pfLockers[h].ticks += ticks; g_pfLockers[h].n++; return; }
}
// Comfy's clock (Now): how often the client's thread reads it, and from where (run perf-11: 8 % of the thread in it).
static DWORD g_pfMainTid;
static struct { UINT_PTR at; long n; } g_pfNowers[64];
static long g_pfNowCalls;
void CmPerfNow(void* caller) {
	if (GetCurrentThreadId() != g_pfMainTid) return;
	g_pfNowCalls++;
	const UINT_PTR at = (UINT_PTR)caller;
	unsigned h = (unsigned)(at >> 2) * 2654435761u % 64;
	for (int k = 0; k < 8; k++, h = (h + 1) % 64)
		if (g_pfNowers[h].at == at || !g_pfNowers[h].at) { g_pfNowers[h].at = at; g_pfNowers[h].n++; return; }
}
// Comfy's seven shadow maps (comfy\shadow.cpp BenchSectionBegin/End): one part for all of them.
static int g_pfMapsWas = -1;
void CmPerfMapsBegin(IDirect3DDevice9* d) { if (g_pfMapsWas < 0) { g_pfMapsWas = g_pfCur; PerfMark(d, PF_CFMAPS); } }
void CmPerfMapsEnd(IDirect3DDevice9* d) { if (g_pfMapsWas >= 0) { PerfMark(d, g_pfMapsWas); g_pfMapsWas = -1; } }

static void PerfCollect(PerfFrame& f) {
	f.used = false;
	if (f.capped) { g_pfCapped++; return; }
	UINT64 freq = 0, first = 0, prev = 0;
	if (f.freq->GetData(&freq, sizeof freq, 0) != S_OK || !freq) { g_pfLate++; return; }
	double ms[PF_PARTS] = {};
	for (int i = 0; i < f.n; i++) {
		UINT64 t = 0;
		if (f.q[i]->GetData(&t, sizeof t, 0) != S_OK) { g_pfLate++; return; }
		if (i == 0) first = t;
		else { if (t < prev) { g_pfLate++; return; } ms[f.part[i]] += (double)(t - prev) * 1000.0 / (double)freq; }
		prev = t;
	}
	const double all = (double)(prev - first) * 1000.0 / (double)freq;
	for (int p = 0; p < PF_PARTS; p++) g_pfGpu[p] += ms[p];
	g_pfGpuAll += all; if (all > g_pfGpuMax) g_pfGpuMax = all;
	g_pfGpuFrames++;
}
// Before the client's Present is handed on: the frame's last mark.
static void PerfPresentBefore(IDirect3DDevice9* d) {
	if (!g_perfOn) return;
	PerfMark(d, PF_CLIENT);
	PerfFrame& f = g_pf[g_pfSlot];
	if (f.freq && f.n > 1) { f.freq->Issue(D3DISSUE_END); f.used = true; }
}
static void PerfTable() {
	LARGE_INTEGER q, fq; QueryPerformanceCounter(&q); QueryPerformanceFrequency(&fq);
	const unsigned long long tk = __rdtsc();
	const double secs = (q.QuadPart - g_pcQpcAt.QuadPart) / (double)fq.QuadPart;
	const double tickMs = secs > 0.0 && tk > g_pcTickAt ? secs * 1000.0 / (double)(tk - g_pcTickAt) : 0.0;
	const long n = g_pcFrames;
	if (n > 0 && tickMs > 0.0) {
		const double wall = secs * 1000.0 / n, k = tickMs / n;
		const double hooks = g_pcTicks[PC_HOOKS] * k, draws = g_pcTicks[PC_DRAWS] * k, present = g_pcTicks[PC_PRESENT] * k;
		double passes = 0.0; for (int p = 0; p < PF_PARTS; p++) passes += g_pfCpu[p] * k;
		Log("perf: frames %ld..%ld: %.2f ms a frame (%.1f fps, the longest %.1f ms, %ld over 17.5 ms, %ld over 34); CPU a frame: the client's own %.2f ms, in the proxy's hooks %.2f "
			"(DXVK taking the client's %.0f draws %.2f, the proxy's passes %.2f, Present %.2f, the rest %.2f); buffer locks: the client's %.2f, "
			"the proxy's %.2f; the water's reading %.2f", g_frame - n, g_frame, wall, 1000.0 / wall, g_pcWorst, g_pcSlow, g_pcVerySlow, wall - hooks, hooks,
			(double)g_pcDraws / n, draws, passes, present, hooks - draws - passes - present, g_pcTicks[PC_LOCKS_CLIENT] * k,
			g_pcTicks[PC_LOCKS_PROXY] * k, g_pcTicks[PC_WATER] * k);
		char line[1400]; int m = 0;
		for (int p = 0; p < PF_PARTS; p++) {
			const double c = g_pfCpu[p] * k;
			if (c >= 0.005 && m < 1300) m += snprintf(line + m, sizeof line - m, "%s%s %.2f", m ? ", " : "", PERF_NAMES[p], c);
		}
		Log("perf:   the proxy's passes on the CPU, ms a frame: %s", m ? line : "none");
		if (g_pfGpuFrames > 0) {
			m = 0;
			for (int p = 0; p < PF_PARTS; p++) {
				const double g = g_pfGpu[p] / g_pfGpuFrames;
				if (g >= 0.005 && m < 1300) m += snprintf(line + m, sizeof line - m, "%s%s %.2f", m ? ", " : "", PERF_NAMES[p], g);
			}
			Log("perf:   GPU a frame %.2f ms (the longest %.1f; %ld frames timed, %ld capped, %ld late): %s", g_pfGpuAll / g_pfGpuFrames, g_pfGpuMax,
				g_pfGpuFrames, g_pfCapped, g_pfLate, line);
		} else Log("perf:   no GPU times (%ld frames capped, %ld late)", g_pfCapped, g_pfLate);
		// who waited longest in buffer locks: the Lock's return address, as an offset into its module (this DLL: tools\perf\mapsym.py)
		std::vector<std::pair<unsigned long long, int>> lv;
		for (int i = 0; i < PERF_LOCKERS; i++) if (g_pfLockers[i].at) lv.push_back({ g_pfLockers[i].ticks, i });
		std::sort(lv.rbegin(), lv.rend());
		m = 0;
		for (size_t j = 0; j < lv.size() && j < 10 && m < 1300; j++) {
			const UINT_PTR at = g_pfLockers[lv[j].second].at;
			HMODULE hm = nullptr; char name[64] = "?";
			if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)at, &hm) && hm) {
				char path[MAX_PATH]; if (GetModuleFileNameA(hm, path, sizeof path)) { const char* s = strrchr(path, '\\'); snprintf(name, sizeof name, "%s", s ? s + 1 : path); }
			}
			m += snprintf(line + m, sizeof line - m, "%s%s+0x%lX %.2f ms (%ld)", j ? ", " : "", name, (unsigned long)(at - (UINT_PTR)hm),
				lv[j].first * k, (long)g_pfLockers[lv[j].second].n / n);
		}
		if (m) Log("perf:   buffer locks a frame by who locked: %s", line);
		// who reads Comfy's clock how often (cmproxy.dll offsets: tools\perf\mapsym.py)
		std::vector<std::pair<long, int>> nv;
		for (int i = 0; i < 64; i++) if (g_pfNowers[i].at) nv.push_back({ g_pfNowers[i].n, i });
		std::sort(nv.rbegin(), nv.rend());
		m = 0;
		for (size_t j = 0; j < nv.size() && j < 8 && m < 1300; j++)
			m += snprintf(line + m, sizeof line - m, "%s+0x%lX %.0f", j ? ", " : "", (unsigned long)(g_pfNowers[nv[j].second].at - (UINT_PTR)g_self), (double)nv[j].first / n);
		if (g_pfNowCalls) Log("perf:   Comfy's clock read %.0f times a frame, by who read it (cmproxy.dll+, a frame): %s", (double)g_pfNowCalls / n, line);
	}
	memset(g_pfLockers, 0, sizeof g_pfLockers);
	memset(g_pfNowers, 0, sizeof g_pfNowers); g_pfNowCalls = 0;
	memset(g_pcTicks, 0, sizeof g_pcTicks); memset(g_pfCpu, 0, sizeof g_pfCpu); memset(g_pfGpu, 0, sizeof g_pfGpu);
	g_pcDraws = g_pcFrames = 0; g_pcWorst = 0.0; g_pfGpuAll = g_pfGpuMax = 0.0; g_pfGpuFrames = 0; g_pfCapped = g_pfLate = 0;
	g_pcSlow = g_pcVerySlow = 0;
	g_pcQpcAt = q; g_pcTickAt = tk;
}
// ---- where the client's own thread spends its time ([log] prof; research for the 60 fps, 2026-10-19) ----
// A thread of the proxy stops the client's thread about a thousand times a second for a moment, notes where it stands (its
// instruction pointer) and lets it go on. At every reading of cmproxy.ini (a test run's next step) and every [log] prof
// seconds the log gets the shares of the modules (WoW.exe, DXVK's d3d9.dll, this DLL, the system's) and the busiest places
// in each - exports named where the module has them (ntdll's waits). Nothing is taken or allocated while the client's
// thread stands still: it may hold the heap's lock.
#ifndef CREATE_WAITABLE_TIMER_HIGH_RESOLUTION
#define CREATE_WAITABLE_TIMER_HIGH_RESOLUTION 0x00000002
#endif
static HANDLE g_profMain, g_profThread;
static volatile LONG g_profRun;
enum { PROF_MAX = 400000 };
static DWORD* g_profEip;
static DWORD* g_profCaller;                // for a sample in the system's code: the first return address on the stack into the game's
static volatile LONG g_profN;              // own modules (WoW.exe, d3d9.dll, this DLL, VanillaHelpers.dll ...), 0 = none found
static LARGE_INTEGER g_profFrom;
static DWORD g_profOwn[32][2]; static int g_profOwnN;   // those modules: base, size (taken before the sampler starts)
static DWORD g_profDx[2];                  // DXVK's d3d9.dll: base, size
static DWORD* g_profGame;                  // ... and for a sample in the system's code or in DXVK: the first return address into WoW.exe or this DLL
static bool ProfOwn(DWORD a) { for (int k = 0; k < g_profOwnN; k++) if (a - g_profOwn[k][0] < g_profOwn[k][1]) return true; return false; }
// A value on the stack that is a return address has a call right before it (call rel32, call [abs], call reg, call [reg+d]):
// a number that only happens to lie in a module's range (run perf-5: 0x989680, ten million) has not.
static bool ProfIsRet(DWORD a) {
	const BYTE* p = (const BYTE*)a;
	if (p[-5] == 0xE8) return true;                                   // call rel32
	if (p[-6] == 0xFF && (p[-5] & 0x38) == 0x10) return true;         // call [abs] / [reg+disp32]
	if (p[-3] == 0xFF && (p[-2] & 0x38) == 0x10) return true;         // call [reg+disp8]
	if (p[-2] == 0xFF && (p[-1] & 0x38) == 0x10) return true;         // call reg / [reg]
	if (p[-7] == 0xFF && (p[-6] & 0x38) == 0x10) return true;         // call [reg*s+disp32] (with a SIB byte)
	if (p[-4] == 0xFF && (p[-3] & 0x38) == 0x10) return true;         // call [reg*s+disp8]
	return false;
}
static DWORD ProfCaller(DWORD esp, DWORD* game) {
	DWORD first = 0;
	*game = 0;
	__try {
		const DWORD* s = (const DWORD*)esp;
		for (int k = 0; k < 512; k++) {
			const DWORD a = s[k];
			if (!ProfOwn(a) || !ProfIsRet(a)) continue;
			if (!first) first = a;
			if (a - g_profDx[0] >= g_profDx[1]) { *game = a; break; }   // past DXVK's own frames
		}
	} __except (EXCEPTION_EXECUTE_HANDLER) {}
	return first;
}
static DWORD WINAPI ProfThread(void*) {
	HANDLE timer = CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
	if (!timer) timer = CreateWaitableTimerW(nullptr, FALSE, nullptr);
	while (g_profRun) {
		LARGE_INTEGER due; due.QuadPart = -10000;          // one millisecond
		if (timer && SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) WaitForSingleObject(timer, 50); else Sleep(1);
		if (SuspendThread(g_profMain) == (DWORD)-1) continue;
		CONTEXT c; c.ContextFlags = CONTEXT_CONTROL;
		if (GetThreadContext(g_profMain, &c)) {
			const LONG i = g_profN;
			if (i < PROF_MAX) {
				DWORD game = 0;
				g_profEip[i] = c.Eip;
				const bool dx = c.Eip - g_profDx[0] < g_profDx[1];
				g_profCaller[i] = ProfOwn(c.Eip) && !dx ? 0 : ProfCaller(c.Esp, &game);
				if (dx) g_profCaller[i] = 0;              // DXVK's own code: only who called it
				g_profGame[i] = game;
				g_profN = i + 1;
			}
		}
		ResumeThread(g_profMain);
	}
	if (timer) CloseHandle(timer);
	return 0;
}
struct ProfModule { DWORD base, size; char name[40]; };
// The export of a module nearest below an address, or null (for ntdll's and the kernel's waits).
static const char* ProfExport(DWORD base, DWORD rva, DWORD* at) {
	__try {
		const IMAGE_DOS_HEADER* dos = (const IMAGE_DOS_HEADER*)base;
		const IMAGE_NT_HEADERS32* nt = (const IMAGE_NT_HEADERS32*)(base + dos->e_lfanew);
		const IMAGE_DATA_DIRECTORY& dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
		if (!dir.VirtualAddress) return nullptr;
		const IMAGE_EXPORT_DIRECTORY* ex = (const IMAGE_EXPORT_DIRECTORY*)(base + dir.VirtualAddress);
		const DWORD* fn = (const DWORD*)(base + ex->AddressOfFunctions);
		const DWORD* names = (const DWORD*)(base + ex->AddressOfNames);
		const WORD* ord = (const WORD*)(base + ex->AddressOfNameOrdinals);
		const char* best = nullptr; DWORD bestAt = 0;
		for (DWORD i = 0; i < ex->NumberOfNames; i++) {
			const DWORD f = fn[ord[i]];
			if (f <= rva && f >= bestAt) { bestAt = f; best = (const char*)(base + names[i]); }
		}
		*at = bestAt;
		return best;
	} __except (EXCEPTION_EXECUTE_HANDLER) { return nullptr; }
}
static void ProfReport(const char* why) {
	const LONG n = g_profN;
	LARGE_INTEGER now, fq; QueryPerformanceCounter(&now); QueryPerformanceFrequency(&fq);
	const double secs = (now.QuadPart - g_profFrom.QuadPart) / (double)fq.QuadPart;
	g_profFrom = now;
	if (n < 50) { g_profN = 0; return; }
	static ProfModule mods[256]; static int nmLast;
	int nm = 0;
	static HMODULE hm[512]; DWORD need = 0;
	BOOL listed = FALSE;
	for (int tries = 0; tries < 5 && !listed; tries++) listed = K32EnumProcessModules(GetCurrentProcess(), hm, sizeof hm, &need);
	if (!listed) { nm = nmLast; Log("prof: the module list could not be read (%lu) - the last one stands in", GetLastError()); }
	if (listed) {
		for (DWORD i = 0; i < need / sizeof(HMODULE) && i < 512 && nm < 256; i++) {
			MODULEINFO mi;
			if (!K32GetModuleInformation(GetCurrentProcess(), hm[i], &mi, sizeof mi)) continue;
			ProfModule& m = mods[nm++];
			m.base = (DWORD)(UINT_PTR)mi.lpBaseOfDll; m.size = mi.SizeOfImage;
			if (!K32GetModuleBaseNameA(GetCurrentProcess(), hm[i], m.name, sizeof m.name)) strcpy(m.name, "?");
		}
		if (nm == 0) { nm = nmLast; Log("prof: no module could be described (%lu) - the last list stands in", GetLastError()); }
		else nmLast = nm;
	}
	std::unordered_map<int, long> perMod;                         // module index (-1 = none) -> samples
	std::unordered_map<unsigned long long, long> perPlace;        // (module << 32) | bucket -> samples
	std::unordered_map<unsigned long long, long> perCaller;       // the system's samples by the game's code that called into it
	std::unordered_map<DWORD, long> perGame;                      // the samples in DXVK or the system by the call site in WoW.exe / this DLL
	long inSystem = 0, viaGame = 0;
	auto modOf = [&](DWORD a) { for (int k = 0; k < nm; k++) if (a - mods[k].base < mods[k].size) return k; return -1; };
	for (LONG i = 0; i < n; i++) {
		const DWORD eip = g_profEip[i];
		const int m = modOf(eip);
		perMod[m]++;
		const DWORD rva = m >= 0 ? eip - mods[m].base : eip;
		const bool exe = m >= 0 && (mods[m].base == 0x400000);
		perPlace[((unsigned long long)(unsigned)(m + 1) << 32) | (exe ? (rva & ~0x3Fu) : (rva & ~0xFu))]++;   // WoW.exe in 64-byte pieces, the rest in 16
		if (g_profGame && g_profGame[i]) { perGame[g_profGame[i]]++; viaGame++; }
		const DWORD c = g_profCaller ? g_profCaller[i] : 0;
		if (!c) continue;
		inSystem++;
		const int cm = modOf(c);
		perCaller[((unsigned long long)(unsigned)(cm + 1) << 32) | (cm >= 0 ? c - mods[cm].base : c)]++;
	}
	g_profN = 0;
	std::vector<std::pair<long, int>> mv;
	for (auto& it : perMod) mv.push_back({ it.second, it.first });
	std::sort(mv.rbegin(), mv.rend());
	char line[1600]; int len = 0;
	for (size_t i = 0; i < mv.size() && len < 1400; i++)
		len += snprintf(line + len, sizeof line - len, "%s%s %.1f %%", i ? ", " : "", mv[i].second >= 0 ? mods[mv[i].second].name : "(no module)", 100.0 * mv[i].first / n);
	Log("prof: %s - %.1f s, %ld samples of the client's thread (%.0f a second): %s", why, secs, (long)n, n / (secs > 0.0 ? secs : 1.0), line);
	// the busiest places of the four busiest modules
	for (size_t i = 0; i < mv.size() && i < 4; i++) {
		const int m = mv[i].second;
		std::vector<std::pair<long, DWORD>> pv;
		for (auto& it : perPlace) if ((int)(it.first >> 32) - 1 == m) pv.push_back({ it.second, (DWORD)it.first });
		std::sort(pv.rbegin(), pv.rend());
		len = 0;
		for (size_t j = 0; j < pv.size() && j < 16 && len < 1400; j++) {
			DWORD at = 0;
			const char* ex = m >= 0 && mods[m].base != 0x400000 ? ProfExport(mods[m].base, pv[j].second, &at) : nullptr;
			if (m >= 0 && mods[m].base == 0x400000) len += snprintf(line + len, sizeof line - len, "%s0x%06lX %.1f", j ? ", " : "", (unsigned long)(mods[m].base + pv[j].second), 100.0 * pv[j].first / n);
			else if (ex) len += snprintf(line + len, sizeof line - len, "%s%s+0x%lX %.1f", j ? ", " : "", ex, (unsigned long)(pv[j].second - at), 100.0 * pv[j].first / n);
			else len += snprintf(line + len, sizeof line - len, "%s+0x%lX %.1f", j ? ", " : "", (unsigned long)pv[j].second, 100.0 * pv[j].first / n);
		}
		Log("prof:   %s, %% of all samples: %s", m >= 0 ? mods[m].name : "(no module)", line);
	}
	// the time in the system's code (waits, sleeps, the driver) by the return address of the game's code that called it
	if (inSystem > 0) {
		std::vector<std::pair<long, unsigned long long>> cv;
		for (auto& it : perCaller) cv.push_back({ it.second, it.first });
		std::sort(cv.rbegin(), cv.rend());
		len = 0;
		for (size_t j = 0; j < cv.size() && j < 16 && len < 1400; j++) {
			const int cm = (int)(cv[j].second >> 32) - 1;
			const DWORD rva = (DWORD)cv[j].second;
			if (cm >= 0 && mods[cm].base == 0x400000) len += snprintf(line + len, sizeof line - len, "%sWoW.exe 0x%06lX %.1f", j ? ", " : "", (unsigned long)(mods[cm].base + rva), 100.0 * cv[j].first / n);
			else len += snprintf(line + len, sizeof line - len, "%s%s+0x%lX %.1f", j ? ", " : "", cm >= 0 ? mods[cm].name : "?", (unsigned long)rva, 100.0 * cv[j].first / n);
		}
		Log("prof:   the system's code (%.1f %% of all samples), by the return address it was called from: %s", 100.0 * inSystem / n, line);
	}
	// the time in DXVK and in the system's code by the call site in WoW.exe or this DLL that led there
	if (viaGame > 0) {
		std::vector<std::pair<long, DWORD>> gv;
		for (auto& it : perGame) gv.push_back({ it.second, it.first });
		std::sort(gv.rbegin(), gv.rend());
		len = 0;
		for (size_t j = 0; j < gv.size() && j < 16 && len < 1400; j++) {
			const int gm = modOf(gv[j].second);
			if (gm >= 0 && mods[gm].base == 0x400000) len += snprintf(line + len, sizeof line - len, "%sWoW.exe 0x%06lX %.1f", j ? ", " : "", (unsigned long)gv[j].second, 100.0 * gv[j].first / n);
			else len += snprintf(line + len, sizeof line - len, "%s%s+0x%lX %.1f", j ? ", " : "", gm >= 0 ? mods[gm].name : "?", (unsigned long)(gm >= 0 ? gv[j].second - mods[gm].base : gv[j].second), 100.0 * gv[j].first / n);
		}
		Log("prof:   DXVK and the system's code (%.1f %% of all samples), by the call site in the game or this DLL: %s", 100.0 * viaGame / n, line);
	}
}
// At Present: start or stop the sampler as [log] prof says, and a report every so many seconds.
static void ProfTick() {
	if (g_profEvery > 0 && !g_profRun) {
		if (!g_profEip) g_profEip = (DWORD*)malloc(PROF_MAX * sizeof(DWORD));
		if (!g_profCaller) g_profCaller = (DWORD*)malloc(PROF_MAX * sizeof(DWORD));
		if (!g_profGame) g_profGame = (DWORD*)malloc(PROF_MAX * sizeof(DWORD));
		if (!g_profMain) DuplicateHandle(GetCurrentProcess(), GetCurrentThread(), GetCurrentProcess(), &g_profMain, THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, 0);
		if (!g_profEip || !g_profCaller || !g_profGame || !g_profMain) return;
		{ MODULEINFO mi; if (g_real && K32GetModuleInformation(GetCurrentProcess(), g_real, &mi, sizeof mi)) { g_profDx[0] = (DWORD)(UINT_PTR)mi.lpBaseOfDll; g_profDx[1] = mi.SizeOfImage; } }
		// the game's own modules: everything loaded from outside the Windows folder (WoW.exe, DXVK, this DLL, the loader's)
		{
			char win[MAX_PATH] = {}; GetWindowsDirectoryA(win, sizeof win);
			const size_t wl = strlen(win);
			HMODULE hm[256]; DWORD need = 0;
			g_profOwnN = 0;
			if (K32EnumProcessModules(GetCurrentProcess(), hm, sizeof hm, &need)) {
				for (DWORD i = 0; i < need / sizeof(HMODULE) && g_profOwnN < 32; i++) {
					char path[MAX_PATH]; MODULEINFO mi;
					if (!K32GetModuleFileNameExA(GetCurrentProcess(), hm[i], path, sizeof path) || !K32GetModuleInformation(GetCurrentProcess(), hm[i], &mi, sizeof mi)) continue;
					if (_strnicmp(path, win, wl) == 0) continue;
					g_profOwn[g_profOwnN][0] = (DWORD)(UINT_PTR)mi.lpBaseOfDll; g_profOwn[g_profOwnN][1] = mi.SizeOfImage; g_profOwnN++;
				}
			}
		}
		g_profN = 0; QueryPerformanceCounter(&g_profFrom);
		g_profRun = 1;
		g_profThread = CreateThread(nullptr, 0, ProfThread, nullptr, 0, nullptr);
		if (!g_profThread) { g_profRun = 0; return; }
		SetThreadPriority(g_profThread, THREAD_PRIORITY_TIME_CRITICAL);
		Log("prof: the sampler runs, a report every %d s and at every reading of the settings", g_profEvery);
		return;
	}
	if (g_profEvery <= 0 && g_profRun) {
		g_profRun = 0;
		if (g_profThread) { WaitForSingleObject(g_profThread, 1000); CloseHandle(g_profThread); g_profThread = nullptr; }
		ProfReport("stopped");
		return;
	}
	if (g_profRun) {
		LARGE_INTEGER now, fq; QueryPerformanceCounter(&now); QueryPerformanceFrequency(&fq);
		if ((now.QuadPart - g_profFrom.QuadPart) / (double)fq.QuadPart >= g_profEvery) ProfReport("every so many seconds");
	}
}

// After Present: the frame's wall time, a table now and then, and the next frame's first mark (its stamps read when
// their slot comes round again).
static void PerfPresentAfter(IDirect3DDevice9* d) {
	if (!g_pfMainTid) g_pfMainTid = GetCurrentThreadId();       // the client's own thread (Present comes from it)
	if (g_perfOn) {
		LARGE_INTEGER q, fq; QueryPerformanceCounter(&q); QueryPerformanceFrequency(&fq);
		if (g_pcQpcFrame.QuadPart) { const double ms = (q.QuadPart - g_pcQpcFrame.QuadPart) * 1000.0 / fq.QuadPart; if (ms > g_pcWorst) g_pcWorst = ms; if (ms > 17.5) g_pcSlow++; if (ms > 34.0) g_pcVerySlow++; }
		g_pcQpcFrame = q;
		if (++g_pcFrames >= g_perfEvery) PerfTable();
	}
	const bool was = g_perfOn;
	g_perfOn = g_perfEvery > 0;
	if (g_perfOn && !was) {           // switched on: a fresh stretch
		memset(g_pcTicks, 0, sizeof g_pcTicks); memset(g_pfCpu, 0, sizeof g_pfCpu); memset(g_pfGpu, 0, sizeof g_pfGpu);
		g_pcDraws = g_pcFrames = 0; g_pcWorst = 0.0; g_pfGpuAll = g_pfGpuMax = 0.0; g_pfGpuFrames = 0; g_pfCapped = g_pfLate = 0;
		g_pcSlow = g_pcVerySlow = 0;
		QueryPerformanceCounter(&g_pcQpcAt); g_pcQpcFrame = g_pcQpcAt; g_pcTickAt = __rdtsc();
		Log("perf: timing on, a table every %d frames", g_perfEvery);
	}
	g_pfSlot = (g_pfSlot + 1) % PERF_RING;
	PerfFrame& f = g_pf[g_pfSlot];
	if (f.used) PerfCollect(f);
	f.n = 0; f.used = f.capped = false;
	g_pfCur = PF_CLIENT; g_pfMapsWas = -1;
	if (g_perfOn && PerfMake(d)) { f.q[0]->Issue(D3DISSUE_END); f.part[0] = PF_CLIENT; f.n = 1; }
}

// =====================================================================================
// Stage 2: the water
// =====================================================================================
static IDirect3DVertexShader9* g_waterVS;
static IDirect3DPixelShader9* g_waterPS;
static IDirect3DTexture9* g_sceneTex;   // the picture so far, copied at the frame's first water draw
static IDirect3DTexture9* g_depthTex;   // the depth buffer at that moment (INTZ)
static IDirect3DTexture9* g_normalTex;  // wave normals, generated once
static IDirect3DTexture9* g_chopTex;    // wind chop: many short irregular waves, generated once
static UINT g_copyW, g_copyH;
static long g_waterFrame = -1;          // frame whose copies are in the textures
static IDirect3DTexture9* g_depthBound;  // what goes into the depth sampler this frame
static int g_depthLogged;
static int g_reszOk = -1;               // whether the RESZ copy is offered: -1 = not asked yet
static bool g_waterBroken;              // something failed: leave the client's water alone
static int g_waterDrawsLogged;
static INT g_dipBase; static UINT g_dipMin, g_dipVerts; // the indexed draw under way
static LARGE_INTEGER g_qpcFreq, g_qpcStart;
static float g_seconds;                 // since the proxy's shaders were made, as of the frame's first water draw
static float g_vpMinZ, g_vpInvRange;    // the viewport's depth range in that frame

// ---- the proxy's own water grid (waves as geometry) ----
// The client's water is one vertex every 4.17 yards (9 x 9 per chunk): too coarse to carry a wave.
// For a chunk whose 81 vertices form a regular grid the proxy draws a finer grid of its own in the
// same place: GRID cells per chunk side next to the camera, coarser with distance. The vertex shader
// puts each vertex where the client's surface is (heights of the 81 vertices, interpolated) and lifts
// it by the waves. Cells the client does not draw (no water there) are cut out in the pixel shader.
enum { GRID = 64, GRID_LEVELS = 4, VS_BORROWED_FROM = 200, VS_BORROWED = 56 };
static IDirect3DVertexShader9* g_gridVS;
static IDirect3DVertexBuffer9* g_gridVB;
static IDirect3DIndexBuffer9* g_gridIB[GRID_LEVELS];   // level 0 = every vertex, 1 = every second, ...
static IDirect3DVertexDeclaration9* g_gridDecl;
// A level is used from this distance (yards, nearest point of the chunk) on: 1, 2 and 4 times the
// first border. water_grid_vs.hlsl gets the first border and does the rest with it: it slides the
// vertices a coarser neighbour does not have onto their neighbours before the border (no gaps), and
// fades each wave out before the surface gets too coarse for it.
static const float GRID_FIRST = 90.0f;
static const float GRID_FROM[GRID_LEVELS] = { 0.0f, GRID_FIRST, 2 * GRID_FIRST, 4 * GRID_FIRST };

// What the proxy knows about one chunk of the client's water, read from the client's buffers.
struct Chunk {
	long checked;              // frame of the last look into the buffers
	unsigned char raw[81 * 40]; // the 81 vertices as they were read: another chunk in the same place shows here
	unsigned short idx[400]; UINT idxBytes;   // ... and its indices
	IDirect3DIndexBuffer9* ib; UINT start, prims; // the indices the mask was read from
	bool grid;                 // a regular 9 x 9 grid: the finer grid can stand in
	float h[84], ramp[84];     // per vertex: height (local z), coordinate into the colour ramp
	float origin[2], stepR[2], stepC[2]; // local x, y of vertex 0 and the steps to the next row and column
	float rows[8];             // per row of cells one byte: bit c set = cell c has water
};
static std::unordered_map<unsigned long long, Chunk> g_chunks;
static long g_gridDraws, g_plainDraws;  // water draws by the grid and by the client's own vertices, since the last line in the log
static long g_chunkSwaps;               // how often a place in the client's buffers held another chunk than the one read before

// A surface with waves has to hide its own far side, so the grid writes depth - which the client's
// water never does, and the characters it draws after the water must not be tested against the
// water's surface. After the last water draw of a frame the grid is therefore drawn once more with
// water_depth_ps.hlsl, which puts the depth from before the water back. That needs the depth COPY:
// while the pixel shader reads the very depth buffer in use (no multisampling, see g_depthMode)
// nothing may be written to it, and the grid is not used.
static IDirect3DPixelShader9* g_restorePS;
struct Drawn { float vs[VS_BORROWED][4]; float rows[8]; int level; };  // one grid draw of this frame: its vertex constants and its cells
static std::vector<Drawn> g_drawn;
static bool g_depthLive;                // the depth sampler holds the depth buffer in use, not a copy

// The grid's vertex shader needs more constants than fit anywhere the client surely leaves alone, so
// it borrows registers 200..255 for the water draws of a frame and hands the client's values back
// before the client's next draw of its own.
static float g_vsSaved[VS_BORROWED][4];
static bool g_vsBorrowed;

static void* LoadFile(const char* name, size_t* size) {
	char path[MAX_PATH];
	snprintf(path, sizeof path, "%s%s", g_dir, name);
	FILE* f = fopen(path, "rb");
	if (!f) return nullptr;
	fseek(f, 0, SEEK_END); long n = ftell(f); fseek(f, 0, SEEK_SET);
	void* p = malloc(n);
	if (fread(p, 1, n, f) != (size_t)n) { free(p); p = nullptr; }
	fclose(f);
	if (size) *size = n;
	return p;
}

// Foam as a tileable lace: the borders between the cells of scattered points (the second-nearest
// point minus the nearest is small there). `cells` points per side of the tile; adds to out (N x N).
static void AddLace(float* out, int N, int cells, float width, float weight, unsigned seed) {
	auto rnd = [&seed]() { seed = seed * 1664525u + 1013904223u; return (seed >> 8) / 16777216.0f; };
	float* px = (float*)malloc(sizeof(float) * cells * cells * 2);
	for (int i = 0; i < cells * cells; i++) { px[i * 2] = (i % cells + rnd()) / cells; px[i * 2 + 1] = (i / cells + rnd()) / cells; }
	for (int y = 0; y < N; y++) for (int x = 0; x < N; x++) {
		float u = (x + 0.5f) / N, v = (y + 0.5f) / N, f1 = 9, f2 = 9;
		int cx = (int)(u * cells), cy = (int)(v * cells);
		for (int oy = -1; oy <= 1; oy++) for (int ox = -1; ox <= 1; ox++) {
			int ix = (cx + ox + cells) % cells, iy = (cy + oy + cells) % cells;
			// the point of a cell across the tile's edge counts from the other side
			float dx = px[(iy * cells + ix) * 2] + (float)((cx + ox) < 0 ? -1 : (cx + ox) >= cells ? 1 : 0) - u;
			float dy = px[(iy * cells + ix) * 2 + 1] + (float)((cy + oy) < 0 ? -1 : (cy + oy) >= cells ? 1 : 0) - v;
			float dist = sqrtf(dx * dx + dy * dy) * cells;
			if (dist < f1) { f2 = f1; f1 = dist; } else if (dist < f2) f2 = dist;
		}
		float line = 1.0f - (f2 - f1) / width;
		if (line > 0) out[y * N + x] += weight * line * line * (3.0f - 2.0f * line);
	}
	free(px);
}

// A tileable wave height field out of sines with whole-number frequencies; its slopes as a normal
// map (red, green), its height (alpha), and a foam pattern (blue).
static void MakeNormalMap(IDirect3DDevice9* d) {
	const int N = 256;
	if (FAILED(d->CreateTexture(N, N, 0, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &g_normalTex, nullptr))) { g_normalTex = nullptr; return; }
	float* foam = (float*)calloc(N * N, sizeof(float));
	AddLace(foam, N, 7, 0.34f, 0.85f, 777);
	AddLace(foam, N, 15, 0.30f, 0.45f, 4242);
	struct Wave { int fx, fy; float amp, phase; };
	// From 5 waves across the tile up: with the few long ones of the first cut (2..23) every tile showed
	// the same big blobs, and the tiles were plain to see in still water.
	const int WAVES = 56;
	Wave waves[WAVES];
	unsigned seed = 12345;
	auto rnd = [&seed]() { seed = seed * 1664525u + 1013904223u; return (seed >> 8) / 16777216.0f; };
	for (int i = 0; i < WAVES; i++) {
		int f = 5 + (int)(rnd() * 24);               // 5..28 waves across the tile
		float ang = rnd() * 6.2831853f;
		waves[i].fx = (int)floorf(cosf(ang) * f + 0.5f);
		waves[i].fy = (int)floorf(sinf(ang) * f + 0.5f);
		if (waves[i].fx == 0 && waves[i].fy == 0) waves[i].fx = 1;
		float len = sqrtf((float)(waves[i].fx * waves[i].fx + waves[i].fy * waves[i].fy));
		waves[i].amp = 1.0f / powf(len, 0.9f);       // small waves are lower
		waves[i].phase = rnd() * 6.2831853f;
	}
	float* dx = (float*)malloc(sizeof(float) * N * N * 3);
	float maxSlope = 1e-6f;
	for (int y = 0; y < N; y++) for (int x = 0; x < N; x++) {
		float u = x / (float)N * 6.2831853f, v = y / (float)N * 6.2831853f, sx = 0, sy = 0, h = 0;
		for (int i = 0; i < WAVES; i++) {
			float a = waves[i].fx * u + waves[i].fy * v + waves[i].phase;
			float c = cosf(a) * waves[i].amp;
			h += sinf(a) * waves[i].amp; sx += c * waves[i].fx; sy += c * waves[i].fy;
		}
		dx[(y * N + x) * 3] = sx; dx[(y * N + x) * 3 + 1] = sy; dx[(y * N + x) * 3 + 2] = h;
		if (fabsf(sx) > maxSlope) maxSlope = fabsf(sx);
		if (fabsf(sy) > maxSlope) maxSlope = fabsf(sy);
	}
	// level 0: slopes scaled to -1..1 in red and green, height in alpha
	unsigned char* prev = (unsigned char*)malloc(N * N * 4);
	for (int i = 0; i < N * N; i++) {
		float sx = dx[i * 3] / maxSlope, sy = dx[i * 3 + 1] / maxSlope, h = dx[i * 3 + 2];
		prev[i * 4 + 2] = (unsigned char)(127.5f + 127.5f * sx);  // R
		prev[i * 4 + 1] = (unsigned char)(127.5f + 127.5f * sy);  // G
		float b = foam[i] * 255.0f; prev[i * 4 + 0] = (unsigned char)(b > 255 ? 255 : b); // B: foam
		float a = 127.5f + h * 40.0f; prev[i * 4 + 3] = (unsigned char)(a < 0 ? 0 : a > 255 ? 255 : a);
	}
	free(dx); free(foam);
	int levels = g_normalTex->GetLevelCount(), size = N;
	for (int level = 0; level < levels && size >= 1; level++) {
		D3DLOCKED_RECT lr;
		if (SUCCEEDED(g_normalTex->LockRect(level, &lr, nullptr, 0))) {
			for (int y = 0; y < size; y++) memcpy((char*)lr.pBits + y * lr.Pitch, prev + y * size * 4, size * 4);
			g_normalTex->UnlockRect(level);
		}
		int half = size / 2;
		if (half < 1) break;
		unsigned char* next = (unsigned char*)malloc(half * half * 4);
		for (int y = 0; y < half; y++) for (int x = 0; x < half; x++) for (int c = 0; c < 4; c++)
			next[(y * half + x) * 4 + c] = (unsigned char)((prev[((2 * y) * size + 2 * x) * 4 + c] + prev[((2 * y) * size + 2 * x + 1) * 4 + c] +
				prev[((2 * y + 1) * size + 2 * x) * 4 + c] + prev[((2 * y + 1) * size + 2 * x + 1) * 4 + c] + 2) / 4);
		free(prev); prev = next; size = half;
	}
	free(prev);
	Log("water: normal map %dx%d, %d levels", N, N, levels);
}

// A tileable field of wind chop: many short sines within a sector around the wind, each with its own
// length and phase. A handful of straight wave trains crossing each other draws a lattice of diamonds
// all over the water (the owner, 2026-10-10: "far too tiling"); 140 of them with short crests do not.
// One tile covers 40 yards (CHOP_TILE in water_ps.hlsl), the waves are 1 to 6 yards long and run within
// 40 degrees of the wind (50 degrees, CHOP_WIND there). Slopes in red and green: -1..1 = four times
// their mean size; height in alpha.
static void MakeChopMap(IDirect3DDevice9* d) {
	const int N = 512, WAVES = 140;
	if (FAILED(d->CreateTexture(N, N, 0, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &g_chopTex, nullptr))) { g_chopTex = nullptr; return; }
	const float WIND = 0.8727f, SPREAD = 0.6981f, SHORTEST = 40.0f, LONGEST = 40.0f / 6.0f;   // the last two: waves across the tile
	unsigned seed = 20261010;
	auto rnd = [&seed]() { seed = seed * 1664525u + 1013904223u; return (seed >> 8) / 16777216.0f; };
	float* sum = (float*)calloc(N * N * 3, sizeof(float));
	float* tab = (float*)malloc(sizeof(float) * N * 4);
	for (int i = 0; i < WAVES; i++) {
		// evenly over the piece of the ring: as many more short waves as there is room for them
		float f = sqrtf(LONGEST * LONGEST + rnd() * (SHORTEST * SHORTEST - LONGEST * LONGEST)), off = (rnd() * 2.0f - 1.0f) * SPREAD;
		int fx = (int)floorf(cosf(WIND + off) * f + 0.5f), fy = (int)floorf(sinf(WIND + off) * f + 0.5f);
		float len = sqrtf((float)(fx * fx + fy * fy)), phase = rnd() * 6.2831853f;
		if (len < 1.0f) continue;
		float amp = cosf(off / SPREAD * 1.5708f) / len;      // height goes with the length: every length is equally steep
		for (int x = 0; x < N; x++) {
			float u = x / (float)N * 6.2831853f;
			tab[x * 4] = sinf(fx * u); tab[x * 4 + 1] = cosf(fx * u); tab[x * 4 + 2] = sinf(fy * u + phase); tab[x * 4 + 3] = cosf(fy * u + phase);
		}
		for (int y = 0; y < N; y++) {
			float sy = tab[y * 4 + 2], cy = tab[y * 4 + 3];
			float* row = sum + y * N * 3;
			for (int x = 0; x < N; x++) {
				float s = tab[x * 4] * cy + tab[x * 4 + 1] * sy, c = (tab[x * 4 + 1] * cy - tab[x * 4] * sy) * amp;
				row[x * 3] += c * fx; row[x * 3 + 1] += c * fy; row[x * 3 + 2] += s * amp;
			}
		}
	}
	free(tab);
	double mean = 0, high = 1e-9;
	for (int i = 0; i < N * N; i++) {
		mean += sum[i * 3] * sum[i * 3] + sum[i * 3 + 1] * sum[i * 3 + 1];
		if (fabsf(sum[i * 3 + 2]) > high) high = fabsf(sum[i * 3 + 2]);
	}
	float scale = 127.5f / (4.0f * (float)sqrt(mean / (N * N)));
	unsigned char* prev = (unsigned char*)malloc(N * N * 4);
	for (int i = 0; i < N * N; i++) {
		float r = 127.5f + sum[i * 3] * scale, g = 127.5f + sum[i * 3 + 1] * scale;
		prev[i * 4 + 2] = (unsigned char)(r < 0 ? 0 : r > 255 ? 255 : r);
		prev[i * 4 + 1] = (unsigned char)(g < 0 ? 0 : g > 255 ? 255 : g);
		prev[i * 4 + 0] = 0;
		prev[i * 4 + 3] = (unsigned char)(127.5f + 127.0f * sum[i * 3 + 2] / (float)high);
	}
	free(sum);
	int levels = g_chopTex->GetLevelCount(), size = N;
	for (int level = 0; level < levels && size >= 1; level++) {
		D3DLOCKED_RECT lr;
		if (SUCCEEDED(g_chopTex->LockRect(level, &lr, nullptr, 0))) {
			for (int y = 0; y < size; y++) memcpy((char*)lr.pBits + y * lr.Pitch, prev + y * size * 4, size * 4);
			g_chopTex->UnlockRect(level);
		}
		int half = size / 2;
		if (half < 1) break;
		unsigned char* next = (unsigned char*)malloc(half * half * 4);
		for (int y = 0; y < half; y++) for (int x = 0; x < half; x++) for (int c = 0; c < 4; c++)
			next[(y * half + x) * 4 + c] = (unsigned char)((prev[((2 * y) * size + 2 * x) * 4 + c] + prev[((2 * y) * size + 2 * x + 1) * 4 + c] +
				prev[((2 * y + 1) * size + 2 * x) * 4 + c] + prev[((2 * y + 1) * size + 2 * x + 1) * 4 + c] + 2) / 4);
		free(prev); prev = next; size = half;
	}
	free(prev);
	Log("water: chop map %dx%d, %d levels", N, N, levels);
}

// ---- the wave spectrum (cut 7, 2026-10-14) ----
// [water] spectrum = 1 puts two tiles of a wave spectrum where the chop map and the ripple map were. Those
// were sums of sines (140 within 40 degrees of the wind, 56 at random), looked up at the bent place: their
// crests ran straight and alike, bent into arcs, and the glint drew combs, dot lattices and fingerprints
// (the owner's video of 2026-10-14, Gilneas by night; an offline model of the shader drew the same). A
// spectrum holds thousands of waves with random phases, each running at its own speed (w = sqrt(g k)): no
// two stretches of water look alike, and a spark lives about as long as on real water (a tenth of a second;
// the chop map was only pushed along, its sparks lived half as long again). Both tiles are computed anew for
// every frame by an FFT on a thread of their own; the frame takes the newest finished pair:
//   tile A: 37.3 yards, 256 x 256 texels, waves from 6.5 down to 0.6 yards (the long waves of waves.hlsli lie above)
//   tile B: 4.27 yards, 128 x 128 texels, waves from 0.6 down to 0.075 yards
// A texel holds the slopes (x, y) and the mean of their squares. The mip levels average both, so what a pixel
// cannot resolve comes out as variance (mean of the squares minus the square of the mean) - water_ps.hlsl
// takes it as the roughness of the glint: single sharp sparks near by, a soft sheen far away, no shimmer.
// The waves spread around the wind ([water] wind, degrees in world axes) as cos(angle / 2) ^ (2 spread);
// their heights fall with the wave number as k^-4, so every octave carries the same slope.
struct OceanTile {
	int n, bits; float L, shortest, longest;
	float* h0;      // re, im per wave number: the spectrum at time 0, made to a slope variance of 1
	float* h0m;     // conj(h0(-k))
	float* kx; float* ky; double* w;
	int* live; int lives;   // the wave numbers that carry anything (outside the band and against the wind: none)
	int* rev;       // bit reversal of 0 .. n - 1
	float* z;       // work: re, im
	float* lv;      // work: slopes x, y and their squares, all levels
	unsigned short* out;   // the texture as it goes up: all levels, four halves per texel (R, G, B, A)
	int texels;     // over all levels
	float madeWind, madeSpread;
	IDirect3DTexture9* tex;
};
static OceanTile g_tiles[2] = { { 256, 8, 37.3f, 0.6f, 6.5f }, { 128, 7, 4.27f, 0.075f, 0.6f } };
static float* g_oceanTw;                // exp(2 pi i k / 256), k < 128 (the smaller tile takes every second one)
static HANDLE g_oceanThread, g_oceanWake;
static volatile LONG g_oceanState;     // 0 idle, 1 the thread works, 2 a result waits to go up
static double g_oceanJob[6];           // time (s), slope variance A, B, wind (degrees), spread A, B
static bool g_oceanReady, g_oceanBroken;
static long g_oceanUps, g_oceanWaits;  // results taken up / frames that found the thread still at work
static double g_oceanMs;               // the thread's time, summed over the results since the last line in the log
static int g_waterBodyLogged = -1;     // what the glint's light came from when the log last said so (see WaterBody)
static int g_waterEndLogged = -1;      // the real terrain's end the log last named (see RealTerrainEnd)

static unsigned short ToHalf(float f) {
	unsigned x; memcpy(&x, &f, 4);
	unsigned sign = (x >> 16) & 0x8000u;
	int e = (int)((x >> 23) & 0xff) - 127 + 15;
	if (e <= 0) return (unsigned short)sign;                // under 6e-5: nothing (slopes that small do not show)
	if (e >= 31) return (unsigned short)(sign | 0x7bffu);   // the largest half
	return (unsigned short)(sign | (((unsigned)e << 10) + (((x & 0x7fffff) + 0x1000u) >> 13)));
}

// In place, inverse (exp(+i ...)), not divided by n: n complex numbers `stride` numbers apart.
static void OceanFft(float* a, int n, const int* rev, int stride) {
	const int twStep = 256 / n;
	for (int i = 0; i < n; i++) {
		const int j = rev[i];
		if (j > i) {
			float* p = a + 2 * i * stride; float* q = a + 2 * j * stride;
			float t0 = p[0], t1 = p[1]; p[0] = q[0]; p[1] = q[1]; q[0] = t0; q[1] = t1;
		}
	}
	for (int len = 2; len <= n; len <<= 1) {
		const int half = len >> 1, step = (n / len) * twStep;
		for (int i = 0; i < n; i += len)
			for (int k = 0; k < half; k++) {
				const float wr = g_oceanTw[2 * k * step], wi = g_oceanTw[2 * k * step + 1];
				float* u = a + 2 * (i + k) * stride; float* v = a + 2 * (i + k + half) * stride;
				const float tr = v[0] * wr - v[1] * wi, ti = v[0] * wi + v[1] * wr;
				v[0] = u[0] - tr; v[1] = u[1] - ti; u[0] += tr; u[1] += ti;
			}
	}
}

// The slopes of tile `t` at time `sec` into t.z (x = real part, y = imaginary part), times `scale`.
static void OceanSlopes(OceanTile& t, double sec, float scale) {
	const int n = t.n;
	// (the first pass, cmproxy wa-001, took 18.5 ms a pair on the thread: fmod, cos and sin in double for every
	// one of the 81920 wave numbers, most of them empty. Now only the live ones, the turn reduced by a floor.)
	memset(t.z, 0, sizeof(float) * 2 * n * n);
	for (int j = 0; j < t.lives; j++) {
		const int i = t.live[j];
		double x = t.w[i] * sec;
		x -= floor(x * 0.15915494309189535) * 6.283185307179586;
		const float ph = (float)x, c = cosf(ph), s = sinf(ph);
		// h = h0 exp(-i ph) + conj(h0(-k)) exp(+i ph): every wave runs along its k
		const float* a = t.h0 + 2 * i; const float* b = t.h0m + 2 * i;
		const float hr = a[0] * c + a[1] * s + b[0] * c - b[1] * s;
		const float hi = a[1] * c - a[0] * s + b[1] * c + b[0] * s;
		// slope x + i slope y = (i kx - ky) h: two real pictures out of one transform
		t.z[2 * i] = (-t.kx[i] * hi - t.ky[i] * hr) * scale;
		t.z[2 * i + 1] = (t.kx[i] * hr - t.ky[i] * hi) * scale;
	}
	for (int r = 0; r < n; r++) OceanFft(t.z + 2 * r * n, n, t.rev, 1);
	for (int c = 0; c < n; c++) OceanFft(t.z + 2 * c, n, t.rev, n);
}

// The spectrum of tile t for a wind and a spread (deterministic: the same water at every start).
static void OceanMake(OceanTile& t, float windDeg, float spread) {
	const int n = t.n, nn = n * n;
	const float GRAVITY = 10.7f;   // yards per second squared, as waves.hlsli
	const float kMin = 6.2831853f / t.longest, kMax = 6.2831853f / t.shortest, wind = windDeg * 0.01745329f;
	unsigned seed = 20261014u + (unsigned)n;
	auto rnd = [&seed]() { seed = seed * 1664525u + 1013904223u; return ((seed >> 8) + 0.5f) / 16777216.0f; };
	for (int iy = 0; iy < n; iy++) for (int ix = 0; ix < n; ix++) {
		const int i = iy * n + ix, fx = ix < n / 2 ? ix : ix - n, fy = iy < n / 2 ? iy : iy - n;
		const float kx = 6.2831853f * fx / t.L, ky = 6.2831853f * fy / t.L, k = sqrtf(kx * kx + ky * ky);
		t.kx[i] = kx; t.ky[i] = ky; t.w[i] = sqrt((double)GRAVITY * k);
		// two normal numbers (Box-Muller), drawn for every wave number so the order never changes
		const float u1 = rnd(), u2 = rnd(), m = sqrtf(-2.0f * logf(u1));
		const float g1 = m * cosf(6.2831853f * u2), g2 = m * sinf(6.2831853f * u2);
		float P = 0.0f;
		if (k > 0.0f) {
			const float lk = logf(k);
			float lo = (lk - logf(kMin)) / 0.35f + 0.5f, hi = (logf(kMax) - lk) / 0.35f + 0.5f;
			lo = lo < 0 ? 0 : lo > 1 ? 1 : lo; hi = hi < 0 ? 0 : hi > 1 ? 1 : hi;
			const float side = fabsf(cosf((atan2f(ky, kx) - wind) * 0.5f));
			P = powf(k, -4.0f) * powf(side, 2.0f * spread) * lo * hi;
		}
		const float a = sqrtf(P * 0.5f);
		t.h0[2 * i] = g1 * a; t.h0[2 * i + 1] = g2 * a;
	}
	for (int iy = 0; iy < n; iy++) for (int ix = 0; ix < n; ix++) {
		const int i = iy * n + ix, j = ((n - iy) % n) * n + (n - ix) % n;
		t.h0m[2 * i] = t.h0[2 * j]; t.h0m[2 * i + 1] = -t.h0[2 * j + 1];
	}
	// the live ones: where h0 or h0m carries more than a millionth of the largest
	float most = 0.0f;
	for (int i = 0; i < 2 * nn; i++) { const float a = fabsf(t.h0[i]); if (a > most) most = a; }
	t.lives = 0;
	for (int i = 0; i < nn; i++)
		if (fabsf(t.h0[2 * i]) + fabsf(t.h0[2 * i + 1]) + fabsf(t.h0m[2 * i]) + fabsf(t.h0m[2 * i + 1]) > most * 1e-6f) t.live[t.lives++] = i;
		else t.h0[2 * i] = t.h0[2 * i + 1] = t.h0m[2 * i] = t.h0m[2 * i + 1] = 0.0f;
	// to a slope variance of 1 (x and y together)
	OceanSlopes(t, 0.0, 1.0f);
	double sum = 0;
	for (int i = 0; i < nn; i++) sum += (double)t.z[2 * i] * t.z[2 * i] + (double)t.z[2 * i + 1] * t.z[2 * i + 1];
	const float norm = sum > 0 ? (float)sqrt(nn / sum) : 0.0f;
	for (int i = 0; i < 2 * nn; i++) { t.h0[i] *= norm; t.h0m[i] *= norm; }
	t.madeWind = windDeg; t.madeSpread = spread;
}

// One job: both tiles at the time asked for, levels and halves ready to go up.
static void OceanRun() {
	for (int k = 0; k < 2; k++) {
		OceanTile& t = g_tiles[k];
		const float wind = (float)g_oceanJob[3], spread = (float)g_oceanJob[4 + k];
		if (wind != t.madeWind || spread != t.madeSpread) OceanMake(t, wind, spread);
		const double var = g_oceanJob[1 + k];
		OceanSlopes(t, g_oceanJob[0], (float)sqrt(var > 0 ? var : 0));
		const int n = t.n;
		float* l = t.lv;
		for (int i = 0; i < n * n; i++) {
			const float sx = t.z[2 * i], sy = t.z[2 * i + 1];
			l[3 * i] = sx; l[3 * i + 1] = sy; l[3 * i + 2] = sx * sx + sy * sy;
		}
		// the levels below: means of 2 x 2
		float* src = l; int size = n;
		while (size > 1) {
			const int h = size / 2; float* dst = src + 3 * size * size;
			for (int y = 0; y < h; y++) for (int x = 0; x < h; x++) for (int c = 0; c < 3; c++)
				dst[3 * (y * h + x) + c] = 0.25f * (src[3 * ((2 * y) * size + 2 * x) + c] + src[3 * ((2 * y) * size + 2 * x + 1) + c] +
					src[3 * ((2 * y + 1) * size + 2 * x) + c] + src[3 * ((2 * y + 1) * size + 2 * x + 1) + c]);
			src = dst; size = h;
		}
		for (int i = 0; i < t.texels; i++) {
			t.out[4 * i] = ToHalf(l[3 * i]); t.out[4 * i + 1] = ToHalf(l[3 * i + 1]); t.out[4 * i + 2] = ToHalf(l[3 * i + 2]); t.out[4 * i + 3] = 0;
		}
	}
}

static DWORD WINAPI OceanThread(void*) {
	for (;;) {
		WaitForSingleObject(g_oceanWake, INFINITE);
		if (InterlockedCompareExchange(&g_oceanState, 1, 1) != 1) continue;
		LARGE_INTEGER a, b; QueryPerformanceCounter(&a);
		OceanRun();
		QueryPerformanceCounter(&b);
		g_oceanMs += (b.QuadPart - a.QuadPart) * 1000.0 / (double)g_qpcFreq.QuadPart;
		InterlockedExchange(&g_oceanState, 2);
	}
}

// The tiles' data into their textures (the render thread, while the worker rests).
static void OceanUpload() {
	for (int k = 0; k < 2; k++) {
		OceanTile& t = g_tiles[k];
		if (!t.tex) continue;
		const unsigned short* src = t.out;
		int size = t.n;
		const DWORD levels = t.tex->GetLevelCount();
		for (DWORD level = 0; level < levels && size >= 1; level++) {
			D3DLOCKED_RECT lr;
			if (SUCCEEDED(t.tex->LockRect(level, &lr, nullptr, 0))) {
				for (int y = 0; y < size; y++) memcpy((char*)lr.pBits + y * lr.Pitch, src + 4 * y * size, size * 8);
				t.tex->UnlockRect(level);
			}
			src += 4 * size * size; size /= 2;
		}
	}
	g_oceanUps++;
}

static void OceanJob(double sec) {
	g_oceanJob[0] = sec; g_oceanJob[1] = g_specTune[3]; g_oceanJob[2] = g_specTune[4];
	g_oceanJob[3] = g_specTune[7]; g_oceanJob[4] = g_specTune[9]; g_oceanJob[5] = g_specTune[10];
}

static bool OceanInit(IDirect3DDevice9* d, double sec) {
	if (!g_oceanReady) {
		g_oceanTw = (float*)malloc(sizeof(float) * 256);
		for (int k = 0; k < 128; k++) { g_oceanTw[2 * k] = cosf(6.2831853f * k / 256.0f); g_oceanTw[2 * k + 1] = sinf(6.2831853f * k / 256.0f); }
		for (int k = 0; k < 2; k++) {
			OceanTile& t = g_tiles[k];
			const int nn = t.n * t.n;
			t.texels = 0; for (int s = t.n; s >= 1; s /= 2) t.texels += s * s;
			t.h0 = (float*)calloc(2 * nn, sizeof(float)); t.h0m = (float*)calloc(2 * nn, sizeof(float)); t.z = (float*)calloc(2 * nn, sizeof(float));
			t.kx = (float*)calloc(nn, sizeof(float)); t.ky = (float*)calloc(nn, sizeof(float)); t.w = (double*)calloc(nn, sizeof(double));
			t.live = (int*)calloc(nn, sizeof(int)); t.rev = (int*)calloc(t.n, sizeof(int));
			t.lv = (float*)calloc(3 * t.texels, sizeof(float)); t.out = (unsigned short*)calloc(4 * t.texels, sizeof(unsigned short));
			if (!t.h0 || !t.h0m || !t.z || !t.kx || !t.ky || !t.w || !t.live || !t.rev || !t.lv || !t.out) { Log("water: spectrum - out of memory"); return false; }
			for (int i = 0; i < t.n; i++) { int j = 0; for (int b = 0; b < t.bits; b++) if (i & (1 << b)) j |= 1 << (t.bits - 1 - b); t.rev[i] = j; }
			t.madeWind = t.madeSpread = -999.0f;
		}
		// the first pair at once, so the first frame has water
		OceanJob(sec); OceanRun();
		g_oceanWake = CreateEventA(nullptr, FALSE, FALSE, nullptr);
		g_oceanThread = g_oceanWake ? CreateThread(nullptr, 0, OceanThread, nullptr, 0, nullptr) : nullptr;
		if (!g_oceanThread) { Log("water: spectrum - no thread of its own (%lu)", GetLastError()); return false; }
		g_oceanReady = true;
	}
	for (int k = 0; k < 2; k++) {
		OceanTile& t = g_tiles[k];
		if (t.tex) continue;
		HRESULT hr = d->CreateTexture(t.n, t.n, 0, 0, D3DFMT_A16B16G16R16F, D3DPOOL_MANAGED, &t.tex, nullptr);
		if (FAILED(hr)) { t.tex = nullptr; Log("water: spectrum - texture %d x %d (A16B16G16R16F) refused: %#lx", t.n, t.n, hr); return false; }
		Log("water: spectrum tile %d: %.2f yards, %d x %d, waves %.3f .. %.2f yards, %lu levels", k, t.L, t.n, t.n, t.shortest, t.longest, t.tex->GetLevelCount());
	}
	if (InterlockedCompareExchange(&g_oceanState, 0, 0) == 0) OceanUpload();
	return true;
}

// Once a frame, at its first water draw: take up what the thread has finished, give it the next time.
static void OceanFrame(IDirect3DDevice9* d, double sec) {
	if (g_oceanBroken) return;
	if (!g_oceanReady || !g_tiles[0].tex || !g_tiles[1].tex) {
		if (!OceanInit(d, sec)) { g_oceanBroken = true; Log("water: spectrum switched off"); return; }
	}
	LONG st = InterlockedCompareExchange(&g_oceanState, 0, 0);
	if (st == 2) { OceanUpload(); InterlockedExchange(&g_oceanState, 0); st = 0; }
	if (st == 0) { OceanJob(sec); InterlockedExchange(&g_oceanState, 1); SetEvent(g_oceanWake); }
	else g_oceanWaits++;
	if (g_oceanUps >= 3000) {
		Log("water: spectrum - %ld results taken up, %.2f ms each on the thread, %ld frames found it still at work", g_oceanUps, g_oceanMs / g_oceanUps, g_oceanWaits);
		g_oceanUps = 0; g_oceanWaits = 0; g_oceanMs = 0;
	}
}

static void OceanRelease() {
	for (int k = 0; k < 2; k++) if (g_tiles[k].tex) { g_tiles[k].tex->Release(); g_tiles[k].tex = nullptr; }
}

// The finer grid: one vertex buffer with (row, column) in units of the client's cells (0..8), one
// index buffer per level of detail, and the grid's vertex shader. Without any of them the water is
// drawn on the client's own vertices as before.
static void MakeGrid(IDirect3DDevice9* d) {
	size_t n = 0;
	DWORD* vs = (DWORD*)LoadFile("cmproxy_water_grid_vs.bin", &n);
	if (!vs) { Log("water: cmproxy_water_grid_vs.bin missing - waves in the lighting only"); return; }
	HRESULT hr = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const DWORD*, IDirect3DVertexShader9**)>(DEV_CreateVertexShader)(d, vs, &g_gridVS);
	free(vs);
	DWORD* ps = SUCCEEDED(hr) ? (DWORD*)LoadFile("cmproxy_water_depth_ps.bin", &n) : nullptr;
	if (SUCCEEDED(hr)) hr = ps ? DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const DWORD*, IDirect3DPixelShader9**)>(DEV_CreatePixelShader)(d, ps, &g_restorePS) : E_FAIL;
	free(ps);
	const int side = GRID + 1;
	D3DVERTEXELEMENT9 el[] = { { 0, 0, D3DDECLTYPE_FLOAT2, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0 }, D3DDECL_END() };
	if (SUCCEEDED(hr)) hr = d->CreateVertexDeclaration(el, &g_gridDecl);
	if (SUCCEEDED(hr)) hr = d->CreateVertexBuffer(side * side * 2 * sizeof(float), D3DUSAGE_WRITEONLY, 0, D3DPOOL_MANAGED, &g_gridVB, nullptr);
	void* p = nullptr;
	if (SUCCEEDED(hr) && SUCCEEDED(hr = g_gridVB->Lock(0, 0, &p, 0))) {
		float* v = (float*)p;
		for (int r = 0; r < side; r++) for (int c = 0; c < side; c++) { *v++ = r * 8.0f / GRID; *v++ = c * 8.0f / GRID; }
		g_gridVB->Unlock();
	}
	for (int level = 0; level < GRID_LEVELS && SUCCEEDED(hr); level++) {
		int step = 1 << level, cells = GRID / step;
		hr = d->CreateIndexBuffer(cells * cells * 6 * sizeof(WORD), D3DUSAGE_WRITEONLY, D3DFMT_INDEX16, D3DPOOL_MANAGED, &g_gridIB[level], nullptr);
		if (FAILED(hr) || FAILED(hr = g_gridIB[level]->Lock(0, 0, &p, 0))) break;
		WORD* i = (WORD*)p;
		for (int r = 0; r < cells; r++) for (int c = 0; c < cells; c++) {
			WORD a = (WORD)(r * step * side + c * step), b = (WORD)(a + step), e = (WORD)(a + step * side), f = (WORD)(e + step);
			*i++ = a; *i++ = b; *i++ = e; *i++ = b; *i++ = f; *i++ = e;
		}
		g_gridIB[level]->Unlock();
	}
	Log("water: grid %d x %d cells per chunk, %d levels: %#lx", GRID, GRID, GRID_LEVELS, hr);
	if (FAILED(hr) && g_gridVS) { g_gridVS->Release(); g_gridVS = nullptr; } // no grid shader = the grid is not used
}

static void WaterReleaseCopies() {
	if (g_sceneTex) { g_sceneTex->Release(); g_sceneTex = nullptr; }
	if (g_depthTex) { g_depthTex->Release(); g_depthTex = nullptr; }
	g_copyW = g_copyH = 0; g_waterFrame = -1;
}

static bool WaterInit(IDirect3DDevice9* d) {
	if (g_waterVS && g_waterPS) return true;
	size_t n = 0;
	DWORD* vs = (DWORD*)LoadFile("cmproxy_water_vs.bin", &n);
	DWORD* ps = (DWORD*)LoadFile("cmproxy_water_ps.bin", &n);
	if (!vs || !ps) { Log("water: shader files missing (cmproxy_water_vs.bin / cmproxy_water_ps.bin)"); return false; }
	// straight to the real device: these two must not land in the proxy's own shader lists
	HRESULT h1 = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const DWORD*, IDirect3DVertexShader9**)>(DEV_CreateVertexShader)(d, vs, &g_waterVS);
	HRESULT h2 = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const DWORD*, IDirect3DPixelShader9**)>(DEV_CreatePixelShader)(d, ps, &g_waterPS);
	Log("water: vertex shader %#lx (%#lx), pixel shader %#lx (%#lx)", vs[0], h1, ps[0], h2);
	free(vs); free(ps);
	if (FAILED(h1) || FAILED(h2)) return false;
	MakeNormalMap(d);
	MakeChopMap(d);
	MakeGrid(d);
	QueryPerformanceFrequency(&g_qpcFreq); QueryPerformanceCounter(&g_qpcStart);
	return g_normalTex != nullptr && g_chopTex != nullptr;
}

static void DeviceFog(float& start, float& end);

static void VsBorrow(IDirect3DDevice9* d) {
	if (g_vsBorrowed) return;
	if (FAILED(d->GetVertexShaderConstantF(VS_BORROWED_FROM, &g_vsSaved[0][0], VS_BORROWED))) memset(g_vsSaved, 0, sizeof g_vsSaved);
	g_vsBorrowed = true;
}
static void VsGiveBack(IDirect3DDevice9* d) {
	if (!g_vsBorrowed) return;
	g_vsBorrowed = false;
	O_SetVSConst(d, VS_BORROWED_FROM, &g_vsSaved[0][0], VS_BORROWED);
}

// The picture and the depth as they are right now, into the two textures.
static bool WaterCapture(IDirect3DDevice9* d) {
	IDirect3DSurface9* rt = nullptr;
	if (FAILED(d->GetRenderTarget(0, &rt)) || !rt) return false;
	D3DSURFACE_DESC desc; rt->GetDesc(&desc);
	if (!g_sceneTex || desc.Width != g_copyW || desc.Height != g_copyH) {
		WaterReleaseCopies();
		HRESULT h1 = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, UINT, UINT, DWORD, D3DFORMAT, D3DPOOL, IDirect3DTexture9**, HANDLE*)>(DEV_CreateTexture)(
			d, desc.Width, desc.Height, 1, D3DUSAGE_RENDERTARGET, D3DFMT_X8R8G8B8, D3DPOOL_DEFAULT, &g_sceneTex, nullptr);
		HRESULT h2 = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, UINT, UINT, DWORD, D3DFORMAT, D3DPOOL, IDirect3DTexture9**, HANDLE*)>(DEV_CreateTexture)(
			d, desc.Width, desc.Height, 1, D3DUSAGE_DEPTHSTENCIL, FOURCC_INTZ, D3DPOOL_DEFAULT, &g_depthTex, nullptr);
		char fb[8], fd[8];
		IDirect3DSurface9* ds = nullptr; D3DSURFACE_DESC dd; memset(&dd, 0, sizeof dd);
		if (SUCCEEDED(d->GetDepthStencilSurface(&ds)) && ds) { ds->GetDesc(&dd); ds->Release(); }
		Log("water: copies %ux%u (render target fmt %s multisample %d; depth buffer %ux%u fmt %s multisample %d usage %#lx): colour %#lx, depth INTZ %#lx", desc.Width, desc.Height,
			FmtName(desc.Format, fb), (int)desc.MultiSampleType, dd.Width, dd.Height, FmtName(dd.Format, fd), (int)dd.MultiSampleType, dd.Usage, h1, h2);
		if (FAILED(h1) || FAILED(h2)) { rt->Release(); WaterReleaseCopies(); return false; }
		g_copyW = desc.Width; g_copyH = desc.Height;
	}
	IDirect3DSurface9* dst = nullptr;
	HRESULT hr = g_sceneTex->GetSurfaceLevel(0, &dst);
	if (SUCCEEDED(hr)) {
		hr = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, IDirect3DSurface9*, const RECT*, IDirect3DSurface9*, const RECT*, D3DTEXTUREFILTERTYPE)>(DEV_StretchRect)(d, rt, nullptr, dst, nullptr, D3DTEXF_NONE);
		dst->Release();
	}
	rt->Release();
	if (FAILED(hr)) { Log("water: copying the picture failed %#lx", hr); return false; }
	g_depthBound = nullptr;
	IDirect3DSurface9* ds = nullptr;
	if (FAILED(d->GetDepthStencilSurface(&ds)) || !ds) return false;
	IDirect3DTexture9* own = nullptr;
	if (FAILED(ds->GetContainer(IID_IDirect3DTexture9, (void**)&own))) own = nullptr;
	if (own) own->Release(); // the depth buffer keeps it alive for the frame
	// A depth buffer that is a texture of ours (see H_CreateDepthStencilSurface) can be bound as it is.
	// The grid wants a copy all the same, because it writes depth.
	bool copy = !own || g_depthMode == 0 || (g_geometry && g_gridVS);
	if (copy && g_reszOk < 0) {
		// Asked once. Where the answer is no (Nvidia's own Direct3D 9 driver, for one) the copy would
		// stay empty and the water would be drawn without a shore: better the client's own water.
		IDirect3D9* d3d = nullptr;
		HRESULT can = D3DERR_NOTAVAILABLE;
		if (SUCCEEDED(d->GetDirect3D(&d3d)) && d3d) {
			can = d3d->CheckDeviceFormat(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, D3DFMT_X8R8G8B8, D3DUSAGE_RENDERTARGET, D3DRTYPE_SURFACE, FOURCC_RESZ);
			d3d->Release();
		}
		g_reszOk = can == D3D_OK ? 1 : 0;
		Log("water: depth buffer %s; RESZ copy %s (%#lx), DXVK %d, AMD report %d", own ? "is a texture of ours" : "is no texture (multisampling)",
			g_reszOk ? "offered" : own ? "NOT offered - no waves as geometry" : "NOT offered - the client's own water stays", can, (int)g_realIsDxvk, (int)g_amdForced);
	}
	if (copy && !g_reszOk) {
		if (!own) { ds->Release(); return false; }
		copy = false;
	}
	if (!copy) {
		g_depthBound = own; g_depthLive = true;
		if (g_depthLogged++ < 1) Log("water: depth buffer %p is a texture, bound directly", (void*)ds);
	} else {
		// the "RESZ" request of AMD and Intel drivers, which DXVK implements: the texture in stage 0
		// receives the current depth buffer when POINTSIZE is set to the magic number
		DWORD pointSize = 0; d->GetRenderState(D3DRS_POINTSIZE, &pointSize);
		O_SetTexture(d, 0, g_depthTex);
		O_SetRenderState(d, D3DRS_POINTSIZE, RESZ_CODE);
		O_SetRenderState(d, D3DRS_POINTSIZE, pointSize);
		O_SetTexture(d, 0, S.tex[0]);
		g_depthBound = g_depthTex; g_depthLive = false;
		if (g_depthLogged++ < 1) Log("water: depth buffer %p: RESZ copy (needs DXVK reporting an AMD card)", (void*)ds);
	}
	ds->Release();
	return true;
}

static void MatMul(const D3DMATRIX& a, const D3DMATRIX& b, D3DMATRIX& out) {
	for (int r = 0; r < 4; r++) for (int c = 0; c < 4; c++)
		out.m[r][c] = a.m[r][0] * b.m[0][c] + a.m[r][1] * b.m[1][c] + a.m[r][2] * b.m[2][c] + a.m[r][3] * b.m[3][c];
}

// Where the camera is, as far as the waves need it. The client hands every position over relative
// to the camera, so a wave pattern computed from positions alone would travel along with the player.
// A water chunk's world matrix is its corner minus the camera, and the corners lie on a grid of
// 33.33 yards: that gives the camera's place within its chunk, exactly. Followed from frame to
// frame (a camera does not cross half a chunk in one frame) it becomes a place in the world, up to
// a whole number of chunks nobody can see. After a teleport the pattern simply starts somewhere else.
static double g_anchor[2], g_anchorWas[2];
static bool g_anchorSet;
static void UpdateAnchor() {
	const double CHUNK = 100.0 / 3.0;
	for (int a = 0; a < 2; a++) {
		double m = fmod(-(double)(a == 0 ? S.world._41 : S.world._42), CHUNK);
		if (m < 0) m += CHUNK;
		if (!g_anchorSet) g_anchor[a] = m;
		else {
			double step = m - g_anchorWas[a];
			if (step > CHUNK / 2) step -= CHUNK; else if (step < -CHUNK / 2) step += CHUNK;
			g_anchor[a] += step;
		}
		g_anchorWas[a] = m;
	}
	g_anchorSet = true;
}

static bool WaterBody(float dir[3], float* radius, float rgb[3], int* which);   // with the sky, below
static float OpenSeaRough();                                                     // ditto
static void OpenSeaLight(float c[2][4]);                                         // ditto
static float RenderDistance();                                                   // with the far terrain, below
static void WaterReachNote();                                                   // research, with Pace below
static float RealTerrainEnd();                                                  // with the far terrain, below
static bool FarSeaOn();                                                         // ditto

// Our state for one water draw. Returns false when the draw has to go out as the client set it up.
static bool WaterBegin(IDirect3DDevice9* d) {
	if (!g_water || g_paused || g_waterBroken || !S.psOcean || S.vs) return false;
	if (!WaterInit(d)) { g_waterBroken = true; return false; }
	if (g_waterFrame != g_frame) {
		if (!WaterCapture(d)) { g_waterBroken = true; Log("water: switched off"); return false; }
		g_waterFrame = g_frame;
		// samplers 8..11 are ours (the client never goes past stage 7)
		O_SetTexture(d, 8, g_sceneTex); O_SetTexture(d, 9, g_depthBound); O_SetTexture(d, 10, g_normalTex); O_SetTexture(d, 11, g_chopTex);
		for (DWORD s = 8; s <= 9; s++) {
			O_SetSamplerState(d, s, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP); O_SetSamplerState(d, s, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
			O_SetSamplerState(d, s, D3DSAMP_MAGFILTER, s == 8 ? D3DTEXF_LINEAR : D3DTEXF_POINT);
			O_SetSamplerState(d, s, D3DSAMP_MINFILTER, s == 8 ? D3DTEXF_LINEAR : D3DTEXF_POINT);
			O_SetSamplerState(d, s, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
		}
		for (DWORD s = 10; s <= 11; s++) {
			O_SetSamplerState(d, s, D3DSAMP_ADDRESSU, D3DTADDRESS_WRAP); O_SetSamplerState(d, s, D3DSAMP_ADDRESSV, D3DTADDRESS_WRAP);
			O_SetSamplerState(d, s, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR); O_SetSamplerState(d, s, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
			O_SetSamplerState(d, s, D3DSAMP_MIPFILTER, D3DTEXF_LINEAR);
		}
		// what does not change within the frame
		LARGE_INTEGER now; QueryPerformanceCounter(&now);
		float seconds = (float)((now.QuadPart - g_qpcStart.QuadPart) / (double)g_qpcFreq.QuadPart);
		const D3DLIGHT9& L = S.light0;
		float len = sqrtf(L.Direction.x * L.Direction.x + L.Direction.y * L.Direction.y + L.Direction.z * L.Direction.z);
		if (len < 1e-6f) len = 1;
		DWORD fog = S.rs[D3DRS_FOGCOLOR];
		float fogStart = *(float*)&S.rs[D3DRS_FOGSTART], fogEnd = *(float*)&S.rs[D3DRS_FOGEND];
		if (fogEnd > 1.5f) DeviceFog(fogStart, fogEnd);
		D3DVIEWPORT9 vp; memset(&vp, 0, sizeof vp); vp.MaxZ = 1.0f; d->GetViewport(&vp);
		float zRange = vp.MaxZ - vp.MinZ; if (zRange < 1e-6f) zRange = 1.0f;
		g_seconds = seconds; g_vpMinZ = vp.MinZ; g_vpInvRange = 1.0f / zRange;
		// the grid's vertex shader reads the depth too: how deep the water is under a vertex
		O_SetTexture(d, D3DVERTEXTEXTURESAMPLER0, g_depthBound);
		O_SetSamplerState(d, D3DVERTEXTEXTURESAMPLER0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP); O_SetSamplerState(d, D3DVERTEXTEXTURESAMPLER0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
		O_SetSamplerState(d, D3DVERTEXTEXTURESAMPLER0, D3DSAMP_MAGFILTER, D3DTEXF_POINT); O_SetSamplerState(d, D3DVERTEXTEXTURESAMPLER0, D3DSAMP_MINFILTER, D3DTEXF_POINT);
		O_SetSamplerState(d, D3DVERTEXTEXTURESAMPLER0, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
		UpdateAnchor();
		float c[17][4] = {
			{ -L.Direction.x / len, -L.Direction.y / len, -L.Direction.z / len, S.material.Power },          // c20 toward the sun
			{ L.Specular.r, L.Specular.g, L.Specular.b, seconds },                                           // c21
			{ L.Diffuse.r, L.Diffuse.g, L.Diffuse.b, 0 },                                                    // c22
			{ L.Ambient.r, L.Ambient.g, L.Ambient.b, 0 },                                                    // c23
			{ ((fog >> 16) & 255) / 255.0f, ((fog >> 8) & 255) / 255.0f, (fog & 255) / 255.0f, S.rs[D3DRS_FOGENABLE] ? 1.0f : 0.0f }, // c24
			{ fogStart, fogEnd, fogEnd > fogStart ? 1.0f / (fogEnd - fogStart) : 0.0f, (float)g_debugMode }, // c25
			{ 1.0f / g_copyW, 1.0f / g_copyH, (float)g_copyW, (float)g_copyH },                              // c26
			{ S.proj._11, S.proj._22, S.proj._33, S.proj._43 },                                              // c27
			{ S.view._11, S.view._12, S.view._13, 0 },                                                       // c28..c30: rows of the view rotation
			{ S.view._21, S.view._22, S.view._23, 0 },
			{ S.view._31, S.view._32, S.view._33, 0 },
			{ g_tune[0], g_tune[1], g_tune[2], g_tune[3] },                                                  // c31
			{ g_tune[4], g_tune[5], g_tune[6], g_tune[7] },                                                  // c32
			{ vp.MinZ, 1.0f / zRange, 0, 0 },                                                                // c33 the viewport's depth range
			{ g_tune[9], g_tune[10], g_tune[11], g_tune[8] },                                                // c34 tint rgb, how far the zone's colour is pulled to it
			{ g_tune[12], g_tune[13], g_tune[14], g_tune[15] },                                              // c35
			{ (float)g_anchor[0], (float)g_anchor[1], 0, 0 },                                                // c36 from camera-relative to world-fixed
		};
		O_SetPSConst(d, 20, &c[0][0], 17);
		O_SetPSConst(d, 39, &g_tune[16], 3);   // c39..c41: tune16..27 (c37 and c38 are the cells, per draw)
		// c42..c45: the spectrum and the disc whose light it mirrors (cut 7)
		float size = g_tune[1] > 0.05f ? g_tune[1] : 0.05f;
		float sp[4][4] = {
			{ c[0][0], c[0][1], c[0][2], g_specTune[0] * 0.01745329f },
			{ L.Specular.r, L.Specular.g, L.Specular.b, 0.0f },
			{ 1.0f / g_tiles[0].L, 1.0f / g_tiles[1].L, g_specTune[2], g_specTune[5] },
			{ g_specTune[6], 0.02f, g_specTune[11], g_specTune[12] } };
		if (g_spectrum) OceanFrame(d, (double)seconds * g_tune[2] / sqrt((double)size));
		if (g_spectrum && !g_oceanBroken) {
			float dir[3], radius, rgb[3]; int which = 0;
			if (WaterBody(dir, &radius, rgb, &which)) {
				sp[0][0] = dir[0]; sp[0][1] = dir[1]; sp[0][2] = dir[2]; sp[0][3] = radius;
				sp[1][0] = rgb[0]; sp[1][1] = rgb[1]; sp[1][2] = rgb[2];
			}
			for (int k = 0; k < 3; k++) sp[1][k] *= g_tune[5];   // [water] tune5: the glint's strength, as before
			sp[1][3] = 1.0f;
			if (g_waterBodyLogged != which || g_frame % 3000 == 0) {
				g_waterBodyLogged = which;
				Log("water: glint from %s - toward %.3f %.3f %.3f (the client's light: %.3f %.3f %.3f), disc %.2f degrees, light %.2f %.2f %.2f",
					which == 1 ? "the sun by the clock" : which == 2 ? "the moon by the clock" : which == 3 ? "nothing (neither sun nor moon up)" : "the client's light (no clock)",
					sp[0][0], sp[0][1], sp[0][2], c[0][0], c[0][1], c[0][2], sp[0][3] * 57.29578f, sp[1][0], sp[1][1], sp[1][2]);
			}
		}
		O_SetPSConst(d, 42, &sp[0][0], 4);
		// c46: from what depth along the line of sight the water no longer trusts the depth picture behind
		// it (see RealTerrainEnd): x = fully deep from here, y = begins to fade here
		const float end = RealTerrainEnd();
		const float clearNear = g_specTune[13] > 1.0f ? g_specTune[13] : 1.0f;   // [water] clearReach: the ground shows through up to there, gone at twice that
		float reach[4] = { end > 0.0f ? end * 0.8f : 1e6f, end > 0.0f ? end * 0.6f : 1e6f - 1.0f, clearNear, clearNear * 2.0f };
		O_SetPSConst(d, 46, reach, 1);
		// c47, c48: the far terrain's sea, so that the water turns into it before the real terrain ends (the
		// owner, 2026-10-15, Gilneas: "these odd holes in the water" - a dark band of real water against the
		// lighter far sea, with hard edges where one ends and the other begins). Same colour and mist as
		// far_ps.hlsl: [far] seaR/G/B, mist; c48.x = 1 while the far terrain draws its sea.
		// c48.yzw (2026-10-15, the owner's videos from the air): the open sea's roughness far off and the far
		// terrain's way of carrying the fog on behind the render distance, so that the water that turns into the
		// far sea also glints and fogs as it does (sea_open.hlsli).
		float farSea[2][4] = { { g_farTune[10], g_farTune[11], g_farTune[12], g_farTune[2] },
			{ FarSeaOn() ? 1.0f : 0.0f, OpenSeaRough(), RenderDistance(), g_farTune[7] > 1.0f ? g_farTune[7] : 1.0f } };
		O_SetPSConst(d, 47, &farSea[0][0], 2);
		if (g_waterEndLogged != (int)end) {
			g_waterEndLogged = (int)end;
			Log("water: real terrain behind the water up to %.0f yards of depth along the line of sight - the water counts as deep from %.0f on", end, reach[0]);
		}
	}
	if (g_spectrum && !g_oceanBroken && g_tiles[0].tex) {
		// bound at every draw: other passes take samplers 12 and 13 between two water draws and leave them empty
		O_SetTexture(d, 12, g_tiles[0].tex); O_SetTexture(d, 13, g_tiles[1].tex);
		for (DWORD s = 12; s <= 13; s++) {
			O_SetSamplerState(d, s, D3DSAMP_ADDRESSU, D3DTADDRESS_WRAP); O_SetSamplerState(d, s, D3DSAMP_ADDRESSV, D3DTADDRESS_WRAP);
			O_SetSamplerState(d, s, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR); O_SetSamplerState(d, s, D3DSAMP_MINFILTER, D3DTEXF_ANISOTROPIC);
			O_SetSamplerState(d, s, D3DSAMP_MIPFILTER, D3DTEXF_LINEAR); O_SetSamplerState(d, s, D3DSAMP_MAXANISOTROPY, 4);
		}
	}
	D3DMATRIX wv, wvp;
	MatMul(S.world, S.view, wv); MatMul(wv, S.proj, wvp);
	VsBorrow(d);
	O_SetVSConst(d, 200, &wvp.m[0][0], 4);
	O_SetVSConst(d, 204, &S.world.m[0][0], 4);
	// on the client's own vertices every cell it draws has water; the grid draw narrows this down
	static const float allCells[2][4] = { { 255, 255, 255, 255 }, { 255, 255, 255, 255 } };
	O_SetPSConst(d, 37, &allCells[0][0], 2);
	O_SetVertexShader(d, g_waterVS);
	O_SetPixelShader(d, g_waterPS);
	O_SetRenderState(d, D3DRS_FOGENABLE, FALSE);        // the pixel shader fogs
	O_SetRenderState(d, D3DRS_ALPHABLENDENABLE, FALSE); // and mixes with the picture behind by itself
	O_SetRenderState(d, D3DRS_ALPHATESTENABLE, FALSE);
	if (g_waterDrawsLogged < 1) {
		g_waterDrawsLogged++;
		D3DVERTEXELEMENT9 el[MAXD3DDECLLENGTH]; UINT count = 0;
		if (S.decl && SUCCEEDED(S.decl->GetDeclaration(el, &count)))
			for (UINT i = 0; i + 1 < count; i++) Log("water: vertex element stream %d offset %d type %d usage %d index %d", el[i].Stream, el[i].Offset, el[i].Type, el[i].Usage, el[i].UsageIndex);
		Log("water: first draw replaced in frame %ld, stride %u", g_frame, S.stride0);
	}
	if (g_dumpVerts > 0 && S.stride0 == 40) {
		// the chunk's vertices as the client filled them in: position, normal, both texture coordinates
		g_dumpVerts--;
		IDirect3DVertexBuffer9* vb = nullptr; UINT offset = 0, stride = 0; void* data = nullptr;
		if (SUCCEEDED(d->GetStreamSource(0, &vb, &offset, &stride)) && vb) {
			UINT first = (UINT)(g_dipBase + (INT)g_dipMin);
			if (SUCCEEDED(vb->Lock(offset + first * stride, g_dipVerts * stride, &data, D3DLOCK_READONLY)) && data) {
				Log("water: draw in frame %ld, %u vertices from %u, world translation %g %g %g", g_frame, g_dipVerts, first, S.world._41, S.world._42, S.world._43);
				for (UINT i = 0; i < g_dipVerts; i++) {
					if (!(i < 3 || i == 8 || i == 9 || i == 40 || i + 9 == g_dipVerts || i + 1 == g_dipVerts)) continue;
					const float* v = (const float*)((const char*)data + i * stride);
					Log("   v%-2u pos %9.3f %9.3f %9.3f  normal %5.2f %5.2f %5.2f  uv0 %7.4f %7.4f  uv1 %8.4f %8.4f", i, v[0], v[1], v[2], v[3], v[4], v[5], v[6], v[7], v[8], v[9]);
				}
				vb->Unlock();
			} else Log("water: the vertex buffer could not be read");
			vb->Release();
		}
	}
	return true;
}
static void WaterEnd(IDirect3DDevice9* d) {
	O_SetVertexShader(d, S.vs);
	O_SetPixelShader(d, S.ps);
	O_SetRenderState(d, D3DRS_ZWRITEENABLE, S.rs[D3DRS_ZWRITEENABLE]);
	O_SetRenderState(d, D3DRS_FOGENABLE, S.rs[D3DRS_FOGENABLE]);
	O_SetRenderState(d, D3DRS_ALPHABLENDENABLE, S.rs[D3DRS_ALPHABLENDENABLE]);
	O_SetRenderState(d, D3DRS_ALPHATESTENABLE, S.rs[D3DRS_ALPHATESTENABLE]);
}

// Everything the proxy needs of one chunk, out of the client's vertex and index buffer.
static void ReadChunk(Chunk& ch, D3DPRIMITIVETYPE type, INT base, UINT minIndex, UINT start, UINT prims) {
	ch.grid = false; ch.checked = g_frame; ch.ib = S.ib; ch.start = start; ch.prims = prims;
	UINT first = (UINT)(base + (INT)minIndex);
	void* data = nullptr;
	if (FAILED(S.vb0->Lock(S.offset0 + first * 40, 81 * 40, &data, D3DLOCK_READONLY)) || !data) return;
	// 10 floats per vertex: position, normal, ramp coordinate (2), frame coordinate (2); vertex i is row i / 9, column i % 9
	const float* v = (const float*)data;
	ch.origin[0] = v[0]; ch.origin[1] = v[1];
	ch.stepR[0] = v[90] - v[0]; ch.stepR[1] = v[91] - v[1];
	ch.stepC[0] = v[10] - v[0]; ch.stepC[1] = v[11] - v[1];
	bool regular = true;
	for (int i = 0; i < 81; i++) {
		const float* p = v + i * 10;
		int r = i / 9, c = i % 9;
		if (fabsf(p[0] - (ch.origin[0] + r * ch.stepR[0] + c * ch.stepC[0])) > 0.02f || fabsf(p[1] - (ch.origin[1] + r * ch.stepR[1] + c * ch.stepC[1])) > 0.02f) regular = false;
		ch.h[i] = p[2]; ch.ramp[i] = p[7];
	}
	ch.h[81] = ch.h[82] = ch.h[83] = ch.ramp[81] = ch.ramp[82] = ch.ramp[83] = 0;
	memcpy(ch.raw, data, sizeof ch.raw); ch.idxBytes = 0;
	S.vb0->Unlock();
	if (!regular) return;
	// which of the 8 x 8 cells the client draws
	D3DINDEXBUFFER_DESC desc;
	UINT count = type == D3DPT_TRIANGLESTRIP ? prims + 2 : type == D3DPT_TRIANGLELIST ? prims * 3 : 0;
	if (!count || FAILED(S.ib->GetDesc(&desc))) return;
	UINT size = desc.Format == D3DFMT_INDEX32 ? 4 : 2;
	if (FAILED(S.ib->Lock(start * size, count * size, &data, D3DLOCK_READONLY)) || !data) return;
	unsigned rows[8] = { 0, 0, 0, 0, 0, 0, 0, 0 };
	bool ok = size == 2 && count * 2 <= sizeof ch.idx;
	if (ok) { ch.idxBytes = count * 2; memcpy(ch.idx, data, ch.idxBytes); }
	for (UINT i = 0; i + 2 < count && ok; i += type == D3DPT_TRIANGLELIST ? 3 : 1) {
		int t[3];
		for (int k = 0; k < 3; k++) t[k] = (int)(size == 4 ? ((const DWORD*)data)[i + k] : ((const WORD*)data)[i + k]) - (int)minIndex;
		if (t[0] == t[1] || t[1] == t[2] || t[0] == t[2]) continue;   // the strip's joints
		int r0 = 9, r1 = -1, c0 = 9, c1 = -1;
		for (int k = 0; k < 3; k++) {
			if (t[k] < 0 || t[k] > 80) { ok = false; break; }
			int r = t[k] / 9, c = t[k] % 9;
			if (r < r0) r0 = r; if (r > r1) r1 = r; if (c < c0) c0 = c; if (c > c1) c1 = c;
		}
		if (ok && (r1 - r0 != 1 || c1 - c0 != 1)) ok = false;         // a triangle that is not half a cell
		if (ok) rows[r0] |= 1u << c0;
	}
	S.ib->Unlock();
	if (!ok) return;
	for (int r = 0; r < 8; r++) ch.rows[r] = (float)rows[r];
	ch.grid = true;
}

// Whether the place in the client's buffers still holds the chunk that was read. The client keeps
// its water, like all it draws without a vertex shader, in two large buffers and writes pieces anew
// at other places there whenever its picture changes much (seen for buildings, run cm-253) - so a
// place may hold another chunk from one frame to the next, with the same index range. Until
// 2026-10-12 this was asked every 16th frame only, and by three heights and three ramp
// coordinates: water lying level gives the same six numbers for most chunks, and the grid then
// went on drawing a chunk that was no longer there. Now every draw compares all 81 vertices and
// the indices (both buffers keep a copy in main memory: the reading costs next to nothing).
static bool SameChunk(const Chunk& ch, UINT first, UINT start) {
	void* data = nullptr;
	if (FAILED(S.vb0->Lock(S.offset0 + first * 40, 81 * 40, &data, D3DLOCK_READONLY)) || !data) return false;
	bool same = memcmp(data, ch.raw, sizeof ch.raw) == 0;
	S.vb0->Unlock();
	if (!same || !ch.idxBytes) return same;
	if (FAILED(S.ib->Lock(start * 2, ch.idxBytes, &data, D3DLOCK_READONLY)) || !data) return false;
	same = memcmp(data, ch.idx, ch.idxBytes) == 0;
	S.ib->Unlock();
	return same;
}

// The grid's buffers in place of the client's (on = true), or the client's back.
static void GridGeometry(IDirect3DDevice9* d, int level, bool on) {
	if (on) {
		O_SetVertexDeclaration(d, g_gridDecl);
		O_SetStreamSource(d, 0, g_gridVB, 0, 2 * sizeof(float));
		O_SetIndices(d, g_gridIB[level]);
		O_SetRenderState(d, D3DRS_CULLMODE, D3DCULL_NONE);
	} else {
		O_SetStreamSource(d, 0, S.vb0, S.offset0, S.stride0);
		O_SetIndices(d, S.ib);
		if (S.decl) O_SetVertexDeclaration(d, S.decl); else O_SetFVF(d, S.fvf);
		O_SetRenderState(d, D3DRS_CULLMODE, S.rs[D3DRS_CULLMODE] ? S.rs[D3DRS_CULLMODE] : D3DCULL_CCW);
	}
}
static HRESULT GridGo(IDirect3DDevice9* d, int level) {
	int cells = GRID >> level;
	return DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DPRIMITIVETYPE, INT, UINT, UINT, UINT, UINT)>(DEV_DrawIndexedPrimitive)(
		d, D3DPT_TRIANGLELIST, 0, 0, (GRID + 1) * (GRID + 1), 0, cells * cells * 2);
}

// Draws one chunk of water on the finer grid, waves as geometry. False = the client's own vertices
// have to do (WaterBegin has set everything up for them already).
static bool GridDraw(IDirect3DDevice9* d, D3DPRIMITIVETYPE type, INT base, UINT minIndex, UINT verts, UINT start, UINT prims) {
	if (!g_geometry || !g_gridVS || g_depthLive || verts != 81 || S.stride0 != 40 || !S.vb0 || !S.ib) return false;
	UINT first = (UINT)(base + (INT)minIndex);
	unsigned long long key = ((unsigned long long)(UINT_PTR)S.vb0 << 32) | first;
	if (g_chunks.size() > 2048 && g_drawn.empty()) g_chunks.clear();
	auto it = g_chunks.find(key);
	bool fresh = it == g_chunks.end();
	Chunk& ch = fresh ? g_chunks[key] : it->second;
	if (fresh || ch.ib != S.ib || ch.start != start || ch.prims != prims) ReadChunk(ch, type, base, minIndex, start, prims);
	else if (ch.checked != g_frame) {
		ch.checked = g_frame;
		if (!SameChunk(ch, first, start)) { ReadChunk(ch, type, base, minIndex, start, prims); g_chunkSwaps++; }
	}
	if (!ch.grid) return false;

	// how fine: by the distance of the chunk's nearest point
	float x0 = S.world._41 + ch.origin[0], y0 = S.world._42 + ch.origin[1];
	float x1 = x0 + 8 * (ch.stepR[0] + ch.stepC[0]), y1 = y0 + 8 * (ch.stepR[1] + ch.stepC[1]);
	if (x0 > x1) { float t = x0; x0 = x1; x1 = t; }
	if (y0 > y1) { float t = y0; y0 = y1; y1 = t; }
	float dx = x0 > 0 ? x0 : x1 < 0 ? -x1 : 0, dy = y0 > 0 ? y0 : y1 < 0 ? -y1 : 0, dz = S.world._43 + ch.h[40];
	float dist = sqrtf(dx * dx + dy * dy + dz * dz);
	// Beyond the last border the waves are lighting only (the vertex shader has faded their height
	// out by then, and its vertices have slid onto the places of the 81): the cheap way will do.
	if (dist >= GRID_FROM[GRID_LEVELS - 1]) return false;
	int level = 0;
	while (level + 2 < GRID_LEVELS && dist >= GRID_FROM[level + 1]) level++;

	float c[VS_BORROWED][4];
	memset(c, 0, sizeof c);
	D3DMATRIX wv, wvp;
	MatMul(S.world, S.view, wv); MatMul(wv, S.proj, wvp);
	memcpy(c[0], &wvp, 64); memcpy(c[4], &S.world, 64);
	float size = g_tune[1] > 0.05f ? g_tune[1] : 0.05f;
	c[8][0] = g_seconds * g_tune[2] / sqrtf(size);         // the waves' clock, as the pixel shader has it
	c[8][1] = g_tune[0] * g_tune[16] * size;                // yards per unit of wave height
	c[8][2] = size;
	c[8][3] = g_tune[17] > 0.1f ? g_tune[17] : 0.1f;        // water depth at which the waves reach their full height
	c[9][0] = (float)g_anchor[0]; c[9][1] = (float)g_anchor[1]; c[9][2] = GRID_FIRST;
	c[9][3] = g_tune[20];                                   // the wash at the shore: yards up and down
	c[10][0] = S.proj._11; c[10][1] = S.proj._22; c[10][2] = S.proj._33; c[10][3] = S.proj._43;
	c[11][0] = g_vpMinZ; c[11][1] = g_vpInvRange; c[11][2] = 0.5f / g_copyW; c[11][3] = 0.5f / g_copyH;
	memcpy(c[12], ch.h, sizeof ch.h);                       // c212..c232
	memcpy(c[33], ch.ramp, sizeof ch.ramp);                 // c233..c253
	c[54][0] = ch.origin[0]; c[54][1] = ch.origin[1]; c[54][2] = 6.2831853f / (g_tune[21] > 0.5f ? g_tune[21] : 0.5f);   // and how fast
	c[54][3] = g_tune[23];                                  // strength of the short waves
	c[55][0] = ch.stepR[0]; c[55][1] = ch.stepR[1]; c[55][2] = ch.stepC[0]; c[55][3] = ch.stepC[1];
	O_SetVSConst(d, VS_BORROWED_FROM, &c[0][0], VS_BORROWED);
	O_SetPSConst(d, 37, ch.rows, 2);

	O_SetVertexShader(d, g_gridVS);
	GridGeometry(d, level, true);
	O_SetRenderState(d, D3DRS_ZWRITEENABLE, TRUE);
	if (g_debugMode == 8) O_SetRenderState(d, D3DRS_FILLMODE, D3DFILL_WIREFRAME);
	HRESULT hr = GridGo(d, level);
	if (g_debugMode == 8) O_SetRenderState(d, D3DRS_FILLMODE, S.rs[D3DRS_FILLMODE] ? S.rs[D3DRS_FILLMODE] : D3DFILL_SOLID);
	O_SetRenderState(d, D3DRS_ZWRITEENABLE, S.rs[D3DRS_ZWRITEENABLE]);
	GridGeometry(d, level, false);
	if (FAILED(hr)) { Log("water: the grid draw failed %#lx - waves in the lighting only from here on", hr); g_gridVS->Release(); g_gridVS = nullptr; return false; }
	g_gridDraws++;
	g_drawn.emplace_back();
	Drawn& done = g_drawn.back();
	memcpy(done.vs, c, sizeof c); memcpy(done.rows, ch.rows, sizeof ch.rows); done.level = level;
	return true;
}

static void AirWaterDepth(IDirect3DDevice9* d);

// After the frame's last water draw: the depth from before the water back under every grid drawn.
static void WaterFlush(IDirect3DDevice9* d) {
	if (g_drawn.empty()) return;
	AirWaterDepth(d);   // the air wants the water's surface, and here is the one moment the depth buffer has it
	if (g_gridVS && g_restorePS) {
		DWORD colour = 0xF, zfunc = D3DCMP_LESSEQUAL, zwrite = TRUE, blend = FALSE, atest = FALSE, fog = FALSE;
		d->GetRenderState(D3DRS_COLORWRITEENABLE, &colour); d->GetRenderState(D3DRS_ZFUNC, &zfunc); d->GetRenderState(D3DRS_ZWRITEENABLE, &zwrite);
		d->GetRenderState(D3DRS_ALPHABLENDENABLE, &blend); d->GetRenderState(D3DRS_ALPHATESTENABLE, &atest); d->GetRenderState(D3DRS_FOGENABLE, &fog);
		O_SetRenderState(d, D3DRS_COLORWRITEENABLE, 0); O_SetRenderState(d, D3DRS_ZFUNC, D3DCMP_ALWAYS); O_SetRenderState(d, D3DRS_ZWRITEENABLE, TRUE);
		O_SetRenderState(d, D3DRS_ALPHABLENDENABLE, FALSE); O_SetRenderState(d, D3DRS_ALPHATESTENABLE, FALSE); O_SetRenderState(d, D3DRS_FOGENABLE, FALSE);
		O_SetVertexShader(d, g_gridVS);
		O_SetPixelShader(d, g_restorePS);
		VsBorrow(d);
		int bound = -1;
		for (const Drawn& w : g_drawn) {
			O_SetVSConst(d, VS_BORROWED_FROM, &w.vs[0][0], VS_BORROWED);
			O_SetPSConst(d, 37, w.rows, 2);
			if (w.level != bound) GridGeometry(d, bound = w.level, true);
			GridGo(d, w.level);
		}
		GridGeometry(d, 0, false);
		O_SetVertexShader(d, S.vs);
		O_SetPixelShader(d, S.ps);
		O_SetRenderState(d, D3DRS_COLORWRITEENABLE, colour); O_SetRenderState(d, D3DRS_ZFUNC, zfunc); O_SetRenderState(d, D3DRS_ZWRITEENABLE, zwrite);
		O_SetRenderState(d, D3DRS_ALPHABLENDENABLE, blend); O_SetRenderState(d, D3DRS_ALPHATESTENABLE, atest); O_SetRenderState(d, D3DRS_FOGENABLE, fog);
	}
	g_drawn.clear();
}

// =====================================================================================
// Stage 1: the log
// =====================================================================================
static void DescribeTex(int stage) {
	IDirect3DBaseTexture9* t = S.tex[stage];
	if (!t) return;
	auto it = g_tex.find(t);
	char fb[8];
	if (it != g_tex.end())
		F("      tex%d  #%d %ux%u levels %u fmt %s usage %#lx pool %d", stage, it->second.serial, it->second.w, it->second.h,
			it->second.levels, FmtName(it->second.fmt, fb), it->second.usage, (int)it->second.pool);
	else
		F("      tex%d  %p (not created through CreateTexture)", stage, (void*)t);
}
static void Matrix(const char* name, const D3DMATRIX& m) {
	F("      %s [%g %g %g %g] [%g %g %g %g] [%g %g %g %g] [%g %g %g %g]", name, m._11, m._12, m._13, m._14, m._21, m._22, m._23, m._24,
		m._31, m._32, m._33, m._34, m._41, m._42, m._43, m._44);
}
static unsigned g_lightsOn;      // one bit per light the client has switched on
static int ModelLight(float* cosOut, float* missOut); static int ClassOf();
static void LogDraw(IDirect3DDevice9* d, const char* kind, D3DPRIMITIVETYPE type, UINT prims, UINT verts) {
	g_drawInFrame++;
	if (!g_frameLog) return;
	// Which layer of the frame this draw belongs to (sky, world, horizon, interface): the viewport's
	// depth range, the projection's near and far plane and the fog. One line whenever any of them
	// differs from the draw before.
	static float last[8];
	const D3DVIEWPORT9& vp = S.vp;
	float now[8] = { vp.MinZ, vp.MaxZ, S.proj._33, S.proj._43, (float)S.rs[D3DRS_FOGENABLE], *(float*)&S.rs[D3DRS_FOGSTART], *(float*)&S.rs[D3DRS_FOGEND], (float)(S.rs[D3DRS_FOGCOLOR] & 0xFFFFFF) };
	if (g_drawInFrame == 1 || memcmp(last, now, sizeof now) != 0) {
		memcpy(last, now, sizeof now);
		float nearZ = 0, farZ = 0;
		if (S.proj._34 > 0.5f && S.proj._33 != 0 && S.proj._33 != 1) { nearZ = -S.proj._43 / S.proj._33; farZ = -S.proj._43 / (S.proj._33 - 1.0f); }
		if (S.proj._34 < -0.5f && S.proj._33 != 0 && S.proj._33 != -1) { nearZ = S.proj._43 / S.proj._33; farZ = S.proj._43 / (S.proj._33 + 1.0f); }
		F("     layer: viewport %lux%lu depth %g..%g | projection near %g far %g (_11 %g _22 %g _33 %g _43 %g _34 %g) | fog %lu colour %06lx start %g end %g mode v%lu t%lu | world at %g %g %g",
			vp.Width, vp.Height, vp.MinZ, vp.MaxZ, nearZ, farZ, S.proj._11, S.proj._22, S.proj._33, S.proj._43, S.proj._34,
			S.rs[D3DRS_FOGENABLE], S.rs[D3DRS_FOGCOLOR] & 0xFFFFFF, *(float*)&S.rs[D3DRS_FOGSTART], *(float*)&S.rs[D3DRS_FOGEND],
			S.rs[D3DRS_FOGVERTEXMODE], S.rs[D3DRS_FOGTABLEMODE], S.world._41, S.world._42, S.world._43);
	}
	ShaderInfo ps = {}, vs = {};
	auto ip = g_ps.find(S.ps); if (ip != g_ps.end()) ps = ip->second;
	auto iv = g_vs.find(S.vs); if (iv != g_vs.end()) vs = iv->second;
	F("%4d %s prim %d x%u verts %u stride %u fvf %#lx decl %p | ps %s%08x/%u vs %s%08x/%u | blend %lu (%lu,%lu) ztest %lu zwrite %lu zfunc %lu atest %lu cull %lu fog %lu light %lu spec %lu cw %#lx",
		g_drawInFrame, kind, (int)type, prims, verts, S.stride0, S.fvf, (void*)S.decl,
		S.ps ? "" : "-", ps.hash, ps.bytes, S.vs ? "" : "-", vs.hash, vs.bytes,
		S.rs[D3DRS_ALPHABLENDENABLE], S.rs[D3DRS_SRCBLEND], S.rs[D3DRS_DESTBLEND], S.rs[D3DRS_ZENABLE], S.rs[D3DRS_ZWRITEENABLE],
		S.rs[D3DRS_ZFUNC], S.rs[D3DRS_ALPHATESTENABLE], S.rs[D3DRS_CULLMODE], S.rs[D3DRS_FOGENABLE], S.rs[D3DRS_LIGHTING], S.rs[D3DRS_SPECULARENABLE],
		S.rs[D3DRS_COLORWRITEENABLE]);
	for (int i = 0; i < 4; i++) DescribeTex(i);
	if (S.vb0 && S.ib && S.vp.MaxZ > 0.93f && S.vp.MaxZ < 0.95f && S.stride0 != 24) {
		D3DVERTEXBUFFER_DESC vd = {}; D3DINDEXBUFFER_DESC id = {};
		S.vb0->GetDesc(&vd); S.ib->GetDesc(&id);
		F("      vb %p usage %#lx pool %d bytes %u | ib %p usage %#lx pool %d bytes %u | bones to c%u, the first at %.1f %.1f %.1f | world at %.1f %.1f %.1f | aref %lu afunc %lu",
			(void*)S.vb0, vd.Usage, (int)vd.Pool, vd.Size, (void*)S.ib, id.Usage, (int)id.Pool, id.Size, g_vsBonesTop, g_vsConst[31][3], g_vsConst[32][3], g_vsConst[33][3],
			S.world._41, S.world._42, S.world._43, S.rs[D3DRS_ALPHAREF], S.rs[D3DRS_ALPHAFUNC]);
		if (S.vs) {
			char wrote[96]; int at = 0; wrote[0] = 0;
			for (long i = g_vsWrites > 4 ? g_vsWrites - 4 : 0; i < g_vsWrites && at < 80; i++) at += snprintf(wrote + at, sizeof wrote - at, " c%u+%u", g_vsLast[i & 3][0], g_vsLast[i & 3][1]);
			F("      vs %p | from index %u, base %d | constants written since the draw before: %ld%s%s | second bone at %.1f %.1f %.1f | c2..c5 .w %g %g %g %g | c6 %g %g %g %g | c7 %g %g %g %g",
				(void*)S.vs, g_logStart, g_logBase, g_vsWrites, g_vsWrites ? ", the last:" : "", wrote, g_vsConst[34][3], g_vsConst[35][3], g_vsConst[36][3],
				g_vsConst[2][3], g_vsConst[3][3], g_vsConst[4][3], g_vsConst[5][3], g_vsConst[6][0], g_vsConst[6][1], g_vsConst[6][2], g_vsConst[6][3],
				g_vsConst[7][0], g_vsConst[7][1], g_vsConst[7][2], g_vsConst[7][3]);
			// the light the client gives a model: c10..c12 one row per colour (xyz how it changes with the facing, w the even part), c13..c16 the finer terms, c28 the material, c29 what is added
			F("      sh: c10 %.3f %.3f %.3f %.3f | c11 %.3f %.3f %.3f %.3f | c12 %.3f %.3f %.3f %.3f | c13 %.3f %.3f %.3f %.3f | c16 %.3f %.3f %.3f | c28 %.2f %.2f %.2f %.2f | c29 %.2f %.2f %.2f %.2f",
				g_vsConst[10][0], g_vsConst[10][1], g_vsConst[10][2], g_vsConst[10][3], g_vsConst[11][0], g_vsConst[11][1], g_vsConst[11][2], g_vsConst[11][3],
				g_vsConst[12][0], g_vsConst[12][1], g_vsConst[12][2], g_vsConst[12][3], g_vsConst[13][0], g_vsConst[13][1], g_vsConst[13][2], g_vsConst[13][3],
				g_vsConst[16][0], g_vsConst[16][1], g_vsConst[16][2], g_vsConst[28][0], g_vsConst[28][1], g_vsConst[28][2], g_vsConst[28][3],
				g_vsConst[29][0], g_vsConst[29][1], g_vsConst[29][2], g_vsConst[29][3]);
			{ float cs = 0, miss = 0; const int light = ModelLight(&cs, &miss);
			const int kind = ClassOf();
			F("      kind %d (0 sun, 1 no sun, 2 thin)%s: the shader reads the light %d; light %d (0 none, 1 the land's direction, 2 another), its direction against the land's %.3f, its even part off the land's by %.3f", kind & 7, kind >= 8 ? " - the sun's direction in its light, but it stands in a room" : "", (int)S.vsLit, light, cs, miss); }
		} else
			F("      lit: lighting %lu lights on %#x | light0 dir %.2f %.2f %.2f diffuse %.2f %.2f %.2f ambient %.2f %.2f %.2f | ambient %06lx | material diffuse %.2f %.2f %.2f ambient %.2f %.2f %.2f emissive %.2f %.2f %.2f | sources d %lu a %lu e %lu, vertex colours %lu",
				S.rs[D3DRS_LIGHTING], g_lightsOn, S.light0.Direction.x, S.light0.Direction.y, S.light0.Direction.z, S.light0.Diffuse.r, S.light0.Diffuse.g, S.light0.Diffuse.b,
				S.light0.Ambient.r, S.light0.Ambient.g, S.light0.Ambient.b, S.rs[D3DRS_AMBIENT] & 0xFFFFFF,
				S.material.Diffuse.r, S.material.Diffuse.g, S.material.Diffuse.b, S.material.Ambient.r, S.material.Ambient.g, S.material.Ambient.b,
				S.material.Emissive.r, S.material.Emissive.g, S.material.Emissive.b,
				S.rs[D3DRS_DIFFUSEMATERIALSOURCE], S.rs[D3DRS_AMBIENTMATERIALSOURCE], S.rs[D3DRS_EMISSIVEMATERIALSOURCE], S.rs[D3DRS_COLORVERTEX]);
		if (!S.vs) F("      kind %d (0 sun, 1 no sun, 2 thin)", ClassOf());
	}
	// the land's light, once per frame: its draws (24 bytes a corner) are left out above
	static D3DLIGHT9 landTold;
	if (!S.vs && S.stride0 == 24 && S.rs[D3DRS_LIGHTING] && S.vp.MaxZ > 0.93f && S.vp.MaxZ < 0.95f && memcmp(&landTold, &S.light0, sizeof landTold) != 0) {
		landTold = S.light0;
		F("      land: lights on %#x | light0 dir %.2f %.2f %.2f diffuse %.2f %.2f %.2f ambient %.2f %.2f %.2f | ambient %06lx | material diffuse %.2f %.2f %.2f ambient %.2f %.2f %.2f emissive %.2f %.2f %.2f",
			g_lightsOn, S.light0.Direction.x, S.light0.Direction.y, S.light0.Direction.z, S.light0.Diffuse.r, S.light0.Diffuse.g, S.light0.Diffuse.b,
			S.light0.Ambient.r, S.light0.Ambient.g, S.light0.Ambient.b, S.rs[D3DRS_AMBIENT] & 0xFFFFFF,
			S.material.Diffuse.r, S.material.Diffuse.g, S.material.Diffuse.b, S.material.Ambient.r, S.material.Ambient.g, S.material.Ambient.b,
			S.material.Emissive.r, S.material.Emissive.g, S.material.Emissive.b);
	}
	// the details worth having for a draw that looks like water: blended, a pixel shader, no vertex shader
	if (S.ps && S.rs[D3DRS_ALPHABLENDENABLE] && !S.vs) {
		Matrix("world", S.world); Matrix("view", S.view); Matrix("proj", S.proj);
		F("      light0 on %d type %d dir %g %g %g diffuse %g %g %g specular %g %g %g ambient %g %g %g", (int)S.light0On, (int)S.light0.Type,
			S.light0.Direction.x, S.light0.Direction.y, S.light0.Direction.z, S.light0.Diffuse.r, S.light0.Diffuse.g, S.light0.Diffuse.b,
			S.light0.Specular.r, S.light0.Specular.g, S.light0.Specular.b, S.light0.Ambient.r, S.light0.Ambient.g, S.light0.Ambient.b);
		F("      material diffuse %g %g %g %g specular %g %g %g power %g emissive %g %g %g | fogcolor %08lx fogstart %g fogend %g ambient %08lx",
			S.material.Diffuse.r, S.material.Diffuse.g, S.material.Diffuse.b, S.material.Diffuse.a, S.material.Specular.r, S.material.Specular.g,
			S.material.Specular.b, S.material.Power, S.material.Emissive.r, S.material.Emissive.g, S.material.Emissive.b,
			S.rs[D3DRS_FOGCOLOR], *(float*)&S.rs[D3DRS_FOGSTART], *(float*)&S.rs[D3DRS_FOGEND], S.rs[D3DRS_AMBIENT]);
	}
}

// ---- the far terrain (research, 2026-10-10) ----
// The client's horizon pass draws the coarse mesh of the continent's .wdl file beyond the render
// distance: fixed-function, 16 bytes a vertex, no texture, fog from 0 to 1 (so: the plain fog colour),
// into the depth range 0.955..0.96 of its own, with a world matrix that is nothing but minus the
// camera's place in the world. The proxy can shade it itself (shaders far_vs.hlsl, far_ps.hlsl).
static IDirect3DVertexShader9* g_farVS;
static IDirect3DPixelShader9* g_farPS;
static bool g_farBroken;
// What the frame at hand has told so far. worldFrame / farFrame: the frame the values are of.
static struct Frame {
	long worldFrame, farFrame;
	D3DMATRIX proj, view;        // of the world (taken at the first lit, fogged draw without a vertex shader: terrain)
	D3DLIGHT9 sun; DWORD fog;
	float fogStart, fogEnd;      // the world's fog as the client set it for that draw (before the proxy's stretch)
	D3DMATRIX farProj;           // of the far terrain
	float farMinZ, farMaxZ;      // its depth range
	float cam[3];                // the camera in the world: minus the translation of the far terrain's world matrix
	long bodyFrame; float body[3];   // where the sun (by night the moon) stands in the sky: the direction to its picture, in VIEW space
	long skyFrame;               // the frame the client last drew its sky dome in
	float worldMinZ, worldMaxZ;  // the world's depth range (0..0.94), taken with proj
} g_fr = { -1, -1 };
// Out of doors: the client drew its horizon pass or its sky in this frame. The horizon pass alone
// will not do: looking down, with no far tile in sight, the client leaves it out - and with it
// went the whole pass over the world, haze, corners and shadows (the owner's pictures,
// 2026-10-11: the list said "no outside world" on a mesa in Durotar).
static bool Outdoors() { return g_fr.farFrame == g_frame || g_fr.skyFrame == g_frame; }
// The client drew some of the world in this frame: land or buildings, its sky, or its horizon.
static bool SceneFrame() { return g_frame > 0 && (g_fr.worldFrame == g_frame || g_fr.skyFrame == g_frame || g_fr.farFrame == g_frame); }

// ---- how the game lit each pixel ([shade] classes; the owner, 2026-10-12) ----
// The pass over the finished world darkens what the sun's depth picture says is in shade. But the
// picture alone cannot tell what light a pixel was drawn in:
//   - the inside of a building is drawn in its own baked light, with no sun in it. Darkening it
//     as "in the roof's shade" made rooms seen from outside too dark, and stepping in, where the
//     whole pass stopped with the sky going out of the picture, made everything jump brighter
//     ("when you run into a building there is a switch and suddenly all gets brighter");
//   - figures and furniture in there get the room's light, not the sun's;
//   - grass is flat in the game's light: its blades have no side turned from the sun.
// The client says which is which while it draws, so the proxy writes that into the stencil part
// of the depth buffer, one number per pixel (the client itself asks for a buffer without stencil
// and never touches the stencil states; the proxy asks for the same depth with one, see
// StencilAsk). The pass then lays its shade once per kind, with the stencil test:
//   0 - lit by the sun: the sun's shadow by how far the surface faces the light, corners, hills
//   1 - no sun in its light: corners only
//   2 - thin and flat-lit (grass): the sun's shadow as the picture says, whatever it faces
// How the kinds are told (frame logs of run cm-321, the inn at the Crossroads):
//   - an indoor part of a building is drawn twice, 36 bytes a corner and no vertex shader: once
//     lit by the sun and blended SRCALPHA / ZERO, once unlit with its baked colours and blended
//     INVSRCALPHA / ONE - the corner colours' alpha says how much daylight reaches the place.
//     Outdoor parts are drawn once, unblended.
//   - a model's light comes as seven rows of numbers (c10..c16); in c10..c12 xyz is the direction
//     of its light in view space times the colour. Out of doors that is the direction of the
//     light the client gives its land, indoors the direction of the room's own lights.
//   - grass: 36 bytes a corner, no vertex shader, lit, blended SRCALPHA / INVSRCALPHA with the
//     alpha test on, both sides drawn, writing depth.
enum { CL_SUN = 0, CL_NOSUN = 1, CL_THIN = 2, CL_LAND = 3, CL_KINDS = 4, CL_BITS = 0x03 };   // CL_BITS: the stencil bits the kinds take (Comfy's body mask has the others)
static float g_landLight[3], g_landAmbient[3]; static bool g_landLightHas;      // toward the light the client gives its land (world axes), and that light's ambient colour
static long g_classFrame = -1; static int g_classDrawn[CL_KINDS];    // how many draws of each kind this frame
static long g_classFrames;
// Whether the light in the model constants is the light of out of doors. Two things must hold:
//   - its direction is the one of the land's light (cosOut: 1 = the same);
//   - its even part is the land's ambient colour plus 0.392 times the part that goes with the
//     facing, per colour (missOut: how far off, 0 = exactly). That ratio is fixed for a light from
//     one direction, and the client gives every model out of doors the land's ambient colour;
//     measured on three strengths of sunlight in run cm-321. What stands in a room gets the
//     room's colours there: furniture even with the sun's direction (run cm-322: the inn's tables
//     and its keeper passed a test of the direction alone).
// By night, with next to no light from a direction, the even part alone decides.
// (For the place of things with the sun's direction in their light see RoomHolds: the light alone
// does not say whether they stand in a room. So: 0 = the rows hold no light at all, a part drawn in
// its own colour; 1 = light from the land's direction, or light without a direction as by night;
// 2 = light from another direction, a room's own. missOut stays for the frame log.)
static int ModelLight(float* cosOut, float* missOut) {
	float w[3] = { g_landLight[0], g_landLight[1], g_landLight[2] }, amb[3] = { g_landAmbient[0], g_landAmbient[1], g_landAmbient[2] };
	if (!g_landLightHas) {
		const D3DVECTOR& L = g_fr.sun.Direction;
		const float l = sqrtf(L.x * L.x + L.y * L.y + L.z * L.z);
		if (l < 1e-6f) { if (cosOut) *cosOut = -2.0f; if (missOut) *missOut = 9.0f; return 2; }
		w[0] = -L.x / l; w[1] = -L.y / l; w[2] = -L.z / l;
		amb[0] = g_fr.sun.Ambient.r; amb[1] = g_fr.sun.Ambient.g; amb[2] = g_fr.sun.Ambient.b;
	}
	float v[3] = { 0, 0, 0 }, miss = 0.0f, even = 0.0f;
	for (int c = 0; c < 3; c++) {
		const float* k = g_vsConst[10 + c];
		const float m = sqrtf(k[0] * k[0] + k[1] * k[1] + k[2] * k[2]), off = fabsf(k[3] - amb[c] - 0.392f * m);
		if (off > miss) miss = off;
		v[0] += k[0]; v[1] += k[1]; v[2] += k[2];
		even += fabsf(k[3]);
	}
	const float len = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
	float cosine = 1.0f;
	if (len >= 0.02f) {
		float dot = 0.0f;
		for (int j = 0; j < 3; j++) dot += v[j] * (w[0] * g_fr.view.m[0][j] + w[1] * g_fr.view.m[1][j] + w[2] * g_fr.view.m[2][j]);
		cosine = dot / len;
	}
	if (cosOut) *cosOut = cosine;
	if (missOut) *missOut = miss;
	if (len < 0.02f && even < 0.02f) return 0;
	return cosine > 0.9f ? 1 : 2;
}
// What stands in a room. The light alone does not tell it for everything: the furniture of a
// building and the things the building brings along outside (banners, fences, a tree beside it)
// get the same kind of light, with the sun's direction (runs cm-323, cm-326), and the keeper of
// the inn at the Crossroads has the land's light to the last digit though the floor under him is
// drawn as indoors. Seen from outside, with the roof in the sun's depth picture, such things
// would be shaded where the floor around them is not; seen from inside, where the client does
// not draw the roof, they would not be. So the place decides: a model stands in a room when it
// is over an indoor floor, at most four and a half yards above it.
// The floors: of every indoor piece of a building drawn in this frame (its second, unlit drawing)
// the corners and triangles are read, and the triangles that face up are laid into a small grid in
// the building's own axes, a height per cell. The grid is kept from frame to frame as long as the
// piece's corners are the same (the client moves pieces within its buffers at times).
// Buildings are drawn before the models that are sorted by depth.
enum { ROOM_GRID = 24 };
struct Floor {
	void* vb; void* ib; UINT at, verts, start, prims; unsigned hash; long seen;      // which piece, what its corners held, last frame used
	float lo[3], hi[3];                                                             // its box, the building's own axes
	bool any;
	float low[ROOM_GRID * ROOM_GRID], high[ROOM_GRID * ROOM_GRID];                   // floor heights per cell (low > high: none)
};
struct Room { const Floor* f; D3DMATRIX world; float c[3], r2; };
static Floor g_floors[128];
static Room g_rooms[192]; static int g_roomCount; static long g_roomFrame = -1, g_roomHits, g_floorsBuilt;
static void FloorBuild(Floor& f, const BYTE* corners, UINT stride, const WORD* idx, UINT minIndex) {
	for (int i = 0; i < ROOM_GRID * ROOM_GRID; i++) { f.low[i] = 1e9f; f.high[i] = -1e9f; }
	f.any = false;
	const float sx = f.hi[0] - f.lo[0], sy = f.hi[1] - f.lo[1];
	if (sx < 0.5f || sy < 0.5f) return;
	const float kx = ROOM_GRID / sx, ky = ROOM_GRID / sy;
	for (UINT t = 0; t < f.prims; t++) {
		const UINT a = idx[t * 3] - minIndex, b = idx[t * 3 + 1] - minIndex, c = idx[t * 3 + 2] - minIndex;
		if (a >= f.verts || b >= f.verts || c >= f.verts) continue;
		const float* A = (const float*)(corners + a * stride); const float* B = (const float*)(corners + b * stride); const float* C = (const float*)(corners + c * stride);
		// facing up: by the corners' own normals (they follow the place: x y z, then the normal)
		if (stride >= 24 && A[5] + B[5] + C[5] < 1.8f) continue;
		// the triangle in grid cells
		const float ax = (A[0] - f.lo[0]) * kx, ay = (A[1] - f.lo[1]) * ky, bx = (B[0] - f.lo[0]) * kx, by = (B[1] - f.lo[1]) * ky, cx = (C[0] - f.lo[0]) * kx, cy = (C[1] - f.lo[1]) * ky;
		float x0 = ax < bx ? ax : bx, x1 = ax > bx ? ax : bx, y0 = ay < by ? ay : by, y1 = ay > by ? ay : by;
		if (cx < x0) x0 = cx; if (cx > x1) x1 = cx; if (cy < y0) y0 = cy; if (cy > y1) y1 = cy;
		int i0 = (int)x0, i1 = (int)x1, j0 = (int)y0, j1 = (int)y1;
		if (i0 < 0) i0 = 0; if (j0 < 0) j0 = 0; if (i1 > ROOM_GRID - 1) i1 = ROOM_GRID - 1; if (j1 > ROOM_GRID - 1) j1 = ROOM_GRID - 1;
		const float area = (bx - ax) * (cy - ay) - (cx - ax) * (by - ay);
		const bool tiny = i1 - i0 <= 1 && j1 - j0 <= 1;                   // smaller than a cell or two: every cell it touches
		if (!tiny && fabsf(area) < 1e-6f) continue;
		for (int j = j0; j <= j1; j++)
			for (int i = i0; i <= i1; i++) {
				float z = (A[2] + B[2] + C[2]) / 3.0f;
				if (!tiny) {
					// the cell's middle within the triangle (with a little slack at its edges)
					const float px = i + 0.5f, py = j + 0.5f;
					const float wb = ((px - ax) * (cy - ay) - (cx - ax) * (py - ay)) / area, wc = ((bx - ax) * (py - ay) - (px - ax) * (by - ay)) / area, wa = 1.0f - wb - wc;
					if (wa < -0.15f || wb < -0.15f || wc < -0.15f) continue;
					z = wa * A[2] + wb * B[2] + wc * C[2];
				}
				const int n = j * ROOM_GRID + i;
				if (z < f.low[n]) f.low[n] = z;
				if (z > f.high[n]) f.high[n] = z;
				f.any = true;
			}
	}
}
static void RoomNote(D3DPRIMITIVETYPE type, INT base, UINT minIndex, UINT verts, UINT start, UINT prims) {
	if (g_roomFrame != g_frame) { g_roomFrame = g_frame; g_roomCount = 0; g_roomHits = 0; }
	const INT first = base + (INT)minIndex;
	if (g_roomCount >= 192 || !S.vb0 || !S.ib || type != D3DPT_TRIANGLELIST || first < 0 || verts < 3 || verts > 30000 || prims < 1 || prims > 30000 || S.stride0 < 12) return;
	D3DVERTEXBUFFER_DESC vd = {}; D3DINDEXBUFFER_DESC id = {};
	if (FAILED(S.vb0->GetDesc(&vd)) || FAILED(S.ib->GetDesc(&id)) || id.Format != D3DFMT_INDEX16) return;
	// as for the shadow casters: a buffer made for refilling is read only where it is not "write only", one in the card's own memory not at all
	const bool refilledV = (vd.Usage & D3DUSAGE_DYNAMIC) != 0, refilledI = (id.Usage & D3DUSAGE_DYNAMIC) != 0;
	if ((refilledV && (vd.Usage & D3DUSAGE_WRITEONLY)) || (vd.Pool == D3DPOOL_DEFAULT && !refilledV)) return;
	if ((refilledI && (id.Usage & D3DUSAGE_WRITEONLY)) || (id.Pool == D3DPOOL_DEFAULT && !refilledI)) return;
	const UINT stride = S.stride0, at = S.offset0 + (UINT)first * stride;
	void* data = nullptr;
	if (FAILED(S.vb0->Lock(at, verts * stride, &data, D3DLOCK_READONLY | (refilledV ? D3DLOCK_NOOVERWRITE : 0))) || !data) return;
	// what the corners hold (their places only), and their box
	unsigned hash = 2166136261u;
	float lo[3] = { 1e9f, 1e9f, 1e9f }, hi[3] = { -1e9f, -1e9f, -1e9f };
	for (UINT i = 0; i < verts; i++) {
		const float* p = (const float*)((const BYTE*)data + i * stride);
		const unsigned* w = (const unsigned*)p;
		hash = (hash ^ w[0]) * 16777619u; hash = (hash ^ w[1]) * 16777619u; hash = (hash ^ w[2]) * 16777619u;
		for (int k = 0; k < 3; k++) { if (p[k] < lo[k]) lo[k] = p[k]; if (p[k] > hi[k]) hi[k] = p[k]; }
	}
	// the floor grid of this piece: known already, or the slot unused the longest
	Floor* f = nullptr; Floor* oldest = &g_floors[0];
	for (int i = 0; i < 128; i++) {
		Floor& c = g_floors[i];
		if (c.vb == S.vb0 && c.ib == S.ib && c.at == at && c.verts == verts && c.start == start && c.prims == prims && c.hash == hash) { f = &c; break; }
		if (c.seen < oldest->seen) oldest = &c;
	}
	if (!f) {
		void* idx = nullptr;
		if (FAILED(S.ib->Lock(start * 2, prims * 3 * 2, &idx, D3DLOCK_READONLY | (refilledI ? D3DLOCK_NOOVERWRITE : 0))) || !idx) { S.vb0->Unlock(); return; }
		f = oldest;
		f->vb = S.vb0; f->ib = S.ib; f->at = at; f->verts = verts; f->start = start; f->prims = prims; f->hash = hash;
		for (int k = 0; k < 3; k++) { f->lo[k] = lo[k]; f->hi[k] = hi[k]; }
		FloorBuild(*f, (const BYTE*)data, stride, (const WORD*)idx, minIndex);
		S.ib->Unlock();
		g_floorsBuilt++;
	}
	S.vb0->Unlock();
	f->seen = g_frame;
	if (!f->any) return;                      // walls and ceilings only: nothing stands on this piece
	Room& r = g_rooms[g_roomCount++];
	r.f = f; r.world = S.world;
	float mid[3], half = 0.0f;
	for (int k = 0; k < 3; k++) { mid[k] = (f->lo[k] + f->hi[k]) * 0.5f; const float e = (f->hi[k] - f->lo[k]) * 0.5f; half += e * e; }
	for (int j = 0; j < 3; j++) r.c[j] = mid[0] * S.world.m[0][j] + mid[1] * S.world.m[1][j] + mid[2] * S.world.m[2][j] + S.world.m[3][j];
	const float reach = sqrtf(half) + 5.0f;
	r.r2 = reach * reach;
}
// p: a place in the world as seen from the camera (the client's world matrices are that way)
static bool RoomHolds(const float p[3]) {
	for (int n = 0; n < g_roomCount; n++) {
		const Room& r = g_rooms[n];
		const float d[3] = { p[0] - r.c[0], p[1] - r.c[1], p[2] - r.c[2] };
		if (d[0] * d[0] + d[1] * d[1] + d[2] * d[2] > r.r2) continue;
		// into the building's own axes
		float q[3];
		const float t[3] = { p[0] - r.world.m[3][0], p[1] - r.world.m[3][1], p[2] - r.world.m[3][2] };
		for (int i = 0; i < 3; i++) q[i] = t[0] * r.world.m[i][0] + t[1] * r.world.m[i][1] + t[2] * r.world.m[i][2];
		const Floor& f = *r.f;
		if (q[0] < f.lo[0] || q[0] >= f.hi[0] || q[1] < f.lo[1] || q[1] >= f.hi[1]) continue;
		int i = (int)((q[0] - f.lo[0]) * ROOM_GRID / (f.hi[0] - f.lo[0])), j = (int)((q[1] - f.lo[1]) * ROOM_GRID / (f.hi[1] - f.lo[1]));
		if (i < 0 || j < 0 || i >= ROOM_GRID || j >= ROOM_GRID) continue;
		const int cell = j * ROOM_GRID + i;
		if (f.low[cell] <= f.high[cell] && q[2] > f.low[cell] - 0.5f && q[2] < f.high[cell] + 4.5f) return true;
	}
	return false;
}
static int ClassOf() {
	const bool blend = S.rs[D3DRS_ALPHABLENDENABLE] != 0;
	const DWORD src = S.rs[D3DRS_SRCBLEND], dst = S.rs[D3DRS_DESTBLEND];
	if (!S.vs) {
		if (S.stride0 == 24 && S.rs[D3DRS_LIGHTING] && S.light0On && !blend) {
			// the land: its light is the measure for the models'
			const D3DVECTOR& L = S.light0.Direction;
			const float l = sqrtf(L.x * L.x + L.y * L.y + L.z * L.z);
			// (far chunks drawn without a pixel shader come with another light: no ambient colour in it, another direction - run cm-324)
			if (l > 1e-6f && S.light0.Ambient.r + S.light0.Ambient.g + S.light0.Ambient.b > 0.01f) {
				g_landLight[0] = -L.x / l; g_landLight[1] = -L.y / l; g_landLight[2] = -L.z / l; g_landLightHas = true;
				g_landAmbient[0] = S.light0.Ambient.r; g_landAmbient[1] = S.light0.Ambient.g; g_landAmbient[2] = S.light0.Ambient.b;
			}
			// The land takes the sun's shadows whole, whichever way it faces ([shadow] land). From cm-320 to
			// cm-336 it took them by its facing like everything else, and the facing is that of each of its
			// triangles, read out of the depth picture: on a slope that falls away from the light a shadow
			// stopped at the edges of the terrain's triangles - corners and zigzags where a tree's shadow
			// lay, a figure's shadow cut short - and at a flat look over the ground, where the facing is
			// least sure, a patch of shadow came and went with the camera (the owner, 2026-10-12, Redridge:
			// "a shadow goes on that is off in another view", "they look cut off where it goes steeply
			// downhill"). The game shades its land softly, by rounded corner normals; nothing there is
			// darkened twice the way a figure's far side was.
			return g_landWhole ? CL_LAND : CL_SUN;
		}
		if (S.stride0 == 36 && blend) {
			if ((src == D3DBLEND_SRCALPHA && dst == D3DBLEND_ZERO) || (src == D3DBLEND_INVSRCALPHA && dst == D3DBLEND_ONE && !S.rs[D3DRS_LIGHTING])) return CL_NOSUN;
			if (src == D3DBLEND_SRCALPHA && dst == D3DBLEND_INVSRCALPHA && S.rs[D3DRS_ALPHATESTENABLE] && S.rs[D3DRS_CULLMODE] == D3DCULL_NONE && S.rs[D3DRS_LIGHTING]) return CL_THIN;
		}
		return CL_SUN;
	}
	if (!S.vsLit) return CL_NOSUN;                 // a model part drawn in its own colour alone
	if (ModelLight(nullptr, nullptr) != 1) return CL_NOSUN;
	if (g_roomCount && g_roomFrame == g_frame) {
		// where the model stands: its first bone, out of view space
		const float v[3] = { g_vsConst[31][3], g_vsConst[32][3], g_vsConst[33][3] };
		float p[3];
		for (int i = 0; i < 3; i++) p[i] = v[0] * g_fr.view.m[i][0] + v[1] * g_fr.view.m[i][1] + v[2] * g_fr.view.m[i][2];
		if (RoomHolds(p)) return CL_NOSUN + 8;       // + 8: told apart for the count, see ClassMark
	}
	return CL_SUN;
}
static inline void StencilState(IDirect3DDevice9* d, D3DRENDERSTATETYPE s, DWORD v) {
	if (S.rs[s] != v) { S.rs[s] = v; O_SetRenderState(d, s, v); }
}
// Before every draw of the client's: what it draws into the world with depth gets its kind written
// into the stencil; everything else leaves the stencil alone.
static inline void ClassMark(IDirect3DDevice9* d, D3DPRIMITIVETYPE type, INT base, UINT minIndex, UINT verts, UINT start, UINT prims) {
	if (!g_stencilHas) return;
	if (g_paused || !g_classes || S.vp.MinZ != 0.0f || S.vp.MaxZ < 0.93f || S.vp.MaxZ > 0.95f || !S.rs[D3DRS_ZWRITEENABLE] || !S.rs[D3DRS_ZENABLE]) {
		StencilState(d, D3DRS_STENCILENABLE, FALSE);
		return;
	}
	int kind = ClassOf();
	if (kind >= 8) { kind -= 8; g_roomHits++; }
	else if (kind == CL_NOSUN && !S.vs && S.stride0 == 36 && !S.rs[D3DRS_LIGHTING] && verts) RoomNote(type, base, minIndex, verts, start, prims);
	if (g_classFrame != g_frame) { g_classFrame = g_frame; memset(g_classDrawn, 0, sizeof g_classDrawn); }
	g_classDrawn[kind]++;
	// Comfy's body mask (comfy\bodymask.cpp) marks bodies, models, leaves, ground and grass in bits 2-7 of the same
	// stencil: the kind goes into bits 0-1 beside them, both written at once.
	DWORD body = 0, bodyMask = 0;
	CfBodyBits(&body, &bodyMask);
	StencilState(d, D3DRS_STENCILFUNC, D3DCMP_ALWAYS);
	StencilState(d, D3DRS_STENCILPASS, D3DSTENCILOP_REPLACE);
	StencilState(d, D3DRS_STENCILREF, (DWORD)kind | body);
	StencilState(d, D3DRS_STENCILWRITEMASK, bodyMask ? (CL_BITS | bodyMask) : 0xFFFFFFFF);
	StencilState(d, D3DRS_STENCILENABLE, TRUE);
}
// The stencil's states as the proxy last set them, on the device again: a part of Comfy that puts back an older state
// of its own (the body mask at the world's end) leaves the device apart from S.rs, which StencilState trusts.
static void StencilResync(IDirect3DDevice9* d) {
	// a state never set reads 0 in S.rs: then the device's own default
	static const struct { D3DRENDERSTATETYPE s; DWORD unset; } ST[] = { { D3DRS_STENCILENABLE, FALSE }, { D3DRS_STENCILFUNC, D3DCMP_ALWAYS },
		{ D3DRS_STENCILPASS, D3DSTENCILOP_KEEP }, { D3DRS_STENCILFAIL, D3DSTENCILOP_KEEP }, { D3DRS_STENCILZFAIL, D3DSTENCILOP_KEEP },
		{ D3DRS_STENCILREF, 0 }, { D3DRS_STENCILMASK, 0xFFFFFFFF }, { D3DRS_STENCILWRITEMASK, 0xFFFFFFFF }, { D3DRS_TWOSIDEDSTENCILMODE, FALSE } };
	for (const auto& e : ST) {
		if (!S.rs[e.s]) S.rs[e.s] = e.unset;
		O_SetRenderState(d, e.s, S.rs[e.s]);
	}
}
// The client asks for a depth buffer of 24 bits without stencil. With [shade] classes the proxy asks
// for the same 24 bits with 8 bits of stencil in its place (and for the client's own again where the
// driver will not have it). The client is told what it asked for.
static bool StencilAsk(D3DPRESENT_PARAMETERS* p, D3DFORMAT* asked) {
	*asked = p ? p->AutoDepthStencilFormat : D3DFMT_UNKNOWN;
	if (!g_classes || !p || !p->EnableAutoDepthStencil || p->AutoDepthStencilFormat != D3DFMT_D24X8) return false;
	p->AutoDepthStencilFormat = D3DFMT_D24S8;
	return true;
}


// The light the client hands Direct3D comes from the same direction all day (it lights the land
// from the same side at 34 degrees whatever the hour; run cm-127). Where the sun stands is told only
// by its picture: the first textured four-corner draw of the sky layer. The client draws it as a
// square around the origin and puts it in its place with the VIEW matrix (rotation plus a
// translation that is the picture's place in view space; the world matrix is the identity).
static void SkyBody(INT base, UINT minIndex, UINT verts) {
	if (S.vp.MinZ < 0.97f || S.vp.MinZ > 0.985f) return;
	if (verts != 4 || S.vs || !S.vb0 || S.stride0 < 12 || !S.tex[0]) return;
	if (g_fr.bodyFrame == g_frame) return;
	void* data = nullptr;
	UINT first = (UINT)(base + (INT)minIndex);
	// NOOVERWRITE: the corners are what the client has just written; a plain read lock let DXVK wait until the GPU had
	// caught up with the buffer - 4.3 ms a frame once the client no longer waited for the GPU itself (run perf-6, GpuWait)
	if (FAILED(S.vb0->Lock(S.offset0 + first * S.stride0, 4 * S.stride0, &data, D3DLOCK_READONLY | D3DLOCK_NOOVERWRITE)) || !data) return;
	float c[3] = { 0, 0, 0 };
	for (int i = 0; i < 4; i++) {
		const float* v = (const float*)((const char*)data + i * S.stride0);
		c[0] += v[0] * 0.25f; c[1] += v[1] * 0.25f; c[2] += v[2] * 0.25f;
	}
	S.vb0->Unlock();
	float w[3], v[3];
	for (int j = 0; j < 3; j++) w[j] = c[0] * S.world.m[0][j] + c[1] * S.world.m[1][j] + c[2] * S.world.m[2][j] + S.world.m[3][j];
	for (int j = 0; j < 3; j++) v[j] = w[0] * S.view.m[0][j] + w[1] * S.view.m[1][j] + w[2] * S.view.m[2][j] + S.view.m[3][j];
	float len = sqrtf(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
	if (len < 1e-3f) return;
	g_fr.bodyFrame = g_frame; g_fr.body[0] = v[0] / len; g_fr.body[1] = v[1] / len; g_fr.body[2] = v[2] / len;
}
static float g_worldFogStart, g_worldFogEnd;   // the fog of the world in front of the far terrain, as the client last set it
// research ([log] airZone): the fog ends the client set in this frame, and world draws whose projection is not the
// one the frame record took (the haze reckons every pixel's distance with that one)
static struct { long frame; int n; float lo, hi, last; long otherProj; float other33, other43; long worldDraws; } g_fogSeen;
static float* HorizonVar();

// Research ([log] sky = N: every N frames): what the client's sky dome is made of - its corners and
// their colours, the matrices it is drawn with, where the sun's picture stands, and the client's own
// clock and sky colours (its day-night record at 0xCE9B60) to hold against them.
static void SkyDomeProbe(INT base, UINT minIndex, UINT verts, UINT prims) {
	static long last = -1000000; static int told;
	if (g_skyLog <= 0 || g_frame - last < g_skyLog) return;
	if (S.vp.MinZ < 0.97f || S.vp.MinZ > 0.985f || S.vs || S.ps || S.stride0 != 16 || S.tex[0] || verts < 50 || verts > 400 || !S.vb0) return;
	last = g_frame;
	void* data = nullptr;
	UINT first = (UINT)(base + (INT)minIndex);
	if (FAILED(S.vb0->Lock(S.offset0 + first * S.stride0, verts * S.stride0, &data, D3DLOCK_READONLY)) || !data) { Log("sky dome: its corners cannot be read"); return; }
	struct V { float x, y, z; DWORD c; };
	const V* v = (const V*)data;
	float clock = HorizonVar() ? *(const float*)0xCE9B64 : -1.0f;
	Log("sky dome: frame %ld, %u corners, %u triangles, clock %.4f | view %g %g %g / %g %g %g / %g %g %g / at %g %g %g | world at %g %g %g, x axis %g %g %g", g_frame, verts, prims, clock,
		S.view._11, S.view._12, S.view._13, S.view._21, S.view._22, S.view._23, S.view._31, S.view._32, S.view._33, S.view._41, S.view._42, S.view._43,
		S.world._41, S.world._42, S.world._43, S.world._11, S.world._12, S.world._13);
	// the rings: corners of one height, with the colour of the first
	float seen[32]; int rings = 0;
	char line[900]; int n = 0;
	for (UINT i = 0; i < verts && rings < 32; i++) {
		bool had = false;
		for (int k = 0; k < rings; k++) if (fabsf(seen[k] - v[i].z) < 1e-3f) had = true;
		if (had) continue;
		seen[rings++] = v[i].z;
		float len = sqrtf(v[i].x * v[i].x + v[i].y * v[i].y + v[i].z * v[i].z);
		int count = 0; bool same = true;
		for (UINT j = 0; j < verts; j++) if (fabsf(v[j].z - v[i].z) < 1e-3f) { count++; if (v[j].c != v[i].c) same = false; }
		n += snprintf(line + n, sizeof line - n, " [z %.3f len %.2f = %.1f deg, %d corners, %08lx%s]", v[i].z, len, len > 1e-6f ? asinf(v[i].z / len) * 57.29578f : 0.0f, count, v[i].c, same ? "" : " and others");
	}
	Log("sky dome: rings%s", line);
	if (told++ == 0) {
		n = 0;
		for (UINT i = 0; i < verts && i < 24; i++) n += snprintf(line + n, sizeof line - n, " (%.2f %.2f %.2f)", v[i].x, v[i].y, v[i].z);
		Log("sky dome: the first corners%s", line);
	}
	S.vb0->Unlock();
	if (HorizonVar()) {
		const DWORD* c = (const DWORD*)0xCE9C14;
		Log("sky dome: the client's colours top %08lx middle %08lx band1 %08lx band2 %08lx smog %08lx fog %08lx | halo %08lx edge %08lx base %08lx | density %g", c[0], c[1], c[2], c[3], c[4], c[5],
			*(const DWORD*)0xCE9C2C, *(const DWORD*)0xCE9C30, *(const DWORD*)0xCE9C34, *(const float*)0xCE9C64);
	}
	if (g_fr.bodyFrame == g_frame) {
		// the body's direction in the world: out of view space with the dome's own view rotation
		float w[3];
		for (int i = 0; i < 3; i++) w[i] = g_fr.body[0] * S.view.m[i][0] + g_fr.body[1] * S.view.m[i][1] + g_fr.body[2] * S.view.m[i][2];
		Log("sky dome: clock %.4f, the body's picture stands at %g %g %g in the world (%.1f deg up, %.1f deg round)", clock, w[0], w[1], w[2], asinf(w[2] < -1 ? -1 : w[2] > 1 ? 1 : w[2]) * 57.29578f, atan2f(w[1], w[0]) * 57.29578f);
	} else Log("sky dome: clock %.4f, no picture of sun or moon in this frame", clock);
}
static long g_farDraws;

// The client lets its fog be complete exactly at the render distance (it cuts the light data's fog
// end down to it), so the far terrain lies in full fog whatever the data say. With [far] fogAtClip
// below 1 the proxy stretches the ramp: at the render distance the fog has only reached that share,
// and the far terrain carries it on to full. Three places compute fog and each gets the stretched
// end: fixed-function draws (the render state), the models' vertex shader (register c30: fog =
// view depth * x + y, read from Model2.bls) and the proxy's own water.
// It does so only out of doors (a far terrain was drawn in the last frames; in a cave or an instance
// there is none) and only while the client's fog ends AT the render distance, that is: while the
// light data let it reach that far. A fog that ends earlier stays as it is, for two reasons. Under
// water and in a storm the short fog is the point. And the client draws terrain beyond its own fog
// end without textures, black, counting on the fog to cover it: a proxy that thins the fog there
// shows black mountains (run cm-117, with a fog ramp of the proxy's own in place of the data's -
// that switch is gone again). So far sight is a matter of the light data first (fog end beyond the
// render distance, tools\lightmod.py), and of the proxy only for the last stretch.
static long g_farSeenFrame = -100;   // the last frame in which the far terrain was drawn
static float g_clip;                 // the render distance: the near plane of the far terrain's projection plus the 33 yards the client takes off
static float RenderDistance() { return g_clip; }
static bool g_fogTouched;            // the device holds a fog of ours
static float FogShare() { return g_farTune[6] > 0.05f && g_farTune[6] < 1.0f ? g_farTune[6] : 1.0f; }
static bool FogOurs(float clientEnd) {
	return g_far && !g_paused && g_frame - g_farSeenFrame <= 3 && g_clip > 100.0f && clientEnd >= 0.98f * g_clip && FogShare() < 1.0f;
}
// The fog the device gets in place of the client's start and end.
static void DeviceFog(float& start, float& end) {
	if (end <= start || !FogOurs(end)) return;
	end = start + (end - start) / FogShare();
}

// [depth] nearPlane: the near plane in yards the proxy keeps in the game (2026-10-19, the owner: "The mod sets
// nearclip 0.33 (no exe patch)"; cm-371. Then, after playing it: "That still has the same issue at greater
// distances" - he chose 1.0: cm-372). A plane farther out leaves the 24-bit depth buffer finer in the distance: run
// nc-3 (Wetlands, the shallow marsh from about 900 yards) showed the frayed shores of 0.1 mostly smooth at 0.33 and
// smoother at 1.0. The client's console caps the variable at 0.33; the proxy writes the float itself, so no exe patch
// is needed for 1.0. 0 = the game's own value. The camera reads the plane at every update from the console variable itself - the float
// at +0x24 of its object, through the pointer the camera keeps at 0xBE1078 (0x511bcf: mov eax, [0xBE1078] / fld
// [eax+0x24]; the world's own copy 0xC62964 follows the camera). The console's handler (0x688d90, the range
// 0.01..0.33) also stores the value at 0xC7B480, which no projection reads: a write there changed nothing (run e1-1).
// Only the float is written, not the variable's text, so Config.wtf keeps what the player has. Only in the exe it
// knows: the eight bytes of that read must be where they are in build 5875.
static float* NearClipVar() {
	static int known = -1;
	static char* checked;               // the variable's object, once found writable
	if (known < 0) {
		static const unsigned char READ[8] = { 0xA1, 0x78, 0x10, 0xBE, 0x00, 0xD9, 0x40, 0x24 };
		MEMORY_BASIC_INFORMATION code = {};
		known = GetModuleHandleA(nullptr) == (HMODULE)0x400000
			&& VirtualQuery((void*)0x511bcf, &code, sizeof code) && code.State == MEM_COMMIT && !(code.Protect & (PAGE_NOACCESS | PAGE_GUARD))
			&& memcmp((void*)0x511bcf, READ, sizeof READ) == 0 ? 1 : 0;
		Log("near plane: the camera's nearclip %s", known ? "is where build 5875 keeps it" : "was not found (another exe): [depth] nearPlane does nothing");
	}
	if (!known) return nullptr;
	char* cv = *(char* volatile*)0xBE1078;   // set once the camera has looked the variable up
	if (!cv) return nullptr;
	if (cv != checked) {
		MEMORY_BASIC_INFORMATION data = {};
		if (!VirtualQuery(cv + 0x24, &data, sizeof data) || data.State != MEM_COMMIT || !(data.Protect & (PAGE_READWRITE | PAGE_EXECUTE_READWRITE))) return nullptr;
		checked = cv;
	}
	return (float*)(cv + 0x24);
}
static void NearClip() {
	static float games = -1.0f;      // the game's own value while ours is in place
	float want = g_paused ? 0.0f : g_nearClip;
	if (want > 0.0f) want = want < 0.01f ? 0.01f : want > 1.0f ? 1.0f : want;   // up to 1 yard (tested); the console's own cap is 0.33
	if (want <= 0.0f && games < 0.0f) return;
	float* var = NearClipVar();
	if (!var) return;
	if (want <= 0.0f) { Log("near plane: back to the game's %g", games); *var = games; games = -1.0f; return; }
	if (*var == want) return;
	if (games < 0.0f) { games = *var; Log("near plane: %g -> %g", games, want); }
	*var = want;
}

// How far the client draws the far terrain is one number in its memory (horizonfarclip, the float at
// 0xC7B49C; the console variable's handler at 0x689250 checks a new value and then calls 0x672630,
// which does nothing but store it). The launcher sets it to the render distance plus 528 yards at
// every start. With [far] reach the proxy stores its own distance there while it shades the far
// terrain, and puts the game's back when it stops. Only in the exe it knows: the eleven bytes of that
// storing function must be where they are in build 5875.
static float* HorizonVar() {
	static int known = -1;
	if (known < 0) {
		static const unsigned char STORE[11] = { 0x55, 0x8B, 0xEC, 0x8B, 0x45, 0x08, 0xA3, 0x9C, 0xB4, 0xC7, 0x00 };
		MEMORY_BASIC_INFORMATION code = {}, data = {};
		known = GetModuleHandleA(nullptr) == (HMODULE)0x400000
			&& VirtualQuery((void*)0x672630, &code, sizeof code) && code.State == MEM_COMMIT && !(code.Protect & (PAGE_NOACCESS | PAGE_GUARD))
			&& memcmp((void*)0x672630, STORE, sizeof STORE) == 0
			&& VirtualQuery((void*)0xC7B498, &data, sizeof data) && data.State == MEM_COMMIT && (data.Protect & PAGE_READWRITE) ? 1 : 0;
		Log("far terrain: the client's horizon distance %s", known ? "is where build 5875 keeps it" : "was not found (another exe): [far] reach does nothing");
	}
	return known ? (float*)0xC7B49C : nullptr;
}
static void FarReach() {
	static float games = -1.0f;      // the game's own value while ours is in place
	bool want = g_far && !g_paused && g_farTune[8] >= 1.0f;
	if (!want && games < 0.0f) return;
	float* var = HorizonVar();
	if (!var) return;
	if (!want) { Log("far terrain: horizon distance back to the game's %g", games); *var = games; games = -1.0f; return; }
	float clip = var[-1], reach = g_farTune[8] > 50000.0f ? 50000.0f : g_farTune[8];   // var[-1]: the render distance, 0xC7B498; 50000: more than the table's diagonal
	if (reach < clip + 528.0f || *var == reach) return;      // the client's own lower limit; nothing to do
	if (games < 0.0f) { games = *var; Log("far terrain: horizon distance %g -> %g (render distance %g)", games, reach, clip); }
	*var = reach;
}

// Which far tiles the client hands to its horizon pass. A map's .wdl is read whole when the map
// loads (0x6944A0 fills the table of 64 x 64 tiles at 0xC92078), but the pass (0x683040) walks only
// the tiles of the load rectangle (0xC63274.., in chunks, 16 to a tile) and three more on every
// side. With a render distance of 2000 that is seven tiles from the camera's: 3700 to 4300 yards
// straight on, whatever horizonfarclip says - behind that the far plane at 14000 yards stood empty
// (29 tiles in a view, run cm-113). The three stands four times in the function's head as a number
// of one byte (lea edi,[esi-3] / add edx,-3 / add eax,3 / lea esi,[ecx+3]; the function itself cuts
// the range at the table's edges). With [far] reach the proxy writes there as many tiles as the
// reach takes, at most 63 (the whole table), and the three back when it stops.
static int g_farTiles = 3;           // what stands there now
static bool FarTilesKnown() {
	static int known = -1;
	if (known < 0) {
		static const unsigned char HEAD[72] = { 0x55, 0x8B, 0xEC, 0x81, 0xEC, 0x0C, 0x01, 0x00, 0x00, 0xA1, 0x80, 0x32, 0xC6, 0x00, 0x8B, 0x15, 0x78, 0x32, 0xC6, 0x00, 0x53, 0x56, 0x8B, 0x35,
			0x74, 0x32, 0xC6, 0x00, 0xC1, 0xFE, 0x04, 0x89, 0x4D, 0xE0, 0x8B, 0x0D, 0x7C, 0x32, 0xC6, 0x00, 0xC1, 0xF8, 0x04, 0xC1, 0xFA, 0x04, 0x57, 0x8D,
			0x7E, 0xFD, 0xC1, 0xF9, 0x04, 0x83, 0xC2, 0xFD, 0x83, 0xC0, 0x03, 0x85, 0xFF, 0x89, 0x55, 0xE8, 0x8D, 0x71, 0x03, 0x89, 0x45, 0xF0, 0x7D, 0x02 };
		MEMORY_BASIC_INFORMATION code = {};
		known = HorizonVar() != nullptr
			&& VirtualQuery((void*)0x683040, &code, sizeof code) && code.State == MEM_COMMIT && !(code.Protect & (PAGE_NOACCESS | PAGE_GUARD))
			&& memcmp((void*)0x683040, HEAD, sizeof HEAD) == 0 ? 1 : 0;
		Log("far terrain: the client's choice of far tiles %s", known ? "is where build 5875 keeps it" : "was not found (another exe): the far terrain ends three tiles behind the loaded ones");
	}
	return known > 0;
}
static void FarTiles() {
	int tiles = 3;
	if (g_far && !g_paused && g_farTune[8] >= 1.0f && HorizonVar()) {
		float clip = HorizonVar()[-1], reach = g_farTune[8] > 50000.0f ? 50000.0f : g_farTune[8];
		tiles = (int)ceilf((reach - clip) / 533.3333f) + 1;
		if (g_farTilesTest > 0) tiles = g_farTilesTest;
		tiles = tiles < 3 ? 3 : tiles > 63 ? 63 : tiles;
	}
	if (tiles == g_farTiles || !FarTilesKnown()) return;
	DWORD old = 0;
	if (!VirtualProtect((void*)0x683040, 72, PAGE_EXECUTE_READWRITE, &old)) {
		static bool said;
		if (!said) { said = true; Log("far terrain: the client's code cannot be written (error %lu)", GetLastError()); }
		return;
	}
	*(signed char*)0x683071 = (signed char)-tiles;
	*(signed char*)0x683077 = (signed char)-tiles;
	*(signed char*)0x68307A = (signed char)tiles;
	*(signed char*)0x683082 = (signed char)tiles;
	VirtualProtect((void*)0x683040, 72, old, &old);
	FlushInstructionCache(GetCurrentProcess(), (void*)0x683040, 72);
	Log("far terrain: the horizon pass takes %d far tiles around the loaded ones now (were %d): about %d yards from the camera", tiles, g_farTiles, (tiles + 3) * 533);
	g_farTiles = tiles;
}

// Where the client's horizon pass starts: at the render distance minus 33 yards. The 33 is a number
// of its own in the exe's constants (0x8101B0), read at two places only, both `fsub dword ptr
// [0x8101B0]` (0x6830C7 builds the pass's projection, 0x684260 the same for what it hands over). With
// [far] near < 1 the proxy puts "render distance * (1 - near)" there while it runs: the client then
// starts its far mesh at that share of the render distance and hands over the tiles from there on.
// (A projection of the proxy's own, see FarBegin, moves the start too, but the client keeps the
// tiles in front of ITS start to itself: run cm-156, the mesh came from 1470 yards instead of 600.)
static float g_overlap = 33.0f;      // what stands there now
static float* HorizonOverlap() {
	static int known = -1;
	if (known < 0) {
		static const unsigned char SUB[6] = { 0xD8, 0x25, 0xB0, 0x01, 0x81, 0x00 };
		MEMORY_BASIC_INFORMATION code = {}, data = {};
		known = HorizonVar() != nullptr
			&& VirtualQuery((void*)0x6830C7, &code, sizeof code) && code.State == MEM_COMMIT && !(code.Protect & (PAGE_NOACCESS | PAGE_GUARD))
			&& memcmp((void*)0x6830C7, SUB, sizeof SUB) == 0 && memcmp((void*)0x684260, SUB, sizeof SUB) == 0
			&& VirtualQuery((void*)0x8101B0, &data, sizeof data) && data.State == MEM_COMMIT && !(data.Protect & (PAGE_NOACCESS | PAGE_GUARD))
			&& *(float*)0x8101B0 == 33.0f ? 1 : 0;
		Log("far terrain: the start of the client's horizon pass %s", known ? "is where build 5875 keeps it" : "was not found (another exe): [far] near only moves the proxy's own projection");
	}
	return known ? (float*)0x8101B0 : nullptr;
}
static void FarNear() {
	bool want = g_far && !g_paused && g_farTune[14] > 0.01f && g_farTune[14] < 0.99f;
	if (!want && g_overlap == 33.0f) return;
	float* at = HorizonOverlap();
	if (!at) return;
	float value = 33.0f;
	if (want) {
		float clip = HorizonVar()[-1];                       // the render distance, 0xC7B498
		value = clip * (1.0f - g_farTune[14]);
		if (value < 33.0f || clip < 100.0f) value = 33.0f;
	}
	if (*at == value) { g_overlap = value; return; }
	DWORD old = 0;
	if (!VirtualProtect(at, sizeof(float), PAGE_READWRITE, &old)) {
		static bool said;
		if (!said) { said = true; Log("far terrain: the start of the horizon pass cannot be written (error %lu)", GetLastError()); }
		return;
	}
	*at = value;
	VirtualProtect(at, sizeof(float), old, &old);
	Log("far terrain: the horizon pass starts %g yards before the render distance (was %g)", value, g_overlap);
	g_overlap = value;
}

// Up to what depth along the line of sight the client draws real terrain - beyond it only the horizon
// pass (the far mesh) stands behind the water. The water (2026-10-15): the owner, flying 1000 yards over
// the sea of Gilneas, saw the sea floor everywhere through the water. Behind water beyond that depth the
// depth picture holds the far mesh at the height of the sea (water.debug=3 in run wa-010: 0 yards of
// water from there on), so the water took itself for a puddle and showed what lay behind - the far mesh
// in the colours of the map, which draws the sea floor. 0 = unknown.
static float RealTerrainEnd() {
	float* var = HorizonVar();
	if (!var) return 0.0f;
	const float clip = var[-1];                                  // the render distance, 0xC7B498
	return clip > 100.0f ? clip - g_overlap : 0.0f;
}
// Whether the far terrain paints its own sea behind the real water ([far] enable and sea).
static bool FarSeaOn() { return g_far && !g_farBroken && !g_paused && g_farTune[9] > 0.5f; }

// How far the client's world really reaches ([world] reach = 1). Whatever it draws - terrain chunks,
// buildings, doodads, units - it first sorts by depth along the line of sight into 32 slices, and
// what would fall behind the last slice it leaves out altogether. A slice is 33.33 yards deep (the
// factor 0.03 at 0x810174, read by the five sorting functions 0x6816F0, 0x6817C0, 0x6818B0, 0x681970
// and 0x681A40 and by nothing else): 1067 yards of depth, whatever the render distance says. The
// game's own highest render distance was 777, so it never showed. With a render distance of 2000
// the terrain is loaded and its chunks are made out to 2100 yards (81 tiles, 16129 chunks: runs
// cm-175, cm-181) and still none is drawn beyond 1067 yards of depth, about 1400 yards at the edge of
// the picture (run cm-180) - Thunder Bluff's next rise was missing seen from Stonebull Lake.
// With reach on, the proxy puts "32 / (render distance + one chunk)" there while it runs: the same 32
// slices, each as deep as it takes. They only set the order of drawing (front to back for the
// client's own horizon culling, back to front for what is see-through), coarser now.
static float g_slice = 0.03f;        // what stands there now
static float* WorldSlice() {
	static int known = -1;
	if (known < 0) {
		static const unsigned char LOAD[6] = { 0xD9, 0x05, 0x74, 0x01, 0x81, 0x00 };      // fld dword ptr [0x810174]
		static const UINT_PTR AT[5] = { 0x68173B, 0x681825, 0x6818DA, 0x68199B, 0x681A99 };
		MEMORY_BASIC_INFORMATION code = {}, data = {};
		bool ok = HorizonVar() != nullptr
			&& VirtualQuery((void*)AT[0], &code, sizeof code) && code.State == MEM_COMMIT && !(code.Protect & (PAGE_NOACCESS | PAGE_GUARD))
			&& VirtualQuery((void*)0x810174, &data, sizeof data) && data.State == MEM_COMMIT && !(data.Protect & (PAGE_NOACCESS | PAGE_GUARD));
		for (int i = 0; ok && i < 5; i++) ok = memcmp((void*)AT[i], LOAD, sizeof LOAD) == 0;
		known = ok && *(float*)0x810174 == 0.03f ? 1 : 0;
		Log("world: the depth of the client's drawing slices %s", known ? "is where build 5875 keeps it" : "was not found (another exe): [world] reach does nothing");
	}
	return known ? (float*)0x810174 : nullptr;
}
static void WorldReach() {
	bool want = g_world && !g_paused;
	if (!want && g_slice == 0.03f) return;
	float* at = WorldSlice();
	if (!at) return;
	float value = 0.03f, clip = HorizonVar()[-1];                // the render distance, 0xC7B498
	if (want && clip > 1066.0f) value = 32.0f / (clip + 34.0f);
	if (*at == value) { g_slice = value; return; }
	DWORD old = 0;
	if (!VirtualProtect(at, sizeof(float), PAGE_READWRITE, &old)) {
		static bool said;
		if (!said) { said = true; Log("world: the slice depth cannot be written (error %lu)", GetLastError()); }
		return;
	}
	*at = value;
	VirtualProtect(at, sizeof(float), old, &old);
	Log("world: the client's drawing slices are %.1f yards deep now, 32 of them reach %.0f yards (were %.1f; render distance %g)", 1.0f / value, 32.0f / value, 1.0f / g_slice, clip);
	g_slice = value;
}

// The client's wait for the GPU after every frame ([dxvk] gpuWait; 2026-10-19, the owner's 60 fps). Right after a frame went
// to Present, build 5875 issues an event query and polls it - Sleep(0), GetData with flush, again - until the GPU has finished
// everything (0x5A1946..0x5A199E, while the byte at +0x20A of its graphics device is set; without the query it locks the back
// buffer instead). So the CPU never built the next frame while the GPU drew this one: a frame took the CPU's time plus the
// GPU's. Runs perf-1..perf-4 at the owner's place: 34-39 % of the client's thread waited there, about 9 ms of 23. With
// gpuWait = 0 the proxy makes the test's jump skip the wait always (0x5A194E: je -> jmp, the bytes round it checked first);
// DXVK keeps the CPU at most [dxvk] frameLatency frames ahead (d3d9.maxFrameLatency, CM_Load), so the game answers at most a
// frame later. Run perf-5: 22.8 -> 17.7 ms a frame. Paused (the key for everything): the game's wait, as without the proxy.
static void GpuWait() {
	static int known = -1;
	static const unsigned char GAME[20] = { 0x8A, 0x86, 0x0A, 0x02, 0x00, 0x00, 0x84, 0xC0, 0x0F, 0x84, 0x9D, 0x00, 0x00, 0x00, 0x8B, 0x86, 0x58, 0x3A, 0x00, 0x00 };
	static const unsigned char JE[6] = { 0x0F, 0x84, 0x9D, 0x00, 0x00, 0x00 }, JMP[6] = { 0xE9, 0x9E, 0x00, 0x00, 0x00, 0x90 };
	unsigned char* const at = (unsigned char*)0x5A194E;
	if (known < 0) {
		MEMORY_BASIC_INFORMATION code = {};
		known = VirtualQuery((void*)0x5A1946, &code, sizeof code) && code.State == MEM_COMMIT && !(code.Protect & (PAGE_NOACCESS | PAGE_GUARD))
			&& memcmp((void*)0x5A1946, GAME, 8) == 0 && (memcmp(at, JE, 6) == 0 || memcmp(at, JMP, 6) == 0) && memcmp((void*)0x5A1954, GAME + 14, 6) == 0 ? 1 : 0;
		Log("gpu wait: the client's wait for the GPU after every frame %s", known ? "is where build 5875 keeps it" : "was not found (another exe): [dxvk] gpuWait does nothing");
	}
	if (!known) return;
	// only over DXVK: there d3d9.maxFrameLatency holds the CPU near the GPU; Windows' own Direct3D lets it run three frames
	// ahead, and each would come later onto the screen
	const bool skip = !g_gpuWait && !g_paused && g_realIsDxvk;
	if (skip == (memcmp(at, JMP, 6) == 0)) return;
	DWORD old = 0;
	if (!VirtualProtect(at, 6, PAGE_EXECUTE_READWRITE, &old)) {
		static bool said;
		if (!said) { said = true; Log("gpu wait: the client's code cannot be written (error %lu)", GetLastError()); }
		return;
	}
	memcpy(at, skip ? JMP : JE, 6);
	VirtualProtect(at, 6, old, &old);
	FlushInstructionCache(GetCurrentProcess(), at, 6);
	Log("gpu wait: frame %ld - %s", g_frame, skip ? "the client no longer waits for the GPU after every frame (DXVK holds it at most [dxvk] frameLatency frames ahead)"
		: "the client waits for the GPU after every frame again, as the game does");
}

// When the stars show ([sky] stars = 1). The client fades its star dome by the hour alone, from a
// table of four pairs (time of day 0..1, share) at 0xCE9A98, filled once by 0x6CE4A0: full until
// 03:00, gone from 04:30, back in from 22:30, full at 24:00 (found by the session "x64 rewrite and
// rendering", 2026-10-10; read again here: the 22 bytes at 0x6CE4A0 and the four pairs). With the
// switch on the proxy keeps its own four pairs there - full until starsUntil, gone at starsGone, in
// from starsFrom, full at starsFull (hours) - and puts the game's back when it goes off.
static const float STARS_GAME[8] = { 0.125f, 1.0f, 0.1875f, 0.0f, 0.9375f, 0.0f, 1.0f, 1.0f };
static bool g_starsOurs;
static float* StarTable() {
	static int known = -1;
	if (known < 0) {
		static const unsigned char FILL[22] = { 0xD9, 0x05, 0x10, 0x15, 0x81, 0x00, 0xC7, 0x05, 0x9C, 0x9A, 0xCE, 0x00, 0x00, 0x00, 0x80, 0x3F, 0xD8, 0x25, 0xC0, 0x15, 0x81, 0x00 };
		MEMORY_BASIC_INFORMATION code = {}, data = {};
		bool ok = HorizonVar() != nullptr
			&& VirtualQuery((void*)0x6CE4A0, &code, sizeof code) && code.State == MEM_COMMIT && !(code.Protect & (PAGE_NOACCESS | PAGE_GUARD))
			&& memcmp((void*)0x6CE4A0, FILL, sizeof FILL) == 0
			&& VirtualQuery((void*)0xCE9A98, &data, sizeof data) && data.State == MEM_COMMIT && (data.Protect & PAGE_READWRITE);
		// the client works its times out (5.5 / 24 - 2.5 / 24 ...): the same but for the last digit
		for (int i = 0; ok && i < 8; i++) ok = fabsf(((const float*)0xCE9A98)[i] - STARS_GAME[i]) < 1e-3f;
		known = ok ? 1 : 0;
		Log("sky: the client's table of the stars' hours %s", known ? "is where build 5875 keeps it" : "was not found (another exe, or not filled yet): [sky] stars does nothing");
		if (!known && HorizonVar() && g_frame < 600) known = -1;        // the client fills it at its start: look again
	}
	return known > 0 ? (float*)0xCE9A98 : nullptr;
}
static void SkyStars() {
	bool want = g_stars && !g_paused;
	if (!want && !g_starsOurs) return;
	float* t = StarTable();
	if (!t) return;
	float ours[8] = { g_starsTune[2] / 24.0f, 1.0f, g_starsTune[3] / 24.0f, 0.0f, g_starsTune[0] / 24.0f, 0.0f, g_starsTune[1] / 24.0f, 1.0f };
	// the four times must rise and stay within the day, or the client's lookup goes wrong: then the game's
	bool sound = ours[0] > 0.0f && ours[0] < ours[2] && ours[2] < ours[4] && ours[4] < ours[6] && ours[6] <= 1.0f;
	const float* put = want && sound ? ours : STARS_GAME;
	if (memcmp(t, put, sizeof ours) == 0) { g_starsOurs = put == ours; return; }
	memcpy(t, put, sizeof ours);
	g_starsOurs = put == ours;
	if (put == ours) Log("sky: the stars are full until %g, gone at %g, come in from %g, full at %g o'clock", g_starsTune[2], g_starsTune[3], g_starsTune[0], g_starsTune[1]);
	else Log("sky: the stars' hours are the game's again%s", want ? " (the four times in [sky] do not rise through the day)" : "");
}

// The moon's hours ([sky] moon = 1, while [sky] stars = 1). The client moves its moon by the hour
// alone, along tables of pairs (time of day 0..1, value) that it fills once and reads every frame with
// its keyframe lookup 0x6CF6C0 (linear, round the clock; MoonKey below does the same). In 0x6D3B80:
// five pairs at 0xCE8D24, the moon's angle from straight up - 35 degrees from 23:55 to 00:05, 100
// (under the horizon) from 04:00 to 22:00 - and four at 0xCE8C8C, its size (1.5 times by the
// horizon); in 0x6D1F30 four at 0xCE9768, how much of its glare shows (in from 22:45, out from 02:00).
// It stands in the sun's quarter of the sky (a second table, 45 degrees all day). Its picture is cut
// at the camera's horizon (0x6D1960) and nothing else hides it, so the game's moon is up from 22:17 to
// about 03:30 - and the proxy's stars from 20:30 to 05:30. The owner, 2026-10-14: "please render the
// moon too whenever the starry sky is rendered".
// With the switch on, the proxy stretches the three tables' times so that the moon crosses the
// horizon at starsFrom and at starsGone; its midnight stays as it is. When the switch goes off it
// puts the client's own tables back (kept as it found them).
static bool g_moonOurs;
static float g_moonGame[26];     // the client's three tables as it filled them: angle (5 pairs), size (4), glare (4)
static float* const MOON_AT[3] = { (float*)0xCE8D24, (float*)0xCE8C8C, (float*)0xCE9768 };
static const int MOON_N[3] = { 10, 8, 8 };
static bool MoonKnown() {
	static int known = -1;
	if (known >= 0) return known > 0;
	static const float GAME[26] = {
		0.0f, 0.610865f, 0.00347222f, 0.610865f, 0.166667f, 1.745329f, 0.916667f, 1.745329f, 0.996528f, 0.610865f,
		0.0416667f, 1.0f, 0.166667f, 1.5f, 0.916667f, 1.5f, 0.999306f, 1.0f,
		0.0833333f, 1.0f, 0.135417f, 0.0f, 0.947917f, 0.0f, 0.999306f, 1.0f };
	// mov edx, 5 / mov ecx, 0xCE8D24 and mov edx, 4 / mov ecx, 0xCE8C8C before the lookups; fstp [0xCE9768] in the glare's set-up
	static const unsigned char ANGLE[10] = { 0xBA, 0x05, 0, 0, 0, 0xB9, 0x24, 0x8D, 0xCE, 0x00 }, SIZE[10] = { 0xBA, 0x04, 0, 0, 0, 0xB9, 0x8C, 0x8C, 0xCE, 0x00 },
		GLARE[6] = { 0xD9, 0x1D, 0x68, 0x97, 0xCE, 0x00 };
	MEMORY_BASIC_INFORMATION code = {}, data = {}, data2 = {};
	bool ok = HorizonVar() != nullptr
		&& VirtualQuery((void*)0x6D1F64, &code, sizeof code) && code.State == MEM_COMMIT && !(code.Protect & (PAGE_NOACCESS | PAGE_GUARD))
		&& memcmp((void*)0x6D40BA, ANGLE, sizeof ANGLE) == 0 && memcmp((void*)0x6D40E7, SIZE, sizeof SIZE) == 0 && memcmp((void*)0x6D1F64, GLARE, sizeof GLARE) == 0
		&& VirtualQuery(MOON_AT[0], &data, sizeof data) && data.State == MEM_COMMIT && (data.Protect & PAGE_READWRITE)
		&& VirtualQuery(MOON_AT[2], &data2, sizeof data2) && data2.State == MEM_COMMIT && (data2.Protect & PAGE_READWRITE);
	if (ok && (MOON_AT[0][1] == 0.0f || MOON_AT[1][1] == 0.0f || MOON_AT[2][1] == 0.0f)) return false;   // the client fills them when it first draws the sky: look again
	for (int t = 0, k = 0; ok && t < 3; t++)
		for (int i = 0; ok && i < MOON_N[t]; i++, k++) ok = fabsf(MOON_AT[t][i] - GAME[k]) < 1e-3f;
	if (ok) for (int t = 0, k = 0; t < 3; k += MOON_N[t], t++) memcpy(g_moonGame + k, MOON_AT[t], MOON_N[t] * sizeof(float));
	known = ok ? 1 : 0;
	Log("sky: the client's tables of the moon's hours %s", known ? "are where build 5875 keeps them" : "were not found (another exe): [sky] moon does nothing");
	return known > 0;
}
// The client's keyframe lookup (0x6CF6C0): the first pair whose time is not before t, and the one before it.
static float MoonKey(const float* k, int n, float t) {
	t = t < 0.0f ? 0.0f : t > 1.0f ? 1.0f : t;
	int i = 0;
	while (i < n && t > k[2 * i]) i++;
	int j = i == 0 || i == n ? n - 1 : i - 1;
	if (i == n) i = 0;
	float span = k[2 * i] - k[2 * j];
	if (fabsf(span) < 0.001f) return k[2 * j + 1];
	if (span < 0.0f) span += 1.0f;
	float d = t - k[2 * j];
	if (d < 0.0f) d += 1.0f;
	return k[2 * j + 1] + (k[2 * i + 1] - k[2 * j + 1]) * d / span;
}
// The client's tables with their times stretched so the moon crosses the horizon at rise and at set
// (0..1); false where the times would not rise through the day.
static bool MoonStretch(float rise, float set, float* out) {
	const float* g = g_moonGame;
	const float up = 1.5707963f, p = g[2], q = g[8];       // the horizon; the ends of the moon's midnight (00:05, 23:55)
	const float set0 = g[2] + (up - g[3]) / (g[5] - g[3]) * (g[4] - g[2]);     // where the client's moon sets (03:24) ...
	const float rise0 = g[6] + (g[7] - up) / (g[7] - g[9]) * (g[8] - g[6]);    // ... and rises (22:17)
	if (!(set > p + 0.01f && set < 0.5f && rise > 0.5f && rise < q - 0.01f)) return false;
	const float kSet = (set - p) / (set0 - p), kRise = (q - rise) / (q - rise0);
	memcpy(out, g, sizeof g_moonGame);
	for (int i = 0; i < 26; i += 2) {
		if (out[i] > p && out[i] < 0.5f) out[i] = p + (out[i] - p) * kSet;
		else if (out[i] >= 0.5f && out[i] < q) out[i] = q - (q - out[i]) * kRise;
	}
	for (int t = 0, k = 0; t < 3; k += MOON_N[t], t++)
		for (int i = 2; i < MOON_N[t]; i += 2) if (!(out[k + i] > out[k + i - 2]) || out[k + i] > 1.0f) return false;
	return true;
}
static void SkyMoon() {
	bool want = g_moon && g_stars && !g_paused;
	if (!want && !g_moonOurs) return;
	if (!MoonKnown()) return;
	float ours[26];
	bool sound = want && MoonStretch(g_starsTune[0] / 24.0f, g_starsTune[3] / 24.0f, ours);
	const float* put = sound ? ours : g_moonGame;
	bool same = true;
	for (int t = 0, k = 0; t < 3; k += MOON_N[t], t++) same = same && memcmp(MOON_AT[t], put + k, MOON_N[t] * sizeof(float)) == 0;
	g_moonOurs = put == ours;
	if (same) return;
	for (int t = 0, k = 0; t < 3; k += MOON_N[t], t++) memcpy(MOON_AT[t], put + k, MOON_N[t] * sizeof(float));
	if (put == ours) Log("sky: the moon rises at %g and sets at %g o'clock, as the stars come and go", g_starsTune[0], g_starsTune[3]);
	else Log("sky: the moon's hours are the game's again%s", want ? " (starsFrom and starsGone leave no night for it)" : "");
}

// How far the client shows the things standing in its world ([world] objects = 1). Its doodads - the
// rocks, bushes, fences, crates and other models placed on the terrain - it sorts by size and fades
// out by distance alone, whatever the render distance says (0x683F80, the only reader of the numbers
// from 0x810188 to 0x8101A8): up to half a yard of radius they are gone at 50 yards (fading over the
// last 10), up to 2.5 yards at 125 (over 25), up to 7 yards at 200 (over 50); only what is larger stays
// as far as its terrain is drawn. The distance counts on the ground, less the radius. DistCull and
// SmallCull, the console variables that sound like this, are stored by their handlers (0x688B70,
// 0x688B10) and read by nothing in this build.
// With objects on, the proxy multiplies the three distances and the three fade lengths by
// [world] objectsReach while it runs, and puts the game's back when it stops.
static const float OBJ_GAME[6] = { 10.0f, 25.0f, 50.0f, 50.0f, 125.0f, 200.0f };   // from 0x810194: the three fade lengths, then the three distances
static float g_objFactor = 1.0f;     // by what they are multiplied now
static bool ObjectsKnown() {
	static int known = -1;
	if (known < 0) {
		static const unsigned char HEAD[18] = { 0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x10, 0xD9, 0x05, 0xA0, 0x01, 0x81, 0x00, 0xD8, 0x25, 0x94, 0x01, 0x81, 0x00 };
		MEMORY_BASIC_INFORMATION code = {}, data = {};
		bool ok = HorizonVar() != nullptr
			&& VirtualQuery((void*)0x683F80, &code, sizeof code) && code.State == MEM_COMMIT && !(code.Protect & (PAGE_NOACCESS | PAGE_GUARD))
			&& memcmp((void*)0x683F80, HEAD, sizeof HEAD) == 0
			&& VirtualQuery((void*)0x810194, &data, sizeof data) && data.State == MEM_COMMIT && !(data.Protect & (PAGE_NOACCESS | PAGE_GUARD));
		for (int i = 0; ok && i < 6; i++) ok = ((const float*)0x810194)[i] == OBJ_GAME[i];
		known = ok ? 1 : 0;
		Log("world: the distances at which the client drops its objects %s", known ? "are where build 5875 keeps them" : "were not found (another exe): [world] objects does nothing");
	}
	return known > 0;
}
static unsigned g_objShort;          // per radius class (bit 0: up to 0.5 yards, 1: 2.5, 2: 7) whether its fade length is the game's right now
static int g_objState = -1;          // [test] reachCycle: which of the three is in place (see ObjectTimes)
static unsigned ImpShortMask();      // [impostor] shortFade: the classes with pictures under their fading models
static bool ImpVs20();               // [test] impVs20: a window without pictures, with reach 20
static void ObjectsReach() {
	float factor = 1.0f;
	// [test] shortFade: every class; [impostor] shortFade (decision 10 A): the classes with pictures under them
	unsigned shortFade = g_testShortFade ? 7u : ImpShortMask();
	if (g_objects && !g_paused) factor = g_objectsReach < 0.25f ? 0.25f : g_objectsReach > 20.0f ? 20.0f : g_objectsReach;
	if (g_objects && !g_paused && ImpVs20()) { factor = 20.0f; shortFade = 0; }
	// [test] reachFlip = N: 20 in every other window of N seconds of the clock (even windows), so that one
	// run holds both in the same pose of the camera; the screenshots' names tell the second
	SYSTEMTIME now = {};
	if (g_testReachFlip > 0 && g_objects && !g_paused) { GetLocalTime(&now); if ((now.wSecond / g_testReachFlip) % 2 == 0) factor = 20.0f; }
	// [test] reachCycle = N: three states in turn, N seconds each by the clock - the file's reach, the same
	// with the game's fade lengths, and 20 - with the frame time summed up for each (one run, the same tour)
	if (g_testReachCycle > 0 && g_objects && !g_paused) {
		GetLocalTime(&now);
		g_objState = ((now.wMinute * 60 + now.wSecond) / g_testReachCycle) % 3;
		shortFade = g_objState == 1 ? 7u : 0u;
		if (g_objState == 2) factor = 20.0f;
	} else g_objState = -1;
	if ((factor == g_objFactor && shortFade == g_objShort) || !ObjectsKnown()) return;
	if (g_testReachFlip > 0 || g_testReachCycle > 0) Log("world: reach %g%s from %02d:%02d:%02d.%03d (frame %ld)", factor, shortFade == 7u ? " with the game's fade lengths" : "", now.wHour, now.wMinute, now.wSecond, now.wMilliseconds, g_frame);
	DWORD old = 0;
	if (!VirtualProtect((void*)0x810194, sizeof OBJ_GAME, PAGE_READWRITE, &old)) {
		static bool said;
		if (!said) { said = true; Log("world: the objects' distances cannot be written (error %lu)", GetLastError()); }
		return;
	}
	// short: the fade length stays the game's 10 / 25 / 50 yards (fewer doodads drawn one by one in the fading pass)
	for (int i = 0; i < 6; i++) ((float*)0x810194)[i] = OBJ_GAME[i] * (i < 3 && (shortFade >> i & 1u) ? 1.0f : factor);
	VirtualProtect((void*)0x810194, sizeof OBJ_GAME, old, &old);
	if (g_testReachCycle <= 0)
		Log("world: objects up to 0.5 / 2.5 / 7 yards of radius stay in sight to %.0f / %.0f / %.0f yards (the game's 50 / 125 / 200 times %g), fading over the last %.0f / %.0f / %.0f%s",
			50.0f * factor, 125.0f * factor, 200.0f * factor, factor, ((float*)0x810194)[0], ((float*)0x810194)[1], ((float*)0x810194)[2],
			shortFade && !g_testShortFade ? " (decision 10 A: the game's fade length where pictures lie under the fading models)" : "");
	g_objFactor = factor; g_objShort = shortFade;
}
// [test] reachCycle: each frame's time to the state it was drawn in, frames with the world only (called
// right after g_frame++ in Present). Every 1800 frames the means of that stretch, then of all so far.
// The first frame after a change goes to nobody (the client may still hold the old lists).
static void ObjectTimes(double ms) {
	static double sum[3], all[3]; static long n[3], alln[3], told; static int last = -1;
	if (g_objState < 0) return;
	if (g_objState == last && ms > 0.0 && ms < 1000.0 && g_fr.worldFrame == g_frame - 1) { sum[g_objState] += ms; n[g_objState]++; }
	last = g_objState;
	if (g_frame - told >= 1800 && n[0] + n[1] + n[2] > 0) {
		told = g_frame;
		for (int i = 0; i < 3; i++) { all[i] += sum[i]; alln[i] += n[i]; }
		Log("objects' cost, last stretch: reach %g as the file says %.2f ms a frame (%ld frames) | with the game's fade lengths %.2f ms (%ld) | reach 20 %.2f ms (%ld); all so far: %.2f / %.2f / %.2f ms",
			g_objectsReach, n[0] ? sum[0] / n[0] : 0.0, n[0], n[1] ? sum[1] / n[1] : 0.0, n[1], n[2] ? sum[2] / n[2] : 0.0, n[2],
			alln[0] ? all[0] / alln[0] : 0.0, alln[1] ? all[1] / alln[1] : 0.0, alln[2] ? all[2] / alln[2] : 0.0);
		for (int i = 0; i < 3; i++) { sum[i] = 0.0; n[i] = 0; }
	}
}

// ---- research for the impostors, phase 0 ([test] doodads = N): the client's list of the doodads it is about to draw ----
// Every N frames (six times at most) the proxy walks the list 0x683F80 fades from - head 0xC7CAEC, each
// node's link at + [0xC7CAE4] with its next at + 4, the end at 0 or an odd pointer - during every draw
// into the world, keeps the fullest list it saw, and writes it next to the log as
// cmproxy_doodads_<frame>.txt: per doodad its place (+0x5C), radius (+0x68), depth less radius (+0x78),
// model (+0x88), flags (+0x90), the scale out of its matrix (+0xCC) and the share a the client gives it
// by the rule read out of 0x683F80 (see the impostor design notes). On top: at which draws of the frame the
// list held how many.
struct DoodadSeen { float x, y, z, r, depth, scale; unsigned model, flags; };
static const int DD_MOST = 30000;
static DoodadSeen* g_ddNow; static DoodadSeen* g_ddKeep;
static int g_ddKeepN, g_ddDrawAt, g_ddDumps, g_ddLastN, g_ddHistN;
static int g_ddHist[64][3];        // draw in the frame, its kind (0 terrain, 1 building, 2 model, 3 other), doodads in the list
static long g_ddChecked = -1, g_ddDumpFrame = -1;
static int DoodadWalk(DoodadSeen* out, int most) {
	int n = 0;
	__try {
		const unsigned link = *(const unsigned*)0xC7CAE4;
		if (link == 0 || link > 0x1000) return -1;
		UINT_PTR node = *(const UINT_PTR*)0xC7CAEC;
		while (node && !(node & 1) && n < most) {
			DoodadSeen& s = out[n++];
			const float* p = (const float*)(node + 0x5C);
			const float* m = (const float*)(node + 0xCC);
			s.x = p[0]; s.y = p[1]; s.z = p[2];
			s.r = *(const float*)(node + 0x68); s.depth = *(const float*)(node + 0x78);
			s.model = *(const unsigned*)(node + 0x88); s.flags = *(const unsigned*)(node + 0x90);
			s.scale = sqrtf(m[0] * m[0] + m[1] * m[1] + m[2] * m[2]);
			node = *(const UINT_PTR*)(node + link + 4);
		}
	} __except (EXCEPTION_EXECUTE_HANDLER) { return -2; }
	return n;
}
static void DoodadWrite() {
	char path[MAX_PATH];
	snprintf(path, sizeof path, "%scmproxy_doodads_%ld.txt", g_dir, g_ddDumpFrame);
	FILE* f = fopen(path, "w");
	if (!f) return;
	float cam[3] = { 0, 0, 0 }, D[3] = { 0, 0, 0 }, L[3] = { 0, 0, 0 }, clip = 0;
	__try {
		for (int i = 0; i < 3; i++) { cam[i] = ((const float*)0xC7CF20)[i]; L[i] = ((const float*)0x810194)[i]; D[i] = ((const float*)0x8101A0)[i]; }
		clip = *(const float*)0xC7B498;
	} __except (EXCEPTION_EXECUTE_HANDLER) {}
	fprintf(f, "# frame %ld: camera %.2f %.2f %.2f, render distance %.1f, objects factor %g; distances %.1f %.1f %.1f, fade lengths %.1f %.1f %.1f\n",
		g_ddDumpFrame, cam[0], cam[1], cam[2], clip, g_objFactor, D[0], D[1], D[2], L[0], L[1], L[2]);
	fprintf(f, "# the fullest list: %d doodads, at draw %d of the frame. At each change (draw, kind 0 terrain 1 building 2 model 3 other, doodads):", g_ddKeepN, g_ddDrawAt);
	for (int i = 0; i < g_ddHistN; i++) fprintf(f, " %d/%d/%d", g_ddHist[i][0], g_ddHist[i][1], g_ddHist[i][2]);
	fprintf(f, "\n# x y z radius scale depth-radius model flags class a (class 0..2 by radius 0.5 / 2.5 / 7, 3 larger: never faded)\n");
	int fading = 0, gone = 0;
	for (int i = 0; i < g_ddKeepN; i++) {
		const DoodadSeen& s = g_ddKeep[i];
		const float dx = s.x - cam[0], dy = s.y - cam[1], dist = sqrtf(dx * dx + dy * dy) - s.r;
		const int k = s.r <= 0.5f ? 0 : s.r <= 2.5f ? 1 : s.r <= 7.0f ? 2 : 3;
		float a = 1.0f;
		if (k < 3 && L[k] > 0.0f) {
			const float edge = k == 2 && clip < D[k] ? clip : D[k];
			a = 1.0f - (dist - (edge - L[k])) / L[k];
			if (a > 1.0f) a = 1.0f;
		}
		if (a < 1.0f && a > 0.0f) fading++; else if (a <= 0.0f) gone++;
		fprintf(f, "%.2f %.2f %.2f %.3f %.3f %.1f %08x %08x %d %.3f\n", s.x, s.y, s.z, s.r, s.scale, s.depth, s.model, s.flags, k, a);
	}
	fclose(f);
	g_ddDumps++;
	Log("doodads: frame %ld - %d in the client's list (fullest at draw %d), %d of them fading, %d gone by the rule -> %s", g_ddDumpFrame, g_ddKeepN, g_ddDrawAt, fading, gone, path);
}
// In every draw into the world (see H_DrawIndexedPrimitive).
static void DoodadNote() {
	if (!g_testDoodads) return;
	if (g_ddChecked != g_frame) {
		g_ddChecked = g_frame;
		if (g_ddDumpFrame >= 0) { DoodadWrite(); g_ddDumpFrame = -1; }
		if (g_ddDumps < 6 && g_frame % g_testDoodads == 0 && g_fr.worldFrame >= g_frame - 1 && ObjectsKnown()) {
			if (!g_ddNow) { g_ddNow = new DoodadSeen[DD_MOST]; g_ddKeep = new DoodadSeen[DD_MOST]; }
			g_ddDumpFrame = g_frame; g_ddKeepN = 0; g_ddDrawAt = -1; g_ddLastN = -1; g_ddHistN = 0;
		}
	}
	if (g_ddDumpFrame != g_frame || S.vp.MinZ != 0.0f || S.vp.MaxZ < 0.93f || S.vp.MaxZ > 0.95f) return;
	const int n = DoodadWalk(g_ddNow, DD_MOST);
	if (n != g_ddLastN && g_ddHistN < 64) {
		const int kind = S.vs ? 2 : S.stride0 == 24 ? 0 : (S.stride0 == 32 || S.stride0 == 36) ? 1 : 3;
		g_ddHist[g_ddHistN][0] = g_drawInFrame; g_ddHist[g_ddHistN][1] = kind; g_ddHist[g_ddHistN][2] = n; g_ddHistN++;
		g_ddLastN = n;
	}
	if (n > g_ddKeepN) { memcpy(g_ddKeep, g_ddNow, n * sizeof *g_ddNow); g_ddKeepN = n; g_ddDrawAt = g_drawInFrame; }
}

// ---- research for the impostors, phase 0 ([test] impProbe = 1): what DXVK does with what impostors need ----
// Once a frame, right before the client's first model, 4096 squares turned to the camera on rings 300 to
// 440 yards round the place where the camera stood at the first draw, in ONE draw: the corners as 16-bit
// floats from stream 0, each square's place and size from stream 1 once per square (instancing,
// SetStreamSourceFreq), the depth written by the pixel shader (oDepth). The magenta half writes it in the
// viewport's range (MinZ + z * (MaxZ - MinZ)), the cyan half z as the projection gives it: which of the two
// meets the land at the same distance says how DXVK takes oDepth. Every call's result is logged once.
static IDirect3DVertexShader9* g_ipVS; static IDirect3DPixelShader9* g_ipPS; static IDirect3DVertexDeclaration9* g_ipDecl;
static IDirect3DVertexBuffer9* g_ipCorners; static IDirect3DVertexBuffer9* g_ipInst; static IDirect3DIndexBuffer9* g_ipIdx;
static bool g_ipBroken, g_ipFilled; static long g_ipFrame = -1, g_ipDraws;
static const int IP_N = 4096;
static void ImpProbeRelease() {
	if (g_ipVS) { g_ipVS->Release(); g_ipVS = nullptr; }
	if (g_ipPS) { g_ipPS->Release(); g_ipPS = nullptr; }
	if (g_ipDecl) { g_ipDecl->Release(); g_ipDecl = nullptr; }
	if (g_ipCorners) { g_ipCorners->Release(); g_ipCorners = nullptr; }
	if (g_ipInst) { g_ipInst->Release(); g_ipInst = nullptr; }
	if (g_ipIdx) { g_ipIdx->Release(); g_ipIdx = nullptr; }
	g_ipFilled = false;
}
static bool ImpProbeInit(IDirect3DDevice9* d) {
	if (g_ipBroken) return false;
	if (g_ipVS && g_ipPS && g_ipDecl && g_ipCorners && g_ipInst && g_ipIdx) return true;
	size_t n = 0;
	DWORD* vs = (DWORD*)LoadFile("cmproxy_imp_probe_vs.bin", &n);
	DWORD* ps = (DWORD*)LoadFile("cmproxy_imp_probe_ps.bin", &n);
	HRESULT h[6] = { E_FAIL, E_FAIL, E_FAIL, E_FAIL, E_FAIL, E_FAIL };
	if (vs && ps) {
		h[0] = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const DWORD*, IDirect3DVertexShader9**)>(DEV_CreateVertexShader)(d, vs, &g_ipVS);
		h[1] = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const DWORD*, IDirect3DPixelShader9**)>(DEV_CreatePixelShader)(d, ps, &g_ipPS);
	}
	free(vs); free(ps);
	const D3DVERTEXELEMENT9 el[4] = {
		{ 0, 0, D3DDECLTYPE_FLOAT16_2, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 0 },    // the corner, -1 or 1 twice
		{ 1, 0, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 1 },      // the square: place in the world, half its width
		{ 1, 16, D3DDECLTYPE_D3DCOLOR, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_COLOR, 0 },      // its colour; alpha 1 = the viewport's range
		D3DDECL_END() };
	h[2] = d->CreateVertexDeclaration(el, &g_ipDecl);
	h[3] = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, DWORD, DWORD, D3DPOOL, IDirect3DVertexBuffer9**, HANDLE*)>(DEV_CreateVertexBuffer)(d, 4 * 4, D3DUSAGE_WRITEONLY, 0, D3DPOOL_MANAGED, &g_ipCorners, nullptr);
	h[4] = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, DWORD, DWORD, D3DPOOL, IDirect3DVertexBuffer9**, HANDLE*)>(DEV_CreateVertexBuffer)(d, IP_N * 20, D3DUSAGE_WRITEONLY, 0, D3DPOOL_MANAGED, &g_ipInst, nullptr);
	h[5] = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, DWORD, D3DFORMAT, D3DPOOL, IDirect3DIndexBuffer9**, HANDLE*)>(DEV_CreateIndexBuffer)(d, 6 * 2, D3DUSAGE_WRITEONLY, D3DFMT_INDEX16, D3DPOOL_MANAGED, &g_ipIdx, nullptr);
	Log("impostor probe: vertex shader %#lx, pixel shader %#lx, declaration with 16-bit corners %#lx, corners %#lx, squares %#lx, indices %#lx", h[0], h[1], h[2], h[3], h[4], h[5]);
	for (int i = 0; i < 6; i++) if (FAILED(h[i])) { ImpProbeRelease(); g_ipBroken = true; return false; }
	void* p = nullptr;
	if (SUCCEEDED(g_ipCorners->Lock(0, 0, &p, 0)) && p) {
		static const unsigned short C[8] = { 0xBC00, 0xBC00, 0x3C00, 0xBC00, 0xBC00, 0x3C00, 0x3C00, 0x3C00 };   // (-1,-1) (1,-1) (-1,1) (1,1) as halfs
		memcpy(p, C, sizeof C); g_ipCorners->Unlock();
	}
	if (SUCCEEDED(g_ipIdx->Lock(0, 0, &p, 0)) && p) {
		static const unsigned short I[6] = { 0, 1, 2, 2, 1, 3 };
		memcpy(p, I, sizeof I); g_ipIdx->Unlock();
	}
	return true;
}
// Before the client's first model draw of a frame (see H_DrawIndexedPrimitive).
static void ImpProbe(IDirect3DDevice9* d) {
	if (!g_testImpProbe || g_ipFrame == g_frame || g_paused || !S.vs || S.vp.MinZ != 0.0f || S.vp.MaxZ < 0.93f || S.vp.MaxZ > 0.95f) return;
	if (g_fr.worldFrame != g_frame || g_fr.farFrame < g_frame - 1) return;
	g_ipFrame = g_frame;
	if (!ImpProbeInit(d)) return;
	if (!g_ipFilled) {
		struct Sq { float x, y, z, r; DWORD colour; };
		Sq* q = nullptr;
		if (FAILED(g_ipInst->Lock(0, 0, (void**)&q, 0)) || !q) return;
		for (int i = 0; i < IP_N; i++) {
			const float a = (i / 8) * (6.2831853f / (IP_N / 8)), r = 300.0f + 20.0f * (i % 8);
			q[i].x = g_fr.cam[0] + cosf(a) * r; q[i].y = g_fr.cam[1] + sinf(a) * r; q[i].z = g_fr.cam[2] - 40.0f + 10.0f * (i % 4);
			q[i].r = 5.0f; q[i].colour = (i & 1) ? 0x0000FFFFu : 0xFFFF00FFu;
		}
		g_ipInst->Unlock();
		g_ipFilled = true;
		Log("impostor probe: %d squares round %.1f %.1f %.1f, 300 to 440 yards out", IP_N, g_fr.cam[0], g_fr.cam[1], g_fr.cam[2]);
	}
	D3DMATRIX vp; MatMul(g_fr.view, g_fr.proj, vp);
	// the client draws the world around the camera: its view matrix has no translation (the terrain's world
	// matrices hold the chunk's place less the camera's), so the squares go in less the camera's place
	float c[7][4] = {
		{ vp._11, vp._21, vp._31, vp._41 }, { vp._12, vp._22, vp._32, vp._42 }, { vp._13, vp._23, vp._33, vp._43 }, { vp._14, vp._24, vp._34, vp._44 },   // world -> clip, by columns
		{ g_fr.view._11, g_fr.view._21, g_fr.view._31, 0 },     // the camera's right in the world
		{ g_fr.view._12, g_fr.view._22, g_fr.view._32, 0 },     // and its up
		{ g_fr.cam[0], g_fr.cam[1], g_fr.cam[2], 0 } };
	const float depth[4] = { S.vp.MinZ, S.vp.MaxZ - S.vp.MinZ, 0, 0 };
	static const D3DRENDERSTATETYPE STATES[] = { D3DRS_ZENABLE, D3DRS_ZWRITEENABLE, D3DRS_ZFUNC, D3DRS_ALPHABLENDENABLE, D3DRS_ALPHATESTENABLE, D3DRS_FOGENABLE,
		D3DRS_CULLMODE, D3DRS_COLORWRITEENABLE, D3DRS_STENCILENABLE, D3DRS_SCISSORTESTENABLE, D3DRS_FILLMODE, D3DRS_SRGBWRITEENABLE };
	static const DWORD OURS[] = { D3DZB_TRUE, TRUE, D3DCMP_LESSEQUAL, FALSE, FALSE, FALSE, D3DCULL_NONE, 0xF, FALSE, FALSE, D3DFILL_SOLID, FALSE };
	const int NS = sizeof STATES / sizeof STATES[0];
	DWORD kept[sizeof STATES / sizeof STATES[0]];
	for (int i = 0; i < NS; i++) { if (FAILED(d->GetRenderState(STATES[i], &kept[i]))) kept[i] = S.rs[STATES[i]]; O_SetRenderState(d, STATES[i], OURS[i]); }
	float psKept[4];
	if (FAILED(d->GetPixelShaderConstantF(120, psKept, 1))) memset(psKept, 0, sizeof psKept);
	VsBorrow(d);
	O_SetVSConst(d, VS_BORROWED_FROM, &c[0][0], 7);
	O_SetPSConst(d, 120, depth, 1);
	O_SetVertexShader(d, g_ipVS); O_SetPixelShader(d, g_ipPS);
	DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, IDirect3DVertexDeclaration9*)>(DEV_SetVertexDeclaration)(d, g_ipDecl);
	auto stream = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, IDirect3DVertexBuffer9*, UINT, UINT)>(DEV_SetStreamSource);
	HRESULT h[5];
	h[0] = stream(d, 0, g_ipCorners, 0, 4);
	h[1] = stream(d, 1, g_ipInst, 0, 20);
	h[2] = d->SetStreamSourceFreq(0, D3DSTREAMSOURCE_INDEXEDDATA | IP_N);
	h[3] = d->SetStreamSourceFreq(1, D3DSTREAMSOURCE_INSTANCEDATA | 1u);
	DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, IDirect3DIndexBuffer9*)>(DEV_SetIndices)(d, g_ipIdx);
	h[4] = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DPRIMITIVETYPE, INT, UINT, UINT, UINT, UINT)>(DEV_DrawIndexedPrimitive)(d, D3DPT_TRIANGLELIST, 0, 0, 4, 0, 2);
	g_ipDraws++;
	// back to what the client had
	d->SetStreamSourceFreq(0, 1); d->SetStreamSourceFreq(1, 1);
	stream(d, 1, nullptr, 0, 0);
	stream(d, 0, S.vb0, S.offset0, S.stride0);
	DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, IDirect3DIndexBuffer9*)>(DEV_SetIndices)(d, S.ib);
	if (S.decl) DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, IDirect3DVertexDeclaration9*)>(DEV_SetVertexDeclaration)(d, S.decl);
	else DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, DWORD)>(DEV_SetFVF)(d, S.fvf);
	O_SetVertexShader(d, S.vs); O_SetPixelShader(d, S.ps);
	O_SetPSConst(d, 120, psKept, 1);
	VsGiveBack(d);
	for (int i = 0; i < NS; i++) O_SetRenderState(d, STATES[i], kept[i]);
	static bool said;
	if (!said) { said = true; Log("impostor probe: first draw in frame %ld - streams %#lx %#lx, instancing %#lx %#lx, draw %#lx; viewport depth %.3f..%.3f", g_frame, h[0], h[1], h[2], h[3], h[4], S.vp.MinZ, S.vp.MaxZ); }
}

// ---- impostors, phase 1: where every model and building stands, and a box in its place ([impostor]) ----
// The plan is in the impostor design notes: far off, and where the client fades its small models out, a flat
// picture of each model stands in for it. Phase 1 lays the ground without pictures:
//   - the placements: cmproxy_imp_<map>.bin next to this DLL (tools\impplace.py: every model of more than half
//     a yard of radius and every building in the continent's tiles; per entry the middle of the model's box -
//     where the client measures from too -, its turn and its scale; about 200,000 entries, 3.5 MB a continent).
//     Read when the camera first is on that map, kept in memory while it stays there.
//   - the list round the camera: a thread of the proxy's own takes from the file what stands within [impostor]
//     reach (plus IMP_MARGIN), every time the camera has gone IMP_MOVE yards from where the last list was made,
//     the map has changed or a setting. The list goes into a vertex buffer of the graphics card, default pool
//     (nothing of it stays in the game's address space; a Reset takes it away and the thread makes it again).
//   - the decision what to draw is the vertex shader's (imp_vs.hlsl), box by box, with the client's own rule:
//     a model of up to 7 yards of radius is faded out by its distance on the ground less its radius (0x683F80,
//     the three fade lengths and distances at 0x810194, multiplied by [world] objectsReach while that is on);
//     nothing is drawn behind the end of the client's world (its projection's far plane, or the depth its 32
//     drawing slices reach if that is nearer). Smaller than 1.5 pixels across: left out.
//   - [impostor] test = 1: a box where an impostor would stand, one colour per zone - ORANGE where the client has
//     faded the model out, YELLOW where it is fading it (zone A), BLUE (models) and VIOLET (buildings) behind the
//     end of its world, on the far land (zone B, drawn with the far terrain's projection and in its depth range).
//     test = 2 adds GREY boxes round what the client still draws itself: they show that the boxes sit on the
//     real trees and houses.
// Drawn once a frame right before the client's first model (land, buildings and far land are in the picture
// then), two instanced draws (the world's range, the far range) with all boxes of the list each.
enum { IMP_MAPS = 2 };
static const float IMP_MOVE = 200.0f;      // the list is made anew when the camera has gone this far from where it was made ...
static const float IMP_MARGIN = 250.0f;    // ... and it holds what stands within reach + this
static const float IMP_LIFT = 10.0f;       // a far picture moves onto the .wdl's surface by at most this (see ImpList) ...
static const float IMP_LIFT_BLD = 4.0f;    // ... a building's by at most this
static bool g_impBroken;                   // the shaders or the buffers could not be made
// what the thread works with
struct ImpModel { float box[6]; float radius; unsigned name; unsigned char kind, sort; unsigned short set; unsigned uses; float spare[2]; };
struct ImpTile { unsigned first, count; float low, step; };
// One placement in the list, stream 1 of the draws (96 bytes).
struct ImpInst {
	float c[3], r;               // the middle less the list's origin; the client's radius (negative: a building)
	float h[3], dz;              // half its box (scaled); how far it is lifted onto the far land's surface (yards, see WdlHeightAt)
	float a[3], s;               // ry + 180, rx, rz (radians); its scale
	short ring[3][4];            // per ring of views x, y, w, h of its cells on its colour page (texels; w = 0: no picture)
	unsigned short half[8];      // 16-bit floats: rings 0, 1, 2 half width and half height (yards at scale 1), the coverage factor, the page
	unsigned short deep[4];      // 16-bit floats: rings 0, 1, 2 half depth (yards at scale 1: the depth page's -1..1), spare
};
static_assert(sizeof(ImpInst) == 96, "the declarations count on 96 bytes");
// A model's record in the atlas file (tools\impostor\bake\impbake.py, 'CMIA' version 1), in the placement file's order.
struct ImpAtlasRec { unsigned flags, why; unsigned short ring[3][5]; unsigned short spare; float size[3][3]; float factor; float spare2[6]; };
static_assert(sizeof(ImpAtlasRec) == 104, "the atlas file's model record");
enum { IMP_PAGES = 64, IMP_NO_PAGE = 0xFFFF };
// a 32-bit float as a 16-bit one (D3DDECLTYPE_FLOAT16), rounded; too small = 0, too large = the largest
static unsigned short Half(float v) {
	unsigned x; memcpy(&x, &v, 4);
	const unsigned sign = (x >> 16) & 0x8000u, m = x & 0x7FFFFFu;
	const int e = (int)((x >> 23) & 0xFF) - 127 + 15;
	if (e <= 0) return (unsigned short)sign;
	if (e >= 31) return (unsigned short)(sign | 0x7BFFu);
	unsigned h = sign | ((unsigned)e << 10) | (m >> 13);
	if (m & 0x1000u) h++;
	return (unsigned short)h;
}
// The HD tiles' rectangle per continent (tools\hdtiles.py, HdGet; tx from world y, ty from world x, both ends
// inclusive), -1 = none. The impostors' thread reads it too: on the HD tiles the .adt's own ground is drawn, so
// what stands there keeps its own height and is not lifted onto the .wdl's surface.
static volatile int g_hdRect[2][4] = { { -1, -1, -1, -1 }, { -1, -1, -1, -1 } };
// The same for the HD far land (HfPrepare, 2026-10-16; the Blackrock session: else pictures float or sink by up to 10 yards
// against its surface): the square of tiles round the camera drawn at the .adt's heights this frame, -1 = none.
static volatile int g_hfRectW[2][4] = { { -1, -1, -1, -1 }, { -1, -1, -1, -1 } };
// hf: the HD far land's square the list was asked with (ImpAsk.hf, the impostor session's proposal, 2026-10-16): every
// list fits one square, and a new square asks for a new list (ImpAskMaybe) - read from g_hfRectW in the middle of
// making a list, half of it could follow the old square and half the new.
static bool HdCovers(int map, float x, float y, const int* hf) {
	if (map < 0 || map > 1) return false;
	const float tx = (17066.6667f - y) / 533.33333f, ty = (17066.6667f - x) / 533.33333f;
	if (g_farHd && g_hdRect[map][0] >= 0
		&& tx >= (float)g_hdRect[map][0] && tx < (float)(g_hdRect[map][2] + 1) && ty >= (float)g_hdRect[map][1] && ty < (float)(g_hdRect[map][3] + 1)) return true;
	return hf && hf[0] >= 0 && tx >= (float)hf[0] && tx < (float)(hf[2] + 1) && ty >= (float)hf[1] && ty < (float)(hf[3] + 1);
}
// The height of the far land (the client's .wdl, see HillHeights for the table) at world x, y, on the mesh the
// client draws: a cell of the 17 x 17 corners is four triangles round its middle (the 16 x 16 heights after them).
// The thread reads it while the client holds the map; an access that fails gives false.
static float ImpTri(float u, float v, float u1, float v1, float h1, float u2, float v2, float h2, float u3, float v3, float h3) {
	const float det = (v2 - v3) * (u1 - u3) + (u3 - u2) * (v1 - v3);
	if (fabsf(det) < 1e-9f) return (h1 + h2 + h3) / 3.0f;
	const float l1 = ((v2 - v3) * (u - u3) + (u3 - u2) * (v - v3)) / det, l2 = ((v3 - v1) * (u - u3) + (u1 - u3) * (v - v3)) / det;
	return l1 * h1 + l2 * h2 + (1.0f - l1 - l2) * h3;
}
static bool WdlHeightAt(float x, float y, float* out) {
	const float ORIGIN = 17066.6667f, T = 533.33333f;
	const float fa = (ORIGIN - x) / T, fb = (ORIGIN - y) / T;
	const int A = (int)floorf(fa), B = (int)floorf(fb);
	if (A < 0 || A > 63 || B < 0 || B > 63) return false;
	__try {
		const UINT_PTR t = ((const UINT_PTR*)0xC92078)[A * 64 + B];
		if (!t) return false;
		const float* hg = (const float*)(t + 0x3C);
		const float r = (fa - A) * 16.0f, c = (fb - B) * 16.0f;
		const int i = r >= 15.0f ? 15 : (int)r, j = c >= 15.0f ? 15 : (int)c;
		const float u = r - i, v = c - j, du = u - 0.5f, dv = v - 0.5f;
		const float h00 = hg[i * 17 + j], h01 = hg[i * 17 + j + 1], h10 = hg[(i + 1) * 17 + j], h11 = hg[(i + 1) * 17 + j + 1], hc = hg[289 + i * 16 + j];
		float h;
		if (fabsf(du) >= fabsf(dv)) h = du < 0.0f ? ImpTri(u, v, 0, 0, h00, 0, 1, h01, 0.5f, 0.5f, hc) : ImpTri(u, v, 1, 0, h10, 1, 1, h11, 0.5f, 0.5f, hc);
		else h = dv < 0.0f ? ImpTri(u, v, 0, 0, h00, 1, 0, h10, 0.5f, 0.5f, hc) : ImpTri(u, v, 0, 1, h01, 1, 1, h11, 0.5f, 0.5f, hc);
		if (!(h > -5000.0f && h < 5000.0f)) return false;
		*out = h;
		return true;
	} __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
}
struct ImpAsk { int map; float x, y, reach, minSize; int most; long serial; int hf[4]; int meshes; };   // hf: the HD far land's square when asked (g_hfRectW; -1 none); meshes: [impostor] meshes
struct ImpMeshInst;
static CRITICAL_SECTION g_impCs;
static HANDLE g_impWake, g_impThread;
static ImpAsk g_impAsk;                    // under g_impCs: what the thread is to make next
static bool g_impAsked;                    // ... and that there is something
static ImpInst* g_impDone;                 // under g_impCs: the list the thread has made, for the device to take
static int g_impDoneN, g_impDoneMap; static float g_impDoneAt[2]; static long g_impDoneSerial = -1;
static int g_impDoneRange[IMP_PAGES][2];   // under g_impCs: per atlas page the first entry of the list and how many (the list is sorted by page)
static ImpMeshInst* g_impDoneMesh; static int g_impDoneMeshN;   // under g_impCs: the buildings of that list drawn as far meshes (see ImpMeshes)
static char g_impNotes[8][320]; static int g_impNoteN;     // under g_impCs: the thread's lines for the log (written by the device's thread)
static unsigned g_impFileEntries[IMP_MAPS];                // for the list on the screen: entries in the file of each map (0 = not read or none)
static bool g_impFileMissing[IMP_MAPS];
// what the device works with
static IDirect3DVertexShader9* g_impVS; static IDirect3DPixelShader9* g_impPS; static IDirect3DVertexDeclaration9* g_impDecl;
static IDirect3DVertexBuffer9* g_impCorners; static IDirect3DIndexBuffer9* g_impIdx;
static IDirect3DVertexBuffer9* g_impInst; static UINT g_impCap;         // the list in the graphics card (default pool) and how many it can hold
static int g_impN, g_impMap = -1; static float g_impAt[2];               // what it holds: how many, of which map, made round where (the origin of the middles)
static ImpMeshInst* g_impMesh; static int g_impMeshN;                   // ... and the buildings drawn as far meshes (in memory, ImpMeshes)
static int g_impRange[IMP_PAGES][2];                                    // ... and per atlas page which of them
static long g_impSerial, g_impUp = -1;                                   // the serial of the last ask, of the list in the card
static float g_impAskAt[2]; static int g_impAskMap = -1; static float g_impAskReach, g_impAskMin; static int g_impAskMost; static long g_impAskFrame = -100;
static bool g_impAgain;                    // ask anew at once (after a Reset)
static long g_impFrame = -1, g_impDraws, g_impPasses;
static int g_impState = -1;                // [test] impCycle: 0 boxes drawn, 1 not (see ImpTimes)
static void ImpNote(const char* fmt, ...) {                 // the thread's way into the log
	char line[320];
	va_list a; va_start(a, fmt); vsnprintf(line, sizeof line, fmt, a); va_end(a);
	EnterCriticalSection(&g_impCs);
	if (g_impNoteN < 8) strcpy(g_impNotes[g_impNoteN++], line);
	LeaveCriticalSection(&g_impCs);
}
static void ImpNotesOut() {
	char lines[8][320]; int n = 0;
	EnterCriticalSection(&g_impCs);
	n = g_impNoteN; memcpy(lines, g_impNotes, sizeof lines); g_impNoteN = 0;
	LeaveCriticalSection(&g_impCs);
	for (int i = 0; i < n; i++) Log("%s", lines[i]);
}
// The file of a map, checked as far as the list needs it; false = none, or not one this proxy can read.
struct ImpFile { unsigned char* data; size_t size; int map; const ImpModel* models; unsigned nModels; const ImpTile* tiles; const unsigned short* ent; unsigned nEnt; float tile, step;
	ImpAtlasRec* atlas; unsigned nAtlas;
	unsigned short* meshOf; };          // per model the far mesh it has (cmproxy_farmesh_<map>.bin), 0xFFFF none (see ImpMeshes)
// A building drawn as its far mesh: its placement point less the list's origin, its turn and scale, which mesh.
struct ImpMeshInst { float o[3]; float a[3]; float s; int slot; };
// The turn of a model as the client stands it: Rz(a0) . Ry(a1) . Rx(a2), a = ry + 180, rx, rz (radians).
static void ImpTurn(const float a[3], float R[3][3]) {
	const float sz = sinf(a[0]), cz = cosf(a[0]), sy = sinf(a[1]), cy = cosf(a[1]), sx = sinf(a[2]), cx = cosf(a[2]);
	R[0][0] = cz * cy; R[0][1] = cz * sy * sx - sz * cx; R[0][2] = cz * sy * cx + sz * sx;
	R[1][0] = sz * cy; R[1][1] = sz * sy * sx + cz * cx; R[1][2] = sz * sy * cx - cz * sx;
	R[2][0] = -sy;     R[2][1] = cy * sx;                R[2][2] = cy * cx;
}
// A map's atlas lies in parts of at most 60 MiB (the launcher takes no file over 64 MiB - launcher\src\main\modules\
// gfxCore.ts, parseGfxOffer), cmproxy_atlas_<map>_0.bin, _1.bin, ... as tools\proxy.py cuts them: byte ranges of
// the one file, read here as that file again. Without parts, a whole cmproxy_atlas_<map>.bin (as until 2026-10-16).
struct ImpAtlasFile {
	FILE* part[8]; long long size[8]; int n; char name[48];
	bool Open(int map) {
		n = 0;
		for (int k = 0; k < 8; k++) {
			char nm[48], path[MAX_PATH]; snprintf(nm, sizeof nm, "cmproxy_atlas_%d_%d.bin", map, k); snprintf(path, sizeof path, "%s%s", g_dir, nm);
			FILE* f = fopen(path, "rb");
			if (!f) break;
			if (!k) snprintf(name, sizeof name, "%s", nm);
			_fseeki64(f, 0, SEEK_END); size[n] = _ftelli64(f); part[n++] = f;
		}
		if (n) return true;
		char path[MAX_PATH]; snprintf(name, sizeof name, "cmproxy_atlas_%d.bin", map); snprintf(path, sizeof path, "%s%s", g_dir, name);
		FILE* f = fopen(path, "rb");
		if (!f) return false;
		_fseeki64(f, 0, SEEK_END); size[0] = _ftelli64(f); part[0] = f; n = 1;
		return true;
	}
	bool Read(long long at, void* to, size_t len) {
		BYTE* p = (BYTE*)to;
		for (int k = 0; k < n && len; k++) {
			if (at >= size[k]) { at -= size[k]; continue; }
			const size_t take = (size_t)(size[k] - at < (long long)len ? size[k] - at : (long long)len);
			if (_fseeki64(part[k], at, SEEK_SET) != 0 || fread(p, 1, take, part[k]) != take) return false;
			p += take; len -= take; at = 0;
		}
		return len == 0;
	}
	void Close() { for (int k = 0; k < n; k++) fclose(part[k]); n = 0; }
};
// The models' records out of the map's atlas (the pictures stay in the file; the device loads them page by page).
static void ImpLoadAtlas(int map, ImpFile* f) {
	ImpAtlasFile af;
	if (!af.Open(map)) { ImpNote("impostor: no cmproxy_atlas_%d_0.bin (nor cmproxy_atlas_%d.bin) - only the test boxes on map %d", map, map, map); return; }
	const char* name = af.name;
	DWORD h[16] = {};
	bool ok = af.Read(0, h, sizeof h) && memcmp(h, "CMIA", 4) == 0 && h[1] == 1 && (int)h[2] == map && h[3] == f->nModels && h[11] == sizeof(ImpAtlasRec) && h[4] <= IMP_PAGES;
	ImpAtlasRec* recs = ok ? (ImpAtlasRec*)malloc(sizeof(ImpAtlasRec) * h[3]) : nullptr;
	ok = ok && recs && af.Read(h[9], recs, sizeof(ImpAtlasRec) * h[3]);
	const int parts = af.n;
	af.Close();
	if (!ok) { free(recs); ImpNote("impostor: %s does not fit the placement file (CMIA version 1, %u models, at most %d pages) - only the test boxes", name, f->nModels, IMP_PAGES); return; }
	unsigned with = 0;
	for (unsigned i = 0; i < h[3]; i++) if (recs[i].flags == 1 && recs[i].ring[0][0] < h[4]) with++; else recs[i].flags = 2;
	f->atlas = recs; f->nAtlas = h[3];
	ImpNote("impostor: %s%s - %u of %u models with pictures on %u pages", name, parts > 1 ? " and its further parts" : "", with, h[3], h[4]);
}
static bool ImpLoad(int map, ImpFile* f) {
	char name[40]; snprintf(name, sizeof name, "cmproxy_imp_%d.bin", map);
	size_t n = 0;
	unsigned char* d = (unsigned char*)LoadFile(name, &n);
	if (!d) { ImpNote("impostor: no %s%s - nothing on map %d", g_dir, name, map); if (map >= 0 && map < IMP_MAPS) g_impFileMissing[map] = true; return false; }
	const DWORD* h = (const DWORD*)d;
	bool ok = n >= 64 && memcmp(d, "CMIP", 4) == 0 && h[1] == 1 && (int)h[2] == map;
	unsigned nm = ok ? h[3] : 0, ne = ok ? h[4] : 0, am = ok ? h[5] : 0, at = ok ? h[8] : 0, ae = ok ? h[9] : 0;
	ok = ok && nm > 0 && nm <= 16384 && (size_t)am + (size_t)nm * sizeof(ImpModel) <= n && (size_t)at + 4096 * sizeof(ImpTile) <= n && (size_t)ae + (size_t)ne * 16 <= n;
	const ImpTile* tiles = ok ? (const ImpTile*)(d + at) : nullptr;
	for (int i = 0; ok && i < 4096; i++) ok = (size_t)tiles[i].first + tiles[i].count <= ne && tiles[i].step >= 0.0f;
	if (!ok) { free(d); ImpNote("impostor: %s%s is not a placement file of map %d this proxy can read (CMIP version 1)", g_dir, name, map); if (map >= 0 && map < IMP_MAPS) g_impFileMissing[map] = true; return false; }
	f->data = d; f->size = n; f->map = map; f->models = (const ImpModel*)(d + am); f->nModels = nm; f->tiles = tiles;
	f->ent = (const unsigned short*)(d + ae); f->nEnt = ne; f->tile = ((const float*)d)[12]; f->step = ((const float*)d)[13];
	if (map >= 0 && map < IMP_MAPS) { g_impFileEntries[map] = ne; g_impFileMissing[map] = false; }
	ImpNote("impostor: %s - map %d, %u models, %u placements, %u bytes", name, map, nm, ne, (unsigned)n);
	f->atlas = nullptr; f->nAtlas = 0;
	ImpLoadAtlas(map, f);
	// which models have a far mesh (the head and the per-model table of cmproxy_farmesh_<map>.bin; the device loads the rest)
	f->meshOf = nullptr;
	{
		char mn[40], path[MAX_PATH]; snprintf(mn, sizeof mn, "cmproxy_farmesh_%d.bin", map); snprintf(path, sizeof path, "%s%s", g_dir, mn);
		FILE* fh = fopen(path, "rb");
		DWORD mh[8] = {};
		if (fh && fread(mh, 4, 8, fh) == 8 && memcmp(mh, "CMFM", 4) == 0 && mh[1] == 1 && (int)mh[2] == map && mh[4] == nm) {
			unsigned short* tab = (unsigned short*)malloc(4 * (size_t)nm);
			if (tab && fread(tab, 4, nm, fh) == nm) {
				f->meshOf = (unsigned short*)malloc(2 * (size_t)nm);
				unsigned with = 0;
				for (unsigned i = 0; f->meshOf && i < nm; i++) { f->meshOf[i] = tab[2 * i] < mh[3] ? tab[2 * i] : 0xFFFF; with += f->meshOf[i] != 0xFFFF; }
				ImpNote("impostor: %s - %u far meshes for %u models (drawn as their outside, not as pictures)", mn, mh[3], with);
			}
			free(tab);
		} else if (fh) ImpNote("impostor: %s does not fit the placement file (CMFM version 1, %u models) - no far meshes", mn, nm);
		if (fh) fclose(fh);
	}
	return true;
}
// The list round (x, y): everything within reach + margin on the ground, the nearest `most` of it, sorted by the
// atlas page its pictures are on; ranges: per page the first entry and how many.
static ImpInst* ImpList(const ImpFile& f, const ImpAsk& a, int* count, int ranges[IMP_PAGES][2], std::vector<ImpMeshInst>* meshes) {
	const float R = a.reach + IMP_MARGIN, ORIGIN = 17066.6667f, T = f.tile;
	const float cx = ORIGIN - a.y, cz = ORIGIN - a.x;          // the camera in the file's axes (the .adt's: x = 17066.67 - world y, z = 17066.67 - world x)
	int tx0 = (int)floorf((cx - R) / T), tx1 = (int)floorf((cx + R) / T), tz0 = (int)floorf((cz - R) / T), tz1 = (int)floorf((cz + R) / T);
	if (tx0 < 0) tx0 = 0; if (tz0 < 0) tz0 = 0; if (tx1 > 63) tx1 = 63; if (tz1 > 63) tz1 = 63;
	std::vector<ImpInst> out; std::vector<float> far2; std::vector<int> pgs;
	long seen = 0, tiny = 0, bad = 0;     // (not "small": a macro of the Windows headers)
	long lifted = 0, noGround = 0, liftOver2 = 0, liftOver10 = 0, liftCapped = 0; float liftMost = 0.0f; double liftSum = 0.0;
	long meshRepeats = 0;
	float capRaw[6], capNow[6], capX[6], capY[6]; unsigned capM[6]; int capN = 0;     // the buildings held back most (see IMP_LIFT)
	const float ANG = 6.2831853f / 65536.0f;
	for (int tz = tz0; tz <= tz1; tz++)
		for (int tx = tx0; tx <= tx1; tx++) {
			const ImpTile& t = f.tiles[tz * 64 + tx];
			if (!t.count) continue;
			const float nx = cx < tx * T ? tx * T : cx > (tx + 1) * T ? (tx + 1) * T : cx, nz = cz < tz * T ? tz * T : cz > (tz + 1) * T ? (tz + 1) * T : cz;
			if ((nx - cx) * (nx - cx) + (nz - cz) * (nz - cz) > R * R) continue;
			for (unsigned i = t.first; i < t.first + t.count; i++) {
				const unsigned short* e = f.ent + (size_t)i * 8;
				seen++;
				const unsigned m = e[3] & 0x3FFF;
				if (m >= f.nModels) { bad++; continue; }
				const float X = tx * T + e[0] * f.step, Z = tz * T + e[1] * f.step;
				const float wx = ORIGIN - Z, wy = ORIGIN - X, dx = wx - a.x, dy = wy - a.y, d2 = dx * dx + dy * dy;
				if (d2 > R * R) continue;
				const ImpModel& M = f.models[m];
				const float s = e[4] / 1024.0f, r = M.radius * s;
				if (r < a.minSize) { tiny++; continue; }
				ImpInst k;
				memset(&k, 0, sizeof k);
				k.c[0] = dx; k.c[1] = dy; k.c[2] = t.low + (float)(e[2] | (unsigned)(e[3] >> 14) << 16) * t.step;
				k.r = M.kind ? -r : r;
				for (int j = 0; j < 3; j++) k.h[j] = (M.box[3 + j] - M.box[j]) * 0.5f * s;
				k.a[0] = e[5] * ANG + 3.14159265f; k.a[1] = e[6] * ANG; k.a[2] = e[7] * ANG;
				k.s = s;
				// a building with a far mesh (decision 8): no picture - its outside as geometry, at its own height (ImpMeshes).
				// The placement point: the stored middle less the turned, scaled middle of the model's box.
				if (a.meshes && f.meshOf && f.meshOf[m] != 0xFFFF) {
					if (meshes) {
						float Rt[3][3]; ImpTurn(k.a, Rt);
						ImpMeshInst mi;
						const float bmx = (M.box[0] + M.box[3]) * 0.5f * s, bmy = (M.box[1] + M.box[4]) * 0.5f * s, bmz = (M.box[2] + M.box[5]) * 0.5f * s;
						for (int j = 0; j < 3; j++) mi.o[j] = k.c[j] - (Rt[j][0] * bmx + Rt[j][1] * bmy + Rt[j][2] * bmz);
						memcpy(mi.a, k.a, sizeof mi.a); mi.s = s; mi.slot = f.meshOf[m];
						// the placement file has some of them more than once at the same place (Stormwind 3 times, Ogrimmar,
						// Teldrassil's tree and Darnassus twice - tools\impplace.py's dedupe goes by unique id): drawn once
						bool again = false;
						for (const ImpMeshInst& q : *meshes)
							if (q.slot == mi.slot && fabsf(q.o[0] - mi.o[0]) < 2.0f && fabsf(q.o[1] - mi.o[1]) < 2.0f && fabsf(q.o[2] - mi.o[2]) < 2.0f) { again = true; break; }
						if (again) meshRepeats++; else meshes->push_back(mi);
					}
					continue;
				}
				// On the far land it stands on the .wdl's surface, not on the .adt's ground (they part by a few yards on
				// the coarse grid): its foot (the placement's own point, the middle less the turned box middle) goes there.
				// Only the height of the foot is needed: z of Rz . Ry(rx) . Rx(rz) times the box middle.
				// By at most IMP_LIFT yards (a building IMP_LIFT_BLD): a larger difference is not the grid's but means the
				// thing does not stand on that surface - a fortress inside its mountain, a bridge over a gorge, a mine's
				// mouth, a tree in a cave. Lifted whole, Blackrock Mountain's bridge (+475 yards), Grim Batol (+653) and
				// Ironforge's outer works (+297) floated over the far land (the owner, 2026-10-16); its own height is the
				// right one there. (Azeroth, minSize 3: models p50 1.4, p95 10.4 yards; buildings p50 2.6, p90 23.7 -
				// tools\impostor\liftstats.py.)
				{
					const float mx = (M.box[0] + M.box[3]) * 0.5f * s, my = (M.box[1] + M.box[4]) * 0.5f * s, mz = (M.box[2] + M.box[5]) * 0.5f * s;
					const float s1 = sinf(k.a[1]), c1 = cosf(k.a[1]), s2 = sinf(k.a[2]), c2 = cosf(k.a[2]);
					const float footZ = k.c[2] - (-s1 * mx + c1 * s2 * my + c1 * c2 * mz);
					float g;
					if (HdCovers(a.map, wx, wy, a.hf)) {
						// on the HD tiles: the .adt's own ground is drawn there, the placement's own height is right
					} else if (WdlHeightAt(wx, wy, &g)) {
						const float raw = g - footZ, most = g_testImpNoCap ? 1e9f : M.kind ? IMP_LIFT_BLD : IMP_LIFT;
						k.dz = raw > most ? most : raw < -most ? -most : raw;
						lifted++;
						const float ad = fabsf(raw); liftSum += ad;
						if (ad > liftMost) liftMost = ad;
						if (ad > 2.0f) liftOver2++;
						if (ad > 10.0f) liftOver10++;
						if (ad > most) {
							liftCapped++;
							// the buildings that would have moved most, for the log (by how much, and how much they move now)
							if (M.kind) {
								int at = capN;                                       // its place in the list, largest first
								while (at > 0 && fabsf(capRaw[at - 1]) < ad) at--;
								if (at < 6) {
									for (int q = capN < 6 ? capN : 5; q > at; q--) { capRaw[q] = capRaw[q - 1]; capNow[q] = capNow[q - 1]; capM[q] = capM[q - 1]; capX[q] = capX[q - 1]; capY[q] = capY[q - 1]; }
									capRaw[at] = raw; capNow[at] = k.dz; capM[at] = m; capX[at] = wx; capY[at] = wy;
									if (capN < 6) capN++;
								}
							}
						}
					} else noGround++;
				}
				const ImpAtlasRec* A = f.atlas && m < f.nAtlas && f.atlas[m].flags == 1 ? &f.atlas[m] : nullptr;
				if (A) {
					for (int j = 0; j < 3; j++) {
						for (int q = 0; q < 4; q++) k.ring[j][q] = (short)A->ring[j][1 + q];
						k.half[2 * j] = Half(A->size[j][0]); k.half[2 * j + 1] = Half(A->size[j][1]); k.deep[j] = Half(A->size[j][2]);
					}
					k.half[6] = Half(A->factor); k.half[7] = Half((float)A->ring[0][0]);
				}
				out.push_back(k); far2.push_back(d2); pgs.push_back(A ? A->ring[0][0] : IMP_PAGES);
			}
		}
	int n = (int)out.size(), cut = 0;
	if (n > a.most && a.most > 0) {
		// the nearest `most`: the distance at that rank, then everything not farther
		std::vector<float> s(far2);
		std::nth_element(s.begin(), s.begin() + (a.most - 1), s.end());
		const float limit = s[a.most - 1];
		int w = 0;
		for (int i = 0; i < n && w < a.most; i++) if (far2[i] <= limit) { out[w] = out[i]; pgs[w] = pgs[i]; w++; }
		cut = n - w; n = w;
	}
	// by page (the device draws a page at a time); those without a picture last
	int perPage[IMP_PAGES + 1] = {};
	for (int i = 0; i < n; i++) perPage[pgs[i]]++;
	int at[IMP_PAGES + 1], sum = 0;
	for (int p = 0; p <= IMP_PAGES; p++) { at[p] = sum; if (p < IMP_PAGES) { ranges[p][0] = sum; ranges[p][1] = perPage[p]; } sum += perPage[p]; }
	ImpInst* list = n ? (ImpInst*)malloc(sizeof(ImpInst) * n) : nullptr;
	if (list) for (int i = 0; i < n; i++) list[at[pgs[i]]++] = out[i];
	else n = 0;
	*count = n;
	if (bad) ImpNote("impostor: %ld entries name a model the file does not have - left out", bad);
	if (meshRepeats) ImpNote("impostor: %ld far mesh placements repeat one at the same place - drawn once", meshRepeats);
	ImpNote("impostor: list round %.0f %.0f of map %d: %d within %.0f yards, %d of them with a picture (%ld entries looked at, %ld smaller than minSize %g, %d farther ones over most %d)",
		a.x, a.y, a.map, n, R, n - perPage[IMP_PAGES], seen, tiny, a.minSize, cut, a.most);
	if (lifted) ImpNote("impostor: onto the far land's surface: %ld placements %.1f yards off it on average, %ld by more than 2, %ld by more than 10, the most %.1f; %ld moved only %g yards (buildings %g): they do not stand on it; %ld over no .wdl tile",
		lifted, liftSum / lifted, liftOver2, liftOver10, liftMost, liftCapped, IMP_LIFT, IMP_LIFT_BLD, noGround);
	if (capN) {
		char line[300]; int n = snprintf(line, sizeof line, "impostor: buildings held at their own height (model: would move / moves):");
		for (int i = 0; i < capN && n < 280; i++) n += snprintf(line + n, sizeof line - n, " %u at %.0f %.0f: %+.0f / %+.0f;", capM[i], capX[i], capY[i], capRaw[i], capNow[i]);
		ImpNote("%s", line);
	}
	return list;
}
static DWORD WINAPI ImpThread(void*) {
	ImpFile file = {}; file.map = -1;
	bool tried[IMP_MAPS] = {};
	for (;;) {
		WaitForSingleObject(g_impWake, INFINITE);
		EnterCriticalSection(&g_impCs);
		const bool have = g_impAsked; const ImpAsk a = g_impAsk; g_impAsked = false;
		LeaveCriticalSection(&g_impCs);
		if (!have) continue;
		if (file.map != a.map) {
			free(file.data); free(file.atlas); free(file.meshOf); file = {}; file.map = -1;
			if (a.map >= 0 && a.map < IMP_MAPS && !tried[a.map]) { tried[a.map] = true; if (!ImpLoad(a.map, &file)) file.map = -1; }
			else if (a.map >= 0 && a.map < IMP_MAPS && !g_impFileMissing[a.map]) { if (!ImpLoad(a.map, &file)) file.map = -1; }
		}
		int n = 0; ImpInst* list = nullptr;
		int ranges[IMP_PAGES][2] = {};
		std::vector<ImpMeshInst> meshes;
		LARGE_INTEGER t0, t1, fq; QueryPerformanceCounter(&t0);
		if (file.map == a.map && file.data) list = ImpList(file, a, &n, ranges, &meshes);
		QueryPerformanceCounter(&t1); QueryPerformanceFrequency(&fq);
		if (file.map == a.map && file.data) ImpNote("impostor: the list took %.1f ms on the proxy's own thread (%d buildings as far meshes)", (t1.QuadPart - t0.QuadPart) * 1000.0 / fq.QuadPart, (int)meshes.size());
		ImpMeshInst* mlist = meshes.empty() ? nullptr : (ImpMeshInst*)malloc(sizeof(ImpMeshInst) * meshes.size());
		if (mlist) memcpy(mlist, meshes.data(), sizeof(ImpMeshInst) * meshes.size());
		EnterCriticalSection(&g_impCs);
		free(g_impDone); free(g_impDoneMesh);
		g_impDone = list; g_impDoneN = n; g_impDoneMap = a.map; g_impDoneAt[0] = a.x; g_impDoneAt[1] = a.y; g_impDoneSerial = a.serial;
		g_impDoneMesh = mlist; g_impDoneMeshN = mlist ? (int)meshes.size() : 0;
		memcpy(g_impDoneRange, ranges, sizeof ranges);
		LeaveCriticalSection(&g_impCs);
	}
}
// A new list for the camera at (x, y) on map `map`, when it is due.
static int g_impAskHf[4] = { -1, -1, -1, -1 };   // the HD far land's square of the last list asked for
static void ImpAskMaybe(int map, float x, float y) {
	const float dx = x - g_impAskAt[0], dy = y - g_impAskAt[1];
	const int most = g_impMost < 1 ? 1 : g_impMost;
	// the HD far land's square now (HfPrepare writes it on this thread; read whole all the same: [0] last written)
	int hf[4] = { -1, -1, -1, -1 };
	if (map >= 0 && map < 2)
		for (int tries = 0; tries < 3; tries++) {
			const int first = g_hfRectW[map][0];
			hf[1] = g_hfRectW[map][1]; hf[2] = g_hfRectW[map][2]; hf[3] = g_hfRectW[map][3];
			hf[0] = g_hfRectW[map][0];
			if (hf[0] == first) break;
		}
	if (hf[0] < 0) hf[1] = hf[2] = hf[3] = -1;
	const bool newSquare = memcmp(hf, g_impAskHf, sizeof hf) != 0;
	static int askMeshes = -1;
	const bool due = g_impAgain || map != g_impAskMap || dx * dx + dy * dy > IMP_MOVE * IMP_MOVE || g_impReach != g_impAskReach || g_impMinSize != g_impAskMin || most != g_impAskMost
		|| newSquare || g_impMeshes != askMeshes;
	if (!due || g_frame - g_impAskFrame < 10) return;
	if (!g_impThread) {
		InitializeCriticalSection(&g_impCs);
		g_impWake = CreateEventA(nullptr, FALSE, FALSE, nullptr);
		g_impThread = g_impWake ? CreateThread(nullptr, 0, ImpThread, nullptr, 0, nullptr) : nullptr;
		Log("impostor: the proxy's thread for the lists %s", g_impThread ? "runs" : "could NOT be started - no impostors");
		if (!g_impThread) { g_impBroken = true; return; }
	}
	if (map != g_impAskMap && map != g_impMap) g_impN = g_impMeshN = 0;     // what the card holds is of another map: nothing until the new list is in
	g_impAgain = false; askMeshes = g_impMeshes;
	g_impAskAt[0] = x; g_impAskAt[1] = y; g_impAskMap = map; g_impAskReach = g_impReach; g_impAskMin = g_impMinSize; g_impAskMost = most; g_impAskFrame = g_frame;
	EnterCriticalSection(&g_impCs);
	memcpy(g_impAskHf, hf, sizeof hf);
	g_impAsk.map = map; g_impAsk.x = x; g_impAsk.y = y; g_impAsk.reach = g_impReach; g_impAsk.minSize = g_impMinSize; g_impAsk.most = most; g_impAsk.serial = ++g_impSerial;
	memcpy(g_impAsk.hf, hf, sizeof hf);
	g_impAsk.meshes = g_impMeshes;
	g_impAsked = true;
	LeaveCriticalSection(&g_impCs);
	SetEvent(g_impWake);
}
static void ImpRelease(bool all) {
	if (g_impInst) { g_impInst->Release(); g_impInst = nullptr; }
	g_impCap = 0; g_impN = 0; g_impUp = -1;
	if (!all) return;
	if (g_impVS) { g_impVS->Release(); g_impVS = nullptr; }
	if (g_impPS) { g_impPS->Release(); g_impPS = nullptr; }
	if (g_impDecl) { g_impDecl->Release(); g_impDecl = nullptr; }
	if (g_impCorners) { g_impCorners->Release(); g_impCorners = nullptr; }
	if (g_impIdx) { g_impIdx->Release(); g_impIdx = nullptr; }
	g_impBroken = false; g_impDraws = 0;
}
// The thread's latest list into the card, when there is one newer than what the card holds.
static void ImpTake(IDirect3DDevice9* d) {
	if (!g_impThread) return;
	ImpInst* list = nullptr; int n = 0, map = -1; long serial = -1; float at[2] = { 0, 0 };
	ImpMeshInst* mesh = nullptr; int meshN = 0;
	int ranges[IMP_PAGES][2];
	EnterCriticalSection(&g_impCs);
	if (g_impDoneSerial > g_impUp && g_impDoneSerial >= 0) {
		list = g_impDone; n = g_impDoneN; map = g_impDoneMap; serial = g_impDoneSerial; at[0] = g_impDoneAt[0]; at[1] = g_impDoneAt[1]; g_impDone = nullptr; g_impDoneSerial = -1;
		mesh = g_impDoneMesh; meshN = g_impDoneMeshN; g_impDoneMesh = nullptr; g_impDoneMeshN = 0;
		memcpy(ranges, g_impDoneRange, sizeof ranges);
	}
	LeaveCriticalSection(&g_impCs);
	if (serial < 0) return;
	g_impUp = serial;
	if (map != g_impAskMap) { free(list); free(mesh); return; }            // of a map the camera has left meanwhile
	free(g_impMesh); g_impMesh = mesh; g_impMeshN = mesh ? meshN : 0;     // the far meshes' list stays in memory (ImpMeshes)
	if (n > 0 && (UINT)n > g_impCap) {
		if (g_impInst) { g_impInst->Release(); g_impInst = nullptr; }
		UINT cap = 65536; while (cap < (UINT)n) cap *= 2;
		HRESULT hr = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, DWORD, DWORD, D3DPOOL, IDirect3DVertexBuffer9**, HANDLE*)>(DEV_CreateVertexBuffer)(
			d, cap * (UINT)sizeof(ImpInst), D3DUSAGE_WRITEONLY, 0, D3DPOOL_DEFAULT, &g_impInst, nullptr);
		Log("impostor: buffer for %u boxes in the graphics card (%u bytes, default pool): %#lx", cap, cap * (unsigned)sizeof(ImpInst), hr);
		if (FAILED(hr) || !g_impInst) { g_impInst = nullptr; g_impCap = 0; g_impN = 0; free(list); g_impBroken = true; return; }
		g_impCap = cap;
	}
	void* p = nullptr;
	if (n > 0 && (FAILED(g_impInst->Lock(0, (UINT)n * (UINT)sizeof(ImpInst), &p, 0)) || !p)) {
		Log("impostor: the boxes' buffer could not be written"); free(list); g_impN = 0; return;
	}
	if (n > 0) { memcpy(p, list, (size_t)n * sizeof(ImpInst)); g_impInst->Unlock(); }
	free(list);
	g_impN = n; g_impMap = map; g_impAt[0] = at[0]; g_impAt[1] = at[1];
	memcpy(g_impRange, ranges, sizeof ranges);
	static int told;
	if (told++ < 40) Log("impostor: %d boxes of map %d in the graphics card (frame %ld)", n, map, g_frame);
}
static bool ImpInit(IDirect3DDevice9* d) {
	if (g_impBroken) return false;
	if (g_impVS && g_impPS && g_impDecl && g_impCorners && g_impIdx) return true;
	size_t n = 0;
	DWORD* vs = (DWORD*)LoadFile("cmproxy_imp_vs.bin", &n);
	DWORD* ps = (DWORD*)LoadFile("cmproxy_imp_ps.bin", &n);
	HRESULT h[5] = { E_FAIL, E_FAIL, E_FAIL, E_FAIL, E_FAIL };
	if (vs && ps) {
		h[0] = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const DWORD*, IDirect3DVertexShader9**)>(DEV_CreateVertexShader)(d, vs, &g_impVS);
		h[1] = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const DWORD*, IDirect3DPixelShader9**)>(DEV_CreatePixelShader)(d, ps, &g_impPS);
	}
	free(vs); free(ps);
	const D3DVERTEXELEMENT9 el[5] = {
		{ 0, 0, D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0 },     // a corner of the box, -1 or 1 three times
		{ 1, 0, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 1 },     // per box (ImpInst): middle less the list's origin, radius (negative: a building)
		{ 1, 16, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 2 },    // half the box; the lift onto the far land
		{ 1, 32, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 3 },    // its turn: ry + 180, rx, rz; its scale
		D3DDECL_END() };
	h[2] = d->CreateVertexDeclaration(el, &g_impDecl);
	h[3] = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, DWORD, DWORD, D3DPOOL, IDirect3DVertexBuffer9**, HANDLE*)>(DEV_CreateVertexBuffer)(d, 8 * 12, D3DUSAGE_WRITEONLY, 0, D3DPOOL_MANAGED, &g_impCorners, nullptr);
	h[4] = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, DWORD, D3DFORMAT, D3DPOOL, IDirect3DIndexBuffer9**, HANDLE*)>(DEV_CreateIndexBuffer)(d, 36 * 2, D3DUSAGE_WRITEONLY, D3DFMT_INDEX16, D3DPOOL_MANAGED, &g_impIdx, nullptr);
	Log("impostor: vertex shader %#lx, pixel shader %#lx, declaration %#lx, corners %#lx, indices %#lx", h[0], h[1], h[2], h[3], h[4]);
	for (int i = 0; i < 5; i++) if (FAILED(h[i])) { ImpRelease(true); g_impBroken = true; return false; }
	void* p = nullptr;
	if (SUCCEEDED(g_impCorners->Lock(0, 0, &p, 0)) && p) {
		float* c = (float*)p;
		for (int i = 0; i < 8; i++) { c[i * 3] = (i & 1) ? 1.0f : -1.0f; c[i * 3 + 1] = (i & 2) ? 1.0f : -1.0f; c[i * 3 + 2] = (i & 4) ? 1.0f : -1.0f; }
		g_impCorners->Unlock();
	}
	if (SUCCEEDED(g_impIdx->Lock(0, 0, &p, 0)) && p) {
		static const unsigned short I[36] = { 0, 2, 4, 2, 6, 4,  1, 5, 3, 3, 5, 7,  0, 4, 1, 1, 4, 5,  2, 3, 6, 3, 7, 6,  0, 1, 2, 1, 3, 2,  4, 6, 5, 5, 6, 7 };
		memcpy(p, I, sizeof I); g_impIdx->Unlock();
	}
	return true;
}
// ---- impostors, phase 3: the pictures on the far land (zone B) ----
// The atlas (cmproxy_atlas_<map>.bin, tools\impostor\bake\impbake.py): per page a colour picture (2048 x 2048
// DXT5, 3 levels: colour without light, coverage) and a normal picture (1024 x 1024 DXT5, 2 levels: the surface's
// direction in the view's axes, its depth). Pages go into the graphics card's own memory (default pool), one page
// a frame from the file through a system-memory copy that is let go at once; a Reset takes them and they come
// again the same way. A model's 17 pictures are all on one page, so the list (sorted by page) is drawn a page at
// a time: one instanced draw per page, a picture per placement, turned to the camera (imp_far_vs.hlsl), lit and
// fogged exactly as the far land under it (imp_far_ps.hlsl and far_ps.hlsl: the owner, 2026-10-15, "the same fog
// blending as terrain"), in the far land's projection and depth range, writing depth so the haze takes it as land.
static IDirect3DTexture9* g_impPageC[IMP_PAGES]; static IDirect3DTexture9* g_impPageN[IMP_PAGES];
static int g_impPagesMap = -1, g_impPagesCount, g_impPagesIn;
static DWORD g_impPageHead[16], g_impPageAt[IMP_PAGES][2];
static bool g_impPagesBroken; static double g_impPagesBytes;
static IDirect3DVertexShader9* g_impFarVS; static IDirect3DPixelShader9* g_impFarPS; static IDirect3DVertexDeclaration9* g_impFarDecl;
static IDirect3DVertexBuffer9* g_impQuad; static IDirect3DIndexBuffer9* g_impQuadIdx;
static bool g_impFarBroken; static long g_impFarDraws;
static void ImpPagesRelease() {
	for (int i = 0; i < IMP_PAGES; i++) {
		if (g_impPageC[i]) { g_impPageC[i]->Release(); g_impPageC[i] = nullptr; }
		if (g_impPageN[i]) { g_impPageN[i]->Release(); g_impPageN[i] = nullptr; }
	}
	g_impPagesIn = 0; g_impPagesBytes = 0.0;
}
static double FreeAddressSpaceMB() { MEMORYSTATUSEX m = { sizeof m }; return GlobalMemoryStatusEx(&m) ? m.ullAvailVirtual / 1048576.0 : -1.0; }
// One DXT5 picture with `levels` levels from the atlas's bytes at `at` into a new texture of the default pool.
// Every byte read goes into the check sum of all pages (the log's check of the parts against the whole file):
// sum of byte times (its place in the pages' stream modulo 4093, plus 1), modulo 2^32.
static unsigned g_impPagesSum, g_impPagesW = 1u; static unsigned long long g_impPagesIdx;   // the sum, the next byte's weight, how many bytes
static IDirect3DTexture9* ImpUpload(IDirect3DDevice9* d, ImpAtlasFile& af, long long at, UINT side, UINT levels) {
	auto make = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, UINT, UINT, DWORD, D3DFORMAT, D3DPOOL, IDirect3DTexture9**, HANDLE*)>(DEV_CreateTexture);
	IDirect3DTexture9* sys = nullptr; IDirect3DTexture9* def = nullptr;
	if (FAILED(make(d, side, side, levels, 0, D3DFMT_DXT5, D3DPOOL_SYSTEMMEM, &sys, nullptr)) || !sys) return nullptr;
	bool ok = true;
	for (UINT l = 0; ok && l < levels; l++) {
		const UINT s = side >> l, rows = s / 4, rowBytes = (s / 4) * 16;
		D3DLOCKED_RECT lr;
		if (FAILED(sys->LockRect(l, &lr, nullptr, 0)) || !lr.pBits) { ok = false; break; }
		for (UINT y = 0; ok && y < rows; y++) {
			BYTE* row = (BYTE*)lr.pBits + (size_t)y * lr.Pitch;
			ok = af.Read(at, row, rowBytes);
			at += rowBytes;
			if (ok) {
				for (UINT b = 0; b < rowBytes; b++) { g_impPagesSum += row[b] * g_impPagesW; if (++g_impPagesW > 4093u) g_impPagesW = 1u; }
				g_impPagesIdx += rowBytes;
			}
		}
		sys->UnlockRect(l);
	}
	if (ok) ok = SUCCEEDED(make(d, side, side, levels, 0, D3DFMT_DXT5, D3DPOOL_DEFAULT, &def, nullptr)) && def && SUCCEEDED(d->UpdateTexture(sys, def));
	sys->Release();
	if (!ok && def) { def->Release(); def = nullptr; }
	return def;
}
// The atlas's page table when the map is new; then the next page that is not in the card yet (one a frame).
static void ImpPagesTick(IDirect3DDevice9* d, int map) {
	if (g_impPagesBroken) return;
	if (map != g_impPagesMap) {
		ImpPagesRelease(); g_impPagesMap = map; g_impPagesCount = 0;
		if (map < 0 || map >= IMP_MAPS) return;
		ImpAtlasFile af;
		if (!af.Open(map)) { Log("impostor: no cmproxy_atlas_%d_0.bin (nor cmproxy_atlas_%d.bin) - no pictures on map %d", map, map, map); return; }
		bool ok = af.Read(0, g_impPageHead, sizeof g_impPageHead) && memcmp(g_impPageHead, "CMIA", 4) == 0 && g_impPageHead[1] == 1 && g_impPageHead[4] <= IMP_PAGES
			&& g_impPageHead[5] == 2048 && g_impPageHead[6] == 3 && g_impPageHead[7] == 1024 && g_impPageHead[8] == 2
			&& af.Read(g_impPageHead[10], g_impPageAt, 8 * (size_t)g_impPageHead[4]);
		long long total = 0; for (int k = 0; k < af.n; k++) total += af.size[k];
		const int parts = af.n;
		af.Close();
		if (!ok) { Log("impostor: %s is not an atlas this proxy reads (CMIA 1, 2048 / 3 levels, 1024 / 2 levels) - no pictures", af.name); return; }
		g_impPagesCount = (int)g_impPageHead[4];
		Log("impostor: atlas of map %d: %d pages in %d part%s (%.1f MB); free address space %.0f MB before they go into the card",
			map, g_impPagesCount, parts, parts == 1 ? "" : "s", total / 1048576.0, FreeAddressSpaceMB());
	}
	for (int p = 0; p < g_impPagesCount; p++) {
		if (g_impPageC[p] && g_impPageN[p]) continue;
		ImpAtlasFile af;
		if (!af.Open(map)) return;
		if (p == 0) { g_impPagesSum = 0; g_impPagesW = 1u; g_impPagesIdx = 0; }
		LARGE_INTEGER t0, t1, fq; QueryPerformanceCounter(&t0);
		if (!g_impPageC[p]) g_impPageC[p] = ImpUpload(d, af, g_impPageAt[p][0], 2048, 3);
		if (!g_impPageN[p]) g_impPageN[p] = ImpUpload(d, af, g_impPageAt[p][1], 1024, 2);
		af.Close();
		QueryPerformanceCounter(&t1); QueryPerformanceFrequency(&fq);
		if (!g_impPageC[p] || !g_impPageN[p]) { Log("impostor: page %d could not be put into the card - no pictures", p); g_impPagesBroken = true; return; }
		g_impPagesIn++; g_impPagesBytes += (2048.0 * 2048 + 1024 * 1024 + 512 * 512) + (1024.0 * 1024 + 512 * 512);
		if (g_impPagesIn == g_impPagesCount || p == 0)
			Log("impostor: page %d in the card (%.1f ms); %d of %d pages, %.0f MB of the card's memory; free address space %.0f MB",
				p, (t1.QuadPart - t0.QuadPart) * 1000.0 / fq.QuadPart, g_impPagesIn, g_impPagesCount, g_impPagesBytes / 1048576.0, FreeAddressSpaceMB());
		if (g_impPagesIn == g_impPagesCount)
			Log("impostor: the pages' %llu bytes, in page order, sum to %08x (tools\\impostor\\atlassum.py gives the file's)", g_impPagesIdx, g_impPagesSum);
		return;
	}
}
static void ImpFarRelease() {
	if (g_impFarVS) { g_impFarVS->Release(); g_impFarVS = nullptr; }
	if (g_impFarPS) { g_impFarPS->Release(); g_impFarPS = nullptr; }
	if (g_impFarDecl) { g_impFarDecl->Release(); g_impFarDecl = nullptr; }
	if (g_impQuad) { g_impQuad->Release(); g_impQuad = nullptr; }
	if (g_impQuadIdx) { g_impQuadIdx->Release(); g_impQuadIdx = nullptr; }
	g_impFarBroken = false; g_impFarDraws = 0;
}
static bool ImpFarInit(IDirect3DDevice9* d) {
	if (g_impFarBroken) return false;
	if (g_impFarVS && g_impFarPS && g_impFarDecl && g_impQuad && g_impQuadIdx) return true;
	size_t n = 0;
	DWORD* vs = (DWORD*)LoadFile("cmproxy_imp_far_vs.bin", &n);
	DWORD* ps = (DWORD*)LoadFile("cmproxy_imp_far_ps.bin", &n);
	HRESULT h[5] = { E_FAIL, E_FAIL, E_FAIL, E_FAIL, E_FAIL };
	if (vs && ps) {
		h[0] = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const DWORD*, IDirect3DVertexShader9**)>(DEV_CreateVertexShader)(d, vs, &g_impFarVS);
		h[1] = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const DWORD*, IDirect3DPixelShader9**)>(DEV_CreatePixelShader)(d, ps, &g_impFarPS);
	}
	free(vs); free(ps);
	const D3DVERTEXELEMENT9 el[11] = {
		{ 0, 0, D3DDECLTYPE_FLOAT2, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0 },     // a corner of the picture, -1 or 1 twice
		{ 1, 0, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 1 },     // ImpInst: middle less the origin, radius
		{ 1, 16, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 2 },    // half the box, the lift onto the far land
		{ 1, 32, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 3 },    // its turn, its scale
		{ 1, 48, D3DDECLTYPE_SHORT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 4 },    // ring 0's cells x, y, w, h
		{ 1, 56, D3DDECLTYPE_SHORT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 5 },    // ring 1's
		{ 1, 64, D3DDECLTYPE_SHORT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 6 },    // the one from above
		{ 1, 72, D3DDECLTYPE_FLOAT16_4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 7 }, // rings 0 and 1: half width, half height
		{ 1, 80, D3DDECLTYPE_FLOAT16_4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 8 }, // from above: half width, half height; coverage factor; page
		{ 1, 88, D3DDECLTYPE_FLOAT16_4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_TEXCOORD, 9 }, // half depth of rings 0, 1, 2 (zone A writes its own depth); spare
		D3DDECL_END() };
	h[2] = d->CreateVertexDeclaration(el, &g_impFarDecl);
	h[3] = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, DWORD, DWORD, D3DPOOL, IDirect3DVertexBuffer9**, HANDLE*)>(DEV_CreateVertexBuffer)(d, 4 * 8, D3DUSAGE_WRITEONLY, 0, D3DPOOL_MANAGED, &g_impQuad, nullptr);
	h[4] = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, DWORD, D3DFORMAT, D3DPOOL, IDirect3DIndexBuffer9**, HANDLE*)>(DEV_CreateIndexBuffer)(d, 6 * 2, D3DUSAGE_WRITEONLY, D3DFMT_INDEX16, D3DPOOL_MANAGED, &g_impQuadIdx, nullptr);
	Log("impostor: pictures - vertex shader %#lx, pixel shader %#lx, declaration %#lx, corners %#lx, indices %#lx", h[0], h[1], h[2], h[3], h[4]);
	for (int i = 0; i < 5; i++) if (FAILED(h[i])) { ImpFarRelease(); g_impFarBroken = true; return false; }
	void* p = nullptr;
	if (SUCCEEDED(g_impQuad->Lock(0, 0, &p, 0)) && p) { static const float C[8] = { -1, -1, 1, -1, -1, 1, 1, 1 }; memcpy(p, C, sizeof C); g_impQuad->Unlock(); }
	if (SUCCEEDED(g_impQuadIdx->Lock(0, 0, &p, 0)) && p) { static const unsigned short I[6] = { 0, 1, 2, 2, 1, 3 }; memcpy(p, I, sizeof I); g_impQuadIdx->Unlock(); }
	return true;
}
// Light and fog of the far land, as FarBegin hands them to far_ps.hlsl (c50..c55), for the camera height camZ.
static void ImpFarLightFog(float p[6][4], float camZ) {
	const bool rec = g_fr.worldFrame >= 0 && g_fr.fogEnd > 1.5f && g_fr.fogEnd > g_fr.fogStart;
	const D3DLIGHT9& L = rec ? g_fr.sun : S.light0;
	float len = sqrtf(L.Direction.x * L.Direction.x + L.Direction.y * L.Direction.y + L.Direction.z * L.Direction.z);
	if (len < 1e-6f) len = 1.0f;
	const DWORD fog = rec ? g_fr.fog : S.rs[D3DRS_FOGCOLOR];
	float fogStart = rec ? g_fr.fogStart : g_worldFogStart, fogEnd = rec ? g_fr.fogEnd : g_worldFogEnd;
	DeviceFog(fogStart, fogEnd);
	const float q[6][4] = {
		{ ((fog >> 16) & 255) / 255.0f, ((fog >> 8) & 255) / 255.0f, (fog & 255) / 255.0f, 0 },
		{ fogStart, fogEnd, camZ, g_clip },
		{ -L.Direction.x / len, -L.Direction.y / len, -L.Direction.z / len, g_farTune[0] },
		{ L.Diffuse.r, L.Diffuse.g, L.Diffuse.b, g_farTune[1] },
		{ L.Ambient.r, L.Ambient.g, L.Ambient.b, g_farTune[2] },
		{ g_farTune[3], g_farTune[4], g_farTune[5], g_farTune[7] > 1.0f ? g_farTune[7] : 1.0f } };
	memcpy(p, q, sizeof q);
}
// Once (impostors, phase 3): how the client lays out a far-land tile - its triangles' first indices and the corners
// they name - so that WdlHeightAt can follow the same triangles (the pictures stand on that surface).
static void FarMeshNote(D3DPRIMITIVETYPE type, INT base, UINT minIndex, UINT verts, UINT start, UINT prims) {
	static bool said;
	if (said) return;
	said = true;
	// 545 corners (17 x 17 corners and 16 x 16 middles) with 1024 triangles = four triangles round each middle
	Log("far land: a tile's draw - type %d, %u corners, %u triangles (%s)", (int)type, verts, prims,
		verts == 545 && prims == 1024 ? "four triangles round each cell's middle, as WdlHeightAt" : "NOT the four triangles WdlHeightAt takes");
	if (!S.ib || !S.vb0) return;
	D3DINDEXBUFFER_DESC id; if (FAILED(S.ib->GetDesc(&id))) return;
	const UINT isz = id.Format == D3DFMT_INDEX32 ? 4 : 2, want = 36;
	void* ip = nullptr; void* vp = nullptr;
	if (FAILED(S.ib->Lock(start * isz, want * isz, &ip, D3DLOCK_READONLY)) || !ip) { Log("far land: its index buffer cannot be read (pool %d, usage 0x%x)", (int)id.Pool, (unsigned)id.Usage); return; }
	unsigned idx[36];
	for (UINT i = 0; i < want; i++) idx[i] = isz == 4 ? ((const unsigned*)ip)[i] : ((const unsigned short*)ip)[i];
	S.ib->Unlock();
	const UINT st = S.stride0 ? S.stride0 : 16;
	char line[600]; int n = snprintf(line, sizeof line, "far land: draw type %d, %u corners of %u bytes, %u triangles; first indices", (int)type, verts, st, prims);
	for (UINT i = 0; i < want && n < 560; i++) n += snprintf(line + n, sizeof line - n, " %u", idx[i]);
	Log("%s", line);
	if (FAILED(S.vb0->Lock(S.offset0 + (UINT)(base + (INT)minIndex) * st, verts * st, &vp, D3DLOCK_READONLY)) || !vp) return;
	n = snprintf(line, sizeof line, "far land: its first corners (x y z, the 4th float):");
	static const UINT pick[] = { 0, 1, 16, 17, 18, 288, 289, 290, 305 };
	for (UINT k = 0; k < sizeof pick / sizeof pick[0] && n < 560; k++) if (pick[k] < verts) { const float* q = (const float*)((const char*)vp + pick[k] * st); n += snprintf(line + n, sizeof line - n, " [%u] %.1f %.1f %.1f %g", pick[k], q[0], q[1], q[2], st >= 16 ? q[3] : 0.0f); }
	S.vb0->Unlock();
	Log("%s", line);
}
// The line of sight across the ground (unit, world x and y) of a view matrix without translation. The client cuts its
// ground and its models by the distance along it, not by the view depth: it builds its slices' plane from the line of
// sight with no height (WoW.exe FUN_00680bc0; the mod session's reading, 2026-10-27). Looking straight down: world x.
static void CoverLineH(const D3DMATRIX& V, float h[2]) {
	const float l = sqrtf(V._13 * V._13 + V._23 * V._23);
	h[0] = l > 1e-4f ? V._13 / l : 1.0f; h[1] = l > 1e-4f ? V._23 / l : 0.0f;
}
// Where the client's world ends along the line of sight: its projection's far plane, or its 32 slices if nearer.
static float ImpWorldEnd() {
	const D3DMATRIX& P = g_fr.proj;
	float end = P._33 > 1.0f ? -P._43 / (P._33 - 1.0f) : g_clip;
	const float* slice = WorldSlice();
	if (slice && *slice > 1e-6f && 32.0f / *slice < end) end = 32.0f / *slice;
	return end;
}
static float CoverStripEnd(float worldEnd);   // [far] cover's strip (with the far land's cover below)
// The pictures behind the end of the client's world, a draw per atlas page (only in a frame with far land).
// [far] cover's strip (2026-10-27, the owner: "the first ring does not work any more, the impostors are not shown
// there"): with [world] reach off the client draws its terrain 1067 yards deep and its buildings to the render
// distance; in between the far land writes its depth in the world's range (since cm-376, FarCoverConst) and so lay in
// front of every picture there, drawn in the far land's range - none showed (run ring-1). The pictures nearer than the
// buildings' end are drawn first with the world's projection and range, so the land and they meet in the same depth;
// the ones beyond it in the far land's as before. A picture goes by its middle's depth into one of the two. In the strip
// a model takes a picture only where the client does not draw it (imp_far_vs.hlsl): its near side past the 32 slices.
static void ImpPictures(IDirect3DDevice9* d, const float cam[3]) {
	if (g_fr.farFrame != g_frame || g_impPagesIn <= 0 || !ImpFarInit(d)) return;
	const float worldEnd = ImpWorldEnd(), stripEnd = CoverStripEnd(worldEnd);
	const D3DMATRIX& V = g_fr.view;
	float h[2]; CoverLineH(V, h);
	// the client's rule for its small models (0x683F80), as ImpNear has it: the strip's test of a model it fades out
	float L[3] = { 10.0f, 25.0f, 50.0f }, D[3] = { 50.0f, 125.0f, 200.0f }, clip = 2000.0f;
	if (ObjectsKnown()) {
		__try { for (int i = 0; i < 3; i++) { L[i] = ((const float*)0x810194)[i]; D[i] = ((const float*)0x8101A0)[i]; } clip = HorizonVar()[-1]; } __except (EXCEPTION_EXECUTE_HANDLER) {}
	}
	float c[10][4] = {
		{ 0 }, { 0 }, { 0 }, { 0 },                                                 // c200..: camera-relative world -> clip, per part below
		{ cam[0] - g_impAt[0], cam[1] - g_impAt[1], cam[2], 1.0f / 2048.0f },        // c204: the camera less the list's origin; one texel of a colour page
		{ V._13, V._23, V._33, worldEnd },                                          // c205: the line of sight; from what depth on (where the client's world ends)
		{ g_impReach, 0.0f, 0.75f, 0.0f },                                          // c206: how far; pixels across per yard at 1 yard of depth; the least radius in pixels; up to what depth (0: no end)
		{ h[0], h[1], worldEnd, 0.0f },                                             // c207: the line of sight across the ground; where the client's slices end along it (the strip's test)
		{ L[0], L[1], L[2], clip },                                                 // c208: the client's fade lengths (radius classes 0.5 / 2.5 / 7 yards); the render distance
		{ D[0], D[1], D[2], 0.0f } };                                               // c209: and its distances
	float p[6][4]; ImpFarLightFog(p, cam[2]);
	const float test[4] = { g_impFogTest ? 1.0f : 0.0f, 0, 0, 0 };
	static const D3DRENDERSTATETYPE STATES[] = { D3DRS_ZENABLE, D3DRS_ZWRITEENABLE, D3DRS_ZFUNC, D3DRS_ALPHABLENDENABLE, D3DRS_ALPHATESTENABLE, D3DRS_FOGENABLE,
		D3DRS_CULLMODE, D3DRS_COLORWRITEENABLE, D3DRS_STENCILENABLE, D3DRS_SCISSORTESTENABLE, D3DRS_FILLMODE, D3DRS_SRGBWRITEENABLE, D3DRS_CLIPPLANEENABLE };
	static const DWORD OURS[] = { D3DZB_TRUE, TRUE, D3DCMP_LESSEQUAL, FALSE, FALSE, FALSE, D3DCULL_NONE, 0xF, FALSE, FALSE, D3DFILL_SOLID, FALSE, 0 };
	const int NS = sizeof STATES / sizeof STATES[0];
	DWORD kept[sizeof STATES / sizeof STATES[0]];
	for (int i = 0; i < NS; i++) { if (FAILED(d->GetRenderState(STATES[i], &kept[i]))) kept[i] = S.rs[STATES[i]]; O_SetRenderState(d, STATES[i], OURS[i]); }
	float psKept[7][4];
	if (FAILED(d->GetPixelShaderConstantF(49, &psKept[0][0], 7))) memset(psKept, 0, sizeof psKept);
	VsBorrow(d);
	O_SetPSConst(d, 49, test, 1);
	O_SetPSConst(d, 50, &p[0][0], 6);
	O_SetVertexShader(d, g_impFarVS); O_SetPixelShader(d, g_impFarPS);
	O_SetVertexDeclaration(d, g_impFarDecl);
	O_SetStreamSource(d, 0, g_impQuad, 0, 8);
	O_SetIndices(d, g_impQuadIdx);
	for (int s = 12; s <= 13; s++) {
		O_SetSamplerState(d, s, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP); O_SetSamplerState(d, s, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
		O_SetSamplerState(d, s, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR); O_SetSamplerState(d, s, D3DSAMP_MINFILTER, D3DTEXF_LINEAR); O_SetSamplerState(d, s, D3DSAMP_MIPFILTER, D3DTEXF_LINEAR);
		O_SetSamplerState(d, s, D3DSAMP_SRGBTEXTURE, FALSE);
	}
	auto viewport = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const D3DVIEWPORT9*)>(DEV_SetViewport);
	auto draw = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DPRIMITIVETYPE, INT, UINT, UINT, UINT, UINT)>(DEV_DrawIndexedPrimitive);
	int draws = 0, placed = 0; HRESULT last = S_OK;
	// part 0: the strip in the world's projection and range (only with one); part 1: beyond it in the far land's
	for (int part = stripEnd > 0.0f ? 0 : 1; part < 2; part++) {
		const bool strip = part == 0;
		const D3DMATRIX& P = strip ? g_fr.proj : g_fr.farProj;
		D3DMATRIX vp; MatMul(V, P, vp);
		const float m[4][4] = { { vp._11, vp._21, vp._31, vp._41 }, { vp._12, vp._22, vp._32, vp._42 }, { vp._13, vp._23, vp._33, vp._43 }, { vp._14, vp._24, vp._34, vp._44 } };
		memcpy(c, m, sizeof m);
		c[5][3] = strip || stripEnd <= 0.0f ? worldEnd : stripEnd;
		c[6][1] = P._22 * 0.5f * (float)S.vp.Height;
		c[6][3] = strip ? stripEnd : 0.0f;
		O_SetVSConst(d, VS_BORROWED_FROM, &c[0][0], 10);
		D3DVIEWPORT9 port = S.vp;
		if (!strip) { port.MinZ = g_fr.farMinZ; port.MaxZ = g_fr.farMaxZ; }
		viewport(d, &port);
		for (int pg = 0; pg < g_impPagesCount && pg < IMP_PAGES; pg++) {
			const int start = g_impRange[pg][0], count = g_impRange[pg][1];
			if (count <= 0 || !g_impPageC[pg] || !g_impPageN[pg] || start + count > g_impN) continue;
			O_SetTexture(d, 12, g_impPageC[pg]); O_SetTexture(d, 13, g_impPageN[pg]);
			O_SetStreamSource(d, 1, g_impInst, (UINT)start * (UINT)sizeof(ImpInst), (UINT)sizeof(ImpInst));
			d->SetStreamSourceFreq(0, D3DSTREAMSOURCE_INDEXEDDATA | (UINT)count);
			d->SetStreamSourceFreq(1, D3DSTREAMSOURCE_INSTANCEDATA | 1u);
			last = draw(d, D3DPT_TRIANGLELIST, 0, 0, 4, 0, 2);
			draws++; if (!strip) placed += count;
		}
	}
	viewport(d, &S.vp);
	// back to what the client had
	d->SetStreamSourceFreq(0, 1); d->SetStreamSourceFreq(1, 1);
	O_SetStreamSource(d, 1, nullptr, 0, 0);
	O_SetStreamSource(d, 0, S.vb0, S.offset0, S.stride0);
	O_SetIndices(d, S.ib);
	if (S.decl) O_SetVertexDeclaration(d, S.decl); else O_SetFVF(d, S.fvf);
	O_SetVertexShader(d, S.vs); O_SetPixelShader(d, S.ps);
	O_SetTexture(d, 12, nullptr); O_SetTexture(d, 13, nullptr);
	O_SetPSConst(d, 49, &psKept[0][0], 7);
	VsGiveBack(d);
	for (int i = 0; i < NS; i++) O_SetRenderState(d, STATES[i], kept[i]);
	if (g_impFarDraws++ == 0 || (g_frame % 1800) == 0)
		Log("impostor: pictures in frame %ld - %d draws for %d placements on %d of %d pages (last %#lx); the client's world ends %.0f yards deep%s; fog %g..%g yards, the far land's haze length %g",
			g_frame, draws, placed, g_impPagesIn, g_impPagesCount, last, worldEnd, stripEnd > 0.0f ? ", in its range up to the cover's end (near side past the slices)" : "", p[1][0], p[1][1], p[5][3]);
	if (g_farTune[19] > 0.0f && g_farTune[15] > 0.5f && g_impFarDraws == 1)
		Log("impostor: NOTE [far] mapKeep %g caps the far land's fog where the map has colour - the pictures do not take that cap ([fog] atmo sets it 0)", g_farTune[19]);
}
// ---- impostors, phase 4: zone A, the pictures under the client's fading models ----
// Where the client fades a model out by its distance (0x683F80: up to 7 yards of radius, the fade lengths and
// distances at 0x810194 as ObjectsReach leaves them) or has dropped it, its picture stands on the ground in the
// world's range: drawn before the client's first model and opaque, so that the fading model blended over it gives
// a * model + (1 - a) * picture (the client draws a fading model into the depth alone first, then its colour with
// SRCALPHA / INVSRCALPHA - run p0a). For that the picture writes the depth of its own surface (the depth page) a
// yard behind the model's: the model wins the depth test where it has a surface, the picture stays where it has
// none. Lit with the client's own light for models (Model2.bls, the vertex shader of a lit tree: colour =
// c28 * SH(the normal in view axes) + c29, see ImpLightTake), fogged as the terrain round it (the owner,
// 2026-10-15: "the same fog blending as terrain"): the device's linear fog over the view depth, start and end as
// the device has them.
static IDirect3DVertexShader9* g_impNearVS; static IDirect3DPixelShader9* g_impNearPS;
static bool g_impNearBroken; static long g_impNearDraws;
static float g_impLight[9][4];              // c10..c16, c28, c29 of the last lit model out of doors
static long g_impLightFrame = -1;           // ... from which frame (-1: none yet - the land's light stands in, see ImpNear)
static DWORD g_impLightOp = D3DTOP_MODULATE;    // how that model's first texture stage mixed texture and light
// [test] impCycle: which window the clock is in (0 pictures drawn, 1 not; -1 no cycle)
static int ImpCycleNow() {
	if (g_testImpCycle <= 0 || !g_imp) return -1;
	SYSTEMTIME now; GetLocalTime(&now);
	return ((now.wMinute * 60 + now.wSecond) / g_testImpCycle) % 2;
}
static bool ImpVs20() { return g_testImpVs20 && !g_testImpFadeAB && ImpCycleNow() == 1; }
static bool ImpCycleHides() { return !g_testImpFadeAB && ImpCycleNow() == 1; }     // a window without pictures
// [impostor] shortFade (decision 10 A): the radius classes whose fading models have pictures under them - those
// with a top (0.5 / 2.5 / 7 yards) not below minSize, while the pictures are drawn. The others keep the long fade:
// with nothing under them, a short one would let them pop out.
static unsigned ImpShortMask() {
	if (!g_imp || g_paused || !g_impShortFade || (g_impTest > 0 && g_impTest != 3) || g_impPagesIn <= 0 || g_impNearBroken || ImpCycleNow() == 1) return 0;   // (with impFadeAB the odd windows are B)
	static const float TOP[3] = { 0.5f, 2.5f, 7.0f };
	unsigned m = 0;
	for (int i = 0; i < 3; i++) if (g_impMinSize <= TOP[i]) m |= 1u << i;
	return m;
}
static void ImpNearRelease() {
	if (g_impNearVS) { g_impNearVS->Release(); g_impNearVS = nullptr; }
	if (g_impNearPS) { g_impNearPS->Release(); g_impNearPS = nullptr; }
	g_impNearBroken = false; g_impNearDraws = 0;
}
static bool ImpNearInit(IDirect3DDevice9* d) {
	if (g_impNearBroken) return false;
	if (g_impNearVS && g_impNearPS) return true;
	size_t n = 0;
	DWORD* vs = (DWORD*)LoadFile("cmproxy_imp_near_vs.bin", &n);
	DWORD* ps = (DWORD*)LoadFile("cmproxy_imp_near_ps.bin", &n);
	HRESULT h[2] = { E_FAIL, E_FAIL };
	if (vs && ps) {
		h[0] = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const DWORD*, IDirect3DVertexShader9**)>(DEV_CreateVertexShader)(d, vs, &g_impNearVS);
		h[1] = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const DWORD*, IDirect3DPixelShader9**)>(DEV_CreatePixelShader)(d, ps, &g_impNearPS);
	}
	free(vs); free(ps);
	Log("impostor: zone A pictures - vertex shader %#lx, pixel shader %#lx%s", h[0], h[1], vs && ps ? "" : " (cmproxy_imp_near_vs.bin / _ps.bin missing)");
	if (FAILED(h[0]) || FAILED(h[1])) { ImpNearRelease(); g_impNearBroken = true; return false; }
	return true;
}
// At a draw of the client's (after ImpPass): the light of the first lit model out of doors in the frame - its
// light from the land's direction with the land's ambient colour in the even part (ModelLight; a room's light
// differs there), a lit part (c28 1, c29 0) - and its first stage's way of mixing texture and light.
static void ImpLightTake(IDirect3DDevice9* d) {
	if (!g_imp || g_impLightFrame == g_frame || !S.vs || !S.vsLit || S.vp.MinZ != 0.0f || S.vp.MaxZ < 0.93f || S.vp.MaxZ > 0.95f) return;
	if (g_vsConst[28][0] < 0.5f || g_vsConst[29][0] > 0.5f) return;
	float cs = 0.0f, miss = 9.0f;
	if (ModelLight(&cs, &miss) != 1 || miss > 0.05f) return;
	memcpy(g_impLight[0], g_vsConst[10], 7 * sizeof g_vsConst[0]);
	memcpy(g_impLight[7], g_vsConst[28], sizeof g_vsConst[0]); memcpy(g_impLight[8], g_vsConst[29], sizeof g_vsConst[0]);
	DWORD op = D3DTOP_MODULATE, a1 = 0, a2 = 0, op1 = 0, b1 = 0, b2 = 0;
	if (FAILED(d->GetTextureStageState(0, D3DTSS_COLOROP, &op))) op = D3DTOP_MODULATE;
	static int told;
	if ((g_impLightFrame < 0 || op != g_impLightOp) && told < 6) {
		told++;
		d->GetTextureStageState(0, D3DTSS_COLORARG1, &a1); d->GetTextureStageState(0, D3DTSS_COLORARG2, &a2);
		d->GetTextureStageState(1, D3DTSS_COLOROP, &op1); d->GetTextureStageState(1, D3DTSS_COLORARG1, &b1); d->GetTextureStageState(1, D3DTSS_COLORARG2, &b2);
		Log("impostor: the models' light out of doors (frame %ld): c10 %.3f %.3f %.3f %.3f, c11 %.3f %.3f %.3f %.3f, c12 %.3f %.3f %.3f %.3f, c16 %.3f %.3f %.3f; c28 %.2f, c29 %.2f; stage 0 op %lu (%lu, %lu), stage 1 op %lu (%lu, %lu) - 1 off, 4 modulate, 5 times 2, 6 times 4; 0 diffuse, 1 current, 2 texture",
			g_frame, g_impLight[0][0], g_impLight[0][1], g_impLight[0][2], g_impLight[0][3], g_impLight[1][0], g_impLight[1][1], g_impLight[1][2], g_impLight[1][3],
			g_impLight[2][0], g_impLight[2][1], g_impLight[2][2], g_impLight[2][3], g_impLight[6][0], g_impLight[6][1], g_impLight[6][2], g_impLight[7][0], g_impLight[8][0], op, a1, a2, op1, b1, b2);
	}
	g_impLightOp = op; g_impLightFrame = g_frame;
}
// The pictures of zone A, a draw per atlas page, in the world's range (only in a frame with the world).
static void ImpNear(IDirect3DDevice9* d, const float cam[3]) {
	if (g_impPagesIn <= 0 || !ImpFarInit(d) || !ImpNearInit(d)) return;
	// the client's rule for its models (0x683F80): fade lengths and distances as they stand now, and the render distance
	float L[3] = { 10.0f, 25.0f, 50.0f }, D[3] = { 50.0f, 125.0f, 200.0f }, clip = 2000.0f;
	if (ObjectsKnown()) {
		__try { for (int i = 0; i < 3; i++) { L[i] = ((const float*)0x810194)[i]; D[i] = ((const float*)0x8101A0)[i]; } clip = HorizonVar()[-1]; } __except (EXCEPTION_EXECUTE_HANDLER) {}
	}
	const float worldEnd = ImpWorldEnd();
	const D3DMATRIX& V = g_fr.view; const D3DMATRIX& P = g_fr.proj;
	D3DMATRIX vp; MatMul(V, P, vp);
	float c[12][4] = {
		{ vp._11, vp._21, vp._31, vp._41 }, { vp._12, vp._22, vp._32, vp._42 }, { vp._13, vp._23, vp._33, vp._43 }, { vp._14, vp._24, vp._34, vp._44 },   // c200..: camera-relative world -> clip (the world's)
		{ cam[0] - g_impAt[0], cam[1] - g_impAt[1], cam[2], 1.0f / 2048.0f },        // c204: the camera less the list's origin; one texel of a colour page
		{ V._13, V._23, V._33, worldEnd },                                          // c205: the line of sight; where the client's world ends on it
		{ L[0], L[1], L[2], clip },                                                 // c206: the fade lengths; the render distance
		{ D[0], D[1], D[2], g_impReach },                                           // c207: the distances; how far
		{ P._22 * 0.5f * (float)S.vp.Height, 0.75f, g_impTest == 3 ? 1.0f : 0.0f, 0.0f },   // c208: pixels across per yard at 1 yard of depth; the least radius in pixels; test 3
		{ V._11, V._21, V._31, 0.0f }, { V._12, V._22, V._32, 0.0f }, { V._13, V._23, V._33, 0.0f } };   // c209..c211: world -> view axes (the client's light is there)
	// the light: the models' (ImpLightTake, the last frame's), else the land's laid out the same way - its direction
	// in view axes times its colour, the even part its ambient colour plus 0.392 times that (see ModelLight)
	float sh[9][4] = {};
	const bool taken = g_impLightFrame >= 0;
	if (taken) memcpy(sh, g_impLight, sizeof sh);
	else {
		const D3DLIGHT9& S0 = g_fr.sun;
		float l = sqrtf(S0.Direction.x * S0.Direction.x + S0.Direction.y * S0.Direction.y + S0.Direction.z * S0.Direction.z); if (l < 1e-6f) l = 1.0f;
		const float w[3] = { -S0.Direction.x / l, -S0.Direction.y / l, -S0.Direction.z / l };
		float v[3]; for (int j = 0; j < 3; j++) v[j] = w[0] * V.m[0][j] + w[1] * V.m[1][j] + w[2] * V.m[2][j];
		const float dif[3] = { S0.Diffuse.r, S0.Diffuse.g, S0.Diffuse.b }, amb[3] = { S0.Ambient.r, S0.Ambient.g, S0.Ambient.b };
		for (int k = 0; k < 3; k++) { for (int j = 0; j < 3; j++) sh[k][j] = v[j] * dif[k]; sh[k][3] = amb[k] + 0.392f * dif[k]; }
		sh[7][0] = sh[7][1] = sh[7][2] = sh[7][3] = 1.0f;
	}
	const float mul = g_impLightOp == D3DTOP_MODULATE4X ? 4.0f : g_impLightOp == D3DTOP_MODULATE2X ? 2.0f : 1.0f;
	float fl[6][4]; ImpFarLightFog(fl, cam[2]);
	const bool rangeFog = S.rs[D3DRS_RANGEFOGENABLE] != 0;
	float pc[14][4] = {
		{ g_impFogTest ? 1.0f : 0.0f, 0, 0, 0 },                                    // c49: the fog self-test
		{ fl[0][0], fl[0][1], fl[0][2], 0 },                                        // c50: the fog's colour
		{ fl[1][0], fl[1][1], rangeFog ? 1.0f : 0.0f, 0 },                          // c51: its start and end as the device has them; range fog
		{ P._33, P._43, S.vp.MinZ, S.vp.MaxZ - S.vp.MinZ },                         // c52: depth = MinZ + (MaxZ - MinZ) (P33 + P43 / view depth)
		{ 1.0f, mul, 0, 0 } };                                                      // c53: yards behind the model's surface; the stage's factor
	memcpy(pc[5], sh, sizeof sh);                                                   // c54..c62: c10..c16, c28, c29
	static const D3DRENDERSTATETYPE STATES[] = { D3DRS_ZENABLE, D3DRS_ZWRITEENABLE, D3DRS_ZFUNC, D3DRS_ALPHABLENDENABLE, D3DRS_ALPHATESTENABLE, D3DRS_FOGENABLE,
		D3DRS_CULLMODE, D3DRS_COLORWRITEENABLE, D3DRS_STENCILENABLE, D3DRS_SCISSORTESTENABLE, D3DRS_FILLMODE, D3DRS_SRGBWRITEENABLE, D3DRS_CLIPPLANEENABLE };
	static const DWORD OURS[] = { D3DZB_TRUE, TRUE, D3DCMP_LESSEQUAL, FALSE, FALSE, FALSE, D3DCULL_NONE, 0xF, FALSE, FALSE, D3DFILL_SOLID, FALSE, 0 };
	const int NS = sizeof STATES / sizeof STATES[0];
	DWORD kept[sizeof STATES / sizeof STATES[0]];
	for (int i = 0; i < NS; i++) { if (FAILED(d->GetRenderState(STATES[i], &kept[i]))) kept[i] = S.rs[STATES[i]]; O_SetRenderState(d, STATES[i], OURS[i]); }
	float psKept[14][4];
	if (FAILED(d->GetPixelShaderConstantF(49, &psKept[0][0], 14))) memset(psKept, 0, sizeof psKept);
	VsBorrow(d);
	O_SetVSConst(d, VS_BORROWED_FROM, &c[0][0], 12);
	O_SetPSConst(d, 49, &pc[0][0], 14);
	O_SetVertexShader(d, g_impNearVS); O_SetPixelShader(d, g_impNearPS);
	O_SetVertexDeclaration(d, g_impFarDecl);
	O_SetStreamSource(d, 0, g_impQuad, 0, 8);
	O_SetIndices(d, g_impQuadIdx);
	for (int s = 12; s <= 13; s++) {
		O_SetSamplerState(d, s, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP); O_SetSamplerState(d, s, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
		O_SetSamplerState(d, s, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR); O_SetSamplerState(d, s, D3DSAMP_MINFILTER, D3DTEXF_LINEAR); O_SetSamplerState(d, s, D3DSAMP_MIPFILTER, D3DTEXF_LINEAR);
		O_SetSamplerState(d, s, D3DSAMP_SRGBTEXTURE, FALSE);
	}
	auto draw = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DPRIMITIVETYPE, INT, UINT, UINT, UINT, UINT)>(DEV_DrawIndexedPrimitive);
	int draws = 0, placed = 0; HRESULT last = S_OK;
	for (int pg = 0; pg < g_impPagesCount && pg < IMP_PAGES; pg++) {
		const int start = g_impRange[pg][0], count = g_impRange[pg][1];
		if (count <= 0 || !g_impPageC[pg] || !g_impPageN[pg] || start + count > g_impN) continue;
		O_SetTexture(d, 12, g_impPageC[pg]); O_SetTexture(d, 13, g_impPageN[pg]);
		O_SetStreamSource(d, 1, g_impInst, (UINT)start * (UINT)sizeof(ImpInst), (UINT)sizeof(ImpInst));
		d->SetStreamSourceFreq(0, D3DSTREAMSOURCE_INDEXEDDATA | (UINT)count);
		d->SetStreamSourceFreq(1, D3DSTREAMSOURCE_INSTANCEDATA | 1u);
		last = draw(d, D3DPT_TRIANGLELIST, 0, 0, 4, 0, 2);
		draws++; placed += count;
	}
	// back to what the client had
	d->SetStreamSourceFreq(0, 1); d->SetStreamSourceFreq(1, 1);
	O_SetStreamSource(d, 1, nullptr, 0, 0);
	O_SetStreamSource(d, 0, S.vb0, S.offset0, S.stride0);
	O_SetIndices(d, S.ib);
	if (S.decl) O_SetVertexDeclaration(d, S.decl); else O_SetFVF(d, S.fvf);
	O_SetVertexShader(d, S.vs); O_SetPixelShader(d, S.ps);
	O_SetTexture(d, 12, nullptr); O_SetTexture(d, 13, nullptr);
	O_SetPSConst(d, 49, &psKept[0][0], 14);
	VsGiveBack(d);
	for (int i = 0; i < NS; i++) O_SetRenderState(d, STATES[i], kept[i]);
	if (g_impNearDraws++ == 0 || (g_frame % 1800) == 0)
		Log("impostor: zone A in frame %ld - %d draws over %d placements (last %#lx); fade %.0f/%.0f/%.0f over %.0f/%.0f/%.0f, world end %.0f; light %s (stage op %lu), fog %g..%g%s",
			g_frame, draws, placed, last, D[0], D[1], D[2], L[0], L[1], L[2], worldEnd, taken ? "of the models" : "of the land (no lit model seen yet)", g_impLightOp,
			fl[1][0], fl[1][1], rangeFog ? " by distance (range fog)" : " by view depth");
}
// ---- impostors, decision 8: the largest buildings as the geometry of their outside ----
// The owner, 2026-10-19 ("real 3D shape"): a picture of a building a kilometre across (Stormwind) is off by up to a
// hundred yards wherever the camera is not where it was baked from, so the buildings placed with a radius of 150
// yards or more come as geometry (tools\impostor\bake\farmesh.py, cmproxy_farmesh_<map>.bin): the groups lit from
// outside, their opaque batches, each corner with its normal and the colour of its texture round it. The list thread
// takes them out of the pictures' list (ImpList); here they are drawn where they lie behind the end of the client's
// world, in the far land's projection and depth range, lit and fogged as the far land (imp_mesh_ps.hlsl has
// far_ps.hlsl's formula) and cut off by the pixel where the client's world ends - in front of that the client draws
// the building itself. A mesh goes into the card (default pool) when a placement of it is first in sight, one mesh a
// frame; a Reset takes them and they come again the same way. Their doodads (trees, lamps) are not part of it.
enum { IMP_MESHES = 256, IMP_MESH_DRAWS = 64 };
struct ImpMeshRec { DWORD v0, vn, i0, in; float lo[3], hi[3], radius, spare; };    // the file's per mesh (48 bytes)
static ImpMeshRec g_impMeshRec[IMP_MESHES]; static int g_impMeshCount, g_impMeshMap = -1;   // the file's table, of which map
static long long g_impMeshVAt, g_impMeshIAt;                                               // where in the file the corners and the indices begin
static IDirect3DVertexBuffer9* g_impMeshVB[IMP_MESHES]; static IDirect3DIndexBuffer9* g_impMeshIB[IMP_MESHES];
static bool g_impMeshFailed[IMP_MESHES];
static IDirect3DVertexShader9* g_impMeshVS; static IDirect3DPixelShader9* g_impMeshPS; static IDirect3DVertexDeclaration9* g_impMeshDecl;
static bool g_impMeshBroken; static long g_impMeshDraws; static double g_impMeshBytes; static int g_impMeshIn;
static void ImpMeshBuffersRelease() {
	for (int i = 0; i < IMP_MESHES; i++) {
		if (g_impMeshVB[i]) { g_impMeshVB[i]->Release(); g_impMeshVB[i] = nullptr; }
		if (g_impMeshIB[i]) { g_impMeshIB[i]->Release(); g_impMeshIB[i] = nullptr; }
		g_impMeshFailed[i] = false;
	}
	g_impMeshBytes = 0.0; g_impMeshIn = 0;
}
static void ImpMeshRelease() {
	ImpMeshBuffersRelease();
	if (g_impMeshVS) { g_impMeshVS->Release(); g_impMeshVS = nullptr; }
	if (g_impMeshPS) { g_impMeshPS->Release(); g_impMeshPS = nullptr; }
	if (g_impMeshDecl) { g_impMeshDecl->Release(); g_impMeshDecl = nullptr; }
	g_impMeshBroken = false; g_impMeshDraws = 0; g_impMeshMap = -1; g_impMeshCount = 0;
}
// The table of the map's far meshes when the map is new (the buffers of the last map go).
static bool ImpMeshTable(int map) {
	if (map == g_impMeshMap) return g_impMeshCount > 0;
	ImpMeshBuffersRelease(); g_impMeshMap = map; g_impMeshCount = 0;
	char name[40], path[MAX_PATH]; snprintf(name, sizeof name, "cmproxy_farmesh_%d.bin", map); snprintf(path, sizeof path, "%s%s", g_dir, name);
	FILE* f = fopen(path, "rb");
	DWORD h[8] = {};
	bool ok = f && fread(h, 4, 8, f) == 8 && memcmp(h, "CMFM", 4) == 0 && h[1] == 1 && (int)h[2] == map && h[3] > 0 && h[3] <= IMP_MESHES;
	ok = ok && _fseeki64(f, 32 + 4LL * h[4], SEEK_SET) == 0 && fread(g_impMeshRec, sizeof(ImpMeshRec), h[3], f) == h[3];
	for (unsigned i = 0; ok && i < h[3]; i++)
		ok = (unsigned long long)g_impMeshRec[i].v0 + g_impMeshRec[i].vn <= h[5] && (unsigned long long)g_impMeshRec[i].i0 + g_impMeshRec[i].in <= h[6] && g_impMeshRec[i].in % 3 == 0;
	if (f) fclose(f);
	if (!ok) { Log("impostor: %s%s is not a far mesh file of map %d this proxy reads (CMFM version 1, at most %d meshes) - those buildings stay away", g_dir, name, map, IMP_MESHES); return false; }
	g_impMeshCount = (int)h[3];
	g_impMeshVAt = 32 + 4LL * h[4] + (long long)sizeof(ImpMeshRec) * h[3]; g_impMeshIAt = g_impMeshVAt + 28LL * h[5];
	Log("impostor: %s - %d far meshes, %u corners, %u triangles", name, g_impMeshCount, h[5], h[6] / 3);
	return true;
}
// One mesh out of the file into the card (default pool, 32-bit indices).
static bool ImpMeshLoad(IDirect3DDevice9* d, int slot) {
	const ImpMeshRec& r = g_impMeshRec[slot];
	auto cvb = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, DWORD, DWORD, D3DPOOL, IDirect3DVertexBuffer9**, HANDLE*)>(DEV_CreateVertexBuffer);
	auto cib = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, DWORD, D3DFORMAT, D3DPOOL, IDirect3DIndexBuffer9**, HANDLE*)>(DEV_CreateIndexBuffer);
	char path[MAX_PATH]; snprintf(path, sizeof path, "%scmproxy_farmesh_%d.bin", g_dir, g_impMeshMap);
	LARGE_INTEGER t0, t1, fq; QueryPerformanceCounter(&t0);
	FILE* f = fopen(path, "rb");
	IDirect3DVertexBuffer9* vb = nullptr; IDirect3DIndexBuffer9* ib = nullptr;
	bool ok = f && r.vn > 0 && r.in > 0
		&& SUCCEEDED(cvb(d, r.vn * 28, D3DUSAGE_WRITEONLY, 0, D3DPOOL_DEFAULT, &vb, nullptr)) && vb
		&& SUCCEEDED(cib(d, r.in * 4, D3DUSAGE_WRITEONLY, D3DFMT_INDEX32, D3DPOOL_DEFAULT, &ib, nullptr)) && ib;
	void* p = nullptr;
	if (ok) {
		ok = SUCCEEDED(vb->Lock(0, 0, &p, 0)) && p;
		if (ok) { ok = _fseeki64(f, g_impMeshVAt + 28LL * r.v0, SEEK_SET) == 0 && fread(p, 28, r.vn, f) == r.vn; vb->Unlock(); }
	}
	if (ok) {
		p = nullptr; ok = SUCCEEDED(ib->Lock(0, 0, &p, 0)) && p;
		if (ok) { ok = _fseeki64(f, g_impMeshIAt + 4LL * r.i0, SEEK_SET) == 0 && fread(p, 4, r.in, f) == r.in; ib->Unlock(); }
	}
	if (f) fclose(f);
	QueryPerformanceCounter(&t1); QueryPerformanceFrequency(&fq);
	if (!ok) {
		if (vb) vb->Release();
		if (ib) ib->Release();
		g_impMeshFailed[slot] = true;
		Log("impostor: far mesh %d (%u corners, %u triangles) could not be put into the card - it stays away", slot, r.vn, r.in / 3);
		return false;
	}
	g_impMeshVB[slot] = vb; g_impMeshIB[slot] = ib; g_impMeshIn++; g_impMeshBytes += 28.0 * r.vn + 4.0 * r.in;
	Log("impostor: far mesh %d in the card - %u corners, %u triangles, %.1f MB in %.1f ms; %d meshes, %.1f MB of the card's memory; free address space %.0f MB",
		slot, r.vn, r.in / 3, (28.0 * r.vn + 4.0 * r.in) / 1048576.0, (t1.QuadPart - t0.QuadPart) * 1000.0 / fq.QuadPart, g_impMeshIn, g_impMeshBytes / 1048576.0, FreeAddressSpaceMB());
	return true;
}
static bool ImpMeshInit(IDirect3DDevice9* d) {
	if (g_impMeshBroken) return false;
	if (g_impMeshVS && g_impMeshPS && g_impMeshDecl) return true;
	size_t n = 0;
	DWORD* vs = (DWORD*)LoadFile("cmproxy_imp_mesh_vs.bin", &n);
	DWORD* ps = (DWORD*)LoadFile("cmproxy_imp_mesh_ps.bin", &n);
	HRESULT h[3] = { E_FAIL, E_FAIL, E_FAIL };
	if (vs && ps) {
		h[0] = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const DWORD*, IDirect3DVertexShader9**)>(DEV_CreateVertexShader)(d, vs, &g_impMeshVS);
		h[1] = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const DWORD*, IDirect3DPixelShader9**)>(DEV_CreatePixelShader)(d, ps, &g_impMeshPS);
	}
	const bool files = vs && ps;
	free(vs); free(ps);
	const D3DVERTEXELEMENT9 el[4] = {
		{ 0, 0, D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0 },     // the corner in the WMO's own axes
		{ 0, 12, D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_NORMAL, 0 },      // its normal
		{ 0, 24, D3DDECLTYPE_UBYTE4N, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_COLOR, 0 },      // its colour (R G B A bytes)
		D3DDECL_END() };
	h[2] = d->CreateVertexDeclaration(el, &g_impMeshDecl);
	Log("impostor: far meshes - vertex shader %#lx, pixel shader %#lx, declaration %#lx%s", h[0], h[1], h[2], files ? "" : " (cmproxy_imp_mesh_vs.bin / _ps.bin missing)");
	for (int i = 0; i < 3; i++) if (FAILED(h[i])) { ImpMeshRelease(); g_impMeshBroken = true; return false; }
	return true;
}
// The far meshes of the list that lie (partly) behind the end of the client's world and in sight, a draw each.
// [far] cover's strip (2026-10-27, the mod session's review of ring-2): the client draws a building only while its near
// side lies within its slices, across the ground (FUN_006817c0) - past that, up to the buildings' end, nothing of the
// client's stands there, and a mesh in the far land's range lay behind the open far land (it writes the world's depth):
// gone since cm-376 (Stratholme, Stromgarde, Undercity ...). Such a mesh is drawn in the world's projection and range
// like ImpPictures' strip, and once more in the far land's where it reaches past the buildings' end.
static void ImpMeshes(IDirect3DDevice9* d, const float cam[3]) {
	if (!g_impMeshes || g_impMeshN <= 0 || !g_impMesh || g_impMeshBroken) return;
	if (g_testMeshCycle > 0 && g_testImpCycle <= 0 && g_impState == 1) return;     // [test] meshCycle: a window without them
	const bool test = g_impMeshTest == 1, tint = g_impMeshTest != 0;     // 1: placement check in the world's range; 2: as always, coloured by normals
	if (!test && g_fr.farFrame != g_frame) return;
	if (!ImpMeshTable(g_impMap) || !ImpMeshInit(d)) return;
	const float worldEnd = ImpWorldEnd(), stripEnd = test ? 0.0f : CoverStripEnd(worldEnd);
	const D3DMATRIX& V = g_fr.view; const D3DMATRIX& P = test ? g_fr.proj : g_fr.farProj;
	const float camO[3] = { cam[0] - g_impAt[0], cam[1] - g_impAt[1], cam[2] };
	const float rgt[3] = { V._11, V._21, V._31 }, up[3] = { V._12, V._22, V._32 }, fwd[3] = { V._13, V._23, V._33 };
	float h[2]; CoverLineH(V, h);
	const float ex = sqrtf(P._11 * P._11 + 1.0f), ey = sqrtf(P._22 * P._22 + 1.0f);
	// which to draw (a mesh not in the card yet goes in - one a frame); in which of the two ranges
	int pick[IMP_MESH_DRAWS]; float place[IMP_MESH_DRAWS][3][4]; bool inWorld[IMP_MESH_DRAWS], inFar[IMP_MESH_DRAWS];
	int np = 0, beyond = 0, inside = 0, aside = 0, waiting = 0, strip = 0; bool loaded = false;
	for (int i = 0; i < g_impMeshN && np < IMP_MESH_DRAWS; i++) {
		const ImpMeshInst& mi = g_impMesh[i];
		if (mi.slot < 0 || mi.slot >= g_impMeshCount || g_impMeshFailed[mi.slot]) continue;
		const ImpMeshRec& r = g_impMeshRec[mi.slot];
		float R[3][3]; ImpTurn(mi.a, R);
		float t[3], mid[3];
		const float bm[3] = { (r.lo[0] + r.hi[0]) * 0.5f * mi.s, (r.lo[1] + r.hi[1]) * 0.5f * mi.s, (r.lo[2] + r.hi[2]) * 0.5f * mi.s };
		for (int j = 0; j < 3; j++) { t[j] = mi.o[j] - camO[j]; mid[j] = t[j] + R[j][0] * bm[0] + R[j][1] * bm[1] + R[j][2] * bm[2]; }
		const float rad = r.radius * mi.s;
		const float z = mid[0] * fwd[0] + mid[1] * fwd[1] + mid[2] * fwd[2], x = mid[0] * rgt[0] + mid[1] * rgt[1] + mid[2] * rgt[2], y = mid[0] * up[0] + mid[1] * up[1] + mid[2] * up[2];
		if (sqrtf(mid[0] * mid[0] + mid[1] * mid[1]) - rad > g_impReach) { beyond++; continue; }
		// the client lacks it: its near side across the ground past the slices, short of the buildings' end (the strip)
		const bool lacks = stripEnd > 0.0f && mid[0] * h[0] + mid[1] * h[1] - rad >= worldEnd && z - rad < stripEnd;
		if ((!test && !lacks && z + rad < worldEnd) || z + rad < 0.0f) { inside++; continue; }     // all in the client's world (it draws it there), or behind the camera
		if ((fabsf(x) * P._11 - z) / ex > rad || (fabsf(y) * P._22 - z) / ey > rad) { aside++; continue; }   // beside the picture
		if (!g_impMeshVB[mi.slot]) {
			if (loaded) { waiting++; continue; }
			loaded = true;
			if (!ImpMeshLoad(d, mi.slot)) continue;
		}
		for (int j = 0; j < 3; j++) { for (int k = 0; k < 3; k++) place[np][j][k] = R[j][k] * mi.s; place[np][j][3] = t[j]; }
		inWorld[np] = lacks; inFar[np] = !lacks || z + rad > stripEnd; strip += lacks;
		pick[np++] = mi.slot;
	}
	static long saidEmpty;
	if (!np) {
		if (g_frame - saidEmpty >= 1800) { saidEmpty = g_frame; Log("impostor: far meshes in frame %ld - none to draw of %d (%d beyond reach, %d inside the client's world, %d beside the picture, %d waiting for the card)", g_frame, g_impMeshN, beyond, inside, aside, waiting); }
		return;
	}
	float fl[6][4]; ImpFarLightFog(fl, cam[2]);
	float pc[8][4] = { { g_impFogTest ? 1.0f : 0.0f, 0, 0, 0 } };                     // c49: the fog self-test
	memcpy(pc[1], fl, sizeof fl);                                                       // c50..c55: the far land's fog and light
	pc[7][0] = worldEnd; pc[7][1] = test ? 1.0f : 0.0f; pc[7][2] = tint ? 1.0f : 0.0f;     // c56: where the client's world ends; not cut there (placement check); coloured by normals
	static const D3DRENDERSTATETYPE STATES[] = { D3DRS_ZENABLE, D3DRS_ZWRITEENABLE, D3DRS_ZFUNC, D3DRS_ALPHABLENDENABLE, D3DRS_ALPHATESTENABLE, D3DRS_FOGENABLE,
		D3DRS_CULLMODE, D3DRS_COLORWRITEENABLE, D3DRS_STENCILENABLE, D3DRS_SCISSORTESTENABLE, D3DRS_FILLMODE, D3DRS_SRGBWRITEENABLE, D3DRS_CLIPPLANEENABLE };
	static const DWORD OURS[] = { D3DZB_TRUE, TRUE, D3DCMP_LESSEQUAL, FALSE, FALSE, FALSE, D3DCULL_NONE, 0xF, FALSE, FALSE, D3DFILL_SOLID, FALSE, 0 };
	const int NS = sizeof STATES / sizeof STATES[0];
	DWORD kept[sizeof STATES / sizeof STATES[0]];
	for (int i = 0; i < NS; i++) { if (FAILED(d->GetRenderState(STATES[i], &kept[i]))) kept[i] = S.rs[STATES[i]]; O_SetRenderState(d, STATES[i], OURS[i]); }
	float psKept[8][4];
	if (FAILED(d->GetPixelShaderConstantF(49, &psKept[0][0], 8))) memset(psKept, 0, sizeof psKept);
	VsBorrow(d);
	O_SetVertexShader(d, g_impMeshVS); O_SetPixelShader(d, g_impMeshPS);
	O_SetVertexDeclaration(d, g_impMeshDecl);
	auto viewport = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const D3DVIEWPORT9*)>(DEV_SetViewport);
	auto draw = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DPRIMITIVETYPE, INT, UINT, UINT, UINT, UINT)>(DEV_DrawIndexedPrimitive);
	HRESULT last = S_OK; double tris = 0.0;
	// pass 0: the strip's in the world's projection and range, not cut at the world's end (the client has nothing there);
	// pass 1: the rest in the far land's (or the world's for the placement check), as until cm-379
	for (int pass = strip > 0 ? 0 : 1; pass < 2; pass++) {
		const bool world = pass == 0;
		D3DMATRIX vp; MatMul(V, world ? g_fr.proj : P, vp);
		const float c[4][4] = { { vp._11, vp._21, vp._31, vp._41 }, { vp._12, vp._22, vp._32, vp._42 }, { vp._13, vp._23, vp._33, vp._43 }, { vp._14, vp._24, vp._34, vp._44 } };   // c200..: camera-relative world -> clip
		O_SetVSConst(d, VS_BORROWED_FROM, &c[0][0], 4);
		pc[7][1] = test || world ? 1.0f : 0.0f;
		O_SetPSConst(d, 49, &pc[0][0], 8);
		D3DVIEWPORT9 port = S.vp;
		if (!test && !world) { port.MinZ = g_fr.farMinZ; port.MaxZ = g_fr.farMaxZ; }
		viewport(d, &port);
		for (int k = 0; k < np; k++) {
			if (world ? !inWorld[k] : !inFar[k]) continue;
			const ImpMeshRec& r = g_impMeshRec[pick[k]];
			O_SetVSConst(d, VS_BORROWED_FROM + 4, &place[k][0][0], 3);                     // c204..c206: the placement's rows
			O_SetStreamSource(d, 0, g_impMeshVB[pick[k]], 0, 28);
			O_SetIndices(d, g_impMeshIB[pick[k]]);
			last = draw(d, D3DPT_TRIANGLELIST, 0, 0, r.vn, 0, r.in / 3);
			tris += r.in / 3;
		}
	}
	viewport(d, &S.vp);
	// back to what the client had
	O_SetStreamSource(d, 0, S.vb0, S.offset0, S.stride0);
	O_SetIndices(d, S.ib);
	if (S.decl) O_SetVertexDeclaration(d, S.decl); else O_SetFVF(d, S.fvf);
	O_SetVertexShader(d, S.vs); O_SetPixelShader(d, S.ps);
	O_SetPSConst(d, 49, &psKept[0][0], 8);
	VsGiveBack(d);
	for (int i = 0; i < NS; i++) O_SetRenderState(d, STATES[i], kept[i]);
	if (g_impMeshDraws++ == 0 || (g_frame % 1800) == 0)
		Log("impostor: far meshes in frame %ld - %d draws (%d of them in the cover's strip, the world's range), %.0f triangles (last %#lx) of %d in the list (%d beyond reach, %d inside the client's world, %d beside the picture, %d waiting for the card); the client's world ends %.0f yards deep%s",
			g_frame, np, strip, tris, last, g_impMeshN, beyond, inside, aside, waiting, worldEnd, test ? "; PLACEMENT CHECK: in the world's range, coloured by normals" : tint ? "; TEST: coloured by normals" : "");
}
// Once a frame, before the client's first model (see H_DrawIndexedPrimitive).
static int MapNow();
static void ImpPass(IDirect3DDevice9* d) {
	if (!g_imp || g_paused || g_impBroken || g_impFrame == g_frame || !S.vs || S.vp.MinZ != 0.0f || S.vp.MaxZ < 0.93f || S.vp.MaxZ > 0.95f) return;
	if (g_fr.worldFrame != g_frame || !HorizonVar()) return;
	g_impFrame = g_frame;
	if (g_impThread) ImpNotesOut();
	// the camera as the client has it (0xC7CF20): the world is drawn round it - its view matrix has no translation
	float cam[3] = { 0, 0, 0 };
	__try { for (int i = 0; i < 3; i++) cam[i] = ((const float*)0xC7CF20)[i]; } __except (EXCEPTION_EXECUTE_HANDLER) { return; }
	static int saidCam;
	if (saidCam < 3 && g_fr.farFrame == g_frame) {
		saidCam++;
		Log("impostor: camera %.3f %.3f %.3f (0xC7CF20), the far terrain's says %.3f %.3f %.3f", cam[0], cam[1], cam[2], g_fr.cam[0], g_fr.cam[1], g_fr.cam[2]);
	}
	const int map = MapNow();
	ImpAskMaybe(map, cam[0], cam[1]);
	ImpTake(d);
	// [test] impCycle: drawn and not drawn by turns, by the clock (with [test] impVs20 the windows without have reach 20)
	g_impState = ImpCycleNow();
	// [test] meshCycle: the far meshes alone drawn and not drawn by turns (everything else stays), timed the same way
	if (g_impState < 0 && g_testMeshCycle > 0 && g_imp) { SYSTEMTIME now; GetLocalTime(&now); g_impState = ((now.wMinute * 60 + now.wSecond) / g_testMeshCycle) % 2; }
	if (g_impState >= 0) {
		static int last = -1;
		if (g_impState != last) {
			last = g_impState;
			SYSTEMTIME now; GetLocalTime(&now);
			Log("impostor: %s from %02d:%02d:%02d (frame %ld)", g_testImpCycle <= 0 ? (g_impState ? "far meshes NOT drawn" : "far meshes drawn") : g_testImpFadeAB ? (g_impState ? "pictures with the LONG fade band (B)" : "pictures with the SHORT fade band (A)") :
				g_impState ? (g_testImpVs20 ? "pictures NOT drawn, objectsReach 20" : "pictures NOT drawn") : "pictures drawn", now.wHour, now.wMinute, now.wSecond, g_frame);
		}
		if (ImpCycleHides()) return;
	}
	const bool pictures = g_impTest <= 0 || g_impTest == 3;
	if (pictures) ImpPagesTick(d, map);
	if (g_impMap != map) return;
	const bool listed = g_impN > 0 && g_impInst;
	if (pictures) { if (listed) { ImpNear(d, cam); ImpPictures(d, cam); } ImpMeshes(d, cam); return; }
	if (!listed) return;
	if (!ImpInit(d)) return;
	// the client's rule for its models (0x683F80): fade lengths and distances as they stand now, and the render distance
	float L[3] = { 10.0f, 25.0f, 50.0f }, D[3] = { 50.0f, 125.0f, 200.0f }, clip = 2000.0f;
	if (ObjectsKnown()) {
		__try { for (int i = 0; i < 3; i++) { L[i] = ((const float*)0x810194)[i]; D[i] = ((const float*)0x8101A0)[i]; } clip = HorizonVar()[-1]; } __except (EXCEPTION_EXECUTE_HANDLER) {}
	}
	// where the client's world ends along the line of sight: its projection's far plane, or its 32 slices if that is nearer
	const D3DMATRIX& P = g_fr.proj;
	float worldEnd = P._33 > 1.0f ? -P._43 / (P._33 - 1.0f) : clip;
	const float* slice = WorldSlice();
	if (slice && *slice > 1e-6f && 32.0f / *slice < worldEnd) worldEnd = 32.0f / *slice;
	const D3DMATRIX& V = g_fr.view;
	const float fwd[3] = { V._13, V._23, V._33 };
	// the states this pass sets, read first and put back after
	static const D3DRENDERSTATETYPE STATES[] = { D3DRS_ZENABLE, D3DRS_ZWRITEENABLE, D3DRS_ZFUNC, D3DRS_ALPHABLENDENABLE, D3DRS_ALPHATESTENABLE, D3DRS_FOGENABLE,
		D3DRS_CULLMODE, D3DRS_COLORWRITEENABLE, D3DRS_STENCILENABLE, D3DRS_SCISSORTESTENABLE, D3DRS_FILLMODE, D3DRS_SRGBWRITEENABLE, D3DRS_CLIPPLANEENABLE };
	static const DWORD OURS[] = { D3DZB_TRUE, TRUE, D3DCMP_LESSEQUAL, FALSE, FALSE, FALSE, D3DCULL_NONE, 0xF, FALSE, FALSE, D3DFILL_SOLID, FALSE, 0 };
	const int NS = sizeof STATES / sizeof STATES[0];
	DWORD kept[sizeof STATES / sizeof STATES[0]];
	for (int i = 0; i < NS; i++) { if (FAILED(d->GetRenderState(STATES[i], &kept[i]))) kept[i] = S.rs[STATES[i]]; O_SetRenderState(d, STATES[i], OURS[i]); }
	VsBorrow(d);
	O_SetVertexShader(d, g_impVS); O_SetPixelShader(d, g_impPS);
	O_SetVertexDeclaration(d, g_impDecl);
	O_SetStreamSource(d, 0, g_impCorners, 0, 12);
	O_SetStreamSource(d, 1, g_impInst, 0, (UINT)sizeof(ImpInst));
	d->SetStreamSourceFreq(0, D3DSTREAMSOURCE_INDEXEDDATA | (UINT)g_impN);
	d->SetStreamSourceFreq(1, D3DSTREAMSOURCE_INSTANCEDATA | 1u);
	O_SetIndices(d, g_impIdx);
	auto draw = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DPRIMITIVETYPE, INT, UINT, UINT, UINT, UINT)>(DEV_DrawIndexedPrimitive);
	auto viewport = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const D3DVIEWPORT9*)>(DEV_SetViewport);
	// three passes: 0 the world's range, solid (zone A); 2 the same range as a wire frame round what the client draws
	// itself (test = 2 only: a solid box round the rock the camera stands on would fill the picture); 1 the far range (zone B)
	HRESULT hr[3] = { S_FALSE, S_FALSE, S_FALSE };
	static const int ORDER[3] = { 0, 2, 1 };
	for (int k = 0; k < 3; k++) {
		const int pass = ORDER[k];
		if (pass == 2 && g_impTest < 2) continue;
		if (pass == 1 && g_fr.farFrame != g_frame) continue;          // no far terrain in this frame: no far range either
		const bool farPass = pass == 1;              // (not "far": a macro of the Windows headers)
		D3DMATRIX vp; MatMul(V, farPass ? g_fr.farProj : P, vp);
		D3DVIEWPORT9 port = S.vp;
		if (farPass) { port.MinZ = g_fr.farMinZ; port.MaxZ = g_fr.farMaxZ; }
		O_SetRenderState(d, D3DRS_FILLMODE, pass == 2 ? D3DFILL_WIREFRAME : D3DFILL_SOLID);
		float c[9][4] = {
			{ vp._11, vp._21, vp._31, vp._41 }, { vp._12, vp._22, vp._32, vp._42 }, { vp._13, vp._23, vp._33, vp._43 }, { vp._14, vp._24, vp._34, vp._44 },   // c200..: camera-relative world -> clip, by columns
			{ cam[0] - g_impAt[0], cam[1] - g_impAt[1], cam[2], (float)pass },        // c204: the camera less the list's origin; which range
			{ fwd[0], fwd[1], fwd[2], worldEnd },                                     // c205: the line of sight; where the client's world ends on it
			{ L[0], L[1], L[2], clip },                                               // c206: the fade lengths; the render distance
			{ D[0], D[1], D[2], g_impReach },                                         // c207: the distances; how far
			{ (float)g_impTest, (farPass ? g_fr.farProj._22 : P._22) * 0.5f * (float)S.vp.Height, 0.75f, 0.0f } };   // c208: test; pixels across per yard of radius at 1 yard of depth; the least (half of 1.5)
		O_SetVSConst(d, VS_BORROWED_FROM, &c[0][0], 9);
		viewport(d, &port);
		hr[pass] = draw(d, D3DPT_TRIANGLELIST, 0, 0, 8, 0, 12);
	}
	viewport(d, &S.vp);
	g_impPasses++;
	// back to what the client had
	d->SetStreamSourceFreq(0, 1); d->SetStreamSourceFreq(1, 1);
	O_SetStreamSource(d, 1, nullptr, 0, 0);
	O_SetStreamSource(d, 0, S.vb0, S.offset0, S.stride0);
	O_SetIndices(d, S.ib);
	if (S.decl) O_SetVertexDeclaration(d, S.decl); else O_SetFVF(d, S.fvf);
	O_SetVertexShader(d, S.vs); O_SetPixelShader(d, S.ps);
	VsGiveBack(d);
	for (int i = 0; i < NS; i++) O_SetRenderState(d, STATES[i], kept[i]);
	if (g_impDraws++ == 0) Log("impostor: first boxes in frame %ld - %d in the list, world range %#lx, far range %#lx, wire frame %#lx; the client's world ends %.0f yards deep, fade %.0f/%.0f/%.0f over %.0f/%.0f/%.0f, render distance %.0f",
		g_frame, g_impN, hr[0], hr[1], hr[2], worldEnd, D[0], D[1], D[2], L[0], L[1], L[2], clip);
}
// After a Reset: the boxes' buffer is gone (default pool) - the thread makes the list again.
static void ImpLost() {
	if (g_impInst || g_impN) Log("impostor: Reset - the boxes' buffer goes, the list is made again");
	if (g_impMeshIn) Log("impostor: Reset - the %d far meshes in the card go, they come again when in sight", g_impMeshIn);
	ImpRelease(false);
	ImpMeshBuffersRelease();
	g_impAgain = true;
}
// [test] impCycle: each frame's time to the state it was drawn in, frames with the world only (called right after
// g_frame++ in Present). Every 1800 frames the means of that stretch, then of all so far.
static void ImpTimes(double ms) {
	static double sum[2], all[2]; static long n[2], alln[2], told; static int last = -1;
	if (g_impState < 0) { last = -1; return; }
	if (g_impState == last && ms > 0.0 && ms < 1000.0 && g_fr.worldFrame == g_frame - 1) { sum[g_impState] += ms; n[g_impState]++; }
	last = g_impState;
	if (g_frame - told >= 1800 && n[0] + n[1] > 0) {
		told = g_frame;
		for (int i = 0; i < 2; i++) { all[i] += sum[i]; alln[i] += n[i]; }
		Log("impostor cost, last stretch: %d boxes in the list (test %d): %s %.2f ms a frame (%ld frames) | %s %.2f ms (%ld); all so far: %.2f / %.2f ms (%ld / %ld frames)",
			g_impN, g_impTest, g_testImpFadeAB ? "short fade band (A)" : "drawn", n[0] ? sum[0] / n[0] : 0.0, n[0], g_testImpFadeAB ? "long (B)" : g_testImpVs20 ? "not drawn, reach 20" : "not drawn",
			n[1] ? sum[1] / n[1] : 0.0, n[1], alln[0] ? all[0] / alln[0] : 0.0, alln[1] ? all[1] / alln[1] : 0.0, alln[0], alln[1]);
		for (int i = 0; i < 2; i++) { sum[i] = 0.0; n[i] = 0; }
	}
}

// How far the zone's fog reaches ([fog] enable = 1, [fog] reach). The client works its fog out once per
// frame in 0x6CEE30: the end is the smaller of the light data's fog end (0xCE9C50, yards) and the
// camera's far distance (0xCE9B94), the start is the light data's share (0xCE9C54) of that end. From
// there it goes to Direct3D and into the models' shader - and into the client's own drawing: terrain
// chunks and doodads at or beyond the fog's end are drawn without their textures (0x6BEF30, 0x672A20
// and 0x6C0CC0 compare with 0xC62964, a copy of that end). That is why a fog thinned in Direct3D alone
// showed black mountains (run cm-117).
// So the proxy lets the client itself reckon with a longer fog: the two instructions of 0x6CEE30 that
// read the light data's fog end (at 0x6CEE36 and 0x6CEE49) are given the address of a number of the
// proxy's in place of 0xCE9C50, and that number is the light data's end times [fog] reach, renewed
// every frame. All that follows is the client's own: the cut at the render distance, the start, the
// textures. Under water the client takes another fog (a table of its own, not these two
// instructions): untouched. Off or paused, the two instructions read 0xCE9C50 again.
//
// [fog] blend (2026-10-11, the owner: "the fog distance further, but still a kind of atmospheric
// blend starting at the shorter distance, which blends with the HD tiles"). With the end, the
// start moved out too, since the client takes it as a share of the end (Durotar: 0.546, so 683
// yards in place of 228 at three times the reach): everything up to there stood clear and
// sharp, with no depth. With the blend the start stays where the game's own fog begins (times
// [fog] blendStart), and the fog grows from there to the far end, over the real terrain. For
// that the one instruction that reads the share (0x6CEE61: fld [0xCE9C54], multiplied by the
// end as cut at the render distance) is given a number of the proxy's: the start wanted
// divided by that end, renewed every frame.
static float g_fogEndOurs = 1.0e10f; // what the client reads as the light data's fog end while the switch is on
static bool g_fogPatched;            // the two instructions point at it
static float g_fogFactor = 1.0f;     // the factor last told in the log
static float g_fogShareOurs = 0.5f;  // what the client reads as the start's share of the end while [fog] blend is on
static bool g_fogSharePatched;       // the instruction at 0x6CEE61 points at it
static float g_fogBlendTold = -1.0f; // the start last told in the log
enum { FOG_CODE = 55 };              // the bytes of 0x6CEE30 that are held against build 5875 and written into
static bool FogKnown() {
	static int known = -1;
	if (known < 0) {
		// push ebp / mov ebp, esp / sub esp, 44h / fld [CE9C50] / fcomp [CE9B94] / fnstsw ax / test ah, 5 / jp +0C / mov eax, [CE9C50] / mov [CE9BD8], eax
		// jmp +0C / mov ecx, [CE9B94] / mov [CE9BD8], ecx / fld [CE9C54]
		static const unsigned char HEAD[FOG_CODE] = { 0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x44, 0xD9, 0x05, 0x50, 0x9C, 0xCE, 0x00, 0xD8, 0x1D, 0x94, 0x9B, 0xCE, 0x00, 0xDF, 0xE0,
			0xF6, 0xC4, 0x05, 0x7A, 0x0C, 0xA1, 0x50, 0x9C, 0xCE, 0x00, 0xA3, 0xD8, 0x9B, 0xCE, 0x00,
			0xEB, 0x0C, 0x8B, 0x0D, 0x94, 0x9B, 0xCE, 0x00, 0x89, 0x0D, 0xD8, 0x9B, 0xCE, 0x00, 0xD9, 0x05, 0x54, 0x9C, 0xCE, 0x00 };
		MEMORY_BASIC_INFORMATION code = {}, data = {};
		bool ok = HorizonVar() != nullptr
			&& VirtualQuery((void*)0x6CEE30, &code, sizeof code) && code.State == MEM_COMMIT && !(code.Protect & (PAGE_NOACCESS | PAGE_GUARD))
			&& memcmp((void*)0x6CEE30, HEAD, sizeof HEAD) == 0
			&& VirtualQuery((void*)0xCE9C50, &data, sizeof data) && data.State == MEM_COMMIT && (data.Protect & PAGE_READWRITE);
		known = ok ? 1 : 0;
		Log("fog: the client's reckoning of its fog %s", known ? "is where build 5875 keeps it" : "was not found (another exe): [fog] does nothing");
	}
	return known > 0;
}
// The two instructions read their fog end from there (share = false), or the one its start's share (share = true).
static bool FogPoint(const float* from, bool share = false) {
	DWORD old = 0;
	if (!VirtualProtect((void*)0x6CEE30, FOG_CODE, PAGE_EXECUTE_READWRITE, &old)) {
		static bool said;
		if (!said) { said = true; Log("fog: the client's code cannot be written (error %lu)", GetLastError()); }
		return false;
	}
	UINT_PTR at = (UINT_PTR)from;
	if (share) memcpy((void*)0x6CEE63, &at, 4);
	else { memcpy((void*)0x6CEE38, &at, 4); memcpy((void*)0x6CEE4A, &at, 4); }
	VirtualProtect((void*)0x6CEE30, FOG_CODE, old, &old);
	FlushInstructionCache(GetCurrentProcess(), (void*)0x6CEE30, FOG_CODE);
	return true;
}
static void FogReach() {
	float factor = g_fogReach < 0.2f ? 0.2f : g_fogReach > 10.0f ? 10.0f : g_fogReach;
	// [fog] blend is a fog of its own - the far end and the near start - and does not need [fog] enable
	// (the owner pressed its key with the reach switched off and saw nothing, 2026-10-11)
	bool blend = g_fogBlend && !g_paused && fabsf(factor - 1.0f) > 1e-3f;
	bool want = (g_fog && !g_paused && fabsf(factor - 1.0f) > 1e-3f) || blend;
	if (!want && !g_fogPatched) return;
	if (!g_fogPatched && !FogKnown()) return;
	if (!blend && g_fogSharePatched && FogPoint((const float*)0xCE9C54, true)) {
		g_fogSharePatched = false; g_fogBlendTold = -1.0f;
		Log("fog: its start is the game's share of its end again");
	}
	if (!want) {
		if (FogPoint((const float*)0xCE9C50)) { g_fogPatched = false; g_fogFactor = 1.0f; Log("fog: the zone's fog is the game's again"); }
		return;
	}
	g_fogEndOurs = *(const float*)0xCE9C50 * factor;    // first the number, then the instructions
	if (blend) {
		// the end as the client will take it, the start the game would have without the proxy, and the stretched fog's
		const float end = *(const float*)0xCE9C50, share = *(const float*)0xCE9C54, clip = *(const float*)0xCE9B94;
		const float cut = g_fogEndOurs < clip ? g_fogEndOurs : clip;
		const float times = g_fogBlendStart < 0.0f ? 0.0f : g_fogBlendStart > 10.0f ? 10.0f : g_fogBlendStart;
		float start = share * (end < clip ? end : clip) * times;
		if (start > share * cut) start = share * cut;        // never later than without the blend
		g_fogShareOurs = cut > 1.0f && share > 0.0f && share < 1.0f ? start / cut : share;
		if (!g_fogSharePatched && FogPoint(&g_fogShareOurs, true)) g_fogSharePatched = true;
		if (g_fogSharePatched && end > 1.0f && fabsf(start - g_fogBlendTold) > 0.25f * (g_fogBlendTold > 20.0f ? g_fogBlendTold : 20.0f)) {
			g_fogBlendTold = start;
			Log("fog: it begins at %.0f yards (the game's own start %.0f times %g; stretched without the blend it would begin at %.0f) and ends at %.0f",
				start, share * (end < clip ? end : clip), times, share * cut, cut);
		}
	}
	if (!g_fogPatched) {
		if (!FogPoint(&g_fogEndOurs)) return;
		g_fogPatched = true;
	}
	if (factor != g_fogFactor && *(const float*)0xCE9C50 > 1.0f) {     // told once the light data are there
		g_fogFactor = factor;
		Log("fog: the zone's fog reaches %g times as far (the light data's end %.0f yards counts as %.0f; the client still cuts it at its render distance)", factor, *(const float*)0xCE9C50, g_fogEndOurs);
	}
}

// [sky] cloudLod (research, 2026-10-11). The client reckons its clouds itself (0x6CFFC0, called once
// per frame from the day-and-night update 0x6D4530: a noise picture, 32 rows of it per frame, cut off
// by the light data's cloud density at 0xCE9C64) into one texture whose edge comes from a table of
// five (0x811548: 128, 256, 512, 1024, 2048) - but the console variable SkyCloudLOD takes only 0 and
// 1: its handler 0x6D1D60 cuts every higher value down to 1. With cloudLod 2..4 the proxy lets the
// handler take up to that level while it runs; the level itself is set in the game
// (/console SkyCloudLOD 3).
static int g_cloudLodNow = 1;        // the handler's upper limit as it stands
static void SkyCloudDetail() {
	int most = g_cloudLod < 1 || g_paused ? 1 : g_cloudLod > 4 ? 4 : g_cloudLod;
	if (most == g_cloudLodNow) return;
	static int known = -1;
	if (known < 0) {
		// ... cmp esi, 1 / jle +5 / mov esi, 1 / push 0 / push esi / mov ecx, 0CE98E8h
		static const unsigned char HEAD[47] = { 0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x40, 0x8B, 0x45, 0x08, 0x56, 0x57, 0x50, 0x8B, 0xFA, 0xE8, 0xED, 0x8E, 0xF7, 0xFF, 0x8B, 0xF0, 0x85, 0xF6, 0x7D,
			0x04, 0x33, 0xF6, 0xEB, 0x0A, 0x83, 0xFE, 0x01, 0x7E, 0x05, 0xBE, 0x01, 0x00, 0x00, 0x00, 0x6A, 0x00, 0x56, 0xB9, 0xE8, 0x98, 0xCE, 0x00 };
		MEMORY_BASIC_INFORMATION code = {};
		known = HorizonVar() != nullptr
			&& VirtualQuery((void*)0x6D1D60, &code, sizeof code) && code.State == MEM_COMMIT && !(code.Protect & (PAGE_NOACCESS | PAGE_GUARD))
			&& memcmp((void*)0x6D1D60, HEAD, sizeof HEAD) == 0 ? 1 : 0;
		Log("sky: the client's limit of its cloud detail %s", known ? "is where build 5875 keeps it" : "was not found (another exe): [sky] cloudLod does nothing");
	}
	if (!known) return;
	DWORD old = 0;
	if (!VirtualProtect((void*)0x6D1D60, 47, PAGE_EXECUTE_READWRITE, &old)) return;
	*(unsigned char*)0x6D1D7F = (unsigned char)most;
	*(int*)0x6D1D83 = most;
	VirtualProtect((void*)0x6D1D60, 47, old, &old);
	FlushInstructionCache(GetCurrentProcess(), (void*)0x6D1D60, 47);
	Log("sky: SkyCloudLOD is taken up to %d now (was %d): a cloud texture of up to %d pixels", most, g_cloudLodNow, 128 << most);
	g_cloudLodNow = most;
}

// Whether the draw at hand belongs to the client's horizon pass. What it tells is kept: that the
// camera is out of doors, the render distance, the far terrain's projection, where the camera is.
static bool HorizonDraw() {
	if (S.vs || S.ps || S.stride0 != 16 || !S.rs[D3DRS_FOGENABLE]) return false;
	if (*(float*)&S.rs[D3DRS_FOGSTART] != 0.0f || *(float*)&S.rs[D3DRS_FOGEND] != 1.0f) return false;
	if (S.vp.MinZ < 0.95f || S.vp.MinZ > 0.97f) return false;
	g_farSeenFrame = g_frame;
	if (S.proj._34 > 0.5f && S.proj._33 != 0.0f) g_clip = -S.proj._43 / S.proj._33 + g_overlap;
	g_fr.farFrame = g_frame; g_fr.farProj = S.proj; g_fr.farMinZ = S.vp.MinZ; g_fr.farMaxZ = S.vp.MaxZ;
	g_fr.cam[0] = -S.world._41; g_fr.cam[1] = -S.world._42; g_fr.cam[2] = -S.world._43;
	return true;
}

static IDirect3DTexture9* g_probeOne;     // one pixel, kept over time: the far ground's colour times weight, weight in alpha
static bool g_probeHas;                   // it holds something
static long g_probeFrame = -1000;         // the frame it was last fed
static void GroundProbe(IDirect3DDevice9* d);

// ---- the far ground's colour out of the continent's map (cm-347, 2026-10-14) ----
// The owner: "could the far WDL land be drawn with a colour map instead of the atmosphere colour
// alone? ... it should be recognisable from afar what the land roughly is, without the cost
// exploding." One picture per continent (Azeroth 0, Kalimdor 1), made offline by tools\farcolour.py
// from the client's own minimap pictures (a view from above of every tile: ground, trees, roofs,
// water): 64 x 64 tiles of 32 x 32 pixels, tile (tx, ty) of the file names at column tx, row ty,
// north up; DXT1 with all its mip levels (the GPU picks the coarser ones by distance itself), black
// with alpha 0 where a tile has no picture. The file is cmproxy_far_map<id>.bin (a .dds inside; the
// launchers take only .dll, .bin and .ini). Read when the far terrain first needs it on that
// continent, kept in the managed pool (a Reset leaves it alone), let go in ForgetDevice.
// Which map the client holds: the int at 0x86A2CC (build 5875). The map loader 0x6941F0 stores its
// second argument there (0x69441E mov [0x86A2CC], edi: the id its caller 0x4017CD looked up in
// Map.dbc), the world's unload 0x691B10 puts -1 back (0x691BB7). Its name stands at 0xC961A0.
static int MapNow() {
	static int known = -1;
	if (known < 0) {
		static const unsigned char SET[6] = { 0x89, 0x3D, 0xCC, 0xA2, 0x86, 0x00 };
		static const unsigned char CLEAR[10] = { 0xC7, 0x05, 0xCC, 0xA2, 0x86, 0x00, 0xFF, 0xFF, 0xFF, 0xFF };
		MEMORY_BASIC_INFORMATION a = {}, b = {}, data = {};
		known = HorizonVar() != nullptr
			&& VirtualQuery((void*)0x69441E, &a, sizeof a) && a.State == MEM_COMMIT && !(a.Protect & (PAGE_NOACCESS | PAGE_GUARD))
			&& VirtualQuery((void*)0x691BB7, &b, sizeof b) && b.State == MEM_COMMIT && !(b.Protect & (PAGE_NOACCESS | PAGE_GUARD))
			&& memcmp((void*)0x69441E, SET, sizeof SET) == 0 && memcmp((void*)0x691BB7, CLEAR, sizeof CLEAR) == 0
			&& VirtualQuery((void*)0x86A2CC, &data, sizeof data) && data.State == MEM_COMMIT && (data.Protect & PAGE_READWRITE) ? 1 : 0;
		Log("far terrain: the client's map id %s", known ? "is where build 5875 keeps it" : "was not found (another exe): no map pictures");
	}
	return known ? *(const int*)0x86A2CC : -1;
}
enum { FAR_MAPS = 2 };
static IDirect3DTexture9* g_farMap[FAR_MAPS];
static bool g_farMapTried[FAR_MAPS];
// The ground maps (2026-10-16, the owner: "build the ground texture map (256 px per tile) for the far landscape instead
// of the minimap"). The minimap pictures have the game's light, the hills' shading, trees and roofs in them, and the far
// land's colour jumped where the real terrain ends. tools\groundmap.py bakes the same layout out of what the real
// terrain is drawn with - each tile's texture layers, alpha maps and baked shadows, no light: cmproxy_far_gmap<id>.bin
// (the coarse map, as cmproxy_far_map<id>.bin) and cmproxy_far_gring<id>.bin (the ring at 256 pixels a tile). With
// [far] ground 1 (the default) they come first and the minimap's files are the fallback; the ring always of the same
// kind as the coarse map, and far_ps.hlsl lights them fully ([far] groundRelief), as the real terrain and the HD tiles.
// Twice over: Project Reforged's "World" part brings patch-E.mpq, and with it 119 of 123 sampled ground textures win
// over Turtle's own (texture.MPQ, patch-9, patch-8) - the owner: "bake them once for project reforged on and off" and
// "the module must detect whether reforged is on and use the matching maps". Files with an r (gmap<id>r,
// gring<id>r) are baked with it. The launcher switches a part off by moving its archives into Data\_packs\<id>
// (launcher packsCore.ts), where the client does not look: whether Data\patch-E.mpq lies beside the exe is what the
// client loaded at its start. Asked once.
static bool g_farGround[FAR_MAPS];    // the map picture in g_farMap is a ground map (the ring must be one too; lit fully)
static bool ReforgedGround() {
	static int known = -1;
	if (known < 0) {
		char path[MAX_PATH] = "";
		GetModuleFileNameA(nullptr, path, sizeof path);
		char* slash = strrchr(path, '\\');
		if (slash) slash[1] = 0; else path[0] = 0;
		strncat(path, "Data\\patch-E.mpq", sizeof path - strlen(path) - 1);
		const DWORD a = GetFileAttributesA(path);
		known = a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY) ? 1 : 0;
		Log("far terrain: %s %s - the ground maps of %s", path, known ? "is there" : "is not there",
			known ? "Project Reforged's ground textures (cmproxy_far_gmap<id>r.bin, gring<id>r.bin)" : "Turtle's own ground textures (cmproxy_far_gmap<id>.bin, gring<id>.bin)");
	}
	return known == 1;
}
static bool HaveFile(const char* name) {
	char path[MAX_PATH]; snprintf(path, sizeof path, "%s%s", g_dir, name);
	const DWORD a = GetFileAttributesA(path);
	return a != INVALID_FILE_ATTRIBUTES && !(a & FILE_ATTRIBUTE_DIRECTORY);
}
static float FarMapCap() {
	const float keep = g_farTune[19] < 0.0f ? 0.0f : g_farTune[19] > 1.0f ? 1.0f : g_farTune[19];
	return 1.0f - powf(keep, 1.0f / 3.0f);
}
static long g_farMapFrame = -10;      // the last frame the far terrain was drawn with a map picture (the haze and the low fog then leave it [far] mapKeep)
static IDirect3DTexture9* LoadDxt1(IDirect3DDevice9* d, const char* name) {
	size_t n = 0;
	unsigned char* f = (unsigned char*)LoadFile(name, &n);
	if (!f) { Log("far terrain: no %s%s - the ground keeps its colour there", g_dir, name); return nullptr; }
	IDirect3DTexture9* tex = nullptr;
	HRESULT hr = E_INVALIDARG;
	const DWORD* h = (const DWORD*)f;   // "DDS ", then the header: [1] 124, [2] flags, [3] height, [4] width, [7] mip levels, [20] pixel format flags, [21] FourCC
	UINT w = n >= 128 ? h[4] : 0, ht = n >= 128 ? h[3] : 0, levels = 0;
	if (n >= 128 && h[0] == 0x20534444 && h[1] == 124 && (h[20] & 4) && h[21] == MAKEFOURCC('D', 'X', 'T', '1')
		&& w >= 64 && w <= 8192 && ht >= 64 && ht <= 8192 && w % 4 == 0 && ht % 4 == 0) {
		UINT full = 1; for (UINT s = w > ht ? w : ht; s > 1; s >>= 1) full++;
		levels = (h[2] & 0x20000) && h[7] ? h[7] : 1;
		if (levels > full) levels = full;
		size_t need = 128;
		for (UINT l = 0, lw = w, lh = ht; l < levels; l++, lw = lw > 1 ? lw / 2 : 1, lh = lh > 1 ? lh / 2 : 1) need += (size_t)((lw + 3) / 4) * ((lh + 3) / 4) * 8;
		if (n >= need) hr = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, UINT, UINT, DWORD, D3DFORMAT, D3DPOOL, IDirect3DTexture9**, HANDLE*)>(DEV_CreateTexture)(
			d, w, ht, levels, 0, D3DFMT_DXT1, D3DPOOL_MANAGED, &tex, nullptr);
		const unsigned char* src = f + 128;
		for (UINT l = 0, lw = w, lh = ht; SUCCEEDED(hr) && tex && l < levels; l++, lw = lw > 1 ? lw / 2 : 1, lh = lh > 1 ? lh / 2 : 1) {
			UINT row = (lw + 3) / 4 * 8, rows = (lh + 3) / 4;           // DXT1: a row of 4x4 blocks, 8 bytes each
			D3DLOCKED_RECT lr;
			if (FAILED(tex->LockRect(l, &lr, nullptr, 0)) || !lr.pBits) { hr = E_FAIL; break; }
			for (UINT y = 0; y < rows; y++) memcpy((unsigned char*)lr.pBits + y * lr.Pitch, src + (size_t)y * row, row);
			tex->UnlockRect(l);
			src += (size_t)row * rows;
		}
		if (FAILED(hr) && tex) { tex->Release(); tex = nullptr; }
	}
	Log("far terrain: map picture %s, %ux%u (%u pixels a tile), %u levels: %#lx", name, w, ht, w / 64, levels, hr);
	free(f);
	return tex;
}
// The picture of the map the client holds now, or null (switched off, another map, no file).
static IDirect3DTexture9* FarMap(IDirect3DDevice9* d) {
	static int last = -2;
	int map = MapNow();
	if (map != last) {
		char nm[24] = "";
		if (map >= 0) { memcpy(nm, (const void*)0xC961A0, sizeof nm - 1); nm[sizeof nm - 1] = 0; }
		Log("far terrain: the client holds map %d (%s)%s", map, nm, map >= 0 && map < FAR_MAPS ? "" : " - no map picture for it");
		last = map;
	}
	if (g_farTune[15] < 0.5f || map < 0 || map >= FAR_MAPS) return nullptr;
	// [far] ground changed since the picture was loaded (the settings are read again when the ini changes): the other kind
	static bool groundWanted[FAR_MAPS];
	const bool wantGround = g_farTune[22] > 0.5f;
	if (g_farMapTried[map] && groundWanted[map] != wantGround) {
		if (g_farMap[map]) { g_farMap[map]->Release(); g_farMap[map] = nullptr; }
		g_farMapTried[map] = false;
	}
	if (!g_farMap[map] && !g_farMapTried[map]) {
		g_farMapTried[map] = true; groundWanted[map] = wantGround;
		char name[32];
		g_farGround[map] = false;
		if (wantGround) {
			snprintf(name, sizeof name, "cmproxy_far_gmap%d%s.bin", map, ReforgedGround() ? "r" : "");
			if (HaveFile(name)) g_farMap[map] = LoadDxt1(d, name);
			else Log("far terrain: no %s%s - the minimap's picture instead", g_dir, name);
			g_farGround[map] = g_farMap[map] != nullptr;
		}
		if (!g_farMap[map]) {
			snprintf(name, sizeof name, "cmproxy_far_map%d.bin", map);
			g_farMap[map] = LoadDxt1(d, name);
		}
	}
	return g_farMap[map];
}

// ---- where the far land is water (2026-10-15) ----
// The owner: "everything below sea level is always rendered as water, that is not always right". [far] sea drew
// every part of the far mesh below height 0 as sea at height 0: the .wdl knows no water, so dry basins below sea
// level (Un'Goro, Thousand Needles, Silithus, parts of Mulgore: 12,000 chunks on Kalimdor) turned into sea, and
// lakes above it never showed. cmproxy_far_water<map>.bin (tools\farwater.py, out of the .adt's liquids) says per
// point of the far mesh whether there is water and its height: a lattice of half a chunk, 2048 x 2048 L16 (0 = no
// water, else height = value / 65535 * 6000 - 2000). far_vs.hlsl reads it per corner (vertex texture fetch,
// sampler D3DVERTEXTEXTURESAMPLER1: the water grid has 0) and lifts only those corners to their water. Default
// pool through a system-memory copy (nothing of it stays in the game's address space); a Reset takes it, the next
// far draw loads it again.
static IDirect3DTexture9* g_farWater[FAR_MAPS];
static bool g_farWaterTried[FAR_MAPS];
static bool g_farWaterHoles[FAR_MAPS];   // the map marks the tiles without far land (value 1, flag 1 of its head): the dome may use it (DomeBegin)
static void FarWaterRelease() {
	for (int i = 0; i < FAR_MAPS; i++) { if (g_farWater[i]) { g_farWater[i]->Release(); g_farWater[i] = nullptr; } g_farWaterTried[i] = false; }
}
static IDirect3DTexture9* FarWater(IDirect3DDevice9* d) {
	const int map = MapNow();
	if (map < 0 || map >= FAR_MAPS) return nullptr;
	if (g_farWater[map] || g_farWaterTried[map]) return g_farWater[map];
	g_farWaterTried[map] = true;
	char name[40], path[MAX_PATH]; snprintf(name, sizeof name, "cmproxy_far_water%d.bin", map); snprintf(path, sizeof path, "%s%s", g_dir, name);
	FILE* fh = fopen(path, "rb");
	if (!fh) { Log("far terrain: no %s - below height 0 is sea, as before", name); return nullptr; }
	DWORD h[4] = {};
	auto make = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, UINT, UINT, DWORD, D3DFORMAT, D3DPOOL, IDirect3DTexture9**, HANDLE*)>(DEV_CreateTexture);
	IDirect3DTexture9* sys = nullptr; IDirect3DTexture9* def = nullptr;
	bool ok = fread(h, 4, 4, fh) == 4 && memcmp(h, "CMFW", 4) == 0 && h[1] == 1 && h[2] == 2048
		&& SUCCEEDED(make(d, 2048, 2048, 1, 0, D3DFMT_L16, D3DPOOL_SYSTEMMEM, &sys, nullptr)) && sys;
	if (ok) {
		D3DLOCKED_RECT lr;
		ok = SUCCEEDED(sys->LockRect(0, &lr, nullptr, 0)) && lr.pBits;
		for (UINT y = 0; ok && y < 2048; y++) ok = fread((BYTE*)lr.pBits + (size_t)y * lr.Pitch, 2, 2048, fh) == 2048;
		if (lr.pBits) sys->UnlockRect(0);
	}
	fclose(fh);
	HRESULT hr = E_FAIL;
	if (ok) { hr = make(d, 2048, 2048, 1, 0, D3DFMT_L16, D3DPOOL_DEFAULT, &def, nullptr); ok = SUCCEEDED(hr) && def && SUCCEEDED(d->UpdateTexture(sys, def)); }
	if (sys) sys->Release();
	if (!ok && def) { def->Release(); def = nullptr; }
	g_farWaterHoles[map] = def && (h[3] & 1);
	Log("far terrain: water map %s %s (%#lx)%s", name, def ? "in the card: water only where the .adt has some, at its own height" : "could NOT be read - below height 0 is sea, as before", hr,
		g_farWaterHoles[map] ? "; it marks the holes of the .wdl: the sea under the horizon writes no depth over dry land" : "");
	g_farWater[map] = def;
	return def;
}

// ---- the finer ring around the camera (cm-348, 2026-10-14) ----
// The owner: "make the finer ring around the camera". The continent's map has 32 pixels a tile (17
// yards a pixel), and where the far terrain begins, at the render distance, that is blurred. A second
// file per continent (cmproxy_far_ring<id>.bin, made by tools\farcolour.py --ring) holds every tile
// that has a picture at 128 pixels (4 yards a pixel), with its own mip levels down to 4 pixels: 'CMRG',
// version 1, the pixels a tile, the levels, the bytes a tile, the number of tiles; 4096 offsets (ty * 64 + tx,
// 0 = no picture); the tiles' DXT1 blocks, level by level. The proxy keeps the 15 x 15 tiles around the
// camera in one texture of 16 x 16 slots (DXT1, managed): tile (tx, ty) always in slot (tx & 15, ty & 15), so
// the shader finds it with the sampler wrapping round, and a step over a tile's border fills only the row or
// column that comes into the ring. Outside the ring, and until all its tiles are in (after a teleport: some
// frames, 40 tiles a frame), the coarse map; over the outermost tile the one fades into the other.
// Since the ground maps (2026-10-16, cmproxy_far_gring<id>[r].bin of tools\groundmap.py) the size comes out of the
// file: 128 pixels a tile and 6 levels (the minimap's, 2048 x 2048), 256 and 7 (the ground's, 4096 x 4096, 11 MB).
// Only the head and the offsets stay in memory (the ground's ring of Kalimdor is 48 MB, too much for the client's
// 32-bit address space); the tiles are read from the file when they come into the ring.
enum { RING_SLOTS = 16, RING_HALF = 7, RING_HEAD = 24 + 4096 * 4 };
struct RingFile {
	char name[40];
	bool ground;              // a ground map's ring (cmproxy_far_gring), else the minimap's
	DWORD px, levels, tileBytes;
	DWORD off[4096];
};
static RingFile* g_ringFile[FAR_MAPS];
static bool g_ringTried[FAR_MAPS];
static IDirect3DTexture9* g_ringTex;
static UINT g_ringTexPx, g_ringTexLevels;        // the slots' size and levels of the texture there is
static bool g_ringBroken;
static int g_ringSlot[RING_SLOTS][RING_SLOTS];   // which tile (ty * 64 + tx; 4096 = none, off the map) a slot holds, -1 nothing yet
static int g_ringMap = -1;                       // whose tiles the slots hold
static bool g_ringFull;                          // all of the ring was in, last frame
static unsigned char* g_ringBuf;                 // one tile, read from its file
static size_t g_ringBufSize;
static void RingForget() { for (int y = 0; y < RING_SLOTS; y++) for (int x = 0; x < RING_SLOTS; x++) g_ringSlot[y][x] = -1; g_ringFull = false; }
// The head of a ring file: 'CMRG', version 1, pixels a tile (64 .. 512), levels down to at least 4 pixels, the bytes
// a tile those make; every offset 0 or inside the file. Null and a line in the log when it is none.
static RingFile* RingOpen(const char* name, bool ground) {
	char path[MAX_PATH]; snprintf(path, sizeof path, "%s%s", g_dir, name);
	FILE* fh = fopen(path, "rb");
	if (!fh) { Log("far terrain: no %s - only the coarse map", path); return nullptr; }
	RingFile* r = (RingFile*)calloc(1, sizeof(RingFile));
	DWORD h[6] = {};
	bool ok = r && fread(h, 4, 6, fh) == 6 && memcmp(h, "CMRG", 4) == 0 && h[1] == 1 && fread(r->off, 4, 4096, fh) == 4096;
	fseek(fh, 0, SEEK_END);
	const long n = ftell(fh);
	fclose(fh);
	unsigned tiles = 0;
	if (ok) {
		r->px = h[2]; r->levels = h[3]; r->tileBytes = h[4];
		ok = (r->px == 64 || r->px == 128 || r->px == 256 || r->px == 512) && r->levels >= 1 && r->levels <= 8 && (r->px >> (r->levels - 1)) >= 4;
		DWORD need = 0;
		for (DWORD l = 0; ok && l < r->levels; l++) { const DWORD b = (r->px >> l) / 4; need += b * b * 8; }
		ok = ok && need == r->tileBytes;
		for (int i = 0; ok && i < 4096; i++) {
			if (!r->off[i]) continue;
			if (r->off[i] < RING_HEAD || (long)r->off[i] + (long)r->tileBytes > n) ok = false;
			tiles++;
		}
	}
	if (!ok) { free(r); Log("far terrain: %s is not a ring file this proxy knows - only the coarse map", path); return nullptr; }
	snprintf(r->name, sizeof r->name, "%s", name);
	r->ground = ground;
	Log("far terrain: ring file %s, %u tiles with a picture, %u pixels a tile, %u levels, %ld bytes", name, tiles, r->px, r->levels, n);
	return r;
}
// One tile into its slot, every level; src = null: transparent (no picture there, or off the map).
static bool RingUpload(int sx, int sy, const unsigned char* src) {
	static const unsigned char CLEAR[8] = { 0, 0, 0, 0, 0xFF, 0xFF, 0xFF, 0xFF };   // DXT1: both colours 0, every texel index 3 = transparent black
	for (UINT l = 0; l < g_ringTexLevels; l++) {
		const int s = (int)(g_ringTexPx >> l), b = s / 4;      // pixels and 4x4 blocks across a slot at this level
		RECT r = { sx * s, sy * s, sx * s + s, sy * s + s };
		D3DLOCKED_RECT lr;
		if (FAILED(g_ringTex->LockRect(l, &lr, &r, 0)) || !lr.pBits) return false;
		for (int y = 0; y < b; y++) {
			unsigned char* row = (unsigned char*)lr.pBits + (size_t)y * lr.Pitch;
			if (src) memcpy(row, src + (size_t)y * b * 8, (size_t)b * 8);
			else for (int x = 0; x < b; x++) memcpy(row + x * 8, CLEAR, 8);
		}
		g_ringTex->UnlockRect(l);
		if (src) src += (size_t)b * b * 8;
	}
	return true;
}
// Fills the ring around the camera's tile; true when all of it is in. cx, cy: the camera's tile.
static bool FarRing(IDirect3DDevice9* d, int map, float camX, float camY, int* cx, int* cy) {
	if (map < 0 || map >= FAR_MAPS || g_ringBroken) return false;
	const bool ground = g_farGround[map];
	if (g_ringFile[map] && g_ringFile[map]->ground != ground) { free(g_ringFile[map]); g_ringFile[map] = nullptr; g_ringTried[map] = false; if (g_ringMap == map) g_ringMap = -1; }
	if (!g_ringFile[map] && !g_ringTried[map]) {
		g_ringTried[map] = true;
		char name[40];
		if (ground) snprintf(name, sizeof name, "cmproxy_far_gring%d%s.bin", map, ReforgedGround() ? "r" : "");
		else snprintf(name, sizeof name, "cmproxy_far_ring%d.bin", map);
		g_ringFile[map] = RingOpen(name, ground);
	}
	RingFile* rf = g_ringFile[map];
	if (!rf) return false;
	if (g_ringTex && (g_ringTexPx != rf->px || g_ringTexLevels != rf->levels)) { g_ringTex->Release(); g_ringTex = nullptr; }
	if (!g_ringTex) {
		HRESULT hr = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, UINT, UINT, DWORD, D3DFORMAT, D3DPOOL, IDirect3DTexture9**, HANDLE*)>(DEV_CreateTexture)(
			d, RING_SLOTS * rf->px, RING_SLOTS * rf->px, rf->levels, 0, D3DFMT_DXT1, D3DPOOL_MANAGED, &g_ringTex, nullptr);
		Log("far terrain: ring texture %ux%u, %u levels: %#lx", RING_SLOTS * rf->px, RING_SLOTS * rf->px, rf->levels, hr);
		if (FAILED(hr) || !g_ringTex) { g_ringTex = nullptr; g_ringBroken = true; return false; }
		g_ringTexPx = rf->px; g_ringTexLevels = rf->levels;
		RingForget(); g_ringMap = -1;
	}
	if (g_ringMap != map) { RingForget(); g_ringMap = map; }
	if (g_ringBufSize < rf->tileBytes) {
		unsigned char* nb = (unsigned char*)realloc(g_ringBuf, rf->tileBytes);
		if (!nb) return false;
		g_ringBuf = nb; g_ringBufSize = rf->tileBytes;
	}
	*cx = (int)floorf((17066.6667f - camY) / 533.33333f);
	*cy = (int)floorf((17066.6667f - camX) / 533.33333f);
	FILE* fh = nullptr;                              // opened only when a tile has to be read
	int budget = 40, missing = 0, done = 0;
	for (int ty = *cy - RING_HALF; ty <= *cy + RING_HALF; ty++)
		for (int tx = *cx - RING_HALF; tx <= *cx + RING_HALF; tx++) {
			int& slot = g_ringSlot[ty & 15][tx & 15];
			const int want = tx >= 0 && tx < 64 && ty >= 0 && ty < 64 ? ty * 64 + tx : 4096;
			if (slot == want) continue;
			if (budget <= 0) { missing++; continue; }
			budget--;
			const unsigned char* src = nullptr;
			if (want < 4096 && rf->off[want]) {
				if (!fh) { char path[MAX_PATH]; snprintf(path, sizeof path, "%s%s", g_dir, rf->name); fh = fopen(path, "rb"); }
				if (fh && fseek(fh, (long)rf->off[want], SEEK_SET) == 0 && fread(g_ringBuf, 1, rf->tileBytes, fh) == rf->tileBytes) src = g_ringBuf;
				else { missing++; static bool said; if (!said) { said = true; Log("far terrain: a tile of %s could not be read", rf->name); } continue; }
			}
			if (RingUpload(tx & 15, ty & 15, src)) { slot = want; done++; }
			else { missing++; static bool said; if (!said) { said = true; Log("far terrain: a ring slot could not be written"); } }
		}
	if (fh) fclose(fh);
	const bool full = missing == 0;
	if (full && !g_ringFull) Log("far terrain: the ring around tile %d,%d of map %d is in (%d tiles this frame)", *cx, *cy, map, done);
	g_ringFull = full;
	return full;
}

// ---- the far land's cover (2026-10-26) ----
// The owner's video (flying at speed 100 over Elwynn): Stormwind's walls and cathedral drawn over the mountains in front
// of them - "the depth not rendered right" - and the same with Blackrock's building, seen from outside. The client
// draws its buildings together with its terrain, BEFORE its horizon pass, into the world's depth range 0..0.94; the far
// land (the .wdl mesh, the HD far land, the HD tiles) comes after, into 0.955..0.96, so it lies behind every building
// whatever stands nearer. Where the client has its own ground that never shows: the real terrain hides what is behind
// it. But the client makes the chunks of a tile seconds after the tile's buildings can show (a fast flight outruns it,
// and a building of a tile that is in reaches over tiles that are not), and there the mountain in front was far land.
// [far] cover = 1: in a chunk the client has not made, the far land writes its depth in the world's range - far_ps.hlsl
// and hd_ps.hlsl take it from the pixel's view depth with the world's projection (far_depth.hlsli) - so it hides the
// buildings drawn before it and the doodads drawn after it; a tile with such a chunk is drawn from 2 yards on, not from
// the far pass's own start (the client's ground is missing there too). In a chunk the client has made, everything stays
// as it was. Which chunks: the client's own table (build 5875: 64 x 64 pointers to the loaded tiles at 0xC96318, row =
// tile from world x, column = tile from world y; in a tile 256 chunk pointers from +0x278, chunk i in row i >> 4, column
// i & 15), one byte a chunk in a 1024 x 1024 picture laid out as the continent's map (row from world x, column from world
// y), read once a frame round the camera (its tile +- 5: the client makes chunks up to 61 of them from the camera's) and
// sent to the card where it changed.
static IDirect3DTexture9* g_madeTex;     // default pool, 1024 x 1024 L8: 255 where the client has made the chunk
static IDirect3DTexture9* g_madeSys;     // system memory, the same: written here, sent by UpdateTexture
static bool g_madeBroken;
static unsigned g_madeBits[4096][8];     // per tile (row * 64 + column): its 256 chunks as bits, as the picture holds them
static int g_madeWin[4] = { 0, -1, 0, -1 };   // the tiles looked at last: rows [0]..[1], columns [2]..[3]
static long g_madeFrame = -1;
static int g_madeOpen, g_madeOpenMost;    // chunks of the window the client has not made: in the last frame, the most since the last line
static bool g_coverOn;                    // the far pass of this frame covers (FarCoverConst)
static long g_coverFrame = -1;            // the frame FarCoverConst last ran in (g_coverOn, g_coverEnd hold for it)
static bool g_coverDraw;                  // the far draws at hand write the depth (CoverDraw)
static float g_coverReach;                // yards: farther off, no unmade chunk can show nearer than the world's end
static float g_coverEnd;                  // yards of view depth: how far the client draws buildings (its projection's far plane), this frame
static float g_coverTerrainEnd;           // ... and its terrain (its drawing slices), at most g_coverEnd
static IDirect3DPixelShader9* g_farCoverPS;   // far_ps.hlsl's mainCover (cmproxy_far_cover_ps.bin): writes the depth
static IDirect3DPixelShader9* g_hdCoverPS;    // hd_ps.hlsl's mainCover (cmproxy_hd_cover_ps.bin)
static void MadeLost() {
	if (g_madeTex) { g_madeTex->Release(); g_madeTex = nullptr; }
	if (g_madeSys) { g_madeSys->Release(); g_madeSys = nullptr; }
	memset(g_madeBits, 0, sizeof g_madeBits);
	g_madeWin[0] = 0; g_madeWin[1] = -1; g_madeFrame = -1; g_coverOn = false;
}
static void MadeRelease() {
	MadeLost(); g_madeBroken = false;
	if (g_farCoverPS) { g_farCoverPS->Release(); g_farCoverPS = nullptr; }
	if (g_hdCoverPS) { g_hdCoverPS->Release(); g_hdCoverPS = nullptr; }
}
// One tile's chunks out of the client's table as bits (false: the table could not be read).
static bool MadeTileBits(int a, int b, unsigned bits[8]) {
	memset(bits, 0, 8 * sizeof(unsigned));
	__try {
		void* tile = ((void**)0xC96318)[a * 64 + b];
		if (!tile) return true;
		void** ch = (void**)((BYTE*)tile + 0x278);
		for (int i = 0; i < 256; i++) if (ch[i]) bits[i >> 5] |= 1u << (i & 31);
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		return false;
	}
	return true;
}
// Once a frame, at the far pass's first draw: the picture made or brought up to date. False: no cover this frame.
static bool MadePrepare(IDirect3DDevice9* d) {
	if (!g_farCover || g_madeBroken || !HorizonVar()) return false;       // the client's table is known for build 5875 only
	if (g_madeFrame == g_frame) return g_madeTex != nullptr;
	g_madeFrame = g_frame;
	if (!g_farCoverPS) {
		size_t n = 0;
		DWORD* ps = (DWORD*)LoadFile("cmproxy_far_cover_ps.bin", &n);
		const HRESULT hp = ps ? DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const DWORD*, IDirect3DPixelShader9**)>(DEV_CreatePixelShader)(d, ps, &g_farCoverPS) : E_FAIL;
		free(ps);
		if (FAILED(hp) || !g_farCoverPS) {
			Log("far cover: no shader cmproxy_far_cover_ps.bin (%#lx) - the far land lies behind all of the world, as before", hp);
			g_farCoverPS = nullptr;
			g_madeBroken = true;
			return false;
		}
	}
	if (!g_madeTex || !g_madeSys) {
		auto make = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, UINT, UINT, DWORD, D3DFORMAT, D3DPOOL, IDirect3DTexture9**, HANDLE*)>(DEV_CreateTexture);
		MadeLost();
		g_madeFrame = g_frame;
		HRESULT h1 = make(d, 1024, 1024, 1, 0, D3DFMT_L8, D3DPOOL_DEFAULT, &g_madeTex, nullptr);
		HRESULT h2 = SUCCEEDED(h1) ? make(d, 1024, 1024, 1, 0, D3DFMT_L8, D3DPOOL_SYSTEMMEM, &g_madeSys, nullptr) : E_FAIL;
		D3DLOCKED_RECT lr;
		HRESULT h3 = SUCCEEDED(h2) ? g_madeSys->LockRect(0, &lr, nullptr, 0) : E_FAIL;
		if (SUCCEEDED(h3)) {
			for (int y = 0; y < 1024; y++) memset((BYTE*)lr.pBits + (size_t)y * lr.Pitch, 0, 1024);
			g_madeSys->UnlockRect(0);
			h3 = d->UpdateTexture(g_madeSys, g_madeTex);
		}
		if (FAILED(h1) || FAILED(h2) || FAILED(h3)) {
			Log("far cover: the chunk picture (1024 x 1024, L8) could not be made (%#lx %#lx %#lx) - the far land lies behind all of the world, as before", h1, h2, h3);
			MadeLost();
			g_madeBroken = true;
			return false;
		}
		Log("far cover: the chunk picture made (1024 x 1024, L8)");
	}
	const float camX = -S.world._41, camY = -S.world._42;                   // the far pass's world matrix is minus the camera
	const int ca = (int)floorf((17066.6667f - camX) / 533.33333f), cb = (int)floorf((17066.6667f - camY) / 533.33333f);
	const int win[4] = { ca - 5 < 0 ? 0 : ca - 5, ca + 5 > 63 ? 63 : ca + 5, cb - 5 < 0 ? 0 : cb - 5, cb + 5 > 63 ? 63 : cb + 5 };
	static int changed[242]; static unsigned bits[242][8];
	int nc = 0, open = 0;
	bool failed = false;
	for (int a = win[0]; a <= win[1] && !failed; a++)
		for (int b = win[2]; b <= win[3]; b++) {
			unsigned now[8];
			if (!MadeTileBits(a, b, now)) { failed = true; break; }
			for (int k = 0; k < 8; k++) for (unsigned v = ~now[k]; v; v &= v - 1) open++;
			if (memcmp(now, g_madeBits[a * 64 + b], sizeof now) != 0 && nc < 242) { changed[nc] = a * 64 + b; memcpy(bits[nc], now, sizeof now); nc++; }
		}
	if (failed) {
		Log("far cover: the client's table of tiles could not be read - the far land lies behind all of the world, as before");
		MadeLost();
		g_madeBroken = true;
		return false;
	}
	// what left the window: nothing made there any more
	for (int a = g_madeWin[0]; a <= g_madeWin[1]; a++)
		for (int b = g_madeWin[2]; b <= g_madeWin[3]; b++) {
			if (a >= win[0] && a <= win[1] && b >= win[2] && b <= win[3]) continue;
			static const unsigned none[8] = {};
			if (memcmp(g_madeBits[a * 64 + b], none, sizeof none) != 0 && nc < 242) { changed[nc] = a * 64 + b; memset(bits[nc], 0, sizeof bits[nc]); nc++; }
		}
	memcpy(g_madeWin, win, sizeof win);
	g_madeOpen = open;
	if (open > g_madeOpenMost) g_madeOpenMost = open;
	if (!nc) return true;
	D3DLOCKED_RECT lr;
	if (FAILED(g_madeSys->LockRect(0, &lr, nullptr, D3DLOCK_NO_DIRTY_UPDATE))) return true;     // the picture as it was; again next frame
	for (int i = 0; i < nc; i++) {
		const int a = changed[i] / 64, b = changed[i] % 64;
		for (int r = 0; r < 16; r++) {
			BYTE* row = (BYTE*)lr.pBits + (size_t)(a * 16 + r) * lr.Pitch + b * 16;
			for (int c = 0; c < 16; c++) { const int k = r * 16 + c; row[c] = (bits[i][k >> 5] >> (k & 31)) & 1u ? 255 : 0; }
		}
		memcpy(g_madeBits[changed[i]], bits[i], sizeof bits[i]);
		const RECT box = { b * 16, a * 16, b * 16 + 16, a * 16 + 16 };
		g_madeSys->AddDirtyRect(&box);
	}
	g_madeSys->UnlockRect(0);
	d->UpdateTexture(g_madeSys, g_madeTex);
	return true;
}
// For far_ps.hlsl and hd_ps.hlsl (far_depth.hlsli), at every far draw: c126 the world's projection and depth range,
// c127 the far pass's (proj: the one FarBegin made), c128 the far pass's near plane, the world's end, cover on, the
// test colours; s10 the chunk picture. With cover the far draws write the stencil's kind 0 (the land's colour, no body):
// where the far land now hides a building, the stencil must not keep the building's kind for the passes after.
static void FarCoverConst(IDirect3DDevice9* d, const D3DMATRIX& proj) {
	const D3DMATRIX& W = g_fr.proj;
	const float wRange = g_fr.worldMaxZ - g_fr.worldMinZ;
	const bool world = g_fr.worldFrame >= 0 && W._34 > 0.5f && W._33 > 1.0f && wRange > 0.5f;
	g_coverOn = world && MadePrepare(d);
	g_coverFrame = g_frame;
	const float farNear = fabsf(proj._33) > 1e-6f ? -proj._43 / proj._33 : 0.0f;
	// Two ends (2026-10-26, the owner's second picture: Stormwind over the ridges again, every chunk made). The client
	// draws its buildings as far as its projection reaches (the render distance), but its terrain only as deep as its 32
	// drawing slices (1067 yards while [world] reach is off - the addon's Real Terrain, his Config.wtf had it off): from
	// there to the render distance the far land stands in for the ground, made chunks or not. Where the real ground ends
	// is the shader's (far_depth.hlsli ChunkFarDistance, 2026-10-27): the client cuts a chunk by the distance of its
	// farthest corner along the line of sight across the ground, not by the view depth - looking down from the air the
	// view depth is the larger, and until cm-379 (view depth past the slices plus 25 yards) the far land lay in the world's
	// range on real ground there (the owner: "depth ... at the terrain in the ring"). The shader gets the slices' own end and
	// the line of sight across the ground (CoverLineH).
	g_coverEnd = world ? (W._33 > 1.0f ? -W._43 / (W._33 - 1.0f) : g_clip) : 0.0f;
	const float* slice = WorldSlice();
	g_coverTerrainEnd = slice && *slice > 1e-6f && 32.0f / *slice < g_coverEnd ? 32.0f / *slice : g_coverEnd;
	// the shader gets the slices' end itself, not held to the buildings' end: g_coverEnd is a view depth, the shader's
	// distance one across the ground - held, chunks the client draws (reach on, or a render distance under the slices)
	// opened between the two (the mod session's review of ring-2)
	const float slicesEnd = slice && *slice > 1e-6f ? 32.0f / *slice : 1.0e9f;
	float h[2]; CoverLineH(S.view, h);
	const float c[4][4] = {
		{ W._33, W._43, g_fr.worldMinZ, wRange },                                          // c126
		{ proj._33, proj._43, S.vp.MinZ, S.vp.MaxZ - S.vp.MinZ },                          // c127
		{ farNear, g_coverEnd, g_coverOn ? 1.0f : 0.0f, g_testDropLand > 0 ? -(float)g_testDropLand : (float)g_farCoverTest },   // c128
		{ slicesEnd, h[0], h[1], 0.0f },                                                   // c129: and the line of sight across the ground
	};
	O_SetPSConst(d, 126, &c[0][0], 4);
	O_SetTexture(d, 10, g_coverOn ? g_madeTex : nullptr);
	if (g_coverOn) {
		O_SetSamplerState(d, 10, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP); O_SetSamplerState(d, 10, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
		O_SetSamplerState(d, 10, D3DSAMP_MAGFILTER, D3DTEXF_POINT); O_SetSamplerState(d, 10, D3DSAMP_MINFILTER, D3DTEXF_POINT);
		O_SetSamplerState(d, 10, D3DSAMP_MIPFILTER, D3DTEXF_NONE); O_SetSamplerState(d, 10, D3DSAMP_SRGBTEXTURE, FALSE);
	}
	// how far an unmade chunk can lie and still have pixels nearer than the world's end: at the screen's corner the
	// view depth is the distance times the cosine of the corner's angle (TileNeedsCover)
	const D3DMATRIX& F = g_fr.farProj;
	const float tx = fabsf(F._11) > 1e-6f ? 1.0f / F._11 : 1.0f, ty = fabsf(F._22) > 1e-6f ? 1.0f / F._22 : 1.0f;
	g_coverReach = g_coverEnd * sqrtf(1.0f + tx * tx + ty * ty) + 50.0f;
}
// For ImpPictures (2026-10-27): how deep the pictures behind the client's world take the world's projection and depth
// range in this frame - its buildings' end, where the far land writes the world's depth past the client's terrain (the
// strip, see FarCoverConst); 0 = no strip, all of them in the far land's range as before.
static float CoverStripEnd(float worldEnd) {
	return g_coverOn && g_coverFrame == g_frame && g_coverEnd > worldEnd + 1.0f ? g_coverEnd : 0.0f;
}
// The far draws at hand write the depth ([far] cover) or not. Writing, the shaders' depth is in the world's range too: the
// viewport's range is opened to 0..1, so that nothing clamps it into the far pass's, and they write the stencil's kind 0
// (the land's, no body): where the far land now hides a building, the stencil must not keep the building's kind for the
// passes after. Not writing, the client's far viewport and the stencil as it was (FarEnd ends either).
static void CoverDraw(IDirect3DDevice9* d, bool on) {
	if (on == g_coverDraw) return;
	g_coverDraw = on;
	D3DVIEWPORT9 port = S.vp;
	if (on) { port.MinZ = 0.0f; port.MaxZ = 1.0f; }
	DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const D3DVIEWPORT9*)>(DEV_SetViewport)(d, &port);
	if (!g_stencilHas) return;
	if (on) {
		StencilState(d, D3DRS_STENCILFUNC, D3DCMP_ALWAYS);
		StencilState(d, D3DRS_STENCILPASS, D3DSTENCILOP_REPLACE);
		StencilState(d, D3DRS_STENCILREF, 0);
		StencilState(d, D3DRS_STENCILWRITEMASK, 0xFFFFFFFF);
		StencilState(d, D3DRS_STENCILENABLE, TRUE);
	} else StencilState(d, D3DRS_STENCILENABLE, FALSE);   // the next world draw's ClassMark sets its own
}
// Which shader a far tile (row a from world x, column b from world y) needs: 0 the plain one, which keeps the GPU's early
// depth test (written for every far pixel, the depth cost 2.1 ms a frame at 2560 x 1440, run wvr-p1, most of it far
// land behind the real terrain that the early test would have thrown away); 1 the depth-writing one, the tile reaching
// past the client's terrain end (its drawing slices) toward its buildings' end; 2 the same from 2 yards on: the tile
// holds a chunk the client has not made. All by the view depth (run wvr-p2: by the distance alone, the tiles straight
// ahead past the chunk square cost 0.66 ms more): an unmade chunk counts if some point of it - its middle, its ground
// between lo and hi, less half its diagonal - lies nearer along the line of sight than the buildings' end, and within
// the distance g_coverReach. Kept per frame.
static int TileNeedsCover(int a, int b, float camX, float camY, float camZ, float lo, float hi) {
	if (!g_coverOn || a < 0 || a > 63 || b < 0 || b > 63) return 0;
	if (g_testDropLand > 0) return 2;      // [test] dropLand: the client's chunks are made, but not drawn past it
	static long stamp[4096]; static int need[4096];
	const int t = a * 64 + b;
	if (stamp[t] == g_frame + 1) return need[t];
	int kind = 0;
	const D3DMATRIX& V = S.view;                       // the far pass's: no translation, the world camera-relative
	const float zl = (lo - camZ) * V._33, zh = (hi - camZ) * V._33, zMin = zl < zh ? zl : zh, zMax = zl < zh ? zh : zl;
	// past the terrain end (the slices; [world] reach off): the tile's box against the band between the two ends - the
	// slices' end by the distance across the ground, as the client cuts its chunks (CoverLineH, far_depth.hlsli), the
	// buildings' end by the view depth, as the projection cuts
	if (g_coverTerrainEnd < g_coverEnd - 1.0f) {
		const float x1 = 17066.6667f - a * 533.33333f - camX, y1 = 17066.6667f - b * 533.33333f - camY;
		const float x0 = x1 - 533.33333f, y0 = y1 - 533.33333f;
		const float ax = V._13 > 0.0f ? x0 : x1, bx = V._13 > 0.0f ? x1 : x0, ay = V._23 > 0.0f ? y0 : y1, by = V._23 > 0.0f ? y1 : y0;
		float h[2]; CoverLineH(V, h);
		const float nearest = ax * V._13 + ay * V._23 + zMin, farthest = bx * h[0] + by * h[1];
		if (farthest > g_coverTerrainEnd && nearest < g_coverEnd) kind = 1;
	}
	const float r2 = g_coverReach * g_coverReach;
	const float end = g_coverEnd + 24.0f;              // half a chunk's diagonal
	const unsigned* bits = g_madeBits[t];
	for (int i = 0; i < 256 && kind < 2; i++) {
		if ((bits[i >> 5] >> (i & 31)) & 1u) continue;
		// chunk i: row i >> 4 down world x from the tile's corner, column i & 15 down world y
		const float dx = 17066.6667f - a * 533.33333f - ((i >> 4) + 0.5f) * 33.333333f - camX;
		const float dy = 17066.6667f - b * 533.33333f - ((i & 15) + 0.5f) * 33.333333f - camY;
		if (dx * dx + dy * dy < r2 && dx * V._13 + dy * V._23 + zMin < end) kind = 2;
	}
	stamp[t] = g_frame + 1; need[t] = kind;
	return kind;
}
// The far pass's matrix for a far tile the client lacks ground in: the same, but from 2 yards on.
static void FarNearWvp(const D3DMATRIX& wv, D3DMATRIX& wvp) {
	D3DMATRIX P = g_fr.farProj;
	const float farTo = P._33 > 1.0f ? -P._43 / (P._33 - 1.0f) : 30000.0f, from = 2.0f;
	P._33 = farTo / (farTo - from); P._43 = -from * farTo / (farTo - from);
	MatMul(wv, P, wvp);
}

// ---- the HD tiles (2026-10-16) ----
// The owner: "Please make it in cmproxy so that all tiles that contain blackrock mountain are always shown in
// high res". Behind the client's real terrain the far land is its .wdl mesh, a height every 33
// yards: Blackrock Mountain's spire (600 yards of steep rock on the corner of tiles 33/34 x 45/46) was a blunt cone
// there. tools\hdtiles.py bakes chosen tiles at the .adt's own detail - a corner every 4.17 yards, the holes, the
// liquids, a picture of the ground out of its texture layers, alpha maps and baked shadows (1024 pixels a tile) -
// into cmproxy_far_hd<map>.bin. The proxy draws them right after the client's first far tile of a frame, with the
// far pass's projection, viewport and matrices and the far land's light and fog (hd_vs.hlsl, hd_ps.hlsl);
// far_ps.hlsl leaves the far mesh out in their rectangle (c122). Where the client's real terrain stands it lies in
// front (the world's depth range comes before the far land's); behind its end the HD tiles take over with the same
// heights. Kept in the managed pool (a Reset leaves them alone): 12 MB for Blackrock's six tiles.
enum { HD_MAX_TILES = 64, HD_HEAD = 80, HD_TREC = 48 };
struct HdTile { int tx, ty; UINT verts, indices; IDirect3DVertexBuffer9* vb; IDirect3DIndexBuffer9* ib; IDirect3DTexture9* tex; };
struct HdSet { int n; HdTile t[HD_MAX_TILES]; float magma[3], slime[3]; UINT corners, triangles; };
static HdSet g_hdSet[FAR_MAPS];
static bool g_hdTried[FAR_MAPS];
static IDirect3DVertexShader9* g_hdVS;
static IDirect3DPixelShader9* g_hdPS;
static IDirect3DVertexDeclaration9* g_hdDecl;
static bool g_hdBroken;
static long g_hdFrame = -1, g_hdDraws;
static void HdReleaseSet(HdSet& s) {
	for (int i = 0; i < s.n; i++) {
		HdTile& t = s.t[i];
		if (t.vb) t.vb->Release();
		if (t.ib) t.ib->Release();
		if (t.tex) t.tex->Release();
	}
	memset(&s, 0, sizeof s);
}
static void HdRelease() {
	for (int m = 0; m < FAR_MAPS; m++) { HdReleaseSet(g_hdSet[m]); g_hdTried[m] = false; }
	if (g_hdVS) { g_hdVS->Release(); g_hdVS = nullptr; }
	if (g_hdPS) { g_hdPS->Release(); g_hdPS = nullptr; }
	if (g_hdDecl) { g_hdDecl->Release(); g_hdDecl = nullptr; }
	g_hdBroken = false; g_hdDraws = 0; g_hdFrame = -1;
}
// The HD tiles of a map, read when the far land first needs them there; null when it has none.
static HdSet* HdGet(IDirect3DDevice9* d, int map) {
	if (map < 0 || map >= FAR_MAPS) return nullptr;
	HdSet& s = g_hdSet[map];
	if (g_hdTried[map]) return s.n ? &s : nullptr;
	g_hdTried[map] = true;
	char name[32]; snprintf(name, sizeof name, "cmproxy_far_hd%d.bin", map);
	size_t n = 0;
	unsigned char* f = (unsigned char*)LoadFile(name, &n);
	if (!f) { Log("hd tiles: no %s%s - the far mesh everywhere on map %d", g_dir, name, map); return nullptr; }
	// head: 'CMHD', version 1, map, tiles, the picture's side, its levels, bytes a corner (16), at the table; the
	// rectangle tx0 ty0 tx1 ty1; magma rgb, slime rgb (floats); 2 spare
	const DWORD* h = (const DWORD*)f;
	const char* why = nullptr;
	if (n < HD_HEAD || memcmp(f, "CMHD", 4) != 0 || h[1] != 1) why = "not an HD tile file of version 1";
	else if ((int)h[2] != map) why = "made for another map";
	else if (h[3] < 1 || h[3] > HD_MAX_TILES || h[6] != 16 || h[4] < 16 || h[4] > 4096 || (h[4] & (h[4] - 1)) || h[5] < 1 || h[5] > 12
		|| h[7] < HD_HEAD || h[7] + (size_t)h[3] * HD_TREC > n) why = "its head does not fit";
	else if (h[8] > h[10] || h[9] > h[11] || h[10] > 63 || h[11] > 63 || (h[10] - h[8] + 1) * (h[11] - h[9] + 1) != h[3]) why = "its tiles are not the rectangle it names";
	const UINT px = why ? 0 : h[4], levels = why ? 0 : h[5];
	size_t texBytes = 0;
	for (UINT l = 0, sz = px; l < levels; l++, sz = sz > 4 ? sz / 2 : 4) texBytes += (size_t)(sz / 4) * (sz / 4) * 8;
	auto cvb = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, DWORD, DWORD, D3DPOOL, IDirect3DVertexBuffer9**, HANDLE*)>(DEV_CreateVertexBuffer);
	auto cib = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, DWORD, D3DFORMAT, D3DPOOL, IDirect3DIndexBuffer9**, HANDLE*)>(DEV_CreateIndexBuffer);
	auto ctx = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, UINT, UINT, DWORD, D3DFORMAT, D3DPOOL, IDirect3DTexture9**, HANDLE*)>(DEV_CreateTexture);
	HRESULT hr = S_OK;
	for (UINT i = 0; !why && i < h[3]; i++) {
		// a tile: tx, ty, corners, indices, at the corners, at the indices, at the picture, its bytes; lowest and highest height; 2 spare
		const DWORD* r = (const DWORD*)(f + h[7] + (size_t)i * HD_TREC);
		if ((int)r[0] < (int)h[8] || r[0] > h[10] || (int)r[1] < (int)h[9] || r[1] > h[11] || !r[2] || !r[3] || r[3] % 3
			|| r[4] + (size_t)r[2] * 16 > n || r[5] + (size_t)r[3] * 4 > n || r[7] != texBytes || r[6] + (size_t)r[7] > n) { why = "a tile's numbers do not fit the file"; break; }
		const DWORD* idx = (const DWORD*)(f + r[5]);
		for (UINT k = 0; k < r[3]; k++) if (idx[k] >= r[2]) { why = "a tile's triangle names a corner it does not have"; break; }
		if (why) break;
		HdTile& t = s.t[s.n++];
		t.tx = (int)r[0]; t.ty = (int)r[1]; t.verts = r[2]; t.indices = r[3];
		void* p = nullptr;
		hr = cvb(d, r[2] * 16, D3DUSAGE_WRITEONLY, 0, D3DPOOL_MANAGED, &t.vb, nullptr);
		if (FAILED(hr) || !t.vb || FAILED(hr = t.vb->Lock(0, 0, &p, 0)) || !p) { why = "a vertex buffer could not be made"; break; }
		memcpy(p, f + r[4], (size_t)r[2] * 16); t.vb->Unlock();
		hr = cib(d, r[3] * 4, D3DUSAGE_WRITEONLY, D3DFMT_INDEX32, D3DPOOL_MANAGED, &t.ib, nullptr);
		if (FAILED(hr) || !t.ib || FAILED(hr = t.ib->Lock(0, 0, &p, 0)) || !p) { why = "an index buffer (32 bit) could not be made"; break; }
		memcpy(p, idx, (size_t)r[3] * 4); t.ib->Unlock();
		hr = ctx(d, px, px, levels, 0, D3DFMT_DXT1, D3DPOOL_MANAGED, &t.tex, nullptr);
		if (FAILED(hr) || !t.tex) { why = "a picture could not be made"; break; }
		const unsigned char* src = f + r[6];
		for (UINT l = 0, sz = px; l < levels && !why; l++, sz = sz > 4 ? sz / 2 : 4) {
			const UINT row = sz / 4 * 8, rows = sz / 4;            // DXT1: a row of 4x4 blocks, 8 bytes each
			D3DLOCKED_RECT lr;
			if (FAILED(hr = t.tex->LockRect(l, &lr, nullptr, 0)) || !lr.pBits) { why = "a picture could not be filled"; break; }
			for (UINT y = 0; y < rows; y++) memcpy((unsigned char*)lr.pBits + (size_t)y * lr.Pitch, src + (size_t)y * row, row);
			t.tex->UnlockRect(l);
			src += (size_t)row * rows;
		}
		s.corners += r[2]; s.triangles += r[3] / 3;
	}
	if (why) {
		Log("hd tiles: %s%s %s (%#lx) - the far mesh everywhere on map %d", g_dir, name, why, hr, map);
		HdReleaseSet(s);
		free(f);
		return nullptr;
	}
	const float* fl = (const float*)(f + 48);
	for (int k = 0; k < 3; k++) { s.magma[k] = fl[k]; s.slime[k] = fl[3 + k]; }
	for (int k = 0; k < 4; k++) g_hdRect[map][k] = (int)h[8 + k];
	Log("hd tiles: %s - %d tiles of map %d (tx %u-%u, ty %u-%u), %u corners, %u triangles, pictures of %u pixels with %u levels; magma %.2f %.2f %.2f",
		name, s.n, map, h[8], h[10], h[9], h[11], s.corners, s.triangles, px, levels, s.magma[0], s.magma[1], s.magma[2]);
	free(f);
	return &s;
}
// c122 for far_ps.hlsl: the HD tiles' rectangle on the map the client holds, else nothing.
static void HdRectConst(IDirect3DDevice9* d) {
	float rect[4] = { 0, 0, 0, 0 };
	const int map = MapNow();
	if (g_farHd && !g_hdBroken && HdGet(d, map) && g_hdRect[map][0] >= 0) {
		rect[0] = (float)g_hdRect[map][0]; rect[1] = (float)g_hdRect[map][1];
		rect[2] = (float)(g_hdRect[map][2] + 1); rect[3] = (float)(g_hdRect[map][3] + 1);
	}
	O_SetPSConst(d, 122, rect, 1);
}
// Once a frame, right after the client's first far tile: the far pass's state stands (FarBegin: shaders' constants
// c200..c208 and c49..c59, c120, c121; viewport, depth and stencil as the client set them for its far land).
static void HdDraw(IDirect3DDevice9* d) {
	if (!g_farHd || g_hdBroken || g_hdFrame == g_frame) return;
	g_hdFrame = g_frame;
	HdSet* s = HdGet(d, MapNow());
	if (!s) return;
	if (!g_hdVS || !g_hdPS || !g_hdDecl) {
		size_t n = 0;
		DWORD* vs = (DWORD*)LoadFile("cmproxy_hd_vs.bin", &n);
		DWORD* ps = (DWORD*)LoadFile("cmproxy_hd_ps.bin", &n);
		HRESULT h[3] = { E_FAIL, E_FAIL, E_FAIL };
		if (vs && ps) {
			h[0] = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const DWORD*, IDirect3DVertexShader9**)>(DEV_CreateVertexShader)(d, vs, &g_hdVS);
			h[1] = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const DWORD*, IDirect3DPixelShader9**)>(DEV_CreatePixelShader)(d, ps, &g_hdPS);
		}
		free(vs); free(ps);
		const D3DVERTEXELEMENT9 el[3] = {
			{ 0, 0, D3DDECLTYPE_FLOAT3, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0 },      // world x, y, z
			{ 0, 12, D3DDECLTYPE_D3DCOLOR, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_COLOR, 0 },     // the normal and the kind
			D3DDECL_END() };
		h[2] = d->CreateVertexDeclaration(el, &g_hdDecl);
		Log("hd tiles: vertex shader %#lx, pixel shader %#lx, declaration %#lx", h[0], h[1], h[2]);
		if (FAILED(h[0]) || FAILED(h[1]) || FAILED(h[2])) {
			if (g_hdVS) { g_hdVS->Release(); g_hdVS = nullptr; }
			if (g_hdPS) { g_hdPS->Release(); g_hdPS = nullptr; }
			if (g_hdDecl) { g_hdDecl->Release(); g_hdDecl = nullptr; }
			g_hdBroken = true;
			return;
		}
	}
	DWORD cull = S.rs[D3DRS_CULLMODE];
	if (FAILED(d->GetRenderState(D3DRS_CULLMODE, &cull))) cull = S.rs[D3DRS_CULLMODE];
	O_SetRenderState(d, D3DRS_CULLMODE, D3DCULL_NONE);
	O_SetVertexShader(d, g_hdVS); O_SetPixelShader(d, g_hdPS);
	CoverDraw(d, false);   // the plain variant first (the loop below switches per tile)
	O_SetVertexDeclaration(d, g_hdDecl);
	const float pc[2][4] = { { s->magma[0], s->magma[1], s->magma[2], (float)g_farHdTest }, { s->slime[0], s->slime[1], s->slime[2], 0.0f } };
	O_SetPSConst(d, 123, &pc[0][0], 2);
	O_SetSamplerState(d, 12, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP); O_SetSamplerState(d, 12, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
	O_SetSamplerState(d, 12, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR); O_SetSamplerState(d, 12, D3DSAMP_MINFILTER, D3DTEXF_ANISOTROPIC);
	O_SetSamplerState(d, 12, D3DSAMP_MIPFILTER, D3DTEXF_LINEAR); O_SetSamplerState(d, 12, D3DSAMP_MAXANISOTROPY, 8);
	O_SetSamplerState(d, 12, D3DSAMP_SRGBTEXTURE, FALSE);
	auto draw = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DPRIMITIVETYPE, INT, UINT, UINT, UINT, UINT)>(DEV_DrawIndexedPrimitive);
	HRESULT last = S_OK;
	// [far] cover: a tile the client lacks ground in is drawn from 2 yards on (FarNearWvp), the others as the far pass
	D3DMATRIX wv, wvpFar, wvpNear;
	MatMul(S.world, S.view, wv); MatMul(wv, g_fr.farProj, wvpFar); FarNearWvp(wv, wvpNear);
	bool nearSet = false, coverSet = false;
	if (g_coverOn && !g_hdCoverPS) {   // the depth-writing variant (hd_ps.hlsl mainCover); without it the HD tiles stay as before
		size_t n = 0;
		DWORD* ps = (DWORD*)LoadFile("cmproxy_hd_cover_ps.bin", &n);
		if (ps) DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const DWORD*, IDirect3DPixelShader9**)>(DEV_CreatePixelShader)(d, ps, &g_hdCoverPS);
		free(ps);
		static bool said;
		if (!g_hdCoverPS && !said) { said = true; Log("far cover: no shader cmproxy_hd_cover_ps.bin - the HD tiles lie behind all of the world, as before"); }
	}
	for (int i = 0; i < s->n; i++) {
		const HdTile& t = s->t[i];
		const int need = g_hdCoverPS ? TileNeedsCover(t.ty, t.tx, -S.world._41, -S.world._42, -S.world._43, -500.0f, 1500.0f) : 0;   // its heights: not kept, the widest
		const bool nearer = need == 2, cover = need > 0;
		if (nearer != nearSet) { O_SetVSConst(d, VS_BORROWED_FROM, nearer ? &wvpNear._11 : &wvpFar._11, 4); nearSet = nearer; }
		if (cover != coverSet) { O_SetPixelShader(d, cover ? g_hdCoverPS : g_hdPS); CoverDraw(d, cover); coverSet = cover; }
		const float tile[4] = { (float)t.tx, (float)t.ty, 0.0f, 0.0f };
		O_SetVSConst(d, 209, tile, 1);
		O_SetTexture(d, 12, t.tex);
		O_SetStreamSource(d, 0, t.vb, 0, 16);
		O_SetIndices(d, t.ib);
		HRESULT hr = draw(d, D3DPT_TRIANGLELIST, 0, 0, t.verts, 0, t.indices / 3);
		if (FAILED(hr)) last = hr;
	}
	if (nearSet) O_SetVSConst(d, VS_BORROWED_FROM, &wvpFar._11, 4);
	// back to the client's far pass (FarEnd then gives back its shaders)
	O_SetTexture(d, 12, nullptr);
	O_SetStreamSource(d, 0, S.vb0, S.offset0, S.stride0);
	O_SetIndices(d, S.ib);
	if (S.decl) O_SetVertexDeclaration(d, S.decl); else O_SetFVF(d, S.fvf);
	O_SetVertexShader(d, g_farVS); O_SetPixelShader(d, g_farPS);
	CoverDraw(d, false);
	O_SetRenderState(d, D3DRS_CULLMODE, cull);
	if (g_hdDraws++ == 0 || FAILED(last))
		Log("hd tiles: drawn in frame %ld - %d tiles, %u triangles (%#lx); camera at %.0f %.0f %.0f, render distance %.0f%s", g_frame, s->n, s->triangles, last,
			-S.world._41, -S.world._42, -S.world._43, g_clip, g_farHdTest ? " - TEST picture ([far] hdTest)" : "");
}

// ---- the HD far land (2026-10-16) ----
// The owner: "can we bake the high-res adt into one draw call with the new maps and draw that instead of the low-res
// things?" - "Yes, build the HD far landscape from the ADT heights, unpacked (+121 MB), in agreement with the
// Blackrock session." Where the client's real terrain ends, its far land is the .wdl mesh (a height
// every 33 yards: mesas turn into cones). The client draws the real terrain as one draw per 33-yard chunk; the HD far
// land draws the same heights (tools\farheights.py: every tile's 129 x 129 corners and 128 x 128 middles, 16 bits over
// its own lowest height and span) as ONE draw per tile: a single grid in a vertex buffer for every tile (hdfar_vs.hlsl),
// the heights out of two L16 vertex textures of 16 x 16 slots (tile (tx, ty) in slot (tx & 15, ty & 15), as the ground
// map's ring), a corner every 4.17 yards up to [far] hdFull yards and every 8.33 beyond (a second index list over the
// same grid), skirts against the cracks between them. Its pixels are far_ps.hlsl's: the ground map's colour, the far
// land's light, fog and water. The square of tiles round the camera's tile that is all in (up to [far] hdRing) is
// drawn; far_ps leaves the .wdl mesh out there (c125). Blackrock's HD tiles go first: in their rectangle far_ps leaves
// these out too (c122). The tiles are read from the files when they come within hdRing + 1 tiles (8 a frame), into the
// slots through a small system-memory copy (default pool: nothing of the 17 MB stays in the game's address space; a
// Reset takes them, they are read again). Agreed with the Blackrock session: PS c125, vertex samplers 2 and 3, own VS
// constants c210..c212 per draw; HdCovers covers the square too (the impostors keep their own height there).
enum { HF_SLOTS = 16, HF_HEAD = 24 + 4096 * 4, HF_REC = 16 + 129 * 129 * 2 + 128 * 128 * 2,
	HF_CORNERS = 129 * 129, HF_VERTS = 129 * 129 + 128 * 128 + 4 * 129,
	HF_IDX0 = 128 * 128 * 12 + 4 * 128 * 6, HF_IDX1 = 64 * 64 * 12 + 4 * 64 * 6 };
struct HfFiles { bool tried, ok; int tiles; char name[4][40]; signed char part[4096]; DWORD off[4096]; };
static HfFiles g_hfFiles[FAR_MAPS];
static IDirect3DTexture9* g_hfCorner;     // default pool, 16 x 16 slots of 129 x 129 (2064 x 2064)
static IDirect3DTexture9* g_hfMiddle;     // default pool, 16 x 16 slots of 128 x 128 (2048 x 2048)
static IDirect3DTexture9* g_hfStageC;     // system memory, one tile's corners
static IDirect3DTexture9* g_hfStageM;     // system memory, one tile's middles
static IDirect3DVertexBuffer9* g_hfVB;
static IDirect3DIndexBuffer9* g_hfIB;     // the full detail's triangles, then the half detail's
static IDirect3DVertexShader9* g_hfVS;
static IDirect3DVertexDeclaration9* g_hfDecl;
static bool g_hfBroken;
static int g_hfSlot[HF_SLOTS][HF_SLOTS];          // the tile (ty * 64 + tx) a slot holds, -1 none
static float g_hfSlotH[HF_SLOTS][HF_SLOTS][2];    // its lowest height and span
static int g_hfMap = -1;
static long g_hfPrepFrame = -1, g_hfDrawFrame = -1, g_hfDraws;
static int g_hfR = -1, g_hfCx, g_hfCy;            // this frame: the square drawn, the camera's tile +- r (-1 none)
static unsigned char g_hfBuf[HF_REC];
static double g_hfStatTiles, g_hfStatFull, g_hfStatTris; static long g_hfStatFrames;   // for the line every 600 frames (Pace)
// what it costs (the Blackrock session: "measure with the list's ms line"): the time of the frames with a far pass, split
// by whether HD far land tiles were drawn in it, since the start (Present -> HfTimes; Pace writes it)
static int g_hfLastTiles; static double g_hfMsWith, g_hfMsWithout; static long g_hfNWith, g_hfNWithout;
static void HfTimes(double ms) {
	if (g_hfPrepFrame != g_frame - 1 || ms <= 0.0 || ms > 500.0) return;     // a frame without a far pass, or a stall
	if (g_hfDrawFrame == g_frame - 1 && g_hfLastTiles > 0) { g_hfMsWith += ms; g_hfNWith++; }
	else { g_hfMsWithout += ms; g_hfNWithout++; }
}
static void HfForgetSlots() { for (int y = 0; y < HF_SLOTS; y++) for (int x = 0; x < HF_SLOTS; x++) g_hfSlot[y][x] = -1; }
// A Reset: the default pool goes, the slots are read again.
static void HfLost() {
	if (g_hfCorner) { g_hfCorner->Release(); g_hfCorner = nullptr; }
	if (g_hfMiddle) { g_hfMiddle->Release(); g_hfMiddle = nullptr; }
	HfForgetSlots();
}
static void HfRelease() {
	HfLost();
	if (g_hfStageC) { g_hfStageC->Release(); g_hfStageC = nullptr; }
	if (g_hfStageM) { g_hfStageM->Release(); g_hfStageM = nullptr; }
	if (g_hfVB) { g_hfVB->Release(); g_hfVB = nullptr; }
	if (g_hfIB) { g_hfIB->Release(); g_hfIB = nullptr; }
	if (g_hfVS) { g_hfVS->Release(); g_hfVS = nullptr; }
	if (g_hfDecl) { g_hfDecl->Release(); g_hfDecl = nullptr; }
	g_hfBroken = false; g_hfMap = -1; g_hfR = -1; g_hfDraws = 0;
	for (int m = 0; m < 2; m++) g_hfRectW[m][0] = -1;
}
// The height files of a map (cmproxy_far_height<map>_<k>.bin, k = 0, 1, ...): their heads and offsets, once; the tiles
// are read when they come into the ring. 'CMHT', version 1, map, tiles, 129, 128; 4096 offsets; 66066 bytes a tile.
static HfFiles* HfOpen(int map) {
	if (map < 0 || map >= FAR_MAPS) return nullptr;
	HfFiles& f = g_hfFiles[map];
	if (f.tried) return f.ok ? &f : nullptr;
	f.tried = true;
	memset(f.part, -1, sizeof f.part);
	static DWORD off[4096];
	for (int k = 0; k < 4; k++) {
		snprintf(f.name[k], sizeof f.name[k], "cmproxy_far_height%d_%d.bin", map, k);
		char path[MAX_PATH]; snprintf(path, sizeof path, "%s%s", g_dir, f.name[k]);
		FILE* fh = fopen(path, "rb");
		if (!fh) break;
		DWORD h[6] = {};
		bool ok = fread(h, 4, 6, fh) == 6 && memcmp(h, "CMHT", 4) == 0 && h[1] == 1 && (int)h[2] == map && h[4] == 129 && h[5] == 128
			&& fread(off, 4, 4096, fh) == 4096;
		fseek(fh, 0, SEEK_END);
		const long n = ftell(fh);
		fclose(fh);
		int have = 0;
		for (int i = 0; ok && i < 4096; i++) {
			if (!off[i]) continue;
			if (off[i] < (DWORD)HF_HEAD || (long)off[i] + (long)HF_REC > n) { ok = false; break; }
			if (f.part[i] < 0) { f.part[i] = (signed char)k; f.off[i] = off[i]; have++; }
		}
		if (!ok) { Log("hd far land: %s%s is not a height file of map %d this proxy knows - left out", g_dir, f.name[k], map); continue; }
		f.tiles += have;
		Log("hd far land: %s - %d tiles of map %d, %ld bytes", f.name[k], have, map, n);
	}
	f.ok = f.tiles > 0;
	if (!f.ok) Log("hd far land: no height file for map %d (%scmproxy_far_height%d_0.bin) - the .wdl mesh as before", map, g_dir, map);
	return f.ok ? &f : nullptr;
}
// The device's part: shader, declaration, the grid, the slots' textures and the two copies in system memory.
static bool HfDevice(IDirect3DDevice9* d) {
	if (g_hfBroken) return false;
	const char* why = nullptr;
	HRESULT hr = S_OK;
	if (!g_hfVS || !g_hfDecl) {
		size_t n = 0;
		DWORD* vs = (DWORD*)LoadFile("cmproxy_hdfar_vs.bin", &n);
		HRESULT h1 = E_FAIL, h2 = E_FAIL;
		if (vs) h1 = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const DWORD*, IDirect3DVertexShader9**)>(DEV_CreateVertexShader)(d, vs, &g_hfVS);
		free(vs);
		const D3DVERTEXELEMENT9 el[2] = { { 0, 0, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0 }, D3DDECL_END() };
		if (!g_hfDecl) h2 = d->CreateVertexDeclaration(el, &g_hfDecl); else h2 = S_OK;
		Log("hd far land: vertex shader %#lx, declaration %#lx", h1, h2);
		if (FAILED(h1) || FAILED(h2)) why = "no vertex shader (cmproxy_hdfar_vs.bin) or declaration";
	}
	if (!why && !g_hfVB) {
		// the grid: corners (column, row, 0, 0), middles (+0.5, 1), skirt corners of the four sides (north, south, west, east; w 1)
		void* p = nullptr;
		hr = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, DWORD, DWORD, D3DPOOL, IDirect3DVertexBuffer9**, HANDLE*)>(DEV_CreateVertexBuffer)(
			d, HF_VERTS * 16, D3DUSAGE_WRITEONLY, 0, D3DPOOL_MANAGED, &g_hfVB, nullptr);
		if (FAILED(hr) || !g_hfVB || FAILED(hr = g_hfVB->Lock(0, 0, &p, 0)) || !p) why = "the grid's vertex buffer could not be made";
		else {
			float* v = (float*)p;
			for (int r = 0; r <= 128; r++) for (int c = 0; c <= 128; c++) { v[0] = (float)c; v[1] = (float)r; v[2] = 0.0f; v[3] = 0.0f; v += 4; }
			for (int r = 0; r < 128; r++) for (int c = 0; c < 128; c++) { v[0] = c + 0.5f; v[1] = r + 0.5f; v[2] = 1.0f; v[3] = 0.0f; v += 4; }
			for (int s = 0; s < 4; s++) for (int k = 0; k <= 128; k++) {
				const float c = s == 2 ? 0.0f : s == 3 ? 128.0f : (float)k, r = s == 0 ? 0.0f : s == 1 ? 128.0f : (float)k;
				v[0] = c; v[1] = r; v[2] = 0.0f; v[3] = 1.0f; v += 4;
			}
			g_hfVB->Unlock();
		}
	}
	if (!why && !g_hfIB) {
		void* p = nullptr;
		hr = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, DWORD, D3DFORMAT, D3DPOOL, IDirect3DIndexBuffer9**, HANDLE*)>(DEV_CreateIndexBuffer)(
			d, (HF_IDX0 + HF_IDX1) * 2, D3DUSAGE_WRITEONLY, D3DFMT_INDEX16, D3DPOOL_MANAGED, &g_hfIB, nullptr);
		if (FAILED(hr) || !g_hfIB || FAILED(hr = g_hfIB->Lock(0, 0, &p, 0)) || !p) why = "the grid's index buffer could not be made";
		else {
			unsigned short* q = (unsigned short*)p;
			auto corner = [](int r, int c) { return (unsigned short)(r * 129 + c); };
			auto middle = [](int r, int c) { return (unsigned short)(HF_CORNERS + r * 128 + c); };
			auto skirt = [](int s, int k) { return (unsigned short)(HF_CORNERS + 128 * 128 + s * 129 + k); };
			auto edge = [&](int s, int k) { return s == 0 ? corner(0, k) : s == 1 ? corner(128, k) : s == 2 ? corner(k, 0) : corner(k, 128); };
			for (int lod = 0; lod < 2; lod++) {
				const int st = lod ? 2 : 1;
				for (int r = 0; r < 128; r += st) for (int c = 0; c < 128; c += st) {
					const unsigned short A = corner(r, c), B = corner(r, c + st), C = corner(r + st, c + st), D = corner(r + st, c);
					const unsigned short M = lod ? corner(r + 1, c + 1) : middle(r, c);
					const unsigned short t[12] = { A, B, M, B, C, M, C, D, M, D, A, M };
					memcpy(q, t, sizeof t); q += 12;
				}
				for (int s = 0; s < 4; s++) for (int k = 0; k < 128; k += st) {
					const unsigned short t[6] = { edge(s, k), edge(s, k + st), skirt(s, k + st), edge(s, k), skirt(s, k + st), skirt(s, k) };
					memcpy(q, t, sizeof t); q += 6;
				}
			}
			if (q - (unsigned short*)p != HF_IDX0 + HF_IDX1) why = "the grid's triangles do not add up";
			g_hfIB->Unlock();
		}
	}
	auto ctx = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, UINT, UINT, DWORD, D3DFORMAT, D3DPOOL, IDirect3DTexture9**, HANDLE*)>(DEV_CreateTexture);
	if (!why && !g_hfStageC && (FAILED(hr = ctx(d, 129, 129, 1, 0, D3DFMT_L16, D3DPOOL_SYSTEMMEM, &g_hfStageC, nullptr)) || !g_hfStageC)) why = "no system-memory copy (129, L16)";
	if (!why && !g_hfStageM && (FAILED(hr = ctx(d, 128, 128, 1, 0, D3DFMT_L16, D3DPOOL_SYSTEMMEM, &g_hfStageM, nullptr)) || !g_hfStageM)) why = "no system-memory copy (128, L16)";
	if (!why && (!g_hfCorner || !g_hfMiddle)) {
		HfLost();
		if (FAILED(hr = ctx(d, 129 * HF_SLOTS, 129 * HF_SLOTS, 1, 0, D3DFMT_L16, D3DPOOL_DEFAULT, &g_hfCorner, nullptr)) || !g_hfCorner) why = "no corner texture (2064, L16)";
		else if (FAILED(hr = ctx(d, 128 * HF_SLOTS, 128 * HF_SLOTS, 1, 0, D3DFMT_L16, D3DPOOL_DEFAULT, &g_hfMiddle, nullptr)) || !g_hfMiddle) why = "no middle texture (2048, L16)";
		else Log("hd far land: height textures 2064 and 2048 (L16, default pool) made");
	}
	if (why) {
		Log("hd far land: %s (%#lx) - the .wdl mesh as before", why, hr);
		HfRelease();
		g_hfBroken = true;
		return false;
	}
	return true;
}
// One tile from its file into its slot (both textures, through the copies in system memory).
static bool HfLoadTile(IDirect3DDevice9* d, const HfFiles& f, int tile, FILE** fh) {
	const int k = f.part[tile];
	if (!fh[k]) { char path[MAX_PATH]; snprintf(path, sizeof path, "%s%s", g_dir, f.name[k]); fh[k] = fopen(path, "rb"); }
	if (!fh[k] || fseek(fh[k], (long)f.off[tile], SEEK_SET) != 0 || fread(g_hfBuf, 1, HF_REC, fh[k]) != (size_t)HF_REC) return false;
	const unsigned short* corners = (const unsigned short*)(g_hfBuf + 16);
	const unsigned short* middles = corners + HF_CORNERS;
	D3DLOCKED_RECT lr;
	if (FAILED(g_hfStageC->LockRect(0, &lr, nullptr, 0)) || !lr.pBits) return false;
	for (int y = 0; y < 129; y++) memcpy((BYTE*)lr.pBits + (size_t)y * lr.Pitch, corners + y * 129, 129 * 2);
	g_hfStageC->UnlockRect(0);
	if (FAILED(g_hfStageM->LockRect(0, &lr, nullptr, 0)) || !lr.pBits) return false;
	for (int y = 0; y < 128; y++) memcpy((BYTE*)lr.pBits + (size_t)y * lr.Pitch, middles + y * 128, 128 * 2);
	g_hfStageM->UnlockRect(0);
	const int sx = (tile % 64) & 15, sy = (tile / 64) & 15;
	bool ok = true;
	for (int t = 0; t < 2 && ok; t++) {
		IDirect3DSurface9* src = nullptr; IDirect3DSurface9* dst = nullptr;
		const POINT at = { sx * (t ? 128 : 129), sy * (t ? 128 : 129) };
		ok = SUCCEEDED((t ? g_hfStageM : g_hfStageC)->GetSurfaceLevel(0, &src)) && SUCCEEDED((t ? g_hfMiddle : g_hfCorner)->GetSurfaceLevel(0, &dst))
			&& SUCCEEDED(d->UpdateSurface(src, nullptr, dst, &at));
		if (src) src->Release();
		if (dst) dst->Release();
	}
	if (!ok) return false;
	g_hfSlot[sy][sx] = tile;
	memcpy(g_hfSlotH[sy][sx], g_hfBuf, 8);
	return true;
}
// Once a frame, at the first far draw (FarBegin): the tiles round the camera into their slots (nearest first, 8 a
// frame) and the square that is all in.
static void HfPrepare(IDirect3DDevice9* d) {
	if (g_hfPrepFrame == g_frame) return;
	g_hfPrepFrame = g_frame;
	g_hfR = -1;
	const int map = MapNow();
	HfFiles* f = g_farHdLand && map >= 0 && map < FAR_MAPS ? HfOpen(map) : nullptr;
	if (!f || !HfDevice(d)) { for (int m = 0; m < 2; m++) g_hfRectW[m][0] = -1; return; }
	if (g_hfMap != map) { HfForgetSlots(); g_hfMap = map; }
	const float camX = -S.world._41, camY = -S.world._42;
	const int cx = (int)floorf((17066.6667f - camY) / 533.33333f), cy = (int)floorf((17066.6667f - camX) / 533.33333f);
	const int R = g_farHdRing, L = R + 1;
	FILE* fh[4] = {};
	int budget = 8, failed = 0;
	for (int rr = 0; rr <= L; rr++)
		for (int ty = cy - rr; ty <= cy + rr; ty++)
			for (int tx = cx - rr; tx <= cx + rr; tx++) {
				if ((abs(tx - cx) > abs(ty - cy) ? abs(tx - cx) : abs(ty - cy)) != rr || tx < 0 || tx > 63 || ty < 0 || ty > 63) continue;
				const int tile = ty * 64 + tx;
				if (f->part[tile] < 0 || g_hfSlot[ty & 15][tx & 15] == tile || budget <= 0) continue;
				budget--;
				g_hfSlot[ty & 15][tx & 15] = -1;
				if (!HfLoadTile(d, *f, tile, fh)) failed++;
			}
	for (int k = 0; k < 4; k++) if (fh[k]) fclose(fh[k]);
	if (failed) { static int said; if (said++ < 3) Log("hd far land: %d tiles could not be read or put into their slots (frame %ld)", failed, g_frame); }
	int r = -1;
	for (int rr = 0; rr <= R; rr++) {
		bool all = true;
		for (int ty = cy - rr; ty <= cy + rr && all; ty++)
			for (int tx = cx - rr; tx <= cx + rr && all; tx++) {
				if ((abs(tx - cx) > abs(ty - cy) ? abs(tx - cx) : abs(ty - cy)) != rr || tx < 0 || tx > 63 || ty < 0 || ty > 63) continue;
				const int tile = ty * 64 + tx;
				if (f->part[tile] >= 0 && g_hfSlot[ty & 15][tx & 15] != tile) all = false;
			}
		if (!all) break;
		r = rr;
	}
	// for the tests: a new tile under the camera, and a square smaller than before on the same map (a pop to the .wdl mesh)
	static int lastR = -1, lastCx = -1, lastCy = -1, lastMap = -1, told;
	const int newR = r >= 1 ? r : -1;
	if (map == lastMap && (cx != lastCx || cy != lastCy) && told < 200) { told++; Log("hd far land: the camera came onto tile %d,%d (frame %ld), the square +-%d", cx, cy, g_frame, newR); }
	if (map == lastMap && newR < lastR && told < 200) { told++; Log("hd far land: the square SHRANK from +-%d to +-%d round tile %d,%d (frame %ld)", lastR, newR, cx, cy, g_frame); }
	lastR = newR; lastCx = cx; lastCy = cy; lastMap = map;
	g_hfR = newR; g_hfCx = cx; g_hfCy = cy;
	for (int m = 0; m < 2; m++) if (m != map) g_hfRectW[m][0] = -1;
	if (g_hfR < 0) g_hfRectW[map][0] = -1;
	else {
		g_hfRectW[map][0] = -1;
		g_hfRectW[map][1] = cy - g_hfR; g_hfRectW[map][2] = cx + g_hfR; g_hfRectW[map][3] = cy + g_hfR;
		g_hfRectW[map][0] = cx - g_hfR;
	}
}
// c125 for far_ps.hlsl: the square of the HD far land, where the .wdl mesh is left out; nothing while it is not in.
static void HfRectConst(IDirect3DDevice9* d) {
	float rect[4] = { 0, 0, 0, 0 };
	if (g_hfR >= 1) {
		rect[0] = (float)(g_hfCx - g_hfR); rect[1] = (float)(g_hfCy - g_hfR);
		rect[2] = (float)(g_hfCx + g_hfR + 1); rect[3] = (float)(g_hfCy + g_hfR + 1);
	}
	O_SetPSConst(d, 125, rect, 1);
}
// Once a frame, right after HdDraw (the far pass's state stands, see HdDraw): every tile of the square that is in the
// view and not wholly nearer than the far pass's near plane, one draw each, with far_ps.hlsl.
static void HfDraw(IDirect3DDevice9* d) {
	if (g_hfDrawFrame == g_frame) return;
	g_hfDrawFrame = g_frame;
	g_hfLastTiles = 0;
	if (g_hfR < 1 || g_hfBroken || !g_hfVS || !g_hfCorner || !g_hfMiddle || !g_hfVB || !g_hfIB) return;
	D3DMATRIX wv, wvpFar, wvpNear;
	MatMul(S.world, S.view, wv); MatMul(wv, g_fr.farProj, wvpFar); FarNearWvp(wv, wvpNear);
	bool nearSet = false;          // [far] cover: c200 holds wvpNear (a tile the client lacks ground in, from 2 yards on)
	bool coverSet = false;         // ... and the depth-writing shader is bound (TileNeedsCover)
	const float camX = -S.world._41, camY = -S.world._42, camZ = -S.world._43;
	const float farNearZ = fabsf(g_fr.farProj._33) > 1e-6f ? -g_fr.farProj._43 / g_fr.farProj._33 : 0.0f;
	DWORD cull = S.rs[D3DRS_CULLMODE];
	if (FAILED(d->GetRenderState(D3DRS_CULLMODE, &cull))) cull = S.rs[D3DRS_CULLMODE];
	O_SetRenderState(d, D3DRS_CULLMODE, D3DCULL_NONE);
	O_SetVertexShader(d, g_hfVS); O_SetPixelShader(d, g_farPS);
	CoverDraw(d, false);   // the plain variant first (the loop below switches per tile)
	O_SetVertexDeclaration(d, g_hfDecl);
	O_SetStreamSource(d, 0, g_hfVB, 0, 16);
	O_SetIndices(d, g_hfIB);
	const DWORD samp[2] = { D3DVERTEXTEXTURESAMPLER2, D3DVERTEXTEXTURESAMPLER3 };
	IDirect3DTexture9* tex[2] = { g_hfCorner, g_hfMiddle };
	for (int t = 0; t < 2; t++) {
		O_SetTexture(d, samp[t], tex[t]);
		O_SetSamplerState(d, samp[t], D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP); O_SetSamplerState(d, samp[t], D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
		O_SetSamplerState(d, samp[t], D3DSAMP_MAGFILTER, D3DTEXF_POINT); O_SetSamplerState(d, samp[t], D3DSAMP_MINFILTER, D3DTEXF_POINT);
		O_SetSamplerState(d, samp[t], D3DSAMP_MIPFILTER, D3DTEXF_NONE);
	}
	const float SKIRT = 40.0f;
	const float none[4] = { 0, 0, 0, 0 };
	O_SetPSConst(d, 125, none, 1);                           // far_ps must not leave these out
	const float step[4] = { 1.0f / (129.0f * HF_SLOTS), 1.0f / (128.0f * HF_SLOTS), SKIRT, 0.0f };
	O_SetVSConst(d, 212, step, 1);
	auto draw = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DPRIMITIVETYPE, INT, UINT, UINT, UINT, UINT)>(DEV_DrawIndexedPrimitive);
	HRESULT last = S_OK;
	int drawn = 0, full = 0; double tris = 0.0;
	const int r = g_hfR, cx = g_hfCx, cy = g_hfCy;
	for (int ty = cy - r; ty <= cy + r; ty++)
		for (int tx = cx - r; tx <= cx + r; tx++) {
			if (tx < 0 || tx > 63 || ty < 0 || ty > 63) continue;
			const int tile = ty * 64 + tx, sx = tx & 15, sy = ty & 15;
			if (g_hfSlot[sy][sx] != tile) continue;
			const float lo = g_hfSlotH[sy][sx][0], span = g_hfSlotH[sy][sx][1];
			const float x1 = 17066.6667f - ty * 533.33333f, x0 = x1 - 533.33333f, y1 = 17066.6667f - tx * 533.33333f, y0 = y1 - 533.33333f;
			const float z0 = lo - SKIRT, z1 = lo + span;
			const int need = g_farCoverPS ? TileNeedsCover(ty, tx, camX, camY, camZ, z0, z1) : 0;
			const bool nearer = need == 2, cover = need > 0;
			const D3DMATRIX& wvp = nearer ? wvpNear : wvpFar;
			const float nearZ = nearer ? 2.0f : farNearZ;
			// wholly nearer than the far pass's near plane: nothing of it would show
			const float fx = fabsf(camX - x0) > fabsf(camX - x1) ? camX - x0 : camX - x1, fy = fabsf(camY - y0) > fabsf(camY - y1) ? camY - y0 : camY - y1;
			const float fz = fabsf(camZ - z0) > fabsf(camZ - z1) ? camZ - z0 : camZ - z1;
			if (sqrtf(fx * fx + fy * fy + fz * fz) < nearZ) continue;
			// outside the view: all eight corners of its box beyond one plane of the clip space
			int outL = 0, outR = 0, outB = 0, outT = 0, outN = 0;
			for (int k = 0; k < 8; k++) {
				const float px = k & 1 ? x1 : x0, py = k & 2 ? y1 : y0, pz = k & 4 ? z1 : z0;
				const float hx = px * wvp._11 + py * wvp._21 + pz * wvp._31 + wvp._41, hy = px * wvp._12 + py * wvp._22 + pz * wvp._32 + wvp._42;
				const float hz = px * wvp._13 + py * wvp._23 + pz * wvp._33 + wvp._43, hw = px * wvp._14 + py * wvp._24 + pz * wvp._34 + wvp._44;
				outL += hx < -hw; outR += hx > hw; outB += hy < -hw; outT += hy > hw; outN += hz < 0.0f;
			}
			if (outL == 8 || outR == 8 || outB == 8 || outT == 8 || outN == 8) continue;
			// the nearest point of the tile, along the ground: full detail up to [far] hdFull
			const float nx = camX < x0 ? x0 - camX : camX > x1 ? camX - x1 : 0.0f, ny = camY < y0 ? y0 - camY : camY > y1 ? camY - y1 : 0.0f;
			const bool half = sqrtf(nx * nx + ny * ny) > g_farHdFull;
			const float tc[2][4] = { { x1, y1, lo, span }, { (float)(sx * 129), (float)(sy * 129), (float)(sx * 128), (float)(sy * 128) } };
			O_SetVSConst(d, 210, &tc[0][0], 2);
			if (nearer != nearSet) { O_SetVSConst(d, VS_BORROWED_FROM, &wvp._11, 4); nearSet = nearer; }
			if (cover != coverSet) { O_SetPixelShader(d, cover ? g_farCoverPS : g_farPS); CoverDraw(d, cover); coverSet = cover; }
			const UINT prims = (half ? HF_IDX1 : HF_IDX0) / 3;
			HRESULT hr = draw(d, D3DPT_TRIANGLELIST, 0, 0, HF_VERTS, half ? HF_IDX0 : 0, prims);
			if (FAILED(hr)) last = hr;
			drawn++; full += !half; tris += prims;
		}
	if (nearSet) O_SetVSConst(d, VS_BORROWED_FROM, &wvpFar._11, 4);
	// back to the client's far pass (FarEnd then gives back its shaders)
	for (int t = 0; t < 2; t++) O_SetTexture(d, samp[t], nullptr);
	O_SetStreamSource(d, 0, S.vb0, S.offset0, S.stride0);
	O_SetIndices(d, S.ib);
	if (S.decl) O_SetVertexDeclaration(d, S.decl); else O_SetFVF(d, S.fvf);
	O_SetVertexShader(d, g_farVS); O_SetPixelShader(d, g_farPS);
	CoverDraw(d, false);
	O_SetRenderState(d, D3DRS_CULLMODE, cull);
	HfRectConst(d);
	g_hfStatTiles += drawn; g_hfStatFull += full; g_hfStatTris += tris; g_hfStatFrames++; g_hfLastTiles = drawn;
	if (g_hfDraws++ == 0 || FAILED(last))
		Log("hd far land: drawn in frame %ld - the square +-%d round tile %d,%d of map %d: %d tiles (%d at full detail), %.0f triangles (%#lx); camera at %.0f %.0f %.0f, render distance %.0f, near plane %.0f",
			g_frame, r, cx, cy, g_hfMap, drawn, full, tris, last, camX, camY, camZ, g_clip, farNearZ);
}

static bool FarBegin(IDirect3DDevice9* d) {
	if (!HorizonDraw()) return false;
	if (!g_far || g_farBroken || g_paused || g_worldFogEnd <= 0.0f) return false;
	if (!g_farVS || !g_farPS) {
		size_t n = 0;
		DWORD* vs = (DWORD*)LoadFile("cmproxy_far_vs.bin", &n);
		DWORD* ps = (DWORD*)LoadFile("cmproxy_far_ps.bin", &n);
		HRESULT h1 = E_FAIL, h2 = E_FAIL;
		if (vs && ps) {
			h1 = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const DWORD*, IDirect3DVertexShader9**)>(DEV_CreateVertexShader)(d, vs, &g_farVS);
			h2 = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const DWORD*, IDirect3DPixelShader9**)>(DEV_CreatePixelShader)(d, ps, &g_farPS);
		}
		free(vs); free(ps);
		Log("far terrain: vertex shader %#lx, pixel shader %#lx", h1, h2);
		if (FAILED(h1) || FAILED(h2)) { g_farBroken = true; return false; }
	}
	// the ground's colour out of the picture: twice a second, before the frame's first far draw
	if (g_farTune[13] > 0.5f && g_fr.worldFrame == g_frame && g_frame - g_probeFrame >= (g_probeHas ? 30 : 2)) GroundProbe(d);
	VsBorrow(d);
	// The client starts the far mesh 33 yards before the render distance. But it does not draw its
	// real terrain that far in every light: with a fog that ends early, the last stretch before the
	// render distance has neither (run cm-154; nobody sees it while both have the plain fog colour, but
	// the haze does). [far] near < 1 lets the far mesh start at that share of the render distance: it
	// then stands behind the real terrain wherever there is some (its depth range lies behind the
	// world's) and fills the stretch where there is none.
	D3DMATRIX proj = S.proj;
	if (g_farTune[14] > 0.01f && g_farTune[14] < 0.99f && proj._34 > 0.5f && proj._33 > 1.0f) {
		float farTo = -proj._43 / (proj._33 - 1.0f), from = g_clip * g_farTune[14];
		if (from < 10.0f) from = 10.0f;
		if (farTo > from + 100.0f) { proj._33 = farTo / (farTo - from); proj._43 = -from * farTo / (farTo - from); }
	}
	g_fr.farProj = proj;        // the air reads the far terrain's depth with it
	D3DMATRIX wv, wvp;
	MatMul(S.world, S.view, wv); MatMul(wv, proj, wvp);
	float c[9][4];
	memcpy(c[0], &wvp, 64); memcpy(c[4], &S.world, 64);
	c[8][0] = 0.0f; c[8][1] = g_farTune[9] > 0.5f ? 1.0f : 0.0f; c[8][2] = c[8][3] = 0.0f;   // the sea: level 0 in every ocean of the game
	// ... or, where the map's water is known (tools\farwater.py), the .adt's own water at its own height
	IDirect3DTexture9* water = c[8][1] > 0.5f && g_farWaterMap ? FarWater(d) : nullptr;
	if (water) {
		c[8][2] = 1.0f;
		O_SetTexture(d, D3DVERTEXTEXTURESAMPLER1, water);
		O_SetSamplerState(d, D3DVERTEXTEXTURESAMPLER1, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP); O_SetSamplerState(d, D3DVERTEXTEXTURESAMPLER1, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
		O_SetSamplerState(d, D3DVERTEXTEXTURESAMPLER1, D3DSAMP_MAGFILTER, D3DTEXF_POINT); O_SetSamplerState(d, D3DVERTEXTEXTURESAMPLER1, D3DSAMP_MINFILTER, D3DTEXF_POINT);
		O_SetSamplerState(d, D3DVERTEXTEXTURESAMPLER1, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
	}
	O_SetVSConst(d, VS_BORROWED_FROM, &c[0][0], 9);
	// Light and fog as the world was drawn with: the record of this frame's first terrain draw, or of the
	// last frame that had one. The far terrain can come before any world draw - looking up, with no
	// ground in sight - and the device then still holds what the sky or an earlier model left: the
	// owner, 2026-10-14, flying over Gilneas by night: "looking up, a small piece of the land is fog
	// alone again", "and looking further up it is drawn unlit".
	const bool rec = g_fr.worldFrame >= 0 && g_fr.fogEnd > 1.5f && g_fr.fogEnd > g_fr.fogStart;
	if (g_fr.worldFrame != g_frame) {
		static long before; static long told = -100000;
		before++;
		if (g_frame - told > 3000) { told = g_frame; Log("far terrain: drawn before any world draw of the frame (%ld times so far) - light and fog from frame %ld%s", before, g_fr.worldFrame, rec ? "" : " (none recorded: the device's)"); }
	}
	const D3DLIGHT9& L = rec ? g_fr.sun : S.light0;
	float len = sqrtf(L.Direction.x * L.Direction.x + L.Direction.y * L.Direction.y + L.Direction.z * L.Direction.z);
	if (len < 1e-6f) len = 1.0f;
	DWORD fog = rec ? g_fr.fog : S.rs[D3DRS_FOGCOLOR];
	float fogStart = rec ? g_fr.fogStart : g_worldFogStart, fogEnd = rec ? g_fr.fogEnd : g_worldFogEnd;
	DeviceFog(fogStart, fogEnd);
	// the continent's map picture: the far mesh's world matrix shifts by minus the camera and nothing else (3.4)
	IDirect3DTexture9* map = FarMap(d);
	const bool mapOn = map && fabsf(S.world._11 - 1.0f) < 1e-3f && fabsf(S.world._22 - 1.0f) < 1e-3f && fabsf(S.world._33 - 1.0f) < 1e-3f;
	if (mapOn) g_farMapFrame = g_frame;
	int ringX = 0, ringY = 0;
	const bool ringOn = mapOn && g_farTune[20] > 0.5f && FarRing(d, MapNow(), -S.world._41, -S.world._42, &ringX, &ringY);
	const float SPAN = 64.0f * 533.33333f;   // the picture's width in yards: tile tx = (17066.67 - world y) / 533.33 across, ty = (17066.67 - world x) / 533.33 down
	// the minimap has its hills' shading in it, so only [far] mapRelief of the proxy's own light stays where it gives the
	// colour; a ground map has none: [far] groundRelief (1 = lit fully, as the real terrain and the HD tiles)
	const int farMapId = MapNow();
	const bool groundMap = mapOn && farMapId >= 0 && farMapId < FAR_MAPS && g_farGround[farMapId];
	const float reliefSet = groundMap ? g_farTune[23] : g_farTune[16];
	const float mapRelief = reliefSet < 0.0f ? 0.0f : reliefSet > 1.0f ? 1.0f : reliefSet;
	// steep facets turn to rock: the minimap shows a cliff in its rim's colour ([far] mapRock); a ground map has the cliff's
	// own textures squeezed into its top view ([far] groundRock)
	const float rockSet = groundMap ? g_farTune[24] : g_farTune[18];
	const float mapRock = rockSet < 0.0f ? 0.0f : rockSet > 1.0f ? 1.0f : rockSet;
	float p[10][4] = {
		{ ((fog >> 16) & 255) / 255.0f, ((fog >> 8) & 255) / 255.0f, (fog & 255) / 255.0f, 0 },    // c50
		{ fogStart, fogEnd, -S.world._43, g_clip },                                                 // c51
		{ -L.Direction.x / len, -L.Direction.y / len, -L.Direction.z / len, g_farTune[0] },          // c52
		{ L.Diffuse.r, L.Diffuse.g, L.Diffuse.b, g_farTune[1] },                                     // c53
		{ L.Ambient.r, L.Ambient.g, L.Ambient.b, g_farTune[2] },                                     // c54
		{ g_farTune[3], g_farTune[4], g_farTune[5], g_farTune[7] > 1.0f ? g_farTune[7] : 1.0f },     // c55
		{ g_farTune[10], g_farTune[11], g_farTune[12], g_farTune[13] > 0.5f && g_probeHas ? 1.0f : 0.0f },  // c56
		{ (17066.6667f + S.world._42) / SPAN, (17066.6667f + S.world._41) / SPAN, -1.0f / SPAN, mapOn ? 1.0f : 0.0f },   // c57
		{ g_farTune[17] > 0.0f ? g_farTune[17] : 0.0f, mapRelief, mapRock, g_farMapTest ? 1.0f : 0.0f },                                     // c58
		{ FarMapCap(), ringOn ? 1.0f : 0.0f, (float)ringX, (float)ringY },                                                         // c59
	};
	O_SetPSConst(d, 50, &p[0][0], 10);
	// c49: x 1 / the stretch behind the render distance over which the map's colour comes up out of the fog ([far] mapFade)
	// y: the impostors' fog self-test ([impostor] fogTest): the far land shows its fog share as grey (far_ps.hlsl)
	const float fadeIn[4] = { 1.0f / (g_farTune[21] > 1.0f ? g_farTune[21] : 1.0f), g_impFogTest ? 1.0f : 0.0f, 0.0f, 0.0f };
	O_SetPSConst(d, 49, fadeIn, 1);
	FarCoverConst(d, proj);   // c126..c128, s10: where the client has no ground yet the far land hides what it drew behind it
	HdRectConst(d);   // c122: where the HD tiles stand in place of the far mesh
	HfPrepare(d);     // the HD far land: its tiles into their slots, once a frame
	HfRectConst(d);   // c125: where it stands in place of the far mesh
	// c120, c121: the sun's or the moon's glint on the far sea, as on the water (OpenSeaLight)
	float seaLight[2][4];
	OpenSeaLight(seaLight);
	O_SetPSConst(d, 120, &seaLight[0][0], 2);
	if (g_probeHas) {
		O_SetTexture(d, 15, g_probeOne);
		O_SetSamplerState(d, 15, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP); O_SetSamplerState(d, 15, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
		O_SetSamplerState(d, 15, D3DSAMP_MAGFILTER, D3DTEXF_POINT); O_SetSamplerState(d, 15, D3DSAMP_MINFILTER, D3DTEXF_POINT);
		O_SetSamplerState(d, 15, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
	}
	if (mapOn) {
		O_SetTexture(d, 13, map);
		O_SetSamplerState(d, 13, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP); O_SetSamplerState(d, 13, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
		O_SetSamplerState(d, 13, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR); O_SetSamplerState(d, 13, D3DSAMP_MINFILTER, D3DTEXF_ANISOTROPIC);
		O_SetSamplerState(d, 13, D3DSAMP_MIPFILTER, D3DTEXF_LINEAR); O_SetSamplerState(d, 13, D3DSAMP_MAXANISOTROPY, 4);
	}
	if (ringOn) {
		O_SetTexture(d, 14, g_ringTex);                         // free here: the ground probe sets and clears it before this
		O_SetSamplerState(d, 14, D3DSAMP_ADDRESSU, D3DTADDRESS_WRAP); O_SetSamplerState(d, 14, D3DSAMP_ADDRESSV, D3DTADDRESS_WRAP);
		O_SetSamplerState(d, 14, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR); O_SetSamplerState(d, 14, D3DSAMP_MINFILTER, D3DTEXF_ANISOTROPIC);
		O_SetSamplerState(d, 14, D3DSAMP_MIPFILTER, D3DTEXF_LINEAR); O_SetSamplerState(d, 14, D3DSAMP_MAXANISOTROPY, 4);
	}
	O_SetVertexShader(d, g_farVS);
	// the client's .wdl tile: inside the HD far land's square far_ps leaves it out, so it needs the depth-writing variant
	// only while that square does not reach as far as an unmade chunk can show nearer than the world's end (TileNeedsCover)
	const bool wdlCover = g_coverOn && g_farCoverPS && (g_hfR < 1 || g_hfR * 533.33333f < g_coverReach);
	O_SetPixelShader(d, wdlCover ? g_farCoverPS : g_farPS);
	CoverDraw(d, wdlCover);
	O_SetRenderState(d, D3DRS_FOGENABLE, FALSE);
	if (g_farDraws++ == 0) Log("far terrain: first draw shaded in frame %ld - the client's fog %g..%g, the device's %g..%g, render distance %g, camera at %g %g %g, projection far %g", g_frame,
		g_worldFogStart, g_worldFogEnd, fogStart, fogEnd, g_clip, -S.world._41, -S.world._42, -S.world._43, S.proj._33 != 1.0f ? -S.proj._43 / (S.proj._33 - 1.0f) : 0.0f);
	return true;
}

static void FarEnd(IDirect3DDevice9* d) {
	O_SetVertexShader(d, S.vs);
	O_SetPixelShader(d, S.ps);
	O_SetTexture(d, 15, nullptr);
	O_SetTexture(d, 13, nullptr);
	O_SetTexture(d, 14, nullptr);
	O_SetTexture(d, D3DVERTEXTEXTURESAMPLER1, nullptr);
	O_SetRenderState(d, D3DRS_FOGENABLE, S.rs[D3DRS_FOGENABLE]);
	O_SetTexture(d, 10, nullptr);
	CoverDraw(d, false);
}

// ---- the air (research, 2026-10-10) ----
// One pass over the finished world, right before the client goes on to its glow effect or its
// interface: low haze that glows toward the sun (shaders air_vs.hlsl, air_ps.hlsl). It needs the
// depth of the finished world as a texture (a RESZ copy, like the water's) and what the frame told
// (struct Frame). Only out of doors: without a horizon pass there is no camera position.
static IDirect3DVertexShader9* g_airVS;
static IDirect3DPixelShader9* g_airPS;
static IDirect3DVertexDeclaration9* g_airDecl;
static IDirect3DTexture9* g_airDepth;
static long g_airDepthFrame = -1;     // the frame whose world's depth g_airDepth holds already (Comfy's world end copied it)
static IDirect3DTexture9* g_airWater;    // the depth right after the water, its surface still in it (the grid writes depth; it is taken back after)
static long g_airWaterFrame = -1;
static UINT g_airW, g_airH;
static bool g_airBroken;
static long g_airDoneFrame = -1, g_airPasses;
static float g_airBase; static bool g_airBaseSet; static LARGE_INTEGER g_airLast;
static IDirect3DPixelShader9* g_raysPS[3];       // mask, blur, add (rays_ps.hlsl)
static IDirect3DTexture9* g_raysTex[2];          // quarter size: the mask, the blurred rays
static bool g_raysBroken;
static long g_raysPasses;

static void AirReleaseCopies();

// The sky alone, small: copied out of the picture right before the world's first draw (the sky is
// all there is then). The haze takes its far colour from it.
static IDirect3DTexture9* g_skyTex;
static UINT g_skyW, g_skyH;
static long g_skyFrame = -1;
static bool g_skyBroken, g_skyWhole;
static bool SkyRead();
static void SkyCapture(IDirect3DDevice9* d) {
	if (!g_air || g_paused || g_skyBroken || g_airTune[14] <= 0.0f) return;
	if (g_airTune[17] > 0.5f && SkyRead()) return;            // the haze takes the sky's colours from their table (see AirPass): no picture needed
	IDirect3DSurface9* rt = nullptr;
	if (FAILED(d->GetRenderTarget(0, &rt)) || !rt) return;
	D3DSURFACE_DESC desc; rt->GetDesc(&desc);
	auto make = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, UINT, UINT, DWORD, D3DFORMAT, D3DPOOL, IDirect3DTexture9**, HANDLE*)>(DEV_CreateTexture);
	auto copy = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, IDirect3DSurface9*, const RECT*, IDirect3DSurface9*, const RECT*, D3DTEXTUREFILTERTYPE)>(DEV_StretchRect);
	for (int attempt = 0; attempt < 2; attempt++) {
		UINT w = g_skyWhole ? desc.Width : (desc.Width / 4 > 1 ? desc.Width / 4 : 1), h = g_skyWhole ? desc.Height : (desc.Height / 4 > 1 ? desc.Height / 4 : 1);
		if (!g_skyTex || w != g_skyW || h != g_skyH) {
			if (g_skyTex) { g_skyTex->Release(); g_skyTex = nullptr; }
			HRESULT hr = make(d, w, h, 1, D3DUSAGE_RENDERTARGET, D3DFMT_X8R8G8B8, D3DPOOL_DEFAULT, &g_skyTex, nullptr);
			Log("air: the sky's picture %ux%u: %#lx", w, h, hr);
			if (FAILED(hr) || !g_skyTex) { g_skyTex = nullptr; g_skyBroken = true; break; }
			g_skyW = w; g_skyH = h;
		}
		IDirect3DSurface9* to = nullptr;
		HRESULT hr = E_FAIL;
		if (SUCCEEDED(g_skyTex->GetSurfaceLevel(0, &to)) && to) { hr = copy(d, rt, nullptr, to, nullptr, g_skyWhole ? D3DTEXF_NONE : D3DTEXF_LINEAR); to->Release(); }
		if (SUCCEEDED(hr)) { g_skyFrame = g_frame; break; }
		// a multisampled picture may not shrink on the way: then in full size
		if (g_skyWhole) { Log("air: the sky cannot be copied (%#lx) - the haze keeps the fog's colour", hr); g_skyBroken = true; break; }
		Log("air: the sky does not copy smaller (%#lx), trying in full size", hr);
		g_skyWhole = true;
	}
	rt->Release();
}

static void AirReleaseCopies() {
	if (g_airDepth) { g_airDepth->Release(); g_airDepth = nullptr; }
	if (g_airWater) { g_airWater->Release(); g_airWater = nullptr; }
	for (int i = 0; i < 2; i++) if (g_raysTex[i]) { g_raysTex[i]->Release(); g_raysTex[i] = nullptr; }
	if (g_skyTex) { g_skyTex->Release(); g_skyTex = nullptr; }
	g_skyW = g_skyH = 0; g_skyFrame = -1;
	g_airW = g_airH = 0;
}

static bool AirInit(IDirect3DDevice9* d, UINT w, UINT h) {
	if (g_airBroken) return false;
	if (!g_airVS || !g_airPS || !g_airDecl) {
		size_t n = 0;
		DWORD* vs = (DWORD*)LoadFile("cmproxy_air_vs.bin", &n);
		DWORD* ps = (DWORD*)LoadFile("cmproxy_air_ps.bin", &n);
		HRESULT h1 = E_FAIL, h2 = E_FAIL, h3 = E_FAIL;
		if (vs && ps) {
			h1 = g_airVS ? S_OK : DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const DWORD*, IDirect3DVertexShader9**)>(DEV_CreateVertexShader)(d, vs, &g_airVS);
			h2 = g_airPS ? S_OK : DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const DWORD*, IDirect3DPixelShader9**)>(DEV_CreatePixelShader)(d, ps, &g_airPS);
			const D3DVERTEXELEMENT9 el[2] = { { 0, 0, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0 }, D3DDECL_END() };
			h3 = g_airDecl ? S_OK : d->CreateVertexDeclaration(el, &g_airDecl);
		}
		free(vs); free(ps);
		Log("air: vertex shader %#lx, pixel shader %#lx, declaration %#lx", h1, h2, h3);
		if (FAILED(h1) || FAILED(h2) || FAILED(h3)) { g_airBroken = true; return false; }
	}
	if (g_reszOk < 0) {
		IDirect3D9* d3d = nullptr;
		HRESULT can = D3DERR_NOTAVAILABLE;
		if (SUCCEEDED(d->GetDirect3D(&d3d)) && d3d) {
			can = d3d->CheckDeviceFormat(D3DADAPTER_DEFAULT, D3DDEVTYPE_HAL, D3DFMT_X8R8G8B8, D3DUSAGE_RENDERTARGET, D3DRTYPE_SURFACE, FOURCC_RESZ);
			d3d->Release();
		}
		g_reszOk = can == D3D_OK ? 1 : 0;
	}
	if (!g_reszOk) { g_airBroken = true; Log("air: no RESZ copy of the depth buffer on this driver - switched off"); return false; }
	if (!g_airDepth || w != g_airW || h != g_airH) {
		AirReleaseCopies();
		HRESULT hr = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, UINT, UINT, DWORD, D3DFORMAT, D3DPOOL, IDirect3DTexture9**, HANDLE*)>(DEV_CreateTexture)(
			d, w, h, 1, D3DUSAGE_DEPTHSTENCIL, FOURCC_INTZ, D3DPOOL_DEFAULT, &g_airDepth, nullptr);
		HRESULT hr2 = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, UINT, UINT, DWORD, D3DFORMAT, D3DPOOL, IDirect3DTexture9**, HANDLE*)>(DEV_CreateTexture)(
			d, w, h, 1, D3DUSAGE_DEPTHSTENCIL, FOURCC_INTZ, D3DPOOL_DEFAULT, &g_airWater, nullptr);
		Log("air: depth copies %ux%u: %#lx, %#lx", w, h, hr, hr2);
		if (FAILED(hr) || FAILED(hr2)) { AirReleaseCopies(); g_airBroken = true; return false; }
		g_airW = w; g_airH = h;
	}
	return true;
}

// Without this the haze over water would be summed up down to the sea bed: under its grids the proxy
// puts the depth from before the water back (the client draws the characters after the water, and a
// swimmer's legs must stay in the picture). Seen from the shore that drew the edge of the shelf as
// a line across the sea (run cm-121).
static void AirWaterDepth(IDirect3DDevice9* d) {
	if (!g_air || g_paused || !Outdoors() || g_airBroken) return;
	IDirect3DSurface9* rt = nullptr;
	if (FAILED(d->GetRenderTarget(0, &rt)) || !rt) return;
	D3DSURFACE_DESC desc; rt->GetDesc(&desc); rt->Release();
	if (!AirInit(d, desc.Width, desc.Height)) return;
	DWORD pointSize = 0; d->GetRenderState(D3DRS_POINTSIZE, &pointSize);
	O_SetTexture(d, 0, g_airWater);
	O_SetRenderState(d, D3DRS_POINTSIZE, RESZ_CODE);
	O_SetRenderState(d, D3DRS_POINTSIZE, pointSize);
	O_SetTexture(d, 0, S.tex[0]);
	g_airWaterFrame = g_frame;
}

// The rays' own things: three pixel shaders and two quarter-size pictures.
static bool RaysInit(IDirect3DDevice9* d, UINT w, UINT h) {
	if (g_raysBroken) return false;
	if (!g_raysPS[0]) {
		static const char* files[3] = { "cmproxy_rays_mask_ps.bin", "cmproxy_rays_blur_ps.bin", "cmproxy_rays_add_ps.bin" };
		HRESULT hr[3] = { E_FAIL, E_FAIL, E_FAIL };
		for (int i = 0; i < 3; i++) {
			size_t n = 0;
			DWORD* ps = (DWORD*)LoadFile(files[i], &n);
			if (ps) hr[i] = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const DWORD*, IDirect3DPixelShader9**)>(DEV_CreatePixelShader)(d, ps, &g_raysPS[i]);
			free(ps);
		}
		Log("rays: pixel shaders %#lx %#lx %#lx", hr[0], hr[1], hr[2]);
		if (FAILED(hr[0]) || FAILED(hr[1]) || FAILED(hr[2])) { g_raysBroken = true; return false; }
	}
	if (!g_raysTex[0]) {
		HRESULT hr[2];
		for (int i = 0; i < 2; i++)
			hr[i] = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, UINT, UINT, DWORD, D3DFORMAT, D3DPOOL, IDirect3DTexture9**, HANDLE*)>(DEV_CreateTexture)(
				d, w / 4 > 1 ? w / 4 : 1, h / 4 > 1 ? h / 4 : 1, 1, D3DUSAGE_RENDERTARGET, D3DFMT_X8R8G8B8, D3DPOOL_DEFAULT, &g_raysTex[i], nullptr);
		Log("rays: pictures %ux%u: %#lx %#lx", w / 4, h / 4, hr[0], hr[1]);
		if (FAILED(hr[0]) || FAILED(hr[1])) { g_raysBroken = true; return false; }
	}
	return true;
}

// ---- the sky (2026-10-11) ----
// What the client knows about its sky in the frame at hand, read from its day-and-night record at
// 0xCE9B60 (the places were held against tools\lightdb.py and against the dome's own corners, runs
// cm-195 and cm-197): the clock, the camera, the light data's colours and the cloud density.
// The sun: its picture stands in the same quarter of the sky all day (x = y in world axes) and only
// climbs and sinks - 85 degrees up at noon, 14.5 degrees an hour before, 10 an hour after (measured
// at fourteen hours of the day, run cm-197; under 5 degrees the client draws no picture, there the
// line is carried on).
static struct Sky {
	long frame; bool known;
	float clock;               // 0..1, 0.5 = noon
	float sun[3];              // toward the sun, world axes (z up)
	float rgb[6][3];           // sky top, sky middle, band 1, band 2, smog, fog
	float halo[3], edge[3], base[3], diffuse[3], ambient[3];
	float density;             // the light data's cloud density
	float cam[3];              // the camera in the world
} g_sky = { -1, false };
// How many degrees the sun stands over the horizon at a clock of 0..1 (the line above).
static float SunUpAt(float clock) {
	const float h = clock * 24.0f, up = h <= 12.0f ? 85.0f - 14.5f * (12.0f - h) : 85.0f - 10.0f * (h - 12.0f);
	return up < -89.0f ? -89.0f : up;
}
// The moon the same way. Its picture stands in the sun's quarter of the sky (x = y) and is up from
// about 22:17 to 03:35: measured every half hour from 18:00 to 08:30 at the Crossroads (run cm-275,
// [log] sky) - 7.0 degrees at 22:30, 23.9, 40.9, 55.0 at midnight, 48.1, 39.8, 31.5, 23.2, 14.9, 6.6
// at 03:00, 0.8 at 03:30. (From 20:30 to 22:17 and from 03:35 to 06:08 the client draws neither.
// Where the moon stands low another picture is drawn before it, 146 to 158 degrees round: the first
// four-corner draw of the sky is not always the moon.)
// Since cm-345 the height comes from the client's own table where it is known (the angle from
// straight up, as stretched by SkyMoon or not), which gives the same as the measurements to the
// tenth of a degree; the measured line stays for another exe.
static float MoonUpAt(float clock) {
	if (MoonKnown()) {
		const float up = 90.0f - MoonKey(MOON_AT[0], 5, clock) * 57.29578f;
		return up < -89.0f ? -89.0f : up;
	}
	static const float T[][2] = { { 22.29f, 0.0f }, { 22.5f, 7.0f }, { 23.0f, 23.9f }, { 23.5f, 40.9f }, { 24.0f, 55.0f }, { 24.5f, 48.1f }, { 25.0f, 39.8f }, { 25.5f, 31.5f },
		{ 26.0f, 23.2f }, { 26.5f, 14.9f }, { 27.0f, 6.6f }, { 27.5f, 0.8f }, { 27.6f, 0.0f } };
	const int n = sizeof T / sizeof T[0];
	float h = clock * 24.0f;
	if (h < 12.0f) h += 24.0f;
	if (h <= T[0][0] || h >= T[n - 1][0]) return -89.0f;
	for (int i = 0; i + 1 < n; i++)
		if (h <= T[i + 1][0]) return T[i][1] + (T[i + 1][1] - T[i][1]) * (h - T[i][0]) / (T[i + 1][0] - T[i][0]);
	return -89.0f;
}
// The height of the light the shadows are reckoned with (degrees; it stands in the sun's quarter of
// the sky), and how strong they are (0..1). Until 2026-10-12 it was the sun alone: under 12 degrees
// its shadows faded and under 4 there were none, as they grow without end while it sinks. But
// Kalimdor's clock runs twelve hours off the wall clock (map_template.time_offset 43200), so who
// plays in the morning plays at dusk and by night - the owner, at 08:12: "I see no shadows at all",
// then: "take a fixed angle for that time, one that is acceptable", and: "by night the moon's place,
// please".
//   [shadow] lowest: the light never stands lower than that many degrees (0 = no such floor, and
//                    shadows fade under 12 degrees as before);
//   [shadow] moon:   where the moon stands higher than the sun (and than the floor), it is the light.
// So the day runs: the sun down to the floor (25 degrees at 18:00), the floor until the moon has
// climbed over it (23:02), the moon over midnight, the floor again from 01:53, the sun from 07:52.
// With [sky] moon (cm-345) the moon keeps the stars' hours, and climbs over the floor at 22:03 and
// sinks under it at 03:02 (stars 20:30 to 05:30).
static float ShadowLightUp(float clock, float* strength) {
	const float lowest = g_smTune[14], sun = SunUpAt(clock), moon = g_smTune[15] > 0.5f ? MoonUpAt(clock) : -89.0f;
	float up = moon > sun ? moon : sun;
	if (lowest >= 1.0f) {
		const float least = lowest > 80.0f ? 80.0f : lowest;
		if (strength) *strength = 1.0f;
		return up > least ? up : least;
	}
	if (strength) { const float low = (up - 4.0f) / 8.0f; *strength = low < 0.0f ? 0.0f : low > 1.0f ? 1.0f : low; }
	return up;
}
static void SkyColour(DWORD c, float* out) { out[0] = ((c >> 16) & 255) / 255.0f; out[1] = ((c >> 8) & 255) / 255.0f; out[2] = (c & 255) / 255.0f; }
static bool SkyRead() {
	if (g_sky.frame == g_frame) return g_sky.known;
	g_sky.frame = g_frame; g_sky.known = false;
	if (!HorizonVar()) return false;
	float clock = *(const float*)0xCE9B64;
	if (!(clock >= 0.0f && clock <= 1.0f)) return false;
	g_sky.clock = clock;
	float e = SunUpAt(clock) * 0.01745329f;
	g_sky.sun[0] = g_sky.sun[1] = cosf(e) * 0.70710678f; g_sky.sun[2] = sinf(e);
	const DWORD* c = (const DWORD*)0xCE9C0C;                // diffuse, ambient, then the six of the sky, sun halo, cloud edge, cloud base
	SkyColour(c[0], g_sky.diffuse); SkyColour(c[1], g_sky.ambient);
	for (int i = 0; i < 6; i++) SkyColour(c[2 + i], g_sky.rgb[i]);
	SkyColour(c[8], g_sky.halo); SkyColour(c[9], g_sky.edge); SkyColour(c[10], g_sky.base);
	g_sky.density = *(const float*)0xCE9C64;
	memcpy(g_sky.cam, (const void*)0xCE9B78, 12);
	g_sky.known = true;
	return true;
}

// The light the water's glint comes from with [water] spectrum = 1 (cut 7). The client's own light (light0)
// points the same way all day (section 3.4) and is not where the sun stands: the path of light on the water
// lay anywhere but under the sun. Now the sun's place by the clock, as the sky dome and the shadows have it
// (SunUpAt: one compass direction all day, x = y, only its height changes), and once it is down the moon's
// (MoonUpAt, the same quarter of the sky). A body fades in from one degree under the horizon to two over it;
// with neither up there is no glint. The sun's light takes the hue of the light data's direct light (orange
// at dusk); the moon's is a pale blue-white at [water] moonLight. Discs: [water] sunSize, moonSize (degrees,
// radius - the path of light is as wide as the disc). which: 1 sun, 2 moon, 3 neither. False where the clock
// is unknown (indoors, no sky): then the client's light as before.
static bool WaterBody(float dir[3], float* radius, float rgb[3], int* which) {
	if (!SkyRead()) return false;
	const float sun = SunUpAt(g_sky.clock), moon = MoonUpAt(g_sky.clock);
	const bool bySun = sun > -1.0f || moon <= -1.0f;
	const float up = bySun ? sun : moon;
	const float e = (up > 0.0f ? up : 0.0f) * 0.01745329f;
	dir[0] = dir[1] = cosf(e) * 0.70710678f; dir[2] = sinf(e);
	float seen = (up + 1.0f) / 3.0f; seen = seen < 0.0f ? 0.0f : seen > 1.0f ? 1.0f : seen;
	if (bySun) {
		const float* c = g_sky.diffuse;
		float m = c[0] > c[1] ? c[0] : c[1]; m = m > c[2] ? m : c[2];
		for (int k = 0; k < 3; k++) rgb[k] = (m > 0.05f ? c[k] / m : 1.0f) * seen;   // the hue alone (a third of white in it made the evening path white, run wa-002)
		*radius = g_specTune[0] * 0.01745329f;
	} else {
		static const float MOON[3] = { 0.75f, 0.85f, 1.0f };
		for (int k = 0; k < 3; k++) rgb[k] = MOON[k] * g_specTune[8] * seen;
		*radius = g_specTune[1] * 0.01745329f;
	}
	*which = seen > 0.0f ? (bySun ? 1 : 2) : 3;
	return true;
}

// The open sea far off (shaders\sea_open.hlsli, 2026-10-15): the real water as it turns into the far sea,
// the far terrain's sea and the sea under the horizon share one look. Its roughness: the spectrum's slopes
// once the texture's mips have averaged them all away (the coarse and the fine tile's variance, [water]
// chopA + chopB), of which [water] sparkle becomes roughness, plus [water] rough - what water_ps.hlsl
// reaches by itself far off.
static float OpenSeaRough() { return g_specTune[5] + g_specTune[6] * (g_specTune[3] + g_specTune[4]); }
// c120, c121 for the far terrain's sea and the sea under the horizon: toward the sun or the moon (xyz) and
// its disc's radius (w); its light on the water, strength ([water] tune5) and the setting in it (rgb), and
// the roughness (w). Black where the spectrum is off, the water is off or neither is up - no glint then,
// as on the water itself.
static void OpenSeaLight(float c[2][4]) {
	static long frame = -1;
	static float kept[2][4];
	if (frame != g_frame) {             // once a frame: the far terrain asks at each of its 100-odd draws
		frame = g_frame;
		float dir[3] = { 0.0f, 0.0f, 1.0f }, radius = 0.04f, rgb[3] = { 0.0f, 0.0f, 0.0f };
		int which = 0;
		const bool on = g_water && !g_paused && g_spectrum && !g_oceanBroken && !g_waterBroken && WaterBody(dir, &radius, rgb, &which) && which != 3;
		kept[0][0] = dir[0]; kept[0][1] = dir[1]; kept[0][2] = dir[2]; kept[0][3] = radius;
		for (int k = 0; k < 3; k++) kept[1][k] = on ? rgb[k] * g_tune[5] : 0.0f;
		kept[1][3] = OpenSeaRough();
	}
	memcpy(c, kept, sizeof kept);
}

// Research ([test] weather, 2026-10-14): what the weather's strength does in the client. The owner:
// "find out first whether the sub-parameter at the client really changes anything (the strength of
// rain, say)". The server's SMSG_WEATHER (0x2F4, case 0x48FA5F of the dispatcher 0x48F690) ends in
// the client's setter 0x67BAF0: thiscall on the weather object at [0xC6326C] with the type (0..3,
// anything else is ignored), the grade (0..1) and a flag (0 = at once, else it fades over).
//   [test] weather = "type grade; type grade; ..."   the proxy calls that setter itself, from Present
//                    (the client's own thread), one entry every [test] weatherEvery seconds from the
//                    first frame of the world, the last one kept; again whenever the server's weather
//                    overwrote it. Only the test client is meant; nothing goes to the server.
//   [log] weather = N   every N frames the weather object's fields and the sky's copy of its strength.
typedef void(__thiscall* WeatherSetFn)(void* self, int type, float grade, int fade);
static unsigned char* WeatherObject() {
	static int known = -1;
	if (known < 0) {
		static const unsigned char HEAD[14] = { 0x55, 0x8B, 0xEC, 0xA0, 0x84, 0xB5, 0xC7, 0x00, 0x84, 0xC0, 0x56, 0x57, 0x8B, 0xF1 };
		MEMORY_BASIC_INFORMATION code = {};
		known = HorizonVar() && VirtualQuery((void*)0x67BAF0, &code, sizeof code) && code.State == MEM_COMMIT
			&& !(code.Protect & (PAGE_NOACCESS | PAGE_GUARD)) && memcmp((void*)0x67BAF0, HEAD, sizeof HEAD) == 0 ? 1 : 0;
		Log("weather: the client's weather setter %s", known ? "is where build 5875 keeps it" : "was not found (another exe): [test] weather does nothing");
	}
	if (!known) return nullptr;
	unsigned char* w = *(unsigned char**)0xC6326C;
	MEMORY_BASIC_INFORMATION data = {};
	if (!w || !VirtualQuery(w, &data, sizeof data) || data.State != MEM_COMMIT || !(data.Protect & PAGE_READWRITE)) return nullptr;
	return w;
}
static void WeatherTest() {
	if (!g_weatherTest[0] && g_weatherLog <= 0) return;
	// in the world: the sky dome was drawn (the sky record's clock runs on the character screen too)
	if (!SkyRead() || g_fr.skyFrame < g_frame - 1) return;
	unsigned char* w = WeatherObject();
	if (!w) return;
	if (!g_qpcFreq.QuadPart) QueryPerformanceFrequency(&g_qpcFreq);
	LARGE_INTEGER now; QueryPerformanceCounter(&now);
	static LARGE_INTEGER t0;
	if (!t0.QuadPart) t0 = now;
	const float secs = (float)((now.QuadPart - t0.QuadPart) / (double)g_qpcFreq.QuadPart);
	if (g_weatherTest[0]) {
		static int types[8]; static float grades[8]; static int n = -1;
		if (n < 0) {
			n = 0;
			const char* p = g_weatherTest;
			while (n < 8 && *p) {
				int t = 0, used = 0; float g = 0.0f;
				if (sscanf_s(p, " %d %f%n", &t, &g, &used) < 2 || used <= 0) break;
				types[n] = t; grades[n] = g < 0.0f ? 0.0f : g > 1.0f ? 1.0f : g; n++;
				p += used;
				while (*p == ' ' || *p == ';' || *p == ',') p++;
			}
			Log("weather: test list of %d entries, one every %g s: %s", n, g_weatherEvery, g_weatherTest);
		}
		if (n > 0) {
			// weatherEvery <= 0: the entry follows the game clock instead, one per minute from the first
			// minute the runner holds (runs\...\run-cm.ps1 -TimeList 720,721,...): the pictures and the
			// entries then cannot run apart
			int i = g_weatherEvery > 0.0f ? (int)(secs / g_weatherEvery) : (int)(g_sky.clock * 1440.0f + 0.5f) - (int)(-g_weatherEvery + 0.5f);
			if (i < 0) i = 0;
			if (i >= n) i = n - 1;
			static int applied = -1;
			// the server's packet goes through the same setter and leaves its grade at +0x00 (+0x20 is no
			// measure: the setter writes it only when the type changes against the objects that exist)
			const bool overwritten = applied == i && fabsf(*(float*)w - grades[i]) > 1e-4f;
			if (applied != i || overwritten) {
				((WeatherSetFn)0x67BAF0)(w, types[i], grades[i], g_weatherFade);   // 1 = the fade the server's SMSG_WEATHER asks for (its byte 0: the handler 0x48FA8E passes byte == 0)
				Log("weather: test %d of %d set - type %d, grade %.2f, %.1f s in the world%s", i + 1, n, types[i], grades[i], secs, overwritten ? " (the server's weather had come in between)" : "");
				applied = i;
			}
		}
	}
	if (g_weatherLog > 0 && g_frame % g_weatherLog == 0) {
		const float* f = (const float*)w;
		Log("weather: %.1f s, type %d, objects %s/%s/%s, grade %.3f, was %.3f, now %.3f, goal %.3f, from %.3f, +0x14 %.3f, flags %u %u | sky's copy %.3f, cloud density %.3f",
			secs, *(int*)(w + 0x20), *(void**)(w + 0x28) ? "rain" : "-", *(void**)(w + 0x2C) ? "snow" : "-", *(void**)(w + 0x30) ? "sand" : "-",
			f[0], f[1], f[2], f[3], f[4], f[5], (unsigned)w[0x24], (unsigned)w[0x25], *(const float*)0xCE9BA0, *(const float*)0xCE9C64);
	}
}

// [sky] dome: the client's sky dome with a colour worked out for every pixel (shaders dome_vs.hlsl,
// dome_ps.hlsl say what and why). The proxy lets the client's own draw go through with its shaders.
static IDirect3DVertexShader9* g_domeVS;
static IDirect3DPixelShader9* g_domePS;
static IDirect3DTexture9* g_domeLut;
static bool g_domeBroken, g_domeLut16;
static long g_domeDraws;
static long g_domeSeaFrame = -1;     // the last frame whose dome painted the sea below the horizon (the haze then takes it for sea)
static bool g_domeDepth;             // the dome's draw at hand writes the sea's depth (DomeBegin opened the depth range for it)
// The dome's make-up, measured (run cm-197): a cap of a ball of radius 1 whose middle lies 0.707
// under the camera - the zenith, five rings, and the colours run in straight lines between them.
static const float DOME_R[6] = { 0.0f, 0.5084f, 0.5876f, 0.6613f, 0.6844f, 0.7071f };
static const float DOME_Z[6] = { 0.2929f, 0.1540f, 0.1020f, 0.0430f, 0.0220f, 0.0f };
enum { DOME_N = 256 };
// The table the pixel shader reads: the client's own colour at every height (x = sqrt of the sine of
// the height above the horizon, which gives the low rings room), its kinks rounded.
static void DomeTable() {
	static float raw[DOME_N][3], soft[DOME_N][3];
	for (int k = 0; k < DOME_N; k++) {
		float x = (k + 0.5f) / DOME_N, s = x * x;
		float t = s >= 0.9999f ? 1.0e5f : s / sqrtf(1.0f - s * s);     // the tangent of the height
		int i = 0; float f = 0.0f;
		for (i = 0; i < 5; i++) {                                        // the pair of rings the line of sight passes between
			float den = (DOME_Z[i + 1] - DOME_Z[i]) - t * (DOME_R[i + 1] - DOME_R[i]);
			f = fabsf(den) > 1e-9f ? (t * DOME_R[i] - DOME_Z[i]) / den : 0.0f;
			if (f <= 1.0f || i == 4) break;
		}
		f = f < 0.0f ? 0.0f : f > 1.0f ? 1.0f : f;
		for (int j = 0; j < 3; j++) raw[k][j] = g_sky.rgb[i][j] + (g_sky.rgb[i + 1][j] - g_sky.rgb[i][j]) * f;
	}
	float sigma = g_domeTune[2] < 0.0f ? 0.0f : g_domeTune[2] > 20.0f ? 20.0f : g_domeTune[2];
	int reach = (int)(sigma * 3.0f + 0.5f);
	for (int k = 0; k < DOME_N; k++) {
		float sum[3] = { 0, 0, 0 }, weight = 0.0f;
		for (int o = -reach; o <= reach; o++) {
			int at = k + o < 0 ? 0 : k + o >= DOME_N ? DOME_N - 1 : k + o;
			float w = sigma > 0.01f ? expf(-0.5f * o * o / (sigma * sigma)) : 1.0f;
			for (int j = 0; j < 3; j++) sum[j] += raw[at][j] * w;
			weight += w;
		}
		for (int j = 0; j < 3; j++) soft[k][j] = sum[j] / weight;
	}
	D3DLOCKED_RECT lr;
	if (FAILED(g_domeLut->LockRect(0, &lr, nullptr, 0)) || !lr.pBits) return;
	if (g_domeLut16) {
		unsigned short* p = (unsigned short*)lr.pBits;                   // red, green, blue, alpha
		for (int k = 0; k < DOME_N; k++, p += 4) { for (int j = 0; j < 3; j++) p[j] = (unsigned short)(soft[k][j] * 65535.0f + 0.5f); p[3] = 65535; }
	} else {
		DWORD* p = (DWORD*)lr.pBits;
		for (int k = 0; k < DOME_N; k++) p[k] = 0xFF000000 | ((DWORD)(soft[k][0] * 255.0f + 0.5f) << 16) | ((DWORD)(soft[k][1] * 255.0f + 0.5f) << 8) | (DWORD)(soft[k][2] * 255.0f + 0.5f);
	}
	g_domeLut->UnlockRect(0);
}
// The table for the frame at hand, made once a frame: for the dome's own picture, and for the haze,
// which takes the far land's colour from it ([air] skyFrom).
static bool DomeLut(IDirect3DDevice9* d) {
	static bool broken;
	static long made = -1;
	if (broken || !SkyRead()) return false;
	if (!g_domeLut) {
		auto make = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, UINT, UINT, DWORD, D3DFORMAT, D3DPOOL, IDirect3DTexture9**, HANDLE*)>(DEV_CreateTexture);
		HRESULT hr = make(d, DOME_N, 1, 1, 0, D3DFMT_A16B16G16R16, D3DPOOL_MANAGED, &g_domeLut, nullptr);
		g_domeLut16 = SUCCEEDED(hr) && g_domeLut;
		if (!g_domeLut16) hr = make(d, DOME_N, 1, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &g_domeLut, nullptr);
		Log("sky: the table of the sky's colours %#lx (%d bits a colour)", hr, g_domeLut16 ? 16 : 8);
		if (FAILED(hr) || !g_domeLut) { g_domeLut = nullptr; broken = true; return false; }
		made = -1;
	}
	if (made != g_frame) { DomeTable(); made = g_frame; }
	return true;
}
// [sky] domeSoft, domeTop as the shaders take them (dome_ps.hlsl Look.zw, air_haze.hlsli SkySoft): the knee (0 = off) and
// the top above it
static void DomeSoftConst(float* out) {
	const float k = g_domeSoft[0] < 0.0f ? 0.0f : g_domeSoft[0] > 0.95f ? 0.95f : g_domeSoft[0];
	const float t = g_domeSoft[1] > 1.0f ? 1.0f : g_domeSoft[1];
	out[0] = k; out[1] = t < k + 0.05f ? k + 0.05f : t;
}
static bool DomeBegin(IDirect3DDevice9* d, UINT verts) {
	if (!g_dome || g_paused || g_domeBroken) return false;
	if (!SkyRead()) return false;
	if (!g_domeVS) {
		size_t n = 0;
		DWORD* vs = (DWORD*)LoadFile("cmproxy_dome_vs.bin", &n);
		DWORD* ps = (DWORD*)LoadFile("cmproxy_dome_ps.bin", &n);
		HRESULT h1 = E_FAIL, h2 = E_FAIL;
		if (vs && ps) {
			h1 = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const DWORD*, IDirect3DVertexShader9**)>(DEV_CreateVertexShader)(d, vs, &g_domeVS);
			h2 = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const DWORD*, IDirect3DPixelShader9**)>(DEV_CreatePixelShader)(d, ps, &g_domePS);
		}
		free(vs); free(ps);
		Log("sky: the dome's vertex shader %#lx, pixel shader %#lx", h1, h2);
		if (FAILED(h1) || FAILED(h2)) { g_domeBroken = true; return false; }
	}
	if (!DomeLut(d)) { g_domeBroken = true; return false; }
	VsBorrow(d);
	D3DMATRIX wv, wvp;
	MatMul(S.world, S.view, wv); MatMul(wv, S.proj, wvp);
	O_SetVSConst(d, VS_BORROWED_FROM, (const float*)&wvp, 4);
	// c63..c68 and c120, c121: the sea under the horizon (dome_ps.hlsl), with the far terrain's sea: the same
	// colour, light, fog and glint as it (FarBegin). Light and fog of the last world draw - the sky comes
	// before any of this frame's. Only while the far terrain draws its sea, and with the camera over the sea's level.
	const bool rec = g_fr.worldFrame >= 0 && g_fr.fogEnd > 1.5f && g_fr.fogEnd > g_fr.fogStart;
	const bool sea = rec && FarSeaOn() && g_sky.cam[2] > 1.0f;
	float fogStart = rec ? g_fr.fogStart : g_worldFogStart, fogEnd = rec ? g_fr.fogEnd : g_worldFogEnd;
	if (sea) DeviceFog(fogStart, fogEnd);
	const D3DLIGHT9& L = g_fr.sun;
	float len = sqrtf(L.Direction.x * L.Direction.x + L.Direction.y * L.Direction.y + L.Direction.z * L.Direction.z);
	float up = len > 1e-6f ? -L.Direction.z / len : 0.0f; if (up < 0.0f) up = 0.0f;
	const DWORD fog = g_fr.fog;
	// The far land's water map, where it marks the .wdl's holes (2026-10-16): the sea writes no depth where its line
	// of sight meets level 0 over dry land. Written there, it lay in front of all far land below 0 - Un'Goro, the
	// Shimmering Flats - and they stayed sea with the water map on (run wf-016). Over water and holes as before
	// (written over the holes alone, plates and seams came back, run wf-020).
	IDirect3DTexture9* holes = sea && g_farWaterMap ? FarWater(d) : nullptr;
	const int holeMap = MapNow();
	if (holes && !(holeMap >= 0 && holeMap < FAR_MAPS && g_farWaterHoles[holeMap])) holes = nullptr;
	float p[9][4] = {
		{ g_sky.sun[0], g_sky.sun[1], g_sky.sun[2], g_domeTune[0] },                 // c60
		{ g_sky.halo[0], g_sky.halo[1], g_sky.halo[2], g_domeTune[1] },              // c61
		{ g_domeTune[3], holes ? 1.0f : 0.0f, 0, 0 },                                // c62 grain; the water map with its holes is bound; zw [sky] domeSoft, domeTop (below)
		{ g_farTune[10], g_farTune[11], g_farTune[12], sea ? 1.0f : 0.0f },           // c63 the far sea's colour; drawn or not
		{ fogStart, fogEnd, g_clip, g_farTune[7] > 1.0f ? g_farTune[7] : 1.0f },      // c64 the fog as the far terrain carries it
		{ g_sky.cam[2], g_farTune[2], g_sky.cam[0], g_sky.cam[1] },                   // c65 the camera's height, the far sea's mist, the camera's world x, y
		{ ((fog >> 16) & 255) / 255.0f, ((fog >> 8) & 255) / 255.0f, (fog & 255) / 255.0f, 0 },   // c66
		{ L.Ambient.r + L.Diffuse.r * up, L.Ambient.g + L.Diffuse.g * up, L.Ambient.b + L.Diffuse.b * up, 0 },   // c67 the even light
		{ S.view._13, S.view._23, S.view._33, 0 },                                   // c68 the line of sight
	};
	DomeSoftConst(&p[2][2]);
	O_SetPSConst(d, 60, &p[0][0], 9);
	float seaLight[2][4];
	OpenSeaLight(seaLight);
	O_SetPSConst(d, 120, &seaLight[0][0], 2);
	if (sea) g_domeSeaFrame = g_frame;
	// c69: the sea writes the depth the far terrain would have at its distance (the last frame's far
	// projection and depth range), so that every later pass takes it for the far terrain's sea, not for sky.
	// For this one draw the depth range is opened to 0..1 and the depth written; DomeEnd puts both back.
	const bool depthToo = sea && g_fr.farFrame >= 0 && g_fr.farMaxZ > g_fr.farMinZ && g_fr.farProj._34 > 0.5f;
	const float seaDepth[4] = { depthToo ? g_fr.farMinZ : 0.0f, depthToo ? g_fr.farMaxZ - g_fr.farMinZ : 0.0f, g_fr.farProj._33, g_fr.farProj._43 };
	O_SetPSConst(d, 69, seaDepth, 1);
	g_domeDepth = depthToo;
	if (depthToo) {
		D3DVIEWPORT9 vp = S.vp;
		vp.MinZ = 0.0f; vp.MaxZ = 1.0f;
		DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const D3DVIEWPORT9*)>(DEV_SetViewport)(d, &vp);
		O_SetRenderState(d, D3DRS_ZWRITEENABLE, TRUE);
	}
	O_SetTexture(d, 15, g_domeLut);
	O_SetSamplerState(d, 15, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP); O_SetSamplerState(d, 15, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
	O_SetSamplerState(d, 15, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR); O_SetSamplerState(d, 15, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
	O_SetSamplerState(d, 15, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
	if (holes) {
		O_SetTexture(d, 14, holes);
		O_SetSamplerState(d, 14, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP); O_SetSamplerState(d, 14, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
		O_SetSamplerState(d, 14, D3DSAMP_MAGFILTER, D3DTEXF_POINT); O_SetSamplerState(d, 14, D3DSAMP_MINFILTER, D3DTEXF_POINT);
		O_SetSamplerState(d, 14, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
	}
	O_SetVertexShader(d, g_domeVS);
	O_SetPixelShader(d, g_domePS);
	if (g_domeDraws++ == 0) Log("sky: the dome first drawn by the proxy in frame %ld - clock %.3f, the sun %.1f degrees up, glow %g, arch %g, rounding %g, grain %g", g_frame, g_sky.clock,
		asinf(g_sky.sun[2]) * 57.29578f, g_domeTune[0], g_domeTune[1], g_domeTune[2], g_domeTune[3]);
	return true;
}
static void DomeEnd(IDirect3DDevice9* d) {
	O_SetVertexShader(d, S.vs);
	O_SetPixelShader(d, S.ps);
	O_SetTexture(d, 15, nullptr);
	O_SetTexture(d, 14, nullptr);
	if (g_domeDepth) {
		g_domeDepth = false;
		DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const D3DVIEWPORT9*)>(DEV_SetViewport)(d, &S.vp);
		O_SetRenderState(d, D3DRS_ZWRITEENABLE, S.rs[D3DRS_ZWRITEENABLE]);
	}
}

static void AirDraw(IDirect3DDevice9* d) {
	static const float TRIANGLE[3][4] = { { -1, 1, 0, 1 }, { 3, 1, 0, 1 }, { -1, -3, 0, 1 } };
	DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DPRIMITIVETYPE, UINT, const void*, UINT)>(DEV_DrawPrimitiveUP)(d, D3DPT_TRIANGLELIST, 1, TRIANGLE, 16);
}

// ---- the clouds (2026-10-11) ----
// [sky] clouds: a layer of cloud with depth, marched for every pixel (clouds_ps.hlsl says how). The
// pass runs right after the client's sky dome: its own clouds - the next draw, one flat sheet of 177
// corners with a noise picture - are left out, and the world is drawn over ours.
static IDirect3DVolumeTexture9* g_cloudNoise;
static IDirect3DTexture9* g_cloudTex;            // the marched clouds, a fraction of the picture's size
static IDirect3DTexture9* g_cloudPlace;          // where they are along each line of sight (the march's second picture; only with 16 bits a colour)
static IDirect3DPixelShader9* g_cloudFrontPS;    // cloudfront_ps.hlsl
static long g_cloudFronts;
static IDirect3DPixelShader9* g_cloudPS[2];      // March, Lay
static UINT g_cloudW, g_cloudH;
static bool g_cloudsBroken, g_cloudHalf;
static float g_cloudNow[7];                      // this frame's layer for the shadows: base, thickness, how full, drift x and y, 1 / big size, 1 / small size
static IDirect3DPixelShader9* g_shadowPS;        // shadow_ps.hlsl
static bool g_shadowBroken;
static long g_shadowPasses;
static long g_cloudPasses, g_cloudFrame = -1;

static void CloudRelease(bool all) {
	if (g_cloudTex) { g_cloudTex->Release(); g_cloudTex = nullptr; }
	if (g_cloudPlace) { g_cloudPlace->Release(); g_cloudPlace = nullptr; }
	g_cloudW = g_cloudH = 0;
	if (!all) return;
	if (g_cloudFrontPS) { g_cloudFrontPS->Release(); g_cloudFrontPS = nullptr; }
	if (g_cloudNoise) { g_cloudNoise->Release(); g_cloudNoise = nullptr; }
	for (int i = 0; i < 2; i++) if (g_cloudPS[i]) { g_cloudPS[i]->Release(); g_cloudPS[i] = nullptr; }
	if (g_shadowPS) { g_shadowPS->Release(); g_shadowPS = nullptr; }
	g_shadowBroken = false;
}

// The block of noise the clouds are cut from: 64 x 64 x 64, the same on every side so that it can be
// laid end to end. Red: a soft rolling noise swollen by round cells (the big billows). Green: round
// cells in three sizes (small lumps). Blue: finer ones. Alpha: slow rolling noise (where the sky is
// fuller). Reckoned once, when the clouds are first switched on.
static unsigned CloudHash(int x, int y, int z, unsigned seed) {
	unsigned h = (unsigned)x * 374761393u + (unsigned)y * 668265263u + (unsigned)z * 2246822519u + seed * 3266489917u;
	h = (h ^ (h >> 13)) * 1274126177u;
	return h ^ (h >> 16);
}
static float CloudCells(float x, float y, float z, int cells, unsigned seed) {
	float px = x * cells, py = y * cells, pz = z * cells, best = 1.0e9f;
	int ix = (int)floorf(px), iy = (int)floorf(py), iz = (int)floorf(pz);
	for (int dz = -1; dz <= 1; dz++) for (int dy = -1; dy <= 1; dy++) for (int dx = -1; dx <= 1; dx++) {
		int cx = ix + dx, cy = iy + dy, cz = iz + dz;
		unsigned h = CloudHash(((cx % cells) + cells) % cells, ((cy % cells) + cells) % cells, ((cz % cells) + cells) % cells, seed);
		float fx = cx + (h & 1023) / 1023.0f - px, fy = cy + ((h >> 10) & 1023) / 1023.0f - py, fz = cz + ((h >> 20) & 1023) / 1023.0f - pz;
		float d2 = fx * fx + fy * fy + fz * fz;
		if (d2 < best) best = d2;
	}
	float d = sqrtf(best);
	return d > 1.0f ? 0.0f : 1.0f - d;          // 1 at a cell's middle, 0 a cell away
}
static float CloudFade(float t) { return t * t * t * (t * (t * 6.0f - 15.0f) + 10.0f); }
static float CloudGrad(unsigned h, float x, float y, float z) {
	switch (h % 12) {
	case 0: return x + y; case 1: return -x + y; case 2: return x - y; case 3: return -x - y;
	case 4: return x + z; case 5: return -x + z; case 6: return x - z; case 7: return -x - z;
	case 8: return y + z; case 9: return -y + z; case 10: return y - z; default: return -y - z;
	}
}
static float CloudRoll(float x, float y, float z, int period, unsigned seed) {
	float px = x * period, py = y * period, pz = z * period;
	int ix = (int)floorf(px), iy = (int)floorf(py), iz = (int)floorf(pz);
	float fx = px - ix, fy = py - iy, fz = pz - iz, u = CloudFade(fx), v = CloudFade(fy), w = CloudFade(fz);
	float n[8];
	for (int k = 0; k < 8; k++) {
		int ox = k & 1, oy = (k >> 1) & 1, oz = (k >> 2) & 1;
		n[k] = CloudGrad(CloudHash((ix + ox) % period, (iy + oy) % period, (iz + oz) % period, seed), fx - ox, fy - oy, fz - oz);
	}
	float a = n[0] + (n[1] - n[0]) * u, b = n[2] + (n[3] - n[2]) * u, c = n[4] + (n[5] - n[4]) * u, e = n[6] + (n[7] - n[6]) * u;
	float ab = a + (b - a) * v, ce = c + (e - c) * v;
	return ab + (ce - ab) * w;                 // about -1..1
}
static bool CloudNoise(IDirect3DDevice9* d) {
	enum { N = 64 };
	LARGE_INTEGER t0, t1; QueryPerformanceCounter(&t0);
	HRESULT hr = d->CreateVolumeTexture(N, N, N, 1, 0, D3DFMT_A8R8G8B8, D3DPOOL_MANAGED, &g_cloudNoise, nullptr);
	D3DLOCKED_BOX box;
	if (FAILED(hr) || !g_cloudNoise || FAILED(g_cloudNoise->LockBox(0, &box, nullptr, 0))) { Log("clouds: no block of noise (%#lx)", hr); return false; }
	for (int z = 0; z < N; z++) for (int y = 0; y < N; y++) {
		unsigned char* row = (unsigned char*)box.pBits + z * box.SlicePitch + y * box.RowPitch;
		for (int x = 0; x < N; x++) {
			float fx = (x + 0.5f) / N, fy = (y + 0.5f) / N, fz = (z + 0.5f) / N;
			float roll = 0.5f + 0.65f * (CloudRoll(fx, fy, fz, 3, 11) * 0.55f + CloudRoll(fx, fy, fz, 6, 12) * 0.30f + CloudRoll(fx, fy, fz, 12, 13) * 0.15f);
			float cells = CloudCells(fx, fy, fz, 3, 21) * 0.625f + CloudCells(fx, fy, fz, 6, 22) * 0.25f + CloudCells(fx, fy, fz, 12, 23) * 0.125f;
			float big = ((roll * 0.62f + cells * 0.38f) - 0.5f) * 1.7f + 0.5f;   // the rolling noise, swollen by the cells; about half of it above 0.5
			float lumps = CloudCells(fx, fy, fz, 5, 31) * 0.625f + CloudCells(fx, fy, fz, 10, 32) * 0.25f + CloudCells(fx, fy, fz, 20, 33) * 0.125f;
			float fine = CloudCells(fx, fy, fz, 9, 41) * 0.6f + CloudCells(fx, fy, fz, 18, 42) * 0.4f;
			float wide = 0.5f + 0.9f * (CloudRoll(fx, fy, fz, 2, 51) * 0.6f + CloudRoll(fx, fy, fz, 4, 52) * 0.3f + CloudRoll(fx, fy, fz, 8, 53) * 0.1f);
			float v[4] = { fine, lumps, big, wide };                           // memory order: blue, green, red, alpha
			for (int k = 0; k < 4; k++) { float c = v[k] < 0.0f ? 0.0f : v[k] > 1.0f ? 1.0f : v[k]; row[x * 4 + k] = (unsigned char)(c * 255.0f + 0.5f); }
		}
	}
	g_cloudNoise->UnlockBox(0);
	QueryPerformanceCounter(&t1);
	if (!g_qpcFreq.QuadPart) QueryPerformanceFrequency(&g_qpcFreq);
	Log("clouds: the block of noise reckoned in %.0f ms", (t1.QuadPart - t0.QuadPart) * 1000.0 / g_qpcFreq.QuadPart);
	return true;
}

static bool CloudInit(IDirect3DDevice9* d, UINT w, UINT h) {
	if (g_cloudsBroken) return false;
	auto make = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, UINT, UINT, DWORD, D3DFORMAT, D3DPOOL, IDirect3DTexture9**, HANDLE*)>(DEV_CreateTexture);
	if (!g_cloudPS[0]) {
		static const char* files[2] = { "cmproxy_clouds_march_ps.bin", "cmproxy_clouds_lay_ps.bin" };
		HRESULT hr[4] = { E_FAIL, E_FAIL, S_OK, S_OK };
		for (int i = 0; i < 2; i++) {
			size_t n = 0;
			DWORD* ps = (DWORD*)LoadFile(files[i], &n);
			if (ps) hr[i] = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const DWORD*, IDirect3DPixelShader9**)>(DEV_CreatePixelShader)(d, ps, &g_cloudPS[i]);
			free(ps);
		}
		// the triangle over the screen and its vertex shader are the air's
		if (!g_airVS) {
			size_t n = 0;
			DWORD* vs = (DWORD*)LoadFile("cmproxy_air_vs.bin", &n);
			hr[2] = vs ? DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const DWORD*, IDirect3DVertexShader9**)>(DEV_CreateVertexShader)(d, vs, &g_airVS) : E_FAIL;
			free(vs);
		}
		if (!g_airDecl) {
			const D3DVERTEXELEMENT9 el[2] = { { 0, 0, D3DDECLTYPE_FLOAT4, D3DDECLMETHOD_DEFAULT, D3DDECLUSAGE_POSITION, 0 }, D3DDECL_END() };
			hr[3] = d->CreateVertexDeclaration(el, &g_airDecl);
		}
		{
			// for the clouds in front of far mountains; without it they all stay behind the world
			size_t n = 0;
			DWORD* ps = (DWORD*)LoadFile("cmproxy_clouds_front_ps.bin", &n);
			HRESULT hf = ps && !g_cloudFrontPS ? DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const DWORD*, IDirect3DPixelShader9**)>(DEV_CreatePixelShader)(d, ps, &g_cloudFrontPS) : E_FAIL;
			free(ps);
			Log("clouds: the pixel shader for clouds in front of the land %#lx", hf);
		}
		Log("clouds: pixel shaders %#lx %#lx, the screen's vertex shader %#lx, declaration %#lx", hr[0], hr[1], hr[2], hr[3]);
		if (FAILED(hr[0]) || FAILED(hr[1]) || FAILED(hr[2]) || FAILED(hr[3])) { g_cloudsBroken = true; return false; }
	}
	if (!g_cloudNoise && !CloudNoise(d)) { g_cloudsBroken = true; return false; }
	int part = (int)(g_cloudTune[6] + 0.5f); part = part < 1 ? 1 : part > 8 ? 8 : part;
	UINT cw = w / part > 16 ? w / part : 16, ch = h / part > 16 ? h / part : 16;
	if (!g_cloudTex || cw != g_cloudW || ch != g_cloudH) {
		CloudRelease(false);
		HRESULT hr = make(d, cw, ch, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A16B16G16R16F, D3DPOOL_DEFAULT, &g_cloudTex, nullptr);
		g_cloudHalf = SUCCEEDED(hr) && g_cloudTex;
		if (!g_cloudHalf) hr = make(d, cw, ch, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &g_cloudTex, nullptr);
		Log("clouds: their picture %ux%u (%s): %#lx", cw, ch, g_cloudHalf ? "16 bits a colour" : "8 bits a colour", hr);
		if (FAILED(hr) || !g_cloudTex) { g_cloudTex = nullptr; g_cloudsBroken = true; return false; }
		if (g_cloudHalf) {
			HRESULT hp = make(d, cw, ch, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A16B16G16R16F, D3DPOOL_DEFAULT, &g_cloudPlace, nullptr);
			if (FAILED(hp)) g_cloudPlace = nullptr;
			Log("clouds: the picture of where they are %ux%u: %#lx", cw, ch, hp);
		}
		g_cloudW = cw; g_cloudH = ch;
	}
	return true;
}

// Whether the draw at hand is the client's sky dome / its sheet of clouds (both fixed-function draws
// of the sky layer; 122 corners of 16 bytes without a texture, 177 corners of 24 bytes with one).
static bool SkyIsDome(UINT verts) {
	return S.vp.MinZ >= 0.97f && S.vp.MinZ <= 0.985f && !S.vs && !S.ps && S.stride0 == 16 && !S.tex[0] && verts == 122;
}
static bool SkyIsCloudSheet(UINT verts) {
	return S.vp.MinZ >= 0.97f && S.vp.MinZ <= 0.985f && !S.vs && !S.ps && S.stride0 == 24 && S.tex[0] && verts == 177;
}

// Called right after the client's dome has been drawn. true = our clouds are in the picture (the
// client's own are then left out).
static void CloudPass(IDirect3DDevice9* d) {
	if (!g_clouds || g_paused || g_cloudsBroken || !SkyRead()) return;
	IDirect3DSurface9* rt = nullptr;
	if (FAILED(d->GetRenderTarget(0, &rt)) || !rt) return;
	D3DSURFACE_DESC desc; rt->GetDesc(&desc);
	IDirect3DSurface9* part = nullptr;
	if (!CloudInit(d, desc.Width, desc.Height) || FAILED(g_cloudTex->GetSurfaceLevel(0, &part)) || !part) { rt->Release(); return; }

	// the light and the colours: the zone's own, by the hour
	float up = asinf(g_sky.sun[2]) * 57.29578f;
	float day = (up + 6.0f) / 12.0f; day = day < 0.0f ? 0.0f : day > 1.0f ? 1.0f : day;
	float low = 1.0f - up / 25.0f; low = low < 0.0f ? 0.0f : low > 1.0f ? 1.0f : low;
	float light[3] = { g_sky.sun[0], g_sky.sun[1], g_sky.sun[2] };
	if (light[2] < 0.10f) {                         // sun down: the light comes in low from its side
		float flat = sqrtf(light[0] * light[0] + light[1] * light[1]), want = sqrtf(1.0f - 0.10f * 0.10f);
		if (flat < 1e-4f) { light[0] = light[1] = 0.70710678f * want; } else { light[0] *= want / flat; light[1] *= want / flat; }
		light[2] = 0.10f;
	}
	if (!g_qpcFreq.QuadPart) QueryPerformanceFrequency(&g_qpcFreq);
	LARGE_INTEGER now; QueryPerformanceCounter(&now);
	static LARGE_INTEGER first;
	if (!first.QuadPart) first = now;
	float secs = (float)((now.QuadPart - first.QuadPart) / (double)g_qpcFreq.QuadPart);
	// The zone's own part of the clouds - how full the sky is, and the two cloud colours - is
	// followed over minutes ([sky] cloudChange seconds). The client blends its light data over a
	// short way at a zone's border, and with it the clouds changed their mass and colour at every
	// crossing (the owner, 2026-10-11: questing along the border of Durotar and the Barrens they
	// pop back and forth). A new goal starts from what the sky shows at that moment. At once only
	// at the start and after a jump of the camera (a teleport, a flight's end).
	// The eighth number is how far rain closes the sky (0..1), followed the same way. The owner,
	// 2026-10-14: "leave the sky as it is at rain 1, make it fully overcast at rain 3, and 2 something
	// in between". The client's own sky goes grey with the weather only up to a grade of 0.25 and stays
	// there (it keeps min(grade, 0.25), weather run 2): light, medium and heavy rain had the same sky. The
	// server's grade (Weather.cpp): light rain up to 0.40, medium up to 0.70, heavy above. So from
	// [sky] rainFrom the clouds close, and at [sky] rainFull the sky is [sky] rainCover full (above 1 the
	// gaps close too; the cloud shadows on the ground reckon with the same number). The grade is the
	// client's own, as it fades toward the server's (weather object +0x08); rain alone (its object at
	// +0x28 exists), snow and sandstorm stay as they are.
	float rainWant = 0.0f;
	if (g_rainFull > g_rainFrom) {
		const unsigned char* w = WeatherObject();
		if (w && *(void* const*)(w + 0x28)) {
			float t = (*(const float*)(w + 0x08) - g_rainFrom) / (g_rainFull - g_rainFrom);
			t = t < 0.0f ? 0.0f : t > 1.0f ? 1.0f : t;
			rainWant = t * t * (3.0f - 2.0f * t);
		}
	}
	static float zone[8], zoneSince, zoneCam[3];
	static bool zoneSet;
	{
		const float want[8] = { g_sky.density, g_sky.edge[0], g_sky.edge[1], g_sky.edge[2], g_sky.base[0], g_sky.base[1], g_sky.base[2], rainWant };
		float jump = fabsf(g_sky.cam[0] - zoneCam[0]) + fabsf(g_sky.cam[1] - zoneCam[1]);
		memcpy(zoneCam, g_sky.cam, sizeof zoneCam);
		// (A goal and a clock, as first built, started anew with every small step of the colours by
		// the hour: the owner's log had forty such starts in a minute. An even pull toward what the
		// light data say needs no goal: a third of the time for all but a twentieth of the way.)
		if (!zoneSet || g_cloudChange < 1.0f || jump > 800.0f) { memcpy(zone, want, sizeof zone); zoneSet = true; }
		else {
			float step = secs - zoneSince; step = step < 0.0f ? 0.0f : step > 1.0f ? 1.0f : step;
			float pull = 1.0f - expf(-step * 3.0f / g_cloudChange);
			for (int i = 0; i < 8; i++) zone[i] += (want[i] - zone[i]) * pull;
		}
		zoneSince = secs;
	}
	float tint = g_cloudTune[4] < 0.0f ? 0.0f : g_cloudTune[4] > 1.0f ? 1.0f : g_cloudTune[4];
	float sunCol[3], ambTop[3], ambLow[3];
	for (int j = 0; j < 3; j++) {
		float sun = g_sky.diffuse[j] * (1.0f - 0.5f * low) + g_sky.halo[j] * 0.5f * low;
		sun = sun * (1.0f - 0.5f * tint) + zone[1 + j] * 1.5f * 0.5f * tint;
		sunCol[j] = sun * 1.5f * g_cloudTune[8] * (0.06f + 0.94f * day);
		ambTop[j] = (g_sky.rgb[0][j] * 0.5f + g_sky.rgb[1][j] * 0.5f) * 0.55f + g_sky.ambient[j] * 0.20f;
		float under = g_sky.rgb[5][j] * 0.45f + g_sky.ambient[j] * 0.20f;
		ambLow[j] = under * (1.0f - 0.7f * tint) + zone[4 + j] * 0.7f * tint;
	}
	float cover = (zone[0] - 0.3f) / 0.5f * g_cloudTune[0]; cover = cover < 0.0f ? 0.0f : cover > 1.0f ? 1.0f : cover;
	if (g_rainCover > cover) cover += (g_rainCover - cover) * zone[7];
	// the layer stays above the camera: over high ground it rises with it
	float base = g_cloudTune[2], thick = g_cloudTune[3] - g_cloudTune[2];
	if (thick < 50.0f) thick = 50.0f;
	if (base < g_sky.cam[2] + 150.0f) base = g_sky.cam[2] + 150.0f;
	float size = g_cloudTune[7] < 0.2f ? 0.2f : g_cloudTune[7];
	const D3DMATRIX& V = S.view;                    // the dome's: the camera's turning alone
	float p[11][4] = {
		{ V._11, V._21, V._31, 0 }, { V._12, V._22, V._32, 0 }, { V._13, V._23, V._33, 0 },                       // c60..c62: right, up, forward
		{ g_sky.cam[0], g_sky.cam[1], g_sky.cam[2], 0 },                                                          // c63
		{ light[0], light[1], light[2], cover },                                                                  // c64
		{ sunCol[0], sunCol[1], sunCol[2], 0.018f * g_cloudTune[1] },                                             // c65
		{ ambTop[0], ambTop[1], ambTop[2], base },                                                                // c66
		{ ambLow[0], ambLow[1], ambLow[2], thick },                                                               // c67
		{ secs * g_cloudTune[5] * 0.8f, secs * g_cloudTune[5] * 0.6f, 1.0f / (2600.0f * size), 1.0f / (520.0f * size) },   // c68
		{ 60000.0f, g_cloudTune[9] > 500.0f ? g_cloudTune[9] : 500.0f, 0, 0 },                                   // c69 (the grain stays where it is: without a memory of the last frames a moving one would flicker)
		// c70; z: at night the clouds cover more - the owner, 2026-10-14: "the clouds should cover the stars", "clouds and
		// stars rather blend". The stars are drawn first in the sky layer, ours after the dome (frame capture of the
		// night-order run), so the clouds lay over them - but a thin cloud, or one far off toward the horizon where it fades,
		// let them through by as much as it was clear. By night the cover goes up (Lay); by day nothing changes.
		{ 1.0f / g_cloudW, 1.0f / g_cloudH, (g_cloudNight > 0.0f ? g_cloudNight : 0.0f) * (1.0f - day), 0 },
	};

	static const D3DRENDERSTATETYPE STATES[] = { D3DRS_ZENABLE, D3DRS_ZWRITEENABLE, D3DRS_ALPHABLENDENABLE, D3DRS_SRCBLEND, D3DRS_DESTBLEND, D3DRS_BLENDOP,
		D3DRS_ALPHATESTENABLE, D3DRS_FOGENABLE, D3DRS_CULLMODE, D3DRS_COLORWRITEENABLE, D3DRS_STENCILENABLE, D3DRS_SCISSORTESTENABLE,
		D3DRS_SEPARATEALPHABLENDENABLE, D3DRS_SRGBWRITEENABLE, D3DRS_FILLMODE };
	static const DWORD OURS[] = { FALSE, FALSE, FALSE, D3DBLEND_ONE, D3DBLEND_INVSRCALPHA, D3DBLENDOP_ADD,
		FALSE, FALSE, D3DCULL_NONE, 0xF, FALSE, FALSE, FALSE, FALSE, D3DFILL_SOLID };
	const int NSTATES = sizeof STATES / sizeof STATES[0];
	DWORD kept[sizeof STATES / sizeof STATES[0]];
	for (int i = 0; i < NSTATES; i++) {
		if (FAILED(d->GetRenderState(STATES[i], &kept[i]))) kept[i] = S.rs[STATES[i]];
		O_SetRenderState(d, STATES[i], OURS[i]);
	}
	D3DVIEWPORT9 vpKept = S.vp;
	d->GetViewport(&vpKept);
	float vsKept[2][4];
	if (FAILED(d->GetVertexShaderConstantF(VS_BORROWED_FROM, &vsKept[0][0], 2))) memset(vsKept, 0, sizeof vsKept);
	IDirect3DSurface9* ds = nullptr;
	d->GetDepthStencilSurface(&ds);
	auto target = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, DWORD, IDirect3DSurface9*)>(DEV_SetRenderTarget);
	auto depth = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, IDirect3DSurface9*)>(DEV_SetDepthStencilSurface);

	// the march, into the small picture
	depth(d, nullptr);
	target(d, 0, part);                             // brings its own full viewport
	IDirect3DSurface9* place = nullptr;
	if (g_cloudPlace && SUCCEEDED(g_cloudPlace->GetSurfaceLevel(0, &place)) && place) target(d, 1, place);
	O_SetPSConst(d, 60, &p[0][0], 11);
	float v1[2][4] = { { 1.0f / g_cloudW, 1.0f / g_cloudH, 0, 0 }, { S.proj._11, S.proj._22, 0, 0 } };
	O_SetVSConst(d, VS_BORROWED_FROM, &v1[0][0], 2);
	O_SetTexture(d, 12, g_cloudNoise);
	O_SetSamplerState(d, 12, D3DSAMP_ADDRESSU, D3DTADDRESS_WRAP); O_SetSamplerState(d, 12, D3DSAMP_ADDRESSV, D3DTADDRESS_WRAP); O_SetSamplerState(d, 12, D3DSAMP_ADDRESSW, D3DTADDRESS_WRAP);
	O_SetSamplerState(d, 12, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR); O_SetSamplerState(d, 12, D3DSAMP_MINFILTER, D3DTEXF_LINEAR); O_SetSamplerState(d, 12, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
	O_SetVertexShader(d, g_airVS);
	DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, IDirect3DVertexDeclaration9*)>(DEV_SetVertexDeclaration)(d, g_airDecl);
	O_SetPixelShader(d, g_cloudPS[0]);
	AirDraw(d);

	// and over the sky
	if (place) { target(d, 1, nullptr); place->Release(); }
	target(d, 0, rt);
	depth(d, ds);
	DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const D3DVIEWPORT9*)>(DEV_SetViewport)(d, &vpKept);
	D3DVIEWPORT9 vp = { 0, 0, desc.Width, desc.Height, 0.0f, 1.0f };
	DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const D3DVIEWPORT9*)>(DEV_SetViewport)(d, &vp);
	O_SetRenderState(d, D3DRS_ALPHABLENDENABLE, TRUE);
	O_SetRenderState(d, D3DRS_COLORWRITEENABLE, D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN | D3DCOLORWRITEENABLE_BLUE);
	float v2[2][4] = { { 1.0f / desc.Width, 1.0f / desc.Height, 0, 0 }, { S.proj._11, S.proj._22, 0, 0 } };
	O_SetVSConst(d, VS_BORROWED_FROM, &v2[0][0], 2);
	O_SetTexture(d, 12, nullptr);
	O_SetTexture(d, 14, g_cloudTex);
	O_SetSamplerState(d, 14, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP); O_SetSamplerState(d, 14, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
	O_SetSamplerState(d, 14, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR); O_SetSamplerState(d, 14, D3DSAMP_MINFILTER, D3DTEXF_LINEAR); O_SetSamplerState(d, 14, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
	O_SetPixelShader(d, g_cloudPS[1]);
	AirDraw(d);

	// everything back as the client left it
	O_SetTexture(d, 14, nullptr);
	DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, IDirect3DVertexBuffer9*, UINT, UINT)>(DEV_SetStreamSource)(d, 0, S.vb0, S.offset0, S.stride0);
	if (S.decl) DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, IDirect3DVertexDeclaration9*)>(DEV_SetVertexDeclaration)(d, S.decl);
	else DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, DWORD)>(DEV_SetFVF)(d, S.fvf);
	O_SetVertexShader(d, S.vs);
	O_SetPixelShader(d, S.ps);
	O_SetVSConst(d, VS_BORROWED_FROM, &vsKept[0][0], 2);
	DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const D3DVIEWPORT9*)>(DEV_SetViewport)(d, &vpKept);
	for (int i = 0; i < NSTATES; i++) O_SetRenderState(d, STATES[i], kept[i]);
	if (ds) ds->Release();
	part->Release();
	rt->Release();
	g_cloudFrame = g_frame;
	g_cloudNow[0] = base; g_cloudNow[1] = thick; g_cloudNow[2] = cover; g_cloudNow[3] = p[8][0]; g_cloudNow[4] = p[8][1]; g_cloudNow[5] = p[8][2]; g_cloudNow[6] = p[8][3];
	if (g_cloudPasses++ == 0) Log("clouds: first pass in frame %ld - picture %ux%u, the layer from %.0f to %.0f yards, sky %.0f %% full (the zone's cloud density %g), clock %.3f, sun %.1f degrees up, camera at %.0f %.0f %.0f",
		g_frame, g_cloudW, g_cloudH, base, base + thick, cover * 100.0f, g_sky.density, g_sky.clock, up, g_sky.cam[0], g_sky.cam[1], g_sky.cam[2]);
}

// ---- shade (tests, 2026-10-11) ----
// [shade] ao, sun, hills: three kinds of shade out of the depth picture of the finished world
// (shade_ps.hlsl says what each is). Drawn in the air's pass, before the clouds' shadows and the haze.
static IDirect3DPixelShader9* g_shadePS[3];      // Gather, Apply, Smooth ([shade] aoSmooth)
static IDirect3DTexture9* g_shadeTex;            // what Gather found, the picture's size
static IDirect3DTexture9* g_shadeTex2;           // [shade] aoSmooth: the half size evened out (shade_ps.hlsl Smooth), what Apply reads then
static UINT g_shadeW, g_shadeH;
static D3DFORMAT g_shadeFmt;                     // its format: 8 bits, or 16-bit float at half size with the depth ([shade] aoHalf)
static bool g_shadeBroken;
static long g_shadePasses;
// The land's heights for the hills' shadows: the client reads a map's .wdl whole (0x6944A0) and keeps
// a CMapAreaLow per tile in the table at 0xC92078 (index = A * 64 + B, A = (17066.67 - world x) /
// 533.33, B the same of world y), each with its 545 heights as floats from +0x3C: 17 x 17 corners
// row by row (a row runs along world y, the rows follow world x, both downward), then 16 x 16
// middles. The corners of all tiles make one picture of 1024 x 1024, a height every 33.33 yards.
static IDirect3DTexture9* g_hillTex;
static unsigned g_hillSum;
static long g_hillFrame = -100000;
static bool g_hillHas;

static void ShadeRelease(bool all) {
	if (g_shadeTex) { g_shadeTex->Release(); g_shadeTex = nullptr; }
	if (g_shadeTex2) { g_shadeTex2->Release(); g_shadeTex2 = nullptr; }
	g_shadeW = g_shadeH = 0;
	if (!all) return;
	for (int i = 0; i < 3; i++) if (g_shadePS[i]) { g_shadePS[i]->Release(); g_shadePS[i] = nullptr; }
	if (g_hillTex) { g_hillTex->Release(); g_hillTex = nullptr; }
	g_hillHas = false; g_hillFrame = -100000; g_shadeBroken = false;
}
static bool ShadeInit(IDirect3DDevice9* d, UINT w, UINT h, bool half) {
	if (g_shadeBroken) return false;
	auto make = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, UINT, UINT, DWORD, D3DFORMAT, D3DPOOL, IDirect3DTexture9**, HANDLE*)>(DEV_CreateTexture);
	if (!g_shadePS[0]) {
		static const char* files[2] = { "cmproxy_shade_gather_ps.bin", "cmproxy_shade_apply_ps.bin" };
		HRESULT hr[2] = { E_FAIL, E_FAIL };
		for (int i = 0; i < 2; i++) {
			size_t n = 0;
			DWORD* ps = (DWORD*)LoadFile(files[i], &n);
			if (ps) hr[i] = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const DWORD*, IDirect3DPixelShader9**)>(DEV_CreatePixelShader)(d, ps, &g_shadePS[i]);
			free(ps);
		}
		Log("shade: pixel shaders %#lx %#lx", hr[0], hr[1]);
		if (FAILED(hr[0]) || FAILED(hr[1])) { g_shadeBroken = true; return false; }
		// [shade] aoSmooth: without its shader the half size goes to Apply as until then
		size_t n = 0;
		DWORD* ps = (DWORD*)LoadFile("cmproxy_shade_smooth_ps.bin", &n);
		const HRESULT hs = ps ? DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const DWORD*, IDirect3DPixelShader9**)>(DEV_CreatePixelShader)(d, ps, &g_shadePS[2]) : E_FAIL;
		free(ps);
		if (FAILED(hs)) { g_shadePS[2] = nullptr; Log("shade: no smoothing shader cmproxy_shade_smooth_ps.bin (%#lx) - the half size as it is", hs); }
	}
	// [shade] aoHalf: 16-bit float, its fourth number the depth of each texel (shade_ps.hlsl Gather); else 8 bits as until then
	const D3DFORMAT fmt = half ? D3DFMT_A16B16G16R16F : D3DFMT_A8R8G8B8;
	if (!g_shadeTex || w != g_shadeW || h != g_shadeH || fmt != g_shadeFmt) {
		if (g_shadeTex) { g_shadeTex->Release(); g_shadeTex = nullptr; }
		HRESULT hr = make(d, w, h, 1, D3DUSAGE_RENDERTARGET, fmt, D3DPOOL_DEFAULT, &g_shadeTex, nullptr);
		Log("shade: its picture %ux%u%s: %#lx", w, h, half ? " (16-bit float, with the depth)" : "", hr);
		if (FAILED(hr) || !g_shadeTex) { g_shadeTex = nullptr; g_shadeBroken = true; return false; }
		g_shadeW = w; g_shadeH = h; g_shadeFmt = fmt;
		if (g_shadeTex2) { g_shadeTex2->Release(); g_shadeTex2 = nullptr; }
		if (half && g_shadePS[2]) {
			const HRESULT h2 = make(d, w, h, 1, D3DUSAGE_RENDERTARGET, fmt, D3DPOOL_DEFAULT, &g_shadeTex2, nullptr);
			if (FAILED(h2)) { g_shadeTex2 = nullptr; Log("shade: no picture for the smoothing (%#lx) - the half size as it is", h2); }
		}
	}
	if (!g_hillTex) {
		HRESULT hr = make(d, 1024, 1024, 1, 0, D3DFMT_L16, D3DPOOL_MANAGED, &g_hillTex, nullptr);
		if (FAILED(hr) || !g_hillTex) { g_hillTex = nullptr; Log("shade: no picture for the land's heights (%#lx) - no hill shadows", hr); }
	}
	return true;
}
// The heights again whenever the client holds another map's tiles (looked at every few seconds).
static void HillHeights() {
	if (!g_hillTex || !HorizonVar()) return;
	if (g_frame - g_hillFrame < 240) return;
	g_hillFrame = g_frame;
	__try {
		const UINT_PTR* table = (const UINT_PTR*)0xC92078;
		unsigned sum = 0; int tiles = 0;
		for (int i = 0; i < 4096; i++) { sum = sum * 31u + (unsigned)table[i]; if (table[i]) tiles++; }
		if (g_hillHas && sum == g_hillSum) return;
		D3DLOCKED_RECT lr;
		if (FAILED(g_hillTex->LockRect(0, &lr, nullptr, 0)) || !lr.pBits) return;
		float lowest = 1.0e9f, highest = -1.0e9f;
		for (int a = 0; a < 64; a++) for (int b = 0; b < 64; b++) {
			const float* h = table[a * 64 + b] ? (const float*)(table[a * 64 + b] + 0x3C) : nullptr;
			for (int row = 0; row < 16; row++) {
				unsigned short* out = (unsigned short*)((char*)lr.pBits + (a * 16 + row) * lr.Pitch) + b * 16;
				for (int col = 0; col < 16; col++) {
					float v = h ? h[row * 17 + col] : -900.0f;         // no tile: deep sea, throws no shadow
					if (h) { if (v < lowest) lowest = v; if (v > highest) highest = v; }
					float p = (v + 1000.0f) / 5000.0f;
					out[col] = (unsigned short)((p < 0.0f ? 0.0f : p > 1.0f ? 1.0f : p) * 65535.0f + 0.5f);
				}
			}
		}
		g_hillTex->UnlockRect(0);
		g_hillSum = sum; g_hillHas = tiles > 0;
		Log("shade: the land's heights read anew in frame %ld - %d tiles of the map, from %.0f to %.0f yards high", g_frame, tiles, tiles ? lowest : 0.0f, tiles ? highest : 0.0f);
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		static bool said;
		if (!said) { said = true; Log("shade: the land's heights could not be read from the client's memory - no hill shadows"); }
		g_hillHas = false;
	}
}

// ---- the far ground's colour out of the picture (probe_ps.hlsl says why and how) ----
static IDirect3DPixelShader9* g_probePS[2];       // sample, reduce
static IDirect3DTexture9* g_probeScene;           // the picture so far, in full size (the client's own is multisampled)
static IDirect3DTexture9* g_probeSmall;           // 32 x 18
static bool g_probeBroken;
static long g_probes;

static void ProbeRelease(bool all) {
	if (g_probeScene) { g_probeScene->Release(); g_probeScene = nullptr; }
	if (g_probeSmall) { g_probeSmall->Release(); g_probeSmall = nullptr; }
	if (g_probeOne) { g_probeOne->Release(); g_probeOne = nullptr; }
	g_probeHas = false;
	if (all) for (int i = 0; i < 2; i++) if (g_probePS[i]) { g_probePS[i]->Release(); g_probePS[i] = nullptr; }
}

static void GroundProbe(IDirect3DDevice9* d) {
	g_probeFrame = g_frame;
	if (g_probeBroken) return;
	IDirect3DSurface9* rt = nullptr;
	if (FAILED(d->GetRenderTarget(0, &rt)) || !rt) return;
	D3DSURFACE_DESC desc; rt->GetDesc(&desc);
	if (!AirInit(d, desc.Width, desc.Height)) { rt->Release(); return; }
	if (!g_probePS[0]) {
		static const char* files[2] = { "cmproxy_probe_sample_ps.bin", "cmproxy_probe_reduce_ps.bin" };
		HRESULT hr[2] = { E_FAIL, E_FAIL };
		for (int i = 0; i < 2; i++) {
			size_t n = 0;
			DWORD* ps = (DWORD*)LoadFile(files[i], &n);
			if (ps) hr[i] = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const DWORD*, IDirect3DPixelShader9**)>(DEV_CreatePixelShader)(d, ps, &g_probePS[i]);
			free(ps);
		}
		Log("far terrain: ground probe, pixel shaders %#lx %#lx", hr[0], hr[1]);
		if (FAILED(hr[0]) || FAILED(hr[1])) { g_probeBroken = true; rt->Release(); return; }
	}
	D3DSURFACE_DESC have; memset(&have, 0, sizeof have);
	if (g_probeScene) g_probeScene->GetLevelDesc(0, &have);
	if (!g_probeScene || have.Width != desc.Width || have.Height != desc.Height) {
		ProbeRelease(false);
		auto make = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, UINT, UINT, DWORD, D3DFORMAT, D3DPOOL, IDirect3DTexture9**, HANDLE*)>(DEV_CreateTexture);
		HRESULT h1 = make(d, desc.Width, desc.Height, 1, D3DUSAGE_RENDERTARGET, D3DFMT_X8R8G8B8, D3DPOOL_DEFAULT, &g_probeScene, nullptr);
		HRESULT h2 = make(d, 32, 18, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &g_probeSmall, nullptr);
		HRESULT h3 = make(d, 1, 1, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &g_probeOne, nullptr);
		Log("far terrain: ground probe, pictures %ux%u, 32x18, 1x1: %#lx %#lx %#lx", desc.Width, desc.Height, h1, h2, h3);
		if (FAILED(h1) || FAILED(h2) || FAILED(h3)) { ProbeRelease(false); g_probeBroken = true; rt->Release(); return; }
	}

	// the picture and the depth as they are now: sky, terrain, buildings
	IDirect3DSurface9* to = nullptr;
	if (SUCCEEDED(g_probeScene->GetSurfaceLevel(0, &to)) && to) {
		DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, IDirect3DSurface9*, const RECT*, IDirect3DSurface9*, const RECT*, D3DTEXTUREFILTERTYPE)>(DEV_StretchRect)(d, rt, nullptr, to, nullptr, D3DTEXF_NONE);
		to->Release();
	}
	DWORD pointSize = 0; d->GetRenderState(D3DRS_POINTSIZE, &pointSize);
	O_SetTexture(d, 0, g_airDepth);
	O_SetRenderState(d, D3DRS_POINTSIZE, RESZ_CODE);
	O_SetRenderState(d, D3DRS_POINTSIZE, pointSize);
	O_SetTexture(d, 0, S.tex[0]);

	static const D3DRENDERSTATETYPE STATES[] = { D3DRS_ZENABLE, D3DRS_ZWRITEENABLE, D3DRS_ALPHABLENDENABLE, D3DRS_SRCBLEND, D3DRS_DESTBLEND, D3DRS_BLENDOP,
		D3DRS_ALPHATESTENABLE, D3DRS_FOGENABLE, D3DRS_CULLMODE, D3DRS_COLORWRITEENABLE, D3DRS_STENCILENABLE, D3DRS_SCISSORTESTENABLE,
		D3DRS_SEPARATEALPHABLENDENABLE, D3DRS_SRGBWRITEENABLE, D3DRS_FILLMODE, D3DRS_SRCBLENDALPHA, D3DRS_DESTBLENDALPHA, D3DRS_BLENDOPALPHA };
	// the blending of the last step: colour = new * a + kept * (1 - a), fourth number = a + kept * (1 - a)
	static const DWORD OURS[] = { FALSE, FALSE, FALSE, D3DBLEND_SRCALPHA, D3DBLEND_INVSRCALPHA, D3DBLENDOP_ADD,
		FALSE, FALSE, D3DCULL_NONE, 0xF, FALSE, FALSE,
		FALSE, FALSE, D3DFILL_SOLID, D3DBLEND_ONE, D3DBLEND_INVSRCALPHA, D3DBLENDOP_ADD };
	const int NSTATES = sizeof STATES / sizeof STATES[0];
	DWORD kept[sizeof STATES / sizeof STATES[0]];
	for (int i = 0; i < NSTATES; i++) {
		if (FAILED(d->GetRenderState(STATES[i], &kept[i]))) kept[i] = S.rs[STATES[i]];
		O_SetRenderState(d, STATES[i], OURS[i]);
	}
	D3DVIEWPORT9 vpKept = S.vp;
	d->GetViewport(&vpKept);
	float vsKept[2][4];
	if (FAILED(d->GetVertexShaderConstantF(VS_BORROWED_FROM, &vsKept[0][0], 2))) memset(vsKept, 0, sizeof vsKept);
	IDirect3DSurface9* ds = nullptr; d->GetDepthStencilSurface(&ds);
	DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, IDirect3DSurface9*)>(DEV_SetDepthStencilSurface)(d, nullptr);

	const D3DLIGHT9& L = g_fr.sun;
	float len = sqrtf(L.Direction.x * L.Direction.x + L.Direction.y * L.Direction.y + L.Direction.z * L.Direction.z);
	float up = len > 1e-6f ? -L.Direction.z / len : 0.0f; if (up < 0.0f) up = 0.0f;
	float fogStart = g_worldFogStart, fogEnd = g_worldFogEnd;
	DeviceFog(fogStart, fogEnd);
	float p[16][4];
	memset(p, 0, sizeof p);
	p[0][0] = g_fr.proj._33; p[0][1] = g_fr.proj._43; p[0][2] = 0.94f;                                   // c60
	p[2][0] = g_fr.view._11; p[2][1] = g_fr.view._12; p[2][2] = g_fr.view._13;                           // c62..c64
	p[3][0] = g_fr.view._21; p[3][1] = g_fr.view._22; p[3][2] = g_fr.view._23;
	p[4][0] = g_fr.view._31; p[4][1] = g_fr.view._32; p[4][2] = g_fr.view._33;
	p[5][0] = g_fr.cam[0]; p[5][1] = g_fr.cam[1]; p[5][2] = g_fr.cam[2];                                 // c65
	p[8][0] = ((g_fr.fog >> 16) & 255) / 255.0f; p[8][1] = ((g_fr.fog >> 8) & 255) / 255.0f; p[8][2] = (g_fr.fog & 255) / 255.0f;   // c68
	p[14][0] = fogStart; p[14][1] = fogEnd; p[14][2] = g_clip; p[14][3] = g_farTune[13];                 // c74
	p[15][0] = L.Ambient.r + L.Diffuse.r * up; p[15][1] = L.Ambient.g + L.Diffuse.g * up; p[15][2] = L.Ambient.b + L.Diffuse.b * up;   // c75
	O_SetPSConst(d, 60, &p[0][0], 16);
	float v[2][4] = { { 1.0f / 32.0f, 1.0f / 18.0f, 0, 0 }, { g_fr.proj._11, g_fr.proj._22, 0, 0 } };
	O_SetVSConst(d, VS_BORROWED_FROM, &v[0][0], 2);
	O_SetVertexShader(d, g_airVS);
	DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, IDirect3DVertexDeclaration9*)>(DEV_SetVertexDeclaration)(d, g_airDecl);
	O_SetTexture(d, 12, g_airDepth); O_SetTexture(d, 14, g_probeScene);
	for (DWORD s = 12; s <= 14; s += 2) {
		O_SetSamplerState(d, s, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP); O_SetSamplerState(d, s, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
		O_SetSamplerState(d, s, D3DSAMP_MAGFILTER, D3DTEXF_POINT); O_SetSamplerState(d, s, D3DSAMP_MINFILTER, D3DTEXF_POINT);
		O_SetSamplerState(d, s, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
	}
	IDirect3DSurface9* tiny = nullptr; IDirect3DSurface9* one = nullptr;
	if (SUCCEEDED(g_probeSmall->GetSurfaceLevel(0, &tiny)) && tiny && SUCCEEDED(g_probeOne->GetSurfaceLevel(0, &one)) && one) {
		auto target = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, DWORD, IDirect3DSurface9*)>(DEV_SetRenderTarget);
		target(d, 0, tiny);
		O_SetPixelShader(d, g_probePS[0]);
		AirDraw(d);
		target(d, 0, one);
		O_SetTexture(d, 14, g_probeSmall);
		O_SetSamplerState(d, 14, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR); O_SetSamplerState(d, 14, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
		float one1[2][4] = { { 1.0f, 1.0f, 0, 0 }, { g_fr.proj._11, g_fr.proj._22, 0, 0 } };
		O_SetVSConst(d, VS_BORROWED_FROM, &one1[0][0], 2);
		if (!g_probeHas) DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, DWORD, const D3DRECT*, DWORD, D3DCOLOR, float, DWORD)>(DEV_Clear)(d, 0, nullptr, D3DCLEAR_TARGET, 0, 1.0f, 0);
		if (g_farTune[13] < 1.5f) { O_SetRenderState(d, D3DRS_ALPHABLENDENABLE, TRUE); O_SetRenderState(d, D3DRS_SEPARATEALPHABLENDENABLE, TRUE); }
		O_SetPixelShader(d, g_probePS[1]);
		AirDraw(d);
		target(d, 0, rt);
		g_probeHas = true;
	}
	if (tiny) tiny->Release();
	if (one) one->Release();
	DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, IDirect3DSurface9*)>(DEV_SetDepthStencilSurface)(d, ds);
	if (ds) ds->Release();
	rt->Release();

	DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, IDirect3DVertexBuffer9*, UINT, UINT)>(DEV_SetStreamSource)(d, 0, S.vb0, S.offset0, S.stride0);
	if (S.decl) DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, IDirect3DVertexDeclaration9*)>(DEV_SetVertexDeclaration)(d, S.decl);
	else DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, DWORD)>(DEV_SetFVF)(d, S.fvf);
	O_SetVertexShader(d, S.vs);
	O_SetPixelShader(d, S.ps);
	O_SetVSConst(d, VS_BORROWED_FROM, &vsKept[0][0], 2);
	O_SetTexture(d, 12, nullptr); O_SetTexture(d, 14, nullptr);
	DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const D3DVIEWPORT9*)>(DEV_SetViewport)(d, &vpKept);
	for (int i = 0; i < NSTATES; i++) O_SetRenderState(d, STATES[i], kept[i]);

	// now and then into the log what the pixel holds (one pixel read back: slow, so rarely)
	if ((g_probes++ % 20) == 6) {
		IDirect3DSurface9* sys = nullptr; IDirect3DSurface9* src = nullptr;
		if (SUCCEEDED(d->CreateOffscreenPlainSurface(1, 1, D3DFMT_A8R8G8B8, D3DPOOL_SYSTEMMEM, &sys, nullptr)) && sys && SUCCEEDED(g_probeOne->GetSurfaceLevel(0, &src)) && src) {
			D3DLOCKED_RECT lr;
			if (SUCCEEDED(d->GetRenderTargetData(src, sys)) && SUCCEEDED(sys->LockRect(&lr, nullptr, D3DLOCK_READONLY))) {
				DWORD px = *(DWORD*)lr.pBits; sys->UnlockRect();
				float a = (px >> 24) / 255.0f, r = ((px >> 16) & 255) / 255.0f, g = ((px >> 8) & 255) / 255.0f, b = (px & 255) / 255.0f;
				Log("far terrain: ground colour out of the picture in frame %ld: %.2f %.2f %.2f (seen so far: %.2f; raw %08lx)", g_frame,
					a > 0.004f ? r / a : 0.0f, a > 0.004f ? g / a : 0.0f, a > 0.004f ? b / a : 0.0f, a, px);
			}
		}
		if (src) src->Release();
		if (sys) sys->Release();
	}
}

// ---- where the ground lies: the mean height of what the picture shows (top_ps.hlsl) ----
// For the haze's layer with [air] follow = 2. Measured once a second inside the air's pass (its
// constants, vertex shader and depth picture are set then), into pictures of 16-bit floats, and the
// one pixel read back.
static IDirect3DPixelShader9* g_topPS[2];       // sample, reduce
static IDirect3DTexture9* g_topSmall;           // 32 x 18
static IDirect3DTexture9* g_topOne;             // one pixel: mean weight of the low ground, mean height (both against the layer's top), share of the picture that counted
static IDirect3DSurface9* g_topSys;             // the same in main memory, to read it
static bool g_topBroken, g_topHas;
static long g_topFrame = -1000, g_topCount;
static float g_topHeight;                       // where the low ground of the picture lies in the world: falls at once, rises slowly
static float g_topSpread;                       // how far the mean height of all the picture shows lies above that: the land's relief

static void TopRelease(bool all) {
	if (g_topSmall) { g_topSmall->Release(); g_topSmall = nullptr; }
	if (g_topOne) { g_topOne->Release(); g_topOne = nullptr; }
	if (g_topSys) { g_topSys->Release(); g_topSys = nullptr; }
	if (all) for (int i = 0; i < 2; i++) if (g_topPS[i]) { g_topPS[i]->Release(); g_topPS[i] = nullptr; }
}

static float HalfToFloat(unsigned short h) {
	int e = (h >> 10) & 31, m = h & 1023;
	float v = e == 0 ? ldexpf((float)m, -24) : e == 31 ? 0.0f : ldexpf((float)(m + 1024), e - 25);
	return (h & 0x8000) ? -v : v;
}

static void TopMeasure(IDirect3DDevice9* d, IDirect3DSurface9* rt) {
	g_topFrame = g_frame;
	if (g_topBroken) return;
	if (!g_topPS[0]) {
		static const char* files[2] = { "cmproxy_top_sample_ps.bin", "cmproxy_top_reduce_ps.bin" };
		HRESULT hr[2] = { E_FAIL, E_FAIL };
		for (int i = 0; i < 2; i++) {
			size_t n = 0;
			DWORD* ps = (DWORD*)LoadFile(files[i], &n);
			if (ps) hr[i] = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const DWORD*, IDirect3DPixelShader9**)>(DEV_CreatePixelShader)(d, ps, &g_topPS[i]);
			free(ps);
		}
		Log("air: ground height, pixel shaders %#lx %#lx", hr[0], hr[1]);
		if (FAILED(hr[0]) || FAILED(hr[1])) { g_topBroken = true; return; }
	}
	if (!g_topSmall || !g_topOne || !g_topSys) {
		TopRelease(false);
		auto make = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, UINT, UINT, DWORD, D3DFORMAT, D3DPOOL, IDirect3DTexture9**, HANDLE*)>(DEV_CreateTexture);
		HRESULT h1 = make(d, 32, 18, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A16B16G16R16F, D3DPOOL_DEFAULT, &g_topSmall, nullptr);
		HRESULT h2 = make(d, 1, 1, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A16B16G16R16F, D3DPOOL_DEFAULT, &g_topOne, nullptr);
		HRESULT h3 = d->CreateOffscreenPlainSurface(1, 1, D3DFMT_A16B16G16R16F, D3DPOOL_SYSTEMMEM, &g_topSys, nullptr);
		Log("air: ground height, pictures 32x18, 1x1 and its copy in memory: %#lx %#lx %#lx", h1, h2, h3);
		if (FAILED(h1) || FAILED(h2) || FAILED(h3)) { TopRelease(false); g_topBroken = true; return; }
	}
	IDirect3DSurface9* tiny = nullptr; IDirect3DSurface9* one = nullptr;
	if (SUCCEEDED(g_topSmall->GetSurfaceLevel(0, &tiny)) && tiny && SUCCEEDED(g_topOne->GetSurfaceLevel(0, &one)) && one) {
		auto target = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, DWORD, IDirect3DSurface9*)>(DEV_SetRenderTarget);
		IDirect3DSurface9* ds = nullptr; d->GetDepthStencilSurface(&ds);
		DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, IDirect3DSurface9*)>(DEV_SetDepthStencilSurface)(d, nullptr);
		O_SetRenderState(d, D3DRS_COLORWRITEENABLE, 0xF);                       // the fourth number too
		float v1[2][4] = { { 1.0f / 32.0f, 1.0f / 18.0f, 0, 0 }, { g_fr.proj._11, g_fr.proj._22, 0, 0 } };
		O_SetVSConst(d, VS_BORROWED_FROM, &v1[0][0], 2);
		target(d, 0, tiny);                                                     // brings its own full viewport
		O_SetPixelShader(d, g_topPS[0]);
		AirDraw(d);
		target(d, 0, one);
		O_SetTexture(d, 14, g_topSmall);                                        // sampler 14 filters linearly (set by the air's pass)
		float v2[2][4] = { { 1.0f, 1.0f, 0, 0 }, { g_fr.proj._11, g_fr.proj._22, 0, 0 } };
		O_SetVSConst(d, VS_BORROWED_FROM, &v2[0][0], 2);
		O_SetPixelShader(d, g_topPS[1]);
		AirDraw(d);
		target(d, 0, rt);
		DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, IDirect3DSurface9*)>(DEV_SetDepthStencilSurface)(d, ds);
		if (ds) ds->Release();
		O_SetRenderState(d, D3DRS_COLORWRITEENABLE, D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN | D3DCOLORWRITEENABLE_BLUE);
		O_SetTexture(d, 14, nullptr);
		D3DLOCKED_RECT lr;
		if (SUCCEEDED(d->GetRenderTargetData(one, g_topSys)) && SUCCEEDED(g_topSys->LockRect(&lr, nullptr, D3DLOCK_READONLY))) {
			const unsigned short* h = (const unsigned short*)lr.pBits;
			float weight = HalfToFloat(h[0]), mean = HalfToFloat(h[1]), share = HalfToFloat(h[3]);
			g_topSys->UnlockRect();
			const float SOFT = 40.0f;                                                // as in top_ps.hlsl
			float low = weight > 1e-6f ? g_airBase - SOFT * logf(weight) : g_airBase;  // the soft minimum, in the world
			if (share > 0.02f && weight > 1e-6f) {
				// down at once (a valley comes into view), up two yards a measure: looking at a wall for a
				// moment must not lift the layer out of the valley behind one's back
				if (!g_topHas || low < g_topHeight) g_topHeight = low; else g_topHeight += low - g_topHeight < 2.0f ? low - g_topHeight : 2.0f;
				g_topSpread = g_airBase + mean > low ? g_airBase + mean - low : 0.0f;
				g_topHas = true;
			}
			if (g_logAir || (g_topCount++ % 10) == 1) Log("air: the low ground in the picture lies at %.1f (the mean of all at %.1f; camera at %.1f, %.0f %% of the picture counted) - followed at %.1f, the haze's top at %.1f",
				low, g_airBase + mean, g_fr.cam[2], share * 100.0f, g_topHeight, g_airBase);
		}
	}
	if (tiny) tiny->Release();
	if (one) one->Release();
}

// ---- where the ground lies, from the map itself ([air] follow = 3) ----
// The picture can only tell about the ground it shows. Looking down at one's feet, or at a wall, it
// found another low ground than with the horizon in view, and the haze's layer rose and sank with
// where the camera looked (the owner, 2026-10-11: looking down at the ground changes the fog). The
// land around the camera does not depend on that: the far terrain's heights, which the client keeps
// for the whole map (see HillHeights), a height every 33 yards within LAND_REACH yards of the
// camera, each weighing less the further out it lies. Out of them come the same two numbers as out
// of the picture: a soft minimum - the low, wide ground - and the mean of all.
// These heights know no water. Under the sea's level (0 on both continents) land counts as the
// sea's surface - else the sea bed pulls the layer far under the water at every coast - but not
// lower than 30 yards under the camera: Un'Goro and the Shimmering Flats lie under the sea's level
// with no water over them.
static long g_landFrame = -1000, g_landCount;
static bool g_landHas;
static float g_landLow, g_landSpread;           // the low ground around the camera (world z), and how far the mean of all lies above it
static float g_landUnder;                       // the ground right under the camera (world z, the sea's level over water; within 120 yards)
static bool LandMeasure() {
	if (g_frame - g_landFrame < 30) return g_landHas;
	g_landFrame = g_frame;
	g_landHas = false;
	if (!HorizonVar()) return false;
	const float TILE = 533.33333f, LAND_REACH = 700.0f, SOFT = 40.0f;
	const float cx = g_fr.cam[0], cy = g_fr.cam[1], cz = g_fr.cam[2];
	const float floorZ = cz - 30.0f < 0.0f ? cz - 30.0f : 0.0f;
	double weight = 0.0, low = 0.0, mean = 0.0, nearW = 0.0, nearSum = 0.0;
	int count = 0;
	const float NEAR_REACH = 120.0f;
	__try {
		const UINT_PTR* table = (const UINT_PTR*)0xC92078;
		float fa = (17066.666f - cx) / TILE, fb = (17066.666f - cy) / TILE, span = LAND_REACH / TILE;
		int a0 = (int)floorf(fa - span), a1 = (int)floorf(fa + span), b0 = (int)floorf(fb - span), b1 = (int)floorf(fb + span);
		for (int a = a0; a <= a1; a++) for (int b = b0; b <= b1; b++) {
			if (a < 0 || a > 63 || b < 0 || b > 63 || !table[a * 64 + b]) continue;
			const float* h = (const float*)(table[a * 64 + b] + 0x3C);
			for (int row = 0; row < 16; row++) for (int col = 0; col < 16; col++) {
				float dx = 17066.666f - (a + row / 16.0f) * TILE - cx, dy = 17066.666f - (b + col / 16.0f) * TILE - cy;
				float r2 = (dx * dx + dy * dy) / (LAND_REACH * LAND_REACH);
				if (r2 >= 1.0f) continue;
				float w = (1.0f - r2) * (1.0f - r2);
				float v = h[row * 17 + col]; if (v < floorZ) v = floorZ;
				float over = v - cz; over = over < -1000.0f ? -1000.0f : over > 1000.0f ? 1000.0f : over;
				low += w * exp(-over / SOFT); mean += w * over; weight += w; count++;
				const float n2 = (dx * dx + dy * dy) / (NEAR_REACH * NEAR_REACH);
				if (n2 < 1.0f) { const float wn = (1.0f - n2) * (1.0f - n2); nearSum += wn * (h[row * 17 + col] > 0.0f ? h[row * 17 + col] : 0.0f); nearW += wn; }
			}
		}
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		static bool said;
		if (!said) { said = true; Log("air: the land's heights could not be read from the client's memory - the haze's height comes from the picture"); }
		return false;
	}
	if (count < 40 || weight < 1.0) return false;                // no far terrain here: the picture has to say
	float lowZ = cz - SOFT * logf((float)(low / weight)), meanZ = cz + (float)(mean / weight);
	g_landLow = lowZ;
	g_landSpread = meanZ > lowZ ? meanZ - lowZ : 0.0f;
	g_landUnder = nearW > 0.01 ? (float)(nearSum / nearW) : lowZ;
	g_landHas = true;
	if (g_logAir || (g_landCount++ % 20) == 1) Log("air: the low ground around the camera lies at %.1f (the mean of all at %.1f; camera at %.1f, %d heights within %.0f yards) - the haze's top at %.1f",
		lowZ, meanZ, cz, count, LAND_REACH, g_airBase);
	return true;
}

// ---- the sun's shadows by shadow maps ([shadow], 2026-10-11) ----
// The owner, after the shadows out of the depth picture: "take that out and make real shadow maps,
// with a range parameter, and start with 150 yards."
//
// What casts: every draw of the world that writes depth and does not blend - buildings, trees,
// rocks, characters, and the terrain if [shadow] terrain says so. Each is noted when the client
// draws it (ShadowCapture: its buffers, its matrices or bone constants, its texture where it cuts
// holes), and when the world is finished all of them are drawn once more from the sun's side into
// depth pictures of their own (ShadowRender): a far one, a square of [shadow] range yards around the
// camera, and a near one of [shadow] near yards with the same number of texels, for sharp shadows of
// what stands close - characters above all. The pass over the world then asks for every pixel
// whether something stands nearer to the sun than its own place (shade_ps.hlsl).
//
// How the same draw gets to the sun's side without knowing its vertices: the client hands every
// position over relative to the camera, and its view matrix is a turn only. So
//   - a fixed-function draw (terrain, buildings) keeps its world and view matrix and gets another
//     projection: back out of the CAMERA's turn, then into the sun's picture. The camera's, not
//     the draw's own view matrix: where the client puts a thing in its place with the view matrix
//     (it does for some), the draw's own would take the thing back to its model's space, and its
//     shadow stood somewhere else with every turn of the camera (the first version did that: the
//     owner saw the shadows flicker whenever the camera moved or turned);
//   - a model's vertex shader (shaders\vertex\Model2.bls, 1800 variants, all alike in this) works
//     the place out with its bones in c31 and up - they end in view space - and then multiplies by
//     c2..c5, the projection: those four get the same matrix, the bones stay as they were at the
//     draw: copied then, as far up as the client's last write reached. (Counted, run cm-236: the
//     client sends a model's constants in one piece, from a low register up over c31 to its last
//     bone - 2.3 million such writes against none that began above c31. Copying all 225
//     registers for every model instead cost 10 ms a frame at the Crossroads.)
// Draws whose index buffer the client refills while it draws get their indices copied at once:
// by the end of the world such a buffer may hold other draws' indices.
// The limits: what the client does not draw throws no shadow (things behind the camera, beyond its
// own drawing distances), and every draw of the world is made up to three times.
static const float SM_DEEP = 1000.0f;    // the sun's pictures hold this many yards of depth to either side of the camera
struct Caster {
	D3DPRIMITIVETYPE type; INT base; UINT minIndex, verts, start, prims;
	IDirect3DVertexBuffer9* vb; UINT offset, stride;
	IDirect3DIndexBuffer9* ib;
	IDirect3DVertexDeclaration9* decl; DWORD fvf;
	IDirect3DVertexShader9* vs;          // the client's, or null: fixed function
	IDirect3DBaseTexture9* tex;          // stage 0 where the draw tests alpha (leaves, fences), else null
	DWORD alphaRef, alphaFunc;
	int constAt, bones;                  // vertex shader: its constants in g_casterConsts (c6, c7, then `bones` registers from c31)
	int matrix;                          // fixed function: its world and view matrix in g_casterMatrix
	float away;                          // how far from the camera it stands (0 = not known: always taken)
	float aside;                         // how far beside the light's line through the camera, as the sun's pictures see it (0 = not known)
	float unitAway;                      // how far from the nearest unit, in that unit's sizes (ShadowPick)
	bool take;                           // drawn into the sun's pictures (ShadowPick)
};
enum { SM_MAX = 8192, SM_REGS = 2 + 225, SM_CONSTS = 2200 * SM_REGS, SM_MATRICES = 8192, SM_INDICES = 1 << 21, SM_MAPS = 2, SM_NEAR = 0, SM_FAR = 1 };
static Caster g_casters[SM_MAX];
static float (*g_casterConsts)[4];
static D3DMATRIX (*g_casterMatrix)[2];
static int g_casterCount, g_casterConstCount, g_casterMatrixCount, g_casterLost, g_casterFar, g_casterCopied, g_casterDynVB, g_casterMoved, g_casterRefilled;
static long g_casterFrame = -1;
static IDirect3DTexture9* g_smTex[SM_MAPS];   // the depth as the sun sees it (INTZ): near, far
static IDirect3DSurface9* g_smDepth[SM_MAPS];
static IDirect3DSurface9* g_smColor;      // a render target has to stand beside them; nothing is written there
static IDirect3DIndexBuffer9* g_smIB;     // copies of indices: of all that is drawn without a vertex shader
static IDirect3DVertexBuffer9* g_smVB;    // ... and of its corners
static UINT g_smVBAt; static long g_smVBFrame = -1;
enum { SM_VERTEX_BYTES = 16 << 20 };
static UINT g_smIBAt; static long g_smIBFrame = -1;
static IDirect3DPixelShader9* g_smPS;     // cast_ps.hlsl
static UINT g_smSize;
static bool g_smBroken;
static long g_smPasses, g_smDrawnFrame = -100, g_smBlobs;
static long g_smWantFrame = -100;         // the last frame in which the sun's shadows were wanted: out of doors, the sun up (see CullCorners)
static float g_smLight[SM_MAPS][3][4];    // the lookup's rows: a place relative to the camera into each of the sun's pictures
static float g_smRange[SM_MAPS];          // the range each was drawn with (the near one: 0 = none)

struct ModelSeen { long farFrame; };       // a model (its vertex buffer): the frame + 1 it was last drawn far from every unit (ShadowPick)
static std::unordered_map<IDirect3DVertexBuffer9*, ModelSeen> g_smModels;

static void ShadowForget() {
	for (int i = 0; i < g_casterCount; i++) {
		Caster& c = g_casters[i];
		if (c.vb) c.vb->Release(); if (c.ib) c.ib->Release(); if (c.decl) c.decl->Release();
		if (c.vs) c.vs->Release(); if (c.tex) c.tex->Release();
	}
	g_casterCount = g_casterConstCount = g_casterMatrixCount = 0;
}
static void ShadowRelease(bool all) {
	ShadowForget();
	for (int k = 0; k < SM_MAPS; k++) {
		if (g_smDepth[k]) { g_smDepth[k]->Release(); g_smDepth[k] = nullptr; }
		if (g_smTex[k]) { g_smTex[k]->Release(); g_smTex[k] = nullptr; }
	}
	if (g_smColor) { g_smColor->Release(); g_smColor = nullptr; }
	if (g_smIB) { g_smIB->Release(); g_smIB = nullptr; }
	if (g_smVB) { g_smVB->Release(); g_smVB = nullptr; }
	g_smSize = 0;
	g_smModels.clear();
	if (!all) return;
	if (g_smPS) { g_smPS->Release(); g_smPS = nullptr; }
	g_smBroken = false; g_smPasses = 0;
}

// A copy of a draw's corners in a buffer of the proxy's: `bytes` from `from` on. False: no room, or
// they cannot be read.
static bool ShadowCorners(IDirect3DDevice9* d, IDirect3DVertexBuffer9* vb, UINT from, UINT bytes, UINT* at, DWORD how) {
	if (!g_smVB && FAILED(d->CreateVertexBuffer(SM_VERTEX_BYTES, D3DUSAGE_DYNAMIC | D3DUSAGE_WRITEONLY, 0, D3DPOOL_DEFAULT, &g_smVB, nullptr))) { g_smVB = nullptr; return false; }
	if (g_smVBFrame != g_frame) { g_smVBFrame = g_frame; g_smVBAt = 0; }
	if (g_smVBAt + bytes > SM_VERTEX_BYTES) return false;
	void* src = nullptr; void* dst = nullptr;
	if (FAILED(vb->Lock(from, bytes, &src, how)) || !src) return false;
	bool ok = SUCCEEDED(g_smVB->Lock(g_smVBAt, bytes, &dst, g_smVBAt ? D3DLOCK_NOOVERWRITE : D3DLOCK_DISCARD)) && dst;
	if (ok) { memcpy(dst, src, bytes); g_smVB->Unlock(); }
	vb->Unlock();
	if (!ok) return false;
	*at = g_smVBAt; g_smVBAt += (bytes + 3) & ~3u;
	return true;
}

// A copy of a draw's indices in a buffer of the proxy's. False: no room, or they cannot be read.
static bool ShadowIndices(IDirect3DDevice9* d, IDirect3DIndexBuffer9* from, UINT start, UINT count, UINT* at, DWORD how) {
	if (!g_smIB && FAILED(d->CreateIndexBuffer(SM_INDICES * 2, D3DUSAGE_DYNAMIC | D3DUSAGE_WRITEONLY, D3DFMT_INDEX16, D3DPOOL_DEFAULT, &g_smIB, nullptr))) { g_smIB = nullptr; return false; }
	if (g_smIBFrame != g_frame) { g_smIBFrame = g_frame; g_smIBAt = 0; }
	if (g_smIBAt + count > SM_INDICES) return false;
	void* src = nullptr; void* dst = nullptr;
	if (FAILED(from->Lock(start * 2, count * 2, &src, how)) || !src) return false;
	bool ok = SUCCEEDED(g_smIB->Lock(g_smIBAt * 2, count * 2, &dst, g_smIBAt ? D3DLOCK_NOOVERWRITE : D3DLOCK_DISCARD)) && dst;
	if (ok) { memcpy(dst, src, count * 2); g_smIB->Unlock(); }
	from->Unlock();
	if (!ok) return false;
	*at = g_smIBAt; g_smIBAt += count;
	return true;
}

// Research ([shadow] log = 2, 2026-10-12; the owner after cm-280: "shadows that are cast rightly
// still flicker, go on and off - single things, but plain to see"). Every draw of the world that
// could throw a shadow is noted with what became of it, and at the end of the frame the proxy
// tells which casters of the frame before are casters no more, and why: not drawn by the client
// at all, drawn see-through, without depth, before the world's first draw, too far, from a
// buffer that cannot be read, or lost to a limit. A thing is known by its buffer, its piece and
// its place in the world to the half yard, so the camera may turn; a walking unit counts as gone
// and new with every step.
enum { W_TAKEN, W_EARLY, W_BLEND, W_NODEPTH, W_FAR, W_REFILL, W_LOST, W_NOTDRAWN, W_WHYS };
struct Watched { unsigned long long key; float at[3], view[3], away; UINT verts, prims; unsigned char why, model; DWORD blend[2]; };
static std::vector<Watched> g_watchNow;
static std::unordered_multimap<unsigned long long, Watched> g_watchBefore;
static long g_watchLines;
static void Watch(unsigned char why, UINT verts, UINT start, UINT prims, float away) {
	if (g_smTune[5] < 1.5f || g_watchNow.size() > 60000) return;
	Watched w = {};
	w.away = away; w.verts = verts; w.prims = prims; w.why = why; w.model = S.vs ? 1 : 0;
	w.blend[0] = S.rs[D3DRS_SRCBLEND]; w.blend[1] = S.rs[D3DRS_DESTBLEND];
	if (!S.vs) {
		// what is drawn without a vertex shader moves about in shared buffers: known by its size
		for (int j = 0; j < 3; j++) w.view[j] = S.world._41 * S.view.m[0][j] + S.world._42 * S.view.m[1][j] + S.world._43 * S.view.m[2][j] + S.view.m[3][j];
		w.key = ((unsigned long long)S.stride0 << 48) ^ ((unsigned long long)verts << 24) ^ prims;
		g_watchNow.push_back(w);
		return;
	}
	// a model has its own buffers, and one draw may hold it many times, each with a matrix of its own from c31 on (see
	// ShadowCapture): every matrix is a thing to follow - known by buffer and first index, the count of triangles goes
	// with how many share the draw
	const int regs = g_vsBonesTop > 31 ? (int)(g_vsBonesTop > 256 ? 256 : g_vsBonesTop) - 31 : 3;
	w.key = ((unsigned long long)(UINT_PTR)S.vb0 << 24) ^ start;
	for (int r = 0; r + 2 < regs; r += 3) {
		w.view[0] = g_vsConst[31 + r][3]; w.view[1] = g_vsConst[32 + r][3]; w.view[2] = g_vsConst[33 + r][3];
		w.away = sqrtf(w.view[0] * w.view[0] + w.view[1] * w.view[1] + w.view[2] * w.view[2]);
		g_watchNow.push_back(w);
	}
}
static bool InvAffine(const D3DMATRIX& m, D3DMATRIX& out);
static void WatchEnd() {
	if (g_smTune[5] < 1.5f) { if (!g_watchBefore.empty()) g_watchBefore.clear(); g_watchNow.clear(); return; }
	D3DMATRIX back;
	if (g_fr.worldFrame != g_frame || !InvAffine(g_fr.view, back)) { g_watchNow.clear(); return; }
	static const char* const WHY[W_WHYS] = { "taken", "drawn before the world's first draw", "drawn see-through", "drawn without depth", "too far off", "from a buffer that cannot be read", "lost to a limit", "not drawn by the client" };
	// the same piece of the same model stands at many places: a thing of the frame before is found again as the
	// same piece within three yards (a swaying tree and a walking unit move their first bone by less in a frame)
	std::unordered_multimap<unsigned long long, Watched> now;
	now.reserve(g_watchNow.size() * 2);
	int taken = 0;
	for (Watched& w : g_watchNow) {
		for (int j = 0; j < 3; j++) w.at[j] = w.view[0] * back.m[0][j] + w.view[1] * back.m[1][j] + w.view[2] * back.m[2][j] + back.m[3][j];
		if (w.why == W_TAKEN) taken++;
		now.insert({ w.key, w });
	}
	auto nearest = [](const std::unordered_multimap<unsigned long long, Watched>& in, const Watched& w, bool takenOnly) -> const Watched* {
		const Watched* best = nullptr; float least = 9.0f;
		auto range = in.equal_range(w.key);
		for (auto it = range.first; it != range.second; ++it) {
			const Watched& o = it->second;
			if (takenOnly && o.why != W_TAKEN) continue;
			const float dx = o.at[0] - w.at[0], dy = o.at[1] - w.at[1], dz = o.at[2] - w.at[2], dd = dx * dx + dy * dy + dz * dz;
			if (dd < least || (dd == least && best && best->why != W_TAKEN && o.why == W_TAKEN)) { least = dd; best = &o; }
		}
		return best;
	};
	int gone[W_WHYS] = {}, fresh = 0, told = 0;
	const Watched* shown[6]; const Watched* shownNow[6]; unsigned char shownWhy[6];
	for (const auto& p : g_watchBefore) {
		if (p.second.why != W_TAKEN) continue;
		if (nearest(now, p.second, true)) continue;                       // still a caster
		const Watched* o = nearest(now, p.second, false);
		const unsigned char why = o ? o->why : (unsigned char)W_NOTDRAWN;
		gone[why]++;
		if (told < 6) { shown[told] = &p.second; shownNow[told] = o; shownWhy[told] = why; told++; }
	}
	for (const auto& p : now) if (p.second.why == W_TAKEN && !nearest(g_watchBefore, p.second, true)) fresh++;
	int all = 0;
	for (int i = 1; i < W_WHYS; i++) all += gone[i];
	if ((all || fresh) && !g_watchBefore.empty() && g_watchLines < 3000) {
		g_watchLines++;
		Log("watch: frame %ld - %d casters; of the frame before %d are none now (%d not drawn by the client, %d see-through, %d without depth, %d before the world's first draw, %d too far, %d unreadable, %d lost), %d are new",
			g_frame, taken, all, gone[W_NOTDRAWN], gone[W_BLEND], gone[W_NODEPTH], gone[W_EARLY], gone[W_FAR], gone[W_REFILL], gone[W_LOST], fresh);
		for (int i = 0; i < told; i++) {
			const Watched& w = *shown[i];
			// in the picture: in front of the camera and within the projection's opening (as the frame before saw it)
			const bool inPicture = w.view[2] > 1.0f && fabsf(w.view[0]) * g_fr.proj._11 < w.view[2] && fabsf(w.view[1]) * g_fr.proj._22 < w.view[2];
			Log("watch:   %s of %u corners and %u triangles at %.1f %.1f %.1f (%.0f yards off, %s; seen from the camera at %.0f %.0f %.0f): %s%s",
				w.model ? "a model" : "a piece", w.verts, w.prims, w.at[0], w.at[1], w.at[2], w.away, inPicture ? "in the picture" : "outside the picture", w.view[0], w.view[1], w.view[2],
				WHY[shownWhy[i]], shownNow[i] && shownWhy[i] == W_BLEND ? (shownNow[i]->blend[1] == D3DBLEND_INVSRCALPHA ? " (alpha blend)" : " (another blend)") : "");
		}
	}
	g_watchBefore.swap(now);
	g_watchNow.clear();
}

// The two axes of the sun's pictures (across the light, and up in the picture), for the frame at hand: in the
// world's directions and in the camera's. By them ShadowCapture tells how far beside the light's line through
// the camera a caster stands - which is where it lands in the sun's picture, however far along that line it is.
static float g_smAxisW[2][3], g_smAxisV[2][3];
static long g_smAxisFrame = -1;
static bool g_smAxisHas;
static bool ShadowAxes() {
	if (g_smAxisFrame == g_frame) return g_smAxisHas;
	g_smAxisFrame = g_frame; g_smAxisHas = false;
	if (!SkyRead()) return false;
	const float e = floorf(ShadowLightUp(g_sky.clock, nullptr) / 0.05f + 0.5f) * 0.05f * 0.01745329f;   // as ShadowRender takes it
	const float sun[3] = { cosf(e) * 0.70710678f, cosf(e) * 0.70710678f, sinf(e) };
	const float lx[3] = { 0.70710678f, -0.70710678f, 0.0f };
	const float ly[3] = { sun[1] * lx[2] - sun[2] * lx[1], sun[2] * lx[0] - sun[0] * lx[2], sun[0] * lx[1] - sun[1] * lx[0] };
	for (int j = 0; j < 3; j++) {
		g_smAxisW[0][j] = lx[j]; g_smAxisW[1][j] = ly[j];
		g_smAxisV[0][j] = lx[0] * g_fr.view.m[0][j] + lx[1] * g_fr.view.m[1][j] + lx[2] * g_fr.view.m[2][j];
		g_smAxisV[1][j] = ly[0] * g_fr.view.m[0][j] + ly[1] * g_fr.view.m[1][j] + ly[2] * g_fr.view.m[2][j];
	}
	g_smAxisHas = true;
	return true;
}

// Called for every indexed draw of the client.
static void ShadowCapture(IDirect3DDevice9* d, D3DPRIMITIVETYPE type, INT base, UINT minIndex, UINT verts, UINT start, UINT prims) {
	if (!g_sm || g_paused || g_smBroken) return;
	if (S.vp.MinZ != 0.0f || S.vp.MaxZ < 0.93f || S.vp.MaxZ > 0.95f) return;                      // the world's layer only
	if ((type != D3DPT_TRIANGLELIST && type != D3DPT_TRIANGLESTRIP) || !S.vb0 || !S.ib || !prims) return;
	if (S.rs[D3DRS_VERTEXBLEND]) return;
	const bool watched = g_smTune[5] > 1.5f && (S.vs ? S.stride0 == 48 : S.stride0 != 24) && (g_smTune[11] > 1.5f || S.vs);
	if (g_fr.worldFrame != g_frame) { if (watched) Watch(W_EARLY, verts, start, prims, 0.0f); return; }
	if (!S.rs[D3DRS_ZENABLE] || !S.rs[D3DRS_ZWRITEENABLE]) { if (watched) Watch(W_NODEPTH, verts, start, prims, 0.0f); return; }   // what is solid
	if (S.rs[D3DRS_ALPHABLENDENABLE]) { if (watched) Watch(W_BLEND, verts, start, prims, 0.0f); return; }
	if (g_casterFrame != g_frame) { ShadowForget(); g_casterFrame = g_frame; g_casterLost = g_casterFar = g_casterCopied = g_casterDynVB = g_casterMoved = g_casterRefilled = 0; }
	if (!g_casterConsts) g_casterConsts = (float (*)[4])malloc(sizeof(float[4]) * SM_CONSTS);
	if (!g_casterMatrix) g_casterMatrix = (D3DMATRIX (*)[2])malloc(sizeof(D3DMATRIX[2]) * SM_MATRICES);
	if (!g_casterConsts || !g_casterMatrix || g_casterCount >= SM_MAX) { g_casterLost++; if (watched) Watch(W_LOST, verts, start, prims, 0.0f); return; }
	// Where it stands: a model's place is what its first bone adds (view space), a terrain chunk's
	// (145 corners of 24 bytes) and any other fixed-function thing's what its world matrix adds. A
	// building is drawn in pieces around one middle that may lie far from the piece: all that is not
	// a model (48 bytes a corner) gets 300 yards of grace, models 40. What stands too far off to reach the far picture is
	// left out: half the range and 80 yards beyond it, for the tall thing whose shadow still falls in.
	// The land comes in two forms, both 24 bytes a corner: a chunk near the camera has 145 corners, one
	// farther off 41 (the client's coarse form: 64 triangles instead of 256). Until 2026-10-11 only
	// the 145 counted as land here - the coarse chunks, some 950 a frame at the Crossroads, went on
	// throwing shadows with [shadow] terrain = 0, and which chunk is coarse changes with every move
	// and turn of the camera: whole hillsides of shadow came and went (the owner: "it flickers
	// extremely", but only while the camera changes; seen in the test with a turning camera, runs
	// cm-241 and cm-242).
	const bool terrain = !S.vs && S.stride0 == 24;
	if (terrain && g_smTune[6] < 0.5f) return;                       // [shadow] landCasts = 0: the land throws none (it still takes them)
	const bool unitsOnly = g_smTune[11] < 1.5f;                      // [shadow] casters = 1: creatures, NPCs and players only
	if (unitsOnly && (!S.vs || S.stride0 != 48)) return;
	float away = 0.0f, aside = 0.0f;
	const bool axes = ShadowAxes();
	if (S.vs) {
		// One draw of a model may hold many of them. The client draws the same doodad - a tree, a bush, a fence post -
		// several times at once: its vertex buffer holds the model that many times over, each copy bound to its own
		// matrix in the registers from c31 on (seen in Ashenvale, run cm-287: a tree of 5124 corners drawn two at a
		// time from 10248 corners with matrices to c37, another 21 at a time with matrices to c94), and which trees
		// share a draw changes with every turn of the camera. Until 2026-10-12 the first matrix alone told how far
		// off the draw was: where that tree stood beyond reach, the whole draw was left out - with the tree beside
		// the camera in it, whose shadow lost that piece for a frame and had it back in the next (the owner, from the
		// first day on: "at trees it flickers so that only the trunk, then the whole tree, then only the leaves are
		// drawn"; after cm-280: "shadows that are cast rightly still go on and off, single things"). So the nearest
		// of the draw's matrices counts. A unit's bones are matrices of the same kind and lie about the unit.
		const int regs = g_vsBonesTop > 31 ? (int)(g_vsBonesTop > 256 ? 256 : g_vsBonesTop) - 31 : 3;
		const int held = ((int)g_smTune[10] & 16) ? 3 : regs;          // test, [shadow] what + 16: the first matrix alone, as it was
		float least = 1.0e30f, beside = 1.0e30f;
		for (int r = 0; r + 2 < held; r += 3) {
			const float x = g_vsConst[31 + r][3], y = g_vsConst[32 + r][3], z = g_vsConst[33 + r][3], dd = x * x + y * y + z * z;
			if (dd < least) least = dd;
			if (axes) {
				const float a = fabsf(x * g_smAxisV[0][0] + y * g_smAxisV[0][1] + z * g_smAxisV[0][2]), b = fabsf(x * g_smAxisV[1][0] + y * g_smAxisV[1][1] + z * g_smAxisV[1][2]);
				const float m = a > b ? a : b;
				if (m < beside) beside = m;
			}
		}
		away = sqrtf(least);
		if (axes && beside < 1.0e29f) aside = beside < 0.01f ? 0.01f : beside;
	} else {
		const float grace = terrain ? 47.0f : S.stride0 == 48 ? 40.0f : 300.0f;
		away = sqrtf(S.world._41 * S.world._41 + S.world._42 * S.world._42 + (terrain ? 0.0f : S.world._43 * S.world._43)) - grace;
		if (away < 0.01f) away = 0.01f;
		aside = away;
		if (axes) {
			const float a = fabsf(S.world._41 * g_smAxisW[0][0] + S.world._42 * g_smAxisW[0][1] + S.world._43 * g_smAxisW[0][2]);
			// the land: by how far beside the light's line alone (that axis lies level) - a block's height is not in
			// its matrix, and a hill a hundred yards toward a low sun shades the near picture as a tree there does
			const float b = terrain ? 0.0f : fabsf(S.world._41 * g_smAxisW[1][0] + S.world._42 * g_smAxisW[1][1] + S.world._43 * g_smAxisW[1][2]);
			aside = (a > b ? a : b) - grace;
			if (aside < 0.01f) aside = 0.01f;
		}
	}
	if (away > g_smTune[0] * 1.5f + 80.0f) { g_casterFar++; if (watched) Watch(W_FAR, verts, start, prims, away); return; }
	Caster& c = g_casters[g_casterCount];
	c.constAt = 0; c.matrix = -1; c.away = away; c.aside = aside;
	c.ib = S.ib; c.start = start;
	// Whose buffers hold still until the world is finished? A model's do: every model has its own.
	// A building's do not. The client keeps the corners and indices of all that it draws without a
	// vertex shader in two large buffers of its own and writes a piece anew at another place there
	// every second or so (seen at the bunker of Far Watch Post, run cm-253: the same wall at base
	// 20923, then 74312, then 19211). In the frame it moved a piece, the old place held other things
	// by the time the sun's pictures were drawn - triangles across the whole picture, one frame all in
	// shadow (the owner after cm-247: "better, but not gone"). So what is drawn without a vertex
	// shader is copied at once, corners and indices; the buffers keep a copy in main memory, so the
	// reading costs nothing to speak of.
	// The same pieces come from buffers made for refilling (D3DUSAGE_DYNAMIC) at times: after the
	// camera had turned around once at the Crossroads, 16 to 26 pieces of the buildings in sight
	// were drawn from such buffers, and as these were left out until 2026-10-12 the inn had lost its
	// shadow (run cm-271, with the client's own view cone). They are read too now, with "no
	// overwrite" beside "read only": without it the driver waits at every lock until all that was
	// drawn from the buffer is through (5 ms a frame for some twenty draws, run cm-238). What the
	// client wrote for this draw stands there until its next refilling, and the copy is made before.
	// A model drawn from such buffers throws no shadow, as before.
	D3DINDEXBUFFER_DESC id = {}; D3DVERTEXBUFFER_DESC vd = {};
	if (FAILED(S.ib->GetDesc(&id)) || FAILED(S.vb0->GetDesc(&vd))) { g_casterLost++; return; }
	const bool refilledI = (id.Usage & D3DUSAGE_DYNAMIC) != 0, refilledV = (vd.Usage & D3DUSAGE_DYNAMIC) != 0;
	const int what = (int)g_smTune[10];      // test: 0 = all; else 1 = models + 4 = what is drawn without a vertex shader, + 8 = not what comes from buffers made for refilling
	if (what && !(what & (S.vs ? 1 : 4))) { g_casterLost++; return; }
	// ... and only where the buffer is not "write only" (see H_CreateVertexBuffer): reading such a one is far too slow
	const bool slow = (refilledI && (id.Usage & D3DUSAGE_WRITEONLY)) || (refilledV && (vd.Usage & D3DUSAGE_WRITEONLY));
	if ((refilledI || refilledV) && (S.vs || slow || (what & 8))) { g_casterDynVB++; if (watched) Watch(W_REFILL, verts, start, prims, away); return; }
	bool copied = false;
	UINT cornersAt = 0;
	if (!S.vs) {
		const UINT count = type == D3DPT_TRIANGLELIST ? prims * 3 : prims + 2;
		const INT firstCorner = base + (INT)minIndex;
		UINT at = 0;
		// a buffer in the graphics card's own memory can be read only if it is one for refilling
		if (id.Format != D3DFMT_INDEX16 || (id.Pool == D3DPOOL_DEFAULT && !refilledI) || (vd.Pool == D3DPOOL_DEFAULT && !refilledV) || firstCorner < 0
			|| !ShadowCorners(d, S.vb0, S.offset0 + (UINT)firstCorner * S.stride0, verts * S.stride0, &cornersAt, D3DLOCK_READONLY | (refilledV ? D3DLOCK_NOOVERWRITE : 0))
			|| !ShadowIndices(d, S.ib, start, count, &at, D3DLOCK_READONLY | (refilledI ? D3DLOCK_NOOVERWRITE : 0))) { g_casterLost++; if (watched) Watch(W_LOST, verts, start, prims, away); return; }
		c.ib = g_smIB; c.start = at;
		copied = true; g_casterCopied++;
		if (refilledI || refilledV) g_casterRefilled++;
		if (g_smTune[5] > 0.5f) {                      // for the log: how often the client moves a piece within its buffers
			static std::unordered_map<unsigned long long, INT> seenAt;
			if (seenAt.size() > 20000) seenAt.clear();
			const unsigned long long key = ((unsigned long long)verts << 40) ^ ((unsigned long long)prims << 16) ^ S.stride0;
			auto it = seenAt.find(key);
			if (it != seenAt.end() && it->second != base) g_casterMoved++;
			seenAt[key] = base;
		}
	}
	if (S.vs) {
		const int bones = g_vsBonesTop > 31 ? (int)(g_vsBonesTop > 256 ? 256 : g_vsBonesTop) - 31 : 3;
		if (g_casterConstCount + 2 + bones > SM_CONSTS) { g_casterLost++; if (watched) Watch(W_LOST, verts, start, prims, away); return; }
		c.constAt = g_casterConstCount; c.bones = bones;
		memcpy(g_casterConsts[g_casterConstCount], g_vsConst[6], 2 * sizeof(float[4]));
		memcpy(g_casterConsts[g_casterConstCount + 2], g_vsConst[31], bones * sizeof(float[4]));
		g_casterConstCount += 2 + bones;
	} else {
		// one copy for all draws that share their matrices
		if (!g_casterMatrixCount || memcmp(&g_casterMatrix[g_casterMatrixCount - 1][0], &S.world, sizeof S.world) != 0
			|| memcmp(&g_casterMatrix[g_casterMatrixCount - 1][1], &S.view, sizeof S.view) != 0) {
			if (g_casterMatrixCount >= SM_MATRICES) { g_casterLost++; if (watched) Watch(W_LOST, verts, start, prims, away); return; }
			g_casterMatrix[g_casterMatrixCount][0] = S.world; g_casterMatrix[g_casterMatrixCount][1] = S.view;
			g_casterMatrixCount++;
		}
		c.matrix = g_casterMatrixCount - 1;
	}
	c.type = type; c.base = base; c.minIndex = minIndex; c.verts = verts; c.prims = prims;
	c.vb = S.vb0; c.offset = S.offset0; c.stride = S.stride0; c.decl = S.decl; c.fvf = S.fvf; c.vs = S.vs;
	if (copied) { c.vb = g_smVB; c.offset = cornersAt; c.base = -(INT)minIndex; }   // the copy begins at the draw's first corner
	c.tex = S.rs[D3DRS_ALPHATESTENABLE] ? S.tex[0] : nullptr;
	c.alphaRef = S.rs[D3DRS_ALPHAREF]; c.alphaFunc = S.rs[D3DRS_ALPHAFUNC];
	c.vb->AddRef(); c.ib->AddRef(); if (c.decl) c.decl->AddRef(); if (c.vs) c.vs->AddRef(); if (c.tex) c.tex->AddRef();
	g_casterCount++;
	if (watched) Watch(W_TAKEN, verts, start, prims, away);
}

// The client's own shadow under a unit - a round blot, multiplied onto the ground with two small
// textures (32 x 32 and 64 x 8) - is left out while the sun's shadows are drawn ([shadow] blob = 0):
// true = the draw at hand is that blot.
static bool ShadowBlob() {
	// the blot goes while the proxy's sun shadows drew, or Comfy's (which shade units on their own)
	const bool ours = g_sm ? g_frame - g_smDrawnFrame <= 2 : CfShadowsDrawn();
	if (!ours || g_paused || g_smTune[8] > 0.5f) return false;
	if (!S.rs[D3DRS_ALPHABLENDENABLE] || S.rs[D3DRS_SRCBLEND] != D3DBLEND_DESTCOLOR || S.rs[D3DRS_DESTBLEND] != D3DBLEND_ZERO) return false;
	if (S.vs || S.vp.MinZ != 0.0f || S.vp.MaxZ < 0.93f || S.vp.MaxZ > 0.95f || !S.tex[0] || !S.tex[1]) return false;
	static IDirect3DBaseTexture9* known[2]; static bool is;
	if (S.tex[0] != known[0] || S.tex[1] != known[1]) {
		known[0] = S.tex[0]; known[1] = S.tex[1]; is = false;
		D3DSURFACE_DESC a, b;
		if (S.tex[0]->GetType() == D3DRTYPE_TEXTURE && S.tex[1]->GetType() == D3DRTYPE_TEXTURE
			&& SUCCEEDED(((IDirect3DTexture9*)S.tex[0])->GetLevelDesc(0, &a)) && SUCCEEDED(((IDirect3DTexture9*)S.tex[1])->GetLevelDesc(0, &b)))
			is = (a.Width == 32 && a.Height == 32 && b.Width == 64 && b.Height == 8) || (b.Width == 32 && b.Height == 32 && a.Width == 64 && a.Height == 8);
	}
	if (is && g_smBlobs++ == 0) Log("shadows: the client's own blot under a unit is left out (first in frame %ld)", g_frame);
	return is;
}

// Which of the casters are creatures, NPCs and players ([shadow] casters = 1: only they throw a
// shadow by the sun's pictures; all else keeps the shadows the game has baked into its terrain).
// A draw of the client does not say what it belongs to: a unit and a tree are drawn the same way,
// in one run of models. So the client's own list of the things in the world is read (its object
// manager, pointer at 0xB41414; walked as its routine 0x468380 walks it: the first object at
// +0xAC, the next by the link offset kept at +0xA4; an object's kind at +0x14, 3 = unit, 4 =
// player; a unit's place at +0x9B8, its size in its fields at +0x8 / +0x10), and a model draw
// counts as a unit's when its first bone stands within a few yards of one. A thing that stands
// next to a unit would pass as well - so a model (its vertex buffer) that was drawn far from every
// unit within the last 3000 frames is none: a signpost stands elsewhere too, an orc never does.
struct UnitAt { float p[3]; float size; };
static UnitAt g_units[768]; static int g_unitCount, g_unitsKnown = -1; static long g_unitFrame = -1;
static int g_smTaken, g_smUnitsNear;
static float g_smNearest;
static int UnitsWalk() {
	int n = 0;
	__try {
		const BYTE* mgr = *(const BYTE**)0xB41414;
		if (!mgr) return 0;
		UINT_PTR obj = *(const UINT_PTR*)(mgr + 0xAC);
		const int link = *(const int*)(mgr + 0xA4);
		for (int guard = 0; obj && !(obj & 1) && guard < 8192; guard++) {
			const int kind = *(const int*)(obj + 0x14);
			if ((kind == 3 || kind == 4) && n < 768) {
				const float* p = (const float*)(obj + 0x9B8);
				const BYTE* fields = *(const BYTE**)(obj + 0x8);
				float size = fields ? *(const float*)(fields + 0x10) : 1.0f;
				g_units[n].p[0] = p[0]; g_units[n].p[1] = p[1]; g_units[n].p[2] = p[2];
				g_units[n].size = size > 1.0f && size < 30.0f ? size : 1.0f;
				n++;
			}
			obj = *(const UINT_PTR*)(obj + link + 4);
		}
	} __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
	return n;
}
static bool UnitsRead() {
	if (g_unitFrame == g_frame) return g_unitCount > 0;
	g_unitFrame = g_frame; g_unitCount = 0;
	if (g_unitsKnown < 0) {
		// mov eax, [0B41414h] / push ebx / mov ebx, [eax+0ACh]
		static const unsigned char HEAD[12] = { 0xA1, 0x14, 0x14, 0xB4, 0x00, 0x53, 0x8B, 0x98, 0xAC, 0x00, 0x00, 0x00 };
		MEMORY_BASIC_INFORMATION code = {};
		g_unitsKnown = VirtualQuery((void*)0x468380, &code, sizeof code) && code.State == MEM_COMMIT && !(code.Protect & (PAGE_NOACCESS | PAGE_GUARD))
			&& memcmp((void*)0x468380, HEAD, sizeof HEAD) == 0 ? 1 : 0;
		Log("shadows: the client's list of the things in the world %s", g_unitsKnown ? "is where build 5875 keeps it" : "was not found (another exe): [shadow] casters = 1 throws no shadows");
	}
	if (!g_unitsKnown) return false;
	int n = UnitsWalk();
	if (n < 0) { g_unitsKnown = 0; Log("shadows: the client's list of the things in the world could not be read - no unit shadows from here on"); return false; }
	g_unitCount = n;
	return n > 0;
}
// Birds and the other things that move by themselves ([shadow] casters = 1; the owner, 2026-10-14: "it would be cool
// if the shadow maps went on for birds, as they do now"). The game places its birds as doodads - a flock each
// (world\critter\birds\bird01.mdx, bird02.mdx), standing on the ground and flying round by its bones - not as units.
// They are told from the still things by how their bones move from one frame to the next: a bird flies some yards a
// second, a tree swaying in the wind or a flag moves a fraction of that. A draw (its vertex buffer, first index and
// triangles) keeps its bones' places in the world from the frame before; where one of them moved faster than 3 yards
// a second for 3 frames running - and none jumped more than 3 yards: the client hands its bundles of trees out anew
// with every turn of the camera, and another tree in the same place of a bundle is no bird - the draw throws the
// sun's shadow, and goes on doing so for a second after it last moved. A windmill's sails pass as well.
struct MoverRec { float p[75][3]; int n; LONGLONG at; int run; LONGLONG lastMoved; bool used; };
struct MoverSet { long frame = -1; std::vector<MoverRec> before, now; };
static std::unordered_map<unsigned long long, MoverSet> g_movers;
static int g_smMovers;
static bool CullKnown();
static void ShadowMovers(const D3DMATRIX& back) {
	g_smMovers = 0;
	if (!(g_moverSpeed > 0.0f)) return;
	LARGE_INTEGER qpc; QueryPerformanceCounter(&qpc);
	const LONGLONG now = qpc.QuadPart, second = g_qpcFreq.QuadPart > 0 ? g_qpcFreq.QuadPart : 1;
	if (g_movers.size() > 4096) g_movers.clear();
	// The camera of this very frame: the bones stand relative to it. The places kept for the sky (g_fr.cam) are a frame
	// behind at times, and then every still thing seemed to run along with the camera (movement run cm343: 4 to 9
	// "movers" while the character walked, none while it stood). Where the client's culling is known, its camera.
	const float* cam = CullKnown() ? (const float*)0xC7CF20 : g_fr.cam;
	struct Fast { float v; int bones; float at[3]; bool jump; } fast[4] = {};
	for (int i = 0; i < g_casterCount; i++) {
		Caster& c = g_casters[i];
		if (c.take || !c.vs || c.stride != 48) continue;
		const int bones = c.bones / 3 > 75 ? 75 : c.bones / 3;
		if (bones < 1) continue;
		MoverRec rec;
		rec.n = bones; rec.at = now; rec.run = 0; rec.lastMoved = 0; rec.used = false;
		const float (*b)[4] = &g_casterConsts[c.constAt + 2];
		for (int k = 0; k < bones; k++)
			for (int j = 0; j < 3; j++) rec.p[k][j] = b[3 * k][3] * back.m[0][j] + b[3 * k + 1][3] * back.m[1][j] + b[3 * k + 2][3] * back.m[2][j] + back.m[3][j] + cam[j];
		// The draw (vertex buffer, first index, triangles) holds a model; the client draws the same model at several places
		// with the same draw (two flocks of bird02.mdx at Tarren Mill, lamp posts and fence posts side by side). By the draw
		// alone they shared one record and each seemed to jump to the other (movement runs cm343 2 and 3: still things at 55 to
		// 150 yards a second). So a draw keeps the places of all its instances of the frame before, and an instance is held
		// against the one whose first bone stood nearest to its own (and not 3 yards off or more).
		unsigned long long key = (unsigned long long)(UINT_PTR)c.vb;
		key = key * 1000003ULL ^ c.start; key = key * 1000003ULL ^ c.prims;
		MoverSet& set = g_movers[key];
		if (set.frame != g_frame) {
			if (set.frame == g_frame - 1) set.before.swap(set.now); else set.before.clear();
			set.now.clear(); set.frame = g_frame;
		}
		MoverRec* was = nullptr;
		float best = 9.0f;
		for (MoverRec& r : set.before) {
			if (r.used || r.n != bones) continue;
			const float dx = rec.p[0][0] - r.p[0][0], dy = rec.p[0][1] - r.p[0][1], dz = rec.p[0][2] - r.p[0][2], dd = dx * dx + dy * dy + dz * dz;
			if (dd < best) { best = dd; was = &r; }
		}
		bool moved = false;
		if (was) {
			was->used = true;
			rec.run = was->run; rec.lastMoved = was->lastMoved;
			if (now > was->at) {
				const float dt = (float)(now - was->at) / (float)second;
				float most = 0.0f; bool jump = false; int fastest = 0;
				for (int k = 0; k < bones && !jump; k++) {
					const float dx = rec.p[k][0] - was->p[k][0], dy = rec.p[k][1] - was->p[k][1], dz = rec.p[k][2] - was->p[k][2], dd = sqrtf(dx * dx + dy * dy + dz * dz);
					if (dd > 3.0f) jump = true; else if (dd > most) { most = dd; fastest = k; }
				}
				moved = !jump && most > g_moverSpeed * dt;
				if (g_smTune[5] > 1.5f && dt > 0.0f) {                    // research ([shadow] log = 2): the four fastest draws
					const float v = most / dt;
					for (int s = 0; s < 4; s++) if (v > fast[s].v) {
						for (int t = 3; t > s; t--) fast[t] = fast[t - 1];
						fast[s].v = v; fast[s].bones = bones; fast[s].jump = jump; memcpy(fast[s].at, rec.p[fastest], sizeof fast[s].at);
						break;
					}
				}
			}
		}
		rec.run = moved ? rec.run + 1 : 0;
		if (rec.run >= 3) rec.lastMoved = now;
		if (set.now.size() < 64) set.now.push_back(rec);
		if (rec.lastMoved && now - rec.lastMoved < second) { c.take = true; g_smTaken++; g_smMovers++; }
	}
	if (g_smTune[5] > 1.5f && g_frame % 300 == 0)
		for (int s = 0; s < 4 && fast[s].v > 0.0f; s++)
			Log("shadows:   frame %ld, the %d. fastest draw of models: %.2f yards a second, %d bones, the fastest at %.1f %.1f %.1f%s",
				g_frame, s + 1, fast[s].v, fast[s].bones, fast[s].at[0], fast[s].at[1], fast[s].at[2], fast[s].jump ? " (jumped)" : "");
}
// Marks the casters that are units' (take), and those that move by themselves (ShadowMovers). `back`: view space into places relative to the camera.
static void ShadowPick(const D3DMATRIX& back, bool unitsOnly) {
	g_smTaken = 0; g_smUnitsNear = 0; g_smNearest = -1.0f;
	if (!unitsOnly) { for (int i = 0; i < g_casterCount; i++) g_casters[i].take = true; g_smTaken = g_casterCount; return; }
	for (int i = 0; i < g_casterCount; i++) g_casters[i].take = false;
	if (!UnitsRead()) return;
	static UnitAt nearby[256];
	const float reach = g_smTune[0] * 1.5f + 100.0f;
	int n = 0;
	for (int i = 0; i < g_unitCount; i++) {
		float dx = g_units[i].p[0] - g_fr.cam[0], dy = g_units[i].p[1] - g_fr.cam[1], dz = g_units[i].p[2] - g_fr.cam[2];
		float dd = dx * dx + dy * dy + dz * dz;
		if (g_smNearest < 0.0f || dd < g_smNearest) g_smNearest = dd;
		if (dd < reach * reach && n < 256) nearby[n++] = g_units[i];
	}
	if (g_smNearest >= 0.0f) g_smNearest = sqrtf(g_smNearest);
	g_smUnitsNear = n;
	if (g_smModels.size() > 4096) g_smModels.clear();
	const float NEAR_BY = 5.0f, FAR_OFF = 15.0f;        // yards, times the unit's size
	for (int i = 0; i < g_casterCount; i++) {
		Caster& c = g_casters[i];
		c.unitAway = 1e9f;
		if (!c.vs || c.stride != 48) continue;
		const float (*b)[4] = &g_casterConsts[c.constAt + 2];
		float p[3];
		for (int j = 0; j < 3; j++) p[j] = b[0][3] * back.m[0][j] + b[1][3] * back.m[1][j] + b[2][3] * back.m[2][j] + back.m[3][j] + g_fr.cam[j];
		for (int u = 0; u < n; u++) {
			float dx = p[0] - nearby[u].p[0], dy = p[1] - nearby[u].p[1], dz = p[2] - nearby[u].p[2];
			float away = sqrtf(dx * dx + dy * dy + dz * dz) / nearby[u].size;
			if (away < c.unitAway) c.unitAway = away;
		}
		if (c.unitAway > FAR_OFF) g_smModels[c.vb].farFrame = g_frame + 1;
	}
	for (int i = 0; i < g_casterCount; i++) {
		Caster& c = g_casters[i];
		if (c.unitAway > NEAR_BY) continue;
		auto it = g_smModels.find(c.vb);
		if (it != g_smModels.end() && it->second.farFrame && g_frame + 1 - it->second.farFrame < 3000) continue;
		c.take = true; g_smTaken++;
	}
	ShadowMovers(back);
}

static bool ShadowInit(IDirect3DDevice9* d, UINT size) {
	if (g_smBroken) return false;
	if (!g_smPS) {
		size_t n = 0;
		DWORD* ps = (DWORD*)LoadFile("cmproxy_cast_ps.bin", &n);
		HRESULT hr = ps ? DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const DWORD*, IDirect3DPixelShader9**)>(DEV_CreatePixelShader)(d, ps, &g_smPS) : E_FAIL;
		free(ps);
		Log("shadows: the casting pixel shader %#lx", hr);
		if (FAILED(hr) || !g_smPS) { g_smBroken = true; return false; }
	}
	if (!g_smTex[SM_FAR] || size != g_smSize) {
		for (int k = 0; k < SM_MAPS; k++) {
			if (g_smDepth[k]) { g_smDepth[k]->Release(); g_smDepth[k] = nullptr; }
			if (g_smTex[k]) { g_smTex[k]->Release(); g_smTex[k] = nullptr; }
		}
		if (g_smColor) { g_smColor->Release(); g_smColor = nullptr; }
		HRESULT h1 = S_OK, h2 = S_OK;
		for (int k = 0; k < SM_MAPS && SUCCEEDED(h1) && SUCCEEDED(h2); k++) {
			h1 = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, UINT, UINT, DWORD, D3DFORMAT, D3DPOOL, IDirect3DTexture9**, HANDLE*)>(DEV_CreateTexture)(
				d, size, size, 1, D3DUSAGE_DEPTHSTENCIL, FOURCC_INTZ, D3DPOOL_DEFAULT, &g_smTex[k], nullptr);
			h2 = SUCCEEDED(h1) && g_smTex[k] ? g_smTex[k]->GetSurfaceLevel(0, &g_smDepth[k]) : E_FAIL;
		}
		// a target without memory where the driver has one ("NULL"), else the smallest real one
		HRESULT h3 = d->CreateRenderTarget(size, size, (D3DFORMAT)MAKEFOURCC('N', 'U', 'L', 'L'), D3DMULTISAMPLE_NONE, 0, FALSE, &g_smColor, nullptr);
		bool empty = SUCCEEDED(h3) && g_smColor;
		if (!empty) h3 = d->CreateRenderTarget(size, size, D3DFMT_R5G6B5, D3DMULTISAMPLE_NONE, 0, FALSE, &g_smColor, nullptr);
		Log("shadows: the sun's two depth pictures %ux%u: %#lx, their surfaces %#lx, the target beside them %#lx (%s)", size, size, h1, h2, h3, empty ? "without memory" : "16 bits a pixel");
		if (FAILED(h1) || FAILED(h2) || FAILED(h3) || !g_smColor) { ShadowRelease(false); g_smBroken = true; return false; }
		g_smSize = size;
	}
	return true;
}

// The inverse of a matrix that turns, scales and moves (the client's view matrix).
static bool InvAffine(const D3DMATRIX& m, D3DMATRIX& out) {
	const float a = m._11, b = m._12, c = m._13, e = m._21, f = m._22, g = m._23, h = m._31, i = m._32, j = m._33;
	float det = a * (f * j - g * i) - b * (e * j - g * h) + c * (e * i - f * h);
	if (fabsf(det) < 1e-12f) return false;
	float r = 1.0f / det;
	memset(&out, 0, sizeof out);
	out._11 = (f * j - g * i) * r; out._12 = (c * i - b * j) * r; out._13 = (b * g - c * f) * r;
	out._21 = (g * h - e * j) * r; out._22 = (a * j - c * h) * r; out._23 = (c * e - a * g) * r;
	out._31 = (e * i - f * h) * r; out._32 = (b * h - a * i) * r; out._33 = (a * f - b * e) * r;
	out._41 = -(m._41 * out._11 + m._42 * out._21 + m._43 * out._31);
	out._42 = -(m._41 * out._12 + m._42 * out._22 + m._43 * out._32);
	out._43 = -(m._41 * out._13 + m._42 * out._23 + m._43 * out._33);
	out._44 = 1.0f;
	return true;
}

// Research ([shadow] dump = N; every new number gives one picture): the sun's far depth picture as a grey
// picture, cmshadow_<frame>.bmp beside the DLL - white where nothing throws a shadow, grey where something
// does (darker = nearer the sun). The picture hangs on where the camera stands, not on where it looks: taken
// from the same spot at several turns of the camera, the pictures have to be alike, and what differs is what
// throws its shadow or not by the way the camera looks (the owner after cm-295: parts of buildings).
static void ShadowDump(IDirect3DDevice9* d) {
	if (g_smDump == g_smDumpSeen) return;
	g_smDumpSeen = g_smDump;
	enum { EDGE = 1024 };
	IDirect3DSurface9* rt = nullptr; IDirect3DSurface9* sys = nullptr;
	if (FAILED(d->CreateRenderTarget(EDGE, EDGE, D3DFMT_X8R8G8B8, D3DMULTISAMPLE_NONE, 0, FALSE, &rt, nullptr)) || !rt
		|| FAILED(d->CreateOffscreenPlainSurface(EDGE, EDGE, D3DFMT_X8R8G8B8, D3DPOOL_SYSTEMMEM, &sys, nullptr)) || !sys) {
		Log("shadows: no room for a picture of the sun's depth picture");
		if (rt) rt->Release();
		return;
	}
	DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, DWORD, IDirect3DSurface9*)>(DEV_SetRenderTarget)(d, 0, rt);
	DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, IDirect3DSurface9*)>(DEV_SetDepthStencilSurface)(d, nullptr);
	D3DVIEWPORT9 vp = { 0, 0, EDGE, EDGE, 0.0f, 1.0f };
	DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const D3DVIEWPORT9*)>(DEV_SetViewport)(d, &vp);
	// the caller (ShadowRender) keeps and puts back the render states touched here, the shaders, stream 0 and texture 0
	O_SetRenderState(d, D3DRS_ZENABLE, FALSE); O_SetRenderState(d, D3DRS_ZWRITEENABLE, FALSE);
	O_SetRenderState(d, D3DRS_COLORWRITEENABLE, 0xF); O_SetRenderState(d, D3DRS_ALPHATESTENABLE, FALSE);
	O_SetVertexShader(d, nullptr); O_SetPixelShader(d, nullptr); O_SetFVF(d, D3DFVF_XYZRHW | D3DFVF_TEX1);
	O_SetTexture(d, 0, g_smTex[SM_FAR]);
	static const D3DTEXTURESTAGESTATETYPE STAGE[] = { D3DTSS_COLOROP, D3DTSS_COLORARG1, D3DTSS_ALPHAOP };
	static const D3DSAMPLERSTATETYPE SAMP[] = { D3DSAMP_MAGFILTER, D3DSAMP_MINFILTER, D3DSAMP_MIPFILTER, D3DSAMP_ADDRESSU, D3DSAMP_ADDRESSV };
	DWORD stageKept[3], sampKept[5], next = 0;
	for (int i = 0; i < 3; i++) d->GetTextureStageState(0, STAGE[i], &stageKept[i]);
	for (int i = 0; i < 5; i++) d->GetSamplerState(0, SAMP[i], &sampKept[i]);
	d->GetTextureStageState(1, D3DTSS_COLOROP, &next);
	d->SetTextureStageState(0, D3DTSS_COLOROP, D3DTOP_SELECTARG1); d->SetTextureStageState(0, D3DTSS_COLORARG1, D3DTA_TEXTURE);
	d->SetTextureStageState(0, D3DTSS_ALPHAOP, D3DTOP_DISABLE); d->SetTextureStageState(1, D3DTSS_COLOROP, D3DTOP_DISABLE);
	O_SetSamplerState(d, 0, D3DSAMP_MAGFILTER, D3DTEXF_POINT); O_SetSamplerState(d, 0, D3DSAMP_MINFILTER, D3DTEXF_POINT); O_SetSamplerState(d, 0, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
	O_SetSamplerState(d, 0, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP); O_SetSamplerState(d, 0, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
	const float e = (float)EDGE - 0.5f;
	const float quad[4][6] = { { -0.5f, -0.5f, 0.5f, 1.0f, 0.0f, 0.0f }, { e, -0.5f, 0.5f, 1.0f, 1.0f, 0.0f }, { -0.5f, e, 0.5f, 1.0f, 0.0f, 1.0f }, { e, e, 0.5f, 1.0f, 1.0f, 1.0f } };
	DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DPRIMITIVETYPE, UINT, const void*, UINT)>(DEV_DrawPrimitiveUP)(d, D3DPT_TRIANGLESTRIP, 2, quad, sizeof quad[0]);
	for (int i = 0; i < 3; i++) d->SetTextureStageState(0, STAGE[i], stageKept[i]);
	for (int i = 0; i < 5; i++) O_SetSamplerState(d, 0, SAMP[i], sampKept[i]);
	d->SetTextureStageState(1, D3DTSS_COLOROP, next);
	D3DLOCKED_RECT lr = {};
	long covered = 0;
	if (SUCCEEDED(d->GetRenderTargetData(rt, sys)) && SUCCEEDED(sys->LockRect(&lr, nullptr, D3DLOCK_READONLY)) && lr.pBits) {
		char path[MAX_PATH];
		snprintf(path, sizeof path, "%scmshadow_%06ld.bmp", g_dir, g_frame);
		FILE* f = fopen(path, "wb");
		if (f) {
			BITMAPFILEHEADER fh = {}; BITMAPINFOHEADER ih = {};
			fh.bfType = 0x4D42; fh.bfOffBits = sizeof fh + sizeof ih; fh.bfSize = fh.bfOffBits + EDGE * EDGE * 4;
			ih.biSize = sizeof ih; ih.biWidth = EDGE; ih.biHeight = -(LONG)EDGE; ih.biPlanes = 1; ih.biBitCount = 32; ih.biCompression = BI_RGB;
			fwrite(&fh, sizeof fh, 1, f); fwrite(&ih, sizeof ih, 1, f);
			for (UINT y = 0; y < EDGE; y++) {
				const DWORD* row = (const DWORD*)((const BYTE*)lr.pBits + y * lr.Pitch);
				for (UINT x = 0; x < EDGE; x++) if (((row[x] >> 16) & 255) < 250) covered++;
				fwrite(row, 4, EDGE, f);
			}
			fclose(f);
		}
		sys->UnlockRect();
		Log("shadows: the sun's far picture written as cmshadow_%06ld.bmp - %ld of %d points hold a caster; the camera at %.1f %.1f %.1f, %d casters drawn", g_frame, covered, EDGE * EDGE,
			g_fr.cam[0], g_fr.cam[1], g_fr.cam[2], g_casterCount);
	} else Log("shadows: the sun's far picture could not be read");
	sys->Release(); rt->Release();
}

// Draws this frame's casters from the sun's side. True: the pictures are there for the lookup.
static bool ShadowRender(IDirect3DDevice9* d) {
	if (!g_sm || !SkyRead()) return false;
	float up = ShadowLightUp(g_sky.clock, nullptr);                  // the sun, the moon or the floor under both
	if (up < 4.0f) return false;                                     // no light to speak of
	g_smWantFrame = g_frame;                                         // also with no caster in the picture: one may stand behind the camera
	if (g_casterFrame != g_frame || !g_casterCount) return false;
	UINT size = g_smTune[1] >= 8192.0f ? 8192 : g_smTune[1] >= 4096.0f ? 4096 : g_smTune[1] >= 2048.0f ? 2048 : 1024;
	if (!ShadowInit(d, size)) return false;
	const float DEEP = SM_DEEP;
	float ranges[SM_MAPS];
	ranges[SM_FAR] = g_smTune[0] < 20.0f ? 20.0f : g_smTune[0] > 1000.0f ? 1000.0f : g_smTune[0];
	ranges[SM_NEAR] = g_smTune[7] < 2.0f ? 0.0f : g_smTune[7] > ranges[SM_FAR] * 0.7f ? ranges[SM_FAR] * 0.7f : g_smTune[7];
	// The sun in steps of a twentieth of a degree, and each picture's middle on whole texels of a grid
	// that lies in the world: else every texel's edge would crawl with the clock and with every step.
	float e = floorf(up / 0.05f + 0.5f) * 0.05f * 0.01745329f;
	const float sun[3] = { cosf(e) * 0.70710678f, cosf(e) * 0.70710678f, sinf(e) };
	const float lx[3] = { 0.70710678f, -0.70710678f, 0.0f };                                      // level, across the sun's line
	const float ly[3] = { sun[1] * lx[2] - sun[2] * lx[1], sun[2] * lx[0] - sun[0] * lx[2], sun[0] * lx[1] - sun[1] * lx[0] };
	const float* cam = g_fr.cam;
	const float cx = cam[0] * lx[0] + cam[1] * lx[1] + cam[2] * lx[2], cy = cam[0] * ly[0] + cam[1] * ly[1] + cam[2] * ly[2];
	D3DMATRIX L[SM_MAPS], back;
	if (!InvAffine(g_fr.view, back)) return false;
	ShadowPick(back, g_smTune[11] < 1.5f);
	float vsRows[SM_MAPS][4][4];
	D3DMATRIX fromView[SM_MAPS];                                   // view space into each of the sun's pictures
	for (int k = 0; k < SM_MAPS; k++) {
		const float range = ranges[k] > 0.0f ? ranges[k] : 1.0f, texel = 2.0f * range / size;
		float fx = cx - floorf(cx / texel + 0.5f) * texel, fy = cy - floorf(cy / texel + 0.5f) * texel;
		memset(&L[k], 0, sizeof L[k]);
		L[k]._11 = lx[0] / range; L[k]._21 = lx[1] / range; L[k]._31 = lx[2] / range; L[k]._41 = fx / range;
		L[k]._12 = ly[0] / range; L[k]._22 = ly[1] / range; L[k]._32 = ly[2] / range; L[k]._42 = fy / range;
		L[k]._13 = -sun[0] / (2.0f * DEEP); L[k]._23 = -sun[1] / (2.0f * DEEP); L[k]._33 = -sun[2] / (2.0f * DEEP); L[k]._43 = 0.5f;
		L[k]._44 = 1.0f;
		for (int r = 0; r < 3; r++) { g_smLight[k][r][0] = L[k].m[0][r]; g_smLight[k][r][1] = L[k].m[1][r]; g_smLight[k][r][2] = L[k].m[2][r]; g_smLight[k][r][3] = L[k].m[3][r]; }
		g_smRange[k] = ranges[k];
		D3DMATRIX& m = fromView[k]; MatMul(back, L[k], m);
		for (int r = 0; r < 4; r++) { vsRows[k][r][0] = m.m[0][r]; vsRows[k][r][1] = m.m[1][r]; vsRows[k][r][2] = m.m[2][r]; vsRows[k][r][3] = m.m[3][r]; }
	}

	auto target = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, DWORD, IDirect3DSurface9*)>(DEV_SetRenderTarget);
	auto depth = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, IDirect3DSurface9*)>(DEV_SetDepthStencilSurface);
	auto viewport = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const D3DVIEWPORT9*)>(DEV_SetViewport);
	auto transform = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DTRANSFORMSTATETYPE, const D3DMATRIX*)>(DEV_SetTransform);
	auto draw = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DPRIMITIVETYPE, INT, UINT, UINT, UINT, UINT)>(DEV_DrawIndexedPrimitive);
	IDirect3DSurface9* rt = nullptr; IDirect3DSurface9* ds = nullptr;
	if (FAILED(d->GetRenderTarget(0, &rt)) || !rt) return false;
	d->GetDepthStencilSurface(&ds);
	D3DVIEWPORT9 vpKept = S.vp; d->GetViewport(&vpKept);
	static const D3DRENDERSTATETYPE STATES[] = { D3DRS_ZENABLE, D3DRS_ZWRITEENABLE, D3DRS_ZFUNC, D3DRS_ALPHABLENDENABLE, D3DRS_ALPHATESTENABLE, D3DRS_ALPHAREF, D3DRS_ALPHAFUNC,
		D3DRS_CULLMODE, D3DRS_COLORWRITEENABLE, D3DRS_FOGENABLE, D3DRS_LIGHTING, D3DRS_STENCILENABLE, D3DRS_SCISSORTESTENABLE, D3DRS_CLIPPLANEENABLE,
		D3DRS_DEPTHBIAS, D3DRS_SLOPESCALEDEPTHBIAS, D3DRS_FILLMODE, D3DRS_SRGBWRITEENABLE, D3DRS_MULTISAMPLEANTIALIAS };
	const float slope = 1.5f, flat = 0.00002f;
	const DWORD OURS[] = { TRUE, TRUE, D3DCMP_LESSEQUAL, FALSE, FALSE, 0, D3DCMP_GREATEREQUAL,
		D3DCULL_NONE, 0, FALSE, FALSE, FALSE, FALSE, 0,
		*(const DWORD*)&flat, *(const DWORD*)&slope, D3DFILL_SOLID, FALSE, FALSE };
	const int NSTATES = sizeof STATES / sizeof STATES[0];
	DWORD kept[sizeof STATES / sizeof STATES[0]];
	for (int i = 0; i < NSTATES; i++) {
		if (FAILED(d->GetRenderState(STATES[i], &kept[i]))) kept[i] = S.rs[STATES[i]];
		O_SetRenderState(d, STATES[i], OURS[i]);
	}
	DWORD coordKept = 0, flagsKept = 0;
	d->GetTextureStageState(0, D3DTSS_TEXCOORDINDEX, &coordKept); d->GetTextureStageState(0, D3DTSS_TEXTURETRANSFORMFLAGS, &flagsKept);
	d->SetTextureStageState(0, D3DTSS_TEXCOORDINDEX, 0); d->SetTextureStageState(0, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_DISABLE);
	target(d, 0, g_smColor);
	O_SetPixelShader(d, g_smPS);

	int drawn[SM_MAPS] = { 0, 0 }, shaded = 0, cut = 0;
	bool anyShader = false;
	for (int k = 0; k < SM_MAPS; k++) {
		depth(d, g_smDepth[k]);
		D3DVIEWPORT9 vp = { 0, 0, size, size, 0.0f, 1.0f };
		viewport(d, &vp);
		DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, DWORD, const D3DRECT*, DWORD, D3DCOLOR, float, DWORD)>(DEV_Clear)(d, 0, nullptr, D3DCLEAR_ZBUFFER, 0, 1.0f, 0);
		if (ranges[k] <= 0.0f) continue;
		const float reach = ranges[k] * 1.5f + (k == SM_NEAR ? 40.0f : 80.0f);
		int lastMatrix = -1; bool alphaOn = false, rowsSet = false;
		O_SetRenderState(d, D3DRS_ALPHATESTENABLE, FALSE);
		transform(d, D3DTS_PROJECTION, &fromView[k]);
		for (int i = 0; i < g_casterCount; i++) {
			const Caster& c = g_casters[i];
			// The near picture takes what stands within its reach BESIDE the light's line through the camera, however far
			// along that line. Until cm-337 it took what stood within that reach of the camera: a tall tree a hundred
			// yards toward a low sun was not in it, though its shadow fell right across it - so inside the near picture's
			// square that shadow was missing, and outside it the far picture had it. Where the square lies on the ground
			// goes with the camera's height: looking level it lies around the figure, looking straight down from high up
			// some forty yards off (the owner, 2026-10-12, Lakeshire at dusk: "a shadow goes on that is off in another
			// view of the camera - it is enough to look level and then straight down"; seen at Tarren Mill, run
			// cm337-tm-h: a third of the picture differed with the near picture on and off).
			// Test, [shadow] what + 32 (with 1 + 4): by the distance from the camera, as it was.
			if (!c.take || (k == SM_NEAR && !((int)g_smTune[10] & 32) ? c.aside > reach : c.away > reach)) continue;
			O_SetStreamSource(d, 0, c.vb, c.offset, c.stride);
			O_SetIndices(d, c.ib);
			if (c.decl) O_SetVertexDeclaration(d, c.decl); else O_SetFVF(d, c.fvf);
			O_SetVertexShader(d, c.vs);
			if (c.vs) {
				if (!rowsSet) { O_SetVSConst(d, 2, &vsRows[k][0][0], 4); rowsSet = true; }
				O_SetVSConst(d, 6, g_casterConsts[c.constAt], 2);
				O_SetVSConst(d, 31, g_casterConsts[c.constAt + 2], c.bones);
				anyShader = true; if (k == SM_FAR) shaded++;
			} else if (c.matrix != lastMatrix) {
				transform(d, D3DTS_WORLD, &g_casterMatrix[c.matrix][0]);
				transform(d, D3DTS_VIEW, &g_casterMatrix[c.matrix][1]);
				lastMatrix = c.matrix;
			}
			if (c.tex) {
				O_SetTexture(d, 0, c.tex);
				O_SetRenderState(d, D3DRS_ALPHAREF, c.alphaRef); O_SetRenderState(d, D3DRS_ALPHAFUNC, c.alphaFunc);
				if (!alphaOn) { O_SetRenderState(d, D3DRS_ALPHATESTENABLE, TRUE); alphaOn = true; }
				if (k == SM_FAR) cut++;
			} else if (alphaOn) { O_SetRenderState(d, D3DRS_ALPHATESTENABLE, FALSE); alphaOn = false; }
			draw(d, c.type, c.base, c.minIndex, c.verts, c.start, c.prims);
			drawn[k]++;
		}
	}

	ShadowDump(d);
	// back to what the client had
	target(d, 0, rt); depth(d, ds); viewport(d, &vpKept);
	rt->Release(); if (ds) ds->Release();
	for (int i = 0; i < NSTATES; i++) O_SetRenderState(d, STATES[i], kept[i]);
	d->SetTextureStageState(0, D3DTSS_TEXCOORDINDEX, coordKept); d->SetTextureStageState(0, D3DTSS_TEXTURETRANSFORMFLAGS, flagsKept);
	transform(d, D3DTS_WORLD, &S.world); transform(d, D3DTS_VIEW, &S.view); transform(d, D3DTS_PROJECTION, &S.proj);
	O_SetStreamSource(d, 0, S.vb0, S.offset0, S.stride0);
	O_SetIndices(d, S.ib);
	if (S.decl) O_SetVertexDeclaration(d, S.decl); else O_SetFVF(d, S.fvf);
	O_SetVertexShader(d, S.vs);
	O_SetPixelShader(d, S.ps);
	O_SetTexture(d, 0, S.tex[0]);
	if (anyShader) { O_SetVSConst(d, 2, g_vsConst[2], 6); O_SetVSConst(d, 31, g_vsConst[31], 225); }
	g_smDrawnFrame = g_frame;
	if (g_smTune[5] > 0.5f && g_smPasses % 600 == 1) {
		Log("shadows: the client's writes of bone constants so far - %ld begin at c31, %ld above it, %ld below and reach over it; the longest %ld registers", g_vsBoneCalls[0], g_vsBoneCalls[1], g_vsBoneCalls[2], g_vsBoneCalls[3]);
	}
	if (g_smTune[5] > 0.5f && g_burstLeft > 0)
		Log("shadows: frame %ld - %d casters, %d taken (%d models, %d with holes, %d copied (%d of them at a new place in the client's buffers), %d left out for buffers made for refilling; %d too far, %d left out), %d constants, %d matrix pairs; %d units in the client's list, %d within reach, the nearest %.1f yards from the camera",
			g_frame, g_casterCount, g_smTaken, shaded, cut, g_casterCopied, g_casterMoved, g_casterDynVB, g_casterFar, g_casterLost, g_casterConstCount, g_casterMatrixCount, g_unitCount, g_smUnitsNear, g_smNearest);
	if (g_smTune[5] > 0.5f && g_burstLeft > 0)
		for (int i = 0; i < g_casterCount; i++) {
			const Caster& c = g_casters[i];
			if (c.vs) continue;
			const D3DMATRIX& w = g_casterMatrix[c.matrix][0];
			Log("shadows:   frame %ld fixed-function caster: %u bytes a corner, %u corners, %u triangles, kind %d, from index %u, base %d, at %.1f %.1f %.1f, texture %p, away %.1f, buffers %p %p, fvf %#lx",
				g_frame, c.stride, c.verts, c.prims, (int)c.type, c.start, c.base, w._41, w._42, w._43, (void*)c.tex, c.away, (void*)c.vb, (void*)c.ib, c.fvf);
		}
	if (g_smTune[11] < 1.5f && (g_smPasses == 0 || (g_smTune[5] > 0.5f && g_smPasses % 600 == 0)))
		Log("shadows: units only in frame %ld - %d units in the client's list, %d within reach, the nearest %.1f yards from the camera; %d of %d model draws are theirs (%d of them things that move by themselves, %d draws watched for that)",
			g_frame, g_unitCount, g_smUnitsNear, g_smNearest, g_smTaken, g_casterCount, g_smMovers, (int)g_movers.size());
	int ownView = 0;
	for (int i = 0; i < g_casterMatrixCount; i++) if (memcmp(&g_casterMatrix[i][1], &g_fr.view, sizeof(D3DMATRIX)) != 0) ownView++;
	if (g_smPasses++ == 0 || (g_smTune[5] > 0.5f && g_smPasses % 600 == 0))
		Log("shadows: the sun's pictures drawn in frame %ld - %d casters noted (%d with the models' vertex shaders, %d with holes, %d copied, %d of these from buffers made for refilling; %d models from such buffers left out, %d too far off, %d left out), %d of them drawn into the far picture (%g yards around the camera) and %d into the near one (%g yards), the sun %.2f degrees up; %d of %d fixed-function matrix pairs have a view matrix other than the camera's",
			g_frame, g_casterCount, shaded, cut, g_casterCopied, g_casterRefilled, g_casterDynVB, g_casterFar, g_casterLost, drawn[SM_FAR], ranges[SM_FAR], drawn[SM_NEAR], ranges[SM_NEAR], e * 57.29578f, ownView, g_casterMatrixCount);
	return true;
}

// The game's own shadows in its terrain, baked into the map files. With [shadow] casters = 2
// buildings, trees and rocks throw the sun's shadows, and the baked ones would lie under them a
// second time, from another direction. The owner: the mod has to switch them, not the player with
// a console line.
// Where they are: in the alpha of each chunk's blend texture, and the client's eight terrain pixel
// shaders (terrain1..4, terrain1_s..4_s, ps_2_0) all darken by it in one instruction,
//     mad rX.w, rBlend.w, c0.x, c0.y        with def c0 = 0.3, 0.7, 1, 0   (lit 1, in shadow 0.7)
// So for every such shader the client makes, the proxy makes a copy in which that instruction reads
// c0.w and c0.z instead - times 0, plus 1: no shadow - and draws the terrain with the copy while
// everything throws the sun's shadows (see H_CreatePixelShader, H_DrawIndexedPrimitive).
// Not the client's own switch: its setting "mapShadows" (handler 0x688A70, bit 0x40 of the world
// flags at 0xC7B2A4) is asked when a chunk is LOADED (0x6AF6EF) and in the fixed-function path
// (0x6BF5A0) only; with pixel shaders it changes nothing for the chunks already there (run cm-259).
// The land as a caster ([shadow] landCasts) has to keep its shape. The client draws a block of land in two
// forms, the full one near the camera (145 corners) and a coarse one farther off (41), and which block gets
// which changes with every step and turn: with the coarse ones in the sun's pictures a hill's shadow jumped
// (runs cm-241, cm-242; counted again in run cm338-tm-m: 33 to 58 coarse blocks among the casters of a level
// view, none with the client's own switch off). That switch is the video option "Level of Detail", setting
// "lod": bit 4 of the world flags at 0xC7B2A4 (handler 0x688920), asked anew for every frame. The owner's
// rule: the mod switches a game setting itself. So the proxy takes the bit out while the land casts and puts
// it back when it stops; the setting's own value, and with it Config.wtf, stays what the player chose.
static int g_lodKnown;        // 1 = this exe keeps the switch where build 5875 does, -1 = it does not
static bool g_lodTaken;       // the proxy has taken the client's coarse land out, and it was on
static void LandLod() {
	const bool want = g_sm && !g_paused && !g_smBroken && g_smTune[11] > 1.5f && g_smTune[6] > 0.5f;
	if (!g_lodKnown) {
		if (!want) return;
		// or dword ptr [0C7B2A4h], 4 / and dword ptr [0C7B2A4h], 0FFFFFFFBh
		static const unsigned char ON[7] = { 0x83, 0x0D, 0xA4, 0xB2, 0xC7, 0x00, 0x04 }, OFF[7] = { 0x83, 0x25, 0xA4, 0xB2, 0xC7, 0x00, 0xFB };
		MEMORY_BASIC_INFORMATION code = {};
		const bool ok = HorizonVar() != nullptr && VirtualQuery((void*)0x68893C, &code, sizeof code) && code.State == MEM_COMMIT && !(code.Protect & (PAGE_NOACCESS | PAGE_GUARD))
			&& memcmp((void*)0x68893C, ON, sizeof ON) == 0 && memcmp((void*)0x688953, OFF, sizeof OFF) == 0;
		g_lodKnown = ok ? 1 : -1;
		Log("shadows: the client's switch for coarse land far off %s", ok ? "is where build 5875 keeps it" : "was not found (another exe): the land's shadows may jump where the client changes a block's form");
	}
	if (g_lodKnown < 0) return;
	DWORD* flags = (DWORD*)0xC7B2A4;
	if (want && (*flags & 4)) {
		*flags &= ~4u;
		if (!g_lodTaken) Log("shadows: the client's coarse land far off is switched off while the land throws shadows (frame %ld)", g_frame);
		g_lodTaken = true;
	} else if (!want && g_lodTaken) {
		*flags |= 4; g_lodTaken = false;
		Log("shadows: the client's coarse land far off is back (frame %ld)", g_frame);
	}
}
// [shadow] casters = 1 - the owner, 2026-10-14: "baked shadows for all static objects, and only NPCs and players
// throw shadows". Buildings, trees and rocks then keep the shadows the game bakes into its land; but it bakes
// them in only where its own setting "mapShadows" (video option, bit 0x40 of the world flags at 0xC7B2A4,
// handler 0x688A70) is on when a chunk is LOADED (0x6AF6EF). The owner's Config.wtf had it off. So the proxy
// sets the bit whenever it does not draw the static things' shadows itself (units only, or no sun shadows),
// from the login screen on, before the world's chunks load; and takes it back out when the mod is switched off
// or everything casts again (casters = 2: the proxy takes the baked shadows away there itself). The player's
// own setting and Config.wtf stay as they are. Chunks loaded in the meantime keep what they got until the
// client loads them anew (a switch in the game shows on new land, or after a teleport).
static int g_mapShKnown;     // 1 = this exe keeps the switch where build 5875 does, -1 = it does not
static bool g_mapShGiven;    // the proxy has switched the game's baked shadows on, and they were off
static void MapShadowsOn() {
	const bool ownStatic = g_sm && !g_smBroken && g_smTune[11] > 1.5f;      // the proxy draws the static things' shadows
	const bool want = !g_paused && !ownStatic;
	if (!g_mapShKnown) {
		if (!want) return;
		// or dword ptr [0C7B2A4h], 40h / and dword ptr [0C7B2A4h], 0FFFFFFBFh
		static const unsigned char ON[7] = { 0x83, 0x0D, 0xA4, 0xB2, 0xC7, 0x00, 0x40 }, OFF[7] = { 0x83, 0x25, 0xA4, 0xB2, 0xC7, 0x00, 0xBF };
		MEMORY_BASIC_INFORMATION code = {};
		const bool ok = VirtualQuery((void*)0x688A8C, &code, sizeof code) && code.State == MEM_COMMIT && !(code.Protect & (PAGE_NOACCESS | PAGE_GUARD))
			&& memcmp((void*)0x688A8C, ON, sizeof ON) == 0 && memcmp((void*)0x688AA3, OFF, sizeof OFF) == 0;
		g_mapShKnown = ok ? 1 : -1;
		Log("shadows: the game's switch for its baked shadows %s", ok ? "is where build 5875 keeps it" : "was not found (another exe): where the game has them off, static things throw no shadow");
	}
	if (g_mapShKnown < 0) return;
	DWORD* flags = (DWORD*)0xC7B2A4;
	if (want && !(*flags & 0x40)) {
		*flags |= 0x40;
		if (!g_mapShGiven) Log("shadows: the game's baked shadows are switched on - static things keep them, units alone throw the sun's (frame %ld)", g_frame);
		g_mapShGiven = true;
	} else if (!want && g_mapShGiven) {
		*flags &= ~0x40u; g_mapShGiven = false;
		Log("shadows: the game's baked shadows are back to the player's setting (frame %ld)", g_frame);
	}
}
static bool g_bakedOff;
static void BakedShadows() {
	const bool want = g_sm && !g_paused && g_smTune[11] > 1.5f && g_smTune[12] > 0.5f && g_frame - g_smDrawnFrame <= 2;
	if (want != g_bakedOff) Log("shadows: the shadows baked into the terrain are %s (frame %ld)", want ? "left out while everything throws the sun's shadows" : "back", g_frame);
	g_bakedOff = want;
}
// The copy of a terrain pixel shader without the baked shadow, or null: not such a shader.
static IDirect3DPixelShader9* BakedPlain(IDirect3DDevice9* d, const DWORD* code, size_t bytes) {
	const size_t n = bytes / 4;
	if (n < 8 || n > 400 || (code[0] & 0xFFFFFF00) != 0xFFFF0200) return nullptr;       // ps_2_x
	bool c0 = false; size_t at = 0; int found = 0;
	for (size_t i = 1; i < n; ) {
		const DWORD t = code[i];
		if (t == 0x0000FFFF) break;
		if ((t & 0xFFFF) == 0xFFFE) { i += 1 + ((t >> 16) & 0x7FFF); continue; }        // a comment
		const size_t len = (t >> 24) & 0xF;
		if (i + len >= n) break;
		if ((t & 0xFFFF) == 0x51 && len == 5 && (code[i + 1] & 0x7FF) == 0 && ((code[i + 1] >> 28) & 7) == 2) {   // def c0
			const float* f = (const float*)&code[i + 2];
			c0 = fabsf(f[0] - 0.3f) < 1e-4f && fabsf(f[1] - 0.7f) < 1e-4f && f[2] == 1.0f && f[3] == 0.0f;
		}
		if ((t & 0xFFFF) == 4 && len == 4) {                                             // mad
			const DWORD dst = code[i + 1], s1 = code[i + 3], s2 = code[i + 4];
			auto isC0 = [](DWORD p, DWORD swizzle) { return ((p >> 28) & 7) == 2 && (p & 0x7FF) == 0 && ((p >> 16) & 0xFF) == swizzle; };
			if (((dst >> 16) & 0xF) == 0x8 && isC0(s1, 0x00) && isC0(s2, 0x55)) { at = i; found++; }
		}
		i += 1 + len;
	}
	if (!c0 || found != 1) return nullptr;
	DWORD copy[400];
	memcpy(copy, code, n * 4);
	copy[at + 3] |= 0x00FF0000;                                    // c0.x -> c0.w: times 0
	copy[at + 4] = (copy[at + 4] & ~0x00FF0000u) | 0x00AA0000;     // c0.y -> c0.z: plus 1
	IDirect3DPixelShader9* plain = nullptr;
	if (FAILED(DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const DWORD*, IDirect3DPixelShader9**)>(DEV_CreatePixelShader)(d, copy, &plain))) return nullptr;
	return plain;
}

// The owner after cm-295: "and the baked shadows should take over from the distance at which the shadow map
// is no longer rendered". The sun's shadows fade out over the last eighth of the far picture's range (132 to
// 150 yards, shade_ps.hlsl); beyond it the land stood without any shadow. So the copy of a terrain shader
// no longer drops the baked shadow everywhere - it lets it come in over that same stretch, pixel by pixel:
//     dcl tT                                   the pixel's place seen from the camera, see below
//     def cN, 0, 0, 1 / (0.12 range), -0.88 / 0.12
//     dp3 rR.x, tT, tT / rsq rR.x, rR.x / rcp rR.x, rR.x          how far off the pixel is
//     mad_sat rR.x, rR.x, cN.z, cN.w                               0 up to 0.88 of the range, 1 from the range on
//     mad rX.w, rBlend.w, c0.x, c0.y                               the client's own line
//     lrp rX.w, rR.x, rX.w, c0.z                                   the baked shadow by that share, else 1
// with a register of each kind that the shader does not use. The terrain is drawn without a vertex shader,
// so the place comes from Direct3D itself: for the draw the texture coordinates of set T are made the
// position in camera space (D3DTSS_TCI_CAMERASPACEPOSITION, three numbers). The range is written into the
// copy; when [shadow] range changes, the copies are made anew from the client's own shaders.
// *texSet: the set of texture coordinates the draw has to switch. Null: not such a shader, or no register free.
static IDirect3DPixelShader9* BakedBeyond(IDirect3DDevice9* d, const DWORD* code, size_t bytes, float range, int* texSet) {
	const size_t n = bytes / 4;
	if (n < 8 || n > 400 || (code[0] & 0xFFFFFF00) != 0xFFFF0200 || !(range > 1.0f)) return nullptr;      // ps_2_x
	bool c0 = false; size_t at = 0; int found = 0;
	DWORD consts = 0, temps = 0, coords = 0;
	auto note = [&](DWORD p) {
		const DWORD kind = ((p >> 28) & 7) | ((p >> 8) & 0x18), number = p & 0x7FF;
		if (number > 31) return;
		if (kind == 2) consts |= 1u << number; else if (kind == 0) temps |= 1u << number; else if (kind == 3) coords |= 1u << number;
	};
	for (size_t i = 1; i < n; ) {
		const DWORD t = code[i];
		if (t == 0x0000FFFF) break;
		if ((t & 0xFFFF) == 0xFFFE) { i += 1 + ((t >> 16) & 0x7FFF); continue; }        // a comment
		const size_t len = (t >> 24) & 0xF;
		if (i + len >= n) break;
		const DWORD op = t & 0xFFFF;
		if (op == 0x51 && len == 5) {                                                    // def: a register, four numbers
			note(code[i + 1]);
			if ((code[i + 1] & 0x7FF) == 0 && ((code[i + 1] >> 28) & 7) == 2) {
				const float* f = (const float*)&code[i + 2];
				c0 = fabsf(f[0] - 0.3f) < 1e-4f && fabsf(f[1] - 0.7f) < 1e-4f && f[2] == 1.0f && f[3] == 0.0f;
			}
		} else if (op == 0x1F && len == 2) note(code[i + 2]);                            // dcl: what it is, then the register
		else {
			for (size_t k = 1; k <= len; k++) note(code[i + k]);
			if (op == 4 && len == 4) {                                                   // mad
				const DWORD dst = code[i + 1], s1 = code[i + 3], s2 = code[i + 4];
				auto isC0 = [](DWORD p, DWORD swizzle) { return ((p >> 28) & 7) == 2 && (p & 0x7FF) == 0 && ((p >> 16) & 0xFF) == swizzle; };
				if (((dst >> 16) & 0xF) == 0x8 && (((dst >> 28) & 7) | ((dst >> 8) & 0x18)) == 0 && isC0(s1, 0x00) && isC0(s2, 0x55)) { at = i; found++; }
			}
		}
		i += 1 + len;
	}
	if (!c0 || found != 1) return nullptr;
	int N = -1, R = -1, T = -1;
	for (int i = 1; i < 32 && N < 0; i++) if (!(consts & (1u << i))) N = i;
	for (int i = 0; i < 12 && R < 0; i++) if (!(temps & (1u << i))) R = i;
	for (int i = 7; i >= 0 && T < 0; i--) if (!(coords & (1u << i))) T = i;
	if (N < 0 || R < 0 || T < 0) return nullptr;
	DWORD out[440]; size_t o = 0;
	auto put = [&](DWORD v) { out[o++] = v; };
	auto putF = [&](float v) { memcpy(&out[o++], &v, 4); };
	put(code[0]);
	put(0x0200001F); put(0x80000000); put(0xB0070000 | T);                                            // dcl tT.xyz
	put(0x05000051); put(0xA00F0000 | N); putF(0.0f); putF(0.0f); putF(1.0f / (0.12f * range)); putF(-0.88f / 0.12f);   // def cN
	for (size_t i = 1; i < at; i++) put(code[i]);
	put(0x03000008); put(0x80010000 | R); put(0xB0E40000 | T); put(0xB0E40000 | T);                   // dp3 rR.x, tT, tT
	put(0x02000007); put(0x80010000 | R); put(0x80000000 | R);                                        // rsq rR.x, rR.x
	put(0x02000006); put(0x80010000 | R); put(0x80000000 | R);                                        // rcp rR.x, rR.x
	put(0x04000004); put(0x80110000 | R); put(0x80000000 | R); put(0xA0AA0000 | N); put(0xA0FF0000 | N);   // mad_sat rR.x, rR.x, cN.z, cN.w
	for (size_t i = at; i < at + 5; i++) put(code[i]);                                                // the client's mad
	put(0x04000012); put(code[at + 1]); put(0x80000000 | R); put(0x80FF0000 | (code[at + 1] & 0x7FF)); put(0xA0AA0000);   // lrp rX.w, rR.x, rX.w, c0.z
	for (size_t i = at + 5; i < n; i++) put(code[i]);
	IDirect3DPixelShader9* made = nullptr;
	if (FAILED(DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const DWORD*, IDirect3DPixelShader9**)>(DEV_CreatePixelShader)(d, out, &made)) || !made) return nullptr;
	*texSet = T;
	return made;
}
// The set of texture coordinates that carries the pixel's place for the terrain's copies (BakedBeyond): switched
// at the first terrain draw of a frame that needs it and put back at the frame's end - nothing else of the
// client draws with that set (the highest the terrain shader leaves free: 7).
static int g_bakedTex = -1;
static DWORD g_bakedKept[2];
static void BakedCoords(IDirect3DDevice9* d, int set) {
	if (set == g_bakedTex) return;
	if (g_bakedTex >= 0) {
		d->SetTextureStageState(g_bakedTex, D3DTSS_TEXCOORDINDEX, g_bakedKept[0]);
		d->SetTextureStageState(g_bakedTex, D3DTSS_TEXTURETRANSFORMFLAGS, g_bakedKept[1]);
	}
	g_bakedTex = set;
	if (set < 0) return;
	d->GetTextureStageState(set, D3DTSS_TEXCOORDINDEX, &g_bakedKept[0]);
	d->GetTextureStageState(set, D3DTSS_TEXTURETRANSFORMFLAGS, &g_bakedKept[1]);
	static const D3DMATRIX one = { 1, 0, 0, 0,  0, 1, 0, 0,  0, 0, 1, 0,  0, 0, 0, 1 };
	DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DTRANSFORMSTATETYPE, const D3DMATRIX*)>(DEV_SetTransform)(d, (D3DTRANSFORMSTATETYPE)(D3DTS_TEXTURE0 + set), &one);
	d->SetTextureStageState(set, D3DTSS_TEXCOORDINDEX, D3DTSS_TCI_CAMERASPACEPOSITION | set);
	d->SetTextureStageState(set, D3DTSS_TEXTURETRANSFORMFLAGS, D3DTTFF_COUNT3);
}
// The copy the terrain draw at hand is drawn with while everything throws the sun's shadows: the one with the
// baked shadows beyond the sun's pictures ([shadow] baked = 1), or the one without them at all (2, or where
// the first cannot be made).
static IDirect3DPixelShader9* BakedCopy(IDirect3DDevice9* d) {
	ShaderInfo* si = S.psInfo;
	if (!si || g_smTune[12] > 1.5f) return S.psPlain;
	const float range = g_smRange[SM_FAR] > 1.0f ? g_smRange[SM_FAR] : 150.0f;
	if (si->beyond && si->beyondRange != range) { si->beyond->Release(); si->beyond = nullptr; si->beyondFailed = false; }
	if (!si->beyond && !si->beyondFailed) {
		UINT bytes = 0;
		DWORD code[400];
		if (S.ps && SUCCEEDED(S.ps->GetFunction(nullptr, &bytes)) && bytes >= 32 && bytes <= sizeof code && SUCCEEDED(S.ps->GetFunction(code, &bytes)))
			si->beyond = BakedBeyond(d, code, bytes, range, &si->beyondTex);
		si->beyondRange = range; si->beyondFailed = !si->beyond;
		Log("shadows: terrain shader #%d - %s", si->serial, si->beyond ? "a copy made in which the baked shadows come in where the sun's pictures end" : "no copy with the baked shadows beyond the sun's pictures could be made: they are left out everywhere");
		if (si->beyond) Log("shadows:   for a range of %g yards, the pixel's place in texture coordinates %d", range, si->beyondTex);
	}
	if (!si->beyond) return S.psPlain;
	BakedCoords(d, si->beyondTex);
	return si->beyond;
}

// [shadow] around (2026-10-12, the owner: "take away 2, view cone in the client"). The proxy can only
// let throw a shadow what the client draws, and the client draws what stands in its view cone: a
// tree behind the camera threw no shadow into the picture, and shadows came and went at the
// picture's edge with every turn.
// How the client sorts out (build 5875): its camera set-up 0x680BC0 has 0x5C43B0 reckon the eight
// corners of the view cone from the view and projection matrices into 0xC7BCD8 (four near ones,
// then the four far ones in the same order), and everything hangs on these corners: the box
// around them at 0xC7CB5C that the terrain chunks are held against (0x6AFAD0), the six planes of
// the cone on the stack at 0xC7D308 (0x682910, 0x6865F0), and the cones through a part of the
// screen (0x682490, 0x682930). What lies behind the camera lands in the first of the 32 drawing
// slices (the five sorters cut a negative slice number to 0).
// So the proxy stands in for that one call and hands the client a cone that begins farther back.
// Which one: a thing shades the places behind it, seen from the sun, as far as its shadow is long.
// So what can shade the picture is what the picture sees, moved toward the sun by up to that
// length L - the view cone with its tip at the camera, and the same cone with its tip L toward
// the sun. The smallest cone of the same opening that holds both tips holds both cones; the proxy
// moves the client's cone back and aside to that tip and leaves its far end at the same depth.
// With the sun ahead of the camera nothing changes; with the sun behind it the tip stands L
// behind the camera. (A first try took in everything within 150 yards of the camera, whichever
// way: 2100 casters in every direction at the Crossroads in place of 280 to 1070, and 8 ms more a
// frame; run cm-264.)
// L is the shadow of a thing 60 yards tall (12 with units only), and [shadow] around at most.
// Who may get the proxy's cone, and who needs the client's own (each found by a run):
// - the box at 0xC7CB5C, reckoned right after the corners: the proxy's;
// - the first cone on the stack (0x682910 from 0x681070): the proxy's;
// - the cone for the whole screen with the camera out of doors (0x682490, called from 0x682FA0
//   with the rectangle 0 0 1 1): the proxy's;
// - a building's parts are held against a cone of their own, cut out of the corners by the part
//   of the screen the building is seen through (0x682930, from 0x6B3DD0 for every building in a
//   drawing slice, from 0x6B3B20 and 0x6B4579). For the whole screen: the proxy's - with the
//   client's own no building behind the camera threw a shadow (runs cm-268 to cm-274). For a
//   part of the screen, a door or a window: the client's own - with the proxy's corners the
//   inside of the inn at the Crossroads was gone, seen through its door, and the innkeeper with
//   it (run cm-267): the part is told in shares of the true picture;
// - 0x6809C0 takes the near corners' lowest height for the camera's own (which room of a
//   building, whether under water): the client's own.
// So the proxy's corners stand at 0xC7BCD8 only from the first call to the second (0x6809C0, the
// end of the camera set-up) and for the length of 0x682490; 0x682910 and 0x682930 are handed
// them. With the camera in a building (0xC7B748) the proxy keeps out of it altogether.
// What the client does with a thing behind the camera, as read: its sorters put it into the first
// drawing slice; its own hiding by the terrain's horizon (0x681B50, 0x686180) skips what is
// nearer than 2.8 and 50 yards of depth, so nothing in the picture gets hidden by it.
// It costs draws in the main picture: what stands toward the sun beside and behind the camera is
// drawn (and cut away by the graphics card), and the cone is a little wider all the way out. At
// the Crossroads with the light at 25 degrees behind the camera (the worst case): 14 ms a frame
// in place of 11 with everything casting (1150 casters in place of 635), within the noise with
// units only (run cm-278).
typedef void (__fastcall *ClientCorners)(const float* view, const float* proj, float* out);
typedef void (__cdecl *ClientNearLow)();
typedef void (__fastcall *ClientRectCone)(const float* rect);
typedef void (__fastcall *ClientWholeCone)(const float* corners);
typedef void (__fastcall *ClientPartCone)(const float* corners, const float* rect);
static float g_cullTheirs[24], g_cullOurs[24];   // the eight corners: as the client reckoned them, and the proxy's
static bool g_cullOpen;                          // the proxy has a cone of its own for this frame
static int g_cullHooked;                         // 1 = the seven calls lead here, -1 = not this exe
static bool CullKnown() { return g_cullHooked == 1; }
static long g_cullFrames;
static float g_cullBack, g_cullAside;            // this frame's cone: its tip so far behind the camera and beside its line of sight
// How long a shadow the client is to draw the casters for, in yards (0 = as the game does), and toward where.
static float CullAroundNow(float* sun) {
	if (!g_sm || g_smBroken || g_paused || g_frame - g_smWantFrame > 2) return 0.0f;
	const float most = g_smTune[13];
	if (most < 1.0f) return 0.0f;
	if (*(const void* const*)0xC7B748) return 0.0f;    // the camera stood in a building in the last frame (the client finds this frame's after the corners)
	const float clock = *(const float*)0xCE9B64;       // the client's clock: not SkyRead, which keeps a frame's values and would keep the last frame's camera
	if (!(clock >= 0.0f && clock <= 1.0f)) return 0.0f;
	const float up = ShadowLightUp(clock, nullptr);    // the shadows' light, as ShadowRender takes it
	if (up < 4.0f) return 0.0f;
	const float e = up * 0.01745329f;
	sun[0] = sun[1] = cosf(e) * 0.70710678f; sun[2] = sinf(e);
	// with units only 30 yards (12 until cm-342): a bird flies higher than a unit stands tall, and a figure's shadow
	// down a slope that falls away from the light is far longer than on level land (the owner, 2026-10-14: "what
	// looks good is the shadow stretched over slopes")
	const float tall = g_smTune[11] < 1.5f ? 30.0f : 60.0f, L = tall / sinf(e);
	return L > most ? most : L;
}
// The client's cone moved so that it holds the camera and the camera moved by `v` (a shadow's length toward
// the light): its tip goes back and aside, its far end stays at the same depth. False: the client's own
// cone holds both already.
static bool ConeToward(const float* theirs, const float* cam, const float* dir, const float* sun, float L, float* out, float* backOut, float* asideOut) {
	const float* nearC = theirs; const float* farC = theirs + 12;
	float Z = 0.0f;
	for (int i = 0; i < 4; i++) Z += 0.25f * ((farC[i * 3] - cam[0]) * dir[0] + (farC[i * 3 + 1] - cam[1]) * dir[1] + (farC[i * 3 + 2] - cam[2]) * dir[2]);
	// the far rectangle's two half sides, as vectors: corner 1 and corner 3 stand next to corner 0
	float u[2][3], W[2], t[2], v[2], a[2];
	for (int k = 0; k < 2; k++) {
		const int other = k == 0 ? 1 : 3;
		for (int j = 0; j < 3; j++) u[k][j] = 0.5f * (farC[other * 3 + j] - farC[j]);
		W[k] = sqrtf(u[k][0] * u[k][0] + u[k][1] * u[k][1] + u[k][2] * u[k][2]);
		if (!(W[k] > 1.0f) || !(Z > 10.0f)) return false;
		for (int j = 0; j < 3; j++) u[k][j] /= W[k];
		t[k] = W[k] / Z;                                       // the cone's opening that way
		v[k] = L * (sun[0] * u[k][0] + sun[1] * u[k][1] + sun[2] * u[k][2]);
	}
	const float vz = L * (sun[0] * dir[0] + sun[1] * dir[1] + sun[2] * dir[2]);
	// the tip stands (a[0], a[1], back) from the camera, against the line of sight: both the camera and the camera moved
	// by v have to lie in the cone from there
	float back = -vz > 0.0f ? -vz : 0.0f;
	for (int k = 0; k < 2; k++) { const float need = 0.5f * (fabsf(v[k]) / t[k] - vz); if (need > back) back = need; }
	if (back < 0.01f) return false;                            // the light ahead: the client's own cone holds it all
	for (int k = 0; k < 2; k++) {
		const float lo = fmaxf(-back * t[k], -v[k] - (back + vz) * t[k]), hi = fminf(back * t[k], -v[k] + (back + vz) * t[k]);
		a[k] = 0.5f * (lo + hi);
	}
	float move[3];
	for (int j = 0; j < 3; j++) move[j] = a[0] * u[0][j] + a[1] * u[1][j] + back * dir[j];
	const float wider = (Z + back) / Z;
	for (int i = 0; i < 4; i++) for (int j = 0; j < 3; j++) {
		out[i * 3 + j] = nearC[i * 3 + j] - move[j];
		out[12 + i * 3 + j] = cam[j] - move[j] + wider * (farC[i * 3 + j] - cam[j]);
	}
	*backOut = back; *asideOut = sqrtf(a[0] * a[0] + a[1] * a[1]);
	return true;
}
static void __fastcall CullCorners(const float* view, const float* proj, float* out) {
	((ClientCorners)0x5C43B0)(view, proj, out);
	g_cullOpen = false;
	float sun[3];
	const float L = CullAroundNow(sun);
	if (L <= 0.0f) return;
	const float* cam = (const float*)0xC7CF20;         // the camera and its line of sight, set just before
	const float* dir = (const float*)0xC7CFEC;
	const float* nearC = out; const float* farC = out + 12;
	for (int i = 0; i < 4; i++) {
		const float r[3] = { farC[i * 3] - cam[0], farC[i * 3 + 1] - cam[1], farC[i * 3 + 2] - cam[2] };
		const float z = r[0] * dir[0] + r[1] * dir[1] + r[2] * dir[2];
		// the near corner has to lie on the way to its far one: else the order is not the one known
		const float n[3] = { nearC[i * 3] - cam[0], nearC[i * 3 + 1] - cam[1], nearC[i * 3 + 2] - cam[2] };
		const float nz = n[0] * dir[0] + n[1] * dir[1] + n[2] * dir[2];
		float across = 0.0f;
		for (int j = 0; j < 3; j++) across += (n[j] - nz * dir[j]) * (r[j] - z * dir[j]);
		if (!(nz > 0.0f && nz < z && across > 0.0f)) {
			static bool said;
			if (!said) { said = true; Log("cull: the client's view cone is not laid out as known (corner %d: near depth %g, far depth %g) - [shadow] around does nothing", i, nz, z); }
			return;
		}
	}
	memcpy(g_cullTheirs, out, sizeof g_cullTheirs);
	float back = 0.0f, aside = 0.0f;
	if (!ConeToward(g_cullTheirs, cam, dir, sun, L, g_cullOurs, &back, &aside)) return;
	memcpy(out, g_cullOurs, sizeof g_cullOurs);
	g_cullOpen = true;
	g_cullBack = back; g_cullAside = aside;
	if (g_cullFrames++ == 0 || (g_smTune[5] > 0.5f && g_cullFrames % 600 == 0))
		Log("cull: the client's view cone begins %.0f yards behind the camera and %.0f beside its line of sight in frame %ld, for shadows up to %.0f yards long (the sun %.1f degrees up, %s)",
			back, aside, g_frame, L, asinf(sun[2]) * 57.29578f, g_smTune[11] < 1.5f ? "units only" : "everything casts");
}
static void __cdecl CullNearLow() {
	if (g_cullOpen) memcpy((void*)0xC7BCD8, g_cullTheirs, sizeof g_cullTheirs);    // the client's own from here on
	((ClientNearLow)0x6809C0)();
}
static void __fastcall CullRect(const float* rect) {
	// the whole screen, and the camera in no building (0xC7B748: the building it stands in)
	const bool whole = g_cullOpen && rect[0] == 0.0f && rect[1] == 0.0f && rect[2] == 1.0f && rect[3] == 1.0f && *(const void* const*)0xC7B748 == nullptr;
	if (whole) memcpy((void*)0xC7BCD8, g_cullOurs, sizeof g_cullOurs);
	((ClientRectCone)0x682490)(rect);
	if (whole) memcpy((void*)0xC7BCD8, g_cullTheirs, sizeof g_cullTheirs);
}
static void __fastcall CullWhole(const float* corners) {
	((ClientWholeCone)0x682910)(g_cullOpen && *(const void* const*)0xC7B748 == nullptr ? g_cullOurs : corners);
}
// A building's parts are held against a cone of their own, cut out of the corners by the part of the
// screen the building is seen through (0x682930): the whole screen for a building that stands in
// the open - then the proxy's cone holds - and a door's or window's part for what lies behind it.
static void __fastcall CullPart(const float* corners, const float* rect) {
	const bool whole = g_cullOpen && corners == (const float*)0xC7BCD8 && rect[0] == 0.0f && rect[1] == 0.0f && rect[2] == 1.0f && rect[3] == 1.0f
		&& *(const void* const*)0xC7B748 == nullptr;
	((ClientPartCone)0x682930)(whole ? g_cullOurs : corners, rect);
}
// Leads the client's seven calls here, once; the stand-ins look at the switch themselves from then on.
static void CullAround() {
	if (g_cullHooked || !g_sm || g_paused || g_smTune[13] < 1.0f) return;
	// push 0C7BCD8h / mov edx, 0C7D280h / mov ecx, 0C7D088h / mov [0C7BCCCh], eax / call 5C43B0h
	static const unsigned char CORNERS[25] = { 0x68, 0xD8, 0xBC, 0xC7, 0x00, 0xBA, 0x80, 0xD2, 0xC7, 0x00, 0xB9, 0x88, 0xD0, 0xC7, 0x00, 0xA3, 0xCC, 0xBC, 0xC7, 0x00, 0xE8, 0x6F, 0x35, 0xF4, 0xFF };
	// call 6821F0h / call 6809C0h
	static const unsigned char LOW[10] = { 0xE8, 0x8C, 0x11, 0x00, 0x00, 0xE8, 0x57, 0xF9, 0xFF, 0xFF };
	static const unsigned char HEAD1[16] = { 0x55, 0x8B, 0xEC, 0x81, 0xEC, 0xF8, 0x00, 0x00, 0x00, 0x56, 0x57, 0x8B, 0xF2, 0x8B, 0xF9, 0xE8 };
	static const unsigned char HEAD2[12] = { 0x55, 0x8B, 0xEC, 0x83, 0xEC, 0x2C, 0x8B, 0x0D, 0x24, 0xCF, 0xC7, 0x00 };
	// push ebx / push esi / call 682380h / mov ecx, edi / call 682490h
	static const unsigned char RECT[14] = { 0x53, 0x56, 0xE8, 0xB1, 0xF3, 0xFF, 0xFF, 0x8B, 0xCF, 0xE8, 0xBA, 0xF4, 0xFF, 0xFF };
	static const unsigned char HEAD3[16] = { 0x55, 0x8B, 0xEC, 0x81, 0xEC, 0x50, 0x01, 0x00, 0x00, 0x53, 0x56, 0x57, 0x8B, 0xF9, 0x8D, 0xB5 };
	// mov ecx, 0C7BCD8h / four times mov [...], ebx / call 682910h
	static const unsigned char WHOLE[34] = { 0xB9, 0xD8, 0xBC, 0xC7, 0x00, 0x89, 0x1D, 0xDC, 0xCF, 0xC7, 0x00, 0x89, 0x1D, 0xF8, 0xB6, 0xC7, 0x00, 0x89, 0x1D, 0x00, 0xB6, 0xC7, 0x00,
		0x89, 0x1D, 0x44, 0xB7, 0xC7, 0x00, 0xE8, 0x38, 0x18, 0x00, 0x00 };
	static const unsigned char HEAD4[12] = { 0x51, 0x8B, 0x0D, 0xE0, 0xCF, 0xC7, 0x00, 0x69, 0xC9, 0xFC, 0x00, 0x00 };
	enum : UINT_PTR { FROM = 0x680E28, TO = 0x682FD6 };
	MEMORY_BASIC_INFORMATION code = {};
	bool ok = HorizonVar() != nullptr
		&& VirtualQuery((void*)FROM, &code, sizeof code) && code.State == MEM_COMMIT && !(code.Protect & (PAGE_NOACCESS | PAGE_GUARD))
		&& memcmp((void*)0x680E28, CORNERS, sizeof CORNERS) == 0 && memcmp((void*)0x68105F, LOW, sizeof LOW) == 0 && memcmp((void*)0x682FC8, RECT, sizeof RECT) == 0
		&& memcmp((void*)0x6810B6, WHOLE, sizeof WHOLE) == 0 && memcmp((void*)0x682910, HEAD4, sizeof HEAD4) == 0
		&& memcmp((void*)0x5C43B0, HEAD1, sizeof HEAD1) == 0 && memcmp((void*)0x6809C0, HEAD2, sizeof HEAD2) == 0 && memcmp((void*)0x682490, HEAD3, sizeof HEAD3) == 0;
	DWORD old = 0;
	if (ok && !VirtualProtect((void*)FROM, TO - FROM, PAGE_EXECUTE_READWRITE, &old)) {
		Log("cull: the client's code cannot be written (error %lu)", GetLastError());
		ok = false;
	} else if (ok) {
		const INT32 toCorners = (INT32)((UINT_PTR)&CullCorners - 0x680E41), toLow = (INT32)((UINT_PTR)&CullNearLow - 0x681069), toRect = (INT32)((UINT_PTR)&CullRect - 0x682FD6);
		memcpy((void*)0x680E3D, &toCorners, 4);
		memcpy((void*)0x681065, &toLow, 4);
		memcpy((void*)0x682FD2, &toRect, 4);
		const INT32 toWhole = (INT32)((UINT_PTR)&CullWhole - 0x6810D8);
		memcpy((void*)0x6810D4, &toWhole, 4);
		VirtualProtect((void*)FROM, TO - FROM, old, &old);
		FlushInstructionCache(GetCurrentProcess(), (void*)FROM, TO - FROM);
		// mov ecx, 0C7BCD8h / call 682930h, three times
		static const UINT_PTR PART[3] = { 0x6B3C9F, 0x6B3EF1, 0x6B4618 };
		static const unsigned char PARTS[3][10] = { { 0xB9, 0xD8, 0xBC, 0xC7, 0x00, 0xE8, 0x87, 0xEC, 0xFC, 0xFF }, { 0xB9, 0xD8, 0xBC, 0xC7, 0x00, 0xE8, 0x35, 0xEA, 0xFC, 0xFF },
			{ 0xB9, 0xD8, 0xBC, 0xC7, 0x00, 0xE8, 0x0E, 0xE3, 0xFC, 0xFF } };
		static const unsigned char HEAD5[12] = { 0x55, 0x8B, 0xEC, 0x81, 0xEC, 0x5C, 0x01, 0x00, 0x00, 0x53, 0x56, 0x57 };
		bool parts = memcmp((void*)0x682930, HEAD5, sizeof HEAD5) == 0;
		for (int i = 0; parts && i < 3; i++) parts = memcmp((void*)PART[i], PARTS[i], 10) == 0;
		if (parts && VirtualProtect((void*)PART[0], PART[2] + 10 - PART[0], PAGE_EXECUTE_READWRITE, &old)) {
			for (int i = 0; i < 3; i++) { const INT32 to = (INT32)((UINT_PTR)&CullPart - (PART[i] + 10)); memcpy((void*)(PART[i] + 6), &to, 4); }
			VirtualProtect((void*)PART[0], PART[2] + 10 - PART[0], old, &old);
			FlushInstructionCache(GetCurrentProcess(), (void*)PART[0], PART[2] + 10 - PART[0]);
		} else Log("cull: the client's cones for its buildings were not found - buildings beside and behind the camera throw no shadow");
	}
	g_cullHooked = ok ? 1 : -1;
	Log("cull: the client's reckoning of its view cone %s", ok ? "is where build 5875 keeps it; seven of its calls lead through the proxy now" : "was not found (another exe): [shadow] around does nothing");
}

static IDirect3DPixelShader9* g_fogLowPS;       // fog_ps.hlsl: the fog blend's low fog
static bool g_fogLowBroken;
static long g_fogLowPasses;

// The haze's numbers for one frame (2026-10-19; out of AirPass, word for word, so that Comfy's volumetric light, drawn
// before the haze, reckons with the same ones - the fog session asked for one place and no second clock): the camera's
// place, the time since the last frame, the layer's base, the sun on the screen, the zone, the weather, the height over
// the ground, the densities, the look in rain and the zone fog in rain. Once a frame; AirPass reads them from g_an.
static struct AirFrame {
	long frame = -1000; bool ok;
	float dt; bool land;
	float sun[3], sunIn, sunUv[2], share;
	float nearGround, layerEff, thinEff, riseEff;
	float atmoLook[4], zoneFog[4];
	float through;                 // how much of the sun the clouds let through in rain (Comfy's parts read it)
} g_an;
static bool AirNumbers() {
	if (g_an.frame == g_frame) return g_an.ok;
	g_an.frame = g_frame; g_an.ok = false;
	// The camera's place: from the far terrain's world matrix where the horizon pass ran, else from
	// the client's day-and-night record (the same place: told once in the log).
	static long bySky, told;
	if (g_fr.farFrame != g_frame) {
		if (!SkyRead()) return false;
		memcpy(g_fr.cam, g_sky.cam, sizeof g_fr.cam);
		if (g_fr.farMaxZ <= g_fr.farMinZ) { g_fr.farProj = g_fr.proj; g_fr.farMinZ = 0.955f; g_fr.farMaxZ = 0.96f; }   // no horizon pass yet since the start
		if (bySky++ == 0) Log("air: first pass without the client's horizon pass in frame %ld (no far tile in sight) - the camera's place %g %g %g from the day-and-night record", g_frame, g_fr.cam[0], g_fr.cam[1], g_fr.cam[2]);
	} else if (!told && SkyRead()) {
		told = 1;
		Log("air: the camera's place by the far terrain %g %g %g, by the day-and-night record %g %g %g", g_fr.cam[0], g_fr.cam[1], g_fr.cam[2], g_sky.cam[0], g_sky.cam[1], g_sky.cam[2]);
	}

	// the base height of the haze: a fixed number of yards below the camera, following it slowly, so
	// that the haze lies in the low ground of whatever country the camera is in
	if (!g_qpcFreq.QuadPart) QueryPerformanceFrequency(&g_qpcFreq);
	LARGE_INTEGER now; QueryPerformanceCounter(&now);
	float dt = g_airBaseSet && g_qpcFreq.QuadPart ? (float)((now.QuadPart - g_airLast.QuadPart) / (double)g_qpcFreq.QuadPart) : 0.0f;
	g_airLast = now;
	// [air] follow: 0 = a fixed height in the world, 1 = so far below the camera, 2 = so far above the
	// ground as the picture shows it (measured once a second, see TopMeasure; until the first measure
	// as with 1), 3 = so far above the ground as the map's own heights around the camera say (see
	// LandMeasure; where the map has none, as with 2)
	static int fromGround;
	bool land = g_air && g_airTune[3] > 2.5f && LandMeasure();
	if (land) { g_topHeight = g_landLow; g_topSpread = g_landSpread; }
	int ground = land ? 2 : g_airTune[3] > 1.5f && g_topHas ? 1 : 0;
	// The layer's top over the low ground: a fixed lift, plus a share of the land's relief. Over flat
	// land that is a thin mist on the ground; in the mountains the valleys fill up and the heights
	// stand out (a layer ten yards thick is invisible from above).
	float want = ground ? g_topHeight + g_airTune[10] + g_airTune[12] * g_topSpread : g_fr.cam[2] - g_airTune[2];
	// The map's measure moves only as the camera does, and smoothly: it is followed in a few seconds.
	// The picture's jumps with every turn of the head and is followed slowly.
	float lag = land ? 4.0f : 15.0f;
	if (!g_airBaseSet || g_airTune[3] < 0.5f || ground != fromGround || fabsf(want - g_airBase) > 400.0f) { g_airBase = g_airTune[3] < 0.5f ? g_airTune[2] : want; g_airBaseSet = true; }
	else g_airBase += (want - g_airBase) * (dt > 1.0f ? 1.0f : dt) / lag;
	fromGround = ground;

	// The sun on the screen, for the rays: its direction turned into view space and projected. The
	// whole effect fades where it makes no sense: the sun behind the camera, far off the picture, or
	// well below the horizon.
	const D3DLIGHT9& L = g_fr.sun;
	float len = sqrtf(L.Direction.x * L.Direction.x + L.Direction.y * L.Direction.y + L.Direction.z * L.Direction.z);
	if (len < 1e-6f) len = 1.0f;
	float sun[3] = { -L.Direction.x / len, -L.Direction.y / len, -L.Direction.z / len };
	float sv[3];
	for (int j = 0; j < 3; j++) sv[j] = sun[0] * g_fr.view.m[0][j] + sun[1] * g_fr.view.m[1][j] + sun[2] * g_fr.view.m[2][j];
	bool sunSeen = g_fr.bodyFrame == g_frame;
	if (g_raysTune[5] > 0.5f) {
		// For testing ([rays] test = 1): the light does not come from the sun but from a fixed place on
		// the screen, whatever is there. Turning the camera puts one thing after the other in front of it.
		float nx = g_raysTune[6] * 2.0f - 1.0f, ny = 1.0f - g_raysTune[7] * 2.0f;
		float tv[3] = { nx / g_fr.proj._11, ny / g_fr.proj._22, 1.0f };
		float tl = sqrtf(tv[0] * tv[0] + tv[1] * tv[1] + 1.0f);
		for (int j = 0; j < 3; j++) sv[j] = tv[j] / tl;
		for (int i = 0; i < 3; i++) sun[i] = sv[0] * g_fr.view.m[i][0] + sv[1] * g_fr.view.m[i][1] + sv[2] * g_fr.view.m[i][2];
		sunSeen = true;
	} else if (sunSeen) {
		// where the sun really stands: its picture's direction in view space, and from that in the world
		for (int j = 0; j < 3; j++) sv[j] = g_fr.body[j];
		for (int i = 0; i < 3; i++) sun[i] = sv[0] * g_fr.view.m[i][0] + sv[1] * g_fr.view.m[i][1] + sv[2] * g_fr.view.m[i][2];
	}
	// Without its picture there is no telling where the sun stands (the client draws none while the
	// sun is below about five degrees, and the light's direction is not the sun's): then no rays and
	// no glow in the haze. Both come in over a second once the picture is there.
	static float sunIn;
	sunIn += (sunSeen ? 1.0f : -1.0f) * (dt > 0.2f ? 0.2f : dt);
	if (sunIn < 0.0f) sunIn = 0.0f; if (sunIn > 1.0f) sunIn = 1.0f;
	float sunUv[2] = { 0.5f, 0.5f }, share = 0.0f;
	if (sunSeen && sv[2] > 0.02f) {
		float nx = sv[0] * g_fr.proj._11 / sv[2], ny = sv[1] * g_fr.proj._22 / sv[2];
		sunUv[0] = nx * 0.5f + 0.5f; sunUv[1] = -ny * 0.5f + 0.5f;
		float off = fabsf(nx) > fabsf(ny) ? fabsf(nx) : fabsf(ny);
		share = 2.0f - off; if (share > 1.0f) share = 1.0f; if (share < 0.0f) share = 0.0f;           // gone at one screen width beyond the edge
		float below = (sun[2] + 0.12f) / 0.10f; if (below < 0.0f) below = 0.0f; if (below < 1.0f && g_raysTune[5] < 0.5f) share *= below;  // and when the sun is 7 degrees under
		float ahead = sv[2] * 5.0f; if (ahead < 1.0f) share *= ahead;
		share *= sunIn;
	}

	// The haze follows the zone ([air] zone = 1). The game's own fog says how clear a zone's air is
	// meant to be: in Durotar it ends at 417 yards, in Mulgore at 1333. The densities were set in
	// Durotar, where all land beyond 400 yards is fog-coloured anyway; laid as they are over Mulgore's
	// clear land they bleached it (cliffs at 300 to 600 yards turned grey, run cm-168). So both
	// densities go with 417 / the zone's fog end: the haze reaches the same share at the zone's own
	// fog end everywhere.
	g_airZone = 1.0f;
	if (g_airTune[16] > 0.5f && g_worldFogEnd > 50.0f) g_airZone = 417.0f / (g_worldFogEnd < 200.0f ? 200.0f : g_worldFogEnd > 3000.0f ? 3000.0f : g_worldFogEnd);
	// Under [fog] atmo the client's end is the render distance in every zone (the reach is 10): the zone's own fog end
	// comes from the light data instead, and atmoZone says how much it counts (see ReadSettings).
	if (g_atmo && g_atmoZone >= 0.0f && FogKnown()) {
		const float e = *(const float*)0xCE9C50;
		if (e > 50.0f) {
			g_zoneFogEnd = e;
			g_airZone = powf(417.0f / (e < 200.0f ? 200.0f : e > 3000.0f ? 3000.0f : e), g_atmoZone);
		}
	}
	// ... and the zone's weather: rain and sandstorm by their strength as the client has it (weather object +0x08, which
	// the client itself fades toward the server's; the server's light rain goes to 0.40, medium to 0.70, heavy above, so
	// the three stages run into one another), followed over a few seconds so that a weather that ends at once does not
	// cut the haze off. Snow leaves it as it is (the owner: "not in snow for now").
	{
		float rainWant = 0.0f, sandWant = 0.0f;
		if (g_atmo) if (const unsigned char* w = WeatherObject()) {
			float grade = *(const float*)(w + 0x08);
			grade = grade < 0.0f ? 0.0f : grade > 1.0f ? 1.0f : grade;
			if (*(void* const*)(w + 0x28)) rainWant = grade;
			else if (*(void* const*)(w + 0x30)) sandWant = grade;
		}
		const float pull = 1.0f - expf(-(dt > 1.0f ? 1.0f : dt) / 3.0f);
		g_airRain += (rainWant - g_airRain) * pull;
		g_airRainNow = rainWant;          // the client's own, unsmoothed (the zone fog comes and goes by it)
		g_airSand += (sandWant - g_airSand) * pull;
	}
	const float wetThick = 1.0f + (g_atmoRain - 1.0f) * g_airRain + (g_atmoSand - 1.0f) * g_airSand;
	// ... and with the camera's height over the ground under it ([fog] atmoAloft): near the ground the look of 2026-10-16,
	// high up cm-360's (thin air 0.0004 and ground haze 0.0006 by 417 / the client's fog end, no cap on land, no extra
	// light, the sky's colour at 5 degrees). The water session's flight over Baradin Bay and Ironforge (850 / 950 yards,
	// 20:27; runs dn-1b against cm360-ref) showed the new look milky from the air where cm-360 kept the land's gold and the
	// sea's glint. The first 30 yards over the ground count as ground (a tower, a hill under the camera).
	{
		float want = 1.0f;
		if (g_atmo && LandMeasure()) {
			const float over = g_fr.cam[2] - g_landUnder - 30.0f;
			want = over > 0.0f ? expf(-over / g_atmoAloft) : 1.0f;
		}
		const float pull = 1.0f - expf(-(dt > 1.0f ? 1.0f : dt));
		g_airLow += (want - g_airLow) * pull;
	}
	const float nearGround = g_atmo ? (g_testNearGround >= 0.0f ? (g_testNearGround > 1.0f ? 1.0f : g_testNearGround) : g_airLow) : 1.0f;
	const float zoneOld = g_worldFogEnd > 50.0f ? 417.0f / (g_worldFogEnd < 200.0f ? 200.0f : g_worldFogEnd > 3000.0f ? 3000.0f : g_worldFogEnd) : 1.0f;
	const float layerNew = g_airTune[0] * g_airZone, thinNew = g_airTune[13] > 0.0f ? g_airTune[13] * g_airZone : 0.0f;
	const float layerEff = (g_atmo ? 0.0006f * zoneOld + (layerNew - 0.0006f * zoneOld) * nearGround : layerNew) * wetThick;
	const float thinEff = (g_atmo ? 0.0004f * zoneOld + (thinNew - 0.0004f * zoneOld) * nearGround : thinNew) * wetThick;
	const float riseEff = g_atmo ? 0.08f + (g_airTune[15] - 0.08f) * nearGround : g_airTune[15];

	// c103 ([fog] atmo, 2026-10-16): x the most haze on land, y how much of the sky's colour the haze keeps, z the light it
	// brings against the light it takes, w how much of the zone's fog colour it takes (a sandstorm) (air_ps.hlsl,
	// air_haze.hlsli; without atmo 1, 1, 1, 0 = as before). Rain and sandstorm move the first three toward their own
	// values by their strength; under a closed sky the haze brings no more light than it takes.
	float most = g_atmoMost + (g_atmoRainMost - g_atmoMost) * g_airRain;
	most += (g_atmoSandMost - most) * g_airSand;
	const float wet = g_airRain > g_airSand ? g_airRain : g_airSand;
	const float sat = g_atmoSat + (g_atmoRainSat - g_atmoSat) * g_airRain, lift = g_atmoLift + (1.0f - g_atmoLift) * wet;
	// high up all three go to 1 (cm-360's look; see nearGround above)
	const float atmoLook[4] = { g_atmo ? 1.0f + (most - 1.0f) * nearGround : 1.0f, g_atmo ? 1.0f + (sat - 1.0f) * nearGround : 1.0f,
		g_atmo ? 1.0f + (lift - 1.0f) * nearGround : 1.0f, g_atmo ? g_atmoSandColour * g_airSand : 0.0f };
	// c105 ([fog] atmoFog): the zone's own fog in the haze, only in rain - x where it begins, y 1 / its stretch (yards of
	// view depth), z the most of it, w how much of the haze's sky colour it takes instead of the fog's. Its end goes with
	// the rain's strength as the haze follows it (g_airRain, the client's grade): [fog] atmoFogRainLight up to [sky]
	// rainFrom, atmoFogRainHeavy from rainFull, in between linearly; times atmoFogReach. Its start is the zone's share of
	// the end (0xCE9C54, as the game's fog). It comes up over the first tenth of the grade (a rain that begins or ends
	// does not switch it), and high up it goes with the rest of the look (nearGround). All zero: none - no rain.
	float zoneFog[4] = { 0.0f, 0.0f, 0.0f, 0.0f };
	// Whether it rains, followed over [fog] atmoFogFade seconds (the owner, 2026-10-17: "when I do a .wchange, the fog
	// always jumps quickly at the start and then back again, and only then does it lerp slowly". Run wchange2,
	// the server's way (SMSG_WEATHER's byte 0 = the client fades): the client's grade (+0x08) comes up by about 0.1 a
	// second, and the fog, full from a tenth of the grade on, was there within two seconds; then the storm's light data
	// (start share -0.5) blended in and a share under 0 switched it off; only then came the slow part.) Now it comes and
	// goes over seconds of its own, and a share under 0 counts as 0 - the fog begins at the camera.
	{
		static float on;
		// by the client's own value: smoothed, it held the fog some ten seconds after the rain had ended (run wchange3)
		const float want = g_atmo && g_atmoFog && g_airRainNow > 0.02f ? 1.0f : 0.0f;
		const float span = g_atmoFogFade > 0.1f ? g_atmoFogFade : 0.1f;
		on += (want - on) * (1.0f - expf(-(dt > 1.0f ? 1.0f : dt) * 3.0f / span));   // a twentieth left after span seconds
		g_zoneFogOn = on;
	}
	if (g_atmo && g_atmoFog && g_zoneFogOn > 0.001f && FogKnown()) {
		float share = *(const float*)0xCE9C54;
		share = share < 0.0f ? 0.0f : share > 0.95f ? 0.95f : share;
		float t = g_rainFull > g_rainFrom ? (g_airRain - g_rainFrom) / (g_rainFull - g_rainFrom) : (g_airRain >= g_rainFull ? 1.0f : 0.0f);
		t = t < 0.0f ? 0.0f : t > 1.0f ? 1.0f : t;
		const float end = (g_atmoFogRainLight + (g_atmoFogRainHeavy - g_atmoFogRainLight) * t) * g_atmoFogReach, start = end * share;
		const float there = g_zoneFogOn * g_zoneFogOn * (3.0f - 2.0f * g_zoneFogOn);
		zoneFog[0] = start; zoneFog[1] = 1.0f / (end - start > 1.0f ? end - start : 1.0f);
		zoneFog[2] = g_atmoFogMost * nearGround * there; zoneFog[3] = g_atmoFogSky;
	}

	// How much of the sun the clouds let through in rain, for Comfy's sun shadows and volumetric light (comfy_bridge.cpp):
	// the smoothstep CloudPass closes the sky by ([sky] rainFrom .. rainFull), followed as it follows it; rain alone, as
	// there. 1 clear, 0 closed. New with Comfy (2026-10-19); the haze itself does not read it.
	{
		static float shut;
		float shutWant = 0.0f;
		if (g_rainFull > g_rainFrom) if (const unsigned char* w = WeatherObject()) if (*(void* const*)(w + 0x28)) {
			float t = (*(const float*)(w + 0x08) - g_rainFrom) / (g_rainFull - g_rainFrom);
			t = t < 0.0f ? 0.0f : t > 1.0f ? 1.0f : t;
			shutWant = t * t * (3.0f - 2.0f * t);
		}
		shut += (shutWant - shut) * (1.0f - expf(-(dt > 1.0f ? 1.0f : dt) * 3.0f / (g_cloudChange > 0.1f ? g_cloudChange : 0.1f)));
		g_an.through = 1.0f - shut;
	}
	g_an.dt = dt; g_an.land = land;
	memcpy(g_an.sun, sun, sizeof g_an.sun); g_an.sunIn = sunIn; memcpy(g_an.sunUv, sunUv, sizeof g_an.sunUv); g_an.share = share;
	g_an.nearGround = nearGround; g_an.layerEff = layerEff; g_an.thinEff = thinEff; g_an.riseEff = riseEff;
	memcpy(g_an.atmoLook, atmoLook, sizeof g_an.atmoLook); memcpy(g_an.zoneFog, zoneFog, sizeof g_an.zoneFog);
	g_an.ok = true;
	return true;
}

static void AirPass(IDirect3DDevice9* d) {
	g_airDoneFrame = g_frame;
	if (g_impFogTest) return;                 // the impostors' fog self-test wants the fog share alone, no haze over it
	bool shadows = g_shadows && g_clouds && g_cloudFrame == g_frame && !g_shadowBroken && g_cloudNoise;
	bool shade = (g_ao || g_hills || (g_sm && !g_smBroken)) && !g_shadeBroken;
	bool lowFog = g_fogBlend && g_fogLow[0] > 0.0f && !g_fogLowBroken;
	bool front = g_cloudFront && g_clouds && g_cloudFrame == g_frame && g_cloudPlace && g_cloudFrontPS;
	if ((!g_air && !g_rays && !shadows && !shade && !lowFog && !front) || g_paused || g_fr.worldFrame != g_frame) return;
	// Indoors, with no sky and no horizon in the picture (a room without a view out, a cave of a
	// building, a dungeon): no haze, no rays, no sun - but the corners stay, or they would go out
	// the moment the door leaves the picture. Only with the kinds of light noted per pixel; without
	// them the pass stops there as it did until cm-319.
	const bool out = Outdoors();
	if (!out) {
		if (!g_stencilHas || !g_classes || !g_ao || !shade) return;
		shadows = false; lowFog = false; front = false;
	}
	// The camera's place and the frame's numbers (AirNumbers; done already where Comfy's volumetric light came first)
	if (!AirNumbers()) return;
	IDirect3DSurface9* rt = nullptr;
	if (FAILED(d->GetRenderTarget(0, &rt)) || !rt) return;
	D3DSURFACE_DESC desc; rt->GetDesc(&desc);
	if (!AirInit(d, desc.Width, desc.Height)) { rt->Release(); return; }
	// [shade] aoHalf: the corners (and hills) at half size; the sun's shadows of the proxy's own map keep the picture's size
	const bool aoHalf = g_aoHalf && !g_sm;
	if (shade && !ShadeInit(d, aoHalf ? (desc.Width + 1) / 2 : desc.Width, aoHalf ? (desc.Height + 1) / 2 : desc.Height, aoHalf)) shade = false;
	if (shade && g_hills) HillHeights();
	bool sunMap = shade && out && ShadowRender(d);
	if (shade && !g_ao && !g_hills && !sunMap) shade = false;
	if (lowFog && !g_fogLowPS) {
		size_t n = 0;
		DWORD* ps = (DWORD*)LoadFile("cmproxy_fog_ps.bin", &n);
		HRESULT hr = ps ? DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const DWORD*, IDirect3DPixelShader9**)>(DEV_CreatePixelShader)(d, ps, &g_fogLowPS) : E_FAIL;
		free(ps);
		Log("fog: the low fog's pixel shader %#lx", hr);
		if (FAILED(hr) || !g_fogLowPS) { g_fogLowBroken = true; lowFog = false; }
	}
	if (shadows && !g_shadowPS) {
		size_t n = 0;
		DWORD* ps = (DWORD*)LoadFile("cmproxy_shadow_ps.bin", &n);
		HRESULT hr = ps ? DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const DWORD*, IDirect3DPixelShader9**)>(DEV_CreatePixelShader)(d, ps, &g_shadowPS) : E_FAIL;
		free(ps);
		Log("clouds: the shadows' pixel shader %#lx", hr);
		if (FAILED(hr) || !g_shadowPS) { g_shadowBroken = true; shadows = false; }
	}

	// the frame's numbers (AirNumbers): the time since the last frame, the layer's base, the sun on the screen
	const float dt = g_an.dt;
	const bool land = g_an.land;
	const D3DLIGHT9& L = g_fr.sun;
	const float* sun = g_an.sun;
	const float sunIn = g_an.sunIn, share = g_an.share;
	const float* sunUv = g_an.sunUv;
	bool rays = out && g_rays && share > 0.003f && RaysInit(d, desc.Width, desc.Height);

	// the depth of the finished world - unless Comfy's part took the same copy a moment ago (ComfyWorldEnd; nothing between
	// writes depth: Comfy's passes draw with z writes off, its shadow maps into depth pictures of their own)
	if (g_airDepthFrame != g_frame) {
		DWORD pointSize = 0; d->GetRenderState(D3DRS_POINTSIZE, &pointSize);
		O_SetTexture(d, 0, g_airDepth);
		O_SetRenderState(d, D3DRS_POINTSIZE, RESZ_CODE);
		O_SetRenderState(d, D3DRS_POINTSIZE, pointSize);
		O_SetTexture(d, 0, S.tex[0]);
	}

	// everything this pass sets is read first and put back after
	static const D3DRENDERSTATETYPE STATES[] = { D3DRS_ZENABLE, D3DRS_ZWRITEENABLE, D3DRS_ALPHABLENDENABLE, D3DRS_SRCBLEND, D3DRS_DESTBLEND, D3DRS_BLENDOP,
		D3DRS_ALPHATESTENABLE, D3DRS_FOGENABLE, D3DRS_CULLMODE, D3DRS_COLORWRITEENABLE, D3DRS_STENCILENABLE, D3DRS_SCISSORTESTENABLE,
		D3DRS_SEPARATEALPHABLENDENABLE, D3DRS_SRGBWRITEENABLE, D3DRS_FILLMODE };
	static const DWORD OURS[] = { FALSE, FALSE, FALSE, D3DBLEND_SRCALPHA, D3DBLEND_INVSRCALPHA, D3DBLENDOP_ADD,
		FALSE, FALSE, D3DCULL_NONE, D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN | D3DCOLORWRITEENABLE_BLUE, FALSE, FALSE,
		FALSE, FALSE, D3DFILL_SOLID };
	const int NSTATES = sizeof STATES / sizeof STATES[0];
	DWORD kept[sizeof STATES / sizeof STATES[0]];
	for (int i = 0; i < NSTATES; i++) {
		if (FAILED(d->GetRenderState(STATES[i], &kept[i]))) kept[i] = S.rs[STATES[i]];
		O_SetRenderState(d, STATES[i], OURS[i]);
	}
	D3DVIEWPORT9 vpKept = S.vp, vp = { 0, 0, desc.Width, desc.Height, 0.0f, 1.0f };
	d->GetViewport(&vpKept);
	float vsKept[2][4];
	if (FAILED(d->GetVertexShaderConstantF(VS_BORROWED_FROM, &vsKept[0][0], 2))) memset(vsKept, 0, sizeof vsKept);

	O_SetTexture(d, 12, g_airDepth);
	O_SetTexture(d, 13, g_airWaterFrame == g_frame ? g_airWater : g_airDepth);
	for (DWORD s = 12; s <= 14; s++) {
		O_SetSamplerState(d, s, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP); O_SetSamplerState(d, s, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
		O_SetSamplerState(d, s, D3DSAMP_MAGFILTER, s == 14 ? D3DTEXF_LINEAR : D3DTEXF_POINT); O_SetSamplerState(d, s, D3DSAMP_MINFILTER, s == 14 ? D3DTEXF_LINEAR : D3DTEXF_POINT);
		O_SetSamplerState(d, s, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
	}
	float farRange = g_fr.farMaxZ - g_fr.farMinZ; if (farRange < 1e-6f) farRange = 0.005f;
	float height = g_airTune[1] > 1.0f ? g_airTune[1] : 1.0f;
	float v[2][4] = { { 1.0f / desc.Width, 1.0f / desc.Height, 0, 0 }, { g_fr.proj._11, g_fr.proj._22, 0, 0 } };
	float keep = g_raysTune[2] < 0.5f ? 0.5f : g_raysTune[2] > 1.0f ? 1.0f : g_raysTune[2];
	// the zone, the weather, the height over the ground and the densities (AirNumbers)
	const float layerEff = g_an.layerEff, thinEff = g_an.thinEff, riseEff = g_an.riseEff;
	// The far haze's colour ([air] tint) is the sky's a little above the horizon. [air] skyFrom = 1:
	// out of the table of the sky's own colours (see DomeLut), the same from wherever one looks.
	// 0, or where the light's data cannot be read: out of this frame's picture of the sky, as until
	// 2026-10-11 - with the proxy's clouds in that picture every cloud near the horizon drew a band
	// of its colour down over the land under it, and looking down, with the horizon out of the
	// picture, the haze fell back to the fog's colour (the owner saw both).
	bool skyTable = g_air && g_airTune[14] > 0.0f && g_airTune[17] > 0.5f && DomeLut(d);
	bool skyThere = skyTable || (g_skyTex && g_skyFrame == g_frame && g_airTune[14] > 0.0f);
	if (skyThere) {
		O_SetTexture(d, 15, skyTable ? g_domeLut : g_skyTex);
		O_SetSamplerState(d, 15, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP); O_SetSamplerState(d, 15, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
		O_SetSamplerState(d, 15, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR); O_SetSamplerState(d, 15, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
		O_SetSamplerState(d, 15, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
	}
	float p[16][4] = {
		{ g_fr.proj._33, g_fr.proj._43, 0.94f, g_clip > 100.0f ? 0.4f * g_clip : 400.0f },                     // c60
		{ g_fr.farProj._33, g_fr.farProj._43, g_fr.farMinZ, 1.0f / farRange },                                // c61
		{ g_fr.view._11, g_fr.view._12, g_fr.view._13, 0 },                                                   // c62..c64
		{ g_fr.view._21, g_fr.view._22, g_fr.view._23, 0 },
		{ g_fr.view._31, g_fr.view._32, g_fr.view._33, 0 },
		// c65; w: the most haze and low fog the far terrain gets where its colour comes from the map (cm-347).
		// Both sum up along the line of sight and are full a few thousand yards out (the low fog doubles its
		// height every 400 yards): the far land was the atmosphere's colour alone, a map or not (runs fa0 to fb2,
		// Durotar: no difference at all). [far] mapKeep of its colour stays; 1 = no such limit.
		{ g_fr.cam[0], g_fr.cam[1], g_fr.cam[2], g_farMapFrame >= g_frame - 1 ? FarMapCap() : 1.0f },
		{ sun[0], sun[1], sun[2], g_airTune[4] * sunIn },                                                     // c66
		{ L.Diffuse.r, L.Diffuse.g, L.Diffuse.b, 0 },                                                         // c67
		{ ((g_fr.fog >> 16) & 255) / 255.0f, ((g_fr.fog >> 8) & 255) / 255.0f, (g_fr.fog & 255) / 255.0f, g_airTune[6] },  // c68
		{ layerEff, 1.0f / height, g_airBase, g_airTune[5] },                                                 // c69
		{ g_airTune[7], g_airTune[8], g_airTune[9], g_airTune[11] > 0.5f ? 1.0f : 0.0f },                     // c70
		{ g_raysTune[8] > 0.1f ? g_raysTune[8] : 0.1f, g_raysTune[9] > 0.0f ? g_raysTune[9] : 0.0f, g_clip, 1.0f / (g_farTune[21] > 1.0f ? g_farTune[21] : 1.0f) },   // c71; zw: the render distance and 1 / [far] mapFade (the far terrain's cap comes in behind it)
		{ sunUv[0], sunUv[1], g_raysTune[1], keep },                                                          // c72
		{ g_raysTune[0], g_raysTune[3] > 1.0f ? g_raysTune[3] : 1.0f, share, g_raysTune[4] },                 // c73
		{ thinEff, g_airTune[14] > 1.0f ? 1.0f : g_airTune[14], riseEff, skyTable ? 2.0f : skyThere ? 1.0f : 0.0f },   // c74
		{ g_fr.proj._11, g_fr.proj._22, 0, 0 },                                                              // c75
	};
	O_SetPSConst(d, 60, &p[0][0], 16);
	// c102: the dome painted the sea below the horizon in this frame - those pixels are sea, not sky (air_ps.hlsl)
	const float seaUnder[4] = { g_domeSeaFrame == g_frame ? 1.0f : 0.0f, 0.0f, 0.0f, 0.0f };
	O_SetPSConst(d, 102, seaUnder, 1);
	// c103 ([fog] atmo): the look in rain and sandstorm, and high up (AirNumbers)
	O_SetPSConst(d, 103, g_an.atmoLook, 1);
	// c105 ([fog] atmoFog): the zone's own fog in the haze, only in rain (AirNumbers)
	const float* zoneFog = g_an.zoneFog;
	O_SetPSConst(d, 105, zoneFog, 1);
	// [log] airZone: the zone fog's numbers as they go to the shader (research 2026-10-17, the owner: after .wchange the
	// fog jumps at first, back again, and only then fades)
	if (g_logAirZone > 0 && (g_frame % g_logAirZone) == 0)
		Log("zone fog: frame %ld - rain %.3f (on %.3f), start %.0f, end %.0f, most %.3f; the light data's end %.0f and start share %.3f, fog colour %06lx",
			g_frame, g_airRain, g_zoneFogOn, zoneFog[0], zoneFog[1] > 0.0f ? zoneFog[0] + 1.0f / zoneFog[1] : 0.0f, zoneFog[2],
			FogKnown() ? *(const float*)0xCE9C50 : 0.0f, FogKnown() ? *(const float*)0xCE9C54 : 0.0f, (unsigned long)(g_fr.fog & 0xFFFFFF));
	if (skyTable) {
		// the sun's light in the sky as the dome's picture has it (dome_ps.hlsl), none where the game paints the dome itself
		float q[2][4] = {
			{ g_sky.sun[0], g_sky.sun[1], g_sky.sun[2], g_dome && !g_domeBroken ? g_domeTune[0] : 0.0f },         // c86
			{ g_sky.halo[0], g_sky.halo[1], g_sky.halo[2], g_dome && !g_domeBroken ? g_domeTune[1] : 0.0f },      // c87
		};
		O_SetPSConst(d, 86, &q[0][0], 2);
		float soft[4] = { 0, 0, 0, 0 };             // c107: [sky] domeSoft, domeTop, as the dome adds the sun's light
		DomeSoftConst(soft);
		O_SetPSConst(d, 107, soft, 1);
	}
	O_SetVertexShader(d, g_airVS);
	DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, IDirect3DVertexDeclaration9*)>(DEV_SetVertexDeclaration)(d, g_airDecl);

	if (out && g_air && g_airTune[3] > 1.5f && !land && g_frame - g_topFrame >= 60) TopMeasure(d, rt);
	if (rays) {
		// mask and blur at quarter size, each into a picture of its own; the client's depth buffer is
		// multisampled and cannot stand behind them
		IDirect3DSurface9* ds = nullptr; d->GetDepthStencilSurface(&ds);
		DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, IDirect3DSurface9*)>(DEV_SetDepthStencilSurface)(d, nullptr);
		float vq[2][4] = { { 1.0f / (desc.Width / 4 > 1 ? desc.Width / 4 : 1), 1.0f / (desc.Height / 4 > 1 ? desc.Height / 4 : 1), 0, 0 }, { g_fr.proj._11, g_fr.proj._22, 0, 0 } };
		O_SetVSConst(d, VS_BORROWED_FROM, &vq[0][0], 2);
		for (int i = 0; i < 2; i++) {
			IDirect3DSurface9* to = nullptr;
			if (FAILED(g_raysTex[i]->GetSurfaceLevel(0, &to)) || !to) continue;
			DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, DWORD, IDirect3DSurface9*)>(DEV_SetRenderTarget)(d, 0, to);   // brings its own full viewport
			to->Release();
			if (i == 1) O_SetTexture(d, 14, g_raysTex[0]);
			O_SetPixelShader(d, g_raysPS[i]);
			AirDraw(d);
		}
		DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, DWORD, IDirect3DSurface9*)>(DEV_SetRenderTarget)(d, 0, rt);
		DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, IDirect3DSurface9*)>(DEV_SetDepthStencilSurface)(d, ds);
		if (ds) ds->Release();
		O_SetTexture(d, 14, g_raysTex[1]);
	}
	rt->Release();
	DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const D3DVIEWPORT9*)>(DEV_SetViewport)(d, &vp);
	O_SetVSConst(d, VS_BORROWED_FROM, &v[0][0], 2);

	// The kinds of light per pixel are in the stencil part of the depth buffer that stands behind this target.
	bool classes = false;
	{
		static long said;
		IDirect3DSurface9* zs = nullptr; D3DSURFACE_DESC zd = {};
		const bool haveZs = SUCCEEDED(d->GetDepthStencilSurface(&zs)) && zs;
		if (haveZs) zs->GetDesc(&zd);
		if (g_stencilHas && g_classes && g_classFrame == g_frame && haveZs)
			classes = zd.Format == D3DFMT_D24S8 && zd.Width == desc.Width && zd.Height == desc.Height && zd.MultiSampleType == desc.MultiSampleType;
		if (!classes && g_classes && said++ < 3)
			Log("kinds: not laid in frame %ld - stencil %d, kinds marked in frame %ld, depth buffer %p fmt %d %ux%u ms %d, target %ux%u ms %d",
				g_frame, (int)g_stencilHas, g_classFrame, (void*)zs, (int)zd.Format, zd.Width, zd.Height, (int)zd.MultiSampleType, desc.Width, desc.Height, (int)desc.MultiSampleType);
		if (zs) zs->Release();
	}
	if (!out && !classes) shade = false;
	if (shade) {
		PerfPass perfShade(d, PF_SHADE);
		// corners, sun shadows in the picture and hill shadows: first into a picture of their own, then over the frame
		bool sky = SkyRead();
		// the light of all the shadows here: the sun, by night the moon, never lower than [shadow] lowest (ShadowLightUp)
		float low = 0.0f;
		float up = sky ? ShadowLightUp(g_sky.clock, &low) : -90.0f;
		if (!sky) low = 0.0f;
		const float le = up * 0.01745329f, light[3] = { cosf(le) * 0.70710678f, cosf(le) * 0.70710678f, sinf(le) };
		float sv[3] = { 0, 0, 1 };
		if (sky) for (int j = 0; j < 3; j++) sv[j] = light[0] * g_fr.view.m[0][j] + light[1] * g_fr.view.m[1][j] + light[2] * g_fr.view.m[2][j];
		float fogStart = g_worldFogStart, fogEnd = g_worldFogEnd;
		DeviceFog(fogStart, fogEnd);
		bool hills = out && g_hills && g_hillHas && g_hillTex && sky;
		int test = (int)(g_shadeTune[6] + 0.5f);
		// How far along the light a thing may stand from a place and still shade it (c84: z in the depth of the sun's
		// pictures, w one over the stretch on which it fades out). The client draws for the sun's pictures what stands
		// in its view cone moved toward the sun by a length L (CullAroundNow: the shadow of a thing 60 yards tall,
		// [shadow] around at most). What stands farther along the light than L from a place in the picture is in the
		// sun's pictures at one turn of the camera and not at the next. Trees and houses never reach that far; the land
		// does, now that it casts (cm-339): a ridge 180 yards behind the camera would shade the picture whenever the
		// camera happened to look its way. So the asking counts nothing beyond L - a mountain's shadow ends about 130
		// yards from where it stands 60 yards tall, softly; the long shadows of mountains are [shade] hills' work.
		// Test, [shadow] what + 64 (with 1 + 4): no such end.
		float along = 10.0f;
		if (sunMap && !((int)g_smTune[10] & 64)) {
			const float e = ShadowLightUp(g_sky.clock, nullptr) * 0.01745329f, tall = g_smTune[11] < 1.5f ? 30.0f : 60.0f;   // as CullAroundNow
			float L = tall / sinf(e > 0.07f ? e : 0.07f);
			if (g_smTune[13] >= 1.0f && L > g_smTune[13]) L = g_smTune[13];
			along = L / (2.0f * SM_DEEP);
		}
		float s[6][4] = {
			{ sv[0], sv[1], sv[2], sunMap ? 1.0f : 0.0f },                                                                             // c80
			{ sky ? light[0] : 0.0f, sky ? light[1] : 0.0f, sky ? light[2] : 1.0f, hills && (low > 0.0f || test == 5) ? 1.0f : 0.0f },   // c81
			// [shade] aoWide > 0: the wide kind of corners, running out over that many yards; 0: the narrow kind within aoSize
			{ g_shadeTune[5] > 0.05f ? g_shadeTune[5] : g_shadeTune[1] > 0.1f ? g_shadeTune[1] : 0.1f, g_ao ? 1.0f : 0.0f, test == 5 && hills ? 1.0f : 0.0f, g_shadeTune[5] > 0.05f ? 1.0f : 0.0f },   // c82
			{ 1.0f / desc.Width, 1.0f / desc.Height, g_fr.proj._11, g_fr.proj._22 },                                                     // c83
			{ fogStart, fogEnd > fogStart + 1.0f ? fogEnd : fogStart + 1.0f, along, 1.0f / (0.2f * along) },                                                      // c84
			{ g_ao ? g_shadeTune[0] : 0.0f, sunMap ? (g_smTune[2] < 0.0f ? 0.0f : g_smTune[2] > 1.0f ? 1.0f : g_smTune[2]) * low : 0.0f, hills ? g_shadeTune[4] * low : 0.0f, test == 5 ? 4.0f : (float)test },   // c85 (test 6: the kinds of light as colours)
		};
		O_SetPSConst(d, 80, &s[0][0], 6);
		if (sunMap) {
			// the bias goes with the texel: the near picture's is finer by the ranges' ratio
			const float bias = (g_smTune[4] < 0.0f ? 0.0f : g_smTune[4]) / 2000.0f, soft = g_smTune[3] < 0.0f ? 0.0f : g_smTune[3] > 8.0f ? 8.0f : g_smTune[3];
			const float fine = g_smRange[SM_NEAR] > 0.0f ? g_smRange[SM_NEAR] / g_smRange[SM_FAR] : 1.0f;
			float m[8][4];
			memcpy(m[0], g_smLight[SM_FAR], sizeof(float[3][4]));                                     // c91..c93
			m[3][0] = 1.0f / g_smSize; m[3][1] = soft; m[3][2] = bias; m[3][3] = g_smRange[SM_FAR];   // c94
			memcpy(m[4], g_smLight[SM_NEAR], sizeof(float[3][4]));                                    // c95..c97
			m[7][0] = g_smRange[SM_NEAR]; m[7][1] = bias * (fine < 0.25f ? 0.25f : fine); m[7][2] = g_smTune[11] < 1.5f ? 0.0f : 1.0f;
			m[7][3] = g_smTune[9] < 0.0f ? 0.0f : g_smTune[9] > 1.0f ? 1.0f : g_smTune[9];   // c98; w = [shadow] turned
			O_SetPSConst(d, 91, &m[0][0], 8);
			// samplers 10 and 11 are the water's while it is drawn; it sets them anew in every frame
			O_SetTexture(d, 11, g_smTex[SM_FAR]); O_SetTexture(d, 10, g_smTex[SM_NEAR]);
			for (DWORD st = 10; st <= 11; st++) {
				O_SetSamplerState(d, st, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP); O_SetSamplerState(d, st, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
				O_SetSamplerState(d, st, D3DSAMP_MAGFILTER, D3DTEXF_POINT); O_SetSamplerState(d, st, D3DSAMP_MINFILTER, D3DTEXF_POINT);
				O_SetSamplerState(d, st, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
			}
		}
		IDirect3DSurface9* back = nullptr; IDirect3DSurface9* ds = nullptr; IDirect3DSurface9* to = nullptr;
		d->GetRenderTarget(0, &back);
		d->GetDepthStencilSurface(&ds);
		if (back && SUCCEEDED(g_shadeTex->GetSurfaceLevel(0, &to)) && to) {
			DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, IDirect3DSurface9*)>(DEV_SetDepthStencilSurface)(d, nullptr);
			DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, DWORD, IDirect3DSurface9*)>(DEV_SetRenderTarget)(d, 0, to);
			O_SetTexture(d, 14, hills ? g_hillTex : nullptr);
			O_SetRenderState(d, D3DRS_ALPHABLENDENABLE, FALSE);
			O_SetRenderState(d, D3DRS_COLORWRITEENABLE, 0xF);       // its fourth number too: the sun's shadow as the picture alone says
			O_SetPixelShader(d, g_shadePS[0]);
			// c116 ([shade] aoHalf): one texel of Gather's picture and whether it is the half size; the triangle's half-pixel
			// shift (c200) by that picture's pixel while Gather draws
			const float half[4] = { 1.0f / g_shadeW, 1.0f / g_shadeH, aoHalf ? 1.0f : 0.0f, 0.0f };
			O_SetPSConst(d, 116, half, 1);
			if (aoHalf) { const float px[4] = { 1.0f / g_shadeW, 1.0f / g_shadeH, 0.0f, 0.0f }; O_SetVSConst(d, VS_BORROWED_FROM, px, 1); }
			AirDraw(d);
			// [shade] aoSmooth: the half size evened out into the second picture (shade_ps.hlsl Smooth), Apply reads that
			IDirect3DTexture9* laid = g_shadeTex;
			IDirect3DSurface9* to2 = nullptr;
			if (aoHalf && g_aoSmooth && g_shadeTex2 && g_shadePS[2] && SUCCEEDED(g_shadeTex2->GetSurfaceLevel(0, &to2)) && to2) {
				DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, DWORD, IDirect3DSurface9*)>(DEV_SetRenderTarget)(d, 0, to2);
				O_SetTexture(d, 14, g_shadeTex);
				O_SetPixelShader(d, g_shadePS[2]);
				AirDraw(d);
				to2->Release();
				laid = g_shadeTex2;
			}
			PerfMark(d, PF_SHADEAPPLY);                            // the rest of the corners is laying them over the frame
			if (aoHalf) O_SetVSConst(d, VS_BORROWED_FROM, &v[0][0], 1);
			O_SetRenderState(d, D3DRS_COLORWRITEENABLE, D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN | D3DCOLORWRITEENABLE_BLUE);
			DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, DWORD, IDirect3DSurface9*)>(DEV_SetRenderTarget)(d, 0, back);
			DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, IDirect3DSurface9*)>(DEV_SetDepthStencilSurface)(d, ds);
			DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const D3DVIEWPORT9*)>(DEV_SetViewport)(d, &vp);
			O_SetTexture(d, 14, laid);
			O_SetRenderState(d, D3DRS_ALPHABLENDENABLE, test > 0 ? FALSE : TRUE);
			O_SetRenderState(d, D3DRS_SRCBLEND, D3DBLEND_ZERO); O_SetRenderState(d, D3DRS_DESTBLEND, D3DBLEND_SRCCOLOR);
			O_SetPixelShader(d, g_shadePS[1]);
			// One lay per kind of light the game drew the pixels in (see ClassMark), with the stencil test:
			// x the sun's shadow by the surface's facing, y the sun's shadow as the picture says, z hills, w corners.
			static const float PICK[CL_KINDS][4] = { { 1, 0, 1, 1 }, { 0, 0, 0, 1 }, { 0, 1, 1, 1 }, { 0, 1, 1, 1 } };   // lit by the sun, no sun, grass, the land
			if (classes) {
				O_SetRenderState(d, D3DRS_STENCILENABLE, TRUE); O_SetRenderState(d, D3DRS_STENCILFUNC, D3DCMP_EQUAL); O_SetRenderState(d, D3DRS_STENCILPASS, D3DSTENCILOP_KEEP); O_SetRenderState(d, D3DRS_STENCILMASK, CL_BITS);   // the kind alone (Comfy's body mask has the other bits)
				for (int c = 0; c < CL_KINDS; c++) {
					if (c && !g_classDrawn[c]) continue;
					O_SetRenderState(d, D3DRS_STENCILREF, (DWORD)c);
					O_SetPSConst(d, 99, PICK[c], 1);
					AirDraw(d);
				}
				O_SetRenderState(d, D3DRS_STENCILENABLE, FALSE);
				if (g_classFrames++ == 0 || (g_smTune[5] > 0.5f && g_classFrames % 600 == 0))
					Log("kinds: the shade laid by the light the game drew each pixel in, frame %ld - draws lit by the sun %d, with no sun in their light %d (indoor parts of buildings, what stands in them; %ld of these with the sun's direction in their light but standing over one of %d indoor floors, %ld floor grids made so far), grass %d, the land %d; out of doors %d",
						g_frame, g_classDrawn[0], g_classDrawn[1], g_roomFrame == g_frame ? g_roomHits : 0, g_roomFrame == g_frame ? g_roomCount : 0, g_floorsBuilt, g_classDrawn[2], g_classDrawn[CL_LAND], (int)out);
			} else { O_SetPSConst(d, 99, PICK[0], 1); AirDraw(d); }
			O_SetRenderState(d, D3DRS_SRCBLEND, D3DBLEND_SRCALPHA); O_SetRenderState(d, D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
			O_SetRenderState(d, D3DRS_ALPHABLENDENABLE, FALSE);
			O_SetTexture(d, 14, rays ? g_raysTex[1] : nullptr);
			if (sunMap) { O_SetTexture(d, 11, nullptr); O_SetTexture(d, 10, nullptr); }
			to->Release();
			if (g_shadePasses++ == 0) Log("shade: first drawn in frame %ld - corners %d (as dark as %g, %g yards round), hill shadows %d (%g), the sun's shadows by its depth picture %d (%g), the sun %.1f degrees up",
				g_frame, g_ao, g_shadeTune[0], g_shadeTune[5] > 0.05f ? g_shadeTune[5] : g_shadeTune[1], hills ? 1 : 0, g_shadeTune[4], sunMap ? 1 : 0, g_smTune[2], up);
		}
		if (back) back->Release();
		if (ds) ds->Release();
	}
	if (shadows) {
		// the clouds' shadows, before the haze lies over the land: the picture times what the shader says
		float up = asinf(g_sky.sun[2]) * 57.29578f;
		float low = (up - 4.0f) / 10.0f; low = low < 0.0f ? 0.0f : low > 1.0f ? 1.0f : low;      // no shadows from a sun on the horizon
		float fogStart = g_worldFogStart, fogEnd = g_worldFogEnd;
		DeviceFog(fogStart, fogEnd);
		float s[4][4] = {
			{ g_sky.sun[0], g_sky.sun[1], g_sky.sun[2], g_shadowDark > 1.5f ? 2.0f : (g_shadowDark < 0.0f ? 0.0f : g_shadowDark > 1.0f ? 1.0f : g_shadowDark) * low },   // c76 (2 = the test picture)
			{ g_cloudNow[0], g_cloudNow[1], g_cloudNow[2], 0 },                                                                          // c77
			{ g_cloudNow[3], g_cloudNow[4], g_cloudNow[5], g_cloudNow[6] },                                                              // c78
			{ fogStart, fogEnd > fogStart + 1.0f ? fogEnd : fogStart + 1.0f, 0, 0 },                                                      // c79
		};
		O_SetPSConst(d, 76, &s[0][0], 4);
		O_SetTexture(d, 14, g_cloudNoise);
		O_SetSamplerState(d, 14, D3DSAMP_ADDRESSU, D3DTADDRESS_WRAP); O_SetSamplerState(d, 14, D3DSAMP_ADDRESSV, D3DTADDRESS_WRAP); O_SetSamplerState(d, 14, D3DSAMP_ADDRESSW, D3DTADDRESS_WRAP);
		O_SetRenderState(d, D3DRS_ALPHABLENDENABLE, g_shadowDark > 1.5f ? FALSE : TRUE);
		O_SetRenderState(d, D3DRS_SRCBLEND, D3DBLEND_ZERO); O_SetRenderState(d, D3DRS_DESTBLEND, D3DBLEND_SRCCOLOR);
		O_SetPixelShader(d, g_shadowPS);
		if (classes) { O_SetRenderState(d, D3DRS_STENCILENABLE, TRUE); O_SetRenderState(d, D3DRS_STENCILFUNC, D3DCMP_NOTEQUAL); O_SetRenderState(d, D3DRS_STENCILPASS, D3DSTENCILOP_KEEP); O_SetRenderState(d, D3DRS_STENCILREF, CL_NOSUN); O_SetRenderState(d, D3DRS_STENCILMASK, CL_BITS); }
		AirDraw(d);
		if (classes) O_SetRenderState(d, D3DRS_STENCILENABLE, FALSE);
		O_SetRenderState(d, D3DRS_SRCBLEND, D3DBLEND_SRCALPHA); O_SetRenderState(d, D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
		O_SetRenderState(d, D3DRS_ALPHABLENDENABLE, FALSE);
		O_SetSamplerState(d, 14, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP); O_SetSamplerState(d, 14, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
		O_SetTexture(d, 14, rays ? g_raysTex[1] : nullptr);
		if ((g_shadowPasses % 1500) == 1) Log("clouds: shadows in frame %ld - sun %g %g %g dark %g | layer %g %g full %g | drift %g %g sizes %g %g | fog %g %g | camera %g %g %g", g_frame, s[0][0], s[0][1], s[0][2], s[0][3],
			s[1][0], s[1][1], s[1][2], s[2][0], s[2][1], s[2][2], s[2][3], s[3][0], s[3][1], g_fr.cam[0], g_fr.cam[1], g_fr.cam[2]);
		if (g_shadowPasses++ == 0) Log("clouds: their shadows first drawn in frame %ld - as dark as %g, the sun %.1f degrees up, the game's fog %g..%g", g_frame, s[0][3], up, fogStart, fogEnd);
	}
	if (lowFog) {
		// The blend's low fog (fog_ps.hlsl), under the haze. Its base: the low ground around the camera
		// by the map's heights, followed over some seconds; where the map has none, the haze's layer or
		// 20 yards under the camera.
		static float base; static bool baseSet;
		float want = (LandMeasure() ? g_landLow : g_airBaseSet && g_air ? g_airBase : g_fr.cam[2] - 20.0f) + g_fogLow[5];
		if (!baseSet || fabsf(want - base) > 400.0f) { base = want; baseSet = true; }
		else base += (want - base) * (dt > 1.0f ? 1.0f : dt) / 4.0f;
		const float tall = g_fogLow[1] > 1.0f ? g_fogLow[1] : 1.0f, rise = g_fogLow[2] > 10.0f ? g_fogLow[2] : 10.0f, from = g_fogLow[3] > 0.0f ? g_fogLow[3] : 0.0f;
		float q[3][4] = {
			{ g_fogLow[0], 1.0f / tall, base, 1.0f / rise },                                                              // c88
			{ from, 1.0f / (from * 1.5f + 30.0f), g_fogLow[4] < 0.0f ? 0.0f : g_fogLow[4] > 1.0f ? 1.0f : g_fogLow[4], g_fogLow[7] < 0.0f ? 0.0f : g_fogLow[7] > 1.0f ? 1.0f : g_fogLow[7] },   // c89
			{ ((g_fr.fog >> 16) & 255) / 255.0f, ((g_fr.fog >> 8) & 255) / 255.0f, (g_fr.fog & 255) / 255.0f, g_fogLow[6] > 0.5f ? 1.0f : 0.0f },   // c90
		};
		O_SetPSConst(d, 88, &q[0][0], 3);
		O_SetRenderState(d, D3DRS_ALPHABLENDENABLE, g_fogLow[6] > 0.5f ? FALSE : TRUE);
		O_SetPixelShader(d, g_fogLowPS);
		AirDraw(d);
		O_SetRenderState(d, D3DRS_ALPHABLENDENABLE, FALSE);
		if (g_fogLowPasses++ == 0 || (g_logAir && g_fogLowPasses % 300 == 0)) Log("fog: the low fog drawn in frame %ld - %g a yard at and under %.1f yards (camera at %.1f), to a third over %g yards, twice as tall every %g yards, from %g yards on, at most %g",
			g_frame, g_fogLow[0], base, g_fr.cam[2], tall, rise, from, q[1][2]);
	}
	// Comfy's volumetric light (comfy_bridge.cpp): the haze in the shadow of what stands in the sun's way, at full size, for
	// the haze and the clouds in front (s9, c106.x = 1). None: c106.x = 0 and the haze glows as it did.
	IDirect3DTexture9* hazeShadow = out ? CfHazeShadow() : nullptr;
	{
		const float hs[4] = { hazeShadow ? 1.0f : 0.0f, 0.0f, 0.0f, 0.0f };
		O_SetPSConst(d, 106, hs, 1);
		if (hazeShadow) {
			O_SetTexture(d, 9, hazeShadow);
			O_SetSamplerState(d, 9, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP); O_SetSamplerState(d, 9, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
			O_SetSamplerState(d, 9, D3DSAMP_MAGFILTER, D3DTEXF_POINT); O_SetSamplerState(d, 9, D3DSAMP_MINFILTER, D3DTEXF_POINT);
			O_SetSamplerState(d, 9, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
		}
	}
	if (g_air && out) {
		PerfPass perfHaze(d, PF_HAZE);
		// premultiplied (air_ps.hlsl gives its colour times the light it brings): the haze may bring more light than it takes
		O_SetRenderState(d, D3DRS_ALPHABLENDENABLE, g_airTune[9] > 0.5f ? FALSE : TRUE);
		O_SetRenderState(d, D3DRS_SRCBLEND, D3DBLEND_ONE);
		O_SetPixelShader(d, g_airPS);
		// c104: x [fog] atmoMostFar - from about there on the cap on land and sea lets go (air_ps.hlsl; 0 = never, without atmo)
		const float atmoFar[4] = { g_atmo ? g_atmoMostFar : 0.0f, 0.0f, 0.0f, 0.0f };
		O_SetPSConst(d, 104, atmoFar, 1);
		AirDraw(d);
		O_SetRenderState(d, D3DRS_SRCBLEND, D3DBLEND_SRCALPHA);
	}
	if (front) {
		PerfPass perfFront(d, PF_FRONT);
		// The clouds once more, over what stands in the sky, where they are in front of it
		// (cloudfront_ps.hlsl): after the low fog and the haze, of which the cloud takes the sky's share.
		const bool test = g_cloudFront > 1;
		float q[2][4] = {
			{ 1.0f / g_cloudW, 1.0f / g_cloudH, g_cloudNow[0] - g_fr.cam[2], test ? 1.0f : 0.0f },      // c100
			{ lowFog ? 1.0f : 0.0f, g_air ? 1.0f : 0.0f, 0, 0 },                                      // c101
		};
		O_SetPSConst(d, 100, &q[0][0], 2);
		O_SetTexture(d, 14, g_cloudTex); O_SetTexture(d, 11, g_cloudPlace);
		O_SetSamplerState(d, 11, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP); O_SetSamplerState(d, 11, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
		O_SetSamplerState(d, 11, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR); O_SetSamplerState(d, 11, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
		O_SetSamplerState(d, 11, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
		O_SetRenderState(d, D3DRS_ALPHABLENDENABLE, test ? FALSE : TRUE);
		O_SetRenderState(d, D3DRS_SRCBLEND, D3DBLEND_ONE); O_SetRenderState(d, D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
		O_SetPixelShader(d, g_cloudFrontPS);
		AirDraw(d);
		O_SetRenderState(d, D3DRS_SRCBLEND, D3DBLEND_SRCALPHA); O_SetRenderState(d, D3DRS_DESTBLEND, D3DBLEND_INVSRCALPHA);
		O_SetRenderState(d, D3DRS_ALPHABLENDENABLE, FALSE);
		O_SetTexture(d, 14, rays ? g_raysTex[1] : nullptr); O_SetTexture(d, 11, nullptr);
		if (g_cloudFronts++ == 0) Log("clouds: first laid over the land in front of which they stand in frame %ld - the layer's base %.0f yards above the camera, low fog %d, haze %d", g_frame, q[0][2], (int)lowFog, g_air);
	}
	if (hazeShadow) O_SetTexture(d, 9, g_waterFrame == g_frame ? g_depthBound : nullptr);   // s9 is the water's depth for the rest of its frame
	if (rays) {
		O_SetRenderState(d, D3DRS_ALPHABLENDENABLE, g_raysTune[4] > 0.5f ? FALSE : TRUE);
		O_SetRenderState(d, D3DRS_SRCBLEND, D3DBLEND_ONE); O_SetRenderState(d, D3DRS_DESTBLEND, D3DBLEND_ONE);
		O_SetPixelShader(d, g_raysPS[2]);
		AirDraw(d);
		if (g_raysPasses++ == 0) Log("rays: first pass in frame %ld - sun on the screen at %g %g (from its picture: %d), toward the sun %g %g %g, share %g", g_frame, sunUv[0], sunUv[1], (int)(g_fr.bodyFrame == g_frame), sun[0], sun[1], sun[2], share);
	}

	// back to what the client had (a draw from memory leaves stream 0 empty)
	DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, IDirect3DVertexBuffer9*, UINT, UINT)>(DEV_SetStreamSource)(d, 0, S.vb0, S.offset0, S.stride0);
	if (S.decl) DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, IDirect3DVertexDeclaration9*)>(DEV_SetVertexDeclaration)(d, S.decl);
	else DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, DWORD)>(DEV_SetFVF)(d, S.fvf);
	O_SetVertexShader(d, S.vs);
	O_SetPixelShader(d, S.ps);
	O_SetVSConst(d, VS_BORROWED_FROM, &vsKept[0][0], 2);
	O_SetTexture(d, 12, nullptr); O_SetTexture(d, 13, nullptr); O_SetTexture(d, 14, nullptr); O_SetTexture(d, 15, nullptr);
	DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const D3DVIEWPORT9*)>(DEV_SetViewport)(d, &vpKept);
	for (int i = 0; i < NSTATES; i++) O_SetRenderState(d, STATES[i], kept[i]);
	if (classes) {
		O_SetRenderState(d, D3DRS_STENCILFUNC, S.rs[D3DRS_STENCILFUNC] ? S.rs[D3DRS_STENCILFUNC] : D3DCMP_ALWAYS);
		O_SetRenderState(d, D3DRS_STENCILPASS, S.rs[D3DRS_STENCILPASS] ? S.rs[D3DRS_STENCILPASS] : D3DSTENCILOP_KEEP);
		O_SetRenderState(d, D3DRS_STENCILREF, S.rs[D3DRS_STENCILREF]);
		O_SetRenderState(d, D3DRS_STENCILMASK, S.rs[D3DRS_STENCILMASK] ? S.rs[D3DRS_STENCILMASK] : 0xFFFFFFFF);
		O_SetRenderState(d, D3DRS_STENCILENABLE, S.rs[D3DRS_STENCILENABLE]);
	}
	if (g_airPasses++ == 0) Log("air: first pass in frame %ld - %ux%u, camera at %g %g %g, haze base %g, far terrain depth %g..%g", g_frame,
		desc.Width, desc.Height, g_fr.cam[0], g_fr.cam[1], g_fr.cam[2], g_airBase, g_fr.farMinZ, g_fr.farMaxZ);
	// research ([log] airZone = N frames): what the haze reckoned with in this frame
	if (g_logAirZone > 0 && (g_frame % g_logAirZone) == 0) {
		const D3DMATRIX& P = g_fr.proj; const D3DMATRIX& F = g_fr.farProj;
		const float pn = P._33 != 0.0f ? -P._43 / P._33 : 0.0f, pf = P._33 != 1.0f ? P._43 / (1.0f - P._33) : 0.0f;
		const float fn = F._33 != 0.0f ? -F._43 / F._33 : 0.0f, ff = F._33 != 1.0f ? F._43 / (1.0f - F._33) : 0.0f;
		const bool seen = g_fogSeen.frame == g_frame;
		Log("airzone: frame %ld - factor %.3f (the zone's own fog end %.0f, atmo %d: most %.2f, colour %.2f, lift %.2f, rain %.2f, sandstorm %.2f, near the ground %.2f (camera %.0f over %.0f); the client's fog end %.1f, zone %d; the world record's fog %.1f..%.1f; this frame the client set FOGEND %d times, %.1f..%.1f, the last %.1f), "
			"densities %.3g (layer) %.3g (thin) a yard, base %.1f, camera %.1f %.1f %.1f, looking %.3f %.3f %.3f, render distance %.0f, "
			"world projection 11 %.4f 22 %.4f 33 %.8f 43 %.6f (near %.3f, far %.1f), far projection 33 %.8f 43 %.5f (near %.2f, far %.0f) depth %.4f..%.4f, "
			"world draws %ld, with another projection %ld (33 %.8f 43 %.6f)",
			g_frame, g_airZone, g_zoneFogEnd, g_atmo, g_atmoMost, g_atmoSat, g_atmoLift, g_airRain, g_airSand, g_airLow, g_fr.cam[2], g_landUnder, g_worldFogEnd, (int)(g_airTune[16] > 0.5f), g_fr.fogStart, g_fr.fogEnd, seen ? g_fogSeen.n : 0, seen ? g_fogSeen.lo : 0.0f, seen ? g_fogSeen.hi : 0.0f, seen ? g_fogSeen.last : 0.0f,
			layerEff, thinEff, g_airBase, g_fr.cam[0], g_fr.cam[1], g_fr.cam[2], g_fr.view._13, g_fr.view._23, g_fr.view._33, g_clip,
			P._11, P._22, P._33, P._43, pn, pf, F._33, F._43, fn, ff, g_fr.farMinZ, g_fr.farMaxZ,
			seen ? g_fogSeen.worldDraws : 0L, seen ? g_fogSeen.otherProj : 0L, g_fogSeen.other33, g_fogSeen.other43);
	}
}

// ---- the names over heads ----
// The client draws the names of units into the world itself: late, in between its sparks and smoke,
// with the depth test and writing depth. So everything the pass over the world lays on the picture
// lay on them too, reckoned from the name's own depth - haze, the sun's shadows, corners, rays (the
// owner, 2026-10-12: "player label and npc names are affected somehow").
// With [world] names = 1 they go into a picture of their own instead: the same draws in the same
// state, only to another target, tested against a copy of the world's depth as it stands when the
// frame's first name comes (all that can hide a name is drawn by then; what follows writes no
// depth). That picture is laid over the frame after the pass. The frame's own depth never gets the
// names, so the pass does not see them at all.
// A name is told by its draw: no shaders, 24 bytes a corner, blended by its alpha, writing depth,
// no fog, no light, and a picture of one level that is not compressed (a font's sheet of letters).
// The names' picture stays bound from one name to the next; whatever else the client does first
// puts its own target back (LabelUnbind at the head of every hook that draws or changes targets).
static IDirect3DTexture9* g_labelTex;        // this frame's names, the picture's size
static IDirect3DTexture9* g_labelDepth;      // their depth buffer: the world's depth at the frame's first name
static IDirect3DPixelShader9* g_labelPS;     // label_ps.hlsl
static IDirect3DSurface9* g_labelRT;         // what the client has bound while the names' picture is
static IDirect3DSurface9* g_labelDS;
static UINT g_labelW, g_labelH;
static bool g_labelBroken, g_labelBound;
static long g_labelFrame = -1, g_labelLaid = -1, g_labelDraws, g_labelFrames, g_labelSeen;
static IDirect3DBaseTexture9* g_labelLast;   // the picture last asked, and what it was
static const D3DRENDERSTATETYPE LABEL_STATES[4] = { D3DRS_SEPARATEALPHABLENDENABLE, D3DRS_SRCBLENDALPHA, D3DRS_DESTBLENDALPHA, D3DRS_COLORWRITEENABLE };
static const DWORD LABEL_PLAIN[4] = { FALSE, D3DBLEND_ONE, D3DBLEND_ZERO, 0xF };     // Direct3D's own, where the client never set one
static DWORD g_labelKept[4];                 // those states as the client had them
static bool g_labelLastIs;

static void LabelRelease(bool all) {
	if (g_labelRT) { g_labelRT->Release(); g_labelRT = nullptr; }
	if (g_labelDS) { g_labelDS->Release(); g_labelDS = nullptr; }
	g_labelBound = false;
	if (g_labelTex) { g_labelTex->Release(); g_labelTex = nullptr; }
	if (g_labelDepth) { g_labelDepth->Release(); g_labelDepth = nullptr; }
	g_labelW = g_labelH = 0; g_labelFrame = g_labelLaid = -1; g_labelLast = nullptr;
	if (!all) return;
	if (g_labelPS) { g_labelPS->Release(); g_labelPS = nullptr; }
	g_labelBroken = false;
}

static bool LabelInit(IDirect3DDevice9* d, UINT w, UINT h) {
	if (g_labelBroken) return false;
	if (!AirInit(d, w, h)) return false;              // the screen's triangle, and whether the depth can be copied at all
	if (!g_labelPS) {
		size_t n = 0;
		DWORD* ps = (DWORD*)LoadFile("cmproxy_label_ps.bin", &n);
		HRESULT hr = ps ? DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const DWORD*, IDirect3DPixelShader9**)>(DEV_CreatePixelShader)(d, ps, &g_labelPS) : E_FAIL;
		free(ps);
		Log("names: pixel shader %#lx", hr);
		if (FAILED(hr) || !g_labelPS) { g_labelBroken = true; return false; }
	}
	if (!g_labelTex || w != g_labelW || h != g_labelH) {
		LabelRelease(false);
		auto make = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, UINT, UINT, DWORD, D3DFORMAT, D3DPOOL, IDirect3DTexture9**, HANDLE*)>(DEV_CreateTexture);
		HRESULT hr = make(d, w, h, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &g_labelTex, nullptr);
		HRESULT hr2 = make(d, w, h, 1, D3DUSAGE_DEPTHSTENCIL, FOURCC_INTZ, D3DPOOL_DEFAULT, &g_labelDepth, nullptr);
		Log("names: their picture and its depth %ux%u: %#lx, %#lx", w, h, hr, hr2);
		if (FAILED(hr) || FAILED(hr2) || !g_labelTex || !g_labelDepth) { LabelRelease(false); g_labelBroken = true; return false; }
		g_labelW = w; g_labelH = h;
	}
	return true;
}

// Whether the pass over the world has anything to lay on this frame's picture.
static bool AirWanted() {
	if (g_paused || g_fr.worldFrame != g_frame) return false;
	if (!g_postBroken && (g_grade || g_sharpen || g_bloom)) return true;      // the picture's finish runs everywhere
	if (!Outdoors()) return g_stencilHas && g_classes && g_ao;        // indoors: the corners alone
	return g_air || g_rays || (g_shadows && g_clouds) || g_ao || g_hills || g_sm || (g_fogBlend && g_fogLow[0] > 0.0f) || (g_clouds && g_cloudFront);
}

static bool LabelIs(D3DPRIMITIVETYPE type) {
	if (!g_labels || g_labelBroken || S.vs || S.ps || S.stride0 != 24 || type != D3DPT_TRIANGLELIST) return false;
	if (S.vp.MinZ != 0.0f || S.vp.MaxZ < 0.93f || S.vp.MaxZ > 0.95f) return false;
	if (!S.rs[D3DRS_ALPHABLENDENABLE] || S.rs[D3DRS_SRCBLEND] != D3DBLEND_SRCALPHA || S.rs[D3DRS_DESTBLEND] != D3DBLEND_INVSRCALPHA) return false;
	if (!S.rs[D3DRS_ZWRITEENABLE] || S.rs[D3DRS_FOGENABLE] || S.rs[D3DRS_LIGHTING]) return false;
	if (g_airDoneFrame == g_frame || !AirWanted()) return false;
	IDirect3DBaseTexture9* t = S.tex[0];
	if (!t) return false;
	if (t != g_labelLast) {
		g_labelLast = t; g_labelLastIs = false;
		D3DSURFACE_DESC desc;
		if (t->GetType() == D3DRTYPE_TEXTURE && t->GetLevelCount() == 1 && SUCCEEDED(((IDirect3DTexture9*)t)->GetLevelDesc(0, &desc))) {
			g_labelLastIs = desc.Format == D3DFMT_A4R4G4B4 || desc.Format == D3DFMT_A8R8G8B8 || desc.Format == D3DFMT_A8 || desc.Format == D3DFMT_A8L8 || desc.Format == D3DFMT_A1R5G5B5;
			char fb[8];
			if (g_labelSeen++ < 6) Log("names: a draw that looks like one in frame %ld - its picture %ux%u %s: %s", g_frame, desc.Width, desc.Height, FmtName(desc.Format, fb), g_labelLastIs ? "a font's" : "not a font's");
		}
	}
	return g_labelLastIs;
}

static void LabelUnbind(IDirect3DDevice9* d) {
	if (!g_labelBound) return;
	g_labelBound = false;
	DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, DWORD, IDirect3DSurface9*)>(DEV_SetRenderTarget)(d, 0, g_labelRT);
	DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, IDirect3DSurface9*)>(DEV_SetDepthStencilSurface)(d, g_labelDS);
	DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const D3DVIEWPORT9*)>(DEV_SetViewport)(d, &S.vp);
	for (int i = 0; i < 4; i++) O_SetRenderState(d, LABEL_STATES[i], g_labelKept[i]);
	if (g_labelRT) { g_labelRT->Release(); g_labelRT = nullptr; }
	if (g_labelDS) { g_labelDS->Release(); g_labelDS = nullptr; }
}

// true: the names' picture is the target now, the draw at hand goes there.
static bool LabelBind(IDirect3DDevice9* d) {
	if (g_labelBound) return true;
	IDirect3DSurface9* rt = nullptr; IDirect3DSurface9* ds = nullptr; IDirect3DSurface9* to = nullptr; IDirect3DSurface9* dz = nullptr;
	if (FAILED(d->GetRenderTarget(0, &rt)) || !rt) return false;
	D3DSURFACE_DESC desc; rt->GetDesc(&desc);
	d->GetDepthStencilSurface(&ds);
	if (!ds || !LabelInit(d, desc.Width, desc.Height) || FAILED(g_labelTex->GetSurfaceLevel(0, &to)) || !to || FAILED(g_labelDepth->GetSurfaceLevel(0, &dz)) || !dz) {
		if (to) to->Release();
		if (ds) ds->Release();
		rt->Release();
		return false;
	}
	const bool first = g_labelFrame != g_frame;
	if (first) {
		// the world's depth as it stands now, for the names alone
		DWORD pointSize = 0; d->GetRenderState(D3DRS_POINTSIZE, &pointSize);
		O_SetTexture(d, 0, g_labelDepth);
		O_SetRenderState(d, D3DRS_POINTSIZE, RESZ_CODE);
		O_SetRenderState(d, D3DRS_POINTSIZE, pointSize);
		O_SetTexture(d, 0, S.tex[0]);
	}
	DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, DWORD, IDirect3DSurface9*)>(DEV_SetRenderTarget)(d, 0, to);
	DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, IDirect3DSurface9*)>(DEV_SetDepthStencilSurface)(d, dz);
	for (int i = 0; i < 4; i++) if (FAILED(d->GetRenderState(LABEL_STATES[i], &g_labelKept[i]))) g_labelKept[i] = S.rs[LABEL_STATES[i]] ? S.rs[LABEL_STATES[i]] : LABEL_PLAIN[i];
	// alpha adds up as cover (the client's blend alone would square it); the frame's blend is ONE, 1 - alpha later
	O_SetRenderState(d, D3DRS_SEPARATEALPHABLENDENABLE, TRUE);
	O_SetRenderState(d, D3DRS_SRCBLENDALPHA, D3DBLEND_ONE);
	O_SetRenderState(d, D3DRS_DESTBLENDALPHA, D3DBLEND_INVSRCALPHA);
	O_SetRenderState(d, D3DRS_COLORWRITEENABLE, 0xF);
	if (first) {
		DWORD scissor = FALSE;
		if (FAILED(d->GetRenderState(D3DRS_SCISSORTESTENABLE, &scissor))) scissor = S.rs[D3DRS_SCISSORTESTENABLE];
		O_SetRenderState(d, D3DRS_SCISSORTESTENABLE, FALSE);
		DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, DWORD, const D3DRECT*, DWORD, D3DCOLOR, float, DWORD)>(DEV_Clear)(d, 0, nullptr, D3DCLEAR_TARGET, 0, 1.0f, 0);
		O_SetRenderState(d, D3DRS_SCISSORTESTENABLE, scissor);
		g_labelFrame = g_frame; g_labelFrames++;
	}
	DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const D3DVIEWPORT9*)>(DEV_SetViewport)(d, &S.vp);   // a new target brings its own
	to->Release(); dz->Release();
	g_labelRT = rt; g_labelDS = ds; g_labelBound = true;
	return true;
}

// The names' picture over the frame: after the pass over the world, before the interface.
static void LabelLay(IDirect3DDevice9* d) {
	LabelUnbind(d);
	if (g_labelFrame != g_frame || g_labelLaid == g_frame || !g_labelTex || !g_labelPS || !g_airVS || !g_airDecl) return;
	g_labelLaid = g_frame;
	static const D3DRENDERSTATETYPE STATES[] = { D3DRS_ZENABLE, D3DRS_ZWRITEENABLE, D3DRS_ALPHABLENDENABLE, D3DRS_SRCBLEND, D3DRS_DESTBLEND, D3DRS_BLENDOP,
		D3DRS_ALPHATESTENABLE, D3DRS_FOGENABLE, D3DRS_CULLMODE, D3DRS_COLORWRITEENABLE, D3DRS_STENCILENABLE, D3DRS_SCISSORTESTENABLE,
		D3DRS_SEPARATEALPHABLENDENABLE, D3DRS_SRGBWRITEENABLE, D3DRS_FILLMODE };
	static const DWORD OURS[] = { FALSE, FALSE, TRUE, D3DBLEND_ONE, D3DBLEND_INVSRCALPHA, D3DBLENDOP_ADD,
		FALSE, FALSE, D3DCULL_NONE, D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN | D3DCOLORWRITEENABLE_BLUE, FALSE, FALSE,
		FALSE, FALSE, D3DFILL_SOLID };
	const int NSTATES = sizeof STATES / sizeof STATES[0];
	DWORD kept[sizeof STATES / sizeof STATES[0]];
	for (int i = 0; i < NSTATES; i++) {
		if (FAILED(d->GetRenderState(STATES[i], &kept[i]))) kept[i] = S.rs[STATES[i]];
		O_SetRenderState(d, STATES[i], OURS[i]);
	}
	D3DVIEWPORT9 vpKept = S.vp, vp = { 0, 0, g_labelW, g_labelH, 0.0f, 1.0f };
	d->GetViewport(&vpKept);
	float vsKept[2][4];
	if (FAILED(d->GetVertexShaderConstantF(VS_BORROWED_FROM, &vsKept[0][0], 2))) memset(vsKept, 0, sizeof vsKept);
	float v[2][4] = { { 1.0f / g_labelW, 1.0f / g_labelH, 0, 0 }, { 1.0f, 1.0f, 0, 0 } };
	O_SetVSConst(d, VS_BORROWED_FROM, &v[0][0], 2);
	O_SetTexture(d, 14, g_labelTex);
	O_SetSamplerState(d, 14, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP); O_SetSamplerState(d, 14, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
	O_SetSamplerState(d, 14, D3DSAMP_MAGFILTER, D3DTEXF_POINT); O_SetSamplerState(d, 14, D3DSAMP_MINFILTER, D3DTEXF_POINT);
	O_SetSamplerState(d, 14, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
	O_SetVertexShader(d, g_airVS);
	DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, IDirect3DVertexDeclaration9*)>(DEV_SetVertexDeclaration)(d, g_airDecl);
	O_SetPixelShader(d, g_labelPS);
	DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const D3DVIEWPORT9*)>(DEV_SetViewport)(d, &vp);
	AirDraw(d);

	DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, IDirect3DVertexBuffer9*, UINT, UINT)>(DEV_SetStreamSource)(d, 0, S.vb0, S.offset0, S.stride0);
	if (S.decl) DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, IDirect3DVertexDeclaration9*)>(DEV_SetVertexDeclaration)(d, S.decl);
	else DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, DWORD)>(DEV_SetFVF)(d, S.fvf);
	O_SetVertexShader(d, S.vs);
	O_SetPixelShader(d, S.ps);
	O_SetVSConst(d, VS_BORROWED_FROM, &vsKept[0][0], 2);
	O_SetTexture(d, 14, nullptr);
	DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const D3DVIEWPORT9*)>(DEV_SetViewport)(d, &vpKept);
	for (int i = 0; i < NSTATES; i++) O_SetRenderState(d, STATES[i], kept[i]);
	if (g_labelFrames == 1 && g_labelLaid == g_frame) Log("names: first laid over the frame in frame %ld - %ld draws of names so far, picture %ux%u", g_frame, g_labelDraws, g_labelW, g_labelH);
}

// ---- the picture's finish ([post], the owner's order of 2026-10-12: "Build 1, 2 and 3 as PPE") ----
// Three things done to the finished world as a whole (post_ps.hlsl says how): a bloom from what is
// very bright, a light sharpening, and a grade (contrast, colour, a fine grain against steps).
// Each has its switch and key. The pass comes right after the one over the world (shade, haze,
// rays) and before the names over heads and the interface: those stay as the game draws them.
// It runs wherever the client drew a world, a sky or a horizon in the frame - indoors and in a
// view of nothing but sky too, or the picture would change the moment one walks through a door.
// The client's picture has several samples a pixel (edge smoothing); the device takes them
// together into a plain copy, and the finished pixel is written back to all of its samples.
enum { POST_LEVELS = 5 };
static IDirect3DTexture9* g_postScene;                  // the finished world, one sample a pixel
static IDirect3DTexture9* g_postGlow[POST_LEVELS];      // the bloom: half the size, a quarter, ... a thirty-second
static UINT g_postGlowW[POST_LEVELS], g_postGlowH[POST_LEVELS];
static IDirect3DPixelShader9* g_postPS[4];              // post_ps.hlsl: Bright, Down, Up, Final
static UINT g_postW, g_postH;
static long g_postPasses;
// The sun on the screen for the cuts round it ([post] glowSun, bloomSun; 2026-10-26, the owner: the low sun still a white
// sky): the dome's sun (the proxy's clock, SkyRead) through this frame's world camera. out: xy the sun (0..1, y down),
// z 1 / [post] sunRadius (screen heights), w how much of a cut holds (none with the sun behind the camera; under the
// horizon it fades as the dome's glow does, gone 14 degrees under it); then x the screen's width / height.
static void SunCutConst(float* out, float aspect) {
	memset(out, 0, 8 * sizeof(float));
	out[2] = 1.0f / (g_sunRadius > 0.05f ? g_sunRadius : 0.05f);
	out[4] = aspect;
	if (!SkyRead() || g_fr.worldFrame != g_frame) return;
	float sv[3];
	for (int j = 0; j < 3; j++) sv[j] = g_sky.sun[0] * g_fr.view.m[0][j] + g_sky.sun[1] * g_fr.view.m[1][j] + g_sky.sun[2] * g_fr.view.m[2][j];
	if (sv[2] < 0.02f) return;
	out[0] = sv[0] * g_fr.proj._11 / sv[2] * 0.5f + 0.5f;
	out[1] = -sv[1] * g_fr.proj._22 / sv[2] * 0.5f + 0.5f;
	const float there = (g_sky.sun[2] + 0.24f) / 0.24f;
	out[3] = there < 0.0f ? 0.0f : there > 1.0f ? 1.0f : there;
}
static void PostRelease(bool all) {
	if (g_postScene) { g_postScene->Release(); g_postScene = nullptr; }
	for (int i = 0; i < POST_LEVELS; i++) if (g_postGlow[i]) { g_postGlow[i]->Release(); g_postGlow[i] = nullptr; }
	g_postW = g_postH = 0;
	if (!all) return;
	for (int i = 0; i < 4; i++) if (g_postPS[i]) { g_postPS[i]->Release(); g_postPS[i] = nullptr; }
	g_postBroken = false;
}
static bool PostInit(IDirect3DDevice9* d, UINT w, UINT h, D3DFORMAT fmt) {
	if (g_postBroken) return false;
	auto make = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, UINT, UINT, DWORD, D3DFORMAT, D3DPOOL, IDirect3DTexture9**, HANDLE*)>(DEV_CreateTexture);
	if (!g_postPS[0]) {
		static const char* files[4] = { "cmproxy_post_bright_ps.bin", "cmproxy_post_down_ps.bin", "cmproxy_post_up_ps.bin", "cmproxy_post_final_ps.bin" };
		HRESULT hr[4] = { E_FAIL, E_FAIL, E_FAIL, E_FAIL };
		for (int i = 0; i < 4; i++) {
			size_t n = 0;
			DWORD* ps = (DWORD*)LoadFile(files[i], &n);
			if (ps) hr[i] = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const DWORD*, IDirect3DPixelShader9**)>(DEV_CreatePixelShader)(d, ps, &g_postPS[i]);
			free(ps);
		}
		Log("post: pixel shaders %#lx %#lx %#lx %#lx", hr[0], hr[1], hr[2], hr[3]);
		if (FAILED(hr[0]) || FAILED(hr[1]) || FAILED(hr[2]) || FAILED(hr[3])) { g_postBroken = true; return false; }
	}
	if (!g_postScene || w != g_postW || h != g_postH) {
		PostRelease(false);
		HRESULT worst = make(d, w, h, 1, D3DUSAGE_RENDERTARGET, fmt, D3DPOOL_DEFAULT, &g_postScene, nullptr);
		// the bloom with 16 bits a colour where the card has them: its faint outer part is far below one step of 8
		bool fine = true;
		for (int i = 0; i < POST_LEVELS && SUCCEEDED(worst); i++) {
			UINT lw = w >> (i + 1), lh = h >> (i + 1);
			if (lw < 1) lw = 1; if (lh < 1) lh = 1;
			HRESULT hr = fine ? make(d, lw, lh, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A16B16G16R16F, D3DPOOL_DEFAULT, &g_postGlow[i], nullptr) : E_FAIL;
			if (FAILED(hr)) { fine = false; hr = make(d, lw, lh, 1, D3DUSAGE_RENDERTARGET, D3DFMT_A8R8G8B8, D3DPOOL_DEFAULT, &g_postGlow[i], nullptr); }
			g_postGlowW[i] = lw; g_postGlowH[i] = lh;
			worst = hr;
		}
		char fb[8];
		Log("post: the picture's copy %ux%u %s and the bloom's %d pictures from %ux%u down, %s: %#lx", w, h, FmtName(fmt, fb), (int)POST_LEVELS, w >> 1, h >> 1, fine ? "16 bits a colour" : "8 bits a colour", worst);
		if (FAILED(worst) || !g_postScene) { PostRelease(false); g_postBroken = true; return false; }
		g_postW = w; g_postH = h;
	}
	return true;
}
static void PostPass(IDirect3DDevice9* d) {
	if (g_impFogTest) return;                 // the impostors' fog self-test: no grading over the grey
	if (g_paused || g_postBroken || !(g_grade || g_sharpen || g_bloom)) return;
	IDirect3DSurface9* rt = nullptr;
	if (FAILED(d->GetRenderTarget(0, &rt)) || !rt) return;
	D3DSURFACE_DESC desc; rt->GetDesc(&desc);
	IDirect3DSurface9* scene = nullptr;
	if (!AirInit(d, desc.Width, desc.Height) || !PostInit(d, desc.Width, desc.Height, desc.Format) || FAILED(g_postScene->GetSurfaceLevel(0, &scene)) || !scene) { rt->Release(); return; }
	HRESULT copied = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, IDirect3DSurface9*, const RECT*, IDirect3DSurface9*, const RECT*, D3DTEXTUREFILTERTYPE)>(DEV_StretchRect)(d, rt, nullptr, scene, nullptr, D3DTEXF_NONE);
	scene->Release();
	if (FAILED(copied)) { Log("post: the finished world could not be copied (%#lx) - switched off", copied); g_postBroken = true; rt->Release(); return; }

	// everything this pass sets is read first and put back after
	static const D3DRENDERSTATETYPE STATES[] = { D3DRS_ZENABLE, D3DRS_ZWRITEENABLE, D3DRS_ALPHABLENDENABLE, D3DRS_SRCBLEND, D3DRS_DESTBLEND, D3DRS_BLENDOP,
		D3DRS_ALPHATESTENABLE, D3DRS_FOGENABLE, D3DRS_CULLMODE, D3DRS_COLORWRITEENABLE, D3DRS_STENCILENABLE, D3DRS_SCISSORTESTENABLE,
		D3DRS_SEPARATEALPHABLENDENABLE, D3DRS_SRGBWRITEENABLE, D3DRS_FILLMODE };
	static const DWORD OURS[] = { FALSE, FALSE, FALSE, D3DBLEND_ONE, D3DBLEND_ONE, D3DBLENDOP_ADD,
		FALSE, FALSE, D3DCULL_NONE, 0xF, FALSE, FALSE,
		FALSE, FALSE, D3DFILL_SOLID };
	const int NSTATES = sizeof STATES / sizeof STATES[0];
	DWORD kept[sizeof STATES / sizeof STATES[0]];
	for (int i = 0; i < NSTATES; i++) {
		if (FAILED(d->GetRenderState(STATES[i], &kept[i]))) kept[i] = S.rs[STATES[i]];
		O_SetRenderState(d, STATES[i], OURS[i]);
	}
	D3DVIEWPORT9 vpKept = S.vp, vp = { 0, 0, desc.Width, desc.Height, 0.0f, 1.0f };
	d->GetViewport(&vpKept);
	float vsKept[2][4];
	if (FAILED(d->GetVertexShaderConstantF(VS_BORROWED_FROM, &vsKept[0][0], 2))) memset(vsKept, 0, sizeof vsKept);
	for (DWORD s = 12; s <= 13; s++) {
		O_SetSamplerState(d, s, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP); O_SetSamplerState(d, s, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
		O_SetSamplerState(d, s, D3DSAMP_MAGFILTER, D3DTEXF_LINEAR); O_SetSamplerState(d, s, D3DSAMP_MINFILTER, D3DTEXF_LINEAR);
		O_SetSamplerState(d, s, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
	}
	O_SetVertexShader(d, g_airVS);
	DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, IDirect3DVertexDeclaration9*)>(DEV_SetVertexDeclaration)(d, g_airDecl);
	auto target = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, DWORD, IDirect3DSurface9*)>(DEV_SetRenderTarget);
	auto clamp = [](float v, float lo, float hi) { return v < lo ? lo : v > hi ? hi : v; };

	const float strength = clamp(g_postTune[6], 0.0f, 4.0f);
	const bool bloom = g_bloom && strength > 0.0f;
	if (bloom) {
		// Smaller and smaller, then back up, each smaller picture added to the next bigger one. The
		// client's depth buffer has several samples a pixel and cannot stand behind these pictures.
		IDirect3DSurface9* ds = nullptr; d->GetDepthStencilSurface(&ds);
		DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, IDirect3DSurface9*)>(DEV_SetDepthStencilSurface)(d, nullptr);
		const float from = clamp(g_postTune[7], 0.0f, 0.99f), knee = clamp(g_postTune[8], 0.01f, 1.0f);
		for (int i = 0; i < POST_LEVELS; i++) {
			IDirect3DSurface9* to = nullptr;
			if (FAILED(g_postGlow[i]->GetSurfaceLevel(0, &to)) || !to) continue;
			const UINT sw = i ? g_postGlowW[i - 1] : desc.Width, sh = i ? g_postGlowH[i - 1] : desc.Height;
			O_SetTexture(d, 12, nullptr);
			target(d, 0, to);                          // brings its own full viewport
			to->Release();
			const float vq[2][4] = { { 1.0f / g_postGlowW[i], 1.0f / g_postGlowH[i], 0, 0 }, { 1, 1, 0, 0 } };
			const float px[4] = { 1.0f / sw, 1.0f / sh, from, knee };
			O_SetVSConst(d, VS_BORROWED_FROM, &vq[0][0], 2);
			O_SetPSConst(d, 110, px, 1);
			O_SetTexture(d, 12, i ? g_postGlow[i - 1] : g_postScene);
			O_SetPixelShader(d, g_postPS[i ? 1 : 0]);
			AirDraw(d);
		}
		O_SetRenderState(d, D3DRS_ALPHABLENDENABLE, TRUE);
		for (int i = POST_LEVELS - 2; i >= 0; i--) {
			IDirect3DSurface9* to = nullptr;
			if (FAILED(g_postGlow[i]->GetSurfaceLevel(0, &to)) || !to) continue;
			O_SetTexture(d, 12, nullptr);
			target(d, 0, to);
			to->Release();
			const float vq[2][4] = { { 1.0f / g_postGlowW[i], 1.0f / g_postGlowH[i], 0, 0 }, { 1, 1, 0, 0 } };
			const float px[4] = { 1.0f / g_postGlowW[i + 1], 1.0f / g_postGlowH[i + 1], 0, 0 };
			O_SetVSConst(d, VS_BORROWED_FROM, &vq[0][0], 2);
			O_SetPSConst(d, 110, px, 1);
			O_SetTexture(d, 12, g_postGlow[i + 1]);
			O_SetPixelShader(d, g_postPS[2]);
			AirDraw(d);
		}
		O_SetRenderState(d, D3DRS_ALPHABLENDENABLE, FALSE);
		O_SetTexture(d, 12, nullptr);
		target(d, 0, rt);
		DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, IDirect3DSurface9*)>(DEV_SetDepthStencilSurface)(d, ds);
		if (ds) ds->Release();
	}
	// sharpening, bloom and grade in one go, back into the client's picture
	DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const D3DVIEWPORT9*)>(DEV_SetViewport)(d, &vp);
	O_SetRenderState(d, D3DRS_COLORWRITEENABLE, D3DCOLORWRITEENABLE_RED | D3DCOLORWRITEENABLE_GREEN | D3DCOLORWRITEENABLE_BLUE);
	const float v[2][4] = { { 1.0f / desc.Width, 1.0f / desc.Height, 0, 0 }, { 1, 1, 0, 0 } };
	const float gamma = clamp(g_postTune[2], 0.3f, 3.0f);
	const float c[4][4] = {
		{ 1.0f / desc.Width, 1.0f / desc.Height, 0, 0 },                                                                              // c110
		{ clamp(g_postTune[0], 0.0f, 0.14f), clamp(g_postTune[1], -1.0f, 3.0f), 1.0f / gamma, clamp(g_postTune[3], 0.2f, 3.0f) },     // c111 (beyond 0.14 the curve would turn back at white)
		{ g_sharpen ? clamp(g_postTune[5], 0.0f, 1.0f) : -1.0f, clamp(g_postTune[4], 0.0f, 8.0f), g_postTune[9], g_grade ? 1.0f : 0.0f },   // c112
		{ bloom ? strength / POST_LEVELS : 0.0f, clamp(g_postTune[10], 0.0f, 0.3f), 0, 0 },                                           // c113
	};
	O_SetVSConst(d, VS_BORROWED_FROM, &v[0][0], 2);
	O_SetPSConst(d, 110, &c[0][0], 4);
	// [post] bloomSun (2026-10-26): less of the bloom on the open sky round the sun - c114, c115 and the world's depth on s11
	// (0.99 and up = sky); without this frame's depth copy nothing changes. [post] sharpenEdges (2026-10-27) reads the same
	// depth: no sharpening across an edge in depth, c116 the world's projection for one over the depth (post_ps.hlsl)
	const bool edges = g_sharpen && g_sharpenEdges;
	IDirect3DTexture9* depthTex = (bloom || edges) && g_airDepth && g_airDepthFrame == g_frame ? g_airDepth : nullptr;
	float cut[8];
	SunCutConst(cut, (float)desc.Width / (float)desc.Height);
	cut[3] *= bloom && depthTex ? clamp(g_bloomSun, 0.0f, 1.0f) : 0.0f;
	O_SetPSConst(d, 114, cut, 2);
	const float edge[4] = { g_fr.proj._33, g_fr.proj._43, g_fr.worldMaxZ > 0.9f ? g_fr.worldMaxZ : 0.94f,
		edges && depthTex && g_fr.worldFrame == g_frame ? 1.0f : 0.0f };
	O_SetPSConst(d, 116, edge, 1);
	if (depthTex) {
		O_SetTexture(d, 11, depthTex);
		O_SetSamplerState(d, 11, D3DSAMP_ADDRESSU, D3DTADDRESS_CLAMP); O_SetSamplerState(d, 11, D3DSAMP_ADDRESSV, D3DTADDRESS_CLAMP);
		O_SetSamplerState(d, 11, D3DSAMP_MAGFILTER, D3DTEXF_POINT); O_SetSamplerState(d, 11, D3DSAMP_MINFILTER, D3DTEXF_POINT);
		O_SetSamplerState(d, 11, D3DSAMP_MIPFILTER, D3DTEXF_NONE);
	}
	O_SetTexture(d, 12, g_postScene);
	O_SetTexture(d, 13, bloom ? g_postGlow[0] : nullptr);
	O_SetPixelShader(d, g_postPS[3]);
	AirDraw(d);
	if (depthTex) O_SetTexture(d, 11, nullptr);
	rt->Release();

	// back to what the client had (a draw from memory leaves stream 0 empty)
	DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, IDirect3DVertexBuffer9*, UINT, UINT)>(DEV_SetStreamSource)(d, 0, S.vb0, S.offset0, S.stride0);
	if (S.decl) DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, IDirect3DVertexDeclaration9*)>(DEV_SetVertexDeclaration)(d, S.decl);
	else DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, DWORD)>(DEV_SetFVF)(d, S.fvf);
	O_SetVertexShader(d, S.vs);
	O_SetPixelShader(d, S.ps);
	O_SetVSConst(d, VS_BORROWED_FROM, &vsKept[0][0], 2);
	O_SetTexture(d, 12, nullptr); O_SetTexture(d, 13, nullptr);
	DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const D3DVIEWPORT9*)>(DEV_SetViewport)(d, &vpKept);
	for (int i = 0; i < NSTATES; i++) O_SetRenderState(d, STATES[i], kept[i]);
	if (g_postPasses++ == 0) Log("post: first pass in frame %ld - %ux%u, grade %d (contrast %g, colour %g, gamma %g, brightness %g, grain %g), sharpening %d (%g), bloom %d (strength %g, from %g on over %g)", g_frame,
		desc.Width, desc.Height, g_grade, g_postTune[0], g_postTune[1], g_postTune[2], g_postTune[3], g_postTune[4], g_sharpen, g_postTune[5], (int)bloom, g_postTune[6], g_postTune[7], g_postTune[8]);
}

// The world is over when the client turns to another target (its glow effect) or to a viewport with
// the full depth range (its interface). Then the pass over the world (where there is one), the
// picture's finish, and the names over heads on top.
// Comfy's parts at the world's end (comfy_bridge.cpp): the world's depth copied out (the same copy the haze reads), the
// body mask and the sun's shadow maps, then Comfy's sun shadows on the world - before the corners and the haze lie over
// it, so that the haze fades them with the distance as it fades everything else.
static void ComfyWorldEnd(IDirect3DDevice9* d) {
	if (CfStage() <= 0 || g_paused) return;
	{
	PerfPass perf(d, PF_CFWORLD);
	IDirect3DSurface9* rt = nullptr;
	if (FAILED(d->GetRenderTarget(0, &rt)) || !rt) return;
	D3DSURFACE_DESC desc; rt->GetDesc(&desc); rt->Release();
	IDirect3DTexture9* depth = nullptr;
	if (AirInit(d, desc.Width, desc.Height) && g_airDepth) {
		DWORD pointSize = 0; d->GetRenderState(D3DRS_POINTSIZE, &pointSize);
		O_SetTexture(d, 0, g_airDepth);
		O_SetRenderState(d, D3DRS_POINTSIZE, RESZ_CODE);
		O_SetRenderState(d, D3DRS_POINTSIZE, pointSize);
		O_SetTexture(d, 0, S.tex[0]);
		depth = g_airDepth;
		g_airDepthFrame = g_frame;    // the haze pass takes this copy (AirPass)
	}
	// The haze as the medium of Comfy's volumetric light (comfy_bridge.h CfHaze): this frame's numbers, the ones the
	// haze pass draws with (AirNumbers, once a frame).
	const bool numbers = AirNumbers();
	const float height = g_airTune[1] > 1.0f ? g_airTune[1] : 1.0f;
	g_cfHaze.on = numbers && g_air && !g_airBroken && Outdoors() ? 1 : 0;
	g_cfHaze.layer = g_an.layerEff; g_cfHaze.invHeight = 1.0f / height; g_cfHaze.base = g_airBase;
	g_cfHaze.layerFlag = g_airTune[11] > 0.5f ? 1.0f : 0.0f; g_cfHaze.thin = g_an.thinEff;
	g_cfHaze.camZ = g_fr.cam[2];
	g_cfHaze.zoneStart = g_an.zoneFog[0]; g_cfHaze.zoneInvStretch = g_an.zoneFog[1]; g_cfHaze.zoneMost = g_an.zoneFog[2];
	g_cfHaze.viewFwd[0] = g_fr.view._13; g_cfHaze.viewFwd[1] = g_fr.view._23; g_cfHaze.viewFwd[2] = g_fr.view._33;
	g_cfHaze.through = numbers ? g_an.through : 1.0f;
	CfWorldEnded(d, depth);
	StencilResync(d);
	}
	{ PerfPass perf(d, PF_CFSUN); CfSunShadows(d); }
	{ PerfPass perf(d, PF_CFVOL); CfVolumePrepare(d); }      // the light's march before the haze: the haze takes its shadow (s9, c106)
}

static inline void AirMaybe(IDirect3DDevice9* d, bool targetChange) {
	if (g_airDoneFrame == g_frame || !SceneFrame()) return;
	if (!targetChange && !(S.vp.MinZ == 0.0f && S.vp.MaxZ == 1.0f)) return;
	LabelUnbind(d);
	ComfyWorldEnd(d);
	{ PerfPass perf(d, PF_AIR); AirPass(d); }
	g_airDoneFrame = g_frame;
	if (CfStage() > 0 && !g_paused) { PerfPass perf(d, PF_CFAFTER); CfAfterHaze(d); }   // Comfy's volumetric light, lamps and rays over the haze
	{ PerfPass perf(d, PF_POST); PostPass(d); }
	{ PerfPass perf(d, PF_LABEL); LabelLay(d); }
	g_pfCur = PF_LATE;       // what the client draws from here on: its glow and its interface
}

// ---- device hooks ----
static HRESULT STDMETHODCALLTYPE H_CreateTexture(IDirect3DDevice9* d, UINT w, UINT h, UINT levels, DWORD usage, D3DFORMAT fmt, D3DPOOL pool, IDirect3DTexture9** out, HANDLE* shared) {
	PerfHook perfHook;
	HRESULT hr = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, UINT, UINT, DWORD, D3DFORMAT, D3DPOOL, IDirect3DTexture9**, HANDLE*)>(DEV_CreateTexture)(d, w, h, levels, usage, fmt, pool, out, shared);
	if (SUCCEEDED(hr) && out && *out && g_captureEvery > 0) g_tex[*out] = TexInfo{ w, h, levels, usage, fmt, pool, ++g_serial };
	return hr;
}
static HRESULT STDMETHODCALLTYPE H_CreateDepthStencilSurface(IDirect3DDevice9* d, UINT w, UINT h, D3DFORMAT fmt, D3DMULTISAMPLE_TYPE ms, DWORD quality, BOOL discard, IDirect3DSurface9** out, HANDLE* shared) {
	PerfHook perfHook;
	char fb[8];
	if (g_water && g_depthMode != 0 && ms == D3DMULTISAMPLE_NONE && (fmt == D3DFMT_D24S8 || fmt == D3DFMT_D24X8) && out) {
		IDirect3DTexture9* tex = nullptr;
		HRESULT hr = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, UINT, UINT, DWORD, D3DFORMAT, D3DPOOL, IDirect3DTexture9**, HANDLE*)>(DEV_CreateTexture)(
			d, w, h, 1, D3DUSAGE_DEPTHSTENCIL, FOURCC_INTZ, D3DPOOL_DEFAULT, &tex, nullptr);
		if (SUCCEEDED(hr) && tex) {
			hr = tex->GetSurfaceLevel(0, out);
			tex->Release(); // the surface the client holds keeps the texture alive
			Log("depth buffer %ux%u fmt %s created as an INTZ texture: %#lx, surface %p", w, h, FmtName(fmt, fb), hr, (void*)(SUCCEEDED(hr) ? *out : nullptr));
			if (SUCCEEDED(hr)) return hr;
		}
	}
	HRESULT hr = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, UINT, D3DFORMAT, D3DMULTISAMPLE_TYPE, DWORD, BOOL, IDirect3DSurface9**, HANDLE*)>(DEV_CreateDepthStencilSurface)(d, w, h, fmt, ms, quality, discard, out, shared);
	Log("depth buffer %ux%u fmt %s multisample %d: %#lx, surface %p", w, h, FmtName(fmt, fb), (int)ms, hr, (void*)(SUCCEEDED(hr) && out ? *out : nullptr));
	return hr;
}
// [shadow] readable (2026-10-12). The client asks for its buffers for refilling as "write only",
// and DXVK then puts them into memory that is quick to write and very slow to read: copying the
// 16 to 44 pieces of buildings a frame out of them cost 8 to 12 ms a frame at the Crossroads (run
// cm-272). So the proxy lets the client have these buffers without "write only" - they are made
// when the graphics start, so the switch works from the next start on. The proxy's own buffers
// stay as they are asked for (they come from its own code, not from the exe).
static long g_readableMade;
static bool ClientCode(const void* p) {
	static UINT_PTR lo, hi;
	if (!lo) {
		const BYTE* b = (const BYTE*)GetModuleHandleA(nullptr);
		const IMAGE_NT_HEADERS* nt = (const IMAGE_NT_HEADERS*)(b + ((const IMAGE_DOS_HEADER*)b)->e_lfanew);
		lo = (UINT_PTR)b; hi = lo + nt->OptionalHeader.SizeOfImage;
	}
	return (UINT_PTR)p >= lo && (UINT_PTR)p < hi;
}
static bool MakeReadable(DWORD& usage, const void* caller, const char* what, UINT bytes) {
	if (!g_readable || !(usage & D3DUSAGE_DYNAMIC) || !(usage & D3DUSAGE_WRITEONLY) || !ClientCode(caller)) return false;
	usage &= ~(DWORD)D3DUSAGE_WRITEONLY;
	if (g_readableMade++ < 12) Log("buffers: the client's %s buffer for refilling of %u bytes is made readable", what, bytes);
	return true;
}
static HRESULT STDMETHODCALLTYPE H_CreateVertexBuffer(IDirect3DDevice9* d, UINT bytes, DWORD usage, DWORD fvf, D3DPOOL pool, IDirect3DVertexBuffer9** out, HANDLE* shared) {
	PerfHook perfHook;
	MakeReadable(usage, _ReturnAddress(), "vertex", bytes);
	return DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, DWORD, DWORD, D3DPOOL, IDirect3DVertexBuffer9**, HANDLE*)>(DEV_CreateVertexBuffer)(d, bytes, usage, fvf, pool, out, shared);
}
static HRESULT STDMETHODCALLTYPE H_CreateIndexBuffer(IDirect3DDevice9* d, UINT bytes, DWORD usage, D3DFORMAT format, D3DPOOL pool, IDirect3DIndexBuffer9** out, HANDLE* shared) {
	PerfHook perfHook;
	MakeReadable(usage, _ReturnAddress(), "index", bytes);
	return DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, DWORD, D3DFORMAT, D3DPOOL, IDirect3DIndexBuffer9**, HANDLE*)>(DEV_CreateIndexBuffer)(d, bytes, usage, format, pool, out, shared);
}
static HRESULT STDMETHODCALLTYPE H_CreatePixelShader(IDirect3DDevice9* d, const DWORD* code, IDirect3DPixelShader9** out) {
	PerfHook perfHook;
	HRESULT hr = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const DWORD*, IDirect3DPixelShader9**)>(DEV_CreatePixelShader)(d, code, out);
	if (SUCCEEDED(hr) && out && *out && code) {
		size_t n = ShaderBytes(code);
		ShaderInfo si = { Fnv(code, n), (unsigned)n, code[0], ++g_serial, false, nullptr };
		si.ocean = g_oceanHashes.count(si.hash) != 0;
		si.plain = BakedPlain(d, code, n);
		g_ps[*out] = si;
		Log("pixel shader  #%d version %#lx bytes %u hash %08x%s%s", si.serial, si.version, si.bytes, si.hash, si.ocean ? "  <- the ocean shader" : "", si.plain ? "  <- terrain: a copy without the baked shadows made" : "");
	}
	return hr;
}
// Whether a vertex shader reads the rows of numbers the client gives a model's light in (c10..c12):
// the shaders for parts drawn in their own colour alone do not, and for those the rows hold what
// the draw before left there.
static std::unordered_map<void*, bool> g_vsLit;
static bool VsUsesLight(const DWORD* code) {
	if (!code || (code[0] >> 16) != 0xFFFE) return false;
	const bool sized = (code[0] & 0xFFFF) >= 0x0200;      // from 2.0 on an instruction says how long it is
	for (size_t i = 1; i < 16384; ) {
		const DWORD t = code[i];
		if (t == 0x0000FFFF) break;
		const DWORD op = t & 0xFFFF;
		if (op == 0xFFFE) { i += 1 + ((t >> 16) & 0x7FFF); continue; }      // a comment
		size_t len = 0;
		if (sized) len = (t >> 24) & 0xF;
		else if (op == 0x51) len = 5;                                       // def: a register and four numbers
		else while (len < 8 && (code[i + 1 + len] & 0x80000000)) len++;     // 1.x: every parameter has the top bit set, no instruction has
		if (op != 0x51 && op != 0x1F && op != 0x30 && op != 0x2F)
			for (size_t k = 1; k <= len; k++) {
				const DWORD a = code[i + k];
				const DWORD type = ((a >> 28) & 7) | ((a >> 8) & 0x18), reg = a & 0x7FF;
				if ((a & 0x80000000) && type == 2 && reg >= 10 && reg <= 12) return true;
			}
		i += 1 + len;
	}
	return false;
}
static HRESULT STDMETHODCALLTYPE H_CreateVertexShader(IDirect3DDevice9* d, const DWORD* code, IDirect3DVertexShader9** out) {
	PerfHook perfHook;
	HRESULT hr = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const DWORD*, IDirect3DVertexShader9**)>(DEV_CreateVertexShader)(d, code, out);
	if (SUCCEEDED(hr) && out && *out && code) g_vsLit[*out] = VsUsesLight(code);
	if (SUCCEEDED(hr) && out && *out && code && g_captureEvery > 0) {
		size_t n = ShaderBytes(code);
		g_vs[*out] = ShaderInfo{ Fnv(code, n), (unsigned)n, code[0], ++g_serial, false };
	}
	return hr;
}
// The game's full-screen glow (ffxGlow), its last draw: the client's shader FFXGlow (ps_2_0, the same code in both of its
// permutations) adds the picture's square to it and cuts the sum off at white - the sky's green and blue stood at 255 from
// the top to the horizon, and the haze that takes its colour from the sky with them (haze run sky1, 2026-10-16). While
// [post] grade and [post] glowSoft are on, the proxy's glow_ps.hlsl stands in for it: the same sum, run softly into white.
// Without the shader file or with the glow off in the game nothing changes.
static const unsigned GLOW_HASH = 0x106e61eeu;
static IDirect3DPixelShader9* g_glowPS;
static bool g_glowBroken;
static long g_glowSwaps;
static IDirect3DPixelShader9* GlowSoftPS(IDirect3DDevice9* d) {
	if (g_glowPS || g_glowBroken) return g_glowPS;
	size_t n = 0;
	DWORD* code = (DWORD*)LoadFile("cmproxy_glow_ps.bin", &n);
	HRESULT hr = E_FAIL;
	if (code) hr = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const DWORD*, IDirect3DPixelShader9**)>(DEV_CreatePixelShader)(d, code, &g_glowPS);
	free(code);
	Log("glow: the game's glow runs softly into white - the proxy's shader for it %#lx", hr);
	if (FAILED(hr) || !g_glowPS) { g_glowPS = nullptr; g_glowBroken = true; }
	return g_glowPS;
}
// [post] glowSun (2026-10-26, the owner: the sun still too bright to look into, the rays kept): round the sun on the screen
// the game's glow lifts the bright sky by less - by glowSun at the sun, by nothing from [post] sunRadius screen heights on
// (glow_ps.hlsl c30, c31; the sun's place: SunCutConst).
static long g_glowSunLogs;
static void GlowSunConst(IDirect3DDevice9* d) {
	float c[8];
	SunCutConst(c, S.vp.Height ? (float)S.vp.Width / (float)S.vp.Height : 1.0f);
	c[3] *= g_glowSun < 0.0f ? 0.0f : g_glowSun > 1.0f ? 1.0f : g_glowSun;
	O_SetPSConst(d, 30, c, 2);
	if (g_glowSunLogs++ % 3600 == 0) Log("glow: round the sun (frame %ld) - the sun on the screen at %.3f %.3f, %.2f of the lift taken off there, none from %g screen heights on", g_frame, c[0], c[1], c[3], g_sunRadius);
}
static HRESULT STDMETHODCALLTYPE H_SetPixelShader(IDirect3DDevice9* d, IDirect3DPixelShader9* s) {
	PerfHook perfHook;
	S.ps = s;
	S.psOcean = false; S.psPlain = nullptr; S.psInfo = nullptr;
	if (s) { auto it = g_ps.find(s); S.psOcean = it != g_ps.end() && it->second.ocean; S.psPlain = it != g_ps.end() ? it->second.plain : nullptr; S.psInfo = it != g_ps.end() ? &it->second : nullptr; }
	if (S.psInfo && S.psInfo->hash == GLOW_HASH && g_grade && g_glowSoft && !g_paused) {
		if (IDirect3DPixelShader9* soft = GlowSoftPS(d)) {
			if (g_glowSwaps++ == 0) Log("glow: frame %ld - the game's glow drawn with the proxy's shader (soft into white; round the sun %g less, to %g screen heights)", g_frame, g_glowSun, g_sunRadius);
			GlowSunConst(d);
			return O_SetPixelShader(d, soft);
		}
	}
	// the terrain's shader with less of its baked shadow while Comfy's sun shadows draw (comfy\terrainshade.cpp)
	return O_SetPixelShader(d, CfPixelShader(d, s));
}
static HRESULT STDMETHODCALLTYPE H_SetVertexShader(IDirect3DDevice9* d, IDirect3DVertexShader9* s) {
	PerfHook perfHook;
	CfVertexShader(s);
	S.vs = s;
	S.vsLit = false;
	if (s) { auto it = g_vsLit.find(s); S.vsLit = it != g_vsLit.end() && it->second; }
	return O_SetVertexShader(d, s);
}
static HRESULT STDMETHODCALLTYPE H_SetVertexDeclaration(IDirect3DDevice9* d, IDirect3DVertexDeclaration9* v) {
	PerfHook perfHook;
	S.decl = v;
	return DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, IDirect3DVertexDeclaration9*)>(DEV_SetVertexDeclaration)(d, v);
}
static HRESULT STDMETHODCALLTYPE H_SetFVF(IDirect3DDevice9* d, DWORD fvf) {
	PerfHook perfHook;
	S.fvf = fvf; S.decl = nullptr;
	return DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, DWORD)>(DEV_SetFVF)(d, fvf);
}
static HRESULT STDMETHODCALLTYPE H_SetTexture(IDirect3DDevice9* d, DWORD stage, IDirect3DBaseTexture9* t) {
	PerfHook perfHook;
	if (stage < 8) S.tex[stage] = t;
	return O_SetTexture(d, stage, t);
}
static HRESULT STDMETHODCALLTYPE H_SetRenderState(IDirect3DDevice9* d, D3DRENDERSTATETYPE state, DWORD value) {
	PerfHook perfHook;
	CfRenderState(state, value);      // the client's own value (Comfy mirrors the fog)
	if (g_labelBound && (state == D3DRS_SEPARATEALPHABLENDENABLE || state == D3DRS_SRCBLENDALPHA || state == D3DRS_DESTBLENDALPHA || state == D3DRS_COLORWRITEENABLE)) LabelUnbind(d);
	if ((unsigned)state < 256) S.rs[state] = value;
	// research ([test] deviceFog = 0): the device's fog off for every draw (with [test] modelFog = 0 no fog
	// of the client's is left at all - what colour things have without any)
	if (state == D3DRS_FOGENABLE && g_testNoDeviceFog) return O_SetRenderState(d, state, FALSE);
	// the world's fog: the horizon pass sets 0 and 1, everything else in the world the real distances
	if (state == D3DRS_FOGEND && g_logAirZone) {
		if (g_fogSeen.frame != g_frame) { g_fogSeen.frame = g_frame; g_fogSeen.n = 0; g_fogSeen.otherProj = 0; g_fogSeen.worldDraws = 0; }
		const float e = *(float*)&value;
		if (g_fogSeen.n++ == 0) { g_fogSeen.lo = g_fogSeen.hi = e; }
		if (e < g_fogSeen.lo) g_fogSeen.lo = e; if (e > g_fogSeen.hi) g_fogSeen.hi = e;
		g_fogSeen.last = e;
	}
	if (state == D3DRS_FOGEND && *(float*)&value > 1.5f) g_worldFogEnd = *(float*)&value;
	if (state == D3DRS_FOGSTART && *(float*)&value > 0.0f) g_worldFogStart = *(float*)&value;
	if (state == D3DRS_FOGEND || state == D3DRS_FOGSTART) {
		float start = *(float*)&S.rs[D3DRS_FOGSTART], end = *(float*)&S.rs[D3DRS_FOGEND];
		if (end > 1.5f && end > start && FogOurs(end)) {
			DeviceFog(start, end);
			g_fogTouched = true;
			O_SetRenderState(d, D3DRS_FOGSTART, *(DWORD*)&start);
			return O_SetRenderState(d, D3DRS_FOGEND, *(DWORD*)&end);
		}
		if (g_fogTouched) {
			// not ours any more: the device gets both of the client's values back, whichever it just set
			g_fogTouched = false;
			O_SetRenderState(d, D3DRS_FOGSTART, S.rs[D3DRS_FOGSTART]);
			return O_SetRenderState(d, D3DRS_FOGEND, S.rs[D3DRS_FOGEND]);
		}
	}
	return O_SetRenderState(d, state, value);
}
static HRESULT STDMETHODCALLTYPE H_SetTransform(IDirect3DDevice9* d, D3DTRANSFORMSTATETYPE state, const D3DMATRIX* m) {
	PerfHook perfHook;
	CfTransform(state, m);
	if (m) {
		if (state == D3DTS_WORLD) S.world = *m; else if (state == D3DTS_VIEW) S.view = *m; else if (state == D3DTS_PROJECTION) S.proj = *m;
	}
	return DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DTRANSFORMSTATETYPE, const D3DMATRIX*)>(DEV_SetTransform)(d, state, m);
}
static HRESULT STDMETHODCALLTYPE H_SetLight(IDirect3DDevice9* d, DWORD index, const D3DLIGHT9* l) {
	PerfHook perfHook;
	CfLight(index, l);
	if (index == 0 && l) S.light0 = *l;
	return DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, DWORD, const D3DLIGHT9*)>(DEV_SetLight)(d, index, l);
}
static HRESULT STDMETHODCALLTYPE H_LightEnable(IDirect3DDevice9* d, DWORD index, BOOL on) {
	PerfHook perfHook;
	CfLightEnable(index, on);
	if (index == 0) S.light0On = on;
	if (index < 32) g_lightsOn = on ? g_lightsOn | (1u << index) : g_lightsOn & ~(1u << index);
	return DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, DWORD, BOOL)>(DEV_LightEnable)(d, index, on);
}
static HRESULT STDMETHODCALLTYPE H_SetMaterial(IDirect3DDevice9* d, const D3DMATERIAL9* m) {
	PerfHook perfHook;
	if (m) S.material = *m;
	return DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const D3DMATERIAL9*)>(DEV_SetMaterial)(d, m);
}
static HRESULT STDMETHODCALLTYPE H_SetStreamSource(IDirect3DDevice9* d, UINT n, IDirect3DVertexBuffer9* vb, UINT offset, UINT stride) {
	PerfHook perfHook;
	if (n == 0) { S.vb0 = vb; S.offset0 = offset; S.stride0 = stride; }
	return O_SetStreamSource(d, n, vb, offset, stride);
}
static HRESULT STDMETHODCALLTYPE H_SetIndices(IDirect3DDevice9* d, IDirect3DIndexBuffer9* ib) {
	PerfHook perfHook;
	S.ib = ib;
	return O_SetIndices(d, ib);
}
static HRESULT STDMETHODCALLTYPE H_SetVertexShaderConstantF(IDirect3DDevice9* d, UINT reg, const float* v, UINT n) {
	PerfHook perfHook;
	CfConstants(reg, v, n);           // the client's own values: Comfy's shadow cache replays its models with them
	// kept for the shadow map: it draws the client's models once more with their own vertex shaders
	if (v && reg < 256) {
		memcpy(g_vsConst[reg], v, (reg + n > 256 ? 256 - reg : n) * sizeof(float[4]));
		g_vsLast[g_vsWrites & 3][0] = reg; g_vsLast[g_vsWrites & 3][1] = n; g_vsWrites++;
		if (reg == 31) g_vsBoneCalls[0]++; else if (reg > 31) g_vsBoneCalls[1]++; else if (reg + n > 31) g_vsBoneCalls[2]++;
		if (reg + n > 31 && (long)n > g_vsBoneCalls[3]) g_vsBoneCalls[3] = (long)n;
		if (reg <= 31 && reg + n > 31) g_vsBonesTop = reg + n;                 // a model's bones begin at c31 ...
		else if (reg > 31 && reg == g_vsBonesTop) g_vsBonesTop = reg + n;      // ... and may come in pieces
	}
	// while the grid has registers on loan, what the client writes there is what it gets back
	if (g_vsBorrowed && v)
		for (UINT r = reg; r < reg + n; r++)
			if (r >= VS_BORROWED_FROM && r < VS_BORROWED_FROM + VS_BORROWED) memcpy(g_vsSaved[r - VS_BORROWED_FROM], v + (r - reg) * 4, 4 * sizeof(float));
	// the models' fog (see FogShare): c30 = (-1 / (end - start), end / (end - start)); only a value that
	// is the world's fog is touched
	// (research, 2026-10-15: the owner's trees stood paler in the fog than the land - how many of the
	// models' fog values are stretched, how many are left, and the last one left, every 3000 frames)
	if (v && reg <= 30 && reg + n > 30 && n <= 256) {
		static long seen, stretched, told = -100000; static float lastEnd, lastStart, lastWorld; static int lastOurs;
		float a = v[(30 - reg) * 4], b = v[(30 - reg) * 4 + 1];
		seen++;
		const bool take = a < 0.0f && b > 0.0f && g_worldFogEnd > 1.5f && FogOurs(g_worldFogEnd) && fabsf(-b / a - g_worldFogEnd) < 0.01f * g_worldFogEnd;
		if (take) stretched++;
		else if (a < 0.0f) { lastEnd = -b / a; lastStart = (1.0f - b) / a; lastWorld = g_worldFogEnd; lastOurs = FogOurs(g_worldFogEnd) ? 1 : 0; }
		// the values left, by kind, in the frames of the world (the sky dome drawn): start..end rounded to
		// 10 yards, against the world's end, and why - 0 no fog (a >= 0), 1 not ours, 2 another end
		static struct { int start, end, world, why; long n; } kinds[10]; static int nk;
		if (!take && g_fr.skyFrame >= g_frame - 1) {
			const int why = !(a < 0.0f) ? 0 : !(g_worldFogEnd > 1.5f && FogOurs(g_worldFogEnd)) ? 1 : 2;
			const int st = why ? (int)floorf((1.0f - b) / a / 10.0f + 0.5f) * 10 : 0, en = why ? (int)floorf(-b / a / 10.0f + 0.5f) * 10 : 0, wo = (int)floorf(g_worldFogEnd + 0.5f);
			int k = 0;
			while (k < nk && !(kinds[k].start == st && kinds[k].end == en && kinds[k].world == wo && kinds[k].why == why)) k++;
			if (k == nk && nk < 10) { kinds[nk].start = st; kinds[nk].end = en; kinds[nk].world = wo; kinds[nk].why = why; kinds[nk].n = 0; nk++; }
			if (k < nk) kinds[k].n++;
		}
		if (g_frame - told > 3000) {
			told = g_frame;
			Log("models' fog: %ld values of c30 seen, %ld stretched; the last one left: %.0f..%.0f against the world's end %.0f (ours %d)", seen, stretched, lastStart, lastEnd, lastWorld, lastOurs);
			for (int k = 0; k < nk; k++) Log("   left in the world: %ld x %d..%d against the world's end %d (why %d)", kinds[k].n, kinds[k].start, kinds[k].end, kinds[k].world, kinds[k].why);
		}
	}
	// research ([test] modelFog = 0): every model without its fog (c30 = 0, 1: the factor 1 everywhere) - what
	// colour a model has when no fog lies on it (the owner, 2026-10-15, of small bluish trees: "they look to
	// me rather like the fog's colour")
	if (v && g_testNoModelFog && reg <= 30 && reg + n > 30 && n <= 256) {
		float copy[256 * 4];
		memcpy(copy, v, n * 4 * sizeof(float));
		copy[(30 - reg) * 4] = 0.0f; copy[(30 - reg) * 4 + 1] = 1.0f;
		return O_SetVSConst(d, reg, copy, n);
	}
	// Writes of any length: the client hands c30 over together with the bones, up to 250 registers at once (c6+250,
	// c17+77 ...). Until 2026-10-15 only writes of up to 64 were taken - those models kept the game's whole fog and
	// stood flat in its colour, which ones changing with what was in view (impostor phase 0, Gilneas, runs p0a/p0b).
	if (v && reg <= 30 && reg + n > 30 && n <= 256 && g_worldFogEnd > 1.5f && FogOurs(g_worldFogEnd)) {
		float a = v[(30 - reg) * 4], b = v[(30 - reg) * 4 + 1];
		if (a < 0.0f && b > 0.0f) {
			float start = (1.0f - b) / a, end = -b / a;
			// The models' fog begins BEFORE the camera: -155 yards at a render distance of 777 (run treeD,
			// Gilneas). Until 2026-10-15 a start under 0 was not taken - not one of the models' values was
			// stretched, and with [fog] atmo the trees stood in the game's full fog, paler than the land
			// around them (the owner: "objects, here trees, are hit by the fog differently than terrain").
			if (fabsf(end - g_worldFogEnd) < 0.01f * g_worldFogEnd && start < end) {
				float copy[256 * 4];
				memcpy(copy, v, n * 4 * sizeof(float));
				DeviceFog(start, end);
				copy[(30 - reg) * 4] = -1.0f / (end - start); copy[(30 - reg) * 4 + 1] = end / (end - start);
				return O_SetVSConst(d, reg, copy, n);
			}
		}
	}
	return O_SetVSConst(d, reg, v, n);
}
static HRESULT STDMETHODCALLTYPE H_SetRenderTarget(IDirect3DDevice9* d, DWORD index, IDirect3DSurface9* s) {
	PerfHook perfHook;
	if (g_frameLog) F("     SetRenderTarget %lu %p", index, (void*)s);
	LabelUnbind(d);
	if (index == 0 && SceneFrame() && g_airDoneFrame != g_frame) { WaterFlush(d); VsGiveBack(d); AirMaybe(d, true); }
	HRESULT hr = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, DWORD, IDirect3DSurface9*)>(DEV_SetRenderTarget)(d, index, s);
	if (index == 0) d->GetViewport(&S.vp);   // a new target brings a viewport of its own
	return hr;
}
// With its glow effect on, the client copies the finished world into a texture, blurs a small copy
// of that and draws both back over the picture. The air has to be in the picture before that copy.
static HRESULT STDMETHODCALLTYPE H_StretchRect(IDirect3DDevice9* d, IDirect3DSurface9* src, const RECT* srcRect, IDirect3DSurface9* dst, const RECT* dstRect, D3DTEXTUREFILTERTYPE filter) {
	PerfHook perfHook;
	if (g_frameLog) F("     StretchRect %p -> %p", (void*)src, (void*)dst);
	LabelUnbind(d);
	if (SceneFrame() && g_airDoneFrame != g_frame) { WaterFlush(d); VsGiveBack(d); AirMaybe(d, true); }
	return DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, IDirect3DSurface9*, const RECT*, IDirect3DSurface9*, const RECT*, D3DTEXTUREFILTERTYPE)>(DEV_StretchRect)(d, src, srcRect, dst, dstRect, filter);
}
static HRESULT STDMETHODCALLTYPE H_SetViewport(IDirect3DDevice9* d, const D3DVIEWPORT9* v) {
	PerfHook perfHook;
	if (v) S.vp = *v;
	return DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const D3DVIEWPORT9*)>(DEV_SetViewport)(d, v);
}
static HRESULT STDMETHODCALLTYPE H_SetDepthStencilSurface(IDirect3DDevice9* d, IDirect3DSurface9* s) {
	PerfHook perfHook;
	if (g_frameLog) F("     SetDepthStencilSurface %p", (void*)s);
	LabelUnbind(d);
	return DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, IDirect3DSurface9*)>(DEV_SetDepthStencilSurface)(d, s);
}
static HRESULT STDMETHODCALLTYPE H_Clear(IDirect3DDevice9* d, DWORD count, const D3DRECT* rects, DWORD flags, D3DCOLOR color, float z, DWORD stencil) {
	PerfHook perfHook;
	if (g_frameLog) F("     Clear flags %#lx color %08lx z %g", flags, color, z);
	LabelUnbind(d);
	// the kinds of light per pixel go with the depth they belong to (the client knows of no stencil)
	if (g_stencilHas && (flags & D3DCLEAR_ZBUFFER) && !(flags & D3DCLEAR_STENCIL)) {
		IDirect3DSurface9* zs = nullptr; D3DSURFACE_DESC zd;
		if (SUCCEEDED(d->GetDepthStencilSurface(&zs)) && zs) {
			if (SUCCEEDED(zs->GetDesc(&zd)) && zd.Format == D3DFMT_D24S8) { flags |= D3DCLEAR_STENCIL; stencil = 0; }
			zs->Release();
		}
	}
	return DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, DWORD, const D3DRECT*, DWORD, D3DCOLOR, float, DWORD)>(DEV_Clear)(d, count, rects, flags, color, z, stencil);
}
static HRESULT STDMETHODCALLTYPE H_BeginScene(IDirect3DDevice9* d) {
	PerfHook perfHook;
	if (g_frameLog) F("     BeginScene");
	CfBeginScene(d);
	return DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*)>(DEV_BeginScene)(d);
}
static HRESULT STDMETHODCALLTYPE H_EndScene(IDirect3DDevice9* d) {
	PerfHook perfHook;
	if (g_frameLog) F("     EndScene");
	LabelLay(d);          // a frame whose world was not followed by anything
	return DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*)>(DEV_EndScene)(d);
}
static HRESULT STDMETHODCALLTYPE H_DrawPrimitive(IDirect3DDevice9* d, D3DPRIMITIVETYPE type, UINT start, UINT prims) {
	PerfHook perfHook;
	LogDraw(d, "DP  ", type, prims, 0);
	LabelUnbind(d);
	if (CfDrawNote(d, false, type, 0, 0, 0, start, prims)) return D3D_OK;
	ClassMark(d, type, 0, 0, 0, 0, 0);
	if (ShadowBlob()) return D3D_OK;
	WaterFlush(d); VsGiveBack(d);
	AirMaybe(d, false);
	PerfDrawKind(d, g_airDoneFrame == g_frame ? PF_LATE : PF_CLIENT);
	HRESULT hr;
	if (CfDrawTake(d, false, type, 0, 0, 0, start, prims, &hr)) return hr;     // Comfy's grass in the wind
	PerfTicks pt(PC_DRAWS);
	if (g_perfOn) g_pcDraws++;
	return DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DPRIMITIVETYPE, UINT, UINT)>(DEV_DrawPrimitive)(d, type, start, prims);
}
// ---- which terrain the client draws ([log] terrain = N: every N frames one frame is counted) ----
// A terrain chunk is a draw of 145 vertices with 24 bytes each and no vertex shader in the world's
// depth range. Its first vertex is read from the client's buffer and taken through the world and
// view matrix: how far the chunk is from the camera. Research into where the real terrain ends.
static void** g_dipRet;          // where the return address of the draw hook at hand stands on the stack; below it the client's frame pointer
static struct TerrainCount { bool on; int chunks, shaded, bins[16]; float nearest, farthest, farShaded, alongX, alongY; } g_tc;
static float g_tcBox[5];         // over all counted frames: the least and the most of the chunks' places along the world's x and y, seen from the camera, and the farthest
static void TerrainProbe(INT base, UINT minIndex, UINT verts) {
	if (!g_tc.on || (verts != 145 && verts != 41) || S.stride0 != 24 || S.vs || !S.vb0 || S.vp.MaxZ < 0.93f || S.vp.MaxZ > 0.95f) return;
	void* data = nullptr;
	UINT first = (UINT)(base + (INT)minIndex);
	if (FAILED(S.vb0->Lock(S.offset0 + first * 24, verts * 24, &data, D3DLOCK_READONLY)) || !data) return;
	const float* v = (const float*)((const BYTE*)data + (verts / 2) * 24);        // the middle vertex of the chunk (145 vertices, far off 41)
	float p[3] = { v[0], v[1], v[2] };
	S.vb0->Unlock();
	D3DMATRIX wv; MatMul(S.world, S.view, wv);
	float x = p[0] * wv._11 + p[1] * wv._21 + p[2] * wv._31 + wv._41, y = p[0] * wv._12 + p[1] * wv._22 + p[2] * wv._32 + wv._42, z = p[0] * wv._13 + p[1] * wv._23 + p[2] * wv._33 + wv._43;
	float dist = sqrtf(x * x + y * y + z * z);
	// the same along the world's own two level axes (a square of chunks shows as equal reaches there)
	float sx = x * S.view._11 + y * S.view._12 + z * S.view._13, sy = x * S.view._21 + y * S.view._22 + z * S.view._23;
	if (sx < g_tcBox[0]) g_tcBox[0] = sx;
	if (sx > g_tcBox[1]) g_tcBox[1] = sx;
	if (sy < g_tcBox[2]) g_tcBox[2] = sy;
	if (sy > g_tcBox[3]) g_tcBox[3] = sy;
	if (dist > g_tcBox[4]) g_tcBox[4] = dist;
	float wx = fabsf(sx), wy = fabsf(sy);
	if (wx > g_tc.alongX) g_tc.alongX = wx;
	if (wy > g_tc.alongY) g_tc.alongY = wy;
	// once: who in the client asked for this draw (the chain of return addresses), for the far and for a near chunk
	static int said;
	if (said < 2 && ((said == 0 && dist > 900.0f) || (said == 1 && dist < 200.0f))) {
		// the client's functions keep frame pointers: return address, then frame by frame up the stack
		char line[400]; int n = 0;
		if (g_dipRet) {
			n += snprintf(line + n, sizeof line - n, " %p", g_dipRet[0]);
			void** fp = (void**)g_dipRet[-1];
			for (int i = 0; i < 14 && n < 380; i++) {
				if ((UINT_PTR)fp <= (UINT_PTR)g_dipRet || (UINT_PTR)fp > (UINT_PTR)g_dipRet + 0x40000 || ((UINT_PTR)fp & 3)) break;
				n += snprintf(line + n, sizeof line - n, " %p", fp[1]);
				fp = (void**)fp[0];
			}
		}
		Log("terrain: a chunk %.0f yards off (%u vertices, pixel shader %d) was drawn from:%s", dist, verts, S.ps ? 1 : 0, line);
		said++;
	}
	if (!g_tc.chunks || dist < g_tc.nearest) g_tc.nearest = dist;
	if (dist > g_tc.farthest) g_tc.farthest = dist;
	g_tc.chunks++;
	if (S.ps) { g_tc.shaded++; if (dist > g_tc.farShaded) g_tc.farShaded = dist; }
	int bin = (int)(dist / 200.0f); if (bin > 15) bin = 15;
	g_tc.bins[bin]++;
}
// [test] dropLand = D (2026-10-26, for [far] cover): whether the draw at hand is one of the client's terrain chunks whose
// middle lies farther than D yards from the camera - left out then, as if the client had not made it yet (a fast
// flight), so that a standing camera shows what the far land does where the client lacks ground (far_depth.hlsli counts
// the same distance as not made).
static bool TerrainDrop(INT base, UINT minIndex, UINT verts) {
	if ((verts != 145 && verts != 41) || S.stride0 != 24 || S.vs || !S.vb0 || S.vp.MaxZ < 0.93f || S.vp.MaxZ > 0.95f) return false;
	void* data = nullptr;
	const UINT first = (UINT)(base + (INT)minIndex);
	if (FAILED(S.vb0->Lock(S.offset0 + first * 24, verts * 24, &data, D3DLOCK_READONLY | D3DLOCK_NOOVERWRITE)) || !data) return false;
	const float* v = (const float*)((const BYTE*)data + (verts / 2) * 24);
	const float p[3] = { v[0], v[1], v[2] };
	S.vb0->Unlock();
	D3DMATRIX wv; MatMul(S.world, S.view, wv);
	const float x = p[0] * wv._11 + p[1] * wv._21 + p[2] * wv._31 + wv._41, y = p[0] * wv._12 + p[1] * wv._22 + p[2] * wv._32 + wv._42, z = p[0] * wv._13 + p[1] * wv._23 + p[2] * wv._33 + wv._43;
	return sqrtf(x * x + y * y + z * z) > (float)g_testDropLand;
}
// How many chunks each loaded tile holds ([log] terrain, with the count above): read from the client's
// own tables (build 5875: 64 x 64 pointers to the loaded tiles at 0xC96318, in a tile 256 pointers to
// its chunks from +0x278 on; the chunk rectangle the client draws from at 0xC7B2A8). Research.
static void TileReport() {
	if (!HorizonVar()) return;               // the known exe only
	__try {
		const int* rect = (const int*)0xC7B2A8;          // min x, min y, max x, max y, in chunks
		int cx = (rect[0] + rect[2]) / 2, cy = (rect[1] + rect[3]) / 2, tx = cx >> 4, ty = cy >> 4;
		void** tiles = (void**)0xC96318;
		char line[512]; int n = 0, loaded = 0, chunks = 0;
		float farthest = 0.0f;
		for (int a = tx - 5; a <= tx + 5; a++) {
			for (int b = ty - 5; b <= ty + 5; b++) {
				int have = -1;
				if (a >= 0 && a < 64 && b >= 0 && b < 64 && tiles[a * 64 + b]) {
					void** ch = (void**)((BYTE*)tiles[a * 64 + b] + 0x278);
					have = 0;
					for (int i = 0; i < 256; i++) if (ch[i]) {
						have++;
						float dx = (float)((a << 4) + (i >> 4) - cx), dy = (float)((b << 4) + (i & 15) - cy), dist = sqrtf(dx * dx + dy * dy) * 33.3333f;
						if (dist > farthest) farthest = dist;
					}
					loaded++; chunks += have;
				}
				if (n < 500) n += have < 0 ? snprintf(line + n, sizeof line - n, "   .") : snprintf(line + n, sizeof line - n, " %3d", have);
			}
			if (n < 500) n += snprintf(line + n, sizeof line - n, " |");
		}
		Log("tiles: the camera in chunk %d %d, the draw rectangle %d..%d %d..%d; %d tiles loaded with %d chunks made, the farthest %.0f yards off; chunks per tile, rows = tile x %d..%d:%s", cx, cy,
			rect[0], rect[2], rect[1], rect[3], loaded, chunks, farthest, tx - 5, tx + 5, line);
	} __except (EXCEPTION_EXECUTE_HANDLER) {
		Log("tiles: the client's tables could not be read");
	}
}

static void TerrainReport() {
	if (g_tc.on) {
		char line[256]; int n = 0;
		for (int i = 0; i < 16 && n < 240; i++) n += snprintf(line + n, sizeof line - n, " %d", g_tc.bins[i]);
		Log("terrain in frame %ld: %d chunks drawn, %.0f to %.0f yards from the camera (along the world's x at most %.0f, along y %.0f); %d of them with a pixel shader, to %.0f yards; fog %g..%g; per 200 yards:%s", g_frame,
			g_tc.chunks, g_tc.nearest, g_tc.farthest, g_tc.alongX, g_tc.alongY, g_tc.shaded, g_tc.farShaded, g_worldFogStart, g_worldFogEnd, line);
		Log("terrain so far: chunks from %.0f to %.0f along the world's x and from %.0f to %.0f along y, seen from the camera; the farthest %.0f yards", g_tcBox[0], g_tcBox[1], g_tcBox[2], g_tcBox[3], g_tcBox[4]);
		if ((g_frame % 600) < g_terrainEvery) TileReport();
	}
	memset(&g_tc, 0, sizeof g_tc);
	g_tc.on = g_terrainEvery > 0 && ((g_frame + 1) % g_terrainEvery) == 0;
}

#pragma optimize("y", off)      // frame pointers from here on: the hook below hands out where its return address stands
static HRESULT STDMETHODCALLTYPE H_DrawIndexedPrimitive(IDirect3DDevice9* d, D3DPRIMITIVETYPE type, INT base, UINT minIndex, UINT verts, UINT start, UINT prims) {
	PerfHook perfHook;
	g_dipRet = (void**)_AddressOfReturnAddress();
	g_logStart = start; g_logBase = base;
	LogDraw(d, "DIP ", type, prims, verts);
	g_vsWrites = 0;
	if (ShadowBlob()) return D3D_OK;
	if (LabelIs(type)) {
		WaterFlush(d); VsGiveBack(d);
		if (LabelBind(d)) {
			g_labelDraws++;
			if (g_frameLog) F("      (a name: into the names' picture)");
			return DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DPRIMITIVETYPE, INT, UINT, UINT, UINT, UINT)>(DEV_DrawIndexedPrimitive)(d, type, base, minIndex, verts, start, prims);
		}
	} else LabelUnbind(d);
	// Comfy's parts see the client's draw as the client set it: the shadow cache, the lamps, the body mask
	if (CfDrawNote(d, true, type, base, minIndex, verts, start, prims)) return D3D_OK;
	ClassMark(d, type, base, minIndex, verts, start, prims);
	TerrainProbe(base, minIndex, verts);
	if (g_testDropLand > 0 && !g_paused && TerrainDrop(base, minIndex, verts)) return D3D_OK;
	DoodadNote();
	ImpProbe(d);
	// the impostors draw once a frame, at the first model draw of the world (the same test as ImpPass's own)
	if (g_perfOn && g_imp && !g_paused && !g_impBroken && g_impFrame != g_frame && S.vs && S.vp.MinZ == 0.0f && S.vp.MaxZ >= 0.93f && S.vp.MaxZ <= 0.95f && g_fr.worldFrame == g_frame) {
		PerfPass pp(d, PF_IMP);
		ImpPass(d);
	} else ImpPass(d);
	ImpLightTake(d);
	g_dipBase = base; g_dipMin = minIndex; g_dipVerts = verts;
	if (S.psOcean && !S.vs) WaterReachNote();
	bool ours;
	{ PerfTicks pt(PC_WATER); ours = WaterBegin(d); }
	if (!ours) { { PerfTicks pt(PC_WATER); WaterFlush(d); } VsGiveBack(d); AirMaybe(d, false); }
	const int clientPart = g_airDoneFrame == g_frame ? PF_LATE : PF_CLIENT;
	if (ours) PerfDrawKind(d, PF_WATER);
	// the world's projection, view and sun: taken once a frame from the first lit, fogged draw without a vertex shader
	if (g_fr.worldFrame != g_frame && S.vp.MaxZ > 0.93f && S.vp.MaxZ < 0.95f && !S.vs && S.rs[D3DRS_FOGENABLE] && S.rs[D3DRS_LIGHTING] && S.proj._34 > 0.5f) {
		g_fr.worldFrame = g_frame; g_fr.proj = S.proj; g_fr.view = S.view; g_fr.sun = S.light0; g_fr.fog = S.rs[D3DRS_FOGCOLOR];
		g_fr.worldMinZ = S.vp.MinZ; g_fr.worldMaxZ = S.vp.MaxZ;
		g_fr.fogStart = *(const float*)&S.rs[D3DRS_FOGSTART]; g_fr.fogEnd = *(const float*)&S.rs[D3DRS_FOGEND];
		SkyCapture(d);
	}
	if (g_logAirZone && g_fr.worldFrame == g_frame && S.vp.MaxZ > 0.93f && S.vp.MaxZ < 0.95f && !S.vs) {
		if (g_fogSeen.frame != g_frame) { g_fogSeen.frame = g_frame; g_fogSeen.n = 0; g_fogSeen.otherProj = 0; g_fogSeen.worldDraws = 0; }
		g_fogSeen.worldDraws++;
		if (fabsf(S.proj._33 - g_fr.proj._33) > 1e-7f || fabsf(S.proj._43 - g_fr.proj._43) > 1e-6f) { g_fogSeen.otherProj++; g_fogSeen.other33 = S.proj._33; g_fogSeen.other43 = S.proj._43; }
	}
	if (!ours) { SkyBody(base, minIndex, verts); SkyDomeProbe(base, minIndex, verts, prims); }
	bool farDraw = !ours && FarBegin(d);
	if (farDraw) FarMeshNote(type, base, minIndex, verts, start, prims);
	bool isDome = !ours && !farDraw && SkyIsDome(verts);
	if (isDome) g_fr.skyFrame = g_frame;
	if (g_sm && !ours && !farDraw && !isDome) ShadowCapture(d, type, base, minIndex, verts, start, prims);
	bool domeDraw = isDome && DomeBegin(d, verts);
	// the client's own sheet of clouds: left out while ours are in this frame's picture
	if (!ours && g_cloudFrame == g_frame && SkyIsCloudSheet(verts)) return D3D_OK;
	if (!ours) PerfDrawKind(d, farDraw ? PF_FAR : domeDraw ? PF_DOME : clientPart);
	HRESULT hr = D3D_OK;
	bool gridDrawn = false;
	if (ours) { PerfTicks pt(PC_WATER); gridDrawn = GridDraw(d, type, base, minIndex, verts, start, prims); }
	if (!gridDrawn) {
		if (ours) {
			g_plainDraws++;
			// Water beyond the grid: with the air on it writes its depth and keeps it, for the same
			// reason (nothing a player could tell is drawn under the surface that far out). Only while
			// the grid has the near water: with the geometry off this would cut a swimmer's legs off.
			if (g_air && g_geometry && g_gridVS && !g_depthLive && Outdoors()) O_SetRenderState(d, D3DRS_ZWRITEENABLE, TRUE);
		}
		// the terrain without its baked shadows while everything throws the sun's (see BakedShadows)
		const bool plain = g_bakedOff && !ours && S.psPlain && !S.vs && S.stride0 == 24;
		if (plain) O_SetPixelShader(d, BakedCopy(d));
		// Comfy's grass in the wind and its see-through models draw themselves (comfy_bridge.cpp)
		if (ours || farDraw || domeDraw || !CfDrawTake(d, true, type, base, minIndex, verts, start, prims, &hr)) {
			PerfTicks pt(PC_DRAWS);
			if (g_perfOn) g_pcDraws++;
			hr = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DPRIMITIVETYPE, INT, UINT, UINT, UINT, UINT)>(DEV_DrawIndexedPrimitive)(d, type, base, minIndex, verts, start, prims);
		}
		if (plain) O_SetPixelShader(d, S.ps);
	}
	if (ours) { PerfTicks pt(PC_WATER); WaterEnd(d); }
	if (farDraw) {
		if (g_perfOn && g_farHd && !g_hdBroken && g_hdFrame != g_frame) { PerfPass pp(d, PF_HD); HdDraw(d); } else HdDraw(d);
		if (g_perfOn && g_hfDrawFrame != g_frame) { PerfPass pp(d, PF_HF); HfDraw(d); } else HfDraw(d);
		FarEnd(d);
	}
	if (domeDraw) DomeEnd(d);
	if (isDome) {   // the sky without clouds kept for Comfy's rays, then the proxy's clouds
		{ PerfPass pp(d, PF_SKYKEEP); CfKeepSky(d); }
		{ PerfPass pp(d, PF_CLOUDS); CloudPass(d); }
	}
	return hr;
}
static HRESULT STDMETHODCALLTYPE H_DrawPrimitiveUP(IDirect3DDevice9* d, D3DPRIMITIVETYPE type, UINT prims, const void* data, UINT stride) {
	PerfHook perfHook;
	UINT keep = S.stride0; S.stride0 = stride; LogDraw(d, "DPUP", type, prims, 0); S.stride0 = keep;
	LabelUnbind(d);
	CfDrawUP(d, false, type, prims, 0, 0, data, stride);   // the vertices of a draw from memory: Comfy's lamps may be in them
	ClassMark(d, type, 0, 0, 0, 0, 0);
	WaterFlush(d); VsGiveBack(d);
	PerfDrawKind(d, g_airDoneFrame == g_frame ? PF_LATE : PF_CLIENT);
	PerfTicks pt(PC_DRAWS);
	if (g_perfOn) g_pcDraws++;
	return DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DPRIMITIVETYPE, UINT, const void*, UINT)>(DEV_DrawPrimitiveUP)(d, type, prims, data, stride);
}
static HRESULT STDMETHODCALLTYPE H_DrawIndexedPrimitiveUP(IDirect3DDevice9* d, D3DPRIMITIVETYPE type, UINT minIndex, UINT verts, UINT prims, const void* idx, D3DFORMAT idxFmt, const void* data, UINT stride) {
	PerfHook perfHook;
	UINT keep = S.stride0; S.stride0 = stride; LogDraw(d, "DIUP", type, prims, verts); S.stride0 = keep;
	LabelUnbind(d);
	CfDrawUP(d, true, type, prims, minIndex, verts, data, stride);
	ClassMark(d, type, 0, 0, 0, 0, 0);
	WaterFlush(d); VsGiveBack(d);
	PerfDrawKind(d, g_airDoneFrame == g_frame ? PF_LATE : PF_CLIENT);
	PerfTicks pt(PC_DRAWS);
	if (g_perfOn) g_pcDraws++;
	return DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DPRIMITIVETYPE, UINT, UINT, UINT, const void*, D3DFORMAT, const void*, UINT)>(DEV_DrawIndexedPrimitiveUP)(d, type, minIndex, verts, prims, idx, idxFmt, data, stride);
}

static void DescribeTargets(IDirect3DDevice9* d) {
	IDirect3DSurface9* s = nullptr; D3DSURFACE_DESC desc; char fb[8];
	if (SUCCEEDED(d->GetRenderTarget(0, &s)) && s) {
		s->GetDesc(&desc); F("     render target %p %ux%u fmt %s multisample %d usage %#lx", (void*)s, desc.Width, desc.Height, FmtName(desc.Format, fb), (int)desc.MultiSampleType, desc.Usage); s->Release();
	}
	s = nullptr;
	if (SUCCEEDED(d->GetDepthStencilSurface(&s)) && s) {
		s->GetDesc(&desc); F("     depth stencil %p %ux%u fmt %s multisample %d usage %#lx", (void*)s, desc.Width, desc.Height, FmtName(desc.Format, fb), (int)desc.MultiSampleType, desc.Usage); s->Release();
	}
}

// A number into cmproxy.ini; the note behind the old value stays.
static void IniSet(const char* section, const char* key, int value) {
	char now[600], out[640];
	GetPrivateProfileStringA(section, key, "", now, sizeof now, g_ini);
	const char* note = strchr(now, ';');
	if (note) snprintf(out, sizeof out, "%d    %s", value, note); else snprintf(out, sizeof out, "%d", value);
	WritePrivateProfileStringA(section, key, out, g_ini);
}

// A switch named in the settings file by a test run ([keys] press), or the key for everything (KEYS).
static void Switch(int k, const char* by) {
	int now = 0;
	// [fog] atmo holds the game's fog (stretched, no blend). Until 2026-10-16 the two fog keys still switched it at run
	// time, until the file was read again: the fog's key took the stretch away, the client went back to the zone's own
	// fog (Thunder Bluff 887..1333 yards) and everything behind it stood in the fog's colour - a cyan wall the owner took
	// for the haze (his screenshots 14:15, haze run tb4). Under atmo both change nothing.
	if (g_atmo && (k == K_FOG || k == K_FOGBLEND)) {
		Log("frame %ld: %s - %s: no change, [fog] atmo holds the game's fog", g_frame, by, KEY_NAMES[k]);
		return;
	}
	// Comfy's parts take the places of what they replaced (comfy_bridge.h CfSwitch): the sun shadows, the rays, the test
	// light (now the volumetric light), the view cone (now the lamps), the hill shadows (now the darker nights); the grass
	// has a key of its own. Written into [comfy_*] and read again at once.
	if (CfStage() > 0) {
		int cs = -1;
		switch (k) {
		case K_SUNSHADOW: cs = CF_SHADOWS; break;
		case K_SUNALL: cs = CF_FIGURES_ONLY; break;
		case K_TEST: cs = CF_LIGHT; break;
		case K_RAYS: cs = CF_RAYS; break;
		case K_AROUND: cs = CF_LAMPS; break;
		case K_HILLS: cs = CF_NIGHT; break;
		case K_GRASS: cs = CF_GRASS; break;
		}
		if (cs >= 0) {
			const char *section = "", *key = "";
			CfIniKey((CfSwitch)cs, &section, &key);
			now = !CfIsOn((CfSwitch)cs);
			IniSet(section, key, CfSwitchValue((CfSwitch)cs, now != 0) ? 1 : 0);
			CfReload();
			IniTime(&g_iniTime);
			Log("frame %ld: %s - %s (Comfy %s.%s) %s", g_frame, by, KEY_NAMES[k], section, key, now ? "on" : "off");
			return;
		}
	}
	switch (k) {
	case K_WATER: now = g_water = !g_water; IniSet("water", "enable", now); break;
	case K_FAR: now = g_far = !g_far; IniSet("far", "enable", now); break;
	case K_SEA: now = g_farTune[9] > 0.5f ? 0 : 1; g_farTune[9] = (float)now; IniSet("far", "sea", now); break;
	case K_PROBE: now = g_farTune[13] > 0.5f ? 0 : 1; g_farTune[13] = (float)now; IniSet("far", "probe", now); break;
	case K_AIR: now = g_air = !g_air; IniSet("air", "enable", now); break;
	case K_RAYS: now = g_rays = !g_rays; IniSet("rays", "enable", now); break;
	case K_TEST: now = g_raysTune[5] > 0.5f ? 0 : 1; g_raysTune[5] = (float)now; IniSet("rays", "test", now); break;
	case K_LIST: Log("frame %ld: %s - list: there is no list since cm-369 (the addon's window, /wvr)", g_frame, by); return;
	case K_WORLD: now = g_world = !g_world; IniSet("world", "reach", now); break;
	case K_STARS: now = g_stars = !g_stars; IniSet("sky", "stars", now); break;
	case K_OBJECTS: now = g_objects = !g_objects; IniSet("world", "objects", now); break;
	case K_FOG: now = g_fog = !g_fog; IniSet("fog", "enable", now); break;
	case K_DOME: now = g_dome = !g_dome; IniSet("sky", "dome", now); break;
	case K_CLOUDS: now = g_clouds = !g_clouds; IniSet("sky", "clouds", now); break;
	case K_SHADOWS: now = g_shadows = !g_shadows; IniSet("sky", "shadows", now); break;
	case K_AO: now = g_ao = !g_ao; IniSet("shade", "ao", now); break;
	case K_HILLS: now = g_hills = !g_hills; IniSet("shade", "hills", now); break;
	case K_FOGBLEND: now = g_fogBlend = !g_fogBlend; IniSet("fog", "blend", now); break;
	case K_SUNSHADOW: now = g_sm = !g_sm; IniSet("shadow", "enable", now); break;
	case K_SUNALL: now = g_smTune[11] < 1.5f; g_smTune[11] = now ? 2.0f : 1.0f; IniSet("shadow", "casters", now ? 2 : 1); break;
	case K_AROUND: {
		static int kept = 150;                                 // the reach it had, for switching it on again
		now = g_smTune[13] < 1.0f;
		if (!now) kept = (int)g_smTune[13];
		g_smTune[13] = now ? (float)kept : 0.0f;
		IniSet("shadow", "around", now ? kept : 0);
		break;
	}
	case K_GRADE: now = g_grade = !g_grade; IniSet("post", "grade", now); break;
	case K_SHARPEN: now = g_sharpen = !g_sharpen; IniSet("post", "sharpen", now); break;
	case K_BLOOM: now = g_bloom = !g_bloom; IniSet("post", "bloom", now); break;
	case K_SPECTRUM: now = g_spectrum = !g_spectrum; IniSet("water", "spectrum", now); break;
	case K_IMPOSTOR: now = g_imp = !g_imp; IniSet("impostor", "enable", now); break;
	case K_IMPFADE: now = g_impShortFade = !g_impShortFade; IniSet("impostor", "shortFade", now); break;
	case KEYS: g_paused = !g_paused; now = !g_paused; break;      // the key for everything; not kept in the file
	default: return;
	}
	IniTime(&g_iniTime);          // our own writing is no reason to read the file again
	Log("frame %ld: %s - %s %s", g_frame, by, k == KEYS ? "everything" : KEY_NAMES[k], now ? "on" : "off");
}

static bool KeyHeld(int vk) { return (GetAsyncKeyState(vk) & 0x8000) != 0; }
static bool GameInFront() {
	if (g_keysAnywhere) return true;
	DWORD pid = 0; GetWindowThreadProcessId(GetForegroundWindow(), &pid);
	return pid == GetCurrentProcessId();
}

static void ControlsAfterIni();

// The settings file again when it was saved meanwhile, and the key for everything.
static void Poll() {
	if ((g_frame & 31) == 0) {
		FILETIME t;
		if (IniTime(&t) && CompareFileTime(&t, &g_iniTime) != 0) {
			WritePrivateProfileStringA(nullptr, nullptr, nullptr, g_ini); // Windows may hold a copy of the file
			if (g_profRun) ProfReport("before the settings were read again");   // a test run's step ends here
			CfReload();
			ReadSettings();
			Log("frame %ld: settings read again - water %d, geometry %d (height %g, full from %g yards of depth), debug %d, tunes %g %g %g %g | %g %g %g %g | %g %g %g %g | %g %g %g %g", g_frame, g_water, g_geometry, g_tune[16], g_tune[17], g_debugMode,
				g_tune[0], g_tune[1], g_tune[2], g_tune[3], g_tune[4], g_tune[5], g_tune[6], g_tune[7],
				g_tune[8], g_tune[9], g_tune[10], g_tune[11], g_tune[12], g_tune[13], g_tune[14], g_tune[15]);
			Log("frame %ld: far %d (sea %g, probe %g), air %d, rays %d (test %g)", g_frame, g_far, g_farTune[9], g_farTune[13], g_air, g_rays, g_raysTune[5]);
			ControlsAfterIni();
			if (g_pressNo != g_pressSeen) {
				g_pressSeen = g_pressNo;
				if (g_press >= 1 && g_press <= KEYS + 1) Switch(g_press - 1, "the settings file");
			}
		}
	}
	// the key for everything ([water] toggleKey, Scroll Lock): alone, whatever else is held
	static bool down;
	bool now = g_toggleKey > 0 && KeyHeld(g_toggleKey);
	if (now && !down && GameInFront()) Switch(KEYS, "key");
	down = now;
}

// ---- the addon's controls (cm-369, see the addon's design notes) ----
// The WoWVanillaRemastered addon (addon\, written into the game's Interface\AddOns by AddonInstall at load) shows the
// switches and strengths below in a window (/wvr), on a page of the game's Video options and in its key bindings, in
// place of the list and the Ctrl+Shift keys of cm-368 (the owner, 2026-10-19). Each is a CVar this DLL registers
// (wvr_cvars.cpp, Comfy Atmosphere's way), with cmproxy.ini's value as its default; the client saves a CVar into
// Config.wtf only when it differs from its default. What counts is the ini, unless the player moved the CVar: its first
// value differs from the default (Config.wtf kept it) or it changed since. The DLL no longer writes the ini from the
// game; a test run's [keys] press still does (Switch). A CVar that wins over another ini value says so in the log, also
// after each reading of the ini, so a test run's ini edit that does nothing shows (asked for by the fog session).
// wvrStatus<n> carries "paused=<0|1>;stage=<n>;broken=<cvars>;" to the addon (ControlsStatus); wvrCommand brings
// "<n> pause" (the key for everything) from it. The first value of wvrCommand is a leftover of the last session and
// does nothing.
struct Control {
	const char* cvar; const char* section; const char* key;
	int knob;                    // a Comfy part's knob (comfy_bridge.h CfKnob), or -1
	int* flag;                   // else an on/off of the proxy
	float* tune;                 // or a tune value of the proxy that is 0 or 1
	bool number;                 // a strength (a whole number), not a switch
	const bool* broken[2];       // its pass failed (the addon says so), or null
};
static const Control CONTROLS[] = {
	{ "wvrWater", "water", "enable", -1, &g_water, nullptr, false, { &g_waterBroken, nullptr } },
	{ "wvrWaterSpectrum", "water", "spectrum", -1, &g_spectrum, nullptr, false, { &g_oceanBroken, nullptr } },
	{ "wvrFarLand", "far", "enable", -1, &g_far, nullptr, false, { &g_farBroken, nullptr } },
	{ "wvrFarSea", "far", "sea", -1, nullptr, &g_farTune[9], false, { nullptr, nullptr } },
	{ "wvrFarGroundColour", "far", "probe", -1, nullptr, &g_farTune[13], false, { &g_probeBroken, nullptr } },
	{ "wvrRealTerrain", "world", "reach", -1, &g_world, nullptr, false, { nullptr, nullptr } },
	{ "wvrObjectsFar", "world", "objects", -1, &g_objects, nullptr, false, { nullptr, nullptr } },
	{ "wvrImpostors", "impostor", "enable", -1, &g_imp, nullptr, false, { &g_impBroken, &g_impNearBroken } },
	{ "wvrImpostorShortFade", "impostor", "shortFade", -1, &g_impShortFade, nullptr, false, { nullptr, nullptr } },
	{ "wvrGrass", "comfy_grass", "enabled", CFK_GRASS, nullptr, nullptr, false, { nullptr, nullptr } },
	// the foliage (cm-370, the owner, 2026-10-19: "more options for the foliage"), in Comfy's own units
	{ "wvrGrassWind", "comfy_grass", "scale", CFK_GRASS_WIND, nullptr, nullptr, true, { nullptr, nullptr } },
	{ "wvrGrassSpeed", "comfy_grass", "speed", CFK_GRASS_SPEED, nullptr, nullptr, true, { nullptr, nullptr } },
	{ "wvrGrassLean", "comfy_grass", "lean", CFK_GRASS_LEAN, nullptr, nullptr, true, { nullptr, nullptr } },
	{ "wvrGrassWave", "comfy_grass", "wavelength", CFK_GRASS_WAVE, nullptr, nullptr, true, { nullptr, nullptr } },
	{ "wvrGrassWindDir", "comfy_grass", "directionDeg", CFK_GRASS_DIR, nullptr, nullptr, true, { nullptr, nullptr } },
	{ "wvrGrassParting", "comfy_grass", "forceCenter", CFK_GRASS_PARTING, nullptr, nullptr, true, { nullptr, nullptr } },
	{ "wvrGrassRadius", "comfy_grass", "radius", CFK_GRASS_RADIUS, nullptr, nullptr, true, { nullptr, nullptr } },
	{ "wvrTreeShade", "comfy_sunshadows", "leafShade", CFK_TREE_SHADE, nullptr, nullptr, true, { nullptr, nullptr } },
	{ "wvrFoliageShadeSize", "comfy_sunshadows", "foliageRadius", CFK_FOLIAGE_SIZE, nullptr, nullptr, true, { nullptr, nullptr } },
	{ "wvrFoliageShadeEdge", "comfy_sunshadows", "foliageEdge", CFK_FOLIAGE_EDGE, nullptr, nullptr, true, { nullptr, nullptr } },
	{ "wvrFoliageSelfShade", "comfy_sunshadows", "foliageSlack", CFK_FOLIAGE_SELF, nullptr, nullptr, true, { nullptr, nullptr } },
	{ "wvrFoliageCreatureShadow", "comfy_sunshadows", "foliageUnits", CFK_FOLIAGE_UNITS, nullptr, nullptr, true, { nullptr, nullptr } },
	{ "wvrHaze", "air", "enable", -1, &g_air, nullptr, false, { &g_airBroken, nullptr } },
	{ "wvrSkyDome", "sky", "dome", -1, &g_dome, nullptr, false, { &g_domeBroken, nullptr } },
	{ "wvrClouds", "sky", "clouds", -1, &g_clouds, nullptr, false, { &g_cloudsBroken, nullptr } },
	{ "wvrCloudShadows", "sky", "shadows", -1, &g_shadows, nullptr, false, { &g_shadowBroken, nullptr } },
	{ "wvrStars", "sky", "stars", -1, &g_stars, nullptr, false, { nullptr, nullptr } },
	{ "wvrSunRays", "comfy_rays", "enabled", CFK_RAYS, nullptr, nullptr, false, { nullptr, nullptr } },
	{ "wvrSunRayStrength", "comfy_rays", "strength", CFK_RAY_STRENGTH, nullptr, nullptr, true, { nullptr, nullptr } },
	{ "wvrMoonRays", "comfy_night", "strength", CFK_NIGHT_RAYS, nullptr, nullptr, true, { nullptr, nullptr } },
	{ "wvrRayReach", "comfy_rays", "maxAngle", CFK_RAY_ANGLE, nullptr, nullptr, true, { nullptr, nullptr } },
	{ "wvrVolumetricLight", "comfy_bridge", "light", CFK_LIGHT, nullptr, nullptr, false, { nullptr, nullptr } },
	{ "wvrLightStrength", "comfy_volume", "strength", CFK_LIGHT_STRENGTH, nullptr, nullptr, true, { nullptr, nullptr } },
	{ "wvrLamps", "comfy_lamps", "enabled", CFK_LAMPS, nullptr, nullptr, false, { nullptr, nullptr } },
	{ "wvrLampGlow", "comfy_lamps", "strength", CFK_LAMP_GLOW, nullptr, nullptr, true, { nullptr, nullptr } },
	// the lamps' own controls (the owner, 2026-10-19: "the settings for that are missing in the addon entirely"), percent
	{ "wvrLampDistance", "comfy_lamps", "fogReach", CFK_LAMP_DISTANCE, nullptr, nullptr, true, { nullptr, nullptr } },
	{ "wvrLanternLight", "comfy_lamps", "lanternLight", CFK_LANTERN_LIGHT, nullptr, nullptr, true, { nullptr, nullptr } },
	{ "wvrTorchLight", "comfy_lamps", "torchLight", CFK_TORCH_LIGHT, nullptr, nullptr, true, { nullptr, nullptr } },
	{ "wvrIndoorLamps", "comfy_lamps", "indoors", CFK_INDOOR_LAMPS, nullptr, nullptr, true, { nullptr, nullptr } },
	{ "wvrLampsByDay", "comfy_lamps", "day", CFK_LAMPS_DAY, nullptr, nullptr, true, { nullptr, nullptr } },
	{ "wvrLampColour", "comfy_lamps", "warm", CFK_LAMP_WARM, nullptr, nullptr, true, { nullptr, nullptr } },
	{ "wvrDarkNights", "comfy_bridge", "night", CFK_NIGHT, nullptr, nullptr, false, { nullptr, nullptr } },
	{ "wvrNightDarkness", "comfy_night", "darkness", CFK_NIGHT_DARKNESS, nullptr, nullptr, true, { nullptr, nullptr } },
	{ "wvrSunShadows", "comfy_sunshadows", "enabled", CFK_SHADOWS, nullptr, nullptr, false, { nullptr, nullptr } },
	{ "wvrShadowsFiguresOnly", "comfy_sunshadows", "world", CFK_FIGURES_ONLY, nullptr, nullptr, false, { nullptr, nullptr } },
	{ "wvrSunShadowStrength", "comfy_sunshadows", "strength", CFK_SHADOW_STRENGTH, nullptr, nullptr, true, { nullptr, nullptr } },
	{ "wvrCharShadowStrength", "comfy_sunshadows", "unitStrength", CFK_UNIT_STRENGTH, nullptr, nullptr, true, { nullptr, nullptr } },
	{ "wvrAO", "shade", "ao", -1, &g_ao, nullptr, false, { &g_shadeBroken, nullptr } },
	{ "wvrGrade", "post", "grade", -1, &g_grade, nullptr, false, { &g_postBroken, nullptr } },
	{ "wvrSharpen", "post", "sharpen", -1, &g_sharpen, nullptr, false, { &g_postBroken, nullptr } },
	{ "wvrBloom", "post", "bloom", -1, &g_bloom, nullptr, false, { &g_postBroken, nullptr } },
};
enum { CONTROL_COUNT = sizeof CONTROLS / sizeof CONTROLS[0], STATUS_LEN = 512 };
struct ControlState { void* cv; bool seen, over; float value; char last[32], dflt[32]; };
static ControlState g_ctl[CONTROL_COUNT];
static void* g_ctlCommand;
static char g_ctlCommandLast[64], g_ctlStatusLast[STATUS_LEN + 1];
static long g_ctlStatusNo;
static bool g_ctlReady, g_ctlGaveUp, g_ctlCommandSeen, g_ctlStatusFailed;
static DWORD g_ctlNext;

// The value the proxy holds now (the ini's, while nothing overrides it). The night's darkness is in percent.
static float ControlNow(int i) {
	const Control& c = CONTROLS[i];
	if (c.knob >= 0) return CfKnobIni((CfKnob)c.knob);
	if (c.flag) return *c.flag != 0 ? 1.0f : 0.0f;
	return c.tune && *c.tune > 0.5f ? 1.0f : 0.0f;
}

static void ControlSet(int i, float v) {
	const Control& c = CONTROLS[i];
	if (c.knob >= 0) CfKnobSet((CfKnob)c.knob, v);
	else if (c.flag) *c.flag = v != 0.0f ? 1 : 0;
	else if (c.tune) *c.tune = v != 0.0f ? 1.0f : 0.0f;
}

static void ControlFormat(int i, float v, char* out, size_t n) {
	if (CONTROLS[i].number) snprintf(out, n, "%.0f", v);
	else snprintf(out, n, "%d", v != 0.0f ? 1 : 0);
}

// The ini's own text for the control's key, up to its note, for the log.
static void ControlIniText(int i, char* out, size_t n) {
	char raw[600];
	GetPrivateProfileStringA(CONTROLS[i].section, CONTROLS[i].key, "(none)", raw, sizeof raw, g_ini);
	char* note = strchr(raw, ';'); if (note) *note = 0;
	size_t len = strlen(raw); while (len && (raw[len - 1] == ' ' || raw[len - 1] == '\t')) raw[--len] = 0;
	snprintf(out, n, "%s", raw);
}

static void ControlsRegister() {
	int made = 0;
	for (int i = 0; i < CONTROL_COUNT; i++) {
		ControlFormat(i, ControlNow(i), g_ctl[i].dflt, sizeof g_ctl[i].dflt);
		g_ctl[i].cv = WcRegister(CONTROLS[i].cvar, g_ctl[i].dflt);
		if (g_ctl[i].cv) made++; else Log("controls: could not register CVar %s", CONTROLS[i].cvar);
	}
	g_ctlCommand = WcRegister("wvrCommand", "");
	Log("frame %ld: controls: %d of %d CVars registered for the WoWVanillaRemastered addon (command %s)", g_frame, made, CONTROL_COUNT,
		g_ctlCommand ? "yes" : "NO");
}

// A control's CVar overrides the ini from now: the value goes to the proxy, and the log says so.
static void ControlTake(int i, const char* why) {
	ControlState& s = g_ctl[i];
	s.over = true;
	s.value = (float)atof(s.last);
	if (CONTROLS[i].number && s.value < 0.0f) s.value = 0.0f;
	ControlSet(i, s.value);
	char ini[64]; ControlIniText(i, ini, sizeof ini);
	Log("frame %ld: control: %s overrides [%s] %s: ini %s, cvar %s (%s)", g_frame, CONTROLS[i].cvar, CONTROLS[i].section, CONTROLS[i].key, ini, s.last, why);
}

static void ControlsRead() {
	for (int i = 0; i < CONTROL_COUNT; i++) {
		ControlState& s = g_ctl[i];
		char buf[32];
		if (!s.cv || !WcRead(s.cv, buf, sizeof buf)) continue;
		if (!s.seen) {
			s.seen = true;
			strcpy_s(s.last, buf);
			if (atof(buf) != atof(s.dflt)) ControlTake(i, "kept in Config.wtf");
		} else if (strcmp(buf, s.last) != 0) {
			strcpy_s(s.last, buf);
			ControlTake(i, "set in the game");
		}
	}
}

// The ini was read again: the proxy's own values are the ini's now, so what the CVars override goes on top again.
// (Comfy's knobs stay in comfy_bridge over CfReload.)
static void ControlsAfterIni() {
	for (int i = 0; i < CONTROL_COUNT; i++) {
		const ControlState& s = g_ctl[i];
		if (!s.over) continue;
		const float ini = ControlNow(i);
		if (CONTROLS[i].knob < 0) ControlSet(i, s.value);
		if (ini != s.value) {
			char text[64]; ControlIniText(i, text, sizeof text);
			Log("frame %ld: control: %s still overrides [%s] %s after the ini was read again: ini %s, cvar %s", g_frame, CONTROLS[i].cvar, CONTROLS[i].section,
				CONTROLS[i].key, text, s.last);
		}
	}
}

static void ControlsCommand() {
	char cmd[64];
	if (!g_ctlCommand || !WcRead(g_ctlCommand, cmd, sizeof cmd)) return;
	if (g_ctlCommandSeen && strcmp(cmd, g_ctlCommandLast) == 0) return;
	const bool first = !g_ctlCommandSeen;
	g_ctlCommandSeen = true;
	strcpy_s(g_ctlCommandLast, cmd);
	if (first || !cmd[0]) return;
	const char* verb = strchr(cmd, ' ');
	verb = verb ? verb + 1 : "";
	if (strcmp(verb, "pause") == 0) Switch(KEYS, "the addon");
	else Log("frame %ld: controls: wvrCommand \"%s\" is not a command", g_frame, cmd);
}

// A new status gets a CVar of its own, wvrStatus1, wvrStatus2 and on, as Comfy's notices do: registered at its default,
// it never goes into Config.wtf, and no string of the client's is written into. The addon reads the last one.
static void ControlsStatus() {
	char text[STATUS_LEN + 1];
	int n = snprintf(text, sizeof text, "paused=%d;stage=%d;broken=", g_paused ? 1 : 0, CfStage());
	bool any = false;
	for (int i = 0; i < CONTROL_COUNT && n > 0 && n < STATUS_LEN - 40; i++) {
		const Control& c = CONTROLS[i];
		if ((c.broken[0] && *c.broken[0]) || (c.broken[1] && *c.broken[1])) {
			n += snprintf(text + n, sizeof text - n, "%s%s", any ? "," : "", c.cvar);
			any = true;
		}
	}
	if (n < 0 || n >= STATUS_LEN - 1) n = STATUS_LEN - 2;
	text[n++] = ';'; text[n] = 0;
	if (strcmp(text, g_ctlStatusLast) == 0) return;
	if (g_ctlStatusFailed) return;
	char name[32];
	do snprintf(name, sizeof name, "wvrStatus%ld", ++g_ctlStatusNo);       // past any a hot reload left
	while (WcLookup(name) && g_ctlStatusNo < 100000);
	if (!WcRegister(name, text)) {
		g_ctlStatusFailed = true;
		Log("frame %ld: controls: could not register %s - the addon gets no status this session", g_frame, name);
		return;
	}
	strcpy_s(g_ctlStatusLast, text);
	Log("frame %ld: controls: %s = %s", g_frame, name, text);
}

// Once a frame, at Present: the CVars a few times a second.
static void ControlsTick() {
	if (g_ctlGaveUp) return;
	const DWORD now = GetTickCount();
	if ((int)(now - g_ctlNext) < 0) return;
	g_ctlNext = now + 200;
	if (!g_ctlReady) {
		if (!WcCheck()) {
			g_ctlGaveUp = true;
			Log("controls: the CVar functions are not where this WoW.exe keeps them - the addon has no controls");
			return;
		}
		if (!WcLuaSettled()) return;
		ControlsRegister();
		g_ctlReady = true;
	}
	ControlsRead();
	ControlsCommand();
	ControlsStatus();
}

// How far the client draws its water (research, 2026-10-15): the owner, flying 1000 yards over the sea
// of Gilneas, saw the sea floor everywhere - the terrain reaches the render distance with [world] reach,
// the water maybe not. Every water draw notes how far its chunk's corner lies from the camera; the line
// every 600 frames gives the mean of each frame's farthest and the farthest of all.
static long g_reachFrame = -1;
static float g_reachNow, g_reachMost;
static double g_reachSum; static long g_reachFrames;
static long g_reachBins[20], g_reachDepthBins[20];   // water draws per 100 yards of distance / of depth along the line of sight
static void WaterReachNote() {
	const float dx = S.world._41, dy = S.world._42, dz = S.world._43, dist = sqrtf(dx * dx + dy * dy + dz * dz);
	if (g_reachFrame != g_frame) {
		if (g_reachFrame >= 0) { g_reachSum += g_reachNow; g_reachFrames++; if (g_reachNow > g_reachMost) g_reachMost = g_reachNow; }
		g_reachFrame = g_frame; g_reachNow = 0.0f;
	}
	if (dist > g_reachNow) g_reachNow = dist;
	// how many water draws fall into each 100 yards of distance (and of depth along the line of sight), summed till the next line in the log
	{
		const float vz = dx * S.view._13 + dy * S.view._23 + dz * S.view._33 + S.view._43;   // the chunk's corner along the line of sight
		int b = (int)(dist / 100.0f); if (b > 19) b = 19; if (b < 0) b = 0;
		int c = (int)(vz / 100.0f); if (c > 19) c = 19; if (c < 0) c = 0;
		g_reachBins[b]++; g_reachDepthBins[c]++;
	}
	// once each for a far and a near water chunk: who in the client asked for the draw (return addresses up
	// the client's frame pointers, as TerrainProbe does)
	static bool saidFar, saidNear;
	if (g_dipRet && ((!saidFar && dist > 500.0f) || (!saidNear && dist < 150.0f))) {
		(dist > 500.0f ? saidFar : saidNear) = true;
		char line[400]; int n = 0;
		n += snprintf(line + n, sizeof line - n, " %p", g_dipRet[0]);
		void** fp = (void**)g_dipRet[-1];
		for (int i = 0; i < 14 && n < 380; i++) {
			if ((UINT_PTR)fp <= (UINT_PTR)g_dipRet || (UINT_PTR)fp > (UINT_PTR)g_dipRet + 0x40000 || ((UINT_PTR)fp & 3)) break;
			n += snprintf(line + n, sizeof line - n, " %p", fp[1]);
			fp = (void**)fp[0];
		}
		Log("water reach: a water chunk %.0f yards off was drawn from:%s", dist, line);
	}
}

// Every 600 frames a line about what a frame costs and how the water was drawn.
// The game's address space ([log] memory, 2026-10-26): the owner's client ran out of it four times since 2026-10-19
// ("not enough memory resources", M2.cpp line 111 / CFacet), after flights at speed 100. Free in all and the largest
// free piece (an allocation needs one piece), and what holds the rest: the exe and the DLLs, mapped files (DXVK keeps
// texture copies there), private memory, and what is only reserved. Its peak over the session too.
static void MemoryReport() {
	unsigned long long freeAll = 0, freeMost = 0, image = 0, mapped = 0, priv = 0, reserved = 0;
	MEMORY_BASIC_INFORMATION m;
	UINT_PTR at = 0x10000;
	while (at < 0xFFFF0000u && VirtualQuery((void*)at, &m, sizeof m) == sizeof m && m.RegionSize) {
		if (m.State == MEM_FREE) { freeAll += m.RegionSize; if (m.RegionSize > freeMost) freeMost = m.RegionSize; }
		else if (m.State == MEM_RESERVE) reserved += m.RegionSize;
		else if (m.Type == MEM_IMAGE) image += m.RegionSize;
		else if (m.Type == MEM_MAPPED) mapped += m.RegionSize;
		else priv += m.RegionSize;
		const UINT_PTR next = (UINT_PTR)m.BaseAddress + m.RegionSize;
		if (next <= at) break;
		at = next;
	}
	static unsigned long long lowFree = ~0ull, lowMost = ~0ull;
	if (freeAll < lowFree) lowFree = freeAll;
	if (freeMost < lowMost) lowMost = freeMost;
	const double MB = 1048576.0;
	Log("memory: free %.0f MB, the largest free piece %.0f MB (the least since the start: %.0f, %.0f); in use: private %.0f MB, mapped files %.0f, exe and DLLs %.0f, reserved %.0f",
		freeAll / MB, freeMost / MB, lowFree / MB, lowMost / MB, priv / MB, mapped / MB, image / MB, reserved / MB);
	if (g_logMemory < 2) return;
	// [log] memory = 2, research: the heaps (committed, of it in use) and the largest private allocations outside them
	HANDLE heaps[64];
	const DWORD nh = GetProcessHeaps(64, heaps);
	char line[1600]; int n = 0;
	unsigned long long inHeaps = 0;
	typedef BOOL (WINAPI* SummaryFn)(HANDLE, DWORD, void*);
	static SummaryFn summary = (SummaryFn)GetProcAddress(GetModuleHandleA("kernel32.dll"), "HeapSummary");
	struct { DWORD cb; SIZE_T allocated, committed, reserved, maxReserve; } hs;
	for (DWORD i = 0; i < nh && i < 64 && summary; i++) {
		memset(&hs, 0, sizeof hs); hs.cb = sizeof hs;
		if (!summary(heaps[i], 0, &hs)) continue;
		inHeaps += hs.committed;
		if (hs.committed >= 8u << 20 && n < 1400) n += snprintf(line + n, sizeof line - n, " %p: %.0f (%.0f in use)", heaps[i], hs.committed / MB, hs.allocated / MB);
	}
	Log("memory: %lu heaps hold %.0f MB committed; the ones of 8 MB and more:%s", nh, inHeaps / MB, n ? line : " none");
	// private committed memory by allocation (one VirtualAlloc each), the 16 largest
	struct Alloc { UINT_PTR base; unsigned long long size; } top[16] = {};
	UINT_PTR cur = 0; unsigned long long curSize = 0;
	at = 0x10000;
	auto keep = [&](UINT_PTR base, unsigned long long size) {
		int k = 15; if (size <= top[k].size) return;
		top[k].base = base; top[k].size = size;
		for (; k > 0 && top[k].size > top[k - 1].size; k--) { Alloc t = top[k]; top[k] = top[k - 1]; top[k - 1] = t; }
	};
	while (at < 0xFFFF0000u && VirtualQuery((void*)at, &m, sizeof m) == sizeof m && m.RegionSize) {
		const UINT_PTR base = (UINT_PTR)m.AllocationBase;
		if (base != cur) { if (cur) keep(cur, curSize); cur = base; curSize = 0; }
		if (m.State == MEM_COMMIT && m.Type == MEM_PRIVATE) curSize += m.RegionSize;
		const UINT_PTR next = (UINT_PTR)m.BaseAddress + m.RegionSize;
		if (next <= at) break;
		at = next;
	}
	if (cur) keep(cur, curSize);
	n = 0;
	for (int k = 0; k < 16 && top[k].size; k++) n += snprintf(line + n, sizeof line - n, " %p %.1f", (void*)top[k].base, top[k].size / MB);
	Log("memory: the largest private allocations (base, MB):%s", line);
}
// [log] memory = 3, research (2026-10-27; the owner's crash in flight at 21:25:08 with 249 MB free, his heaps far smaller
// than his private memory): WHO set the address space aside. A hook on kernelbase's VirtualAlloc and VirtualAllocEx (the
// hot-patch bytes in front of them, from CM_Load on) notes every new allocation of 256 KB and more with the address it was
// asked from; MemoryOwners sums the live ones by module. Not seen by it: the heaps (ntdll asks the kernel itself), what
// the kernel maps in by itself, and what was made before CM_Load - that is the "not seen" share.
struct VaNote { UINT_PTR base; UINT_PTR size; void* caller; };
static const int VA_NOTES = 1 << 15;
static VaNote g_vaNotes[VA_NOTES];
static SRWLOCK g_vaLock = SRWLOCK_INIT;
static long g_vaLost;
typedef LPVOID (WINAPI* VirtualAllocFn)(LPVOID, SIZE_T, DWORD, DWORD);
typedef LPVOID (WINAPI* VirtualAllocExFn)(HANDLE, LPVOID, SIZE_T, DWORD, DWORD);
static VirtualAllocFn g_vaOrig;
static VirtualAllocExFn g_vaExOrig;
static bool VaStale(const VaNote& n) {
	MEMORY_BASIC_INFORMATION m;
	return VirtualQuery((void*)n.base, &m, sizeof m) != sizeof m || m.State == MEM_FREE || (UINT_PTR)m.AllocationBase != n.base;
}
static void VaNoteAlloc(void* p, SIZE_T size, void* caller) {
	const UINT_PTR base = (UINT_PTR)p;
	AcquireSRWLockExclusive(&g_vaLock);
	unsigned h = (unsigned)(base >> 16) & (VA_NOTES - 1);
	for (int i = 0; i < 64; i++, h = (h + 1) & (VA_NOTES - 1)) {
		VaNote& n = g_vaNotes[h];
		if (n.base == base || n.base == 0 || VaStale(n)) {
			n.base = base; n.size = size; n.caller = caller;
			ReleaseSRWLockExclusive(&g_vaLock);
			return;
		}
	}
	g_vaLost++;
	ReleaseSRWLockExclusive(&g_vaLock);
}
static LPVOID WINAPI H_VirtualAlloc(LPVOID addr, SIZE_T size, DWORD type, DWORD protect) {
	LPVOID r = g_vaOrig(addr, size, type, protect);
	if (r && size >= (256u << 10) && (!addr || (type & MEM_RESERVE))) VaNoteAlloc(r, size, _ReturnAddress());
	return r;
}
static LPVOID WINAPI H_VirtualAllocEx(HANDLE proc, LPVOID addr, SIZE_T size, DWORD type, DWORD protect) {
	LPVOID r = g_vaExOrig(proc, addr, size, type, protect);
	if (r && size >= (256u << 10) && (!addr || (type & MEM_RESERVE)) && (proc == GetCurrentProcess() || GetProcessId(proc) == GetCurrentProcessId()))
		VaNoteAlloc(r, size, _ReturnAddress());
	return r;
}
// kernelbase's exports begin with mov edi,edi (8B FF) behind five bytes of padding: a jump to the hook goes into the
// padding, the mov becomes a short jump back to it (one 2-byte write), the original goes on behind the mov
static bool HotPatch(const char* name, void* hook, void** orig) {
	BYTE* p = (BYTE*)GetProcAddress(GetModuleHandleA("kernelbase.dll"), name);
	if (!p || p[0] != 0x8B || p[1] != 0xFF) return false;
	for (int i = 1; i <= 5; i++) if (p[-i] != 0xCC && p[-i] != 0x90) return false;
	DWORD old;
	if (!VirtualProtect(p - 5, 7, PAGE_EXECUTE_READWRITE, &old)) return false;
	p[-5] = 0xE9;
	*(INT32*)(p - 4) = (INT32)((BYTE*)hook - p);
	*orig = p + 2;
	InterlockedExchange16((SHORT*)p, (SHORT)0xF9EB);   // EB F9 = jmp -7
	VirtualProtect(p - 5, 7, old, &old);
	FlushInstructionCache(GetCurrentProcess(), p - 5, 7);
	return true;
}
// [memory] exactFrom = KB (2026-10-27; 0 = as the game): the game's allocator rounds every block up to a power of two
// inside its 16 MB arenas - a block of 1.1 MB holds 2 MB of the address space. Blocks of this size and more go the way
// the game itself takes for blocks over 16 MB instead: their own VirtualAlloc of the size (in steps of 64 KB), given back
// whole when freed. The one call into the allocator's core (0x64569C, in 0x645640) is led through ExactThunk, which
// raises such a block's order to 25; the free (0x645EB0), the size (0x6457F0) and the resize (0x646320, which then
// copies) already handle that order, as they do for the big blocks.
static DWORD g_exactFrom;                      // bytes; 0 = off
static DWORD g_exactOrder;                     // the first order the core gives its own piece (the file: 25)
static void* g_allocCore = (void*)0x645910;    // the core: (order, size, 1), thiscall on 0xC51C58, ret 0xC
static long g_exactBlocks;                     // how many took the exact way, since the start
__declspec(naked) static void ExactThunk() {
	__asm {
		mov eax, [esp + 8]              // the size (the order at [esp + 4], the flag at [esp + 12])
		cmp eax, g_exactFrom
		jb plain
		movzx eax, byte ptr ds:[0x64591A]  // the core's limit as it is at this moment (VanillaHelpers may raise it after CM_Load)
		inc eax
		cmp dword ptr [esp + 4], eax
		jae plain
		mov dword ptr [esp + 4], eax
		lock inc g_exactBlocks
	plain:
		jmp dword ptr [g_allocCore]
	}
}
static void ExactInstall() {
	char ini[MAX_PATH]; snprintf(ini, sizeof ini, "%scmproxy.ini", g_dir);
	const int kb = GetPrivateProfileIntA("memory", "exactFrom", 256, ini);   // the same as tools\proxy.py
	if (kb <= 0) return;
	BYTE* at = (BYTE*)0x64569C;
	static const BYTE WANT[5] = { 0xE8, 0x6F, 0x02, 0x00, 0x00 };   // call 0x645910
	if (memcmp(at, WANT, 5) != 0) { Log("memory: exactFrom %d KB - the call into the game's allocator is not the one of build 5875, left as it is", kb); return; }
	// The core's own limit as it is now (2026-10-27): VanillaHelpers.dll, loaded before the proxy, makes the arenas 32 MB and
	// raises the order limits by one (cmp ebx, 18h -> 19h at 0x645918 and at 0x645961); the core gives its own piece past
	// the first compare's limit. Only a limit the two compares agree on, as the file's or one higher, is taken.
	const BYTE lim = *(const BYTE*)0x64591A, lim2 = *(const BYTE*)0x645963;
	if (*(const WORD*)0x645918 != 0xFB83 || *(const WORD*)0x645961 != 0xFB83 || lim != lim2 || (lim != 0x18 && lim != 0x19)) {
		Log("memory: exactFrom %d KB - the allocator's order limits are not as known (%02x %02x), left as it is", kb, lim, lim2);
		return;
	}
	g_exactOrder = lim + 1u;
	g_exactFrom = (DWORD)kb << 10;
	DWORD old;
	if (!VirtualProtect(at, 5, PAGE_EXECUTE_READWRITE, &old)) { g_exactFrom = 0; return; }
	*(INT32*)(at + 1) = (INT32)((BYTE*)ExactThunk - (at + 5));
	VirtualProtect(at, 5, old, &old);
	FlushInstructionCache(GetCurrentProcess(), at, 5);
	Log("memory: blocks of the game's allocator from %d KB on get their own exact piece (order %lu, the way of its blocks past an arena; arena %u MB, flags %#x)",
		kb, g_exactOrder, *(const DWORD*)0x64505C >> 20, *(const DWORD*)(0xC51C58 + 0x428));
}
static void MemoryHook() {
	const bool a = HotPatch("VirtualAlloc", (void*)H_VirtualAlloc, (void**)&g_vaOrig);
	const bool b = HotPatch("VirtualAllocEx", (void*)H_VirtualAllocEx, (void**)&g_vaExOrig);
	Log("memory: who sets the address space aside - the hook on VirtualAlloc %s, on VirtualAllocEx %s", a ? "in" : "NOT in (other bytes)", b ? "in" : "NOT in (other bytes)");
}
static void MemoryOwners() {
	// by the place that asked (a module has several: the game's arenas and its pieces over 16 MB are two)
	struct Owner { HMODULE mod; void* caller; int pieces; unsigned long long used, kept; } own[40] = {};
	int owners = 0;
	struct Bucket { int pieces; unsigned long long used, kept; } unseen[5] = {}, mapped = {};
	static const UINT_PTR EDGE[4] = { 1u << 20, 4u << 20, 16u << 20, 64u << 20 };
	struct Big { UINT_PTR base; unsigned long long span, used; void* caller; } big[8] = {};
	auto add = [&](UINT_PTR base, unsigned long long used, unsigned long long kept, unsigned long long span, bool isMapped) {
		if (isMapped) { mapped.pieces++; mapped.used += used; mapped.kept += kept; return; }
		void* caller = nullptr;
		AcquireSRWLockShared(&g_vaLock);
		unsigned h = (unsigned)(base >> 16) & (VA_NOTES - 1);
		for (int i = 0; i < 64; i++, h = (h + 1) & (VA_NOTES - 1)) {
			// a note only counts for a piece of the size it noted: a piece given back and its place taken again by
			// something the hook does not see kept the old note (wvr-n1/n2: "arenas" of 30 MB)
			if (g_vaNotes[h].base == base) { if (((g_vaNotes[h].size + 0xFFF) & ~(UINT_PTR)0xFFF) == span) caller = g_vaNotes[h].caller; break; }
			if (!g_vaNotes[h].base) break;
		}
		ReleaseSRWLockShared(&g_vaLock);
		if (used + kept > big[7].span) {
			int k = 7; big[k] = { base, used + kept, used, caller };
			for (; k > 0 && big[k].span > big[k - 1].span; k--) { Big t = big[k]; big[k] = big[k - 1]; big[k - 1] = t; }
		}
		HMODULE mod = nullptr;
		if (!caller || !GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)caller, &mod) || !mod) {
			int b = 0; while (b < 4 && span >= EDGE[b]) b++;
			unseen[b].pieces++; unseen[b].used += used; unseen[b].kept += kept;
			return;
		}
		int k = 0; while (k < owners && own[k].caller != caller) k++;
		if (k == owners) { if (owners == 40) k = 39; else { own[k].mod = mod; own[k].caller = caller; owners++; } }
		own[k].pieces++; own[k].used += used; own[k].kept += kept;
	};
	MEMORY_BASIC_INFORMATION m;
	UINT_PTR at = 0x10000, cur = 0;
	unsigned long long used = 0, kept = 0, span = 0; bool curMapped = false, curImage = false;
	while (true) {
		const bool more = at < 0xFFFF0000u && VirtualQuery((void*)at, &m, sizeof m) == sizeof m && m.RegionSize;
		const UINT_PTR base = more && m.State != MEM_FREE ? (UINT_PTR)m.AllocationBase : 0;
		if (base != cur || !more) {
			if (cur && !curImage) add(cur, used, kept, span, curMapped);
			cur = base; used = kept = span = 0; curMapped = curImage = false;
		}
		if (!more) break;
		if (base) {
			span += m.RegionSize;
			if (m.State == MEM_COMMIT) used += m.RegionSize; else kept += m.RegionSize;
			if (m.Type == MEM_MAPPED) curMapped = true;
			if (m.Type == MEM_IMAGE) curImage = true;
		}
		const UINT_PTR next = (UINT_PTR)m.BaseAddress + m.RegionSize;
		if (next <= at) break;
		at = next;
	}
	const double MB = 1048576.0;
	for (int i = 0; i < owners; i++)          // largest first
		for (int j = i + 1; j < owners; j++) if (own[j].used + own[j].kept > own[i].used + own[i].kept) { Owner t = own[i]; own[i] = own[j]; own[j] = t; }
	char line[1600]; int n = 0;
	for (int i = 0; i < owners && i < 12 && n < 1450; i++) {
		char path[MAX_PATH] = "?"; GetModuleFileNameA(own[i].mod, path, sizeof path);
		const char* s = strrchr(path, '\\');
		n += snprintf(line + n, sizeof line - n, " %s+0x%X %d pieces %.0f MB + %.0f only reserved;", s ? s + 1 : path,
			(unsigned)((UINT_PTR)own[i].caller - (UINT_PTR)own[i].mod), own[i].pieces, own[i].used / MB, own[i].kept / MB);
	}
	Log("memory: who holds it (VirtualAlloc of 256 KB and more, by the place that asked):%s", n ? line : " nobody seen");
	n = 0;
	for (int i = 0; i < 8 && big[i].span; i++) {
		char who[64] = "not seen";
		HMODULE mod = nullptr;
		if (big[i].caller && GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)big[i].caller, &mod) && mod) {
			char path[MAX_PATH] = "?"; GetModuleFileNameA(mod, path, sizeof path);
			const char* s = strrchr(path, '\\');
			snprintf(who, sizeof who, "%s+0x%X", s ? s + 1 : path, (unsigned)((UINT_PTR)big[i].caller - (UINT_PTR)mod));
		}
		n += snprintf(line + n, sizeof line - n, " %p %.1f MB (%.1f in use, %s);", (void*)big[i].base, big[i].span / MB, big[i].used / MB, who);
	}
	Log("memory: the largest pieces:%s", line);
	// the game's own allocator (WoW.exe 5875, object at 0xC51C58, read 2026-10-27): power-of-two blocks inside 16 MB arenas
	// it reserves itself (0x645050; at most 128 - table at +0x20C - and none given back), pieces over 16 MB straight from
	// VirtualAlloc (0x645910); +0x410 what was asked for, +0x414 what the rounding to a power of two adds, +0x41C committed,
	// +0x420 reserved (arenas and the big pieces)
	const BYTE* game = (const BYTE*)0xC51C58;
	int arenas = 0;
	for (int i = 0; i < 128; i++) if (((const UINT_PTR*)(game + 0x20C))[i]) arenas++;
	static bool saidCode;
	if (!saidCode) {
		// once: is the arena code the file's (push 0x01000000 at 0x64505B, add [eax+14h], 0x01000000 at 0x645073),
		// and how big is the first arena really (a DLL loaded before the proxy may change the allocator)
		saidCode = true;
		const BYTE* c = (const BYTE*)0x645050;
		char hex[200]; int k = 0;
		for (int i = 0; i < 0x31; i++) k += snprintf(hex + k, sizeof hex - k, "%02x", c[i]);
		UINT_PTR first = 0; for (int i = 0; i < 128 && !first; i++) first = ((const UINT_PTR*)(game + 0x20C))[i];
		unsigned long long span = 0;
		for (UINT_PTR q = first; q; ) {
			MEMORY_BASIC_INFORMATION r;
			if (VirtualQuery((void*)q, &r, sizeof r) != sizeof r || (UINT_PTR)r.AllocationBase != first || r.State == MEM_FREE) break;
			span += r.RegionSize; q = (UINT_PTR)r.BaseAddress + r.RegionSize;
		}
		Log("memory: the game's arena code at 0x645050: %s; its first arena %p spans %.1f MB", hex, (void*)first, span / MB);
	}
	Log("memory: the game's allocator: %d of its 128 arenas of 16 MB; reserved %.0f MB (arenas and pieces over 16 MB), committed %.0f; asked for %.0f, rounding up %.0f; %ld blocks the exact way",
		arenas, *(const unsigned*)(game + 0x420) / MB, *(const unsigned*)(game + 0x41C) / MB, *(const unsigned*)(game + 0x410) / MB, *(const unsigned*)(game + 0x414) / MB, g_exactBlocks);
	MapMemory mm;
	MapTerrainMemory(mm);
	Log("memory: Comfy's map from the files: %u tiles in full, %u for their ground alone (%u being read); on the card: ground %.0f MB, doodads %.0f, buildings %.0f (%u), leaf textures %.0f (%u); the buildings keep %.0f MB beside",
		mm.fullTiles, mm.groundTiles, mm.pending, mm.ground / MB, mm.doodads / MB, mm.buildings / MB, mm.buildingModels, mm.leafTex / MB, mm.textures, mm.kept / MB);
	unsigned long long uu = 0, uk = 0; int up = 0;
	n = 0;
	static const char* SIZE[5] = { "< 1 MB", "1-4 MB", "4-16 MB", "16-64 MB", "64 MB and more" };
	for (int b = 0; b < 5; b++) {
		uu += unseen[b].used; uk += unseen[b].kept; up += unseen[b].pieces;
		if (unseen[b].pieces) n += snprintf(line + n, sizeof line - n, " %s: %d pieces %.0f MB + %.0f;", SIZE[b], unseen[b].pieces, unseen[b].used / MB, unseen[b].kept / MB);
	}
	Log("memory: not seen by the hook (heaps, the kernel's own mappings, before CM_Load): %d pieces %.0f MB + %.0f only reserved -%s mapped files: %d pieces %.0f MB + %.0f; %ld notes lost",
		up, uu / MB, uk / MB, n ? line : " none;", mapped.pieces, mapped.used / MB, mapped.kept / MB, g_vaLost);
}
// [test] bufMB = N, bufPool = 0 default / 1 managed (2026-10-26, research for the address space): at frame 900, N MB
// of static vertex buffers in that pool, made, filled and kept, with the address space before and after; the
// question: does DXVK keep a copy of a managed buffer in the game's 32-bit address space (Comfy's map terrain puts
// its tiles, buildings and doodads into managed buffers)?
static void BufferPoolTest(IDirect3DDevice9* d) {
	static int done;
	if (done || g_frame < 900) return;
	char ini[MAX_PATH]; snprintf(ini, sizeof ini, "%scmproxy.ini", g_dir);
	const int mb = GetPrivateProfileIntA("test", "bufMB", 0, ini), pool = GetPrivateProfileIntA("test", "bufPool", 0, ini);
	done = 1;
	if (mb <= 0) return;
	Log("test: %d MB of static vertex buffers in the %s pool - before:", mb, pool ? "managed" : "default");
	MemoryReport();
	auto cvb = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, DWORD, DWORD, D3DPOOL, IDirect3DVertexBuffer9**, HANDLE*)>(DEV_CreateVertexBuffer);
	static IDirect3DVertexBuffer9* keep[256];
	int made = 0;
	for (int i = 0; i < mb / 4 && i < 256; i++) {
		void* p = nullptr;
		if (FAILED(cvb(d, 4u << 20, D3DUSAGE_WRITEONLY, 0, pool ? D3DPOOL_MANAGED : D3DPOOL_DEFAULT, &keep[i], nullptr)) || !keep[i]) break;
		if (SUCCEEDED(keep[i]->Lock(0, 0, &p, 0)) && p) { memset(p, i & 0xFF, 4u << 20); keep[i]->Unlock(); }
		made++;
	}
	Log("test: %d buffers of 4 MB made and filled - after:", made);
	MemoryReport();
}
static void Pace() {
	static LARGE_INTEGER freq, last;
	static long lastFrame, lastFar;
	if (g_frame % 600 != 0) return;
	LARGE_INTEGER now; QueryPerformanceCounter(&now);
	if (!freq.QuadPart) QueryPerformanceFrequency(&freq);
	else {
		long frames = g_frame - lastFrame;
		Log("frames %ld..%ld: %.2f ms each; water draws per frame: %.1f on the grid, %.1f on the client's vertices; %u chunks known (%ld places held another chunk); far terrain draws per frame: %.1f%s", lastFrame, g_frame,
			(now.QuadPart - last.QuadPart) * 1000.0 / freq.QuadPart / frames, g_gridDraws / (double)frames, g_plainDraws / (double)frames, (unsigned)g_chunks.size(), g_chunkSwaps,
			(g_farDraws - lastFar) / (double)frames, g_paused ? "; the client's own water (key)" : "");
		if (g_hfStatFrames > 0) {
			Log("hd far land: per frame %.1f tiles (%.1f at full detail), %.0f thousand triangles, in %ld of %ld frames; the square now +-%d round tile %d,%d",
				g_hfStatTiles / g_hfStatFrames, g_hfStatFull / g_hfStatFrames, g_hfStatTris / g_hfStatFrames / 1000.0, g_hfStatFrames, frames, g_hfR, g_hfCx, g_hfCy);
			g_hfStatTiles = g_hfStatFull = g_hfStatTris = 0.0; g_hfStatFrames = 0;
		}
		if (g_hfNWith + g_hfNWithout > 0)
			Log("hd far land: since the start, frames with a far pass: with its tiles %.2f ms each (%ld frames), without %.2f ms each (%ld frames)",
				g_hfNWith ? g_hfMsWith / g_hfNWith : 0.0, g_hfNWith, g_hfNWithout ? g_hfMsWithout / g_hfNWithout : 0.0, g_hfNWithout);
		if (g_madeTex) {
			Log("far cover: of the chunks round the camera (tiles %d..%d x %d..%d) the client lacks %d now, %d at most in these frames - there the far land hides what lies behind it",
				g_madeWin[0], g_madeWin[1], g_madeWin[2], g_madeWin[3], g_madeOpen, g_madeOpenMost);
			g_madeOpenMost = 0;
		}
		if (g_logMemory) MemoryReport();
		if (g_logMemory >= 3) MemoryOwners();
		if (g_reachFrames > 0)
		{
			Log("   water reach: the farthest water chunk %.0f yards from the camera (mean of the frames' farthest), %.0f at most; camera %.0f yards over the water level 0",
				g_reachSum / g_reachFrames, g_reachMost, g_fr.cam[2]);
			char a[256], b[256]; int na = 0, nb = 0;
			for (int i = 0; i < 20; i++) {
				na += snprintf(a + na, sizeof a - na, " %.1f", g_reachBins[i] / (double)frames);
				nb += snprintf(b + nb, sizeof b - nb, " %.1f", g_reachDepthBins[i] / (double)frames);
			}
			Log("   water draws per frame by 100 yards of distance:%s", a);
			Log("   ... and by 100 yards of depth along the line of sight:%s", b);
		}
		memset(g_reachBins, 0, sizeof g_reachBins); memset(g_reachDepthBins, 0, sizeof g_reachDepthBins);
	}
	last = now; lastFrame = g_frame; lastFar = g_farDraws; g_gridDraws = g_plainDraws = 0;
	g_reachSum = 0; g_reachFrames = 0; g_reachMost = 0;
}

// ---- test tool: pictures of consecutive frames ([log] burst) ----
// A fault that shows only while the camera moves is on no still picture, and the client names its
// own screenshots by the second. [log] burst = N writes the next N frames, as they go to the
// screen, into cmburst_<series>_<frame>.bmp beside the log; every new number starts a series.
static int g_burstSeen, g_burstSeries;
static IDirect3DSurface9* g_burstFlat; static IDirect3DSurface9* g_burstSys;
static void BurstRelease() {
	if (g_burstFlat) { g_burstFlat->Release(); g_burstFlat = nullptr; }
	if (g_burstSys) { g_burstSys->Release(); g_burstSys = nullptr; }
}
static void BurstDump(IDirect3DDevice9* d) {
	if (g_burstWant != g_burstSeen) {
		g_burstSeen = g_burstWant; g_burstLeft = g_burstWant > 400 ? 400 : g_burstWant;
		if (g_burstLeft > 0) g_burstSeries++;
	}
	if (g_burstLeft <= 0) { BurstRelease(); return; }
	IDirect3DSurface9* bb = nullptr;
	if (FAILED(d->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb)) || !bb) { g_burstLeft = 0; return; }
	D3DSURFACE_DESC desc; bb->GetDesc(&desc);
	bool ok = true;
	if (!g_burstFlat) ok = SUCCEEDED(d->CreateRenderTarget(desc.Width, desc.Height, desc.Format, D3DMULTISAMPLE_NONE, 0, FALSE, &g_burstFlat, nullptr)) && g_burstFlat
		&& SUCCEEDED(d->CreateOffscreenPlainSurface(desc.Width, desc.Height, desc.Format, D3DPOOL_SYSTEMMEM, &g_burstSys, nullptr)) && g_burstSys;
	D3DLOCKED_RECT lr = {};
	ok = ok && SUCCEEDED(DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, IDirect3DSurface9*, const RECT*, IDirect3DSurface9*, const RECT*, D3DTEXTUREFILTERTYPE)>(DEV_StretchRect)(d, bb, nullptr, g_burstFlat, nullptr, D3DTEXF_NONE))
		&& SUCCEEDED(d->GetRenderTargetData(g_burstFlat, g_burstSys)) && SUCCEEDED(g_burstSys->LockRect(&lr, nullptr, D3DLOCK_READONLY));
	bb->Release();
	if (!ok) { Log("burst: the frame's picture could not be read"); g_burstLeft = 0; BurstRelease(); return; }
	char path[MAX_PATH];
	snprintf(path, sizeof path, "%scmburst_%02d_%06ld.bmp", g_dir, g_burstSeries, g_frame);
	FILE* f = fopen(path, "wb");
	if (f) {
		BITMAPFILEHEADER fh = {}; BITMAPINFOHEADER ih = {};          // 32 bits a pixel, the top row first
		fh.bfType = 0x4D42; fh.bfOffBits = sizeof fh + sizeof ih; fh.bfSize = fh.bfOffBits + desc.Width * desc.Height * 4;
		ih.biSize = sizeof ih; ih.biWidth = (LONG)desc.Width; ih.biHeight = -(LONG)desc.Height; ih.biPlanes = 1; ih.biBitCount = 32; ih.biCompression = BI_RGB;
		fwrite(&fh, sizeof fh, 1, f); fwrite(&ih, sizeof ih, 1, f);
		for (UINT y = 0; y < desc.Height; y++) fwrite((const BYTE*)lr.pBits + y * lr.Pitch, 4, desc.Width, f);
		fclose(f);
	}
	g_burstSys->UnlockRect();
	// the water's clock of this frame: writing the pictures slows the frames down, and how fast the sparks
	// change can only be measured against the time that really passed between two of them
	Log("burst: frame %ld, water clock %.4f s", g_frame, g_seconds);
	if (--g_burstLeft == 0) { Log("burst: series %d written, the last frame %ld", g_burstSeries, g_frame); BurstRelease(); }
}

static HRESULT STDMETHODCALLTYPE H_Present(IDirect3DDevice9* d, const RECT* a, const RECT* b, HWND w, const RGNDATA* r) {
	PerfHook perfHook;
	Poll();
	ControlsTick();
	FarReach();
	NearClip();
	FarTiles();
	FarNear();
	WorldReach();
	GpuWait();
	ObjectsReach();
	FogReach();
	SkyStars();
	SkyMoon();
	WeatherTest();
	BakedShadows();
	LandLod();
	MapShadowsOn();
	CullAround();
	SkyCloudDetail();
	TerrainReport();
	if (g_frameLog) {
		F("# end of frame %ld: %d draws", g_frame, g_drawInFrame);
		fclose(g_frameLog); g_frameLog = nullptr;
	}
	WaterFlush(d); VsGiveBack(d);
	if (g_waterFrame == g_frame) { O_SetTexture(d, 9, nullptr); O_SetTexture(d, D3DVERTEXTEXTURESAMPLER0, nullptr); g_depthBound = nullptr; }
	WatchEnd();
	BakedCoords(d, -1);
	BurstDump(d);
	CfPaused(g_paused);
	CfPresent(d);                 // the end of Comfy's frame
	if (CfStage() > 0 && !g_paused) StencilResync(d);   // only where Comfy ran: stage 0 is cm-367
	PerfPresentBefore(d);
	HRESULT hr;
	{
		PerfTicks pt(PC_PRESENT);
		hr = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, const RECT*, const RECT*, HWND, const RGNDATA*)>(DEV_Present)(d, a, b, w, r);
	}
	PerfPresentAfter(d);
	ProfTick();
	ShadowForget();               // the frame's casters: their buffers are let go
	g_frame++;
	{
		// for the list: the mean time of a frame over each second
		static LARGE_INTEGER freq, from, prev; static long count;
		LARGE_INTEGER now; QueryPerformanceCounter(&now);
		if (!freq.QuadPart) { QueryPerformanceFrequency(&freq); from = now; prev = now; }
		ObjectTimes((now.QuadPart - prev.QuadPart) * 1000.0 / freq.QuadPart);
		ImpTimes((now.QuadPart - prev.QuadPart) * 1000.0 / freq.QuadPart);
		HfTimes((now.QuadPart - prev.QuadPart) * 1000.0 / freq.QuadPart);
		prev = now;
		count++;
		double secs = (now.QuadPart - from.QuadPart) / (double)freq.QuadPart;
		if (secs >= 1.0) { g_frameMs = (float)(secs * 1000.0 / count); from = now; count = 0; }
	}
	Pace();
	BufferPoolTest(d);
	g_drawInFrame = 0;
	// frames are written down from the first one with the world in it: the screens before it would use the count up
	static long worldSince = -1;
	if (worldSince < 0 && g_fr.worldFrame == g_frame - 1) worldSince = g_frame;
	if (g_captureEvery > 0 && g_captures < g_captureMax && worldSince >= 0 && ((g_frame - worldSince) % g_captureEvery) == 0) {
		char path[MAX_PATH];
		snprintf(path, sizeof path, "%scmproxy_frame_%ld.txt", g_dir, g_frame);
		g_frameLog = fopen(path, "w");
		g_captures++;
		F("# frame %ld", g_frame);
		DescribeTargets(d);
	}
	return hr;
}

static void LogPresentParams(const char* what, const D3DPRESENT_PARAMETERS* p) {
	char f1[8], f2[8];
	if (p) Log("%s: backbuffer %ux%u fmt %s count %u multisample %d quality %lu swap %d windowed %d autoDepth %d depthFmt %s flags %#lx interval %#x",
		what, p->BackBufferWidth, p->BackBufferHeight, FmtName(p->BackBufferFormat, f1), p->BackBufferCount, (int)p->MultiSampleType,
		p->MultiSampleQuality, (int)p->SwapEffect, (int)p->Windowed, (int)p->EnableAutoDepthStencil, FmtName(p->AutoDepthStencilFormat, f2), p->Flags,
		p->PresentationInterval);
}
static HRESULT STDMETHODCALLTYPE H_Reset(IDirect3DDevice9* d, D3DPRESENT_PARAMETERS* p) {
	PerfHook perfHook;
	LogPresentParams("Reset", p);
	WaterReleaseCopies(); // textures of the default pool have to be gone before a reset
	AirReleaseCopies(); O_SetTexture(d, 12, nullptr); O_SetTexture(d, 13, nullptr); O_SetTexture(d, 14, nullptr);
	ProbeRelease(false); O_SetTexture(d, 15, nullptr);
	TopRelease(false);
	CloudRelease(false);
	ShadeRelease(false);
	LabelRelease(false);
	PostRelease(false);
	ShadowRelease(false); O_SetTexture(d, 11, nullptr); O_SetTexture(d, 10, nullptr);
	BurstRelease();
	ImpLost(); ImpPagesRelease(); FarWaterRelease(); HfLost(); MadeLost(); O_SetTexture(d, D3DVERTEXTEXTURESAMPLER1, nullptr);
	O_SetTexture(d, 8, nullptr); O_SetTexture(d, 9, nullptr); O_SetTexture(d, D3DVERTEXTEXTURESAMPLER0, nullptr);
	g_chunks.clear(); g_drawn.clear(); g_vsBorrowed = false; // a reset clears the shader constants, and the client fills its buffers again
	CfReset();                    // Comfy's objects of the default pool go too
	PerfRelease(); g_pfFailed = false;   // the time stamps are made again at the next timed frame
	D3DFORMAT asked; bool stencil = StencilAsk(p, &asked);
	HRESULT hr = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DPRESENT_PARAMETERS*)>(DEV_Reset)(d, p);
	if (stencil && FAILED(hr)) {
		Log("Reset with a stencil part in the depth buffer -> %#lx: once more as the client asked", hr);
		p->AutoDepthStencilFormat = asked; stencil = false;
		hr = DevOrig<HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DPRESENT_PARAMETERS*)>(DEV_Reset)(d, p);
	}
	if (stencil) p->AutoDepthStencilFormat = asked;
	g_stencilHas = stencil;
	// a reset puts every render state back: the stencil's are set anew by the next draw
	S.rs[D3DRS_STENCILENABLE] = 0; S.rs[D3DRS_STENCILFUNC] = 0; S.rs[D3DRS_STENCILPASS] = 0; S.rs[D3DRS_STENCILREF] = 0;
	S.rs[D3DRS_STENCILWRITEMASK] = 0; S.rs[D3DRS_STENCILMASK] = 0;
	if (SUCCEEDED(hr)) CfAfterReset();
	Log("Reset -> %#lx%s", hr, stencil ? ", the depth buffer with a stencil part" : "");
	return hr;
}

static void HookDevice(IDirect3DDevice9* dev) {
	void** vt = *(void***)dev;
	if (vt == g_devTable + 2) return; // already ours
	g_devOrig = vt;
	// two slots in front of the table belong to it too in a GCC build (offset-to-top, type info)
	memcpy(g_devTable, vt - 2, sizeof g_devTable);
	void** t = g_devTable + 2;
	t[DEV_Reset] = (void*)H_Reset; t[DEV_Present] = (void*)H_Present; t[DEV_CreateTexture] = (void*)H_CreateTexture;
	t[DEV_SetRenderTarget] = (void*)H_SetRenderTarget; t[DEV_SetDepthStencilSurface] = (void*)H_SetDepthStencilSurface;
	t[DEV_BeginScene] = (void*)H_BeginScene; t[DEV_EndScene] = (void*)H_EndScene; t[DEV_Clear] = (void*)H_Clear;
	t[DEV_SetTransform] = (void*)H_SetTransform; t[DEV_SetMaterial] = (void*)H_SetMaterial; t[DEV_SetLight] = (void*)H_SetLight;
	t[DEV_SetViewport] = (void*)H_SetViewport; t[DEV_StretchRect] = (void*)H_StretchRect;
	t[DEV_LightEnable] = (void*)H_LightEnable; t[DEV_SetRenderState] = (void*)H_SetRenderState; t[DEV_SetTexture] = (void*)H_SetTexture;
	t[DEV_DrawPrimitive] = (void*)H_DrawPrimitive; t[DEV_DrawIndexedPrimitive] = (void*)H_DrawIndexedPrimitive;
	t[DEV_DrawPrimitiveUP] = (void*)H_DrawPrimitiveUP; t[DEV_DrawIndexedPrimitiveUP] = (void*)H_DrawIndexedPrimitiveUP;
	t[DEV_SetVertexDeclaration] = (void*)H_SetVertexDeclaration; t[DEV_SetFVF] = (void*)H_SetFVF;
	t[DEV_CreateVertexShader] = (void*)H_CreateVertexShader; t[DEV_SetVertexShader] = (void*)H_SetVertexShader;
	t[DEV_SetStreamSource] = (void*)H_SetStreamSource; t[DEV_CreatePixelShader] = (void*)H_CreatePixelShader;
	t[DEV_SetIndices] = (void*)H_SetIndices; t[DEV_SetVertexShaderConstantF] = (void*)H_SetVertexShaderConstantF;
	t[DEV_SetPixelShader] = (void*)H_SetPixelShader;
	t[DEV_CreateDepthStencilSurface] = (void*)H_CreateDepthStencilSurface;
	t[DEV_CreateVertexBuffer] = (void*)H_CreateVertexBuffer; t[DEV_CreateIndexBuffer] = (void*)H_CreateIndexBuffer;
	*(void***)dev = t;
	Log("device %p hooked (original table %p)", (void*)dev, (void*)vt);
}
// A part of Comfy draws (comfy_bridge.cpp): meanwhile the device object holds the device's own table, so the part's
// calls pass the proxy's hooks and leave S what the client set. The client draws on this thread alone.
void CmPassBegin(IDirect3DDevice9* d) { if (g_devOrig && d && *(void***)d == g_devTable + 2) *(void***)d = g_devOrig; }
void CmPassEnd(IDirect3DDevice9* d) { if (g_devOrig && d && *(void***)d == g_devOrig) *(void***)d = g_devTable + 2; }
float CmRainNow() { return g_airRain; }

// The client makes a new device (its first, or after "gxRestart" and some changes of the video
// options): everything this proxy made on the old one, and everything it remembers of it, goes.
// The proxy's shaders and textures hold the old device alive until here.
static void ForgetDevice() {
	CfForget();
	PerfRelease(); g_pfFailed = false;
	ImpProbeRelease();
	ImpRelease(true); g_impAgain = true; ImpPagesRelease(); ImpFarRelease(); ImpNearRelease(); ImpMeshRelease(); g_impPagesBroken = false;
	WaterReleaseCopies();
	if (g_waterVS) { g_waterVS->Release(); g_waterVS = nullptr; }
	if (g_waterPS) { g_waterPS->Release(); g_waterPS = nullptr; }
	if (g_normalTex) { g_normalTex->Release(); g_normalTex = nullptr; }
	if (g_chopTex) { g_chopTex->Release(); g_chopTex = nullptr; }
	OceanRelease();
	if (g_gridVS) { g_gridVS->Release(); g_gridVS = nullptr; }
	AirReleaseCopies();
	if (g_airVS) { g_airVS->Release(); g_airVS = nullptr; }
	if (g_airPS) { g_airPS->Release(); g_airPS = nullptr; }
	if (g_glowPS) { g_glowPS->Release(); g_glowPS = nullptr; }
	g_glowBroken = false; g_glowSwaps = 0;
	if (g_airDecl) { g_airDecl->Release(); g_airDecl = nullptr; }
	g_airBroken = false; g_airPasses = 0; g_airBaseSet = false;
	for (int i = 0; i < 3; i++) if (g_raysPS[i]) { g_raysPS[i]->Release(); g_raysPS[i] = nullptr; }
	g_raysBroken = false; g_raysPasses = 0;
	ProbeRelease(true); g_probeBroken = false; g_probeFrame = -1000;
	TopRelease(true); g_topBroken = false; g_topHas = false; g_topFrame = -1000;
	if (g_fogLowPS) { g_fogLowPS->Release(); g_fogLowPS = nullptr; }
	g_fogLowBroken = false; g_fogLowPasses = 0;
	LabelRelease(true);
	PostRelease(true);
	if (g_domeVS) { g_domeVS->Release(); g_domeVS = nullptr; }
	if (g_domePS) { g_domePS->Release(); g_domePS = nullptr; }
	if (g_domeLut) { g_domeLut->Release(); g_domeLut = nullptr; }
	CloudRelease(true); g_cloudsBroken = false;
	ShadeRelease(true);
	ShadowRelease(true);
	BurstRelease();
	if (g_farVS) { g_farVS->Release(); g_farVS = nullptr; }
	if (g_farPS) { g_farPS->Release(); g_farPS = nullptr; }
	for (int i = 0; i < FAR_MAPS; i++) { if (g_farMap[i]) { g_farMap[i]->Release(); g_farMap[i] = nullptr; } g_farMapTried[i] = false; }
	FarWaterRelease();
	if (g_ringTex) { g_ringTex->Release(); g_ringTex = nullptr; } g_ringMap = -1; g_ringBroken = false; RingForget();
	HdRelease();
	HfRelease();
	MadeRelease();
	g_farBroken = false; g_farDraws = 0;
	if (g_restorePS) { g_restorePS->Release(); g_restorePS = nullptr; }
	g_drawn.clear();
	if (g_gridVB) { g_gridVB->Release(); g_gridVB = nullptr; }
	if (g_gridDecl) { g_gridDecl->Release(); g_gridDecl = nullptr; }
	for (int i = 0; i < GRID_LEVELS; i++) if (g_gridIB[i]) { g_gridIB[i]->Release(); g_gridIB[i] = nullptr; }
	g_chunks.clear(); g_vsBorrowed = false;
	for (auto& it : g_ps) { if (it.second.plain) it.second.plain->Release(); if (it.second.beyond) it.second.beyond->Release(); }
	S.psInfo = nullptr; S.psPlain = nullptr; g_bakedTex = -1;
	g_ps.clear(); g_vs.clear(); g_tex.clear();
	g_depthBound = nullptr; g_waterBroken = false; g_reszOk = -1; g_depthLogged = 0; g_waterDrawsLogged = 0;
	memset(&S, 0, sizeof S);
}

static void AddonInstall();

static HRESULT STDMETHODCALLTYPE H_CreateDevice(IDirect3D9* d3d, UINT adapter, D3DDEVTYPE type, HWND wnd, DWORD flags, D3DPRESENT_PARAMETERS* p, IDirect3DDevice9** out) {
	PerfHook perfHook;
	LogPresentParams("CreateDevice", p);
	ForgetDevice();
	D3DFORMAT asked; bool stencil = StencilAsk(p, &asked);
	HRESULT hr = ((HRESULT(STDMETHODCALLTYPE*)(IDirect3D9*, UINT, D3DDEVTYPE, HWND, DWORD, D3DPRESENT_PARAMETERS*, IDirect3DDevice9**))g_d3dOrig[D3D_CreateDevice])(d3d, adapter, type, wnd, flags, p, out);
	if (stencil && FAILED(hr)) {
		Log("CreateDevice with a stencil part in the depth buffer -> %#lx: once more as the client asked", hr);
		p->AutoDepthStencilFormat = asked; stencil = false;
		hr = ((HRESULT(STDMETHODCALLTYPE*)(IDirect3D9*, UINT, D3DDEVTYPE, HWND, DWORD, D3DPRESENT_PARAMETERS*, IDirect3DDevice9**))g_d3dOrig[D3D_CreateDevice])(d3d, adapter, type, wnd, flags, p, out);
	}
	if (stencil) p->AutoDepthStencilFormat = asked;
	g_stencilHas = stencil;
	memset(&S.rs[D3DRS_STENCILENABLE], 0, sizeof(DWORD)); S.rs[D3DRS_STENCILFUNC] = 0; S.rs[D3DRS_STENCILPASS] = 0; S.rs[D3DRS_STENCILREF] = 0;
	Log("CreateDevice flags %#lx -> %#lx%s", flags, hr, stencil ? "; the depth buffer made with a stencil part (the client asked for none): the proxy notes there what light each pixel was drawn in" : "");
	if (SUCCEEDED(hr) && out && *out) {
		HookDevice(*out);
		CfInit(g_dir); ComfyTakesOver();      // once (CM_Load does it first where ssloader calls it)
		AddonInstall();
		CfDevice(*out, g_devOrig);
	}
	return hr;
}

// With the AMD report switched on, DXVK names AMD as the card's maker to everyone who asks. The
// client must not see that (it keeps settings and work-arounds per maker): it gets the true maker,
// read from the card's name, which DXVK leaves alone.
static HRESULT STDMETHODCALLTYPE H_GetAdapterIdentifier(IDirect3D9* d3d, UINT adapter, DWORD flags, D3DADAPTER_IDENTIFIER9* id) {
	PerfHook perfHook;
	HRESULT hr = ((HRESULT(STDMETHODCALLTYPE*)(IDirect3D9*, UINT, DWORD, D3DADAPTER_IDENTIFIER9*))g_d3dOrig[D3D_GetAdapterIdentifier])(d3d, adapter, flags, id);
	static int logged;
	if (SUCCEEDED(hr) && id) {
		DWORD told = id->VendorId;
		if (g_amdForced && id->VendorId == 0x1002) {
			char name[MAX_DEVICE_IDENTIFIER_STRING + 1];
			memcpy(name, id->Description, MAX_DEVICE_IDENTIFIER_STRING); name[MAX_DEVICE_IDENTIFIER_STRING] = 0;
			_strlwr(name);
			if (strstr(name, "nvidia") || strstr(name, "geforce") || strstr(name, "quadro")) { id->VendorId = 0x10DE; strcpy(id->Driver, "nvd3dum.dll"); }
			else if (strstr(name, "intel")) { id->VendorId = 0x8086; strcpy(id->Driver, "igdumd32.dll"); }
		}
		if (logged++ < 2) Log("adapter %u: \"%s\" driver %s, maker %04lx from the real Direct3D 9, %04lx handed to the client, device %04lx", adapter, id->Description, id->Driver, told, id->VendorId, id->DeviceId);
	}
	return hr;
}

static bool IsDxvk(HMODULE m) {
	// an export only DXVK has (DXVK_RegisterAnnotation, by number; seen in 3.1.1)
	return GetProcAddress(m, MAKEINTRESOURCEA(28257)) != nullptr;
}

// A function of a module, read from its export table - not through GetProcAddress. When Windows'
// compatibility shim DWM8And16Bit (apphelp.dll) is on for WoW.exe, GetProcAddress hands out the
// shim's own Direct3DCreate9. That one patches the real IDirect3D9 table in place (CreateDevice
// among others) and later finds the original method by the object's table pointer - here the
// proxy's copy, so it finds none and calls address 0: ERROR #132 at 0x00000000 right after the
// log line "CreateDevice:" (runs imp-5a, wf-008, the owner's client 2026-10-15 08:40).
static FARPROC ExportOf(HMODULE m, const char* name) {
	BYTE* base = (BYTE*)m;
	IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
	IMAGE_DATA_DIRECTORY dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_EXPORT];
	if (!dir.VirtualAddress) return nullptr;
	IMAGE_EXPORT_DIRECTORY* ex = (IMAGE_EXPORT_DIRECTORY*)(base + dir.VirtualAddress);
	DWORD* names = (DWORD*)(base + ex->AddressOfNames);
	WORD* ordinals = (WORD*)(base + ex->AddressOfNameOrdinals);
	DWORD* functions = (DWORD*)(base + ex->AddressOfFunctions);
	for (DWORD i = 0; i < ex->NumberOfNames; i++) {
		if (strcmp((const char*)(base + names[i]), name) != 0) continue;
		DWORD rva = functions[ordinals[i]];
		// a forwarder ("dll.function", inside the export directory): the loader follows it
		if (rva >= dir.VirtualAddress && rva < dir.VirtualAddress + dir.Size) return GetProcAddress(m, name);
		return (FARPROC)(base + rva);
	}
	return nullptr;
}

extern "C" IDirect3D9* WINAPI CM_Direct3DCreate9(UINT sdk) {
	if (!g_real) {
		char path[MAX_PATH] = "d3d9.dll";
		// the name alone: Windows looks next to the exe first (DXVK), then in its own folder
		g_real = LoadLibraryA(path);
		const char* which = "d3d9.dll as the client would have found it";
		if (g_real == g_self) {
			// this file itself is named d3d9.dll (the first cut's way in): the real one waits under another name
			snprintf(path, sizeof path, "%sdxvk_d3d9.dll", g_dir);
			g_real = LoadLibraryA(path);
			which = "dxvk_d3d9.dll next to the exe";
			if (!g_real) {
				char sys[MAX_PATH]; GetSystemDirectoryA(sys, sizeof sys);
				snprintf(path, sizeof path, "%s\\d3d9.dll", sys);
				g_real = LoadLibraryA(path);
				which = "the system's d3d9.dll";
			}
		}
		if (g_real) { GetModuleFileNameA(g_real, path, sizeof path); g_realIsDxvk = IsDxvk(g_real); }
		Log("real Direct3D 9: %s (%s)%s", g_real ? which : "NOT FOUND", path, g_realIsDxvk ? ", DXVK" : "");
	}
	if (!g_real) return nullptr;
	FARPROC real = ExportOf(g_real, "Direct3DCreate9"), asked = GetProcAddress(g_real, "Direct3DCreate9");
	char other[MAX_PATH + 96] = "";
	if (asked != real) {
		// only said: what GetProcAddress gives instead (see ExportOf)
		char who[MAX_PATH] = "?"; HMODULE m = nullptr;
		if (asked && GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)asked, &m))
			GetModuleFileNameA(m, who, sizeof who);
		snprintf(other, sizeof other, "; GetProcAddress names another Direct3DCreate9 (%p in %s), the proxy takes the real one", (void*)asked, who);
	}
	auto create = (IDirect3D9 * (WINAPI*)(UINT))(real ? real : asked);
	IDirect3D9* d3d = create ? create(sdk) : nullptr;
	if (d3d) {
		void** vt = *(void***)d3d;
		if (vt != g_d3dTable + 2) {
			g_d3dOrig = vt;
			memcpy(g_d3dTable, vt - 2, sizeof g_d3dTable);
			g_d3dTable[2 + D3D_CreateDevice] = (void*)H_CreateDevice;
			g_d3dTable[2 + D3D_GetAdapterIdentifier] = (void*)H_GetAdapterIdentifier;
		}
		*(void***)d3d = g_d3dTable + 2;
	}
	Log("Direct3DCreate9(%u) -> %p%s", sdk, (void*)d3d, other);
	return d3d;
}

// ---- the way in ----
static HMODULE WINAPI H_LoadLibraryA(LPCSTR name) {
	if (name) {
		const char* file = strrchr(name, '\\');
		file = file ? file + 1 : name;
		if (_stricmp(file, "d3d9.dll") == 0 || _stricmp(file, "d3d9") == 0) {
			Log("the client asks for \"%s\": it gets cmproxy.dll, whose Direct3DCreate9 loads the real one", name);
			return g_self;
		}
	}
	return LoadLibraryA(name);
}

// One entry of a module's import table, found by name, pointed somewhere else.
static bool PatchImport(HMODULE module, const char* dll, const char* function, void* target) {
	BYTE* base = (BYTE*)module;
	IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
	IMAGE_DATA_DIRECTORY dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
	if (!dir.VirtualAddress) return false;
	for (IMAGE_IMPORT_DESCRIPTOR* imp = (IMAGE_IMPORT_DESCRIPTOR*)(base + dir.VirtualAddress); imp->Name; imp++) {
		if (_stricmp((const char*)(base + imp->Name), dll) != 0 || !imp->OriginalFirstThunk) continue;
		IMAGE_THUNK_DATA* names = (IMAGE_THUNK_DATA*)(base + imp->OriginalFirstThunk);
		IMAGE_THUNK_DATA* slots = (IMAGE_THUNK_DATA*)(base + imp->FirstThunk);
		for (; names->u1.AddressOfData; names++, slots++) {
			if (names->u1.Ordinal & IMAGE_ORDINAL_FLAG) continue;
			if (strcmp((const char*)((IMAGE_IMPORT_BY_NAME*)(base + names->u1.AddressOfData))->Name, function) != 0) continue;
			DWORD old = 0;
			if (!VirtualProtect(&slots->u1.Function, sizeof(void*), PAGE_READWRITE, &old)) return false;
			slots->u1.Function = (DWORD_PTR)target;
			VirtualProtect(&slots->u1.Function, sizeof(void*), old, &old);
			return true;
		}
	}
	return false;
}

// ---- the addon, written into the game (cm-369) ----
// The WoWVanillaRemastered addon travels inside this DLL (addon.rc: its files as resources), so it always fits the
// DLL's CVars and comes with every update of the mod (the owner, 2026-10-19: the DLL puts it there itself). At load
// each file goes to <game>\Interface\AddOns\WoWVanillaRemastered\ when it is missing or differs. The owner edits addons
// in the game's folder, so a file that differs from what this DLL last wrote there (written.txt keeps each file's
// hash) is copied to backup\<name>.<time> beside it first. The launcher leaves the folder alone: every folder of its
// manifest allows files it does not know. With the mod off nothing loads this DLL; the addon finds no CVars and says
// nothing.
static const char* const ADDON_RES[] = { "WVR_TOC", "WVR_LUA", "WVR_BINDINGS" };
static const char* const ADDON_FILE[] = { "WoWVanillaRemastered.toc", "WoWVanillaRemastered.lua", "Bindings.xml" };
enum { ADDON_FILES = sizeof ADDON_FILE / sizeof ADDON_FILE[0] };

static unsigned long long Fnv64(const void* p, size_t n) {
	unsigned long long h = 14695981039346656037ull;
	for (size_t i = 0; i < n; i++) { h ^= ((const unsigned char*)p)[i]; h *= 1099511628211ull; }
	return h;
}

static bool FileHash(const char* path, unsigned long long* hash, size_t* size) {
	FILE* f = fopen(path, "rb");
	if (!f) return false;
	unsigned long long h = 14695981039346656037ull; size_t n = 0; unsigned char buf[16384]; size_t got;
	while ((got = fread(buf, 1, sizeof buf, f)) > 0) {
		for (size_t i = 0; i < got; i++) { h ^= buf[i]; h *= 1099511628211ull; }
		n += got;
	}
	fclose(f);
	*hash = h; *size = n;
	return true;
}

static void AddonInstall() {
	static bool done;
	if (done) return;
	done = true;
	char dir[MAX_PATH];
	GetModuleFileNameA(nullptr, dir, sizeof dir);
	char* slash = strrchr(dir, '\\');
	if (!slash) { Log("addon: no folder for the game"); return; }
	slash[1] = 0;
	const char* parts[] = { "Interface\\", "AddOns\\", "WoWVanillaRemastered\\" };
	for (int i = 0; i < 3; i++) { strncat_s(dir, parts[i], _TRUNCATE); CreateDirectoryA(dir, nullptr); }
	// what this DLL wrote last time: "<file> <hash>" a line
	char stampPath[MAX_PATH]; snprintf(stampPath, sizeof stampPath, "%swritten.txt", dir);
	unsigned long long stamp[ADDON_FILES] = {}; bool stamped[ADDON_FILES] = {};
	if (FILE* f = fopen(stampPath, "r")) {
		char name[128]; unsigned long long h;
		while (fscanf(f, "%127s %llx", name, &h) == 2)
			for (int i = 0; i < ADDON_FILES; i++) if (_stricmp(name, ADDON_FILE[i]) == 0) { stamp[i] = h; stamped[i] = true; }
		fclose(f);
	}
	int wrote = 0, kept = 0, failed = 0;
	unsigned long long now[ADDON_FILES] = {};
	for (int i = 0; i < ADDON_FILES; i++) {
		HRSRC res = FindResourceA(g_self, ADDON_RES[i], MAKEINTRESOURCEA(10));      // RT_RCDATA
		HGLOBAL mem = res ? LoadResource(g_self, res) : nullptr;
		const void* data = mem ? LockResource(mem) : nullptr;
		const DWORD size = res ? SizeofResource(g_self, res) : 0;
		if (!data || !size) { Log("addon: %s is not in this DLL", ADDON_FILE[i]); failed++; continue; }
		now[i] = Fnv64(data, size);
		char path[MAX_PATH]; snprintf(path, sizeof path, "%s%s", dir, ADDON_FILE[i]);
		unsigned long long had = 0; size_t hadSize = 0;
		const bool there = FileHash(path, &had, &hadSize);
		if (there && had == now[i] && hadSize == size) { kept++; continue; }
		if (there && !(stamped[i] && stamp[i] == had)) {
			// not what this DLL wrote: someone changed it; keep a copy
			SYSTEMTIME t; GetLocalTime(&t);
			char backupDir[MAX_PATH], backup[MAX_PATH];
			snprintf(backupDir, sizeof backupDir, "%sbackup", dir);
			CreateDirectoryA(backupDir, nullptr);
			snprintf(backup, sizeof backup, "%s\\%s.%04d%02d%02d-%02d%02d%02d", backupDir, ADDON_FILE[i], t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
			const bool copied = CopyFileA(path, backup, FALSE) != 0;
			Log("addon: %s differs from what this DLL last wrote - %s %s", ADDON_FILE[i], copied ? "copied to" : "could NOT be copied to", backup);
			if (!copied) { failed++; now[i] = stamp[i]; continue; }        // leave it, rather than lose it
		}
		char tmp[MAX_PATH]; snprintf(tmp, sizeof tmp, "%s.new", path);
		FILE* f = fopen(tmp, "wb");
		const bool ok = f && fwrite(data, 1, size, f) == size;
		if (f) fclose(f);
		if (ok && MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING)) {
			wrote++;
			Log("addon: wrote %s%s (%lu bytes, %s)", dir, ADDON_FILE[i], (unsigned long)size, there ? "changed" : "new");
		} else {
			DeleteFileA(tmp);
			failed++; now[i] = there ? had : 0;
			Log("addon: could NOT write %s%s (error %lu)", dir, ADDON_FILE[i], GetLastError());
		}
	}
	if (FILE* f = fopen(stampPath, "w")) {
		for (int i = 0; i < ADDON_FILES; i++) if (now[i]) fprintf(f, "%s %llx\n", ADDON_FILE[i], now[i]);
		fclose(f);
	}
	Log("addon: WoWVanillaRemastered in %s - %d written, %d as they were, %d failed", dir, wrote, kept, failed);
}

// Called by ssloader.dll right after it loaded this DLL (a line in dlls.txt), long before the client
// starts its graphics.
extern "C" void CM_Load(void) {
	static bool done;
	if (done) return;
	done = true;
	// stay loaded: the client frees the "d3d9.dll" it was handed when it shuts its graphics down
	HMODULE pin = nullptr;
	GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_PIN | GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS, (LPCSTR)&CM_Load, &pin);
	// DXVK reads DXVK_CONFIG when it starts, after its dxvk.conf (if there is one). The AMD report: whatever is on now - any of
	// the effects can be switched on while playing, and the water, the haze and the far ground's colour need the depth copy.
	// The frame latency ([dxvk] frameLatency): with the client's own wait gone (GpuWait) DXVK alone keeps the CPU near the GPU.
	if (g_forceAmd || g_frameLatency > 0 || g_latencySleep) {
		char now[2048], add[200] = "", want[2300];
		if (g_forceAmd) strcat_s(add, "d3d9.customVendorId = 1002");
		if (g_frameLatency > 0) { char fl[64]; snprintf(fl, sizeof fl, "%sd3d9.maxFrameLatency = %d", add[0] ? ";" : "", g_frameLatency > 16 ? 16 : g_frameLatency); strcat_s(add, fl); }
		if (g_latencySleep) { strcat_s(add, add[0] ? ";" : ""); strcat_s(add, "dxvk.latencySleep = True"); }
		DWORD n = GetEnvironmentVariableA("DXVK_CONFIG", now, sizeof now);
		if (n > 0 && n < sizeof now) snprintf(want, sizeof want, "%s;%s", now, add);
		else snprintf(want, sizeof want, "%s", add);
		const bool set = SetEnvironmentVariableA("DXVK_CONFIG", want) != 0;
		g_amdForced = g_forceAmd && set;
		Log("DXVK_CONFIG = \"%s\" (%s)", want, set ? "set" : "FAILED");
	}
	if (g_logMemory >= 3) MemoryHook();    // research: before DXVK and the driver are loaded
	ExactInstall();                        // [memory] exactFrom: before the client allocates much
	bool ok = PatchImport(GetModuleHandleA(nullptr), "KERNEL32.dll", "LoadLibraryA", (void*)H_LoadLibraryA);
	Log("Load: the exe's import of LoadLibraryA %s", ok ? "now leads here" : "was NOT found - the proxy stays out of the picture");
	CfInit(g_dir);            // Comfy's parts: settings, log comfy.log, the shaders compiled ahead (out of DllMain)
	ComfyTakesOver();
	AddonInstall();           // the WoWVanillaRemastered addon, before the client looks for addons
}

BOOL WINAPI DllMain(HINSTANCE inst, DWORD reason, LPVOID) {
	if (reason == DLL_PROCESS_ATTACH) {
		DisableThreadLibraryCalls(inst);
		g_self = inst;
		GetModuleFileNameA(inst, g_dir, sizeof g_dir);
		char* slash = strrchr(g_dir, '\\');
		if (slash) slash[1] = 0;
		char path[MAX_PATH];
		snprintf(path, sizeof path, "%scmproxy.log", g_dir);
		g_log = fopen(path, "w");
		snprintf(g_ini, sizeof g_ini, "%scmproxy.ini", g_dir);
		ReadSettings();
		g_pressSeen = g_pressNo;
		Log("cmproxy (research), built " __DATE__ " " __TIME__ ": log every %d frames (max %d), water %d, debug %d, %u ocean hashes, key %d",
			g_captureEvery, g_captureMax, g_water, g_debugMode, (unsigned)g_oceanHashes.size(), g_toggleKey);
		Log("keys: everything %d; the switches are the WoWVanillaRemastered addon's (cm-369: no list, no Ctrl+Shift keys)", g_toggleKey);
	}
	return TRUE;
}
