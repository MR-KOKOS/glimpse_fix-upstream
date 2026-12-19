// Split/Second PC fix - Direct3D 9 hooks: device creation log and back buffer capture (Log=1),
// forced anisotropic filtering (Anisotropy=2..16), 60 fps pacing after Present (framerate.cpp)
#include "common.h"
#include <d3d9.h>
#include <intrin.h>
#include <new>
#include <stdio.h>
#include <string.h>

typedef IDirect3D9*(WINAPI* Direct3DCreate9_t)(UINT);
typedef HRESULT(STDMETHODCALLTYPE* CreateDevice_t)(IDirect3D9*, UINT, D3DDEVTYPE, HWND, DWORD, D3DPRESENT_PARAMETERS*, IDirect3DDevice9**);

typedef HRESULT(STDMETHODCALLTYPE* Present_t)(IDirect3DDevice9*, const RECT*, const RECT*, HWND, const RGNDATA*);
typedef HRESULT(WINAPI* D3DXSaveSurfaceToFileA_t)(LPCSTR, DWORD, IDirect3DSurface9*, const PALETTEENTRY*, const RECT*);

// decals.cpp - DecalDetail: the cars' composited decals uncompressed, their mip levels filtered
typedef HRESULT(STDMETHODCALLTYPE* StretchRect_t)(IDirect3DDevice9*, IDirect3DSurface9*, const RECT*, IDirect3DSurface9*,
                                                  const RECT*, D3DTEXTUREFILTERTYPE);
void DecalsInit();
bool DecalsActive();
D3DFORMAT DecalsFormatFor(const DWORD* sp, UINT w, UINT h, UINT levels, DWORD usage, D3DFORMAT fmt, D3DPOOL pool);
bool DecalsTextureCreated(IDirect3DTexture9* t, const DWORD* sp, UINT w, UINT h, UINT levels, DWORD usage, D3DFORMAT asked,
                          D3DFORMAT made, D3DPOOL pool);
bool DecalsStretchRect(StretchRect_t orig, IDirect3DDevice9* dev, IDirect3DSurface9* src, const RECT* sr, IDirect3DSurface9* dst,
                       const RECT* dr, D3DTEXTUREFILTERTYPE filter, HRESULT* hr);

static Direct3DCreate9_t s_origCreate9;
static Present_t s_origPresent;
static BYTE s_create9Prologue[5];
static Direct3DCreate9_t s_create9Tramp;  // the original's first 5 bytes, then on into it: the hook stays in place

// ---------------------------------------------------------------- single-mip DDS load fix (TextureLoadFix=1)

// The game loads every texture through d3dx9_42.dll!D3DXCreateTextureFromFileInMemory, which passes
// MipLevels=D3DX_DEFAULT and MipFilter=D3DX_DEFAULT. Whenever a 2D DDS ships with no mip levels
// (UI/HUD/post-race sprite sheets, plus level skies, lens flares, colour-grading LUTs and a few
// single-level effects, all authored single-level as on Xbox 360), D3DX decompresses, filters and
// recompresses a full mipmap chain on the CPU, stalling transitions by hundreds of milliseconds.
// Single-level 2D DDS textures are redirected to D3DXCreateTextureFromFileInMemoryEx with
// MipLevels=1 and D3DX_FILTER_NONE; pre-mipped world textures and all other formats pass through
// untouched.
typedef HRESULT(WINAPI* D3DXCreateTextureFromFileInMemory_t)(
    IDirect3DDevice9*, LPCVOID, UINT, IDirect3DTexture9**);
typedef HRESULT(WINAPI* D3DXCreateTextureFromFileInMemoryEx_t)(
    IDirect3DDevice9*, LPCVOID, UINT, UINT, UINT, UINT, DWORD, D3DFORMAT, D3DPOOL,
    DWORD, DWORD, D3DCOLOR, void*, PALETTEENTRY*, IDirect3DTexture9**);

static D3DXCreateTextureFromFileInMemory_t s_origD3DXCreateTex;
static D3DXCreateTextureFromFileInMemoryEx_t s_d3dxCreateTexEx;
static bool s_texLoadHooked;
static volatile LONG s_texLoadFast, s_texLoadPass, s_texLoadFallback;

static bool IsSingleMip2dDds(const void* data, UINT size)
{
    if (!data || size < 128u) return false;
    DWORD h[32];
    __try {
        memcpy(h, data, sizeof(h));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    if (h[0] != 0x20534444u || h[1] != 124u) return false;  // "DDS ", DDS_HEADER::dwSize
    DWORD height = h[3];
    DWORD width = h[4];
    DWORD mipCount = h[7];   // DDS_HEADER::dwMipMapCount
    DWORD pfSize = h[19];    // DDS_PIXELFORMAT::dwSize (offset 76)
    DWORD pfFlags = h[20];   // DDS_PIXELFORMAT::dwFlags (offset 80)
    DWORD fourCC = h[21];    // DDS_PIXELFORMAT::dwFourCC (offset 84)
    DWORD caps = h[27];      // DDS_HEADER::dwCaps (offset 108)
    DWORD caps2 = h[28];     // DDS_HEADER::dwCaps2 (offset 112)
    if (pfSize != 32u || !width || !height || (width == 1u && height == 1u)) return false;
    if ((pfFlags & 4u) && fourCC == MAKEFOURCC('D', 'X', '1', '0')) return false;
    if (caps2 & (0x200u | 0x200000u)) return false;  // cubemap or volume texture
    // Conservative check: ignore DDSD_MIPMAPCOUNT so any header reporting >1 mip passes through to stock.
    if (mipCount > 1u || ((caps & 0x400000u) && mipCount == 0u)) return false;
    return true;
}

static HRESULT WINAPI Hook_D3DXCreateTextureFromFileInMemory(
    IDirect3DDevice9* dev, LPCVOID srcData, UINT srcDataSize, IDirect3DTexture9** outTex)
{
    if (dev && outTex && IsSingleMip2dDds(srcData, srcDataSize)) {
        HRESULT hr = s_d3dxCreateTexEx(dev, srcData, srcDataSize,
                                       0xFFFFFFFFu /* D3DX_DEFAULT */, 0xFFFFFFFFu /* D3DX_DEFAULT */,
                                       1u /* MipLevels */, 0u /* Usage */, D3DFMT_UNKNOWN, D3DPOOL_MANAGED,
                                       0xFFFFFFFFu /* D3DX_DEFAULT */, 1u /* D3DX_FILTER_NONE */,
                                       0u /* ColorKey */, NULL, NULL, outTex);
        if (SUCCEEDED(hr)) {
            InterlockedIncrement(&s_texLoadFast);
            return hr;
        }
        LONG n = InterlockedIncrement(&s_texLoadFallback);
        if (n <= 8)
            Log("texture load fix: single-mip create failed (%08lx, size %u), falling back to stock", hr, srcDataSize);
        return s_origD3DXCreateTex(dev, srcData, srcDataSize, outTex);
    }
    InterlockedIncrement(&s_texLoadPass);
    return s_origD3DXCreateTex(dev, srcData, srcDataSize, outTex);
}

void InstallTextureLoadFix()
{
    if (s_texLoadHooked) return;
    HMODULE d3dx = GetModuleHandleA("d3dx9_42.dll");
    D3DXCreateTextureFromFileInMemoryEx_t createEx =
        d3dx ? (D3DXCreateTextureFromFileInMemoryEx_t)GetProcAddress(d3dx, "D3DXCreateTextureFromFileInMemoryEx") : NULL;
    if (!createEx) {
        Log("texture load fix: d3dx9_42.dll D3DXCreateTextureFromFileInMemoryEx not found, left as the game's");
        return;
    }
    void** slot = FindImport("d3dx9_42.dll", "D3DXCreateTextureFromFileInMemory");
    if (!slot || !*slot) {
        Log("texture load fix: D3DXCreateTextureFromFileInMemory import not found, left as the game's");
        return;
    }
    s_origD3DXCreateTex = (D3DXCreateTextureFromFileInMemory_t)*slot;
    s_d3dxCreateTexEx = createEx;
    if (!WriteSlot(slot, (void*)Hook_D3DXCreateTextureFromFileInMemory)) {
        s_origD3DXCreateTex = NULL;
        s_d3dxCreateTexEx = NULL;
        Log("texture load fix: D3DXCreateTextureFromFileInMemory import could not be written, left as the game's");
        return;
    }
    s_texLoadHooked = true;
    Log("texture load fix: D3DXCreateTextureFromFileInMemory import wrapped (%p)", (void*)slot);
}

// ---------------------------------------------------------------- anisotropic filtering

// MINFILTER LINEAR becomes ANISOTROPIC on pixel samplers that hold a mipmapped texture which is not
// a render target or depth texture (shadow maps rely on plain linear filtering for PCF).
// TextureDetail=1..3: on the same samplers MAXMIPLEVEL skips that many of the texture's top levels (half,
// a quarter, an eighth of the size); textures without mip levels (text, HUD, menus) stay as they are.
typedef HRESULT(STDMETHODCALLTYPE* SetTexture_t)(IDirect3DDevice9*, DWORD, IDirect3DBaseTexture9*);
typedef HRESULT(STDMETHODCALLTYPE* SetSamplerState_t)(IDirect3DDevice9*, DWORD, D3DSAMPLERSTATETYPE, DWORD);
static SetTexture_t s_origSetTexture;
static SetSamplerState_t s_origSetSamplerState;

struct StageState {
    IDirect3DBaseTexture9* tex;
    bool eligible;
    DWORD minFilter;  // as the game set it
    DWORD maxMip;     // MAXMIPLEVEL as the game set it
};
static StageState s_stages[16];
// Log=1: calls that reached the hooks, logged every 10 s with the device's vtable (the F9 dump of the
// 2.1.0 tests counted no draws, and the shadow survey saw only a few of the game's render targets)
static volatile LONG s_drawsSeen, s_setTextureSeen, s_createSeen;

// textures of the fix's own passes that keep their filter and mip levels (dlcpickups.cpp's box model; taken out
// again with TextureDetailForget before they are released, so a new texture at the same address is not excluded)
static IDirect3DBaseTexture9* s_excluded[4];

void TextureDetailExclude(IDirect3DBaseTexture9* t)
{
    for (IDirect3DBaseTexture9*& e : s_excluded)
        if (!e || e == t) {
            e = t;
            return;
        }
}

void TextureDetailForget(IDirect3DBaseTexture9* t)
{
    if (!t) return;
    for (IDirect3DBaseTexture9*& e : s_excluded)
        if (e == t) e = NULL;
}

static bool Eligible(IDirect3DBaseTexture9* t)
{
    if (!t || t->GetLevelCount() < 2) return false;
    for (IDirect3DBaseTexture9* e : s_excluded)
        if (e == t) return false;
    D3DSURFACE_DESC d;
    D3DRESOURCETYPE type = t->GetType();
    if (type == D3DRTYPE_TEXTURE) {
        if (FAILED(((IDirect3DTexture9*)t)->GetLevelDesc(0, &d))) return false;
    } else if (type == D3DRTYPE_CUBETEXTURE) {
        if (FAILED(((IDirect3DCubeTexture9*)t)->GetLevelDesc(0, &d))) return false;
    } else {
        return false;
    }
    return !(d.Usage & (D3DUSAGE_RENDERTARGET | D3DUSAGE_DEPTHSTENCIL));
}

static void ApplyFilter(IDirect3DDevice9* dev, DWORD stage)
{
    StageState& s = s_stages[stage];
    bool aniso = g_cfg.anisotropy > 1 && s.eligible && s.minFilter == D3DTEXF_LINEAR;
    s_origSetSamplerState(dev, stage, D3DSAMP_MINFILTER, aniso ? D3DTEXF_ANISOTROPIC : s.minFilter);
    if (aniso) s_origSetSamplerState(dev, stage, D3DSAMP_MAXANISOTROPY, (DWORD)g_cfg.anisotropy);
}

static void ApplyMipLimit(IDirect3DDevice9* dev, DWORD stage)
{
    StageState& s = s_stages[stage];
    DWORD level = s.maxMip;
    if (s.eligible && level < (DWORD)g_cfg.textureDetail) level = (DWORD)g_cfg.textureDetail;
    s_origSetSamplerState(dev, stage, D3DSAMP_MAXMIPLEVEL, level);
}

static HRESULT STDMETHODCALLTYPE Hook_SetTexture(IDirect3DDevice9* dev, DWORD stage, IDirect3DBaseTexture9* tex)
{
    HRESULT hr = s_origSetTexture(dev, stage, tex);
    s_setTextureSeen++;
    if (stage < 16 && tex != s_stages[stage].tex) {
        s_stages[stage].tex = tex;
        bool eligible = Eligible(tex);
        if (eligible != s_stages[stage].eligible) {
            s_stages[stage].eligible = eligible;
            if (s_stages[stage].minFilter == D3DTEXF_LINEAR) ApplyFilter(dev, stage);
            if (g_cfg.textureDetail > 0) ApplyMipLimit(dev, stage);
        }
    }
    return hr;
}

// A pass of our own (HDR, SMAA, the overlay) sets samplers through the device and then puts the game's
// state back with a state block, past these hooks: what they noted of every stage is kept around it.
static StageState s_savedStages[16];
// The same holds for the pixel shader the glass fix notes (GlassFix=1).
void SaveStage0Tracking()
{
    memcpy(s_savedStages, s_stages, sizeof(s_stages));
    GlassSaveTracking();
}
void RestoreStage0Tracking()
{
    memcpy(s_stages, s_savedStages, sizeof(s_stages));
    GlassRestoreTracking();
}

// A Reset puts every sampler and texture stage back to the device's defaults; what the hooks noted is
// forgotten with it, so the next texture and filter the game sets are taken up afresh (the same managed
// texture bound again after the Reset would otherwise keep a stage at full detail).
static void ForgetStages()
{
    for (StageState& s : s_stages) {
        s.tex = NULL;
        s.eligible = false;
        s.minFilter = D3DTEXF_POINT;
        s.maxMip = 0;
    }
}

// The motion blur pass samples along the motion; at speed (and more so with the doubled blur at 60 fps
// and the boost) the samples near the bottom edge reach past the picture and bring in a thin line from
// outside it. While the pass runs, U and V addressing of the first stages is clamped to the edge. What
// the game sets meanwhile is kept and set when the pass ends, so the device ends up in the state the game
// expects (it skips settings it believes are already there).
static IDirect3DDevice9* s_device;
static bool s_clamp;
static DWORD s_wantAddress[8][2];  // U, V as the game wants them

void BeginEdgeClamp()
{
    if (!s_device || !s_origSetSamplerState || s_clamp) return;
    for (DWORD stage = 0; stage < 8; stage++)
        for (int i = 0; i < 2; i++) {
            D3DSAMPLERSTATETYPE type = i ? D3DSAMP_ADDRESSV : D3DSAMP_ADDRESSU;
            if (FAILED(s_device->GetSamplerState(stage, type, &s_wantAddress[stage][i]))) s_wantAddress[stage][i] = D3DTADDRESS_WRAP;
            s_origSetSamplerState(s_device, stage, type, D3DTADDRESS_CLAMP);
        }
    s_clamp = true;
}

void EndEdgeClamp()
{
    if (!s_clamp) return;
    s_clamp = false;
    for (DWORD stage = 0; stage < 8; stage++)
        for (int i = 0; i < 2; i++)
            s_origSetSamplerState(s_device, stage, i ? D3DSAMP_ADDRESSV : D3DSAMP_ADDRESSU, s_wantAddress[stage][i]);
}

static HRESULT STDMETHODCALLTYPE Hook_SetSamplerState(IDirect3DDevice9* dev, DWORD stage, D3DSAMPLERSTATETYPE type, DWORD value)
{
    if (s_clamp && stage < 8 && (type == D3DSAMP_ADDRESSU || type == D3DSAMP_ADDRESSV)) {
        s_wantAddress[stage][type == D3DSAMP_ADDRESSV] = value;
        return s_origSetSamplerState(dev, stage, type, D3DTADDRESS_CLAMP);
    }
    if (stage < 16 && type == D3DSAMP_MINFILTER) {
        s_stages[stage].minFilter = value;
        ApplyFilter(dev, stage);
        return D3D_OK;
    }
    if (stage < 16 && type == D3DSAMP_MAXMIPLEVEL && g_cfg.textureDetail > 0) {
        s_stages[stage].maxMip = value;
        ApplyMipLimit(dev, stage);
        return D3D_OK;
    }
    if (stage < 16 && type == D3DSAMP_MAXANISOTROPY && g_cfg.anisotropy > 1 && s_stages[stage].eligible &&
        value < (DWORD)g_cfg.anisotropy)
        value = (DWORD)g_cfg.anisotropy;
    return s_origSetSamplerState(dev, stage, type, value);
}

// the device's slots hooked here besides Present and Reset (RepatchSlots)
struct SlotHook {
    int index;
    void* hook;
    void** orig;
};
static SlotHook s_slotHooks[32];
static int s_slotHookCount;

static bool InRuntime(void* p);
static const char* ModuleOf(const void* p, char* buf, DWORD n);

static CRITICAL_SECTION s_hookLock;  // vtable writes vs the per-frame slot check (CheckD3DHooks)

static bool PatchVtable(void** vt, int index, void* hook, void** orig)
{
    if (!vt || !hook || !orig) return false;
    EnterCriticalSection(&s_hookLock);  // the slot is read and written in one step with the per-frame check
    void* prev = vt[index];
    if (prev == hook) {  // already ours (another CreateDevice on the same vtable)
        LeaveCriticalSection(&s_hookLock);
        return *orig != NULL;
    }
    if (*orig && !InRuntime(prev)) {  // hooked before, now another module's: left to it, as before
        char buf[MAX_PATH];
        Log("Direct3D: slot %d taken by %s, left to it", index, ModuleOf(prev, buf, sizeof(buf)));
        LeaveCriticalSection(&s_hookLock);
        return true;
    }
    DWORD old;
    bool ok = VirtualProtect(&vt[index], sizeof(void*), PAGE_EXECUTE_READWRITE, &old) != FALSE;
    if (ok) {
        void* before = *orig;
        *orig = prev;
        ok = InterlockedCompareExchangePointer(&vt[index], hook, prev) == prev;
        if (!ok) *orig = before;
        VirtualProtect(&vt[index], sizeof(void*), old, &old);
    }
    if (ok && index != 16 && index != 17) {
        bool found = false;
        for (int i = 0; i < s_slotHookCount; i++) {
            if (s_slotHooks[i].index == index) {
                s_slotHooks[i] = { index, hook, orig };
                found = true;
                break;
            }
        }
        if (!found && s_slotHookCount < 32) s_slotHooks[s_slotHookCount++] = { index, hook, orig };
    }
    LeaveCriticalSection(&s_hookLock);
    return ok;
}

// ---------------------------------------------------------------- capture and log

// test feed: save the back buffer as JPG next to the game on request (exclusive fullscreen
// defeats desktop capture)
static void CaptureBackBuffer(IDirect3DDevice9* dev, DWORD index)
{
    static D3DXSaveSurfaceToFileA_t save;
    if (!save) {
        HMODULE x = GetModuleHandleA("d3dx9_42.dll");
        save = x ? (D3DXSaveSurfaceToFileA_t)GetProcAddress(x, "D3DXSaveSurfaceToFileA") : NULL;
        if (!save) return;
    }
    IDirect3DSurface9 *bb = NULL, *sys = NULL;
    D3DSURFACE_DESC d;
    if (SUCCEEDED(dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb)) && SUCCEEDED(bb->GetDesc(&d)) &&
        SUCCEEDED(dev->CreateOffscreenPlainSurface(d.Width, d.Height, d.Format, D3DPOOL_SYSTEMMEM, &sys, NULL)) &&
        SUCCEEDED(dev->GetRenderTargetData(bb, sys))) {
        char name[48], path[MAX_PATH];
        wsprintfA(name, "SplitSecondPad_shot%lu.jpg", index);
        ModulePath(path, name);
        HRESULT hr = save(path, 1 /* D3DXIFF_JPG */, sys, NULL, NULL);
        Log("capture %s -> %08lx", path, hr);
    }
    if (sys) sys->Release();
    if (bb) bb->Release();
}

// ---------------------------------------------------------------- frame dump (Log=1, F9)

// One frame, pass by pass: whenever the game switches render target 0, the target it drew into is
// saved (a JPG of all of it, a PNG of its bottom 64 rows) and the mean colour of its bottom rows is
// logged, with the targets and textures each pass reads. StretchRect copies are logged and their
// destination saved. Every draw is logged with its shaders (by hash), targets and blend/depth states, and
// the draws of the pixel shaders in DumpWatchPS are captured before and after (see LogDraw below). Only
// reads; the device state the game set is never changed (copies go through surfaces of our own).
typedef HRESULT(STDMETHODCALLTYPE* SetRenderTarget_t)(IDirect3DDevice9*, DWORD, IDirect3DSurface9*);
typedef HRESULT(STDMETHODCALLTYPE* DrawPrimitive_t)(IDirect3DDevice9*, D3DPRIMITIVETYPE, UINT, UINT);
typedef HRESULT(STDMETHODCALLTYPE* DrawIndexedPrimitive_t)(IDirect3DDevice9*, D3DPRIMITIVETYPE, INT, UINT, UINT, UINT, UINT);
typedef HRESULT(STDMETHODCALLTYPE* DrawPrimitiveUP_t)(IDirect3DDevice9*, D3DPRIMITIVETYPE, UINT, const void*, UINT);
typedef HRESULT(STDMETHODCALLTYPE* DrawIndexedPrimitiveUP_t)(IDirect3DDevice9*, D3DPRIMITIVETYPE, UINT, UINT, UINT, const void*,
                                                             D3DFORMAT, const void*, UINT);
static SetRenderTarget_t s_origSetRenderTarget;
static StretchRect_t s_origStretchRect;
static DrawPrimitive_t s_origDrawPrimitive;
static DrawIndexedPrimitive_t s_origDrawIndexedPrimitive;
static DrawPrimitiveUP_t s_origDrawPrimitiveUP;
static DrawIndexedPrimitiveUP_t s_origDrawIndexedPrimitiveUP;

static bool s_dumping;     // the current frame is dumped
static DWORD s_dumpIndex;  // F9 presses so far
static int s_pass;         // render target switches in the dumped frame
static DWORD s_passDraws;  // draws into the current target
static char s_dumpDir[MAX_PATH];

static float Half(WORD h)
{
    DWORD sign = (h >> 15) & 1, exp = (h >> 10) & 31, man = h & 1023;
    float v = exp ? (1.0f + man / 1024.0f) * (float)(1 << exp) / 32768.0f : man / 1024.0f / 16384.0f;
    if (exp == 31) v = 65504.0f;
    return sign ? -v : v;
}

// mean colour of one row of a locked surface, false for formats not read here
static bool RowMean(const D3DLOCKED_RECT& lr, D3DFORMAT fmt, UINT width, UINT y, float out[4])
{
    const BYTE* row = (const BYTE*)lr.pBits + (size_t)y * lr.Pitch;
    double sum[4] = {};
    for (UINT x = 0; x < width; x++) {
        float c[4];
        if (fmt == D3DFMT_A8R8G8B8 || fmt == D3DFMT_X8R8G8B8) {
            DWORD p = ((const DWORD*)row)[x];
            c[0] = ((p >> 16) & 255) / 255.0f, c[1] = ((p >> 8) & 255) / 255.0f, c[2] = (p & 255) / 255.0f, c[3] = (p >> 24) / 255.0f;
        } else if (fmt == D3DFMT_A2R10G10B10) {
            DWORD p = ((const DWORD*)row)[x];
            c[0] = ((p >> 20) & 1023) / 1023.0f, c[1] = ((p >> 10) & 1023) / 1023.0f, c[2] = (p & 1023) / 1023.0f, c[3] = (p >> 30) / 3.0f;
        } else if (fmt == D3DFMT_A16B16G16R16F) {
            const WORD* p = (const WORD*)row + x * 4;
            for (int i = 0; i < 4; i++) c[i] = Half(p[i]);
        } else if (fmt == D3DFMT_R32F) {
            c[0] = ((const float*)row)[x], c[1] = c[2] = c[3] = 0.0f;
        } else if (fmt == D3DFMT_G16R16F) {
            const WORD* p = (const WORD*)row + x * 2;
            c[0] = Half(p[0]), c[1] = Half(p[1]), c[2] = c[3] = 0.0f;
        } else {
            return false;
        }
        for (int i = 0; i < 4; i++) sum[i] += c[i];
    }
    for (int i = 0; i < 4; i++) out[i] = (float)(sum[i] / width);
    return true;
}

// the game's own D3DX (it is loaded by the time anything is dumped)
static D3DXSaveSurfaceToFileA_t D3DXSave()
{
    static D3DXSaveSurfaceToFileA_t save;
    if (!save) {
        HMODULE x = GetModuleHandleA("d3dx9_42.dll");
        save = x ? (D3DXSaveSurfaceToFileA_t)GetProcAddress(x, "D3DXSaveSurfaceToFileA") : NULL;
    }
    return save;
}

static void DumpSurface(IDirect3DDevice9* dev, IDirect3DSurface9* surf, const char* what)
{
    D3DXSaveSurfaceToFileA_t save = D3DXSave();
    D3DSURFACE_DESC d;
    if (!surf || FAILED(surf->GetDesc(&d))) return;
    IDirect3DSurface9 *resolved = NULL, *sys = NULL, *src = surf;
    HRESULT hr = D3D_OK;
    // a multisampled target is resolved into a plain one first
    if (d.MultiSampleType != D3DMULTISAMPLE_NONE) {
        hr = dev->CreateRenderTarget(d.Width, d.Height, d.Format, D3DMULTISAMPLE_NONE, 0, FALSE, &resolved, NULL);
        if (SUCCEEDED(hr)) hr = s_origStretchRect(dev, surf, NULL, resolved, NULL, D3DTEXF_NONE);
        src = resolved;
    }
    if (SUCCEEDED(hr)) hr = dev->CreateOffscreenPlainSurface(d.Width, d.Height, d.Format, D3DPOOL_SYSTEMMEM, &sys, NULL);
    if (SUCCEEDED(hr)) hr = dev->GetRenderTargetData(src, sys);
    char name[96], path[MAX_PATH];
    wsprintfA(name, "f%lu_%02d_%s_%ux%u_fmt%u", s_dumpIndex, s_pass, what, d.Width, d.Height, d.Format);
    if (FAILED(hr)) {
        Log("dump %s: not readable (%08lx), multisample %d, usage %lx, pool %d", name, hr, d.MultiSampleType, d.Usage, d.Pool);
    } else {
        D3DLOCKED_RECT lr;
        if (SUCCEEDED(sys->LockRect(&lr, NULL, D3DLOCK_READONLY))) {
            char line[512];
            int n = wsprintfA(line, "dump %s: row means r g b a (x1000)", name);
            UINT rows[] = { d.Height - 1, d.Height - 2, d.Height - 3, d.Height - 4, d.Height - 6, d.Height - 8, d.Height - 16, d.Height / 2 };
            for (UINT y : rows) {
                float m[4];
                if (y >= d.Height || !RowMean(lr, d.Format, d.Width, y, m)) continue;
                n += wsprintfA(line + n, " | y%u %d %d %d %d", y, (int)(m[0] * 1000), (int)(m[1] * 1000), (int)(m[2] * 1000),
                               (int)(m[3] * 1000));
                if (n > 440) break;
            }
            sys->UnlockRect();
            Log("%s", line);
        }
        if (save) {
            wsprintfA(path, "%s\\%s.jpg", s_dumpDir, name);
            HRESULT h1 = save(path, 1 /* D3DXIFF_JPG */, sys, NULL, NULL);
            RECT bottom = { 0, d.Height > 64 ? (LONG)d.Height - 64 : 0, (LONG)d.Width, (LONG)d.Height };
            wsprintfA(path, "%s\\%s_bottom.png", s_dumpDir, name);
            HRESULT h2 = save(path, 3 /* D3DXIFF_PNG */, sys, NULL, &bottom);
            if (FAILED(h2)) {
                wsprintfA(path, "%s\\%s_bottom.dds", s_dumpDir, name);
                h2 = save(path, 4 /* D3DXIFF_DDS */, sys, NULL, &bottom);
            }
            if (FAILED(h1) || FAILED(h2)) Log("dump %s: saving failed (%08lx %08lx)", name, h1, h2);
        }
    }
    if (sys) sys->Release();
    if (resolved) resolved->Release();
}

static void DescribeSurface(IDirect3DSurface9* s, char* out)
{
    D3DSURFACE_DESC d;
    IDirect3DTexture9* tex = NULL;
    if (s && SUCCEEDED(s->GetContainer(IID_IDirect3DTexture9, (void**)&tex)) && tex) tex->Release();
    if (s && SUCCEEDED(s->GetDesc(&d)))
        wsprintfA(out, "%p (texture %p) %ux%u fmt %u ms %d", s, tex, d.Width, d.Height, d.Format, d.MultiSampleType);
    else
        wsprintfA(out, "%p", s);
}

// ---------------------------------------------------------------- shader identification (Log=1)

// Every vertex and pixel shader made through the device is noted by a 64-bit FNV-1a hash of its bytecode:
// the token stream passed to CreateVertexShader / CreatePixelShader, from the version token up to and with
// the end token. tools/dlc/shaders/pshash.py computes the same over the code of the .fxc entries (the
// game passes that code as it is: the runtime's copy of 152 of 156 shaders of an earlier dump was the
// .fxc code byte for byte, the other 4 were in archives not searched), so the dump log can be read with
// the game's shader IDs. Only the hash is kept, no copy. The first time a dump sees a shader, it is also
// hashed from what the runtime holds (GetFunction) and the two compared; a shader made past the hook (the
// runtime put its own function back into the slot for a while) is named by that hash alone.
typedef HRESULT(STDMETHODCALLTYPE* CreateVertexShader_t)(IDirect3DDevice9*, const DWORD*, IDirect3DVertexShader9**);
typedef HRESULT(STDMETHODCALLTYPE* CreatePixelShader_t)(IDirect3DDevice9*, const DWORD*, IDirect3DPixelShader9**);
static CreateVertexShader_t s_origCreateVertexShader;
static CreatePixelShader_t s_origCreatePixelShader;

struct ShaderInfo {
    void* shader;           // the object; a later one may get its address once it is released
    ULONGLONG hash;         // of the code as created, 0 = made past the hook
    ULONGLONG runtimeHash;  // of what the runtime holds, in the dump that last saw it
    DWORD size, runtimeSize;  // bytes hashed
    DWORD dump;             // the dump that last saw it
    DWORD draws;            // its draws in that dump
    bool pixel;
};
// a dump saw about 160 shaders; 8192 slots (384 KB) leave plenty of room. Taken from the heap when the hooks go
// in (Log=1 only): the game is a 32-bit process close to its address limit, so nothing is reserved without a log
static const int kShaderBits = 13;
static const int kShaderSlots = 1 << kShaderBits;
static ShaderInfo* s_shaders;               // by address (open addressing), never shrinks; NULL until Log=1 hooks
static int s_shaderCount;
static CRITICAL_SECTION s_shaderLock;       // shaders may be made on more than one thread
static bool s_shaderLockReady;

static ULONGLONG Fnv64(const BYTE* p, DWORD n)
{
    ULONGLONG h = 0xcbf29ce484222325ull;
    for (DWORD i = 0; i < n; i++) h = (h ^ p[i]) * 0x100000001b3ull;
    return h;
}

// bytes from the version token through the end token 0x0000FFFF, at most maxTokens tokens: comments are
// skipped by their length, shader model 2+ instructions by the length in bits 24-27 (shader model 1 has
// none there: the end token is searched for); 0 without an end token
static DWORD ShaderLength(const DWORD* code, DWORD maxTokens)
{
    __try {
        DWORD major = (code[0] >> 8) & 0xFF;
        for (DWORD i = 1; i < maxTokens;) {
            DWORD t = code[i];
            if (t == 0x0000FFFF) return (i + 1) * 4;
            if ((t & 0xFFFF) == 0xFFFE) i += 1 + ((t >> 16) & 0x7FFF);
            else if (major >= 2) i += 1 + ((t >> 24) & 0x0F);
            else i++;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return 0;
}

// under the lock; add: a free slot is taken for an address not noted yet (NULL once the table is 3/4 full)
static ShaderInfo* FindShader(void* shader, bool add)
{
    if (!s_shaders) return NULL;
    DWORD i = ((DWORD)(UINT_PTR)shader >> 3) * 2654435761u >> (32 - kShaderBits);
    for (int n = 0; n < kShaderSlots; n++, i = (i + 1) & (kShaderSlots - 1)) {
        ShaderInfo& s = s_shaders[i];
        if (s.shader == shader) return &s;
        if (!s.shader) {
            if (!add || s_shaderCount >= kShaderSlots / 4 * 3) return NULL;
            s_shaderCount++;
            s.shader = shader;
            return &s;
        }
    }
    return NULL;
}

static ULONGLONG CodeHash(const DWORD* code, DWORD* size)
{
    *size = ShaderLength(code, 1u << 18);
    return *size ? Fnv64((const BYTE*)code, *size) : 0;
}

static void NoteShader(void* shader, ULONGLONG h, DWORD size, bool pixel)
{
    EnterCriticalSection(&s_shaderLock);
    ShaderInfo* s = FindShader(shader, true);
    if (s) {
        s->hash = h;
        s->size = size;
        s->runtimeHash = 0;
        s->runtimeSize = 0;
        s->dump = 0;
        s->draws = 0;
        s->pixel = pixel;
    }
    LeaveCriticalSection(&s_shaderLock);
    static bool full;
    if (!s && !full) {
        full = true;
        Log("frame dump: the shader table is full (%d shaders); later ones are named in a dump from the runtime's copy",
            s_shaderCount);
    }
}

static HRESULT STDMETHODCALLTYPE Hook_CreateVertexShader(IDirect3DDevice9* dev, const DWORD* fn, IDirect3DVertexShader9** out)
{
    HRESULT hr = s_origCreateVertexShader(dev, fn, out);
    if (SUCCEEDED(hr) && fn && out && *out) {
        DWORD size;
        ULONGLONG h = CodeHash(fn, &size);
        NoteShader(*out, h, size, false);
    }
    return hr;
}

// Log=1 (the dump's names) and GlassFix=1 (the glass shaders' tags): the code is hashed once for both
static HRESULT STDMETHODCALLTYPE Hook_CreatePixelShader(IDirect3DDevice9* dev, const DWORD* fn, IDirect3DPixelShader9** out)
{
    HRESULT hr = s_origCreatePixelShader(dev, fn, out);
    if (SUCCEEDED(hr) && fn && out && *out) {
        DWORD size;
        ULONGLONG h = CodeHash(fn, &size);
        if (s_shaderLockReady) NoteShader(*out, h, size, true);
        if (g_cfg.glassFix) GlassShaderCreated(*out, h);
    }
    return hr;
}

// GlassFix=1: the pixel shader the game sets, for the draw hooks
typedef HRESULT(STDMETHODCALLTYPE* SetPixelShader_t)(IDirect3DDevice9*, IDirect3DPixelShader9*);
static SetPixelShader_t s_origSetPixelShader;

static HRESULT STDMETHODCALLTYPE Hook_SetPixelShader(IDirect3DDevice9* dev, IDirect3DPixelShader9* ps)
{
    HRESULT hr = s_origSetPixelShader(dev, ps);
    if (SUCCEEDED(hr)) GlassPixelShaderSet(ps);
    return hr;
}

// the hash of the code the runtime holds for the shader (a copy, only in a dump)
static ULONGLONG RuntimeHash(IUnknown* shader, bool pixel, DWORD* size)
{
    *size = 0;
    UINT n = 0;
    HRESULT hr = pixel ? ((IDirect3DPixelShader9*)shader)->GetFunction(NULL, &n) : ((IDirect3DVertexShader9*)shader)->GetFunction(NULL, &n);
    if (FAILED(hr) || n < 8 || n > (1u << 20)) return 0;
    DWORD* code = (DWORD*)HeapAlloc(GetProcessHeap(), 0, n);
    if (!code) return 0;
    ULONGLONG h = 0;
    hr = pixel ? ((IDirect3DPixelShader9*)shader)->GetFunction(code, &n) : ((IDirect3DVertexShader9*)shader)->GetFunction(code, &n);
    if (SUCCEEDED(hr)) {
        DWORD len = ShaderLength(code, n / 4);
        *size = len ? len : n;
        h = Fnv64((const BYTE*)code, *size);
    }
    HeapFree(GetProcessHeap(), 0, code);
    return h;
}

unsigned long long PixelShaderHash(IDirect3DPixelShader9* ps)
{
    DWORD size;
    return ps ? RuntimeHash(ps, true, &size) : 0;
}

// The shader's name in the dump log: the hash of its code as created, else as the runtime holds it. The
// first time a dump sees a shader, both are logged (and compared); its draws are counted for the list of
// the dump's shaders at its end.
static ULONGLONG DumpShaderHash(IUnknown* shader, bool pixel)
{
    if (!shader) return 0;
    EnterCriticalSection(&s_shaderLock);
    ShaderInfo* s = FindShader(shader, true);
    ShaderInfo seen = s ? *s : ShaderInfo{};
    if (s) s->draws++;
    LeaveCriticalSection(&s_shaderLock);
    if (s && seen.dump == s_dumpIndex) return seen.hash ? seen.hash : seen.runtimeHash;
    DWORD rsize = 0;
    ULONGLONG rh = RuntimeHash(shader, pixel, &rsize);
    const char* kind = pixel ? "pixel" : "vertex";
    if (!s)
        Log("dump pass %02d: %s shader %p = %016llx (%lu bytes, from the runtime; the shader table is full)", s_pass, kind, shader, rh,
            rsize);
    else if (!seen.hash)
        Log("dump pass %02d: %s shader %p = %016llx (%lu bytes, from the runtime: made past the hook)", s_pass, kind, shader, rh, rsize);
    else if (seen.hash != rh || seen.size != rsize)  // most likely a shader made past the hook at a released one's address
        Log("dump pass %02d: %s shader %p = %016llx (%lu bytes) as the runtime holds it; the one noted at this address was %016llx "
            "(%lu bytes)",
            s_pass, kind, shader, rh, rsize, seen.hash, seen.size);
    else
        Log("dump pass %02d: %s shader %p = %016llx (%lu bytes, the same in the runtime)", s_pass, kind, shader, rh, rsize);
    if (!s) return rh;
    if (rh && seen.hash != rh) seen.hash = 0;  // named by what the runtime holds from now on (kept if unreadable)
    EnterCriticalSection(&s_shaderLock);
    if (s->shader == shader) {
        s->hash = seen.hash;
        s->runtimeHash = rh;
        s->runtimeSize = rsize;
        s->dump = s_dumpIndex;
        s->draws = 1;
        s->pixel = pixel;
    }
    LeaveCriticalSection(&s_shaderLock);
    return seen.hash ? seen.hash : rh;
}

// at the end of a dump: every shader it saw with its draws
static void LogDumpShaders()
{
    if (!s_shaderLockReady || !s_shaders) return;
    int n = 0;
    EnterCriticalSection(&s_shaderLock);
    for (int i = 0; i < kShaderSlots; i++) {
        const ShaderInfo& s = s_shaders[i];
        if (!s.shader || s.dump != s_dumpIndex) continue;
        n++;
        Log("dump %lu: shader %s %016llx %p, %lu bytes, %lu draws%s", s_dumpIndex, s.pixel ? "ps" : "vs", s.hash ? s.hash : s.runtimeHash,
            s.shader, s.hash ? s.size : s.runtimeSize, s.draws,
            !s.hash ? " (from the runtime's copy)" : "");
    }
    LeaveCriticalSection(&s_shaderLock);
    Log("dump %lu: %d shaders, %d noted since the device was made", s_dumpIndex, n, s_shaderCount);
}

// ---------------------------------------------------------------- render targets as pictures (F9)

// A render target as two PNGs: the colour (float formats tone mapped x/(1+x) per channel, NaN as magenta)
// and, for formats with alpha, the alpha as grey (0..1, clamped), with each channel's range in the log.
static int FloatClass(float v)  // 0 finite, 1 infinite, 2 NaN
{
    DWORD b;
    memcpy(&b, &v, 4);
    if ((b & 0x7F800000) != 0x7F800000) return 0;
    return (b & 0x7FFFFF) ? 2 : 1;
}

static float HalfFloat(WORD h)  // IEEE half, with infinities and NaN
{
    DWORD sign = (DWORD)(h & 0x8000) << 16, exp = (h >> 10) & 31, man = h & 1023, bits;
    if (exp == 31) {
        bits = sign | 0x7F800000 | (man << 13);
    } else if (exp) {
        bits = sign | ((exp + 112) << 23) | (man << 13);
    } else if (!man) {
        bits = sign;
    } else {
        DWORD e = 113;
        while (!(man & 1024)) man <<= 1, e--;
        bits = sign | (e << 23) | ((man & 1023) << 13);
    }
    float f;
    memcpy(&f, &bits, 4);
    return f;
}

static bool FloatFormat(D3DFORMAT f)
{
    return f == D3DFMT_R16F || f == D3DFMT_G16R16F || f == D3DFMT_A16B16G16R16F || f == D3DFMT_R32F || f == D3DFMT_G32R32F ||
           f == D3DFMT_A32B32G32R32F;
}

static bool AlphaFormat(D3DFORMAT f)
{
    return f == D3DFMT_A8R8G8B8 || f == D3DFMT_A8B8G8R8 || f == D3DFMT_A2R10G10B10 || f == D3DFMT_A2B10G10R10 ||
           f == D3DFMT_A16B16G16R16 || f == D3DFMT_A16B16G16R16F || f == D3DFMT_A32B32G32R32F || f == D3DFMT_A8;
}

// one pixel of a row of a locked surface as r g b a (a = 1 without alpha), false for formats not read here
static bool DecodePixel(const BYTE* row, D3DFORMAT fmt, UINT x, float c[4])
{
    c[0] = c[1] = c[2] = 0.0f;
    c[3] = 1.0f;
    const DWORD p = (fmt == D3DFMT_R5G6B5 || fmt == D3DFMT_A8 || fmt == D3DFMT_L8 || fmt == D3DFMT_R16F) ? 0 : ((const DWORD*)row)[x];
    switch (fmt) {
    case D3DFMT_A8R8G8B8:
    case D3DFMT_X8R8G8B8:
        c[0] = ((p >> 16) & 255) / 255.0f, c[1] = ((p >> 8) & 255) / 255.0f, c[2] = (p & 255) / 255.0f;
        if (fmt == D3DFMT_A8R8G8B8) c[3] = (p >> 24) / 255.0f;
        return true;
    case D3DFMT_A8B8G8R8:
    case D3DFMT_X8B8G8R8:
        c[0] = (p & 255) / 255.0f, c[1] = ((p >> 8) & 255) / 255.0f, c[2] = ((p >> 16) & 255) / 255.0f;
        if (fmt == D3DFMT_A8B8G8R8) c[3] = (p >> 24) / 255.0f;
        return true;
    case D3DFMT_A2R10G10B10:
        c[0] = ((p >> 20) & 1023) / 1023.0f, c[1] = ((p >> 10) & 1023) / 1023.0f, c[2] = (p & 1023) / 1023.0f, c[3] = (p >> 30) / 3.0f;
        return true;
    case D3DFMT_A2B10G10R10:
        c[0] = (p & 1023) / 1023.0f, c[1] = ((p >> 10) & 1023) / 1023.0f, c[2] = ((p >> 20) & 1023) / 1023.0f, c[3] = (p >> 30) / 3.0f;
        return true;
    case D3DFMT_G16R16:
        c[0] = (p & 0xFFFF) / 65535.0f, c[1] = (p >> 16) / 65535.0f;
        return true;
    case D3DFMT_A16B16G16R16: {
        const WORD* w = (const WORD*)row + x * 4;
        for (int i = 0; i < 4; i++) c[i] = w[i] / 65535.0f;
        return true;
    }
    case D3DFMT_A16B16G16R16F: {
        const WORD* w = (const WORD*)row + x * 4;
        for (int i = 0; i < 4; i++) c[i] = HalfFloat(w[i]);
        return true;
    }
    case D3DFMT_G16R16F:
        c[0] = HalfFloat((WORD)(p & 0xFFFF)), c[1] = HalfFloat((WORD)(p >> 16));
        return true;
    case D3DFMT_R16F:
        c[0] = HalfFloat(((const WORD*)row)[x]);
        return true;
    case D3DFMT_R32F:
        c[0] = ((const float*)row)[x];
        return true;
    case D3DFMT_G32R32F:
        c[0] = ((const float*)row)[x * 2], c[1] = ((const float*)row)[x * 2 + 1];
        return true;
    case D3DFMT_A32B32G32R32F:
        for (int i = 0; i < 4; i++) c[i] = ((const float*)row)[x * 4 + i];
        return true;
    case D3DFMT_R5G6B5: {
        WORD w = ((const WORD*)row)[x];
        c[0] = (w >> 11) / 31.0f, c[1] = ((w >> 5) & 63) / 63.0f, c[2] = (w & 31) / 31.0f;
        return true;
    }
    case D3DFMT_A8:
        c[3] = row[x] / 255.0f;
        return true;
    case D3DFMT_L8:
        c[0] = c[1] = c[2] = row[x] / 255.0f;
        return true;
    default:
        return false;
    }
}

static BYTE ToByte(float v, bool tone)
{
    if (FloatClass(v) == 1) return v > 0 ? 255 : 0;
    if (v <= 0.0f) return 0;
    if (tone) v = v / (1.0f + v);
    return v >= 1.0f ? 255 : (BYTE)(v * 255.0f + 0.5f);
}

// sys: the target's system memory copy; out: an X8R8G8B8 system memory surface of its size
static void WriteTargetPngs(IDirect3DSurface9* sys, IDirect3DSurface9* out, const D3DSURFACE_DESC& d, const char* name)
{
    D3DXSaveSurfaceToFileA_t save = D3DXSave();
    D3DLOCKED_RECT in;
    if (FAILED(sys->LockRect(&in, NULL, D3DLOCK_READONLY))) {
        Log("dump %s: the copy cannot be locked, skipped", name);
        return;
    }
    float c[4];
    if (!DecodePixel((const BYTE*)in.pBits, d.Format, 0, c)) {
        sys->UnlockRect();
        Log("dump %s: format %u is not read here, skipped", name, d.Format);
        return;
    }
    bool tone = FloatFormat(d.Format), alpha = AlphaFormat(d.Format);
    double sum[4] = {};
    float lo[4] = { 3.4e38f, 3.4e38f, 3.4e38f, 3.4e38f }, hi[4] = { -3.4e38f, -3.4e38f, -3.4e38f, -3.4e38f };
    DWORD nan = 0, inf = 0, finite[4] = {};
    for (int pass = 0; pass < (alpha ? 2 : 1); pass++) {
        D3DLOCKED_RECT o;
        if (FAILED(out->LockRect(&o, NULL, 0))) {
            Log("dump %s: the picture cannot be locked, skipped", name);
            break;
        }
        for (UINT y = 0; y < d.Height; y++) {
            const BYTE* row = (const BYTE*)in.pBits + (size_t)y * in.Pitch;
            DWORD* dst = (DWORD*)((BYTE*)o.pBits + (size_t)y * o.Pitch);
            for (UINT x = 0; x < d.Width; x++) {
                DecodePixel(row, d.Format, x, c);
                int cls[4] = { FloatClass(c[0]), FloatClass(c[1]), FloatClass(c[2]), FloatClass(c[3]) };
                if (!pass) {
                    for (int i = 0; i < 4; i++) {
                        if (cls[i] == 2) nan++;
                        else if (cls[i] == 1) inf++;
                        else {
                            sum[i] += c[i];
                            finite[i]++;
                            if (c[i] < lo[i]) lo[i] = c[i];
                            if (c[i] > hi[i]) hi[i] = c[i];
                        }
                    }
                    if (cls[0] == 2 || cls[1] == 2 || cls[2] == 2)
                        dst[x] = 0xFFFF00FF;
                    else
                        dst[x] = 0xFF000000 | (DWORD)ToByte(c[0], tone) << 16 | (DWORD)ToByte(c[1], tone) << 8 | ToByte(c[2], tone);
                } else {
                    BYTE a = ToByte(c[3], false);
                    dst[x] = cls[3] == 2 ? 0xFFFF00FF : 0xFF000000 | (DWORD)a << 16 | (DWORD)a << 8 | a;
                }
            }
        }
        out->UnlockRect();
        char path[MAX_PATH];
        _snprintf(path, sizeof(path), "%s\\%s%s.png", s_dumpDir, name, pass ? "_alpha" : "");
        path[sizeof(path) - 1] = 0;
        HRESULT hr = save ? save(path, 3 /* D3DXIFF_PNG */, out, NULL, NULL) : E_FAIL;
        if (FAILED(hr)) Log("dump %s: saving %s failed (%08lx)", name, path, hr);
    }
    sys->UnlockRect();
    double mean[4];
    for (int i = 0; i < 4; i++) {
        mean[i] = finite[i] ? sum[i] / finite[i] : 0.0;
        if (!finite[i]) lo[i] = hi[i] = 0.0f;
    }
    Log("dump %s: r %.4g..%.4g mean %.4g, g %.4g..%.4g mean %.4g, b %.4g..%.4g mean %.4g, a %.4g..%.4g mean %.4g; %lu NaN, %lu Inf values%s",
        name, lo[0], hi[0], mean[0], lo[1], hi[1], mean[1], lo[2], hi[2], mean[2], lo[3], hi[3], mean[3], nan, inf,
        tone ? " (picture tone mapped x/(1+x))" : "");
}

// a render target saved through a system memory copy (a multisampled one is resolved into a plain target
// of its own first); only copies are made, the device's state stays as the game set it
static void SaveTarget(IDirect3DDevice9* dev, IDirect3DSurface9* surf, const char* what, DWORD index)
{
    D3DSURFACE_DESC d;
    if (!surf || FAILED(surf->GetDesc(&d))) return;
    char name[128];
    _snprintf(name, sizeof(name), "f%lu_%02d_%s_rt%lu_%ux%u_fmt%u", s_dumpIndex, s_pass, what, index, d.Width, d.Height, d.Format);
    name[sizeof(name) - 1] = 0;
    // a copy and a picture of a target above 4K (8K internal resolution, scaled shadow maps) take 400 MB and more
    // at once in a 32-bit process near its limit, where the game's own allocations would then fail
    if ((ULONGLONG)d.Width * d.Height > 3840ull * 2160ull) {
        Log("dump %s: skipped, larger than 3840x2160", name);
        return;
    }
    IDirect3DSurface9 *resolved = NULL, *sys = NULL, *out = NULL, *src = surf;
    HRESULT hr = D3D_OK;
    const char* step = "";
    if (d.MultiSampleType != D3DMULTISAMPLE_NONE) {
        step = "resolving the multisampled target";
        hr = dev->CreateRenderTarget(d.Width, d.Height, d.Format, D3DMULTISAMPLE_NONE, 0, FALSE, &resolved, NULL);
        if (SUCCEEDED(hr)) hr = s_origStretchRect(dev, surf, NULL, resolved, NULL, D3DTEXF_NONE);
        src = resolved;
    }
    if (SUCCEEDED(hr)) {
        step = "the system memory copy";
        hr = dev->CreateOffscreenPlainSurface(d.Width, d.Height, d.Format, D3DPOOL_SYSTEMMEM, &sys, NULL);
    }
    if (SUCCEEDED(hr)) hr = dev->GetRenderTargetData(src, sys);
    if (SUCCEEDED(hr)) {
        step = "the picture";
        hr = dev->CreateOffscreenPlainSurface(d.Width, d.Height, D3DFMT_X8R8G8B8, D3DPOOL_SYSTEMMEM, &out, NULL);
    }
    if (FAILED(hr))
        Log("dump %s: skipped, %s failed (%08lx), multisample %d, usage %lx", name, step, hr, d.MultiSampleType, d.Usage);
    else
        WriteTargetPngs(sys, out, d, name);
    if (out) out->Release();
    if (sys) sys->Release();
    if (resolved) resolved->Release();
}

// ---------------------------------------------------------------- draws of the dumped frame (F9)

// Each draw is logged with its primitives, its shaders (by hash), the bound render targets and the blend,
// depth, stencil, alpha test, cull and sRGB states. A draw whose pixel shader is in DumpWatchPS ([Debug])
// is a watched one: for the first 4 of the frame every bound render target is saved right before and
// right after it, with its textures, samplers and shader constants in the log. The targets drawn into by
// a pass are saved at its end (RT1-3, and RT0 with them for a pass with more than one target; RT0 alone is
// the JPG of EndPass).
static int s_drawLines;     // draw lines in this dump
static int s_watchCount;    // watched draws in this dump
static bool s_rtUsed[4];    // drawn into since it was saved or bound
static bool s_passMrt;      // the pass drew into more than one target
static int s_constLines;    // shader constant lines in this dump (LogConstants)

static void LogShaderConstants(IDirect3DDevice9* dev, bool pixel, bool vertex);
static void SaveShader(IUnknown* shader, bool pixel);

static const char* PrimName(D3DPRIMITIVETYPE t)
{
    switch (t) {
    case D3DPT_POINTLIST: return "points";
    case D3DPT_LINELIST: return "lines";
    case D3DPT_LINESTRIP: return "linestrip";
    case D3DPT_TRIANGLELIST: return "trilist";
    case D3DPT_TRIANGLESTRIP: return "tristrip";
    case D3DPT_TRIANGLEFAN: return "trifan";
    default: return "?";
    }
}

// vertices (or indices) a draw of that many primitives reads
static UINT PrimVertices(D3DPRIMITIVETYPE t, UINT prims)
{
    switch (t) {
    case D3DPT_LINELIST: return prims * 2;
    case D3DPT_LINESTRIP: return prims + 1;
    case D3DPT_TRIANGLELIST: return prims * 3;
    case D3DPT_TRIANGLESTRIP:
    case D3DPT_TRIANGLEFAN: return prims + 2;
    default: return prims;
    }
}

static bool WatchedPS(ULONGLONG h)
{
    for (int i = 0; i < g_cfg.dumpWatchCount; i++)
        if (g_cfg.dumpWatchPS[i] == h) return true;
    return false;
}

static void LogDumpLegend()
{
    Log("dump %lu: draw lines: blend = ALPHABLENDENABLE SRCBLEND,DESTBLEND op BLENDOP; alpha = SEPARATEALPHABLENDENABLE "
        "SRCBLENDALPHA,DESTBLENDALPHA op BLENDOPALPHA; cw = COLORWRITEENABLE 0-3; z = ZENABLE write ZWRITEENABLE func ZFUNC; "
        "stencil = STENCILENABLE func ref; atest = ALPHATESTENABLE ref func; cull; srgbw = SRGBWRITEENABLE",
        s_dumpIndex);
    Log("dump %lu: D3DBLEND 1 zero 2 one 3 srccolor 4 invsrccolor 5 srcalpha 6 invsrcalpha 7 destalpha 8 invdestalpha 9 destcolor "
        "10 invdestcolor 11 srcalphasat 14 blendfactor; D3DBLENDOP 1 add 2 subtract 3 revsubtract 4 min 5 max; D3DCMP 1 never 2 less "
        "3 equal 4 lessequal 5 greater 6 notequal 7 greaterequal 8 always; cull 1 none 2 cw 3 ccw",
        s_dumpIndex);
    if (!g_cfg.dumpWatchCount) {
        Log("dump %lu: no watched pixel shaders ([Debug] DumpWatchPS)", s_dumpIndex);
        return;
    }
    char list[16 * 18 + 1];
    int n = 0;
    for (int i = 0; i < g_cfg.dumpWatchCount; i++) n += _snprintf(list + n, sizeof(list) - n, "%s%016llx", i ? "," : "", g_cfg.dumpWatchPS[i]);
    Log("dump %lu: watched pixel shaders %s (the first 4 of their draws)", s_dumpIndex, list);
}

// one draw: its line in the log, the targets it draws into noted; returns whether it is a watched one
static bool LogDraw(IDirect3DDevice9* dev, const char* call, D3DPRIMITIVETYPE type, UINT prims, UINT verts, const char* extra)
{
    IDirect3DVertexShader9* vs = NULL;
    IDirect3DPixelShader9* ps = NULL;
    dev->GetVertexShader(&vs);
    dev->GetPixelShader(&ps);
    ULONGLONG vh = DumpShaderHash(vs, false), ph = DumpShaderHash(ps, true);
    if (vs) vs->Release();
    if (ps) ps->Release();
    char rts[160];
    int n = 0;
    for (DWORD i = 0; i < 4; i++) {
        IDirect3DSurface9* s = NULL;
        D3DSURFACE_DESC d = {};
        if (SUCCEEDED(dev->GetRenderTarget(i, &s)) && s) {
            s->GetDesc(&d);
            s_rtUsed[i] = true;
            if (i) s_passMrt = true;
            s->Release();
        }
        n += _snprintf(rts + n, sizeof(rts) - n, s ? "%s%p:%u" : "%s-", i ? " " : "", s, d.Format);
    }
    static const D3DRENDERSTATETYPE kStates[] = {
        D3DRS_ALPHABLENDENABLE, D3DRS_SRCBLEND, D3DRS_DESTBLEND, D3DRS_BLENDOP, D3DRS_SEPARATEALPHABLENDENABLE, D3DRS_SRCBLENDALPHA,
        D3DRS_DESTBLENDALPHA, D3DRS_BLENDOPALPHA, D3DRS_BLENDFACTOR, D3DRS_COLORWRITEENABLE, D3DRS_COLORWRITEENABLE1,
        D3DRS_COLORWRITEENABLE2, D3DRS_COLORWRITEENABLE3, D3DRS_ZENABLE, D3DRS_ZWRITEENABLE, D3DRS_ZFUNC, D3DRS_STENCILENABLE,
        D3DRS_STENCILFUNC, D3DRS_STENCILREF, D3DRS_ALPHATESTENABLE, D3DRS_ALPHAREF, D3DRS_ALPHAFUNC, D3DRS_CULLMODE,
        D3DRS_SRGBWRITEENABLE,
    };
    DWORD v[sizeof(kStates) / sizeof(kStates[0])] = {};
    for (int i = 0; i < (int)(sizeof(kStates) / sizeof(kStates[0])); i++) dev->GetRenderState(kStates[i], &v[i]);
    bool watch = ph && WatchedPS(ph) && s_watchCount < 4;
    if (watch || s_drawLines++ < 30000)
        Log("dump pass %02d: draw %lu %s %s %u prims %u verts%s, vs %016llx ps %016llx%s, rt %s, blend %lu %lu,%lu op %lu, alpha %lu "
            "%lu,%lu op %lu, factor %08lx, cw %lx %lx %lx %lx, z %lu write %lu func %lu, stencil %lu func %lu ref %lu, atest %lu ref %lu "
            "func %lu, cull %lu, srgbw %lu",
            s_pass, s_passDraws, call, PrimName(type), prims, verts, extra, vh, ph, watch ? " WATCHED" : "", rts, v[0], v[1], v[2], v[3],
            v[4], v[5], v[6], v[7], v[8], v[9], v[10], v[11], v[12], v[13], v[14], v[15], v[16], v[17], v[18], v[19], v[20], v[21],
            v[22], v[23]);
    return watch;
}

// a watched draw: every bound render target before (with the draw's inputs) or after it
static bool ScaledShadow(IDirect3DSurface9* s);
static void WatchDraw(IDirect3DDevice9* dev, int watch, bool after)
{
    char what[24];
    _snprintf(what, sizeof(what), "w%d_%s", watch, after ? "after" : "before");
    what[sizeof(what) - 1] = 0;
    Log("dump pass %02d: watched draw %d (draw %lu of the pass), render targets %s it", s_pass, watch, after ? s_passDraws - 1 : s_passDraws,
        after ? "after" : "before");
    if (!after) {
        IDirect3DSurface9* ds = NULL;
        dev->GetDepthStencilSurface(&ds);
        char desc[128];
        DescribeSurface(ds, desc);
        if (ds) ds->Release();
        D3DVIEWPORT9 vp = {};
        dev->GetViewport(&vp);
        Log("dump pass %02d:   depth stencil %s, viewport %lu,%lu %lux%lu z %.3f-%.3f", s_pass, desc, vp.X, vp.Y, vp.Width, vp.Height,
            vp.MinZ, vp.MaxZ);
        for (DWORD stage = 0; stage < 16; stage++) {
            IDirect3DBaseTexture9* t = NULL;
            if (FAILED(dev->GetTexture(stage, &t)) || !t) continue;
            D3DSURFACE_DESC d = {};
            if (t->GetType() == D3DRTYPE_TEXTURE) ((IDirect3DTexture9*)t)->GetLevelDesc(0, &d);
            else if (t->GetType() == D3DRTYPE_CUBETEXTURE) ((IDirect3DCubeTexture9*)t)->GetLevelDesc(0, &d);
            DWORD s[8] = {};
            const D3DSAMPLERSTATETYPE kinds[8] = { D3DSAMP_MINFILTER, D3DSAMP_MAGFILTER, D3DSAMP_MIPFILTER, D3DSAMP_ADDRESSU,
                                                   D3DSAMP_ADDRESSV, D3DSAMP_SRGBTEXTURE, D3DSAMP_MAXMIPLEVEL, D3DSAMP_BORDERCOLOR };
            for (int i = 0; i < 8; i++) dev->GetSamplerState(stage, kinds[i], &s[i]);
            Log("dump pass %02d:   stage %lu texture %p type %d %ux%u fmt %u usage %lx levels %lu, filter %lu/%lu/%lu, address %lu/%lu, "
                "srgb %lu, max mip %lu, border %08lx",
                s_pass, stage, t, t->GetType(), d.Width, d.Height, d.Format, d.Usage, t->GetLevelCount(), s[0], s[1], s[2], s[3], s[4], s[5],
                s[6], s[7]);
            t->Release();
        }
        int constLines = s_constLines;  // a watched draw's constants are logged whatever the survey logged before
        s_constLines = 0;
        LogShaderConstants(dev, true, true);
        s_constLines = constLines;
        IDirect3DVertexShader9* vs = NULL;
        IDirect3DPixelShader9* ps = NULL;
        dev->GetVertexShader(&vs);
        dev->GetPixelShader(&ps);
        SaveShader(vs, false);
        SaveShader(ps, true);
        if (vs) vs->Release();
        if (ps) ps->Release();
    }
    for (DWORD i = 0; i < 4; i++) {
        IDirect3DSurface9* s = NULL;
        if (SUCCEEDED(dev->GetRenderTarget(i, &s)) && s) {
            if (!ScaledShadow(s)) SaveTarget(dev, s, what, i);  // the scaled shadow colour target: huge, never written
            s->Release();
        }
    }
}

// the end of a pass for render target index: saved if it was drawn into
static void SaveUsedTarget(IDirect3DDevice9* dev, DWORD index, IDirect3DSurface9* surf)
{
    if (!s_rtUsed[index]) return;
    s_rtUsed[index] = false;
    if (surf) SaveTarget(dev, surf, "end", index);
}

static void ShadowPassStart(IDirect3DDevice9* dev);

// at the first draw into a target: what it is and what the pass reads
static void DumpPassStart(IDirect3DDevice9* dev)
{
    IDirect3DSurface9* rt = NULL;
    dev->GetRenderTarget(0, &rt);
    char desc[128];
    DescribeSurface(rt, desc);
    if (rt) rt->Release();
    D3DVIEWPORT9 vp = {};
    dev->GetViewport(&vp);
    DWORD scissor = 0;
    dev->GetRenderState(D3DRS_SCISSORTESTENABLE, &scissor);
    RECT sr = {};
    dev->GetScissorRect(&sr);
    IDirect3DPixelShader9* ps = NULL;
    dev->GetPixelShader(&ps);
    if (ps) ps->Release();
    Log("dump pass %02d: target %s, viewport %lu,%lu %lux%lu, scissor %lu (%ld,%ld-%ld,%ld), pixel shader %p", s_pass, desc, vp.X,
        vp.Y, vp.Width, vp.Height, scissor, sr.left, sr.top, sr.right, sr.bottom, ps);
    for (DWORD stage = 0; stage < 8; stage++) {
        IDirect3DBaseTexture9* t = NULL;
        if (FAILED(dev->GetTexture(stage, &t)) || !t) continue;
        D3DSURFACE_DESC d = {};
        if (t->GetType() == D3DRTYPE_TEXTURE) ((IDirect3DTexture9*)t)->GetLevelDesc(0, &d);
        DWORD u = 0, v = 0, mag = 0;
        dev->GetSamplerState(stage, D3DSAMP_ADDRESSU, &u);
        dev->GetSamplerState(stage, D3DSAMP_ADDRESSV, &v);
        dev->GetSamplerState(stage, D3DSAMP_MAGFILTER, &mag);
        Log("dump pass %02d:   stage %lu texture %p %ux%u fmt %u usage %lx, address %lu/%lu, filter %lu", s_pass, stage, t, d.Width,
            d.Height, d.Format, d.Usage, u, v, mag);
        t->Release();
    }
    ShadowPassStart(dev);
}

static void ShadowDrawCheck(IDirect3DDevice9* dev);

// a draw of the dumped frame: logged (LogDraw); returns the watch number (1-4) of a watched one, whose
// targets are then saved as they are before it (and by the hook after it)
static int CountDraw(IDirect3DDevice9* dev, const char* call, D3DPRIMITIVETYPE type, UINT prims, UINT verts, const char* extra)
{
    if (!s_passDraws) DumpPassStart(dev);
    ShadowDrawCheck(dev);
    int watch = LogDraw(dev, call, type, prims, verts, extra) ? ++s_watchCount : 0;
    if (watch) WatchDraw(dev, watch, false);
    s_passDraws++;
    return watch;
}

void DumpMark(const char* what)
{
    if (s_dumping) Log("dump pass %02d: -- %s (after %lu draws)", s_pass, what, s_passDraws);
}

// GlassFix=1: around a draw of a glass pixel shader, the blend change of glass.cpp (when its states match);
// any other draw costs the test of g_glassBound. Put back when the hook returns, after the dump's captures.
struct GlassScope {
    IDirect3DDevice9* dev;
    GlassSaved saved;
    bool on;
    GlassScope(IDirect3DDevice9* d, const char* call, UINT prims) : dev(d), on(g_glassBound && GlassBegin(d, &saved, call, prims)) {}
    ~GlassScope()
    {
        if (on) GlassEnd(dev, &saved);
    }
    GlassScope(const GlassScope&) = delete;
    GlassScope& operator=(const GlassScope&) = delete;
};

// the draw hooks only count outside a dump
static HRESULT STDMETHODCALLTYPE Hook_DrawPrimitive(IDirect3DDevice9* dev, D3DPRIMITIVETYPE t, UINT start, UINT prims)
{
    s_drawsSeen++;
    GlassScope glass(dev, "DP", prims);
    if (!s_dumping) return s_origDrawPrimitive(dev, t, start, prims);
    char extra[48];
    _snprintf(extra, sizeof(extra), " (from vertex %u)", start);
    extra[sizeof(extra) - 1] = 0;
    int watch = CountDraw(dev, "DP", t, prims, PrimVertices(t, prims), extra);
    HRESULT hr = s_origDrawPrimitive(dev, t, start, prims);
    if (watch) WatchDraw(dev, watch, true);
    return hr;
}

static HRESULT STDMETHODCALLTYPE Hook_DrawIndexedPrimitive(IDirect3DDevice9* dev, D3DPRIMITIVETYPE t, INT base, UINT minIndex, UINT verts,
                                                           UINT start, UINT prims)
{
    s_drawsSeen++;
    GlassScope glass(dev, "DIP", prims);
    if (!s_dumping) return s_origDrawIndexedPrimitive(dev, t, base, minIndex, verts, start, prims);
    char extra[96];
    _snprintf(extra, sizeof(extra), " (base %d, vertices from %u, %u indices from %u)", base, minIndex, PrimVertices(t, prims), start);
    extra[sizeof(extra) - 1] = 0;
    int watch = CountDraw(dev, "DIP", t, prims, verts, extra);
    HRESULT hr = s_origDrawIndexedPrimitive(dev, t, base, minIndex, verts, start, prims);
    if (watch) WatchDraw(dev, watch, true);
    return hr;
}

static HRESULT STDMETHODCALLTYPE Hook_DrawPrimitiveUP(IDirect3DDevice9* dev, D3DPRIMITIVETYPE t, UINT prims, const void* data, UINT stride)
{
    s_drawsSeen++;
    GlassScope glass(dev, "DPUP", prims);
    if (!s_dumping) return s_origDrawPrimitiveUP(dev, t, prims, data, stride);
    int watch = CountDraw(dev, "DPUP", t, prims, PrimVertices(t, prims), "");
    HRESULT hr = s_origDrawPrimitiveUP(dev, t, prims, data, stride);
    if (watch) WatchDraw(dev, watch, true);
    return hr;
}

static HRESULT STDMETHODCALLTYPE Hook_DrawIndexedPrimitiveUP(IDirect3DDevice9* dev, D3DPRIMITIVETYPE t, UINT minIndex, UINT verts, UINT prims,
                                                             const void* idx, D3DFORMAT fmt, const void* data, UINT stride)
{
    s_drawsSeen++;
    GlassScope glass(dev, "DIPUP", prims);
    if (!s_dumping) return s_origDrawIndexedPrimitiveUP(dev, t, minIndex, verts, prims, idx, fmt, data, stride);
    char extra[64];
    _snprintf(extra, sizeof(extra), " (vertices from %u, %u indices)", minIndex, PrimVertices(t, prims));
    extra[sizeof(extra) - 1] = 0;
    int watch = CountDraw(dev, "DIPUP", t, prims, verts, extra);
    HRESULT hr = s_origDrawIndexedPrimitiveUP(dev, t, minIndex, verts, prims, idx, fmt, data, stride);
    if (watch) WatchDraw(dev, watch, true);
    return hr;
}

static bool ScaledShadow(IDirect3DSurface9* s);

static void EndPass(IDirect3DDevice9* dev, const char* why)
{
    if (s_passDraws) {
        IDirect3DSurface9* rt = NULL;
        if (SUCCEEDED(dev->GetRenderTarget(0, &rt)) && rt) {
            Log("dump pass %02d: %lu draws, ends (%s)", s_pass, s_passDraws, why);
            if (!ScaledShadow(rt)) {  // the scaled shadow colour target is never written
                DumpSurface(dev, rt, "target");
                if (s_passMrt) SaveUsedTarget(dev, 0, rt);  // with alpha, next to the pass's other targets
            }
            rt->Release();
        }
        for (DWORD i = 1; i < 4; i++) {  // the pass's other targets, as far as they are still bound
            IDirect3DSurface9* s = NULL;
            if (s_rtUsed[i] && SUCCEEDED(dev->GetRenderTarget(i, &s)) && s) {
                SaveUsedTarget(dev, i, s);
                s->Release();
            }
        }
        s_pass++;
    }
    s_passDraws = 0;
    s_passMrt = false;
    memset(s_rtUsed, 0, sizeof(s_rtUsed));
}

// The full screen passes (bloom and tone mapping, motion blur, depth of field, colour grading ...) all
// draw through one helper (0x511BA0) that copies a quad template ([[0xD67758]+4], 4 vertices of 7
// floats: position xyz, texture coordinates) and moves it by half a pixel plus a fixed 0.0005 up and
// 0.00015 left in clip space. The fixed part is a fraction of a pixel at the resolutions the port was
// made for, but at graphics quality Very High on a 4K screen the passes render at 7680x4320, where it
// adds up to more than a pixel: every pass moves the picture up by a row and leaves its bottom row
// unwritten, so whatever was drawn there once stays (a line at the bottom of the screen). For targets
// above 2160 rows (3840 columns) the template is moved back by the part of the fixed offset that goes
// beyond what it is at 2160 rows (3840 columns), so it never exceeds the fraction of a pixel it is at
// native 4K. Only the template's position values are written; below that size nothing changes.
static float s_quadOrigY[4], s_quadOrigX[4], s_quadSetY[4], s_quadSetX[4];
static float* s_quad;

static void FitQuadOffset(IDirect3DSurface9* surf)
{
    D3DSURFACE_DESC d;
    if (!KnownBuild() || !surf || FAILED(surf->GetDesc(&d))) return;  // other builds keep other data there
    BYTE* holder = *(BYTE**)G(0x00D67758);
    float* quad = holder ? *(float**)(holder + 4) : NULL;
    if (!quad || IsBadReadPtr(quad, 0x70)) return;
    // not inside the executable's code or constants
    if ((DWORD)quad >= G(0x00401000) && (DWORD)quad < G(0x00CF5000)) return;
    if (quad != s_quad) {
        for (int i = 0; i < 4; i++) {
            float x = quad[i * 7], y = quad[i * 7 + 1];
            if (x < -1.01f || x > 1.01f || y < -1.01f || y > 1.01f) {
                static bool logged;
                if (!logged) Log("full screen quad template not recognised (%.4f %.4f)", x, y);
                logged = true;
                return;
            }
            s_quadOrigX[i] = s_quadSetX[i] = x;
            s_quadOrigY[i] = s_quadSetY[i] = y;
        }
        s_quad = quad;
        Log("full screen quad template at %p: %.4f %.4f / %.4f %.4f / %.4f %.4f / %.4f %.4f", quad, quad[0], quad[1], quad[7], quad[8],
            quad[14], quad[15], quad[21], quad[22]);
    }
    float dy = d.Height > 2160 ? 0.0005f * (1.0f - 2160.0f / d.Height) : 0.0f;
    float dx = d.Width > 3840 ? 0.00015f * (1.0f - 3840.0f / d.Width) : 0.0f;
    for (int i = 0; i < 4; i++) {
        float* x = &quad[i * 7];
        float* y = &quad[i * 7 + 1];
        if (*x != s_quadSetX[i]) s_quadOrigX[i] = *x;  // the game wrote it meanwhile
        if (*y != s_quadSetY[i]) s_quadOrigY[i] = *y;
        s_quadSetX[i] = s_quadOrigX[i] + dx;
        s_quadSetY[i] = s_quadOrigY[i] - dy;
        if (*x != s_quadSetX[i]) *x = s_quadSetX[i];
        if (*y != s_quadSetY[i]) *y = s_quadSetY[i];
    }
    static bool logged;
    if ((dx || dy) && !logged) {
        logged = true;
        Log("full screen passes at %ux%u: quad offset reduced by %.6f up, %.6f left", d.Width, d.Height, dy, dx);
    }
}

// ---------------------------------------------------------------- shadow map resolution (ShadowResolution)

// The sun shadows go into one depth texture of 1024x3072 (INTZ): three cascades of 1024x1024 one above the
// other, drawn through viewports at y = 0, 1024 and 2048, with a colour target of the same size bound that
// is never written (colour writes off). The game never asks either for its size, and its shaders find a
// cascade and filter it in texture coordinates (0 to 1), so the map can be larger: both are created
// ShadowResolution times as wide and high, and while the colour target is render target 0 the viewports,
// scissor rects and clear rects the game sets in its 1024x3072 units are scaled with them. The soft edge
// keeps its width and is sampled finer. Only the creation calls and those rectangles change; the game's
// code and data are untouched.
// Both targets must keep the same size: the factor is lowered to what the device's largest texture
// allows, and once a large one cannot be made (the game makes the colour target first), every shadow
// target from then on is made at the game's size and nothing is scaled, so the shadows are as the game's.
static const UINT kShadowW = 1024, kShadowH = 3072;
static UINT s_shadowFactor = 1;  // set when the device is made
static bool s_shadowFailed;      // a large shadow target could not be made
static bool s_shadowRt;          // render target 0 is the scaled shadow colour target

static void ShadowFactorFor(IDirect3DDevice9* dev)
{
    s_shadowFactor = (UINT)g_cfg.shadowResolution;
    D3DCAPS9 caps;
    if (s_shadowFactor > 1 && SUCCEEDED(dev->GetDeviceCaps(&caps)))
        while (s_shadowFactor > 1 && (kShadowW * s_shadowFactor > caps.MaxTextureWidth || kShadowH * s_shadowFactor > caps.MaxTextureHeight))
            s_shadowFactor /= 2;
    if (s_shadowFactor != (UINT)g_cfg.shadowResolution)
        Log("shadow maps: %ux resolution is beyond this device's largest texture, %ux instead", g_cfg.shadowResolution, s_shadowFactor);
}

// the game's choice of depth format for it varies by device (INTZ, RAWZ, DF24, DF16 or D24S8)
static bool ShadowAtlasRequest(UINT w, UINT h, UINT levels, DWORD usage, D3DFORMAT fmt, D3DPOOL pool)
{
    return s_shadowFactor > 1 && !s_shadowFailed && w == kShadowW && h == kShadowH && levels == 1 && pool == D3DPOOL_DEFAULT &&
           (usage == D3DUSAGE_DEPTHSTENCIL || (usage == D3DUSAGE_RENDERTARGET && fmt == D3DFMT_A8R8G8B8));
}

static bool ScaledShadow(IDirect3DSurface9* s)
{
    D3DSURFACE_DESC d;
    UINT f = s_shadowFactor;
    return f > 1 && !s_shadowFailed && s && SUCCEEDED(s->GetDesc(&d)) && d.Width == kShadowW * f && d.Height == kShadowH * f;
}

// a rectangle in the game's units (inside 1024x3072) while the scaled target is bound; one already beyond
// that (read back from the device and set again) stays as it is
static bool ScaleShadowRect(LONG& x0, LONG& y0, LONG& x1, LONG& y1)
{
    if (!s_shadowRt || x0 < 0 || y0 < 0 || x1 > (LONG)kShadowW || y1 > (LONG)kShadowH) return false;
    LONG f = (LONG)s_shadowFactor;
    x0 *= f, y0 *= f, x1 *= f, y1 *= f;
    return true;
}

// ---------------------------------------------------------------- 3D HUD resolution (HudResolution)

// Single-player draws the lap and position text and power bar into HUD_pass at 512x288. Split screen
// uses HUD_pass at 256x128 for the power bar and draws the text directly into the scene.
// Scale the color and depth together, with their viewport/scissor/clear rects. The glyph atlas is
// upgraded even when the HUD target stays at 1x, so split screen's full-size text gets the same colors as single player.
// HudResolution=0 (auto) picks 2x up to 1080p effective 16:9 height (avoids bilinear minification shimmer on
// the 1-mip texture at 720p) and 4x above 1080p (1440p, ultrawide, 4K), plus 4x (1024x512) in split screen.
static bool s_hudReady;                  // exe verified and GFxMovieRoot::SetViewport hook active
static bool s_hudScaling;                // a size above 1x is wanted and all required D3D hooks are installed
static bool s_hudAllocFailed;            // transient scaled target allocation failure (cleared on Reset)
static bool s_hudFontCacheFailed;        // permanent font-cache ABI/vtable/fault failure (not cleared on Reset)
static bool s_hudRt;                     // render target 0 is a tagged scaled HUD colour target
static volatile LONG s_hudRtDirty;       // slot 37 repatched: refresh s_hudRt from the device on the render thread
static UINT s_hudBaseW, s_hudBaseH;      // stock dimensions (512x288 single player, 256x128 split screen)
static UINT s_hudSurfFactor = 1;         // active factor of bound HUD colour target (2 or 4)
static UINT s_hudMaxTexW, s_hudMaxTexH;  // device caps from CreateDevice
static UINT s_hudScrW, s_hudScrH;        // back buffer size (for HudResolution=0 auto)
static IDirect3DSurface9* s_hudPendingDepth;  // pre-allocated scaled hud_depth staged with hud_color
static UINT s_hudPendingW, s_hudPendingH, s_hudPendingFactor;
static D3DFORMAT s_hudPendingFmt;
static D3DMULTISAMPLE_TYPE s_hudPendingMs;
static DWORD s_hudPendingQ;
static BOOL s_hudPendingDiscard;

// private-data tag attached to each scaled HUD_pass/hud_color level-0 surface so identity matches D3D lifetime
// {6A2C7E1B-9F34-4B8E-A1D2-7C5E8F9034B2}
static const GUID kHudSurfGuid = { 0x6a2c7e1b, 0x9f34, 0x4b8e, { 0xa1, 0xd2, 0x7c, 0x5e, 0x8f, 0x90, 0x34, 0xb2 } };
static const DWORD kHudTagMagic = 0x48554454u;  // "HUDT"
struct HudSurfTag { DWORD magic; UINT baseW, baseH, factor; };

struct HudGViewport { int bufW, bufH, left, top, w, h, scL, scT, scW, scH; float scale, aspect; unsigned flags; };
typedef void(__thiscall* HudGfxSetViewport_t)(void*, const HudGViewport*);
static HudGfxSetViewport_t s_origHudGfxSetViewport;
static bool s_hudUiHooked;

static void HudReleasePendingDepth()
{
    if (s_hudPendingDepth) {
        s_hudPendingDepth->Release();
        s_hudPendingDepth = NULL;
    }
    s_hudPendingW = s_hudPendingH = 0;
    s_hudPendingFactor = 1;
    s_hudPendingFmt = D3DFMT_UNKNOWN;
    s_hudPendingMs = D3DMULTISAMPLE_NONE;
    s_hudPendingQ = 0;
    s_hudPendingDiscard = FALSE;
}

static bool HudSize(UINT w, UINT h)
{
    return (w == 512 && h == 288) || (w == 256 && h == 128);
}

static bool HudAtlasDims(UINT& texW, UINT& texH)
{
    if ((s_hudMaxTexW && s_hudMaxTexW < 1024u) || (s_hudMaxTexH && s_hudMaxTexH < 1024u)) return false;
    texW = (s_hudMaxTexW && s_hudMaxTexW < 2048u) ? 1024u : 2048u;
    texH = (s_hudMaxTexH && s_hudMaxTexH < 2048u) ? 1024u : 2048u;
    return true;
}

static void HudReadScreenSize(IDirect3DDevice9* dev, const D3DPRESENT_PARAMETERS* pp, HWND focus)
{
    UINT w = 0, h = 0;
    if (dev) {
        IDirect3DSurface9* bb = NULL;
        D3DSURFACE_DESC d;
        if (SUCCEEDED(dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb)) && bb) {
            if (SUCCEEDED(bb->GetDesc(&d))) {
                w = d.Width;
                h = d.Height;
            }
            bb->Release();
        }
    }
    if ((!w || !h) && pp) {
        w = pp->BackBufferWidth;
        h = pp->BackBufferHeight;
    }
    if ((!w || !h) && dev) {
        D3DDEVICE_CREATION_PARAMETERS cp = {};
        dev->GetCreationParameters(&cp);
        HWND wnd = pp && pp->hDeviceWindow ? pp->hDeviceWindow : (focus ? focus : cp.hFocusWindow);
        RECT r;
        if (wnd && GetClientRect(wnd, &r)) {
            w = (UINT)(r.right - r.left);
            h = (UINT)(r.bottom - r.top);
        }
    }
    if (w && h) {
        s_hudScrW = w;
        s_hudScrH = h;
    }
}

static UINT HudFactorFor(UINT baseW, UINT baseH)
{
    UINT tw = 0, th = 0;
    if (!s_hudScaling || s_hudAllocFailed || s_hudFontCacheFailed || !HudAtlasDims(tw, th)) return 1;
    UINT f;
    if (g_cfg.hudResolution == 0) {
        if (baseW == 256 && baseH == 128) {
            f = 4;  // split-screen power bar: 256x128 -> 1024x512
        } else {
            UINT hEff = 0;
            if (s_hudScrW && s_hudScrH) {
                bool wide = s_hudScrW * 9 > s_hudScrH * 16 + 9;
                hEff = (wide && g_cfg.ultrawideFix >= 1) ? s_hudScrH : (s_hudScrW * 9 + 8) / 16;
            }
            f = hEff > 1080 ? 4 : 2;
        }
    } else {
        f = (UINT)g_cfg.hudResolution;
    }
    if (s_hudMaxTexW && s_hudMaxTexH)
        while (f > 1 && (baseW * f > s_hudMaxTexW || baseH * f > s_hudMaxTexH)) f /= 2;
    return f;
}

typedef void(__fastcall* GfxRelease_t)(void*, void*);

static GfxRelease_t HudValidReleaseFn(void* fc)
{
    void** rel = *(void***)((BYTE*)fc + 8);
    if (rel == (void**)0x00D49224 && rel[1] == (void*)0x008E9B50) return (GfxRelease_t)rel[1];
    if (rel == (void**)0x00D4921C && rel[1] == (void*)0x008E9990) return (GfxRelease_t)rel[1];
    if (rel == (void**)0x00D49214 && rel[1] == (void*)0x007D8120) return (GfxRelease_t)rel[1];
    return NULL;
}

// The PC build initializes GFxFontCacheManager via GfxInit (0x4D67B0) in its 1024x1024x1 MaxSlotHeight=28
// branch in-game (and 2048x1024x1 MaxSlotHeight=48 in the front end) even at 1440p+, so 2x (1024x576)
// caps 34-40 px digits at 28 px and 4x (2048x1152) exceeds the 28x2=56 px raster ceiling, falling back to
// vector-tessellated glyphs whose PC renderer path swaps red and blue. Running from GFxMovieRoot::SetViewport
// (render thread, strictly after GfxInit completes and mutually exclusive with GfxShutdown) avoids racing
// GfxInit/GfxShutdown. Calling InvalidateAll (0x8EDE80) before SetTextureConfig (0x8EBD60) clears live
// GFxBatchPackages cleanly, and raising MaxSlotHeight to 128 (2048x2048x2 A8 atlas clamped to device caps)
// plus DialsInfo's MaxRasterScale (0xD1CCC4) to 4.0 keeps rear-bumper HUD glyphs native 1:1 in the bitmap
// cache for consistent colors and glow at any target multiplier.
static bool HudEnsureFontCacheInner(bool inHudPass, bool* hardFail)
{
    UINT texW = 0, texH = 0;
    if (!HudAtlasDims(texW, texH)) {
        *hardFail = true;
        return false;
    }
    void* loader = *(void**)0x00D65FF0;
    if (!loader) return false;
    void** loaderVt = *(void***)loader;
    if (loaderVt != (void**)0x00BC9560 || loaderVt[0] != (void*)0x008F0B30 || loaderVt[3] != (void*)0x00538120) {
        *hardFail = true;
        return false;
    }
    typedef void**(__thiscall* GetFontCache_t)(void*, void**);
    typedef void(__thiscall* InvalidateAll_t)(void*);
    typedef void(__thiscall* SetTexCfg_t)(void*, const UINT*);
    void* fc = NULL;
    GfxRelease_t relFn = NULL;
    bool ok = false;
    __try {
        ((GetFontCache_t)0x00413840)(loader, &fc);
        if (!fc) __leave;
        relFn = HudValidReleaseFn(fc);
        if (*(void**)fc != (void*)0x00C3B0F8 || !relFn) {
            *hardFail = true;
            __leave;
        }
        void* impl = *(void**)((BYTE*)fc + 0x4C);
        const UINT* cur = (const UINT*)((const BYTE*)fc + 0x14);
        if (!impl || cur[0] < 512 || cur[1] < 512 || cur[3] == 0 || cur[5] != 256 || cur[6] != 512) {
            *hardFail = true;
            __leave;
        }
        if (cur[3] < 128) {
            UINT oldW = cur[0], oldH = cur[1], oldN = cur[2], oldSlot = cur[3];
            UINT cfg[7] = { texW, texH, 2, 128, 2, 256, 512 };
            ((InvalidateAll_t)0x008EDE80)(impl);
            ((SetTexCfg_t)0x008EBD60)(fc, cfg);
            if (cur[3] != 128) {
                *hardFail = true;
                __leave;
            }
            static int logged;
            if (logged++ < 8)
                Log("3D HUD: font cache upgraded %ux%ux%u slot %u -> %ux%ux%u slot %u, MaxRasterScale 4.0",
                    oldW, oldH, oldN, oldSlot, cfg[0], cfg[1], cfg[2], cfg[3]);
        }
        float* maxScale = (float*)0x00D1CCC4;
        if (*(DWORD*)maxScale == 0x40000000u || *(DWORD*)maxScale == 0x40800000u) *maxScale = 4.0f;
        // only bump live fc+0x34 if DialsInfo just loaded stock 2.0f (0x40000000) and will restore it after draw
        if (inHudPass && *(DWORD*)((BYTE*)fc + 0x34) == 0x40000000u) *(float*)((BYTE*)fc + 0x34) = 4.0f;
        ok = true;
    } __finally {
        if (fc && relFn) relFn(fc, NULL);
    }
    return ok;
}

// Off unless [Debug] HudFontCache=1: in testing (2026-11-28, seven runs) the rebuild below, done from SetViewport
// while menus and the race HUD hold glyph batches, left Scaleform with freed or overwritten objects: crashes in its
// list, text and font-cache release code (0x9F377F, 0x964F8D, 0x992AA7 via 0x8E9B72), in a race or when the
// results screen closed. Without it (HudResolution keeps the larger HUD target) the same runs went through, and
// the HUD text behind the car looked right at 4x on that setup.
static bool HudEnsureFontCache(bool inHudPass)
{
    if (!s_hudReady || s_hudFontCacheFailed || !g_cfg.hudFontCache) return false;
    bool hardFail = false;
    bool ok = false;
    __try {
        ok = HudEnsureFontCacheInner(inHudPass, &hardFail);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        hardFail = true;
        ok = false;
    }
    if (hardFail) {
        s_hudFontCacheFailed = true;
        static int logged;
        if (logged++ < 4) Log("3D HUD: font cache upgrade failed or mismatched, stock size from now on");
    }
    return ok;
}

static bool ScaledHud(IDirect3DSurface9* s, HudSurfTag* out)
{
    if (!s || !s_hudScaling) return false;
    HudSurfTag tag = {};
    DWORD sz = sizeof(tag);
    if (FAILED(s->GetPrivateData(kHudSurfGuid, &tag, &sz)) || sz != sizeof(tag) || tag.magic != kHudTagMagic) return false;
    if (tag.factor <= 1 || !HudSize(tag.baseW, tag.baseH)) return false;
    if (out) *out = tag;
    return true;
}

static void HudUpdateRt(IDirect3DSurface9* surf)
{
    HudSurfTag tag = {};
    if (ScaledHud(surf, &tag)) {
        s_hudRt = true;
        s_hudBaseW = tag.baseW;
        s_hudBaseH = tag.baseH;
        s_hudSurfFactor = tag.factor;
    } else {
        s_hudRt = false;
        s_hudBaseW = s_hudBaseH = 0;
        s_hudSurfFactor = 1;
    }
    InterlockedExchange(&s_hudRtDirty, 0);
}

static void HudRefreshRt(IDirect3DDevice9* dev)
{
    if (!s_hudScaling || !dev || !InterlockedExchange(&s_hudRtDirty, 0)) return;
    IDirect3DSurface9* cur = NULL;
    if (SUCCEEDED(dev->GetRenderTarget(0, &cur))) {
        HudUpdateRt(cur);
        if (cur) cur->Release();
    } else {
        HudUpdateRt(NULL);
    }
}

static void __fastcall Hook_HudGfxSetViewport(void* self, void*, const HudGViewport* vp)
{
    HudRefreshRt(s_device);
    if (s_hudReady && !s_hudFontCacheFailed) HudEnsureFontCache(s_hudRt);
    if (vp && s_hudRt && s_hudSurfFactor > 1 && vp->bufW == (int)s_hudBaseW && vp->bufH == (int)s_hudBaseH) {
        int f = (int)s_hudSurfFactor;
        HudGViewport v = *vp;
        v.bufW *= f;
        v.bufH *= f;
        v.left *= f;
        v.top *= f;
        v.w *= f;
        v.h *= f;
        v.scL *= f;
        v.scT *= f;
        v.scW *= f;
        v.scH *= f;
        s_origHudGfxSetViewport(self, &v);
        return;
    }
    s_origHudGfxSetViewport(self, vp);
}

static void* HudExpectedVpSlot()
{
    void** const vpSlot = (void**)(0x00C41CF4 + 20 * 4);
    void* cur = *vpSlot;
    if (cur == (void*)0x0098CDF0) return cur;
    const void* uw = UltrawideSetViewportHook();
    if (uw && cur == uw) return cur;
    if (s_hudUiHooked && s_origHudGfxSetViewport && cur == (void*)Hook_HudGfxSetViewport) return cur;
    return NULL;
}

static bool HudCheckExe()
{
    if (CurrentBuild() != BUILD_STEAM) {
        Log("3D HUD resolution: made for Steam build 385319 only (%s), left at stock", BuildName());
        return false;
    }
    if (GetModuleHandleA(NULL) != (HMODULE)0x00400000) {
        Log("3D HUD resolution: unexpected executable image base, left at stock");
        return false;
    }
    bool ok = false;
    __try {
        void** const loaderVt = (void**)0x00BC9560;
        void** const fcVt = (void**)0x00C3B0F8;
        DWORD maxScaleBits = *(const DWORD*)0x00D1CCC4;
        if (!memcmp((void*)0x00510A97, "\x8B\x50\x5C\xFF\xD2", 5) &&
            !memcmp((void*)0x00510AD3, "\x8B\x52\x74\xEB\x10", 5) &&
            !memcmp((void*)0x00510AE5, "\x8B\x52\x70\x50\xFF\xD2", 6) &&
            !memcmp((void*)0x009FBCCB, "\xE8\xC0\x4C\xB1\xFF", 5) &&
            !memcmp((void*)0x009FBCD4, "\x8B\x8C\x24\xDC\x00\x00\x00", 7) &&
            !memcmp((void*)0x009FBBB6, "\xE8\xD5\x4D\xB1\xFF", 5) &&
            !memcmp((void*)0x009FBBBF, "\x8B\x8C\x24\xDC\x00\x00\x00", 7) &&
            !memcmp((void*)0x00413840, "\x51\x8B\x01\x8B\x50\x0C\x6A\x11", 8) &&
            !memcmp((void*)0x008EBD60, "\x8B\x44\x24\x04\x53\x56\x57\x8B\xD9\x8B\xF0\x8D\x7B\x14\xB9\x07\x00\x00\x00\xF3\xA5", 21) &&
            !memcmp((void*)0x008EDE80, "\x55\x56\x57\x8B\xF9\x8B\x77\x34\x8D\x6F\x30", 11) &&
            !memcmp((void*)0x00564AEB, "\x8B\x0D\xF0\x5F\xD6\x00\xE8\x4A\xED\xEA\xFF\x8B\x10\xF3\x0F\x10\x05\xC4\xCC\xD1\x00", 21) &&
            loaderVt[0] == (void*)0x008F0B30 && loaderVt[3] == (void*)0x00538120 &&
            !memcmp((void*)0x00538120, "\x8B\x01\x8B\x10\xFF\xD2\x85\xC0\x74\x09", 10) &&
            fcVt[0] == (void*)0x008F09B0 &&
            (maxScaleBits == 0x40000000u || maxScaleBits == 0x40800000u) &&
            HudExpectedVpSlot() != NULL &&
            !memcmp((void*)0x0098CDF0, "\x83\xEC\x24\x53\x8B\xD9\x8B\x4B\x48", 9)) {
            ok = true;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        ok = false;
    }
    if (!ok) Log("3D HUD resolution: render target or Scaleform signatures did not match, left at stock");
    return ok;
}

// after UltrawideDeviceCreated, so ultrawide's check of GFxMovieRoot::SetViewport sees the game's function first
static bool HudPrepareDevice(IDirect3DDevice9* dev, const D3DPRESENT_PARAMETERS* pp, HWND focus)
{
    HudReleasePendingDepth();
    s_hudReady = false;
    s_hudScaling = false;
    s_hudAllocFailed = false;
    s_hudFontCacheFailed = false;
    s_hudRt = false;
    InterlockedExchange(&s_hudRtDirty, 0);
    s_hudBaseW = s_hudBaseH = 0;
    s_hudSurfFactor = 1;
    s_hudMaxTexW = s_hudMaxTexH = 0;
    if (g_cfg.hudResolution < 0 || !(g_cfg.patchMask & PATCH_HUD)) return false;
    if (!HudCheckExe()) return false;
    D3DCAPS9 caps;
    if (SUCCEEDED(dev->GetDeviceCaps(&caps))) {
        s_hudMaxTexW = caps.MaxTextureWidth;
        s_hudMaxTexH = caps.MaxTextureHeight;
    }
    UINT tw = 0, th = 0;
    if (!HudAtlasDims(tw, th)) {
        Log("3D HUD resolution: device max texture %ux%u cannot fit upgraded font atlas, left at stock",
            s_hudMaxTexW, s_hudMaxTexH);
        return false;
    }
    HudReadScreenSize(dev, pp, focus);
    return true;
}

static void HudActivate(bool scaleTarget)
{
    void** const vpSlot = (void**)(0x00C41CF4 + 20 * 4);
    void* expected = HudExpectedVpSlot();
    if (!expected) {
        Log("3D HUD resolution: GFxMovieRoot::SetViewport slot changed unexpectedly, left at stock");
        return;
    }
    if (expected != (void*)Hook_HudGfxSetViewport) {
        if (!SwapSlotChecked(vpSlot, expected, (void*)Hook_HudGfxSetViewport, (void**)&s_origHudGfxSetViewport)) {
            Log("3D HUD resolution: could not hook GFxMovieRoot::SetViewport, left at stock");
            return;
        }
        s_hudUiHooked = true;
    }
    s_hudReady = true;
    s_hudScaling = scaleTarget;
    if (!s_hudScaling) {
        if (g_cfg.hudResolution != 1)
            Log("3D HUD resolution: required Direct3D vtable hooks failed");
        Log("3D HUD resolution: native target sizes, font cache upgrade enabled");
        return;
    }
    UINT sp = HudFactorFor(512, 288), ss = HudFactorFor(256, 128);
    if (g_cfg.hudResolution > 1 && sp != (UINT)g_cfg.hudResolution)
        Log("3D HUD resolution: %ux is beyond this device's largest texture, %ux instead", g_cfg.hudResolution, sp);
    Log("3D HUD resolution: %s (%ux%u single player, %ux%u split screen; screen %ux%u)",
        g_cfg.hudResolution == 0 ? "auto" : (g_cfg.hudResolution == 4 ? "4x" : "2x"),
        512u * sp, 288u * sp, 256u * ss, 128u * ss, s_hudScrW, s_hudScrH);
}

static void HudDeviceLost()
{
    HudReleasePendingDepth();
    s_hudRt = false;
    InterlockedExchange(&s_hudRtDirty, 0);
    s_hudBaseW = s_hudBaseH = 0;
    s_hudSurfFactor = 1;
}

static void HudDeviceReset(IDirect3DDevice9* dev, const D3DPRESENT_PARAMETERS* pp)
{
    if (!s_hudScaling) return;
    s_hudAllocFailed = false;
    HudReadScreenSize(dev, pp, NULL);
    if (g_cfg.hudResolution == 0 && !s_hudFontCacheFailed) {
        UINT sp = HudFactorFor(512, 288), ss = HudFactorFor(256, 128);
        Log("3D HUD resolution: auto after reset -> %ux%u single player, %ux%u split screen (screen %ux%u)",
            512u * sp, 288u * sp, 256u * ss, 128u * ss, s_hudScrW, s_hudScrH);
    }
}

// confirms the direct D3D creation came from cRenderTarget's constructor (0x510990) at the exact frame offset
// for the render-graph target name ("HUD_pass/hud_color" or "HUD_pass/hud_depth"), so screen-relative targets
// at 1024x576 / 2048x1152 never match
static bool HudTargetCall(const DWORD* sp, DWORD callSite, int callerWordOffset, DWORD callerSite, const char* expected)
{
    const NT_TIB* tib = (const NT_TIB*)NtCurrentTeb();
    const BYTE* lo = (const BYTE*)tib->StackLimit;
    const BYTE* hi = (const BYTE*)tib->StackBase;
    const BYTE* spB = (const BYTE*)sp;
    if (spB < lo || spB + sizeof(DWORD) > hi || sp[0] != callSite) return false;
    const DWORD* callerSlot = sp + callerWordOffset;
    const BYTE* nameSlot = (const BYTE*)(callerSlot + 2) + 0xDC;
    if ((const BYTE*)(callerSlot + 1) > hi || nameSlot < lo || nameSlot + sizeof(const char*) > hi) return false;
    if (*callerSlot != callerSite) return false;
    size_t len = strlen(expected);
    __try {
        const char* name = *(const char* const*)nameSlot;
        if (!name) return false;
        for (size_t i = 0; i <= len; i++)
            if (name[i] != expected[i]) return false;
        return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static bool HudColorRequest(const DWORD* sp, UINT w, UINT h, UINT levels, DWORD usage, D3DFORMAT fmt, D3DPOOL pool)
{
    return HudFactorFor(w, h) > 1 && HudSize(w, h) && levels == 1 && usage == D3DUSAGE_RENDERTARGET &&
           fmt == D3DFMT_A8R8G8B8 && pool == D3DPOOL_DEFAULT &&
           HudTargetCall(sp, 0x00510A9Cu, 19, 0x009FBCD0u, "HUD_pass/hud_color");
}

static bool HudDepthRequest(const DWORD* sp, UINT w, UINT h, D3DMULTISAMPLE_TYPE ms)
{
    return s_hudScaling && HudSize(w, h) && ms == D3DMULTISAMPLE_NONE &&
           HudTargetCall(sp, 0x00510AEBu, 18, 0x009FBBBBu, "HUD_pass/hud_depth");
}

// exact full-target rect in the game's base units while hud_color is bound; Scaleform's BeginDisplay
// sets its own already-scaled viewport and sub-rects in scaled units, so those stay untouched
static bool ScaleHudRect(LONG& x0, LONG& y0, LONG& x1, LONG& y1)
{
    if (!s_hudRt || x0 != 0 || y0 != 0 || x1 != (LONG)s_hudBaseW || y1 != (LONG)s_hudBaseH) return false;
    LONG f = (LONG)s_hudSurfFactor;
    x1 *= f;
    y1 *= f;
    return true;
}

static HRESULT STDMETHODCALLTYPE Hook_SetRenderTarget(IDirect3DDevice9* dev, DWORD index, IDirect3DSurface9* surf)
{
    if (s_dumping && s_pass < 120) {
        IDirect3DSurface9* cur = NULL;
        dev->GetRenderTarget(index, &cur);
        if (cur) cur->Release();
        if (cur != surf) {
            if (index == 0) {
                EndPass(dev, "new target");
            } else {
                char desc[128];
                DescribeSurface(surf, desc);
                Log("dump pass %02d: render target %lu = %s", s_pass, index, desc);
                // the target it replaces is done with: saved if the pass drew into it (still bound here)
                if (index < 4 && cur) SaveUsedTarget(dev, index, cur);
                if (index < 4) s_rtUsed[index] = false;
            }
        }
    }
    HRESULT hr = s_origSetRenderTarget(dev, index, surf);
    if (SUCCEEDED(hr) && index == 0) {
        FitQuadOffset(surf);
        if (s_shadowFactor > 1) s_shadowRt = ScaledShadow(surf);
        if (s_hudScaling) HudUpdateRt(surf);
    }
    return hr;
}

static HRESULT STDMETHODCALLTYPE Hook_StretchRect(IDirect3DDevice9* dev, IDirect3DSurface9* src, const RECT* sr, IDirect3DSurface9* dst,
                                                  const RECT* dr, D3DTEXTUREFILTERTYPE filter)
{
    HRESULT hr;
    if (!DecalsStretchRect(s_origStretchRect, dev, src, sr, dst, dr, filter, &hr))  // DecalDetail: filtered mip levels
        hr = s_origStretchRect(dev, src, sr, dst, dr, filter);
    if (s_dumping && s_pass < 120) {
        char a[128], b[128];
        DescribeSurface(src, a);
        DescribeSurface(dst, b);
        Log("dump pass %02d: StretchRect %s (%ld,%ld-%ld,%ld) -> %s (%ld,%ld-%ld,%ld) filter %d -> %08lx", s_pass, a, sr ? sr->left : -1,
            sr ? sr->top : -1, sr ? sr->right : -1, sr ? sr->bottom : -1, b, dr ? dr->left : -1, dr ? dr->top : -1, dr ? dr->right : -1,
            dr ? dr->bottom : -1, filter, hr);
        DumpSurface(dev, dst, "copy");
    }
    return hr;
}

// ---------------------------------------------------------------- shadow map survey (Log=1)

// What a larger shadow map would have to take into account, read off the running game: the render
// targets and depth surfaces it creates (size, format, the game's call chain), the viewports, scissor
// rects and clears of the dumped frame, the depth surface and depth bias of the passes into shadow-sized
// targets, the shader constants and shaders of the draws that read a shadow map, and the places in the
// game that ask a shadow-sized texture or surface for its size. Only logs; every call goes through as made.
typedef HRESULT(STDMETHODCALLTYPE* CreateTexture_t)(IDirect3DDevice9*, UINT, UINT, UINT, DWORD, D3DFORMAT, D3DPOOL, IDirect3DTexture9**,
                                                    HANDLE*);
typedef HRESULT(STDMETHODCALLTYPE* CreateCubeTexture_t)(IDirect3DDevice9*, UINT, UINT, DWORD, D3DFORMAT, D3DPOOL, IDirect3DCubeTexture9**,
                                                        HANDLE*);
typedef HRESULT(STDMETHODCALLTYPE* CreateSurface_t)(IDirect3DDevice9*, UINT, UINT, D3DFORMAT, D3DMULTISAMPLE_TYPE, DWORD, BOOL,
                                                    IDirect3DSurface9**, HANDLE*);
typedef HRESULT(STDMETHODCALLTYPE* SetViewport_t)(IDirect3DDevice9*, const D3DVIEWPORT9*);
typedef HRESULT(STDMETHODCALLTYPE* SetScissorRect_t)(IDirect3DDevice9*, const RECT*);
typedef HRESULT(STDMETHODCALLTYPE* SetDepthStencilSurface_t)(IDirect3DDevice9*, IDirect3DSurface9*);
typedef HRESULT(STDMETHODCALLTYPE* Clear_t)(IDirect3DDevice9*, DWORD, const D3DRECT*, DWORD, D3DCOLOR, float, DWORD);
typedef HRESULT(STDMETHODCALLTYPE* TexGetLevelDesc_t)(IDirect3DTexture9*, UINT, D3DSURFACE_DESC*);
typedef HRESULT(STDMETHODCALLTYPE* SurfGetDesc_t)(IDirect3DSurface9*, D3DSURFACE_DESC*);
static CreateTexture_t s_origCreateTexture;
static CreateCubeTexture_t s_origCreateCubeTexture;
static CreateSurface_t s_origCreateRenderTarget, s_origCreateDepthStencil;
static SetViewport_t s_origSetViewport;
static SetScissorRect_t s_origSetScissorRect;
static SetDepthStencilSurface_t s_origSetDepthStencil;
static Clear_t s_origClear;
static int s_createLogs, s_frameLogs;  // lines so far (creation for the whole run, the rest per dump)
static bool s_viewportLogged, s_scissorLogged;  // in this dump
static void* s_constLogged[24];        // pixel shaders described in this dump
static int s_constLoggedCount;
static CRITICAL_SECTION s_surveyLock;  // resources may be created and asked for their size on more than one thread
static DWORD s_gameLo, s_gameHi;       // the executable's image, set before the hooks go in

static bool ShadowSize(UINT w, UINT h)
{
    UINT f = s_shadowFactor;
    return (w == 1024 && h == 3072) || (w == 3072 && h == 1024) || (w == h && (w == 512 || w == 1024 || w == 2048)) ||
           (f > 1 && w == 1024 * f && h == 3072 * f);
}

static DWORD s_codeLo, s_codeHi;       // its code section (.text), the only part of it read here

static bool InGame(DWORD a) { return a >= s_gameLo && a < s_gameHi; }

static void SurveyInit()
{
    static bool done;  // once, also if the game makes a second device
    if (done) return;
    done = true;
    InitializeCriticalSection(&s_surveyLock);
    BYTE* base = (BYTE*)GetModuleHandleA(NULL);
    IMAGE_DOS_HEADER* dos = (IMAGE_DOS_HEADER*)base;
    if (dos->e_magic != IMAGE_DOS_SIGNATURE || dos->e_lfanew <= 0 || dos->e_lfanew > 0x1000) return;  // nothing counts as the game
    IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)(base + dos->e_lfanew);
    if (nt->Signature != IMAGE_NT_SIGNATURE) return;
    IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
    for (WORD i = 0; i < nt->FileHeader.NumberOfSections && i < 32; i++)
        if (!memcmp(sec[i].Name, ".text", 6)) {
            s_codeLo = (DWORD)base + sec[i].VirtualAddress;
            s_codeHi = s_codeLo + sec[i].Misc.VirtualSize;
        }
    s_gameHi = (DWORD)base + nt->OptionalHeader.SizeOfImage;
    s_gameLo = (DWORD)base;
}

// A return address in the game: a value on the stack inside the executable's code right after a call
// instruction (E8 rel32, FF /2 with a register, [reg], [reg+disp8], [disp32] or [reg+disp32]).
static bool AfterCall(DWORD a)
{
    if (a < s_codeLo + 6 || a >= s_codeHi) return false;
    const BYTE* p = (const BYTE*)a;
    __try {  // a page of it that is not readable is not a return address either
        if (p[-5] == 0xE8) return true;
        if (p[-2] == 0xFF && (p[-1] & 0x38) == 0x10) return true;
        if (p[-3] == 0xFF && (p[-2] & 0x38) == 0x10) return true;
        if (p[-6] == 0xFF && (p[-5] & 0x38) == 0x10) return true;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
    return false;
}

// The game's part of the call chain above a hook (the immediate caller is often a wrapper of the
// engine's): up to four return addresses, found by walking up the stack from the hook's frame.
static int GameChain(const void* ret, DWORD* out)
{
    int n = 0;
    if (InGame((DWORD)ret)) out[n++] = (DWORD)ret;
    else return 0;  // not called by the game
    const DWORD* sp = (const DWORD*)_AddressOfReturnAddress();
    const DWORD* top = (const DWORD*)((NT_TIB*)NtCurrentTeb())->StackBase;  // never past the thread's stack
    for (int i = 1; i < 160 && n < 4 && sp + i < top; i++) {
        DWORD v = sp[i];
        bool again = false;  // a stale copy further up the stack
        for (int k = 0; k < n; k++) again |= out[k] == v;
        if (!again && AfterCall(v)) out[n++] = v;
    }
    return n;
}

static void FormatChain(const DWORD* c, int n, char* out)
{
    int k = 0;
    out[0] = 0;
    for (int i = 0; i < n; i++) k += wsprintfA(out + k, i ? " < %08lx" : "%08lx", c[i]);
}

// The size queries: hooked in the vtables of the Direct3D runtime's texture and surface classes (shared by
// all objects of a class, so each vtable seen once), logged once per call chain in the game.
struct VtHook {
    void** vt;
    void* orig;
};
static VtHook s_levelDescHooks[4], s_surfDescHooks[6];
static DWORD s_sizeCallers[64][2];
static int s_sizeCallerCount;

static void* OrigFor(VtHook* hooks, int n, void* self)
{
    void** vt = *(void***)self;
    for (int i = 0; i < n; i++)
        if (hooks[i].vt == vt) return hooks[i].orig;
    return NULL;
}

static void NoteSizeQuery(const void* ret, const char* what, const D3DSURFACE_DESC& d)
{
    if (!InGame((DWORD)ret) || !ShadowSize(d.Width, d.Height) || !(d.Usage & (D3DUSAGE_RENDERTARGET | D3DUSAGE_DEPTHSTENCIL))) return;
    DWORD chain[4] = {};
    int n = GameChain(ret, chain);
    DWORD second = n > 1 ? chain[1] : 0;
    EnterCriticalSection(&s_surveyLock);
    bool seen = false;
    for (int i = 0; i < s_sizeCallerCount && !seen; i++) seen = s_sizeCallers[i][0] == chain[0] && s_sizeCallers[i][1] == second;
    if (!seen && s_sizeCallerCount < 64) {
        s_sizeCallers[s_sizeCallerCount][0] = chain[0];
        s_sizeCallers[s_sizeCallerCount][1] = second;
        s_sizeCallerCount++;
        char c[64];
        FormatChain(chain, n, c);
        Log("shadow survey: the game asks %s for its size %ux%u fmt %u usage %lx, from %s", what, d.Width, d.Height, d.Format, d.Usage, c);
    }
    LeaveCriticalSection(&s_surveyLock);
}

static HRESULT STDMETHODCALLTYPE Spy_GetLevelDesc(IDirect3DTexture9* self, UINT level, D3DSURFACE_DESC* d)
{
    TexGetLevelDesc_t orig = (TexGetLevelDesc_t)OrigFor(s_levelDescHooks, 4, self);
    HRESULT hr = orig ? orig(self, level, d) : D3DERR_INVALIDCALL;
    if (SUCCEEDED(hr) && d) NoteSizeQuery(_ReturnAddress(), "a texture (GetLevelDesc)", *d);
    return hr;
}

static HRESULT STDMETHODCALLTYPE Spy_SurfGetDesc(IDirect3DSurface9* self, D3DSURFACE_DESC* d)
{
    SurfGetDesc_t orig = (SurfGetDesc_t)OrigFor(s_surfDescHooks, 6, self);
    HRESULT hr = orig ? orig(self, d) : D3DERR_INVALIDCALL;
    if (SUCCEEDED(hr) && d) NoteSizeQuery(_ReturnAddress(), "a surface (GetDesc)", *d);
    return hr;
}

// under the lock, so two threads never take the same entry or note the spy as the original
static void SpyOn(VtHook* hooks, int n, void* obj, int slot, void* spy)
{
    void** vt = *(void***)obj;
    EnterCriticalSection(&s_surveyLock);
    for (int i = 0; i < n; i++) {
        if (hooks[i].vt == vt) break;
        if (!hooks[i].vt) {
            if (vt[slot] == spy) break;  // a class sharing the vtable slot's code is hooked already
            // the original is noted before the slot changes, so a call meanwhile finds it
            hooks[i].orig = vt[slot];
            hooks[i].vt = vt;
            DWORD old;
            VirtualProtect(&vt[slot], sizeof(void*), PAGE_EXECUTE_READWRITE, &old);
            vt[slot] = spy;
            VirtualProtect(&vt[slot], sizeof(void*), old, &old);
            break;
        }
    }
    LeaveCriticalSection(&s_surveyLock);
}

static const char* PoolName(D3DPOOL p)
{
    return p == D3DPOOL_DEFAULT ? "default" : p == D3DPOOL_MANAGED ? "managed" : p == D3DPOOL_SYSTEMMEM ? "sysmem" : "scratch";
}

static bool CreateLog() { return InterlockedIncrement((LONG*)&s_createLogs) <= 400; }

static HRESULT STDMETHODCALLTYPE Hook_CreateTexture(IDirect3DDevice9* dev, UINT w, UINT h, UINT levels, DWORD usage, D3DFORMAT fmt,
                                                    D3DPOOL pool, IDirect3DTexture9** out, HANDLE* shared)
{
    HRESULT hr;
    const DWORD* sp = (const DWORD*)_AddressOfReturnAddress();
    bool decalsNoted = false;
    if (ShadowAtlasRequest(w, h, levels, usage, fmt, pool)) {
        UINT f = s_shadowFactor;
        hr = s_origCreateTexture(dev, w * f, h * f, levels, usage, fmt, pool, out, shared);
        static int logged;
        if (FAILED(hr)) {
            s_shadowFailed = true;  // from now on all at the game's size, nothing scaled
            s_shadowRt = false;
            hr = s_origCreateTexture(dev, w, h, levels, usage, fmt, pool, out, shared);  // as the game asked
            if (logged++ < 4)
                Log("shadow map: %ux%u (format %u) could not be made (%08lx), the game's size from now on", w * f, h * f, fmt, hr);
        } else if (logged++ < 4) {
            Log("shadow map: %ux%u instead of %ux%u (format %u)", w * f, h * f, w, h, fmt);
        }
    } else if (out && s_origCreateDepthStencil && HudColorRequest(sp, w, h, levels, usage, fmt, pool)) {
        HudReleasePendingDepth();
        UINT f = HudFactorFor(w, h);
        IDirect3DTexture9* tex = NULL;
        IDirect3DSurface9* level = NULL;
        IDirect3DSurface9* depth = NULL;
        const char* stage = "colour target";
        hr = s_origCreateTexture(dev, w * f, h * f, levels, usage, fmt, pool, &tex, shared);
        if (SUCCEEDED(hr) && tex) {
            stage = "level-0 surface";
            hr = tex->GetSurfaceLevel(0, &level);
        }
        if (SUCCEEDED(hr) && level) {
            stage = "surface tag";
            HudSurfTag tag = { kHudTagMagic, w, h, f };
            hr = level->SetPrivateData(kHudSurfGuid, &tag, sizeof(tag), 0);
        }
        if (SUCCEEDED(hr)) {
            stage = "depth surface";
            hr = s_origCreateDepthStencil(dev, w * f, h * f, D3DFMT_D24S8, D3DMULTISAMPLE_NONE, 0, FALSE, &depth, NULL);
        }
        static int logged;
        if (FAILED(hr) || !tex || !level || !depth) {
            HRESULT failHr = FAILED(hr) ? hr : E_FAIL;
            if (depth) depth->Release();
            if (level) level->Release();
            if (tex) tex->Release();
            s_hudAllocFailed = true;
            hr = s_origCreateTexture(dev, w, h, levels, usage, fmt, pool, out, shared);
            if (logged++ < 4)
                Log("3D HUD: %ux%u %s failed (%08lx), stock %ux%u (%08lx)", w * f, h * f, stage, failHr, w, h, hr);
        } else {
            void* surfPtr = level;
            level->Release();
            s_hudPendingDepth = depth;
            s_hudPendingW = w;
            s_hudPendingH = h;
            s_hudPendingFactor = f;
            s_hudPendingFmt = D3DFMT_D24S8;
            s_hudPendingMs = D3DMULTISAMPLE_NONE;
            s_hudPendingQ = 0;
            s_hudPendingDiscard = FALSE;
            *out = tex;
            hr = D3D_OK;
            if (logged++ < 4)
                Log("3D HUD: colour target %ux%u instead of %ux%u (surface %p)", w * f, h * f, w, h, surfPtr);
        }
    } else {
        D3DFORMAT made = DecalsFormatFor(sp, w, h, levels, usage, fmt, pool);  // DecalDetail: car textures uncompressed
        hr = s_origCreateTexture(dev, w, h, levels, usage, made, pool, out, shared);
        if (made != fmt && (FAILED(hr) || !out || !*out || !DecalsTextureCreated(*out, sp, w, h, levels, usage, fmt, made, pool))) {
            if (SUCCEEDED(hr) && out && *out) (*out)->Release();
            hr = s_origCreateTexture(dev, w, h, levels, usage, fmt, pool, out, shared);  // as the game asked
            made = fmt;
        }
        decalsNoted = made != fmt;
    }
    // every texture made here, so a new one at an old tagged one's address is not taken for it
    if (!decalsNoted && SUCCEEDED(hr) && out && *out) DecalsTextureCreated(*out, sp, w, h, levels, usage, fmt, fmt, pool);
    InterlockedIncrement(&s_createSeen);
    DWORD chain[4] = {};
    int n;
    if (g_cfg.log && (usage & (D3DUSAGE_RENDERTARGET | D3DUSAGE_DEPTHSTENCIL)) && (n = GameChain(_ReturnAddress(), chain)) > 0) {
        if (CreateLog()) {
            char c[64];
            FormatChain(chain, n, c);
            Log("shadow survey: CreateTexture %ux%u levels %u usage %lx fmt %u pool %s -> %08lx %p, from %s", w, h, levels, usage, fmt,
                PoolName(pool), hr, SUCCEEDED(hr) && out ? *out : NULL, c);
        }
        if (SUCCEEDED(hr) && out && *out) {
            SpyOn(s_levelDescHooks, 4, *out, 17, (void*)Spy_GetLevelDesc);
            IDirect3DSurface9* level = NULL;
            if (SUCCEEDED((*out)->GetSurfaceLevel(0, &level)) && level) {
                SpyOn(s_surfDescHooks, 6, level, 12, (void*)Spy_SurfGetDesc);
                level->Release();
            }
        }
    }
    return hr;
}

static HRESULT STDMETHODCALLTYPE Hook_CreateCubeTexture(IDirect3DDevice9* dev, UINT edge, UINT levels, DWORD usage, D3DFORMAT fmt,
                                                        D3DPOOL pool, IDirect3DCubeTexture9** out, HANDLE* shared)
{
    HRESULT hr = s_origCreateCubeTexture(dev, edge, levels, usage, fmt, pool, out, shared);
    DWORD chain[4] = {};
    int n;
    if ((usage & (D3DUSAGE_RENDERTARGET | D3DUSAGE_DEPTHSTENCIL)) && (n = GameChain(_ReturnAddress(), chain)) > 0 && CreateLog()) {
        char c[64];
        FormatChain(chain, n, c);
        Log("shadow survey: CreateCubeTexture %u levels %u usage %lx fmt %u pool %s -> %08lx %p, from %s", edge, levels, usage, fmt,
            PoolName(pool), hr, SUCCEEDED(hr) && out ? *out : NULL, c);
    }
    return hr;
}

static void LogSurfaceCreate(const char* what, UINT w, UINT h, D3DFORMAT fmt, D3DMULTISAMPLE_TYPE ms, HRESULT hr,
                             IDirect3DSurface9** out, const void* ret)
{
    DWORD chain[4] = {};
    int n = GameChain(ret, chain);
    if (!n) return;
    if (CreateLog()) {
        char c[64];
        FormatChain(chain, n, c);
        Log("shadow survey: %s %ux%u fmt %u ms %d -> %08lx %p, from %s", what, w, h, fmt, ms, hr, SUCCEEDED(hr) && out ? *out : NULL, c);
    }
    if (SUCCEEDED(hr) && out && *out) SpyOn(s_surfDescHooks, 6, *out, 12, (void*)Spy_SurfGetDesc);
}

static HRESULT STDMETHODCALLTYPE Hook_CreateRenderTarget(IDirect3DDevice9* dev, UINT w, UINT h, D3DFORMAT fmt, D3DMULTISAMPLE_TYPE ms,
                                                         DWORD q, BOOL lockable, IDirect3DSurface9** out, HANDLE* shared)
{
    HRESULT hr = s_origCreateRenderTarget(dev, w, h, fmt, ms, q, lockable, out, shared);
    LogSurfaceCreate("CreateRenderTarget", w, h, fmt, ms, hr, out, _ReturnAddress());
    return hr;
}

static HRESULT STDMETHODCALLTYPE Hook_CreateDepthStencil(IDirect3DDevice9* dev, UINT w, UINT h, D3DFORMAT fmt, D3DMULTISAMPLE_TYPE ms,
                                                         DWORD q, BOOL discard, IDirect3DSurface9** out, HANDLE* shared)
{
    HRESULT hr;
    const DWORD* sp = (const DWORD*)_AddressOfReturnAddress();
    if (out && HudDepthRequest(sp, w, h, ms)) {
        static int logged;
        if (s_hudPendingDepth && w == s_hudPendingW && h == s_hudPendingH && fmt == s_hudPendingFmt &&
            ms == s_hudPendingMs && q == s_hudPendingQ && discard == s_hudPendingDiscard) {
            UINT f = s_hudPendingFactor;
            *out = s_hudPendingDepth;
            s_hudPendingDepth = NULL;
            s_hudPendingW = s_hudPendingH = 0;
            s_hudPendingFactor = 1;
            hr = D3D_OK;
            if (logged++ < 4)
                Log("3D HUD: depth surface %ux%u instead of %ux%u (format %u)", w * f, h * f, w, h, fmt);
        } else if (s_hudPendingDepth && w == s_hudPendingW && h == s_hudPendingH) {
            // other parameters than staged: the colour target is already scaled, so the depth must stay scaled.
            // The staged D24S8 surface is kept as the fallback until the requested one exists.
            UINT f = s_hudPendingFactor;
            hr = s_origCreateDepthStencil(dev, w * f, h * f, fmt, ms, q, discard, out, shared);
            if (FAILED(hr)) {
                HRESULT failHr = hr;
                *out = s_hudPendingDepth;
                s_hudPendingDepth = NULL;
                HudReleasePendingDepth();
                hr = D3D_OK;
                if (logged++ < 4)
                    Log("3D HUD: %ux%u depth surface (format %u) failed (%08lx), staged D24S8 %ux%u instead",
                        w * f, h * f, fmt, failHr, w * f, h * f);
            } else {
                HudReleasePendingDepth();
                if (logged++ < 4)
                    Log("3D HUD: depth surface %ux%u instead of %ux%u (format %u)", w * f, h * f, w, h, fmt);
            }
        } else {
            HudReleasePendingDepth();
            hr = s_origCreateDepthStencil(dev, w, h, fmt, ms, q, discard, out, shared);
        }
    } else {
        hr = s_origCreateDepthStencil(dev, w, h, fmt, ms, q, discard, out, shared);
    }
    if (g_cfg.log) LogSurfaceCreate("CreateDepthStencilSurface", w, h, fmt, ms, hr, out, _ReturnAddress());
    return hr;
}

static bool FrameLog() { return s_dumping && s_frameLogs < 6000 && (s_frameLogs++, true); }

static HRESULT STDMETHODCALLTYPE Hook_SetViewport(IDirect3DDevice9* dev, const D3DVIEWPORT9* vp)
{
    HudRefreshRt(dev);
    D3DVIEWPORT9 scaled;
    if (vp && (s_shadowRt || s_hudRt)) {
        LONG x0 = (LONG)vp->X, y0 = (LONG)vp->Y, x1 = (LONG)(vp->X + vp->Width), y1 = (LONG)(vp->Y + vp->Height);
        if (ScaleShadowRect(x0, y0, x1, y1) || ScaleHudRect(x0, y0, x1, y1)) {
            scaled = *vp;
            scaled.X = (DWORD)x0, scaled.Y = (DWORD)y0, scaled.Width = (DWORD)(x1 - x0), scaled.Height = (DWORD)(y1 - y0);
            vp = &scaled;
        }
    }
    static D3DVIEWPORT9 last;
    if (vp && s_dumping && (!s_viewportLogged || memcmp(vp, &last, sizeof(last))) && FrameLog()) {
        last = *vp;
        s_viewportLogged = true;
        Log("dump pass %02d: viewport %lu,%lu %lux%lu z %.3f-%.3f (after %lu draws)", s_pass, vp->X, vp->Y, vp->Width, vp->Height,
            vp->MinZ, vp->MaxZ, s_passDraws);
    }
    return s_origSetViewport(dev, vp);
}

static HRESULT STDMETHODCALLTYPE Hook_SetScissorRect(IDirect3DDevice9* dev, const RECT* r)
{
    HudRefreshRt(dev);
    RECT scaled;
    if (r && (s_shadowRt || s_hudRt)) {
        scaled = *r;
        if (ScaleShadowRect(scaled.left, scaled.top, scaled.right, scaled.bottom) ||
            ScaleHudRect(scaled.left, scaled.top, scaled.right, scaled.bottom))
            r = &scaled;
    }
    static RECT last;
    if (r && s_dumping && (!s_scissorLogged || memcmp(r, &last, sizeof(last))) && FrameLog()) {
        last = *r;
        s_scissorLogged = true;
        Log("dump pass %02d: scissor %ld,%ld-%ld,%ld (after %lu draws)", s_pass, r->left, r->top, r->right, r->bottom, s_passDraws);
    }
    return s_origSetScissorRect(dev, r);
}

static HRESULT STDMETHODCALLTYPE Hook_SetDepthStencil(IDirect3DDevice9* dev, IDirect3DSurface9* s)
{
    if (PickupsWanted()) PickupsDepthSet(s);  // the scene's depth surface, for the pickup boxes
    if (FrameLog()) {
        char desc[128];
        DescribeSurface(s, desc);
        Log("dump pass %02d: depth stencil = %s (after %lu draws)", s_pass, desc, s_passDraws);
    }
    return s_origSetDepthStencil(dev, s);
}

static HRESULT STDMETHODCALLTYPE Hook_Clear(IDirect3DDevice9* dev, DWORD count, const D3DRECT* rects, DWORD flags, D3DCOLOR color, float z,
                                            DWORD stencil)
{
    HudRefreshRt(dev);
    D3DRECT scaled[16];
    if ((s_shadowRt || s_hudRt) && count && rects && count <= 16) {
        bool all = true;
        for (DWORD i = 0; i < count && all; i++) {
            scaled[i] = rects[i];
            all = ScaleShadowRect(scaled[i].x1, scaled[i].y1, scaled[i].x2, scaled[i].y2) ||
                  ScaleHudRect(scaled[i].x1, scaled[i].y1, scaled[i].x2, scaled[i].y2);
        }
        if (all) rects = scaled;
    }
    if (FrameLog())
        Log("dump pass %02d: Clear flags %lx color %08lx z %.3f, %lu rects%s (%ld,%ld-%ld,%ld) (after %lu draws)", s_pass, flags, color, z,
            count, count > 1 ? ", first" : "", count && rects ? rects[0].x1 : -1, count && rects ? rects[0].y1 : -1,
            count && rects ? rects[0].x2 : -1, count && rects ? rects[0].y2 : -1, s_passDraws);
    return s_origClear(dev, count, rects, flags, color, z, stencil);
}

static void LogConstants(const char* what, const float* c, int rows)
{
    for (int r = 0; r < rows; r++) {
        const float* v = c + r * 4;
        if ((v[0] || v[1] || v[2] || v[3]) && s_constLines++ < 12000)
            Log("dump pass %02d:     %s c%d %g %g %g %g", s_pass, what, r, v[0], v[1], v[2], v[3]);
    }
}

static void LogShaderConstants(IDirect3DDevice9* dev, bool pixel, bool vertex)
{
    static float c[256 * 4];
    if (pixel) {
        if (SUCCEEDED(dev->GetPixelShaderConstantF(0, c, 224))) LogConstants("ps", c, 224);
        else Log("dump pass %02d:     pixel shader constants not readable", s_pass);
        int i[16 * 4];
        BOOL b[16];
        if (SUCCEEDED(dev->GetPixelShaderConstantI(0, i, 16)))
            for (int r = 0; r < 16; r++)
                if (i[r * 4] || i[r * 4 + 1] || i[r * 4 + 2] || i[r * 4 + 3])
                    Log("dump pass %02d:     ps i%d %d %d %d %d", s_pass, r, i[r * 4], i[r * 4 + 1], i[r * 4 + 2], i[r * 4 + 3]);
        if (SUCCEEDED(dev->GetPixelShaderConstantB(0, b, 16)))
            for (int r = 0; r < 16; r++)
                if (b[r]) Log("dump pass %02d:     ps b%d true", s_pass, r);
    }
    if (vertex && SUCCEEDED(dev->GetVertexShaderConstantF(0, c, 256))) LogConstants("vs", c, 256);
}

// the shader's bytecode into the dump folder; its constant table names the registers (fxc /dumpbin)
static void SaveShader(IUnknown* shader, bool pixel)
{
    if (!shader) return;
    UINT size = 0;
    HRESULT hr = pixel ? ((IDirect3DPixelShader9*)shader)->GetFunction(NULL, &size) : ((IDirect3DVertexShader9*)shader)->GetFunction(NULL, &size);
    if (FAILED(hr) || !size || size > (1u << 20)) return;
    void* code = HeapAlloc(GetProcessHeap(), 0, size);
    if (!code) return;
    hr = pixel ? ((IDirect3DPixelShader9*)shader)->GetFunction(code, &size) : ((IDirect3DVertexShader9*)shader)->GetFunction(code, &size);
    char path[MAX_PATH];
    wsprintfA(path, "%s\\f%lu_%s_%p.cso", s_dumpDir, s_dumpIndex, pixel ? "ps" : "vs", shader);
    HANDLE f = SUCCEEDED(hr) ? CreateFileA(path, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, 0, NULL) : INVALID_HANDLE_VALUE;
    if (f != INVALID_HANDLE_VALUE) {
        DWORD wrote = 0;
        WriteFile(f, code, size, &wrote, NULL);
        CloseHandle(f);
        Log("dump pass %02d:     %s shader %p saved (%u bytes)", s_pass, pixel ? "pixel" : "vertex", shader, size);
    }
    HeapFree(GetProcessHeap(), 0, code);
}

static bool ShadowSized(IDirect3DSurface9* s)
{
    D3DSURFACE_DESC d;
    return s && SUCCEEDED(s->GetDesc(&d)) && ShadowSize(d.Width, d.Height);
}

// a pass into a shadow-sized target or depth surface: the depth surface, the states a different map
// size would touch, the vertex shader and its constants (the light's projections)
static void ShadowPassStart(IDirect3DDevice9* dev)
{
    IDirect3DSurface9 *rt = NULL, *ds = NULL;
    dev->GetRenderTarget(0, &rt);
    dev->GetDepthStencilSurface(&ds);
    bool shadow = ShadowSized(rt) || ShadowSized(ds);
    char desc[128];
    DescribeSurface(ds, desc);
    if (rt) rt->Release();
    if (ds) ds->Release();
    DWORD bias = 0, slope = 0, cull = 0, write = 0, zfunc = 0, zwrite = 0, colorWrite = 0;
    dev->GetRenderState(D3DRS_DEPTHBIAS, &bias);
    dev->GetRenderState(D3DRS_SLOPESCALEDEPTHBIAS, &slope);
    dev->GetRenderState(D3DRS_CULLMODE, &cull);
    dev->GetRenderState(D3DRS_ZENABLE, &write);
    dev->GetRenderState(D3DRS_ZFUNC, &zfunc);
    dev->GetRenderState(D3DRS_ZWRITEENABLE, &zwrite);
    dev->GetRenderState(D3DRS_COLORWRITEENABLE, &colorWrite);
    Log("dump pass %02d:   depth stencil %s, depth bias %g slope %g, cull %lu, z %lu func %lu write %lu, colour write %lx", s_pass, desc,
        *(float*)&bias, *(float*)&slope, cull, write, zfunc, zwrite, colorWrite);
    if (!shadow) return;
    IDirect3DVertexShader9* vs = NULL;
    IDirect3DPixelShader9* ps = NULL;
    dev->GetVertexShader(&vs);
    dev->GetPixelShader(&ps);
    Log("dump pass %02d:   a shadow-sized pass: vertex shader %p, pixel shader %p", s_pass, vs, ps);
    LogShaderConstants(dev, false, true);
    SaveShader(vs, false);
    SaveShader(ps, true);
    if (vs) vs->Release();
    if (ps) ps->Release();
}

// a draw that reads a shadow map (a depth texture, or a render target of a shadow map's size): every such
// stage with its samplers, then the shader constants and both shaders, once per pixel shader in the dump
static void ShadowDrawCheck(IDirect3DDevice9* dev)
{
    if (s_constLoggedCount >= 24) return;
    IDirect3DPixelShader9* ps = NULL;
    dev->GetPixelShader(&ps);
    if (ps) ps->Release();
    for (int i = 0; i < s_constLoggedCount; i++)
        if (s_constLogged[i] == ps) return;
    int stages[16], count = 0;
    D3DSURFACE_DESC descs[16];
    for (DWORD stage = 0; stage < 16; stage++) {
        IDirect3DBaseTexture9* t = NULL;
        if (FAILED(dev->GetTexture(stage, &t)) || !t) continue;
        D3DSURFACE_DESC d = {};
        if (t->GetType() == D3DRTYPE_TEXTURE && SUCCEEDED(((IDirect3DTexture9*)t)->GetLevelDesc(0, &d)) &&
            ((d.Usage & D3DUSAGE_DEPTHSTENCIL) || ((d.Usage & D3DUSAGE_RENDERTARGET) && ShadowSize(d.Width, d.Height)))) {
            stages[count] = (int)stage;
            descs[count++] = d;
        }
        t->Release();
    }
    if (!count) return;
    s_constLogged[s_constLoggedCount++] = ps;
    D3DVIEWPORT9 vp = {};
    dev->GetViewport(&vp);
    Log("dump pass %02d: draw %lu reads %d shadow map candidates, pixel shader %p, viewport %lu,%lu %lux%lu", s_pass, s_passDraws, count, ps,
        vp.X, vp.Y, vp.Width, vp.Height);
    for (int k = 0; k < count; k++) {
        DWORD s = (DWORD)stages[k], minf = 0, magf = 0, mip = 0, u = 0, v = 0, border = 0, srgb = 0;
        dev->GetSamplerState(s, D3DSAMP_MINFILTER, &minf);
        dev->GetSamplerState(s, D3DSAMP_MAGFILTER, &magf);
        dev->GetSamplerState(s, D3DSAMP_MIPFILTER, &mip);
        dev->GetSamplerState(s, D3DSAMP_ADDRESSU, &u);
        dev->GetSamplerState(s, D3DSAMP_ADDRESSV, &v);
        dev->GetSamplerState(s, D3DSAMP_BORDERCOLOR, &border);
        dev->GetSamplerState(s, D3DSAMP_SRGBTEXTURE, &srgb);
        const D3DSURFACE_DESC& d = descs[k];
        Log("dump pass %02d:   stage %lu: %ux%u fmt %u usage %lx%s, filter %lu/%lu/%lu, address %lu/%lu, border %08lx, srgb %lu", s_pass, s,
            d.Width, d.Height, d.Format, d.Usage, ShadowSize(d.Width, d.Height) ? " (shadow size)" : "", minf, magf, mip, u, v, border,
            srgb);
    }
    LogShaderConstants(dev, true, true);
    IDirect3DVertexShader9* vs = NULL;
    dev->GetVertexShader(&vs);
    SaveShader(vs, false);
    if (vs) vs->Release();
    SaveShader(ps, true);
}

// F9 arms the dump; it starts once this Present has gone through, so the frame logged is the game's
// next one from its start, not what we and the overlays draw on top of this one (except SMAA's pass at
// Present, which still belongs to the picture of the dumped frame)
static bool s_dumpArmed;

static void DumpAtPresent(IDirect3DDevice9* dev)
{
    if (s_dumping) {
        EndPass(dev, "present");
        IDirect3DSurface9* bb = NULL;
        if (SUCCEEDED(dev->GetBackBuffer(0, 0, D3DBACKBUFFER_TYPE_MONO, &bb)) && bb) {
            DumpSurface(dev, bb, "backbuffer");
            bb->Release();
        }
        s_dumping = false;
        LogDumpShaders();
        Log("dump %lu: done, %d passes, %d watched draws, files in %s", s_dumpIndex, s_pass, s_watchCount, s_dumpDir);
    }
    // F9 while the game has the focus dumps the next frame
    static bool was;
    DWORD pid = 0;
    GetWindowThreadProcessId(GetForegroundWindow(), &pid);
    bool down = pid == GetCurrentProcessId() && (GetAsyncKeyState(VK_F9) & 0x8000);
    if (down && !was && !s_dumpArmed && s_origSetRenderTarget) {
        s_dumpIndex++;
        ModulePath(s_dumpDir, "glimpse_dump");
        CreateDirectoryA(s_dumpDir, NULL);
        s_dumpArmed = true;
        s_pass = 0;
        s_passDraws = 0;
        s_frameLogs = 0;
        s_constLines = 0;
        s_viewportLogged = s_scissorLogged = false;
        s_constLoggedCount = 0;
        s_drawLines = 0;
        s_watchCount = 0;
        s_passMrt = false;
        memset(s_rtUsed, 0, sizeof(s_rtUsed));
        Log("dump %lu: next frame, graphics quality %d", s_dumpIndex, KnownBuild() ? *(int*)G(0x00D0F7E8) : -1);
        LogDumpLegend();
    }
    was = down;
}

// SteamLAN: the banner's font lets go of its device resources around a Reset
typedef HRESULT(STDMETHODCALLTYPE* Reset_t)(IDirect3DDevice9*, D3DPRESENT_PARAMETERS*);
static Reset_t s_origReset;

// Another module may put its own hook into the device's vtable after ours: Steam's overlay does so once
// the game process calls SteamAPI_Init (SteamLAN), and Present then no longer reached us, so the frame
// pacing stopped and the game ran at half speed. CheckD3DHooks (every input frame) puts ours in front of
// such a hook again and passes on to it; if that hook calls ours in turn, the nested call goes straight
// to the device's own function (s_d3dPresent / s_d3dReset), so nothing runs twice and nothing loops.
static void** s_vt;
static Present_t s_d3dPresent;
static Reset_t s_d3dReset;
static __declspec(thread) int s_presentDepth, s_resetDepth;

// The slots are checked on the game's thread (CheckD3DHooks) and after a Reset on the render thread; one
// lock keeps the two apart, and while the runtime's Reset runs (and may rewrite slots) no check starts.
// The lock is never held across the runtime's Reset: that may wait for the game's window thread.
static volatile LONG s_inReset;
static void CheckSlotsLocked();

static HRESULT STDMETHODCALLTYPE Hook_Reset(IDirect3DDevice9* dev, D3DPRESENT_PARAMETERS* pp)
{
    if (s_resetDepth) return s_d3dReset(dev, pp);  // another hook called ours again
    s_resetDepth++;
    InterlockedIncrement(&s_inReset);
    EnterCriticalSection(&s_hookLock);  // a check under way ends first
    LeaveCriticalSection(&s_hookLock);
    OverlayDeviceLost();
    SmaaDeviceLost();
    HdrDeviceLost();
    UltrawideDeviceLost();
    PickupsDeviceLost();
    HudDeviceLost();
    HdrPresentParams(NULL, 0, NULL, pp);  // keeps the device windowed for the HDR swap chain
    HRESULT hr = s_origReset(dev, pp);
    ForgetStages();
    GlassDeviceReset();  // no pixel shader set now; the shaders and their tags outlive a Reset
    s_shadowRt = false;
    HudDeviceLost();
    EnterCriticalSection(&s_hookLock);
    CheckSlotsLocked();  // the runtime may have written its functions back
    LeaveCriticalSection(&s_hookLock);
    InterlockedDecrement(&s_inReset);
    if (g_cfg.log) Log("Direct3D: Reset %ux%u windowed %d -> %08lX", pp ? pp->BackBufferWidth : 0, pp ? pp->BackBufferHeight : 0,
                       pp ? pp->Windowed : -1, (unsigned long)hr);
    if (SUCCEEDED(hr)) {
        OverlayDeviceReset();
        HdrDeviceReset(dev);
        if (g_cfg.ultrawideFix == 2) UltrawideDeviceReset(dev, pp);
        HudDeviceReset(dev, pp);
    }
    s_resetDepth--;
    return hr;
}

static const char* ModuleOf(const void* p, char* buf, DWORD n)
{
    HMODULE mod = NULL;
    buf[0] = 0;
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCSTR)p, &mod) && mod && GetModuleFileNameA(mod, buf, n)) {
        const char* slash = strrchr(buf, '\\');
        return slash ? slash + 1 : buf;
    }
    return "?";
}

// the slot gets value only if it still holds expected
static bool SetSlot(int index, void* expected, void* value)
{
    DWORD old;
    if (!VirtualProtect(&s_vt[index], sizeof(void*), PAGE_EXECUTE_READWRITE, &old)) return false;
    bool done = InterlockedCompareExchangePointer(&s_vt[index], value, expected) == expected;
    VirtualProtect(&s_vt[index], sizeof(void*), old, &old);
    return done;
}

// the runtime's own code (d3d9.dll), as opposed to another module's hook
static bool InRuntime(void* p)
{
    static HMODULE d3d9 = GetModuleHandleA("d3d9.dll");
    HMODULE m = NULL;
    return d3d9 &&
           GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT, (LPCSTR)p, &m) &&
           m == d3d9;
}

static HRESULT STDMETHODCALLTYPE Diag_Present(IDirect3DDevice9* dev, const RECT* src, const RECT* dst, HWND wnd, const RGNDATA* dirty);

// The Direct3D runtime writes its own functions back into the device's vtable at times (seen right after
// the Reset at the start: from then on SetTexture, SetSamplerState and the draws went straight to d3d9.dll,
// so the anisotropic filtering, the texture detail and the frame dump never saw them). Every slot hooked
// here is checked each input frame and after a Reset; where the runtime's own function is back, ours goes
// in front of it again and calls on to that function (it may be another variant than the one noted at
// the start). A slot another module took is left to it: its hook may call through the vtable again.
static volatile LONG s_repatched;

static void RepatchSlots()
{
    static void* foreign[128];  // the last other module's hook seen in a slot, left to it
    static int logged;
    for (int i = 0; i < s_slotHookCount; i++) {
        SlotHook& h = s_slotHooks[i];
        void* cur = s_vt[h.index];
        if (cur == h.hook || cur == foreign[h.index] || !*h.orig) continue;
        if (!InRuntime(cur)) {
            char buf[MAX_PATH];
            Log("Direct3D: slot %d was taken over by %s, left to it", h.index, ModuleOf(cur, buf, sizeof(buf)));
            foreign[h.index] = cur;
            continue;
        }
        *h.orig = cur;  // before the slot changes, so a call meanwhile goes on to the runtime's function
        if (!SetSlot(h.index, cur, h.hook)) continue;  // changed meanwhile: the next check
        if (h.index == 37) {  // render targets were set past the hook meanwhile
            s_shadowRt = false;
            InterlockedExchange(&s_hudRtDirty, 1);
        }
        InterlockedIncrement(&s_repatched);
        if (logged++ < 20) Log("Direct3D: slot %d holds the runtime's function again, our hook goes in front of it", h.index);
    }
}

static void CheckPresentReset();

static void CheckSlotsLocked()
{
    if (!s_vt) return;
    RepatchSlots();
    CheckPresentReset();
}

void CheckD3DHooks()
{
    if (!s_vt || s_inReset) return;
    EnterCriticalSection(&s_hookLock);
    if (!s_inReset) CheckSlotsLocked();
    LeaveCriticalSection(&s_hookLock);
}

static void CheckPresentReset()
{
    char buf[MAX_PATH];
    static int logged;  // the first few times; a module that keeps taking it back would flood the log
    if (s_d3dPresent && s_vt[17] != (void*)Diag_Present) {
        void* other = s_vt[17];
        if (logged++ < 5)
            Log("Direct3D: Present was taken over by %s, our hook goes in front of it again", ModuleOf(other, buf, sizeof(buf)));
        s_origPresent = (Present_t)other;
        if (InRuntime(other)) s_d3dPresent = (Present_t)other;  // the runtime's own variant now
        SetSlot(17, other, (void*)Diag_Present);
    }
    if (s_d3dReset && s_vt[16] != (void*)Hook_Reset) {
        void* other = s_vt[16];
        if (logged++ < 5)
            Log("Direct3D: Reset was taken over by %s, our hook goes in front of it again", ModuleOf(other, buf, sizeof(buf)));
        s_origReset = (Reset_t)other;
        if (InRuntime(other)) s_d3dReset = (Reset_t)other;
        SetSlot(16, other, (void*)Hook_Reset);
    }
}

volatile DWORD g_lastPresent;  // GetTickCount of the last Present (OnInputFrame notices when it stops)

static HRESULT STDMETHODCALLTYPE Diag_Present(IDirect3DDevice9* dev, const RECT* src, const RECT* dst, HWND wnd, const RGNDATA* dirty)
{
    if (s_presentDepth) return s_d3dPresent(dev, src, dst, wnd, dirty);  // another hook called ours again
    s_presentDepth++;
    struct Leave {
        ~Leave() { s_presentDepth--; }
    } leave;
    SmaaPresent(dev);  // before the frame dump, the banners and HDR read the back buffer
    if (g_cfg.log) DumpAtPresent(dev);
    static DWORD frames, since;
    DWORD now = GetTickCount();
    frames++;
    if (!since) since = now;
    if (now - since >= 1000) {
        if (TestFeed* feed = GetTestFeed()) feed->fps = frames * 1000.0f / (now - since);
        frames = 0;
        since = now;
    }
    if (TestFeed* feed = GetTestFeed()) {
        if (feed->shotRequest) {
            CaptureBackBuffer(dev, feed->shotRequest);
            feed->shotRequest = 0;
        }
    }
    if (g_cfg.ultrawideFix == 2) UltrawidePresent(dev);  // its last touches to the back buffer, before HDR reads it
    // the banners after the ultrawide pillars are cleared, so that they are not wiped off
    if (g_cfg.steamLan) OnlinePresent(dev);
    MoviePresent(dev);
    if (PickupsWanted()) PickupsPresent(dev);
    HRESULT hr;
    StageState stages[16];
    memcpy(stages, s_stages, sizeof(stages));
    if (!HdrPresent(dev, &hr)) hr = s_origPresent(dev, src, dst, wnd, dirty);
    memcpy(s_stages, stages, sizeof(stages));
    if (s_dumpArmed) {  // the dump begins with the game's next frame
        s_dumpArmed = false;
        s_dumping = true;
    }
    if (g_cfg.log) {  // the device lost and back, the game window in the foreground or not
        static HRESULT lastHr = D3D_OK;
        static int lastFg = -1;
        if ((hr == D3DERR_DEVICELOST) != (lastHr == D3DERR_DEVICELOST))
            Log("Direct3D: Present %s", hr == D3DERR_DEVICELOST ? "reports the device lost" : "works again");
        lastHr = hr;
        DWORD pid = 0;
        GetWindowThreadProcessId(GetForegroundWindow(), &pid);
        int fg = pid == GetCurrentProcessId();
        if (fg != lastFg && lastFg >= 0) Log("window: the game %s the foreground", fg ? "has" : "lost");
        lastFg = fg;
    }
    if (g_cfg.log) {
        static DWORD hookSince;
        DWORD t = GetTickCount();
        if (!hookSince) hookSince = t;
        if (t - hookSince >= 10000) {
            hookSince = t;
            void** vt = *(void***)dev;
            char a[MAX_PATH], b[MAX_PATH];
            Log("hooks: %ld draws, %ld SetTexture, %ld CreateTexture in 10 s, %ld slots hooked again; device vtable %s (draw slot in %s, "
                "SetTexture slot in %s)",
                InterlockedExchange(&s_drawsSeen, 0), InterlockedExchange(&s_setTextureSeen, 0), InterlockedExchange(&s_createSeen, 0),
                InterlockedExchange(&s_repatched, 0),
                vt == s_vt ? "as hooked" : "another one", ModuleOf(vt[82], a, sizeof(a)), ModuleOf(vt[65], b, sizeof(b)));
            if (g_cfg.glassFix) Log("glass fix: %ld glass draws changed in 10 s", GlassTakeChangedDraws());
            if (s_texLoadHooked) {
                LONG fast = InterlockedExchange(&s_texLoadFast, 0);
                LONG pass = InterlockedExchange(&s_texLoadPass, 0);
                LONG fb = InterlockedExchange(&s_texLoadFallback, 0);
                if (fast || pass || fb)
                    Log("texture load fix: %ld single-mip fast, %ld passthrough, %ld fallback in 10 s", fast, pass, fb);
            }
        }
    }
    g_lastPresent = GetTickCount();
    FramePace();
    return hr;
}

static HRESULT STDMETHODCALLTYPE Diag_CreateDevice(IDirect3D9* d3d, UINT adapter, D3DDEVTYPE type, HWND focus, DWORD flags,
                                                    D3DPRESENT_PARAMETERS* pp, IDirect3DDevice9** out)
{
    Log("CreateDevice adapter=%u type=%d hwnd=%p fg=%p flags=%lx %ux%u fmt=%d windowed=%d refresh=%u interval=%x",
        adapter, type, focus, GetForegroundWindow(), flags, pp ? pp->BackBufferWidth : 0, pp ? pp->BackBufferHeight : 0,
        pp ? pp->BackBufferFormat : 0, pp ? pp->Windowed : -1, pp ? pp->FullScreen_RefreshRateInHz : 0,
        pp ? pp->PresentationInterval : 0);
    HdrPresentParams(d3d, adapter, focus, pp);
    ApplyQualityCap();  // the renderer is set up at the capped level
    // the object's own CreateDevice as it is now (with whatever the compatibility shim or an overlay put there)
    CreateDevice_t create = (CreateDevice_t)(*(void***)d3d)[16];
    HRESULT hr = create(d3d, adapter, type, focus, flags, pp, out);
    Log("CreateDevice -> %08lx", hr);
    if (SUCCEEDED(hr) && out && *out) {
        Log("available texture memory %u MB", (*out)->GetAvailableTextureMem() >> 20);
        LogForeignModules("after device");
        void** vt = *(void***)*out;
        bool ultrawide = g_cfg.ultrawideFix == 2;
        bool pickups = PickupsWanted();  // [DLC] Pickups=1 with the mode pack merged (dlcpickups.cpp)
        if (g_cfg.log || g_cfg.frameRate == 60 || g_cfg.steamLan || g_cfg.hdr || ultrawide || g_cfg.cutsceneSkip ||
            g_cfg.smaa || pickups) {
            // the device's own only: s_origPresent may be an overlay that chains back to Diag_Present
            if (PatchVtable(vt, 17, (void*)Diag_Present, (void**)&s_origPresent) &&
                (!s_d3dPresent || InRuntime((void*)s_origPresent)))
                s_d3dPresent = s_origPresent;  // the device's own, for nested calls (CheckD3DHooks)
        }
        if (g_cfg.steamLan || g_cfg.hdr || ultrawide || g_cfg.cutsceneSkip || g_cfg.smaa || g_cfg.anisotropy > 1 ||
            g_cfg.textureDetail > 0 || g_cfg.shadowResolution > 1 || g_cfg.glassFix || pickups) {
            // the overlay's font, the SMAA and HDR targets, the ultrawide surfaces and aspect, the samplers,
            // the glass fix's pixel shader
            if (PatchVtable(vt, 16, (void*)Hook_Reset, (void**)&s_origReset) &&
                (!s_d3dReset || InRuntime((void*)s_origReset)))
                s_d3dReset = s_origReset;
        }
        HdrDeviceCreated(*out);
        SmaaDeviceCreated(*out);
        PickupsDeviceCreated(*out);
        if (pickups)  // the scene's depth surface for the pickup boxes (dlcpickups.cpp)
            PatchVtable(vt, 39, (void*)Hook_SetDepthStencil, (void**)&s_origSetDepthStencil);
        s_device = *out;
        if (g_cfg.ultrawideFix == 2) UltrawideDeviceCreated(*out, pp, focus);
        HdrInstallUiHook();
        bool hudWant = HudPrepareDevice(*out, pp, focus);
        bool hudScale = hudWant && g_cfg.hudResolution != 1;
        bool hudOk16 = false;
        if (hudScale) {
            hudOk16 = PatchVtable(vt, 16, (void*)Hook_Reset, (void**)&s_origReset);
            if (hudOk16 && (!s_d3dReset || InRuntime((void*)s_origReset))) s_d3dReset = s_origReset;
        }
        if (g_cfg.anisotropy > 1 || g_cfg.textureDetail > 0) {
            PatchVtable(vt, 65, (void*)Hook_SetTexture, (void**)&s_origSetTexture);
            if (g_cfg.anisotropy > 1) Log("anisotropic filtering %dx", g_cfg.anisotropy);
            if (g_cfg.textureDetail > 0) Log("texture detail: the top %d mip levels skipped", g_cfg.textureDetail);
        }
        PatchVtable(vt, 69, (void*)Hook_SetSamplerState, (void**)&s_origSetSamplerState);  // filtering, edge clamp
        bool ok37 = PatchVtable(vt, 37, (void*)Hook_SetRenderTarget, (void**)&s_origSetRenderTarget);  // quad offset, frame dump
        if (g_cfg.log || g_cfg.shadowResolution > 1 || hudScale) {  // shadow maps, 3D HUD, and survey (Log=1)
            SurveyInit();
            ShadowFactorFor(*out);
            bool ok23 = PatchVtable(vt, 23, (void*)Hook_CreateTexture, (void**)&s_origCreateTexture);
            bool ok43 = PatchVtable(vt, 43, (void*)Hook_Clear, (void**)&s_origClear);
            bool ok47 = PatchVtable(vt, 47, (void*)Hook_SetViewport, (void**)&s_origSetViewport);
            bool ok75 = PatchVtable(vt, 75, (void*)Hook_SetScissorRect, (void**)&s_origSetScissorRect);
            bool ok29 = hudScale && PatchVtable(vt, 29, (void*)Hook_CreateDepthStencil, (void**)&s_origCreateDepthStencil);
            // PatchVtable also succeeds when another module keeps a slot; scaling needs every hook in place
            hudScale = hudScale && hudOk16 && ok37 && ok23 && ok29 && ok43 && ok47 && ok75 &&
                       vt[16] == (void*)Hook_Reset && vt[23] == (void*)Hook_CreateTexture &&
                       vt[29] == (void*)Hook_CreateDepthStencil && vt[37] == (void*)Hook_SetRenderTarget &&
                       vt[43] == (void*)Hook_Clear && vt[47] == (void*)Hook_SetViewport &&
                       vt[75] == (void*)Hook_SetScissorRect;
            if (s_shadowFactor > 1) Log("shadow maps: %ux resolution", s_shadowFactor);
        }
        DecalsInit();
        if (DecalsActive()) {  // DecalDetail: the car textures as they are made, the compositor's mip copies
            PatchVtable(vt, 23, (void*)Hook_CreateTexture, (void**)&s_origCreateTexture);
            PatchVtable(vt, 34, (void*)Hook_StretchRect, (void**)&s_origStretchRect);
        }
        if (hudWant) HudActivate(hudScale);
        if (g_cfg.log || g_cfg.glassFix) {  // the frame dump's draw lines; the glass fix's blend change
            PatchVtable(vt, 81, (void*)Hook_DrawPrimitive, (void**)&s_origDrawPrimitive);
            PatchVtable(vt, 82, (void*)Hook_DrawIndexedPrimitive, (void**)&s_origDrawIndexedPrimitive);
            PatchVtable(vt, 83, (void*)Hook_DrawPrimitiveUP, (void**)&s_origDrawPrimitiveUP);
            PatchVtable(vt, 84, (void*)Hook_DrawIndexedPrimitiveUP, (void**)&s_origDrawIndexedPrimitiveUP);
        }
        if (g_cfg.glassFix) {  // the glass pixel shaders tagged when made, the one set noted (glass.cpp)
            GlassDeviceCreated(flags);
            PatchVtable(vt, 106, (void*)Hook_CreatePixelShader, (void**)&s_origCreatePixelShader);
            PatchVtable(vt, 107, (void*)Hook_SetPixelShader, (void**)&s_origSetPixelShader);
        }
        if (g_cfg.log) {  // frame dump on F9
            PatchVtable(vt, 34, (void*)Hook_StretchRect, (void**)&s_origStretchRect);
            // shadow map survey: creation all along, the rest in the dumped frame
            PatchVtable(vt, 25, (void*)Hook_CreateCubeTexture, (void**)&s_origCreateCubeTexture);
            PatchVtable(vt, 28, (void*)Hook_CreateRenderTarget, (void**)&s_origCreateRenderTarget);
            PatchVtable(vt, 29, (void*)Hook_CreateDepthStencil, (void**)&s_origCreateDepthStencil);
            PatchVtable(vt, 39, (void*)Hook_SetDepthStencil, (void**)&s_origSetDepthStencil);
            // the shaders by the hash of their code, for the dump's draw lines and DumpWatchPS
            if (!s_shaderLockReady) {
                InitializeCriticalSection(&s_shaderLock);
                s_shaders = (ShaderInfo*)calloc(kShaderSlots, sizeof(ShaderInfo));  // NULL: shaders go unnamed
                s_shaderLockReady = true;
            }
            PatchVtable(vt, 91, (void*)Hook_CreateVertexShader, (void**)&s_origCreateVertexShader);
            PatchVtable(vt, 106, (void*)Hook_CreatePixelShader, (void**)&s_origCreatePixelShader);
            Log("frame dump: F9, %d watched pixel shaders ([Debug] DumpWatchPS)", g_cfg.dumpWatchCount);
        }
        s_vt = vt;  // the checks start once every slot is in place
    }
    return hr;
}

// The IDirect3D9 the game gets from Direct3DCreate9 (#35): every method goes to the object d3d9.dll made, and
// CreateDevice through Diag_CreateDevice. The fix used to write its CreateDevice into slot 16 of that object's
// vtable, which d3d9.dll shares with every module in the process. The Windows compatibility shim (apphelp.dll,
// which Windows applies to this game) hooks the same vtable and can write the slot again after the fix; the game
// then made its device past the fix (30 fps, no HDR, no SMAA). Nobody else knows this object, so its CreateDevice
// stays the fix's; the shim's and an overlay's hooks still run, as the real object's CreateDevice. Only this object
// is the fix's: the device's GetDirect3D and the HDR code keep the real one, which the device holds on to.
class D3D9Wrap : public IDirect3D9 {
public:
    explicit D3D9Wrap(IDirect3D9* real) : m_real(real), m_refs(1) {}
    STDMETHOD(QueryInterface)(REFIID riid, void** ppv) override
    {
        if (!ppv) return E_POINTER;
        if (riid == __uuidof(IUnknown) || riid == __uuidof(IDirect3D9)) {
            *ppv = this;
            AddRef();
            return S_OK;
        }
        return m_real->QueryInterface(riid, ppv);  // IDirect3D9Ex and the like: the real object
    }
    STDMETHOD_(ULONG, AddRef)() override { return (ULONG)InterlockedIncrement(&m_refs); }
    STDMETHOD_(ULONG, Release)() override
    {
        ULONG n = (ULONG)InterlockedDecrement(&m_refs);
        if (!n) {
            m_real->Release();
            delete this;
        }
        return n;
    }
    STDMETHOD(RegisterSoftwareDevice)(void* init) override { return m_real->RegisterSoftwareDevice(init); }
    STDMETHOD_(UINT, GetAdapterCount)() override { return m_real->GetAdapterCount(); }
    STDMETHOD(GetAdapterIdentifier)(UINT a, DWORD flags, D3DADAPTER_IDENTIFIER9* id) override
    {
        return m_real->GetAdapterIdentifier(a, flags, id);
    }
    STDMETHOD_(UINT, GetAdapterModeCount)(UINT a, D3DFORMAT f) override { return m_real->GetAdapterModeCount(a, f); }
    STDMETHOD(EnumAdapterModes)(UINT a, D3DFORMAT f, UINT mode, D3DDISPLAYMODE* dm) override
    {
        return m_real->EnumAdapterModes(a, f, mode, dm);
    }
    STDMETHOD(GetAdapterDisplayMode)(UINT a, D3DDISPLAYMODE* dm) override { return m_real->GetAdapterDisplayMode(a, dm); }
    STDMETHOD(CheckDeviceType)(UINT a, D3DDEVTYPE type, D3DFORMAT display, D3DFORMAT back, BOOL windowed) override
    {
        return m_real->CheckDeviceType(a, type, display, back, windowed);
    }
    STDMETHOD(CheckDeviceFormat)(UINT a, D3DDEVTYPE type, D3DFORMAT display, DWORD usage, D3DRESOURCETYPE rtype,
                                 D3DFORMAT f) override
    {
        return m_real->CheckDeviceFormat(a, type, display, usage, rtype, f);
    }
    STDMETHOD(CheckDeviceMultiSampleType)(UINT a, D3DDEVTYPE type, D3DFORMAT f, BOOL windowed, D3DMULTISAMPLE_TYPE ms,
                                          DWORD* quality) override
    {
        return m_real->CheckDeviceMultiSampleType(a, type, f, windowed, ms, quality);
    }
    STDMETHOD(CheckDepthStencilMatch)(UINT a, D3DDEVTYPE type, D3DFORMAT display, D3DFORMAT target,
                                      D3DFORMAT depth) override
    {
        return m_real->CheckDepthStencilMatch(a, type, display, target, depth);
    }
    STDMETHOD(CheckDeviceFormatConversion)(UINT a, D3DDEVTYPE type, D3DFORMAT src, D3DFORMAT dst) override
    {
        return m_real->CheckDeviceFormatConversion(a, type, src, dst);
    }
    STDMETHOD(GetDeviceCaps)(UINT a, D3DDEVTYPE type, D3DCAPS9* caps) override { return m_real->GetDeviceCaps(a, type, caps); }
    STDMETHOD_(HMONITOR, GetAdapterMonitor)(UINT a) override { return m_real->GetAdapterMonitor(a); }
    STDMETHOD(CreateDevice)(UINT a, D3DDEVTYPE type, HWND focus, DWORD flags, D3DPRESENT_PARAMETERS* pp,
                            IDirect3DDevice9** out) override
    {
        return Diag_CreateDevice(m_real, a, type, focus, flags, pp, out);
    }

private:
    IDirect3D9* m_real;
    volatile LONG m_refs;
};

// the module an address lies in, as "name+offset", and whether it is SplitSecond.exe
static bool CallerName(const void* at, char* out, size_t n)
{
    HMODULE m = NULL;
    char path[MAX_PATH] = "";
    if (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           (LPCSTR)at, &m) && m && GetModuleFileNameA(m, path, MAX_PATH)) {
        const char* slash = strrchr(path, '\\');
        _snprintf_s(out, n, _TRUNCATE, "%s+0x%lX", slash ? slash + 1 : path, (unsigned long)((const BYTE*)at - (const BYTE*)m));
    } else {
        _snprintf_s(out, n, _TRUNCATE, "%p (no module)", at);
    }
    return m && m == GetModuleHandleA(NULL);
}

// the game's import slot of dll!name, found by the name (FindImport goes by the value, which a shim may change)
static void** GameImportByName(const char* dll, const char* name)
{
    BYTE* base = (BYTE*)GetModuleHandleA(NULL);
    IMAGE_NT_HEADERS* nt = (IMAGE_NT_HEADERS*)(base + ((IMAGE_DOS_HEADER*)base)->e_lfanew);
    IMAGE_DATA_DIRECTORY dir = nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_IMPORT];
    if (!dir.VirtualAddress || !dir.Size) return NULL;
    for (IMAGE_IMPORT_DESCRIPTOR* d = (IMAGE_IMPORT_DESCRIPTOR*)(base + dir.VirtualAddress); d->Name; d++) {
        if (!d->FirstThunk || !d->OriginalFirstThunk || lstrcmpiA((const char*)(base + d->Name), dll) != 0) continue;
        IMAGE_THUNK_DATA* names = (IMAGE_THUNK_DATA*)(base + d->OriginalFirstThunk);
        for (int i = 0; names[i].u1.AddressOfData; i++) {
            if (IMAGE_SNAP_BY_ORDINAL(names[i].u1.Ordinal)) continue;
            IMAGE_IMPORT_BY_NAME* by = (IMAGE_IMPORT_BY_NAME*)(base + names[i].u1.AddressOfData);
            if (!strcmp((const char*)by->Name, name)) return (void**)(base + d->FirstThunk) + i;
        }
    }
    return NULL;
}

// Direct3DCreate9, every call (#35). Every call of the game's gets the fix's IDirect3D9: the game makes three, two to
// look at the adapter, released again, and the one it makes its device on; the fix used to take only the first call
// and missed the device on some starts (30 fps, no HDR, no SMAA). Other modules' calls get d3d9's object unchanged.
// The Steam overlay hooks Direct3DCreate9 too, on some starts in front of the fix, so the game's calls can come
// through the overlay's hook: the game's are those with SplitSecond.exe among their first three return addresses.
// Frame pointers here, so that the walk starts at this function's caller.
#pragma optimize("y", off)
static IDirect3D9* WINAPI Diag_Direct3DCreate9(UINT sdk)
{
    void* frames[3] = {};
    USHORT depth = RtlCaptureStackBackTrace(1, 3, frames, NULL);  // [0] = the caller of Direct3DCreate9
    if (!depth) {
        frames[0] = _ReturnAddress();
        depth = 1;
    }
    char caller[300] = "", one[96];
    bool game = false;
    for (USHORT i = 0; i < depth; i++) {
        game |= CallerName(frames[i], one, sizeof(one));
        if (i) strcat_s(caller, " < ");
        strcat_s(caller, one);
    }
    if (!s_create9Tramp) {  // the prologue could not be moved: take it back out, the first call is all we see
        DWORD old;
        VirtualProtect((void*)s_origCreate9, 5, PAGE_EXECUTE_READWRITE, &old);
        memcpy((void*)s_origCreate9, s_create9Prologue, 5);
        VirtualProtect((void*)s_origCreate9, 5, old, &old);
        FlushInstructionCache(GetCurrentProcess(), (void*)s_origCreate9, 5);
        game = true;
    }
    static volatile LONG s_gameCalls;
    bool first = game && InterlockedIncrement(&s_gameCalls) == 1;

    // DumpTextures=1: the textures are written before the game makes its device, then the game ends
    if (first && g_cfg.dumpTextures) RunTextureDump();
    IDirect3D9* d3d = (s_create9Tramp ? s_create9Tramp : s_origCreate9)(sdk);
    Log("Direct3DCreate9(%u) from %s -> %p, %u adapters", sdk, caller, d3d, d3d ? d3d->GetAdapterCount() : 0);
    if (!d3d) return d3d;
    if (!game) {
        Log("Direct3DCreate9: not the game's call, its IDirect3D9 is left as it is");
        return d3d;
    }
    if (first) {
        for (UINT a = 0; a < d3d->GetAdapterCount(); a++) {
            D3DADAPTER_IDENTIFIER9 id;
            D3DDISPLAYMODE dm;
            if (SUCCEEDED(d3d->GetAdapterIdentifier(a, 0, &id)) && SUCCEEDED(d3d->GetAdapterDisplayMode(a, &dm)))
                Log("  adapter %u: %s %ux%u@%u modes=%u, vendor %04lX device %04lX driver %u.%u.%u.%u", a, id.Description,
                    dm.Width, dm.Height, dm.RefreshRate, d3d->GetAdapterModeCount(a, D3DFMT_X8R8G8B8), id.VendorId,
                    id.DeviceId, HIWORD(id.DriverVersion.HighPart), LOWORD(id.DriverVersion.HighPart),
                    HIWORD(id.DriverVersion.LowPart), LOWORD(id.DriverVersion.LowPart));
        }
    }
    if (D3D9Wrap* wrap = new (std::nothrow) D3D9Wrap(d3d)) {
        Log("Direct3DCreate9: the game gets the fix's IDirect3D9 %p (CreateDevice through the fix)", (void*)wrap);
        return wrap;
    }
    Log("Direct3DCreate9: out of memory for the fix's IDirect3D9, the device is not hooked");
    return d3d;
}
#pragma optimize("", on)

void InstallD3DHooks()
{
    HMODULE d3d9 = GetModuleHandleA("d3d9.dll");
    if (!d3d9) d3d9 = LoadLibraryA("d3d9.dll");
    s_origCreate9 = d3d9 ? (Direct3DCreate9_t)GetProcAddress(d3d9, "Direct3DCreate9") : NULL;
    if (!s_origCreate9) return;
    InitializeCriticalSection(&s_hookLock);
    memcpy(s_create9Prologue, (void*)s_origCreate9, 5);
    // the usual hot-patch prologue (mov edi,edi; push ebp; mov ebp,esp) is three whole instructions without
    // addresses in them: they run unchanged from a trampoline, which then jumps on behind them
    static const BYTE kPrologue[5] = { 0x8B, 0xFF, 0x55, 0x8B, 0xEC };
    if (!memcmp(s_create9Prologue, kPrologue, 5)) {
        if (BYTE* tramp = (BYTE*)VirtualAlloc(NULL, 16, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE)) {
            memcpy(tramp, s_create9Prologue, 5);
            tramp[5] = 0xE9;
            *(DWORD*)(tramp + 6) = ((DWORD)s_origCreate9 + 5) - ((DWORD)tramp + 10);
            DWORD old;
            VirtualProtect(tramp, 16, PAGE_EXECUTE_READ, &old);
            FlushInstructionCache(GetCurrentProcess(), tramp, 16);
            s_create9Tramp = (Direct3DCreate9_t)tramp;
        }
    }
    BYTE jmp[5] = { 0xE9 };
    *(DWORD*)(jmp + 1) = (DWORD)Diag_Direct3DCreate9 - ((DWORD)s_origCreate9 + 5);
    DWORD old;
    VirtualProtect((void*)s_origCreate9, 5, PAGE_EXECUTE_READWRITE, &old);
    memcpy((void*)s_origCreate9, jmp, 5);
    VirtualProtect((void*)s_origCreate9, 5, old, &old);
    FlushInstructionCache(GetCurrentProcess(), (void*)s_origCreate9, 5);

    // where the game's own import goes: the hooked function, or something in front of it (for the log)
    char hooked[96], import[96] = "not found";
    CallerName((void*)s_origCreate9, hooked, sizeof(hooked));
    if (void** slot = GameImportByName("d3d9.dll", "Direct3DCreate9")) CallerName(*slot, import, sizeof(import));
    Log("Direct3DCreate9 hooked at %s (%s), the game's import goes to %s", hooked,
        s_create9Tramp ? "every call" : "first call only", import);
}
