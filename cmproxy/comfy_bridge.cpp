// comfy_bridge.cpp: the parts of Comfy Atmosphere built into cmproxy.dll, driven from the proxy's hooks.
//
// Comfy Atmosphere (aloofbit/comfyatmosphere, GPL-3.0; the files in comfy\ are its src\ at 3d8ac3b) hooks the device by
// itself and steers its parts from those hooks (comfyatmos.cpp). In cmproxy.dll the proxy owns the hooks: this file
// stands in for comfyatmos.cpp and hands each part what comfyatmos.cpp's hooks handed it, in the same order, with the
// parts that were not ordered left out (the owner, 2026-10-19: the sun shadows, the volumetric light, the lamps, the sun
// rays and the grass; not the water, the clouds, Comfy's own fog, the colour, the time of day, the lighthouses).
//
// What the proxy keeps for itself: the depth buffer (the parts read the proxy's readable copy, not a stand-in of
// Comfy's own), the stencil's bits 0-1 (the kinds of light; the body mask takes bits 2-7), where the world ends (the
// proxy's AirMaybe), the fog. The parts' settings are in cmproxy.ini, in sections of their own ([comfy_shadow], ...).
// [comfy_bridge] stage = how much is built in, for testing it a step at a time: 0 nothing, 1 the sun shadows,
// 2 + the volumetric light, 3 + the sun rays, 4 + the lamps, 5 + the grass.

#define CINTERFACE
#define WIN32_LEAN_AND_MEAN

#include <windows.h>
#include <d3d9.h>
#include <intrin.h>

#include "comfy_bridge.h"

#include "beacon.h"
#include "bench.h"
#include "bodymask.h"
#include "client.h"
#include "common.h"
#include "config.h"
#include "cover.h"
#include "depth.h"
#include "grass.h"
#include "lampglow.h"
#include "lamps.h"
#include "lights.h"
#include "mapterrain.h"
#include "rays.h"
#include "shadercache.h"
#include "shadow.h"
#include "sun.h"
#include "sunshadows.h"
#include "terrainshade.h"
#include "volume.h"
#include "water.h"

#include <cmath>
#include <cstdarg>
#include <cstdio>
#include <cstring>

bool g_cfPass = false;
CfHaze g_cfHaze = { 0, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, 0.0f, { 0.0f, 0.0f, 1.0f }, 1.0f };

namespace
{
    wchar_t g_iniW[MAX_PATH] = {};
    wchar_t g_logW[MAX_PATH] = {};
    wchar_t g_cacheW[MAX_PATH] = {};
    CRITICAL_SECTION g_logLock;
    bool g_logReady = false;
    bool g_inited = false;

    int  g_stage  = 5;          // [comfy_bridge] stage
    bool g_paused = false;      // the proxy's key for everything
    bool g_light  = true;       // [comfy_bridge] light: the volumetric light drawn (its shadow map stays for the shadows)
    bool g_night  = true;       // [comfy_bridge] night: Comfy's darker nights (the owner, 2026-10-19: "yes, with a switch")

    inline float D2F(DWORD d) { float f; memcpy(&f, &d, 4); return f; }
    inline DWORD F2D(float f) { DWORD d; memcpy(&d, &f, 4); return d; }

    // The device's own calls, past every hook (the proxy's table holds its hooks): the grass and the see-through draws
    // are drawn through them.
    using DrawPrimFn    = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DPRIMITIVETYPE, UINT, UINT);
    using DrawIdxPrimFn = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, D3DPRIMITIVETYPE, INT, UINT, UINT, UINT, UINT);
    using SetVSFn       = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, IDirect3DVertexShader9*);
    using SetVSConstFn  = HRESULT(STDMETHODCALLTYPE*)(IDirect3DDevice9*, UINT, const float*, UINT);
    DrawPrimFn    g_realDrawPrim    = nullptr;
    DrawIdxPrimFn g_realDrawIdxPrim = nullptr;

    // The client's fog as it set it (comfyatmos.cpp's mirror): for the parts that fade with it.
    DWORD g_fogStart = F2D(0.0f), g_fogEnd = F2D(1.0f), g_fogColor = 0;
    DWORD g_worldFogStart = 0, g_worldFogEnd = 0, g_worldFogColor = 0;
    bool  g_haveWorldFog = false, g_haveWorldFogColor = false;

    // The frame as comfyatmos.cpp followed it.
    IDirect3DVertexShader9* g_vshader = nullptr;
    D3DMATRIX g_world = {}, g_viewAll = {}, g_projAll = {};
    unsigned  g_frameDraws = 0;
    bool      g_skyPhase = true;        // until the frame's first depth-writing draw (IsCloudDraw)
    bool      g_skyKept = false;        // the rays have this frame's sky without clouds
    bool      g_lastPersp = false;
    bool      g_worldEnded = false;
    bool      g_volumePending = false;  // the world is over and the map made: the passes may draw
    bool      g_ownFaded = false;       // the camera within [depth] seeThroughNear of your character
    IDirect3DTexture9* g_worldDepth = nullptr;   // the proxy's readable copy of the world's depth, this frame
    unsigned  g_seeThroughDraws = 0, g_depthOnlySkipped = 0;
    int       g_shadowsDrawnFrames = 3;         // frames since the sun shadows last drew (CfShadowsDrawn); 3 = not lately

    IDirect3DSurface9* BackBuffer(IDirect3DDevice9* dev)
    {
        IDirect3DSurface9* bb = nullptr;
        if (FAILED(dev->lpVtbl->GetBackBuffer(dev, 0, 0, D3DBACKBUFFER_TYPE_MONO, &bb)))
            return nullptr;
        return bb;
    }

    // As comfyatmos.cpp: the portrait's draws (a viewport under half the back buffer each way) are not the world.
    bool SmallViewport(IDirect3DDevice9* dev)
    {
        D3DVIEWPORT9 vp = {};
        IDirect3DSurface9* bb = nullptr;
        if (FAILED(dev->lpVtbl->GetViewport(dev, &vp)) || !(bb = BackBuffer(dev)))
            return false;
        D3DSURFACE_DESC b = {};
        bb->lpVtbl->GetDesc(bb, &b);
        bb->lpVtbl->Release(bb);
        return vp.Width * 2 < b.Width || vp.Height * 2 < b.Height;
    }

    UINT VertsForPrims(D3DPRIMITIVETYPE prim, UINT n)
    {
        switch (prim)
        {
        case D3DPT_POINTLIST:     return n;
        case D3DPT_LINELIST:      return n * 2;
        case D3DPT_LINESTRIP:     return n + 1;
        case D3DPT_TRIANGLELIST:  return n * 3;
        case D3DPT_TRIANGLESTRIP:
        case D3DPT_TRIANGLEFAN:   return n + 2;
        default:                  return 0;
        }
    }

    bool Active() { return g_inited && !g_paused && g_stage > 0 && g_cfg.master; }

    // A part draws: the device object holds the device's own table meanwhile (CmPassBegin), so none of the proxy's hooks
    // sees the part's calls, and the proxy's mirror of the device's state stays the client's. Each part puts back what it
    // changed (its state block), as it did under comfyatmos.cpp.
    int g_passDepth = 0;
    struct Pass
    {
        IDirect3DDevice9* dev;
        explicit Pass(IDirect3DDevice9* d) : dev(d)
        {
            if (g_passDepth++ == 0)
            {
                g_cfPass = true;
                CmPassBegin(dev);
            }
        }
        ~Pass()
        {
            if (--g_passDepth == 0)
            {
                CmPassEnd(dev);
                g_cfPass = false;
            }
        }
        Pass(const Pass&) = delete;
        Pass& operator=(const Pass&) = delete;
    };

    // The addon's controls (CfKnobSet, cm-369): laid over the settings as cmproxy.ini gave them, at every reading of it.
    Settings g_loaded;                  // g_cfg as LoadSettings left it
    bool  g_iniLight = true, g_iniNight = true;
    int   g_probeEvery = 0;   // [comfy_bridge] probeEvery, seconds
    float g_knob[CF_KNOBS] = {};
    bool  g_knobSet[CF_KNOBS] = {};

    float Clamp01x(float v, float hi) { return v < 0.0f ? 0.0f : v > hi ? hi : v; }

    void ReadBridgeIni()
    {
        g_stage = static_cast<int>(GetPrivateProfileIntW(L"comfy_bridge", L"stage", 5, g_iniW));
        g_iniLight = GetPrivateProfileIntW(L"comfy_bridge", L"light", 1, g_iniW) != 0;
        g_iniNight = GetPrivateProfileIntW(L"comfy_bridge", L"night", 1, g_iniW) != 0;
        // [comfy_bridge] probe: a new value logs the lamps' next frame, each light with its colour and the objects
        // round the player (lampglow.cpp's probe, which Comfy runs on F12): for a test run, which presses no keys
        // (2026-10-19, the owner: green lamps in Silverpine Forest).
        static int lastProbe = -1;
        const int probe = static_cast<int>(GetPrivateProfileIntW(L"comfy_bridge", L"probe", 0, g_iniW));
        if (lastProbe >= 0 && probe != lastProbe)
        {
            LampGlowProbe();
            Log("comfy: probe %d - the lamps' next frame is logged", probe);
        }
        lastProbe = probe;
        // [comfy_bridge] probeEvery = seconds (2026-10-27, research): the same log every so often, for a test run that
        // changes no ini mid-way (the Hallow's End candles); 0 = off
        g_probeEvery = static_cast<int>(GetPrivateProfileIntW(L"comfy_bridge", L"probeEvery", 0, g_iniW));
    }

    void ApplyKnobs()
    {
        g_light = g_iniLight;
        g_night = g_iniNight;
        for (int k = 0; k < CF_KNOBS; ++k)
        {
            if (!g_knobSet[k])
                continue;
            const float v = g_knob[k];
            switch (k)
            {
            case CFK_SHADOWS:         g_cfg.sunShadows.enabled = v != 0.0f; break;
            case CFK_FIGURES_ONLY:    g_cfg.sunShadows.world = v == 0.0f; break;
            case CFK_SHADOW_STRENGTH: g_cfg.sunShadows.strength = Clamp01x(v, 100.0f); break;
            case CFK_UNIT_STRENGTH:   g_cfg.sunShadows.unitStrength = Clamp01x(v, 100.0f); break;
            case CFK_LIGHT:           g_light = v != 0.0f; break;
            case CFK_LIGHT_STRENGTH:  g_cfg.volume.strength = Clamp01x(v, 100.0f); break;
            case CFK_RAYS:            g_cfg.rays.enabled = v != 0.0f; break;
            case CFK_RAY_STRENGTH:    g_cfg.rays.strength = Clamp01x(v, 100.0f); break;
            case CFK_LAMPS:           g_cfg.lamps.enabled = v != 0.0f; break;
            case CFK_LAMP_GLOW:       g_cfg.lamps.strength = Clamp01x(v, 100.0f); break;
            case CFK_NIGHT:           g_night = v != 0.0f; break;
            case CFK_NIGHT_DARKNESS:  g_cfg.night.darkness = Clamp01x(v, 90.0f) * 0.01f; break;
            case CFK_GRASS:           g_cfg.grass.enabled = v != 0.0f; break;
            // cm-370; the clamps are those of Comfy's own controls (cvars.cpp Apply)
            case CFK_NIGHT_RAYS:      g_cfg.night.strength = Clamp01x(v, 100.0f); break;
            case CFK_RAY_ANGLE:       g_cfg.rays.maxAngle = v < 45.0f ? 45.0f : v > 180.0f ? 180.0f : v; break;
            case CFK_GRASS_WIND:      g_cfg.grass.scale = Clamp01x(v * 0.01f, 5.0f); break;
            case CFK_GRASS_SPEED:     g_cfg.grass.speed = Clamp01x(v * 0.1f, 20.0f); break;
            case CFK_GRASS_LEAN:      g_cfg.grass.lean = Clamp01x(v * 0.01f, 2.0f); break;
            case CFK_GRASS_WAVE:      g_cfg.grass.wavelength = v < 0.5f ? 0.5f : v > 200.0f ? 200.0f : v; break;
            case CFK_GRASS_DIR:       g_cfg.grass.directionDeg = Clamp01x(v, 360.0f); break;
            case CFK_GRASS_PARTING:   g_cfg.grass.forceCenter = Clamp01x(v * 0.01f, 3.0f); break;
            case CFK_GRASS_RADIUS:    g_cfg.grass.radius = v * 0.1f < 0.1f ? 0.1f : Clamp01x(v * 0.1f, 20.0f); break;
            case CFK_TREE_SHADE:      g_cfg.sunShadows.leafShade = Clamp01x(v * 0.01f, 1.0f); break;
            case CFK_FOLIAGE_SIZE:    g_cfg.sunShadows.foliageRadius = Clamp01x(v * 0.1f, 10.0f); break;
            case CFK_FOLIAGE_EDGE:    g_cfg.sunShadows.foliageEdge = Clamp01x(v * 0.01f, 0.5f); break;
            case CFK_FOLIAGE_SELF:    g_cfg.sunShadows.foliageSlack = Clamp01x(v * 0.1f, 10.0f); break;
            case CFK_FOLIAGE_UNITS:   g_cfg.sunShadows.foliageUnits = Clamp01x(v * 0.01f, 1.0f); break;
            case CFK_LAMP_DISTANCE:   g_cfg.lamps.fogReach = v * 0.01f < 0.5f ? 0.5f : Clamp01x(v * 0.01f, 4.0f); break;
            case CFK_LANTERN_LIGHT:   g_cfg.lamps.lanternLight = Clamp01x(v * 0.01f, 2.0f); break;
            case CFK_TORCH_LIGHT:     g_cfg.lamps.torchLight = Clamp01x(v * 0.01f, 2.0f); break;
            case CFK_INDOOR_LAMPS:    g_cfg.lamps.indoors = Clamp01x(v * 0.01f, 1.0f); break;
            case CFK_LAMPS_DAY:       g_cfg.lamps.day = Clamp01x(v, 100.0f); break;
            case CFK_LAMP_WARM:       g_cfg.lamps.warm = Clamp01x(v * 0.01f, 1.0f); break;
            }
        }
    }

    // The parts not built in are switched off whatever cmproxy.ini says, and the stage leaves out what comes later.
    void ApplyForced()
    {
        if (!g_night)
            g_cfg.night.darkness = g_cfg.night.tint = 0.0f;
        g_cfg.fog.enabled = false;          // the medium is the proxy's haze (the Comfy design notes, 4)
        g_cfg.water.enabled = false;
        g_cfg.sky.clouds = false;
        g_cfg.sky.gameClouds = true;
        g_cfg.colour.enabled = false;
        g_cfg.time.enabled = false;
        g_cfg.lighthouse.enabled = false;
        g_cfg.depth.enabled = true;         // the proxy's copy; the parts ask for this switch
        g_cfg.hook = false;
        if (g_stage < 1)
            g_cfg.shadow.enabled = g_cfg.sunShadows.enabled = false;
        if (g_stage < 3)
            g_cfg.rays.enabled = false;
        if (g_stage < 4)
        {
            g_cfg.lamps.enabled = false;
            g_cfg.night.darkness = 0.0f;
            g_cfg.night.tint = 0.0f;
        }
        if (g_stage < 5)
            g_cfg.grass.enabled = false;
    }

    // g_cfg from the ini as read, the controls over it, then what is forced.
    void Derive()
    {
        g_cfg = g_loaded;
        ApplyKnobs();
        ApplyForced();
    }

    // ---- the parts' hooks into the device: the buffers' Lock (DXVK's buffers share one table) ----
    using LockVBFn = HRESULT(STDMETHODCALLTYPE*)(IDirect3DVertexBuffer9*, UINT, UINT, void**, DWORD);
    using LockIBFn = HRESULT(STDMETHODCALLTYPE*)(IDirect3DIndexBuffer9*, UINT, UINT, void**, DWORD);
    LockVBFn g_oLockVB = nullptr;
    LockIBFn g_oLockIB = nullptr;

    bool HookSlot(void** slot, void* hook, void** origOut)
    {
        if (*slot == hook)
            return true;
        DWORD prot = 0;
        if (!VirtualProtect(slot, sizeof(void*), PAGE_READWRITE, &prot))
            return false;
        void* cur = *slot;
        while (cur != hook)
        {
            *origOut = cur;
            void* prev = InterlockedCompareExchangePointer(slot, hook, cur);
            if (prev == cur)
                break;
            cur = prev;
        }
        VirtualProtect(slot, sizeof(void*), prot, &prot);
        return true;
    }

    HRESULT STDMETHODCALLTYPE hkLockVB(IDirect3DVertexBuffer9* self, UINT offset, UINT size, void** data, DWORD flags)
    {
        if (!(flags & D3DLOCK_READONLY))
            ShadowNoteBufferWrite(self, offset, size);
        if (!CmPerfOn())
            return g_oLockVB(self, offset, size, data, flags);
        const unsigned long long t = __rdtsc();     // the proxy's frame timing: DXVK's waits sit in here
        const HRESULT hr = g_oLockVB(self, offset, size, data, flags);
        CmPerfLock(__rdtsc() - t, _ReturnAddress());
        return hr;
    }

    HRESULT STDMETHODCALLTYPE hkLockIB(IDirect3DIndexBuffer9* self, UINT offset, UINT size, void** data, DWORD flags)
    {
        if (!(flags & D3DLOCK_READONLY))
            ShadowNoteBufferWrite(self, offset, size);
        if (!CmPerfOn())
            return g_oLockIB(self, offset, size, data, flags);
        const unsigned long long t = __rdtsc();
        const HRESULT hr = g_oLockIB(self, offset, size, data, flags);
        CmPerfLock(__rdtsc() - t, _ReturnAddress());
        return hr;
    }

    void PatchBufferVtables(IDirect3DDevice9* dev)
    {
        if (g_oLockVB && g_oLockIB)
            return;
        Pass pass(dev);
        IDirect3DVertexBuffer9* vb = nullptr;
        if (SUCCEEDED(dev->lpVtbl->CreateVertexBuffer(dev, 64, 0, 0, D3DPOOL_DEFAULT, &vb, nullptr)) && vb)
        {
            auto* v = const_cast<IDirect3DVertexBuffer9Vtbl*>(vb->lpVtbl);
            HookSlot(reinterpret_cast<void**>(&v->Lock), reinterpret_cast<void*>(&hkLockVB), reinterpret_cast<void**>(&g_oLockVB));
            vb->lpVtbl->Release(vb);
        }
        IDirect3DIndexBuffer9* ib = nullptr;
        if (SUCCEEDED(dev->lpVtbl->CreateIndexBuffer(dev, 64, 0, D3DFMT_INDEX16, D3DPOOL_DEFAULT, &ib, nullptr)) && ib)
        {
            auto* v = const_cast<IDirect3DIndexBuffer9Vtbl*>(ib->lpVtbl);
            HookSlot(reinterpret_cast<void**>(&v->Lock), reinterpret_cast<void*>(&hkLockIB), reinterpret_cast<void**>(&g_oLockIB));
            ib->lpVtbl->Release(ib);
        }
        Log("bridge: buffer locks %s (vertex orig=%p, index orig=%p)", g_oLockVB && g_oLockIB ? "hooked" : "HOOK FAILED",
            g_oLockVB, g_oLockIB);
    }

    // ---- the see-through rules (comfyatmos.cpp): a stealthed unit's two passes ----
    // Without Comfy's scratch depth (the proxy owns the depth buffer) the fallback comfyatmos.cpp takes when it has
    // none: the depth pass is left out, the colour pass draws without depth writes.
    bool IsSeeThroughModel(IDirect3DDevice9* dev)
    {
        if (!g_cfg.depth.seeThrough || !g_vshader || g_skyPhase || g_worldEnded || !VolumeActive())
            return false;
        DWORD zwrite = 0, blend = 0, src = 0, dst = 0;
        dev->lpVtbl->GetRenderState(dev, D3DRS_ZWRITEENABLE, &zwrite);
        if (!zwrite)
            return false;
        dev->lpVtbl->GetRenderState(dev, D3DRS_ALPHABLENDENABLE, &blend);
        if (!blend)
            return false;
        dev->lpVtbl->GetRenderState(dev, D3DRS_SRCBLEND, &src);
        dev->lpVtbl->GetRenderState(dev, D3DRS_DESTBLEND, &dst);
        return src == D3DBLEND_SRCALPHA && dst == D3DBLEND_INVSRCALPHA && ShadowIsStealthedUnitDraw(dev);
    }

    bool IsDepthOnlyModel(IDirect3DDevice9* dev)
    {
        if (!g_cfg.depth.seeThrough || !g_vshader || g_skyPhase || g_worldEnded || !VolumeActive())
            return false;
        DWORD cw = 0xF, zwrite = 0;
        dev->lpVtbl->GetRenderState(dev, D3DRS_COLORWRITEENABLE, &cw);
        if (cw != 0)
            return false;
        dev->lpVtbl->GetRenderState(dev, D3DRS_ZWRITEENABLE, &zwrite);
        return zwrite != 0 && ShadowIsStealthedUnitDraw(dev);
    }

    // The game's cloud layer, by elimination (comfyatmos.cpp's IsCloudDraw): still in the sky phase, blended, textured,
    // a strip of more than 8 vertices. The sky phase ends at the first depth-writing draw (or the 48th).
    bool IsCloudDraw(IDirect3DDevice9* dev, D3DPRIMITIVETYPE prim, UINT nv)
    {
        if (!g_skyPhase || SmallViewport(dev))
            return false;
        DWORD zwrite = 1;
        dev->lpVtbl->GetRenderState(dev, D3DRS_ZWRITEENABLE, &zwrite);
        if (zwrite || g_frameDraws >= 48)
        {
            g_skyPhase = false;
            return false;
        }
        if (prim != D3DPT_TRIANGLESTRIP || nv <= 8)
            return false;
        DWORD blend = 0;
        dev->lpVtbl->GetRenderState(dev, D3DRS_ALPHABLENDENABLE, &blend);
        if (!blend)
            return false;
        IDirect3DBaseTexture9* tex = nullptr;
        dev->lpVtbl->GetTexture(dev, 0, &tex);
        if (!tex)
            return false;
        tex->lpVtbl->Release(tex);
        return true;
    }

    void NoteLampDraw(IDirect3DDevice9* dev, bool indexed, UINT first, UINT nv, const void* up, UINT upStride)
    {
        if (!LampsWanted() || g_skyPhase || g_worldEnded || !g_lastPersp)
            return;
        LampDraw d = { indexed, first, nv, up, upStride, &g_world, g_vshader, g_fogColor };
        LampsDraw(dev, d);
    }

    void CountDraw(IDirect3DDevice9* dev)
    {
        if (!g_skyPhase || !SmallViewport(dev))
            g_frameDraws++;
    }

    // The passes run with the whole target as their viewport (comfyatmos.cpp's FireRays: with the chat hidden the
    // client's last viewport was the portrait's box).
    struct FullViewport
    {
        IDirect3DDevice9* dev;
        D3DVIEWPORT9 old = {};
        bool have = false;
        explicit FullViewport(IDirect3DDevice9* d) : dev(d)
        {
            have = SUCCEEDED(dev->lpVtbl->GetViewport(dev, &old));
            IDirect3DSurface9* rt = nullptr;
            dev->lpVtbl->GetRenderTarget(dev, 0, &rt);
            if (rt)
            {
                D3DSURFACE_DESC rd = {};
                rt->lpVtbl->GetDesc(rt, &rd);
                const D3DVIEWPORT9 full = { 0, 0, rd.Width, rd.Height, 0.0f, 1.0f };
                dev->lpVtbl->SetViewport(dev, &full);
                rt->lpVtbl->Release(rt);
            }
        }
        ~FullViewport()
        {
            if (have)
                dev->lpVtbl->SetViewport(dev, &old);
        }
    };

    void ReleaseAll(bool newDevice)
    {
        ShadowReset();
        VolumeReset();
        RaysReset();
        CoverReset();
        LampsReset();
        LampGlowReset();
        SunShadowsReset();
        BodyMaskReset();
        TerrainShadeReset();
        GrassReset();
        if (newDevice)
            MapTerrainRelease();
        g_vshader = nullptr;
        g_worldEnded = false;
        g_volumePending = false;
        g_worldDepth = nullptr;
    }

    void ClearFog()
    {
        g_fogStart = F2D(0.0f); g_fogEnd = F2D(1.0f); g_fogColor = 0;
        g_haveWorldFog = g_haveWorldFogColor = false;
    }

    PFN_D3DCompile g_realCompile = nullptr;
    HRESULT WINAPI CachedCompile(LPCVOID src, SIZE_T size, LPCSTR name, const void* defines, void* include, LPCSTR entry,
                                 LPCSTR target, UINT f1, UINT f2, OgBlob** code, OgBlob** errs)
    {
        return ShaderCacheCompile(g_realCompile, src, size, name, defines, include, entry, target, f1, f2, code, errs);
    }
}

// ---- what the parts expect of comfyatmos.cpp (common.h, sunshadows.h, lampglow.h, depth.h) ----

void Log(const char* fmt, ...)
{
    if (!g_logReady || !g_cfg.logEnabled)
        return;
    EnterCriticalSection(&g_logLock);
    FILE* f = nullptr;
    if (_wfopen_s(&f, g_logW, L"a") == 0 && f)
    {
        va_list ap;
        va_start(ap, fmt);
        vfprintf(f, fmt, ap);
        va_end(ap);
        fputc('\n', f);
        fclose(f);
    }
    LeaveCriticalSection(&g_logLock);
}

double Now()
{
    static double inv = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return 1.0 / static_cast<double>(f.QuadPart);
    }();
    if (CmPerfOn())
        CmPerfNow(_ReturnAddress());   // the proxy's frame timing: who asks the clock how often (research, 2026-10-19)
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return static_cast<double>(t.QuadPart) * inv;
}

FARPROC CompilerProc(const char* name)
{
    static HMODULE comp = [] {
        HMODULE m = GetModuleHandleA("d3dcompiler_47.dll");
        return m ? m : LoadLibraryA("d3dcompiler_47.dll");
    }();
    FARPROC p = comp ? GetProcAddress(comp, name) : nullptr;
    if (p && strcmp(name, "D3DCompile") == 0)
    {
        g_realCompile = reinterpret_cast<PFN_D3DCompile>(p);
        return reinterpret_cast<FARPROC>(&CachedCompile);
    }
    return p;
}

bool WorldFog(float& start, float& end)
{
    if (!g_haveWorldFog)
        return false;
    start = D2F(g_worldFogStart);
    end = D2F(g_worldFogEnd);
    return end > start;
}

bool WorldFogColor(DWORD& color)
{
    if (!g_haveWorldFogColor)
        return false;
    color = g_worldFogColor;
    return true;
}

IDirect3DTexture9* DepthWorldTexture()
{
    return g_worldDepth;
}

// ---- the parts not built in, as they answer when they are off ----

bool WaterWanted() { return false; }
IDirect3DTexture9* WaterUnderDepth() { return nullptr; }
float WaterBedFade() { return 0.0f; }
bool WaterShipNear(const float*) { return false; }
float WaterRainAmount() { return CmRainNow(); }
bool SkyGlowColour(float rgb[3])
{
    // water.cpp's: the glow just over the horizon, bands 5 and 6 of the light tables averaged
    float a[3], b[3];
    if (!LightsBand(5, a) || !LightsBand(6, b))
        return false;
    for (int i = 0; i < 3; ++i)
        rgb[i] = (a[i] + b[i]) * 0.5f;
    return true;
}
int BeaconLamps(float (*)[3], int, float*) { return 0; }
void BeaconShaderList() {}
void GradeShaderList() {}
void CloudsShaderList() {}
void WaterShaderList() {}
bool BenchTiming() { return false; }
void BenchProfAdd(BenchProf, unsigned long long) {}
// The seven shadow maps (shadow.cpp) as one part of the proxy's frame timing ([log] perf); Comfy's own bench is not built.
void BenchSectionBegin(IDirect3DDevice9* d, BenchSection s)
{
    if (s >= kBenchMapFar && s <= kBenchMapTerrain && CmPerfOn())
        CmPerfMapsBegin(d);
}
void BenchSectionEnd(IDirect3DDevice9* d, BenchSection s, bool)
{
    if (s >= kBenchMapFar && s <= kBenchMapTerrain && CmPerfOn())
        CmPerfMapsEnd(d);
}

// ---- the proxy's side ----

void CfInit(const char* dir)
{
    if (g_inited)
        return;
    InitializeCriticalSection(&g_logLock);
    wchar_t dirW[MAX_PATH] = {};
    MultiByteToWideChar(CP_ACP, 0, dir, -1, dirW, MAX_PATH);
    _snwprintf_s(g_iniW, _TRUNCATE, L"%scmproxy.ini", dirW);
    _snwprintf_s(g_logW, _TRUNCATE, L"%scomfy.log", dirW);
    _snwprintf_s(g_cacheW, _TRUNCATE, L"%scomfy_shaders", dirW);
    if (FILE* f = nullptr; _wfopen_s(&f, g_logW, L"w") == 0 && f)
        fclose(f);
    g_logReady = true;
    LoadSettings(g_iniW);
    g_loaded = g_cfg;
    ReadBridgeIni();
    Derive();
    g_inited = true;
    Log("comfy: Comfy Atmosphere 3d8ac3b (GPL-3.0) in cmproxy.dll, stage %d (1 sun shadows, 2 volumetric light, 3 rays, "
        "4 lamps, 5 grass); volume %d, shadow %d, sun shadows %d, rays %d, lamps %d, grass %d",
        g_stage, g_cfg.volume.enabled, g_cfg.shadow.enabled, g_cfg.sunShadows.enabled, g_cfg.rays.enabled,
        g_cfg.lamps.enabled, g_cfg.grass.enabled);
    CreateDirectoryW(g_cacheW, nullptr);
    ShaderCacheStart(g_cacheW);
}

void CfReload()
{
    if (!g_inited)
        return;
    LoadSettings(g_iniW);
    g_loaded = g_cfg;
    ReadBridgeIni();
    Derive();
    RaysReload();
    Log("comfy: settings read again - stage %d", g_stage);
}

float CfKnobIni(CfKnob k)
{
    const Settings& s = g_loaded;
    switch (k)
    {
    case CFK_SHADOWS:         return s.sunShadows.enabled ? 1.0f : 0.0f;
    case CFK_FIGURES_ONLY:    return s.sunShadows.world ? 0.0f : 1.0f;
    case CFK_SHADOW_STRENGTH: return s.sunShadows.strength;
    case CFK_UNIT_STRENGTH:   return s.sunShadows.unitStrength;
    case CFK_LIGHT:           return g_iniLight ? 1.0f : 0.0f;
    case CFK_LIGHT_STRENGTH:  return s.volume.strength;
    case CFK_RAYS:            return s.rays.enabled ? 1.0f : 0.0f;
    case CFK_RAY_STRENGTH:    return s.rays.strength;
    case CFK_LAMPS:           return s.lamps.enabled ? 1.0f : 0.0f;
    case CFK_LAMP_GLOW:       return s.lamps.strength;
    case CFK_NIGHT:           return g_iniNight ? 1.0f : 0.0f;
    case CFK_NIGHT_DARKNESS:  return s.night.darkness * 100.0f;
    case CFK_GRASS:           return s.grass.enabled ? 1.0f : 0.0f;
    case CFK_NIGHT_RAYS:      return s.night.strength;
    case CFK_RAY_ANGLE:       return s.rays.maxAngle;
    case CFK_GRASS_WIND:      return s.grass.scale * 100.0f;
    case CFK_GRASS_SPEED:     return s.grass.speed * 10.0f;
    case CFK_GRASS_LEAN:      return s.grass.lean * 100.0f;
    case CFK_GRASS_WAVE:      return s.grass.wavelength;
    case CFK_GRASS_DIR:       return fmodf(fmodf(s.grass.directionDeg, 360.0f) + 360.0f, 360.0f);
    case CFK_GRASS_PARTING:   return s.grass.forceCenter * 100.0f;
    case CFK_GRASS_RADIUS:    return s.grass.radius * 10.0f;
    case CFK_TREE_SHADE:      return s.sunShadows.leafShade * 100.0f;
    case CFK_FOLIAGE_SIZE:    return s.sunShadows.foliageRadius * 10.0f;
    case CFK_FOLIAGE_EDGE:    return s.sunShadows.foliageEdge * 100.0f;
    case CFK_FOLIAGE_SELF:    return s.sunShadows.foliageSlack * 10.0f;
    case CFK_FOLIAGE_UNITS:   return s.sunShadows.foliageUnits * 100.0f;
    case CFK_LAMP_DISTANCE:   return s.lamps.fogReach * 100.0f;
    case CFK_LANTERN_LIGHT:   return s.lamps.lanternLight * 100.0f;
    case CFK_TORCH_LIGHT:     return s.lamps.torchLight * 100.0f;
    case CFK_INDOOR_LAMPS:    return s.lamps.indoors * 100.0f;
    case CFK_LAMPS_DAY:       return s.lamps.day;
    case CFK_LAMP_WARM:       return s.lamps.warm * 100.0f;
    default:                  return 0.0f;
    }
}

void CfKnobSet(CfKnob k, float value)
{
    if (k < 0 || k >= CF_KNOBS)
        return;
    g_knob[k] = value;
    g_knobSet[k] = true;
    if (g_inited)
        Derive();
}

void CfPaused(bool paused) { g_paused = paused; }
int CfStage() { return g_inited ? g_stage : 0; }
bool CfShadowsDrawn() { return Active() && g_shadowsDrawnFrames < 3; }

bool CfIsOn(CfSwitch s)
{
    if (!g_inited)
        return false;
    switch (s)
    {
    case CF_SHADOWS:      return g_cfg.sunShadows.enabled;
    case CF_FIGURES_ONLY: return !g_cfg.sunShadows.world;
    case CF_LIGHT:        return g_light && g_stage >= 2;
    case CF_RAYS:         return g_cfg.rays.enabled;
    case CF_LAMPS:        return g_cfg.lamps.enabled;
    case CF_NIGHT:        return g_night && g_stage >= 4;
    case CF_GRASS:        return g_cfg.grass.enabled;
    default:              return false;
    }
}

void CfIniKey(CfSwitch s, const char** section, const char** key)
{
    static const char* const SEC[CF_SWITCHES] = { "comfy_sunshadows", "comfy_sunshadows", "comfy_bridge", "comfy_rays",
                                                   "comfy_lamps", "comfy_bridge", "comfy_grass" };
    static const char* const KEY[CF_SWITCHES] = { "enabled", "world", "light", "enabled", "enabled", "night", "enabled" };
    *section = s < CF_SWITCHES ? SEC[s] : "";
    *key = s < CF_SWITCHES ? KEY[s] : "";
}

bool CfSwitchValue(CfSwitch s, bool on) { return s == CF_FIGURES_ONLY ? !on : on; }

void CfDevice(IDirect3DDevice9* d, void* const* real)
{
    if (!g_inited || !d || !real)
        return;
    const auto* v = reinterpret_cast<const IDirect3DDevice9Vtbl*>(real);
    g_realDrawPrim    = v->DrawPrimitive;
    g_realDrawIdxPrim = v->DrawIndexedPrimitive;
    GrassAttach({ v->DrawPrimitive, v->DrawIndexedPrimitive, v->SetVertexShader, v->SetVertexShaderConstantF });
    PatchBufferVtables(d);
}

void CfForget()
{
    if (!g_inited)
        return;
    ReleaseAll(true);
    ClearFog();
}

void CfReset()
{
    if (!g_inited)
        return;
    ReleaseAll(false);
}

void CfAfterReset()
{
    if (!g_inited)
        return;
    ClearFog();
    Log("comfy: device reset, the fog mirror cleared");
}

void CfBeginScene(IDirect3DDevice9* d)
{
    if (!Active())
        return;
    float cam[3], pl[3];
    bool onShip = false;
    const float dist = ClientCamera(cam) && ClientPlayer(pl, &onShip) && !onShip
        ? sqrtf((cam[0] - pl[0]) * (cam[0] - pl[0]) + (cam[1] - pl[1]) * (cam[1] - pl[1]) + (cam[2] - pl[2]) * (cam[2] - pl[2]))
        : 1e9f;
    bool mounted = false;
    const bool onMount = ClientPlayerMounted(mounted) && mounted;
    g_ownFaded = dist < (onMount ? g_cfg.depth.seeThroughNearMounted : g_cfg.depth.seeThroughNear);
    if (!g_worldEnded)
    {
        ShadowSetPhase(VolumeLightActive(), VolumeActive());
        LampsSetTracking(LampGlowWantsLights());
    }
    (void)d;
}

void CfRenderState(D3DRENDERSTATETYPE st, DWORD value)
{
    switch (st)
    {
    case D3DRS_FOGSTART:
        g_fogStart = value;
        break;
    case D3DRS_FOGEND:
        g_fogEnd = value;
        if (!g_worldEnded && D2F(value) > 2.0f)
        {
            g_worldFogEnd = value;
            g_worldFogStart = g_fogStart;
            g_haveWorldFog = true;
        }
        break;
    case D3DRS_FOGCOLOR:
        g_fogColor = value;
        if (!g_worldEnded && (value & 0xFFFFFF) != 0)
        {
            g_worldFogColor = value;
            g_haveWorldFogColor = true;
        }
        break;
    default:
        break;
    }
}

void CfTransform(D3DTRANSFORMSTATETYPE st, const D3DMATRIX* m)
{
    if (!g_inited || !m)
        return;
    SunSetTransform(st, m);
    if (st == D3DTS_WORLD)
        g_world = *m;
    else if (st == D3DTS_VIEW)
        g_viewAll = *m;
    else if (st == D3DTS_PROJECTION)
    {
        g_projAll = *m;
        g_lastPersp = fabsf(m->m[2][3] - 1.0f) < 1e-3f && fabsf(m->m[3][3]) < 1e-3f;
    }
}

IDirect3DPixelShader9* CfPixelShader(IDirect3DDevice9* d, IDirect3DPixelShader9* s)
{
    if (!Active() || !s)
        return s;
    // The terrain's baked shadow weakened while the sun shadows draw (terrainshade.cpp): back in full at dusk, and as
    // rain closes the sky (the sun shadows go with it, CfSunShadows).
    const float keep = 1.0f - (1.0f - g_cfg.sunShadows.baked) * SunShadowsShare() * g_cfHaze.through;
    return TerrainShadeSwap(d, s, keep);
}

void CfVertexShader(IDirect3DVertexShader9* s) { g_vshader = s; }

void CfConstants(UINT reg, const float* v, UINT n)
{
    if (!g_inited)
        return;
    RecordConstants(reg, v, n);
    GrassConstants(reg, v, n);
    LampsConstants(reg, v, n);
}

void CfLight(DWORD index, const D3DLIGHT9* l)
{
    if (g_inited)
        LampsSetLight(index, l, !g_worldEnded);
}

void CfLightEnable(DWORD index, BOOL on)
{
    if (g_inited)
        LampsLightEnable(index, on);
}

bool CfDrawNote(IDirect3DDevice9* d, bool indexed, D3DPRIMITIVETYPE prim, INT base, UINT minIndex, UINT verts, UINT start,
                UINT prims)
{
    if (!Active())
        return false;
    const UINT nv = indexed ? verts : VertsForPrims(prim, prims);
    if (indexed && IsDepthOnlyModel(d))
    {
        ++g_depthOnlySkipped;
        if (!g_ownFaded)
            return true;    // the shadows and the light see the ground behind a stealthed unit
    }
    if (indexed && IsCloudDraw(d, prim, nv) && !g_skyKept && g_stage >= 3)
    {
        Pass pass(d);
        RaysBeforeClouds(d);   // [rays] skyOnly: the rays cast from the sky without its clouds
        g_skyKept = true;
    }
    if (indexed)
        RecordDraw(d, true, prim, base, minIndex, verts, start, prims);
    else
        RecordDraw(d, false, prim, static_cast<INT>(start), 0, 0, 0, prims);
    NoteLampDraw(d, indexed, indexed ? static_cast<UINT>(base) + minIndex : start, nv, nullptr, 0);
    CountDraw(d);
    if (!g_skyPhase && !g_worldEnded)
        BodyMarkDraw(d);
    return false;
}

void CfBodyBits(DWORD* ref, DWORD* writeMask)
{
    *ref = 0;
    *writeMask = 0;
    if (Active() && !g_skyPhase && !g_worldEnded)
        BodyMarkBits(*ref, *writeMask);
}

bool CfDrawTake(IDirect3DDevice9* d, bool indexed, D3DPRIMITIVETYPE prim, INT base, UINT minIndex, UINT verts, UINT start,
                UINT prims, HRESULT* hr)
{
    if (!Active())
        return false;
    if (indexed && g_realDrawIdxPrim && IsSeeThroughModel(d))
    {
        ++g_seeThroughDraws;
        if (g_ownFaded)
            return false;
        d->lpVtbl->SetRenderState(d, D3DRS_ZWRITEENABLE, FALSE);
        *hr = g_realDrawIdxPrim(d, prim, base, minIndex, verts, start, prims);
        d->lpVtbl->SetRenderState(d, D3DRS_ZWRITEENABLE, TRUE);
        return true;
    }
    if (g_vshader || g_worldEnded || !g_cfg.grass.enabled)
        return false;
    const GrassDrawArgs grass = indexed
        ? GrassDrawArgs{ true, prim, base, minIndex, verts, start, 0, prims, &g_world, &g_viewAll, &g_projAll }
        : GrassDrawArgs{ false, prim, 0, 0, VertsForPrims(prim, prims), 0, start, prims, &g_world, &g_viewAll, &g_projAll };
    return GrassDraw(d, grass, *hr);
}

void CfDrawUP(IDirect3DDevice9* d, bool indexed, D3DPRIMITIVETYPE prim, UINT prims, UINT minIndex, UINT verts,
              const void* data, UINT stride)
{
    if (!Active())
        return;
    NoteLampDraw(d, indexed, indexed ? minIndex : 0, indexed ? verts : VertsForPrims(prim, prims), data, stride);
    CountDraw(d);
}

void CfKeepSky(IDirect3DDevice9* d)
{
    if (!Active() || g_skyKept || g_stage < 3)
        return;
    Pass pass(d);
    RaysBeforeClouds(d);
    g_skyKept = true;
}

void CfWorldEnded(IDirect3DDevice9* d, IDirect3DTexture9* depth)
{
    if (!Active() || g_worldEnded)
        return;
    g_worldEnded = true;
    g_worldDepth = depth;
    Pass pass(d);
    BodyMarkWorldEnded(d);
    if (VolumeLightActive())
    {
        ShadowWorldEnded(d);
        g_volumePending = true;
    }
    else
    {
        if (VolumeActive())
        {
            ShadowVotesEnded();
            g_volumePending = true;
        }
        ShadowNoReplay();
    }
    LampsWorldEnded();
}

bool CfSunShadows(IDirect3DDevice9* d)
{
    if (!Active() || !g_volumePending)
        return false;
    // Rain closes the sky (the proxy's clouds, [sky] rainFrom / rainFull): the sun's shadows and the light it gives
    // the lit ground go with it (the fog session, 2026-10-19), and the game's baked shadows come back (CfPixelShader).
    const float through = g_cfHaze.through < 0.0f ? 0.0f : g_cfHaze.through > 1.0f ? 1.0f : g_cfHaze.through;
    if (through < 0.01f)
        return false;
    bool drawn = false;
    {
        Pass pass(d);
        FullViewport vp(d);
        const SunShadowSettings kept = g_cfg.sunShadows;
        g_cfg.sunShadows.strength *= through;
        g_cfg.sunShadows.unitStrength *= through;
        g_cfg.sunShadows.sunlight *= through;
        drawn = SunShadowsDraw(d);
        g_cfg.sunShadows = kept;
    }
    if (drawn)
        g_shadowsDrawnFrames = 0;
    return drawn;
}

void CfVolumePrepare(IDirect3DDevice9* d)
{
    if (!Active() || !g_volumePending || g_stage < 2 || !g_light || g_cfg.sunShadows.debug != 0)
        return;
    Pass pass(d);
    FullViewport vp(d);
    VolumeDraw(d);   // the march (comfy\volume.cpp, CMPROXY_HOST): it stops before its composite
}

IDirect3DTexture9* CfHazeShadow()
{
    return Active() && g_stage >= 2 && g_light && g_cfHaze.on ? VolumeHazeShadow() : nullptr;
}

namespace
{
    // How far the light's sun (or moon) and the other moon stand from where the camera looks, in degrees, -1 when not
    // known: the rays draw only within [comfy_rays] maxAngle of the view (rays.cpp SunOnScreen).
    float AngleFromView(bool second)
    {
        D3DMATRIX view, proj;
        float dir[3];
        if (!SunCamera(view, proj) || !(second ? SunSecondDirection(dir) : SunDirection(dir)))
            return -1.0f;
        const float z = dir[0] * view._13 + dir[1] * view._23 + dir[2] * view._33;   // the view axis' share
        return acosf(z < -1.0f ? -1.0f : z > 1.0f ? 1.0f : z) * 57.29578f;
    }

    // A line every 600 frames with the world in view (the owner, 2026-10-19: "sun, or rather moon rays do not seem
    // to be properly in yet"): in how many the rays drew, and the nearest the sun and the other moon came to the view.
    void RaysNote(bool drawn)
    {
        static unsigned frames = 0, drew = 0;
        static float nearest = 999.0f, nearest2 = 999.0f;
        ++frames;
        if (drawn)
            ++drew;
        const float a = AngleFromView(false), b = AngleFromView(true);
        if (a >= 0.0f && a < nearest) nearest = a;
        if (b >= 0.0f && b < nearest2) nearest2 = b;
        if (frames < 600)
            return;
        float sun[3] = { 0.0f, 0.0f, 1.0f };
        const bool have = SunDirection(sun);
        Log("comfy rays: drawn in %u of %u frames; the light's body %s %.0f deg up, nearest to the view %.0f deg, the "
            "other moon nearest %.0f deg (they draw within %.0f deg; strength %.0f, at night x%.2f)", drew, frames,
            have ? "at" : "unknown,", asinf(sun[2] < -1.0f ? -1.0f : sun[2] > 1.0f ? 1.0f : sun[2]) * 57.29578f,
            nearest > 360.0f ? -1.0f : nearest, nearest2 > 360.0f ? -1.0f : nearest2, g_cfg.rays.maxAngle,
            g_cfg.rays.strength, NightScale());
        frames = drew = 0;
        nearest = nearest2 = 999.0f;
    }
}

void CfAfterHaze(IDirect3DDevice9* d)
{
    if (!Active())
        return;
    {
        Pass pass(d);
        FullViewport vp(d);
        if (g_volumePending)
        {
            const bool shadowDebug = g_cfg.sunShadows.debug != 0;
            if (g_stage >= 2 && g_light && !shadowDebug)
                VolumeHostComposite(d);   // the light marched before the haze (CfVolumePrepare), laid on now
            if (g_stage >= 4 && !shadowDebug)
                LampGlowDraw(d);
        }
        if (g_stage >= 3)
            RaysNote(RaysBeforeUI(d));
    }
}

void CfPresent(IDirect3DDevice9* d)
{
    if (!g_inited)
        return;
    if (g_probeEvery > 0)
    {
        static double lastProbeAt = 0.0;
        const double t = Now();
        if (t - lastProbeAt >= g_probeEvery)
        {
            lastProbeAt = t;
            LampGlowProbe();
            Log("comfy: probeEvery %d s - the lamps' next frame is logged", g_probeEvery);
            // 2026-10-29 (Dire Maul): the grass's draws, whether the map's buildings put you inside one, and the sun shadows
            GrassProbe();
            SunShadowsProbe();
            float pl[3];
            char why[160] = "";
            if (ClientPlayer(pl))
            {
                const bool in = MapIndoors(pl, why, sizeof(why));
                Log("comfy: indoors %d at (%.1f %.1f %.1f): %s", in ? 1 : 0, pl[0], pl[1], pl[2], why);
            }
            Log("%s", MapTerrainInfo());
        }
    }
    // What a frame takes, as a mean over 600 frames with the stage it ran at: for A/B in one test run (a stage switched
    // through the ini mid-run starts a new mean).
    {
        static double last = 0.0, sum = 0.0, worst = 0.0;
        static unsigned n = 0;
        static int stageWas = -1;
        const double now = Now();
        const int stageNow = Active() ? g_stage : 0;
        if (stageNow != stageWas)
        {
            if (n)
                Log("comfy: frames at stage %d: %u, mean %.2f ms, worst %.1f ms", stageWas, n, 1000.0 * sum / n, 1000.0 * worst);
            n = 0; sum = worst = 0.0;
            stageWas = stageNow;
        }
        else if (last > 0.0)
        {
            const double dt = now - last;
            sum += dt; ++n;
            if (dt > worst) worst = dt;
            if (n >= 600)
            {
                Log("comfy: frames at stage %d: %u, mean %.2f ms, worst %.1f ms", stageWas, n, 1000.0 * sum / n, 1000.0 * worst);
                n = 0; sum = worst = 0.0;
            }
        }
        last = now;
    }
    if (Active())
    {
        Pass pass(d);
        RaysPresent(d);   // ends the rays' frame; draws only with [comfy_rays] placement = 1
        BodyMarkFrameEnd(d);
    }
    ++g_shadowsDrawnFrames;
    g_volumePending = false;
    ShadowFrameEnd();
    ClientFrameEnd();
    VolumeFrameEnd();
    LampsFrameEnd();
    GrassFrameEnd();
    LightsFrame();
    g_frameDraws = 0;
    g_lastPersp = false;
    g_worldEnded = false;
    g_skyPhase = true;
    g_skyKept = false;
    g_worldDepth = nullptr;
    SunFrameStart();
}
