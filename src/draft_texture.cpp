// Steam 385319 slipstream texture (VEH_draftlines) repaired while D3DX loads it; no executable or archive writes.
//
// The slip_stream emitter of Vehicles/Particles/Standard/VehicleParticles draws a 256x256x16 DXT1 volume texture
// with one level: sixteen animation frames of green streaks (red 255, blue 0, opaque; only green varies).
// The PC file holds a quarter of the Xbox 360 data, laid out wrongly: PC slice k (0..3) carries the even
// 4-texel block rows of Xbox frame 4k in its upper half and those of frame 4k+1 in its lower half; slices 4..15
// are zero (black). The texture is rebuilt from the PC file alone: the surviving blocks stay byte for byte at
// their frame and row, and each missing block row is interpolated between the rows above and below. The eight
// frames the file lost (2, 3, 6, 7, 10, 11, 14, 15) are horizontally mirrored copies of rebuilt frames about half
// the 16-frame cycle away (4k+2 from 4k+9, 4k+3 from 4k+12, each rebuilt frame used once), mirrored block by block
// without re-encoding: they keep the contrast, sharpness and frame-to-frame change of real frames, where blends
// of neighbouring frames (which are barely correlated) would be dim double exposures pulsing every fourth frame.
// The repaired texture is created with one level, as the file is authored, so D3DX builds no mip chain that
// would halve the depth and average neighbouring frames. Only that exact file is changed.
#include "common.h"
#include <d3d9.h>
#include <string.h>

namespace {
typedef HRESULT(WINAPI* CreateVolumeTex_t)(IDirect3DDevice9*, LPCVOID, UINT, IDirect3DVolumeTexture9**);
typedef HRESULT(WINAPI* CreateVolumeTexEx_t)(IDirect3DDevice9*, LPCVOID, UINT, UINT, UINT, UINT, UINT, DWORD, D3DFORMAT,
                                             D3DPOOL, DWORD, DWORD, D3DCOLOR, void*, PALETTEENTRY*,
                                             IDirect3DVolumeTexture9**);

const UINT kSide = 256;                       // texels
const UINT kBlocks = kSide / 4;               // blocks per row and block rows per slice
const UINT kSliceBytes = kBlocks * kBlocks * 8;  // 32768
const UINT kDepth = 16;
const UINT kHeaderBytes = 128;                // "DDS " + DDS_HEADER
const UINT kFileBytes = kHeaderBytes + kDepth * kSliceBytes;  // 524416
const UINT kStoredSlices = 4;
const unsigned long long kStoredHash = 0xF40097B406095297ull;  // FNV-1a 64 of the shipped slices 0..3
// "DDS ", size 124, CAPS|HEIGHT|WIDTH|PIXELFORMAT|DEPTH, 256 x 256, depth 16, one level, DXT1,
// caps TEXTURE|COMPLEX, caps2 VOLUME; every other field 0
const DWORD kDdsHeader[32] = {
    0x20534444, 124, 0x00801007, 256, 256, 0, 16, 1, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 0, 0, 32, 4, 0x31545844, 0, 0, 0, 0, 0, 0x1008, 0x200000, 0, 0, 0,
};
// frames the PC file still has: frame 4k from slice k's upper half, frame 4k+1 from its lower half
inline bool StoredFrame(UINT frame) { return (frame & 2) == 0; }
// the rebuilt frame a lost frame mirrors: 4k+2 <- 4k+9, 4k+3 <- 4k+12 (mod 16); every stored frame once
inline UINT MirrorSource(UINT frame) { return (frame + ((frame & 1) ? 9 : 7)) % kDepth; }

CreateVolumeTex_t s_origCreate;
CreateVolumeTexEx_t s_createEx;  // NULL: the repaired texture gets D3DX's default levels
bool s_installed;
volatile LONG s_warned;  // latched log lines; the hook runs on the loader thread
volatile LONG s_repairs;

// true the first time a condition is reported
bool FirstReport(LONG condition)
{
    return !(InterlockedOr(&s_warned, condition) & condition);
}

void DraftReject(LONG condition, const char* message)
{
    if (FirstReport(condition)) Log("draft texture: %s", message);
}

inline unsigned Expand6(unsigned g) { return (g << 2) | (g >> 4); }

// green of the 16 texels of a 4-colour DXT1 block (c0 > c1 holds for every stored block; a flat block's
// c1 = c0 - 1 is never selected)
void DecodeGreen(const BYTE* block, float* out, UINT stride)
{
    const unsigned c0 = block[0] | (block[1] << 8), c1 = block[2] | (block[3] << 8);
    const float e0 = (float)Expand6((c0 >> 5) & 63), e1 = (float)Expand6((c1 >> 5) & 63);
    const float pal[4] = { e0, e1, (2.0f * e0 + e1) / 3.0f, (e0 + 2.0f * e1) / 3.0f };
    for (UINT y = 0; y < 4; ++y) {
        const unsigned bits = block[4 + y];
        for (UINT x = 0; x < 4; ++x) out[y * stride + x] = pal[(bits >> (2 * x)) & 3];
    }
}

unsigned Quantise6(float v)
{
    const int q = (int)(v * (63.0f / 255.0f) + 0.5f);
    return q < 0 ? 0u : q > 63 ? 63u : (unsigned)q;
}

// 4-colour DXT1 block with red 31, blue 0 and green endpoints g0 > g1; returns the squared green error and
// fills the indices
float FitPair(const float* v, unsigned g0, unsigned g1, DWORD* indices)
{
    const float e0 = (float)Expand6(g0), e1 = (float)Expand6(g1);
    const float pal[4] = { e0, e1, (2.0f * e0 + e1) / 3.0f, (e0 + 2.0f * e1) / 3.0f };
    float err = 0.0f;
    DWORD bits = 0;
    for (UINT i = 0; i < 16; ++i) {
        unsigned best = 0;
        float bestErr = (v[i] - pal[0]) * (v[i] - pal[0]);
        for (unsigned p = 1; p < 4; ++p) {
            const float e = (v[i] - pal[p]) * (v[i] - pal[p]);
            if (e < bestErr) {
                bestErr = e;
                best = p;
            }
        }
        err += bestErr;
        bits |= (DWORD)best << (2 * i);
    }
    *indices = bits;
    return err;
}

// the flat block (one level) closest to v: least squares picks the level nearest the mean, which is the rounded
// mean or one of its two neighbours; *err is its squared error
unsigned FlatLevel(const float* v, float mean, float* err)
{
    const int q = (int)Quantise6(mean);
    unsigned best = (unsigned)q;
    *err = 3.4e38f;
    for (int g = q - 1; g <= q + 1; ++g) {
        if (g < 0 || g > 63) continue;
        const float e0 = (float)Expand6((unsigned)g);
        float e = 0.0f;
        for (UINT i = 0; i < 16; ++i) e += (v[i] - e0) * (v[i] - e0);
        if (e < *err) {
            *err = e;
            best = (unsigned)g;
        }
    }
    return best;
}

void EncodeGreen(const float* v, BYTE* out)
{
    float lo = v[0], hi = v[0], sum = 0.0f;
    for (UINT i = 0; i < 16; ++i) {
        lo = v[i] < lo ? v[i] : lo;
        hi = v[i] > hi ? v[i] : hi;
        sum += v[i];
    }
    // a flat block as the Xbox encoder writes it: c1 = c0 - 1 keeps 4-colour mode, every index selects c0;
    // a pair replaces it only when strictly closer
    float bestErr;
    unsigned bestG0 = FlatLevel(v, sum / 16.0f, &bestErr), bestG1 = bestG0;
    DWORD bestIdx = 0;
    const int qHi = (int)Quantise6(hi), qLo = (int)Quantise6(lo);
    for (int g0 = qHi - 1; g0 <= qHi + 1; ++g0) {
        for (int g1 = qLo - 1; g1 <= qLo + 1; ++g1) {
            if (g0 > 63 || g1 < 0 || g0 <= g1) continue;
            DWORD idx;
            const float err = FitPair(v, (unsigned)g0, (unsigned)g1, &idx);
            if (err < bestErr) {
                bestErr = err;
                bestG0 = (unsigned)g0;
                bestG1 = (unsigned)g1;
                bestIdx = idx;
            }
        }
    }
    const unsigned c0 = 0xF800u | (bestG0 << 5);
    const unsigned c1 = bestG0 == bestG1 ? c0 - 1 : 0xF800u | (bestG1 << 5);
    out[0] = (BYTE)c0;
    out[1] = (BYTE)(c0 >> 8);
    out[2] = (BYTE)c1;
    out[3] = (BYTE)(c1 >> 8);
    for (UINT k = 0; k < 4; ++k) out[4 + k] = (BYTE)(bestIdx >> (8 * k));
}

// a green-only 4-colour block: red 31 and blue 0 at both ends, or a flat block (c1 = c0 - 1, every index 0)
bool GreenBlock(const BYTE* b)
{
    const unsigned c0 = b[0] | (b[1] << 8), c1 = b[2] | (b[3] << 8);
    if ((c0 & 0xF81F) != 0xF800 || c0 <= c1) return false;
    if ((c1 & 0xF81F) == 0xF800) return true;
    return c1 == c0 - 1 && !b[4] && !b[5] && !b[6] && !b[7];
}

// the shipped layout: slices 4..15 zero, every block of slices 0..3 a green-only 4-colour block; *hash is the
// FNV-1a 64 of slices 0..3 (the header was checked before the copy)
bool ShippedLayout(const BYTE* body, unsigned long long* hash)
{
    for (UINT i = kStoredSlices * kSliceBytes; i < kDepth * kSliceBytes; ++i)
        if (body[i]) return false;
    unsigned long long h = 0xCBF29CE484222325ull;
    for (UINT i = 0; i < kStoredSlices * kSliceBytes; i += 8) {
        const BYTE* b = body + i;
        if (!GreenBlock(b)) return false;
        for (UINT k = 0; k < 8; ++k) h = (h ^ b[k]) * 0x100000001B3ull;
    }
    *hash = h;
    return true;
}

// the stored block row r (0..31) of a stored frame: slice frame/4, block row (frame & 1) * 32 + r
inline const BYTE* StoredRow(const BYTE* stored, UINT frame, UINT r)
{
    return stored + (frame / 4) * kSliceBytes + ((frame & 1) * (kBlocks / 2) + r) * kBlocks * 8;
}

// a DXT1 index row mirrored: texel x takes the index of texel 3 - x
inline BYTE MirrorIndices(BYTE row)
{
    return (BYTE)(((row & 0x03) << 6) | ((row & 0x0C) << 2) | ((row & 0x30) >> 2) | ((row & 0xC0) >> 6));
}

// body is the slice data of a private copy of the shipped file; the repaired slices are written over it
bool RepairDraftLines(BYTE* body)
{
    float* plane = (float*)HeapAlloc(GetProcessHeap(), 0, kSide * kSide * sizeof(float));
    BYTE* stored = (BYTE*)HeapAlloc(GetProcessHeap(), 0, kStoredSlices * kSliceBytes);
    if (!plane || !stored) {
        if (plane) HeapFree(GetProcessHeap(), 0, plane);
        if (stored) HeapFree(GetProcessHeap(), 0, stored);
        return false;
    }
    memcpy(stored, body, kStoredSlices * kSliceBytes);
    for (UINT f = 0; f < kDepth; ++f) {
        if (!StoredFrame(f)) continue;
        BYTE* slice = body + f * kSliceBytes;
        // even block rows: the stored blocks byte for byte, decoded for the rows between them
        for (UINT r = 0; r < kBlocks / 2; ++r) {
            const BYTE* row = StoredRow(stored, f, r);
            memcpy(slice + 2 * r * kBlocks * 8, row, kBlocks * 8);
            for (UINT x = 0; x < kBlocks; ++x) DecodeGreen(row + x * 8, plane + (8 * r) * kSide + 4 * x, kSide);
        }
        // odd block rows: linear between texel rows 8r+3 and 8r+8 (the last one repeats row 251), then encoded
        for (UINT r = 0; r < kBlocks / 2; ++r) {
            const float* above = plane + (8 * r + 3) * kSide;
            const float* below = r + 1 < kBlocks / 2 ? plane + (8 * r + 8) * kSide : above;
            for (UINT k = 0; k < 4; ++k) {
                const float t = (float)(k + 1) / 5.0f;
                float* dst = plane + (8 * r + 4 + k) * kSide;
                for (UINT x = 0; x < kSide; ++x) dst[x] = above[x] + (below[x] - above[x]) * t;
            }
            BYTE* out = slice + (2 * r + 1) * kBlocks * 8;
            for (UINT x = 0; x < kBlocks; ++x) {
                float v[16];
                for (UINT k = 0; k < 4; ++k) memcpy(v + 4 * k, plane + (8 * r + 4 + k) * kSide + 4 * x, 4 * sizeof(float));
                EncodeGreen(v, out + x * 8);
            }
        }
    }
    // lost frames: a rebuilt frame mirrored left to right, block by block (endpoints kept, index rows reversed)
    for (UINT f = 0; f < kDepth; ++f) {
        if (StoredFrame(f)) continue;
        const BYTE* src = body + MirrorSource(f) * kSliceBytes;
        BYTE* dst = body + f * kSliceBytes;
        for (UINT y = 0; y < kBlocks; ++y) {
            for (UINT x = 0; x < kBlocks; ++x) {
                const BYTE* from = src + (y * kBlocks + kBlocks - 1 - x) * 8;
                BYTE* to = dst + (y * kBlocks + x) * 8;
                memcpy(to, from, 4);
                for (UINT k = 4; k < 8; ++k) to[k] = MirrorIndices(from[k]);
            }
        }
    }
    HeapFree(GetProcessHeap(), 0, stored);
    HeapFree(GetProcessHeap(), 0, plane);
    return true;
}

bool CopyGameBuffer(void* dst, LPCVOID src, UINT size)
{
    __try {
        memcpy(dst, src, size);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    return true;
}

// the repaired file with one level, as authored (D3DX's default would add a mip chain whose levels halve the
// depth, averaging neighbouring frames); D3DX's default levels if the one-level call is missing or fails
HRESULT CreateRepaired(IDirect3DDevice9* dev, const BYTE* dds, IDirect3DVolumeTexture9** out)
{
    if (s_createEx) {
        const HRESULT hr = s_createEx(dev, dds, kFileBytes, 0xFFFFFFFFu /* D3DX_DEFAULT */, 0xFFFFFFFFu, 0xFFFFFFFFu,
                                      1u /* MipLevels */, 0u /* Usage */, D3DFMT_UNKNOWN, D3DPOOL_MANAGED,
                                      1u /* D3DX_FILTER_NONE */, 0xFFFFFFFFu /* MipFilter D3DX_DEFAULT */,
                                      0u /* ColorKey */, NULL, NULL, out);
        if (SUCCEEDED(hr)) return hr;
        DraftReject(0x2000, "one-level load of the repaired texture failed; D3DX's default levels are used");
    }
    return s_origCreate(dev, dds, kFileBytes, out);
}

HRESULT WINAPI Hook_CreateVolumeTextureFromFileInMemory(IDirect3DDevice9* dev, LPCVOID src, UINT size,
                                                        IDirect3DVolumeTexture9** out)
{
    if (size != kFileBytes || !src || !dev || !out) return s_origCreate(dev, src, size, out);
    // another volume texture of this size is not ours: silently passed through, nothing allocated
    DWORD header[kHeaderBytes / 4];
    if (!CopyGameBuffer(header, src, kHeaderBytes)) {
        DraftReject(0x200, "texture data could not be read; left unchanged");
        return s_origCreate(dev, src, size, out);
    }
    if (memcmp(header, kDdsHeader, kHeaderBytes)) return s_origCreate(dev, src, size, out);
    BYTE* copy = (BYTE*)HeapAlloc(GetProcessHeap(), 0, kFileBytes);
    if (!copy) {
        DraftReject(0x100, "no memory for the repaired texture; left unchanged");
        return s_origCreate(dev, src, size, out);
    }
    HRESULT hr = E_FAIL;
    bool done = false;
    unsigned long long hash = 0;
    if (!CopyGameBuffer(copy, src, kFileBytes)) {
        DraftReject(0x200, "texture data could not be read; left unchanged");
    } else if (!ShippedLayout(copy + kHeaderBytes, &hash)) {
        DraftReject(0x400, "a 256x256x16 DXT1 volume is not the shipped VEH_draftlines; left unchanged");
    } else if (hash != kStoredHash) {
        if (FirstReport(0x400))
            Log("draft texture: a 256x256x16 DXT1 volume is not the shipped VEH_draftlines (content hash %08X%08X, "
                "expected %08X%08X); left unchanged", (unsigned)(hash >> 32), (unsigned)hash,
                (unsigned)(kStoredHash >> 32), (unsigned)(kStoredHash & 0xFFFFFFFFu));
    } else if (!RepairDraftLines(copy + kHeaderBytes)) {
        DraftReject(0x800, "no memory for the repair; left unchanged");
    } else {
        hr = CreateRepaired(dev, copy, out);
        done = SUCCEEDED(hr);
        if (!done) DraftReject(0x1000, "repaired texture was refused by D3DX; loading the original");
    }
    HeapFree(GetProcessHeap(), 0, copy);
    if (done) {
        const LONG n = InterlockedIncrement(&s_repairs);
        if (n <= 8)
            Log("draft texture: VEH_draftlines repaired (16 frames from the 8 the PC file keeps, %lu level(s)), load %ld",
                *out ? (unsigned long)(*out)->GetLevelCount() : 0ul, n);
        return hr;
    }
    return s_origCreate(dev, src, size, out);
}
} // namespace

void InstallDraftTextureFix()
{
    if (s_installed || !g_cfg.draftTextureFix || !(g_cfg.patchMask & PATCH_PARTICLES)) return;
    // The texture loader 0x5069F0 hands each container entry to 0x511880 with the group data and the entry's
    // offset (u32 size, then the DDS file); entries that are neither 2D (1) nor cube (6) go to 0x511520, the
    // only caller of the thunk 0x755D5A to D3DXCreateVolumeTextureFromFileInMemory (import slot 0xB9B3C4).
    if (CurrentBuild() != BUILD_STEAM ||
        !BytesMatch((void*)0x00506A03, "8B460C8B4C180803C3518B0855E86BAE0000") ||
        !BytesMatch((void*)0x00511883, "837E240075698B461083F8017536") ||
        !BytesMatch((void*)0x005118C7, "83F8067515") ||
        !BytesMatch((void*)0x005118E1, "8B44240C8B4C240850518BCEE82EFCFFFF") ||
        !BytesMatch((void*)0x00511520,
                    "8B44240456578BF18B4C24108B14088D7E3857528D4408048B0D0847D6008B91780500005052E80F482400") ||
        !BytesMatch((void*)0x00755D5A, "FF25C4B3B900")) {
        DraftReject(0x01, "unsupported executable/signature mismatch; disabled");
        return;
    }
    void** slot = FindImport("d3dx9_42.dll", "D3DXCreateVolumeTextureFromFileInMemory");
    if (slot != (void**)0x00B9B3C4 || !*slot) {
        DraftReject(0x02, "D3DXCreateVolumeTextureFromFileInMemory import not at its Steam 385319 slot; disabled");
        return;
    }
    HMODULE d3dx = GetModuleHandleA("d3dx9_42.dll");
    s_createEx = d3dx ? (CreateVolumeTexEx_t)GetProcAddress(d3dx, "D3DXCreateVolumeTextureFromFileInMemoryEx") : NULL;
    if (!s_createEx)
        DraftReject(0x08, "D3DXCreateVolumeTextureFromFileInMemoryEx not found; the repaired texture gets D3DX's levels");
    s_origCreate = (CreateVolumeTex_t)*slot;
    if (!WriteSlot(slot, (void*)Hook_CreateVolumeTextureFromFileInMemory)) {
        s_origCreate = NULL;
        s_createEx = NULL;
        DraftReject(0x04, "D3DXCreateVolumeTextureFromFileInMemory import could not be written; disabled");
        return;
    }
    s_installed = true;
    Log("draft texture: enabled for Steam 385319 (import slot %p); waiting for VEH_draftlines", (void*)slot);
}
