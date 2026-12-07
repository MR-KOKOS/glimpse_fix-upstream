// Steam 385319 vehicle particle definitions; no executable or archive writes.
#include "common.h"
#include <string.h>

namespace {
struct AttachmentChoice {
    unsigned mask;
    unsigned record;
    const char* name;
};
const AttachmentChoice kChoices[] = {
    { 0x01, 0, "slip_stream" },
    { 0x02, 2, "DEBRIS_COLLISION" },
    { 0x04, 12, "CRASH_SPARKS_CRAZY" },
    { 0x08, 13, "SPARKS_CRAZY" },
    { 0x10, 17, "Drift_blue_light" },
    { 0x20, 18, "SMOKE_SLIDE_att" },
    { 0x40, 27, "SMOKE_SLIDE_brown_att" },
};
bool s_enabled;
bool s_faulted;
unsigned s_warned;
unsigned s_corrections;

void ParticleReject(unsigned condition, const char* message)
{
    if (s_warned & condition) return;
    s_warned |= condition;
    Log("particle attach: %s", message);
}

bool WritableData(const void* ptr, size_t size)
{
    uintptr_t begin = (uintptr_t)ptr;
    if (!begin || !size || size > ~(uintptr_t)0 - begin) return false;
    const uintptr_t end = begin + size;
    while (begin < end) {
        MEMORY_BASIC_INFORMATION page;
        if (VirtualQuery((const void*)begin, &page, sizeof(page)) != sizeof(page) ||
            page.State != MEM_COMMIT || (page.Protect & (PAGE_GUARD | PAGE_NOACCESS))) return false;
        const DWORD protection = page.Protect & 0xFF;
        // Never change page protection and never accept executable storage as definition data.
        if (protection != PAGE_READWRITE && protection != PAGE_WRITECOPY) return false;
        const uintptr_t next = (uintptr_t)page.BaseAddress + page.RegionSize;
        if (next <= begin) return false;
        begin = next;
    }
    return true;
}

void UpdateDefinitions()
{
    // The global is published only after the manager constructor finishes. Do not retain
    // pointers across frames: unload clears it, and reload may reuse the same addresses.
    const BYTE* manager = *(const BYTE* const*)0x00D825E8;
    if (!manager) return;
    if (*(const DWORD*)manager != 0x00C18250) {
        ParticleReject(0x01, "manager layout mismatch; skipped");
        return;
    }
    if (manager[0x0C] != 1) return;  // registration has not completed, or unload has begun
    const BYTE* header = *(const BYTE* const*)(manager + 8);
    if (!header) return;
    if (*(const DWORD*)header != 29) {
        ParticleReject(0x02, "definition count/layout mismatch; skipped");
        return;
    }
    BYTE* records = *(BYTE* const*)(header + 4);
    if (!records || ((uintptr_t)records & 3) ||
        (uintptr_t)records > ~(uintptr_t)0 - 29 * 0x380) {
        ParticleReject(0x04, "definition storage layout mismatch; skipped");
        return;
    }
    const unsigned selected = g_cfg.particleAttachMask & 0x7F;
    // Validate the complete identity before writing any selected record. The PC fourth byte
    // stays 1: the PC reads only the first byte, so this is deliberately not a DWORD swap.
    unsigned pending = 0;
    for (const AttachmentChoice& choice : kChoices) {
        const BYTE* record = records + choice.record * 0x380;
        if (memcmp(record + 0x2C0, choice.name, strlen(choice.name) + 1)) {
            ParticleReject(0x08, "definition name mismatch; skipped");
            return;
        }
        const BYTE* flag = record + 0x158;
        const bool pcField = (flag[0] == 0 || flag[0] == 1) &&
                             flag[1] == 0 && flag[2] == 0 && flag[3] == 1;
        const bool authored = flag[0] == 1 && flag[1] == 0 && flag[2] == 0 && flag[3] == 0;
        if ((selected & choice.mask) && !pcField && !authored) {
            ParticleReject(choice.mask << 8, "attachment bytes mismatch; record skipped");
            continue;
        }
        if ((selected & choice.mask) && record[0x158] == 0) pending |= choice.mask;
    }
    if (!pending) return;
    // SEH guards the reads above. Query protection only when a validated original
    // byte needs writing; ordinary corrected frames make no Windows API calls.
    if (!WritableData(records, 29 * 0x380)) {
        ParticleReject(0x10, "definition storage is not writable data; skipped");
        return;
    }
    unsigned changed = 0;
    for (const AttachmentChoice& choice : kChoices) {
        if (!(pending & choice.mask)) continue;
        BYTE* flag = records + choice.record * 0x380 + 0x158;
        if (*flag == 0) {
            *flag = 1;
            ++changed;
        }
    }
    if (changed && s_corrections < 32) {
        ++s_corrections;
        Log("particle attach: corrected %u selected loaded definition byte(s)", changed);
    }
}
} // namespace

void InstallParticleAttach()
{
    s_enabled = false;
    if (s_faulted || !g_cfg.particleAttach || !(g_cfg.patchMask & PATCH_PARTICLES) ||
        !(g_cfg.particleAttachMask & 0x7F)) return;
    if (CurrentBuild() != BUILD_STEAM ||
        !BytesMatch((void*)0x007BB494, "A3E825D800E832BD0600") ||
        !BytesMatch((void*)0x007B8237, "893DE825D800E86E80CEFF") ||
        !BytesMatch((void*)0x007B8740, "8B46088B480403CB51") ||
        !BytesMatch((void*)0x007B877A, "81C3800300003B3A") ||
        !BytesMatch((void*)0x007DF900, "8A9158010000") ||
        !BytesMatch((void*)0x007DD28C, "8A9158010000") ||
        !BytesMatch((void*)0x007B6C36, "8A9158010000") ||
        !BytesMatch((void*)0x007BA9E0, "80BE4801000000") ||
        !BytesMatch((void*)0x0077C4D2, "0FB68A48010000888848010000") ||
        !BytesMatch((void*)0x0077FA63, "0FB69148010000889048010000")) {
        ParticleReject(0x20, "unsupported executable/signature mismatch; disabled");
        return;
    }
    if (!PadsWrapped() && !FrameHookInstalled()) {
        ParticleReject(0x40, "no game-thread input callback; unavailable");
        return;
    }
    s_enabled = true;
    Log("particle attach: enabled for Steam 385319; waiting for loaded definitions");
}

void ParticleAttachTick()
{
    if (!s_enabled || !g_cfg.particleAttach || !(g_cfg.patchMask & PATCH_PARTICLES) ||
        !(g_cfg.particleAttachMask & 0x7F)) return;
    // Called only by the existing game-thread input callback (wrapped pads or fallback).
    __try {
        UpdateDefinitions();
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        s_enabled = false;
        s_faulted = true;
        ParticleReject(0x80, "definition access failed; disabled for this process");
    }
}
