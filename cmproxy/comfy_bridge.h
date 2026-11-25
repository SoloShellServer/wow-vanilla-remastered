// comfy_bridge.h: the proxy's hooks drive the parts of Comfy Atmosphere built into cmproxy.dll (comfy\, GPL-3.0,
// aloofbit/comfyatmosphere). Included by cmproxy.cpp; comfy_bridge.cpp stands in for comfyatmos.cpp, whose own hooks
// are not built: it hands each part what comfyatmos.cpp's hooks handed it, in the same order.
//
// The parts taken (the owner, 2026-10-19): the sun shadows, the volumetric light, the lamps, the sun rays and the grass.
// Draft and decisions: the Comfy design notes.
#pragma once

#include <d3d9.h>

// A part of Comfy is drawing (as comfyatmos.cpp's g_inPass). Its calls go through the device object's table: for the
// time of a pass the proxy puts the device's own table back there (CmPassBegin / CmPassEnd), so they pass every hook.
extern bool g_cfPass;

void CfInit(const char* dir);                        // once, at load: settings from <dir>cmproxy.ini, log <dir>comfy.log
void CfReload();                                     // cmproxy.ini was changed
void CfPaused(bool paused);                          // the proxy's key for everything
void CfDevice(IDirect3DDevice9* d, void* const* real);   // a device to draw with: the device's own table (no hook)
void CfForget();                                     // a new device: everything made on the old one goes, unasked
void CfReset();                                      // before Reset
void CfAfterReset();                                 // after a Reset that worked

bool CfShadowsDrawn();                               // the sun shadows drew in the last frames (the game's blob goes)
int  CfStage();                                      // [comfy_bridge] stage: how much of Comfy is built in (see .cpp)

// The switches in the proxy's list (its keys): each one's ini key, and whether it is on now.
enum CfSwitch { CF_SHADOWS, CF_FIGURES_ONLY, CF_LIGHT, CF_RAYS, CF_LAMPS, CF_NIGHT, CF_GRASS, CF_SWITCHES };
bool CfIsOn(CfSwitch s);
void CfIniKey(CfSwitch s, const char** section, const char** key);   // where the proxy writes it (then CfReload)
bool CfSwitchValue(CfSwitch s, bool on);             // the value to write for on/off (figures only: world = 0)

// The WoWVanillaRemastered addon's controls (cm-369): a value set here wins over cmproxy.ini, also after the ini is read
// again, and the stage still leaves out what it leaves out. Switches are 0 or 1; strengths as in the ini; the night's
// darkness in percent. Since cm-370 (the owner, 2026-10-19: the rays, "more options for the foliage"): the
// rays at night ([comfy_night] strength, percent), how far from the sun or moon rays still show ([comfy_rays] maxAngle,
// degrees), the grass's wind and parting and the foliage's shade, in the units of Comfy's own controls (percent, tenths of
// a yard, yards, degrees).
enum CfKnob { CFK_SHADOWS, CFK_FIGURES_ONLY, CFK_SHADOW_STRENGTH, CFK_UNIT_STRENGTH, CFK_LIGHT, CFK_LIGHT_STRENGTH, CFK_RAYS,
              CFK_RAY_STRENGTH, CFK_LAMPS, CFK_LAMP_GLOW, CFK_NIGHT, CFK_NIGHT_DARKNESS, CFK_GRASS,
              CFK_NIGHT_RAYS, CFK_RAY_ANGLE,
              CFK_GRASS_WIND, CFK_GRASS_SPEED, CFK_GRASS_LEAN, CFK_GRASS_WAVE, CFK_GRASS_DIR, CFK_GRASS_PARTING, CFK_GRASS_RADIUS,
              CFK_TREE_SHADE, CFK_FOLIAGE_SIZE, CFK_FOLIAGE_EDGE, CFK_FOLIAGE_SELF, CFK_FOLIAGE_UNITS,
              // the lamps (the owner, 2026-10-19: "the settings for that are missing in the addon entirely"), percent as Comfy's controls
              CFK_LAMP_DISTANCE, CFK_LANTERN_LIGHT, CFK_TORCH_LIGHT, CFK_INDOOR_LAMPS, CFK_LAMPS_DAY,
              CFK_LAMP_WARM,      // [comfy_lamps] warm in percent: 0 each lamp's own colour, 100 every lamp warm
              CF_KNOBS };
float CfKnobIni(CfKnob k);                           // the value as cmproxy.ini gives it
void  CfKnobSet(CfKnob k, float value);

// The client's calls, before the proxy does anything with them (the values are the client's own).
void CfBeginScene(IDirect3DDevice9* d);
void CfRenderState(D3DRENDERSTATETYPE st, DWORD value);
void CfTransform(D3DTRANSFORMSTATETYPE st, const D3DMATRIX* m);
IDirect3DPixelShader9* CfPixelShader(IDirect3DDevice9* d, IDirect3DPixelShader9* s);   // the terrain's: maybe a copy
void CfVertexShader(IDirect3DVertexShader9* s);
void CfConstants(UINT reg, const float* v, UINT n);
void CfLight(DWORD index, const D3DLIGHT9* l);
void CfLightEnable(DWORD index, BOOL on);

// A client draw, before the proxy marks its kind in the stencil. True: leave it out (a stealthed unit's depth pass).
bool CfDrawNote(IDirect3DDevice9* d, bool indexed, D3DPRIMITIVETYPE prim, INT base, UINT minIndex, UINT verts, UINT start,
                UINT prims);
// The body mask's stencil bits for the draw at hand and the bits it writes (0, 0 when none): the proxy's kind goes into
// bits 0-1 beside them.
void CfBodyBits(DWORD* ref, DWORD* writeMask);
// Where the proxy would hand the draw on: true when Comfy drew it itself (the grass in the wind, a see-through model),
// its result in *hr.
bool CfDrawTake(IDirect3DDevice9* d, bool indexed, D3DPRIMITIVETYPE prim, INT base, UINT minIndex, UINT verts, UINT start,
                UINT prims, HRESULT* hr);
void CfDrawUP(IDirect3DDevice9* d, bool indexed, D3DPRIMITIVETYPE prim, UINT prims, UINT minIndex, UINT verts, const void* data,
              UINT stride);

void CfKeepSky(IDirect3DDevice9* d);                 // the sky is drawn and the proxy's clouds come next: the rays keep it

// The world is over (the proxy's AirMaybe), its target and depth still bound; depth = the world's depth as a readable
// INTZ copy (the proxy's RESZ), or null.
void CfWorldEnded(IDirect3DDevice9* d, IDirect3DTexture9* depth);
bool CfSunShadows(IDirect3DDevice9* d);              // the shade on the world: before the corners and the haze
void CfVolumePrepare(IDirect3DDevice9* d);           // the volumetric light's march (and the haze in shadow): before the haze
void CfAfterHaze(IDirect3DDevice9* d);               // the volumetric light, the lamps' glow, the rays: after the haze
void CfPresent(IDirect3DDevice9* d);                 // before the client's Present is handed on

// The proxy's haze as the medium of Comfy's volumetric light (comfy\volume.cpp; the Comfy design notes, 4). Filled by the proxy
// once a frame before the world's end, from the same numbers the haze pass draws with (cmproxy.cpp AirNumbers): the
// density at height z is layer * (layerFlag ? (z <= base ? 1 : e^-(z-base)*invHeight) : e^-(z-base)*invHeight)
// + thin * e^-(z-base)/600, as in air_haze.hlsli.
struct CfHaze
{
    int   on;                     // 1: the haze draws and is the medium; 0: Comfy's own light alone
    float layer, invHeight, base, layerFlag, thin;   // c69.x, c69.y, c69.z (world height), c70.w, c74.x
    float camZ;                   // the camera's height (world)
    float zoneStart, zoneInvStretch, zoneMost;       // c105.xyz: the zone's fog in rain, by view depth
    float viewFwd[3];             // the view's axis in the world (view depth = distance * dot(direction, this))
    float through;                // how much of the sun the clouds let through in rain: 1 clear, 0 closed
};
extern CfHaze g_cfHaze;
IDirect3DTexture9* CfHazeShadow();                   // this frame's U at full size for air_ps (s9, c106), or null

// From the proxy (cmproxy.cpp), for the parts.
float CmRainNow();                                   // how hard it rains, 0..1, as the haze follows it
void  CmPassBegin(IDirect3DDevice9* d);              // the device's own table in the device object: no hook sees a call
void  CmPassEnd(IDirect3DDevice9* d);                // the proxy's table back
// The proxy's frame timing ([log] perf, cmproxy.cpp "What a frame costs"): whether it runs, the time inside a buffer's
// Lock (time stamp counter ticks), and the span of the seven shadow maps (shadow.cpp's bench sections).
bool  CmPerfOn();
void  CmPerfLock(unsigned long long ticks, void* caller);   // caller: the return address of the Lock (who locked)
void  CmPerfNow(void* caller);                              // Comfy's clock was read (Now), from there
void  CmPerfMapsBegin(IDirect3DDevice9* d);
void  CmPerfMapsEnd(IDirect3DDevice9* d);
