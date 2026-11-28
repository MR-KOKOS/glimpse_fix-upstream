// DecalDetail: the cars' composited paint, numbers and decals in a race.
//
// The vehicle compositor (0x420630, "Compositor Compressor Thread") renders each car's livery with its
// decals into a 1024x2048 A8R8G8B8 render target; the front end shows that target as it is. For a race
// it is copied into a second 1024x2048 target with a full mip chain (0x4207D3), level by level with a
// point-filtered StretchRect straight from the full-size picture (0xA1E220 -> 0x511900), and then each
// level is read back and compressed on the CPU into the car's texture (0xA1EB70 -> 0xA1E960): DXT1, made
// at 0x7966C0 as 1024x2048 for the player's car in single player and 1024x1024 for every other car, with
// a quick encoder (per-channel min/max inset by 1/16, nearest of four colours; a block with any texel
// under alpha 0x70 drops to three colours and transparent black).
//
// DecalDetail=1/2 takes both steps out of the way:
// * the mip levels of the compositor's target are made from the level above with a linear filter
//   (a 2x2 box) instead of point samples of the full picture;
// * the car textures (1 = the player's 1024x2048 one, 2 = every car's) are made A8R8G8B8. The game still
//   compresses into them, but into a scratch buffer handed out by LockRect; the level itself is filled
//   from the read-back picture the game has locked at that moment, box-filtered to the car texture's
//   size and with alpha cut at 0x70 as the DXT1 blocks do, so the shading sees the same alpha.
//   Should that picture not be found, the game's DXT1 blocks are decoded into the level (stock look).
// Texture vtable slots LockRect (19) and UnlockRect (20) of the Direct3D runtime are wrapped for this;
// nothing of the game's code is called.

#include "common.h"
#include <d3d9.h>

typedef HRESULT(STDMETHODCALLTYPE* TexLockRect_t)(IDirect3DTexture9*, UINT, D3DLOCKED_RECT*, const RECT*, DWORD);
typedef HRESULT(STDMETHODCALLTYPE* TexUnlockRect_t)(IDirect3DTexture9*, UINT);
typedef HRESULT(STDMETHODCALLTYPE* StretchRect_t)(IDirect3DDevice9*, IDirect3DSurface9*, const RECT*, IDirect3DSurface9*,
                                                  const RECT*, D3DTEXTUREFILTERTYPE);

// Steam build 385319: the return addresses the creations are told apart by
static const DWORD kTargetCall = 0x00510DE3;     // CreateTexture in the texture wrapper 0x510D30
static const int kTargetCallerWord = 18;         // its caller's return address, words above the hook's
static const DWORD kTargetCaller = 0x007967A2;   // 0x7966C0: the per-car DXT1 textures of the race
static const DWORD kStagingCall = 0x00A1EC03;    // 0xA1EB70: the system memory copy read back per level
static const DWORD kMipCall = 0x00510A9C;        // CreateTexture in the target wrapper 0x510990
static const int kMipCallerWord = 19;
static const DWORD kMipCaller = 0x004207D3;      // 0x420630: the compositor's mipmapped target

static bool s_on;
static CRITICAL_SECTION s_lock;

struct VtSlot {
    void** vt;
    void* lockOrig;
    void* unlockOrig;
};
static VtSlot s_vts[4];

static IDirect3DTexture9* volatile s_targets[16];  // car textures made A8R8G8B8
static IDirect3DTexture9* volatile s_staging;      // the compressor's read-back copy
static IDirect3DTexture9* volatile s_mip;          // the compositor's mipmapped target
static BYTE* s_scratch;                            // the game's DXT1 blocks go here
static const UINT kScratchBytes = 1024 * 2048 / 2;

// the read-back level the compressor has locked, on its thread
struct Capture {
    DWORD thread;
    UINT level, w, h;
    const BYTE* bits;
    INT pitch;
    bool valid;
};
static Capture s_cap;

// a car texture level the game has locked
struct Pending {
    IDirect3DTexture9* tex;
    DWORD thread;
    UINT level, w, h, levels;
    BYTE* bits;
    INT pitch;
    bool locked, filled;
};
static Pending s_pend;
static volatile LONG s_filled, s_decoded;

static bool IsTarget(IDirect3DTexture9* t)
{
    for (IDirect3DTexture9* e : s_targets)
        if (e == t) return true;
    return false;
}

static void Forget(IDirect3DTexture9* t)
{
    for (IDirect3DTexture9* volatile& e : s_targets)
        if (e == t) e = NULL;
    if (s_staging == t) s_staging = NULL;
    if (s_mip == t) s_mip = NULL;
}

static VtSlot* SlotsFor(IDirect3DTexture9* t)
{
    void** vt = *(void***)t;
    for (VtSlot& s : s_vts)
        if (s.vt == vt) return &s;
    return NULL;
}

static HRESULT STDMETHODCALLTYPE Hook_TexLockRect(IDirect3DTexture9* self, UINT level, D3DLOCKED_RECT* lr, const RECT* r, DWORD flags);
static HRESULT STDMETHODCALLTYPE Hook_TexUnlockRect(IDirect3DTexture9* self, UINT level);

// LockRect and UnlockRect of the texture's class, once per vtable (the runtime's classes share them)
static bool WrapClass(IDirect3DTexture9* t)
{
    void** vt = *(void***)t;
    bool ok = false;
    EnterCriticalSection(&s_lock);
    for (VtSlot& s : s_vts) {
        if (s.vt == vt) {
            ok = true;
            break;
        }
        if (!s.vt) {
            if (vt[19] == (void*)Hook_TexLockRect) {  // a class sharing the slots' code: already ours
                ok = false;
                break;
            }
            // the originals noted before the slots change, so a call meanwhile finds them
            s.lockOrig = vt[19];
            s.unlockOrig = vt[20];
            s.vt = vt;
            DWORD old;
            if (VirtualProtect(&vt[19], 2 * sizeof(void*), PAGE_EXECUTE_READWRITE, &old)) {
                vt[19] = (void*)Hook_TexLockRect;
                vt[20] = (void*)Hook_TexUnlockRect;
                VirtualProtect(&vt[19], 2 * sizeof(void*), old, &old);
                ok = true;
            }
            break;
        }
    }
    LeaveCriticalSection(&s_lock);
    return ok;
}

void DecalsInit()
{
    static bool done;
    if (done) return;
    done = true;
    s_on = g_cfg.decalDetail > 0 && CurrentBuild() == BUILD_STEAM;
    if (!s_on) {
        if (g_cfg.decalDetail > 0) Log("car decals: not this build, left as the game's");
        return;
    }
    InitializeCriticalSection(&s_lock);
    s_scratch = (BYTE*)VirtualAlloc(NULL, kScratchBytes, MEM_COMMIT | MEM_RESERVE, PAGE_READWRITE);
    Log("car decals: filtered mip levels, %s uncompressed", g_cfg.decalDetail >= 2 ? "every car's texture" : "the player's car texture");
}

bool DecalsActive() { return s_on; }

static bool StackCall(const DWORD* sp, DWORD call, int callerWord, DWORD caller)
{
    const NT_TIB* tib = (const NT_TIB*)NtCurrentTeb();
    const BYTE* lo = (const BYTE*)tib->StackLimit;
    const BYTE* hi = (const BYTE*)tib->StackBase;
    if ((const BYTE*)sp < lo || (const BYTE*)(sp + callerWord + 1) > hi) return false;
    return sp[0] == call && (callerWord < 0 || sp[callerWord] == caller);
}

// CreateTexture: the format to make the texture in (the car textures in A8R8G8B8)
D3DFORMAT DecalsFormatFor(const DWORD* sp, UINT w, UINT h, UINT levels, DWORD usage, D3DFORMAT fmt, D3DPOOL pool)
{
    if (!s_on || !s_scratch || fmt != D3DFMT_DXT1 || w != 1024 || (h != 1024 && h != 2048) || levels != 0 || usage != 0 ||
        pool != D3DPOOL_MANAGED)
        return fmt;
    if (h != 2048 && g_cfg.decalDetail < 2) return fmt;  // 1: the player's car only
    return StackCall(sp, kTargetCall, kTargetCallerWord, kTargetCaller) ? D3DFMT_A8R8G8B8 : fmt;
}

// CreateTexture made a texture (every one, so a new texture at an old one's address is not taken for it).
// False for a car texture made in A8R8G8B8 that could not be tagged: the caller makes it again as asked.
bool DecalsTextureCreated(IDirect3DTexture9* t, const DWORD* sp, UINT w, UINT h, UINT levels, DWORD usage, D3DFORMAT asked,
                          D3DFORMAT made, D3DPOOL pool)
{
    if (!s_on || !t) return true;
    Forget(t);
    if (made != asked) {  // a car texture
        if (!WrapClass(t)) return false;
        for (IDirect3DTexture9* volatile& e : s_targets)
            if (!e) {
                e = t;
                static int logged;
                if (logged++ < 16) Log("car decals: car texture %ux%u in A8R8G8B8 instead of DXT1 (%lu levels)", w, h, t->GetLevelCount());
                return true;
            }
        return false;  // no room (more than 16 cars alive): as the game
    }
    if (asked == D3DFMT_A8R8G8B8 && pool == D3DPOOL_SYSTEMMEM && usage == 0 && w == 1024 && StackCall(sp, kStagingCall, -1, 0)) {
        if (WrapClass(t)) s_staging = t;
        return true;
    }
    if (asked == D3DFMT_A8R8G8B8 && pool == D3DPOOL_DEFAULT && usage == D3DUSAGE_RENDERTARGET && w == 1024 && h == 2048 &&
        levels == 0 && StackCall(sp, kMipCall, kMipCallerWord, kMipCaller))
        s_mip = t;
    return true;
}

// StretchRect: the compositor's mip levels from the level above, linearly filtered. True if done here.
bool DecalsStretchRect(StretchRect_t orig, IDirect3DDevice9* dev, IDirect3DSurface9* src, const RECT* sr, IDirect3DSurface9* dst,
                       const RECT* dr, D3DTEXTUREFILTERTYPE filter, HRESULT* hr)
{
    IDirect3DTexture9* mip = s_mip;
    if (!s_on || !mip || filter != D3DTEXF_POINT || sr || dr || !src || !dst) return false;
    IDirect3DTexture9* c = NULL;
    if (FAILED(dst->GetContainer(IID_IDirect3DTexture9, (void**)&c)) || !c) return false;
    bool ours = c == mip;
    c->Release();
    if (!ours) return false;  // dst lives, so a container at that address is the live compositor target
    DWORD n = mip->GetLevelCount();
    IDirect3DSurface9* prev = NULL;
    bool done = false;
    for (DWORD k = 1; k < n && !done; k++) {
        IDirect3DSurface9* s = NULL;
        if (FAILED(mip->GetSurfaceLevel(k, &s)) || !s) break;
        if (s == dst) {
            if (SUCCEEDED(mip->GetSurfaceLevel(k - 1, &prev)) && prev) {
                *hr = orig(dev, prev, NULL, dst, NULL, D3DTEXF_LINEAR);
                if (FAILED(*hr)) *hr = orig(dev, src, NULL, dst, NULL, D3DTEXF_LINEAR);  // from the full picture
                if (FAILED(*hr)) *hr = orig(dev, src, sr, dst, dr, filter);              // as the game
                static int logged;
                if (logged++ < 2) Log("car decals: compositor mip level %lu filtered (%08lx)", k, *hr);
                prev->Release();
                done = true;
            }
        }
        s->Release();
    }
    return done;
}

// ------------------------------------------------------------ texels

// box average of rx x ry read-back texels per car texel, alpha cut at 0x70 as the game's DXT1 blocks
static void FillFromPicture(const BYTE* src, INT srcPitch, UINT sw, UINT sh, BYTE* dst, INT dstPitch, UINT dw, UINT dh)
{
    UINT rx = dw ? sw / dw : 1, ry = dh ? sh / dh : 1;  // as the game: (src >> level) / (dst >> level)
    if (!rx) rx = 1;
    if (!ry) ry = 1;
    UINT n = rx * ry;
    for (UINT y = 0; y < dh; y++) {
        DWORD* out = (DWORD*)(dst + (size_t)y * dstPitch);
        for (UINT x = 0; x < dw; x++) {
            UINT sum[4] = {};
            for (UINT j = 0; j < ry; j++) {
                UINT yy = y * ry + j;
                if (yy >= sh) yy = sh - 1;
                const BYTE* row = src + (size_t)yy * srcPitch;
                for (UINT i = 0; i < rx; i++) {
                    UINT xx = x * rx + i;
                    if (xx >= sw) xx = sw - 1;
                    const BYTE* p = row + xx * 4;
                    sum[0] += p[0], sum[1] += p[1], sum[2] += p[2], sum[3] += p[3];
                }
            }
            DWORD a = sum[3] / n;
            out[x] = a < 0x70 ? 0 : 0xFF000000u | (sum[2] / n) << 16 | (sum[1] / n) << 8 | (sum[0] / n);
        }
    }
}

static DWORD Expand565(WORD c)
{
    DWORD r = (c >> 11) & 31, g = (c >> 5) & 63, b = c & 31;
    return 0xFF000000u | ((r << 3) | (r >> 2)) << 16 | ((g << 2) | (g >> 4)) << 8 | ((b << 3) | (b >> 2));
}

static DWORD Mix(DWORD a, DWORD b, UINT wa, UINT wb, UINT d)
{
    DWORD out = 0xFF000000u;
    for (int s = 0; s < 24; s += 8) out |= ((((a >> s) & 255) * wa + ((b >> s) & 255) * wb) / d) << s;
    return out;
}

// the game's DXT1 blocks decoded into the level: the stock picture, when the read-back was not found
static void DecodeDxt1(const BYTE* blocks, UINT bpitch, BYTE* dst, INT dstPitch, UINT w, UINT h)
{
    for (UINT by = 0; by < (h + 3) / 4; by++)
        for (UINT bx = 0; bx < (w + 3) / 4; bx++) {
            const BYTE* b = blocks + (size_t)by * bpitch + bx * 8;
            WORD c0 = (WORD)(b[0] | b[1] << 8), c1 = (WORD)(b[2] | b[3] << 8);
            DWORD idx = b[4] | b[5] << 8 | b[6] << 16 | (DWORD)b[7] << 24;
            DWORD pal[4];
            pal[0] = Expand565(c0);
            pal[1] = Expand565(c1);
            if (c0 > c1) {
                pal[2] = Mix(pal[0], pal[1], 2, 1, 3);
                pal[3] = Mix(pal[0], pal[1], 1, 2, 3);
            } else {
                pal[2] = Mix(pal[0], pal[1], 1, 1, 2);
                pal[3] = 0;
            }
            for (UINT y = 0; y < 4; y++) {
                UINT py = by * 4 + y;
                if (py >= h) break;
                DWORD* out = (DWORD*)(dst + (size_t)py * dstPitch);
                for (UINT x = 0; x < 4; x++) {
                    UINT px = bx * 4 + x;
                    if (px < w) out[px] = pal[(idx >> (2 * (y * 4 + x))) & 3];
                }
            }
        }
}

// the last level (1x1 or 1x2), which the game's loop leaves out, from the one above it
static void FillLastLevel(TexLockRect_t lockOrig, TexUnlockRect_t unlockOrig, IDirect3DTexture9* t, UINT level, const BYTE* above,
                          INT abovePitch, UINT aw, UINT ah)
{
    D3DSURFACE_DESC d;
    D3DLOCKED_RECT lr;
    if (FAILED(t->GetLevelDesc(level, &d)) || FAILED(lockOrig(t, level, &lr, NULL, 0))) return;
    FillFromPicture(above, abovePitch, aw, ah, (BYTE*)lr.pBits, lr.Pitch, d.Width, d.Height);
    unlockOrig(t, level);
}

// ------------------------------------------------------------ the texture class hooks

static HRESULT STDMETHODCALLTYPE Hook_TexLockRect(IDirect3DTexture9* self, UINT level, D3DLOCKED_RECT* lr, const RECT* r, DWORD flags)
{
    VtSlot* vs = SlotsFor(self);
    TexLockRect_t orig = vs ? (TexLockRect_t)vs->lockOrig : NULL;
    if (!orig) return D3DERR_INVALIDCALL;
    if (self == s_staging) {
        HRESULT hr = orig(self, level, lr, r, flags);
        D3DSURFACE_DESC d;
        if (SUCCEEDED(hr) && lr && !r && SUCCEEDED(self->GetLevelDesc(level, &d)) && d.Format == D3DFMT_A8R8G8B8) {
            EnterCriticalSection(&s_lock);
            s_cap = { GetCurrentThreadId(), level, d.Width, d.Height, (const BYTE*)lr->pBits, lr->Pitch, true };
            LeaveCriticalSection(&s_lock);
        }
        return hr;
    }
    if (!IsTarget(self) || !lr) return orig(self, level, lr, r, flags);
    D3DSURFACE_DESC d;
    if (FAILED(self->GetLevelDesc(level, &d)) || d.Format != D3DFMT_A8R8G8B8) return orig(self, level, lr, r, flags);
    EnterCriticalSection(&s_lock);
    if (s_pend.tex) {  // one at a time: another lock of a car texture meanwhile goes through as it is
        LeaveCriticalSection(&s_lock);
        return orig(self, level, lr, r, flags);
    }
    D3DLOCKED_RECT real = {};
    HRESULT hr = orig(self, level, &real, NULL, 0);
    s_pend = { self, GetCurrentThreadId(), level, d.Width, d.Height, self->GetLevelCount(), (BYTE*)real.pBits, real.Pitch,
               SUCCEEDED(hr) && real.pBits, false };
    if (s_pend.locked && s_cap.valid && s_cap.thread == s_pend.thread && s_cap.level == level) {
        FillFromPicture(s_cap.bits, s_cap.pitch, s_cap.w, s_cap.h, s_pend.bits, s_pend.pitch, d.Width, d.Height);
        s_pend.filled = true;
        InterlockedIncrement(&s_filled);
    }
    s_cap.valid = false;
    // the game's DXT1 blocks: one row of 4x4 blocks per pitch (at most 1024x2048 / 2 bytes, see DecalsFormatFor)
    UINT bpitch = ((d.Width + 3) / 4) * 8;
    size_t bytes = (size_t)bpitch * ((d.Height + 3) / 4);
    memset(s_scratch, 0, bytes <= kScratchBytes ? bytes : kScratchBytes);
    lr->pBits = s_scratch;
    lr->Pitch = (INT)bpitch;
    LeaveCriticalSection(&s_lock);
    return D3D_OK;
}

static HRESULT STDMETHODCALLTYPE Hook_TexUnlockRect(IDirect3DTexture9* self, UINT level)
{
    VtSlot* vs = SlotsFor(self);
    TexUnlockRect_t orig = vs ? (TexUnlockRect_t)vs->unlockOrig : NULL;
    if (!orig) return D3DERR_INVALIDCALL;
    if (self == s_staging) {  // the picture is no longer there to be read
        EnterCriticalSection(&s_lock);
        s_cap.valid = false;
        LeaveCriticalSection(&s_lock);
        return orig(self, level);
    }
    if (self != s_pend.tex) return orig(self, level);
    EnterCriticalSection(&s_lock);
    if (self != s_pend.tex || level != s_pend.level || GetCurrentThreadId() != s_pend.thread) {
        LeaveCriticalSection(&s_lock);
        return orig(self, level);
    }
    Pending p = s_pend;
    s_pend.tex = NULL;
    HRESULT hr = D3D_OK;
    if (p.locked) {
        if (!p.filled) {
            DecodeDxt1(s_scratch, ((p.w + 3) / 4) * 8, p.bits, p.pitch, p.w, p.h);
            InterlockedIncrement(&s_decoded);
        }
        if (p.levels >= 2 && level == p.levels - 2)
            FillLastLevel((TexLockRect_t)vs->lockOrig, orig, self, level + 1, p.bits, p.pitch, p.w, p.h);
        hr = orig(self, level);
        if (level == 0) {
            static int logged;
            if (logged++ < 16)
                Log("car decals: car texture %ux%u filled (%ld levels from the composite, %ld from the game's DXT1)", p.w, p.h,
                    s_filled, s_decoded);
        }
    }
    LeaveCriticalSection(&s_lock);
    return hr;
}
