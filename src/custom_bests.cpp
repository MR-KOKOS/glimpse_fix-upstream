// Changed-rules personal bests ([Gameplay] CustomBests=1, Steam build): bests for the Quick Play races whose rules
// the game's own records do not cover, kept in a file of their own next to the profile.
//
// Covered, on one screen and offline, from Quick Play:
// - Race with the laps picked with LapSelect (1-16) on the 12 layouts, keyed by the layout and the laps the race ran
//   (cLaps' output). Such a race never reaches the game's own board (lap_menu.cpp substitutes its results key), which
//   keeps the track's default-lap best. Quarry's default laps are covered while no native board holds them (the PC
//   catalogue has none; [DLC] PersonalBests adds one, which then keeps them).
// - Deadline without the boxes (Pickups=0), keyed by the layout and DeadlineBonus in whole seconds (0-300). Only
//   Pickups=1 with the original layout and countdown reaches the DLC board (dlcrecords.cpp).
// The best is the lowest race time (Deadline: the time used of the start time). Split screen, SteamLAN, Season, a DNF,
// a run out of time and a restart before the finish keep nothing. These bests reach no board of the game, so they
// are never uploaded and never change a native record.
//
// The file: <Documents>\Disney Interactive Studios\Split Second\GlimpsePB-<stem>.sav. <stem> is the profile name's
// characters in hex, as the game names the profile's own file _<stem>.sav (0x41CDE0 hex-encodes the name at
// [0xD64E20]+0x7CC; ASCII names only, others keep no bests). Steam Auto-Cloud syncs that folder's *.sav files; the
// game lists profiles with *_*.sav (0xD75A14), which this name (no underscore) never matches. A new best rereads
// the file, merges into it and rewrites it whole: GlimpsePB-<stem>.tmp, flushed, then moved over the old one, under
// a mutex of the Windows session. Format: custom_bests_store.h. A damaged file (or one naming another profile) is
// copied to GlimpsePB-<stem>.bad and the bests start empty; a file from a newer version is left alone and its
// bests are not shown. A result not yet written waits in the session (per profile) and is tried again with the
// next one. The file of a deleted profile stays and is read again by a new profile of the same name.
//
// Shown: the Quick Play track card shows the best for the rules a race would get now (the lap pick, DeadlineBonus)
// in place of the game's own default-lap best, or none; the finish card's new best line names the rules ("NEW BEST:
// 5 LAPS", from cRaceEnd +0x810, set before the card is shown); Deadline's timer shows "BEST" time left at the start.
#include "common.h"
#include "custom_bests_store.h"
#include <shlobj.h>
#include <stdio.h>
#include <string>

using namespace custombests;

struct Layout {
    const char* key;  // track_subtrack as the race setup names it, upper case
    int deadlineStart;  // Deadline's start time in the mode pack (the Xbox's), seconds
    int noPcBoardLaps;  // the PC's catalogue has no Race board for it: its own laps (also kept here), else 0
};
// Quarry's 3 laps: Onslaught's Race rules (dlcrecords.cpp's OriginalLaps), for the track card without LapSelect
static const Layout kLayouts[] = {
    { "AIRPORT_TEST_03_A", 60, 0 }, { "DOCKS_A", 65, 0 }, { "DOCKS_B", 60, 0 }, { "DOCKS_C", 60, 0 },
    { "GRAVEYARD_A", 65, 0 }, { "GRAVEYARD_B", 70, 0 }, { "DOWNTOWN_A", 65, 0 }, { "DOWNTOWN_B", 65, 0 },
    { "DOWNTOWN_C", 65, 0 }, { "POWERPLANT_A", 60, 0 }, { "POWERPLANT_B", 70, 0 }, { "QUARRY_A", 60, 3 },
};

static const DWORD kCollectionVt = 0x00BA9810, kTimeVt = 0x00BA66F0, kIntVt = 0x00BA6738, kLapsVt = 0x00BA8DE8;
static void** const kResultsVtable = (void**)0x00C1F83C;
static const char* const kPlaySelectedAnim = (const char*)0x00BB22D8;
typedef void(__thiscall* ResultsUpdate_t)(void* self, float dt);
typedef bool(__thiscall* LeaderboardExists_t)(const void* owner, const char* key);
typedef void(__cdecl* NormalizeKey_t)(char* key);
static ResultsUpdate_t s_origResultsUpdate;
static bool s_installed, s_trackCards, s_hud;

static BYTE* Ptr(const BYTE* p, size_t offset) { return p ? *(BYTE* const*)(p + offset) : NULL; }
static bool Is(const BYTE* p, DWORD vt) { return p && *(const DWORD*)p == vt; }

// ---- the profile's file

static SRWLOCK s_lock = SRWLOCK_INIT;
struct Locked {
    Locked() { AcquireSRWLockExclusive(&s_lock); }
    ~Locked() { ReleaseSRWLockExclusive(&s_lock); }
    Locked(const Locked&) = delete;
    Locked& operator=(const Locked&) = delete;
};
static Table s_disk;             // s_stem's file as last read or written
static char s_stem[kOwnerSize];  // the profile in use ("" = none yet)
static bool s_ready;             // s_disk is that profile's (its profile file is there and the file was read)
static bool s_compatible;        // the file was last found in a format this version reads: its bests are shown
static DWORD s_triedAt;          // GetTickCount of the last attempt for a profile that was not ready
// results not yet in their profile's file (a write failed), per profile stem, for this session. An entry goes only
// once a write holds all of it; every result of that profile tries the write again. Only the 12 layouts' keys go in,
// so it never fills
static std::vector<std::pair<std::string, Table>> s_unsaved;
static const size_t kMaxFileSize = 4 << 20;  // larger is left alone: no version of this format comes near it

// the profile's file stem as the game makes it (0x41CDE0): its name's characters in lower-case hex
static bool ProfileStem(char (&stem)[kOwnerSize])
{
    stem[0] = 0;
    __try {
        const BYTE* profile = *(const BYTE* const*)0x00D64E20;
        const char* name = profile ? *(const char* const*)(profile + 0x7CC) : NULL;
        if (!name) return false;
        size_t n = 0;
        for (; name[n]; n++)  // the game's hex of other characters is not a byte dump (0x5305E0 decodes UTF-8)
            if (n >= 32 || (BYTE)name[n] < 0x20 || (BYTE)name[n] > 0x7E) return false;
        for (size_t i = 0; i < n; i++) sprintf_s(stem + i * 2, 3, "%02x", (BYTE)name[i]);
        return n > 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        stem[0] = 0;
        return false;
    }
}

static bool SaveFile(char* path, size_t size, const char* prefix, const char* stem, const char* ext)
{
    char dir[MAX_PATH];
    if (FAILED(SHGetFolderPathA(NULL, CSIDL_PERSONAL, NULL, 0, dir))) return false;
    return _snprintf_s(path, size, _TRUNCATE, "%s\\Disney Interactive Studios\\Split Second\\%s%s.%s", dir, prefix, stem,
                       ext) > 0;
}

struct File {
    HANDLE h;
    explicit File(HANDLE handle) : h(handle) {}
    ~File()
    {
        if (h != INVALID_HANDLE_VALUE) CloseHandle(h);
    }
    File(const File&) = delete;
    File& operator=(const File&) = delete;
};

// the whole file into out; the Windows error of a failed read, 0 when read (a missing file is read as nothing).
// *tooLarge: the file is above kMaxFileSize and was not read
static DWORD ReadWhole(const char* path, std::vector<uint8_t>& out, bool* tooLarge)
{
    out.clear();
    *tooLarge = false;
    File f(CreateFileA(path, GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, NULL, OPEN_EXISTING,
                       FILE_ATTRIBUTE_NORMAL, NULL));
    if (f.h == INVALID_HANDLE_VALUE) {
        const DWORD e = GetLastError();
        return e == ERROR_FILE_NOT_FOUND || e == ERROR_PATH_NOT_FOUND ? 0 : e ? e : ERROR_GEN_FAILURE;
    }
    LARGE_INTEGER size;
    if (!GetFileSizeEx(f.h, &size)) return GetLastError() ? GetLastError() : ERROR_READ_FAULT;
    if (size.QuadPart > (LONGLONG)kMaxFileSize) {
        *tooLarge = true;
        return 0;
    }
    if (!size.QuadPart) return 0;
    out.resize((size_t)size.QuadPart);
    DWORD got = 0;
    if (!ReadFile(f.h, out.data(), (DWORD)out.size(), &got, NULL) || got != out.size()) {
        out.clear();
        return GetLastError() ? GetLastError() : ERROR_READ_FAULT;
    }
    return 0;
}

enum WriteResult { WRITTEN, WRITE_FAILED, WRITE_REFUSED };

// held while a profile's file is read, merged and replaced, by every process of this Windows session (a second
// game, the lab copy). error: why it is not held
struct FileMutex {
    HANDLE h;
    bool held;
    DWORD error;
    explicit FileMutex(const char* stem) : h(NULL), held(false), error(ERROR_BUFFER_OVERFLOW)
    {
        char name[96];
        if (_snprintf_s(name, sizeof name, _TRUNCATE, "Local\\GlimpsePB-%s", stem) <= 0) return;
        h = CreateMutexA(NULL, FALSE, name);
        if (!h) {
            error = GetLastError();
            return;
        }
        const DWORD w = WaitForSingleObject(h, 1000);
        held = w == WAIT_OBJECT_0 || w == WAIT_ABANDONED;
        error = held ? 0 : w == WAIT_TIMEOUT ? WAIT_TIMEOUT : GetLastError();
    }
    ~FileMutex()
    {
        if (held) ReleaseMutex(h);
        if (h) CloseHandle(h);
    }
    FileMutex(const FileMutex&) = delete;
    FileMutex& operator=(const FileMutex&) = delete;
};

// t holds b's time or a better one
static bool Covers(const Table& t, const Best& b)
{
    const uint32_t c = t.Find(b.kind, b.rule, b.layout);
    return c && c <= b.centis;
}

// mine merged with what the profile's file holds now (another session's, Steam Cloud's), written whole: a .tmp file,
// flushed, moved over the old one, all under a mutex shared with other processes. A damaged file (or another
// profile's) is copied to .bad first; a newer version's or one too large is not touched (WRITE_REFUSED). A best the
// merged table has no room for fails the write. *disk: the file's table once it was read (true returned in *read),
// then the merged table once it is written. Under the lock
static WriteResult WriteMerged(const char* stem, const Table& mine, Table* disk, bool* read)
{
    char path[MAX_PATH], tmp[MAX_PATH], bad[MAX_PATH];
    if (!SaveFile(path, sizeof path, "GlimpsePB-", stem, "sav") || !SaveFile(tmp, sizeof tmp, "GlimpsePB-", stem, "tmp") ||
        !SaveFile(bad, sizeof bad, "GlimpsePB-", stem, "bad"))
        return WRITE_FAILED;
    FileMutex mutex(stem);
    if (!mutex.held) {
        Log("custom bests: GlimpsePB-%s.sav is in use by another process (%s %lu), not written", stem,
            mutex.error == WAIT_TIMEOUT ? "wait timed out," : "error", mutex.error);
        return WRITE_FAILED;
    }
    std::vector<uint8_t> data;
    bool tooLarge;
    if (const DWORD error = ReadWhole(path, data, &tooLarge)) {
        Log("custom bests: GlimpsePB-%s.sav could not be read before writing (error %lu)", stem, error);
        return WRITE_FAILED;
    }
    Table merged;
    const Status st = tooLarge ? FILE_NEWER : Decode(data.data(), data.size(), stem, merged);
    *read = true;
    if (st == FILE_NEWER) {
        Log("custom bests: GlimpsePB-%s.sav is now from a newer version (or too large), not written", stem);
        return WRITE_REFUSED;
    }
    disk->bests.swap(merged.bests);  // the file as read: shown even when the rest fails (out of memory too)
    merged = *disk;
    for (const Best& b : mine.bests) {
        merged.Offer(b.kind, b.rule, b.layout, b.centis);
        if (!Covers(merged, b)) {
            Log("custom bests: GlimpsePB-%s.sav has no room for %s %u (%u bests), not written", stem, b.layout,
                (unsigned)b.rule, (unsigned)merged.bests.size());
            return WRITE_FAILED;
        }
    }
    data = Encode(merged, stem);
    bool ok;
    DWORD error = 0;
    {
        File f(CreateFileA(tmp, GENERIC_WRITE, 0, NULL, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, NULL));
        if (f.h == INVALID_HANDLE_VALUE) {
            Log("custom bests: %s could not be created (error %lu)", tmp, GetLastError());
            return WRITE_FAILED;
        }
        DWORD put = 0;
        ok = WriteFile(f.h, data.data(), (DWORD)data.size(), &put, NULL) && put == data.size() && FlushFileBuffers(f.h);
        if (!ok) error = GetLastError();
    }
    const bool setAside = st == FILE_DAMAGED || st == FILE_OTHER_PROFILE;
    if (ok && setAside && !CopyFileA(path, bad, FALSE) && GetLastError() != ERROR_FILE_NOT_FOUND) {
        Log("custom bests: the damaged GlimpsePB-%s.sav could not be kept as .bad (error %lu), not replaced", stem,
            GetLastError());
        ok = false;
    } else if (ok) {
        if (setAside) Log("custom bests: the damaged GlimpsePB-%s.sav was kept as GlimpsePB-%s.bad", stem, stem);
        ok = MoveFileExA(tmp, path, MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH) != FALSE;
        if (!ok) Log("custom bests: GlimpsePB-%s.sav could not be replaced (error %lu)", stem, GetLastError());
    } else {
        Log("custom bests: writing %s failed (error %lu)", tmp, error);
    }
    if (!ok) {
        DeleteFileA(tmp);
        return WRITE_FAILED;
    }
    disk->bests.swap(merged.bests);
    return WRITTEN;
}

static Table* Unsaved(const char* stem)
{
    for (auto& p : s_unsaved)
        if (p.first == stem) return &p.second;
    return NULL;
}

// the best shown for a key: the file's or a result not yet written, whichever is lower; 0 = none (or the file is
// not one this version reads)
static uint32_t Shown(uint8_t kind, uint16_t rule, const char* layout)
{
    if (!s_compatible) return 0;
    const uint32_t onDisk = s_disk.Find(kind, rule, layout);
    const Table* u = Unsaved(s_stem);
    const uint32_t waiting = u ? u->Find(kind, rule, layout) : 0;
    return !onDisk ? waiting : !waiting ? onDisk : onDisk < waiting ? onDisk : waiting;
}

// s_stem's results not yet in its file, merged into it. Only a write that holds them all drops them. Whenever the
// file was read (also when the write then failed or ran out of memory) the shown table becomes the file's, hidden
// for a newer version's file. Under the lock; does not throw
static WriteResult Flush()
{
    const Table* u = Unsaved(s_stem);
    if (!u || u->bests.empty()) return WRITTEN;
    Table disk;
    bool read = false;
    WriteResult w = WRITE_FAILED;
    try {
        w = WriteMerged(s_stem, *u, &disk, &read);
    } catch (...) {
        Log("custom bests: GlimpsePB-%s.sav not written (out of memory)", s_stem);
    }
    if (read) {  // the file as it is now, written or not
        s_disk.bests.swap(disk.bests);
        s_compatible = w != WRITE_REFUSED;
    }
    if (w == WRITTEN)
        for (size_t i = 0; i < s_unsaved.size(); i++)
            if (s_unsaved[i].first == s_stem) {
                s_unsaved.erase(s_unsaved.begin() + i);
                break;
            }
    return w;
}

// the profile in use and its file; under the exclusive lock. False: no profile, or its bests cannot be read now.
// force: try again at once (a result to keep, which then writes the waiting bests itself), not only every 2 s
static bool ProfileReady(bool force = false)
{
    char stem[kOwnerSize];
    if (!ProfileStem(stem)) return false;
    if (!strcmp(stem, s_stem) && (s_ready || (!force && GetTickCount() - s_triedAt < 2000))) return s_ready;
    if (s_ready && strcmp(stem, s_stem) && Unsaved(s_stem) && Flush() != WRITTEN)
        Log("custom bests: GlimpsePB-%s.sav could not be written, its new bests wait for that profile", s_stem);
    strcpy_s(s_stem, stem);
    s_ready = s_compatible = false;
    s_disk.Clear();
    s_triedAt = GetTickCount();
    char profile[MAX_PATH], path[MAX_PATH];
    if (!SaveFile(profile, sizeof profile, "_", stem, "sav") || !SaveFile(path, sizeof path, "GlimpsePB-", stem, "sav"))
        return false;
    if (GetFileAttributesA(profile) == INVALID_FILE_ATTRIBUTES) return false;  // not saved yet: nothing to belong to
    std::vector<uint8_t> data;
    bool tooLarge;
    if (const DWORD error = ReadWhole(path, data, &tooLarge)) {
        Log("custom bests: GlimpsePB-%s.sav could not be read (error %lu), tried again later", stem, error);
        return false;
    }
    Table read;
    const Status st = tooLarge ? FILE_NEWER : Decode(data.data(), data.size(), stem, read);
    static const char* const kStatus[] = { "no file yet", "read", "damaged", "from a newer version", "of another profile" };
    Log("custom bests: profile file _%s.sav, GlimpsePB-%s.sav %s%s: %u bests%s", stem, stem, kStatus[st],
        tooLarge ? " (too large)" : "", (unsigned)read.bests.size(),
        st == FILE_NEWER ? ", nothing is written or shown" :
        st == FILE_DAMAGED || st == FILE_OTHER_PROFILE ? ", kept as .bad at the next best" : "");
    s_disk.bests.swap(read.bests);
    s_compatible = st != FILE_NEWER;
    s_ready = true;
    if (!force && s_compatible && Unsaved(stem)) {  // results of an earlier visit (this session) whose write failed
        const WriteResult w = Flush();
        Log("custom bests: the waiting bests of this profile %s", w == WRITTEN ? "were written" : "still cannot be written");
    }
    return true;
}

// ---- the race and its rules

struct Rules {
    uint8_t kind;
    uint16_t rule;
    int layout;  // index into kLayouts
};

static int LayoutOf(const char* track, const char* sub)
{
    char key[48];
    if (!track || !sub || _snprintf_s(key, _TRUNCATE, "%s_%s", track, sub) < 0) return -1;
    for (int i = 0; i < (int)_countof(kLayouts); i++)
        if (!_stricmp(key, kLayouts[i].key)) return i;
    return -1;
}

static int DeadlineStart(const Rules& r) { return kLayouts[r.layout].deadlineStart + r.rule; }

// a Race at the track's own laps keeps its best here: only on a layout the PC has no board for (Quarry), while
// neither [DLC] PersonalBests nor the game's catalogue (its key as 0x8029C8 forms it) has one; when this cannot be
// told, the game keeps it
static bool DefaultLapsKeptHere(int layout, const char* track, const char* sub)
{
    if (!kLayouts[layout].noPcBoardLaps || DlcRecordsCovers(track, sub, "QuickRace.params")) return false;
    __try {
        const BYTE* owner = *(const BYTE* const*)0x00D64E38;
        char key[128];
        if (!owner || *(const DWORD*)(owner + 0x2C4) > 100 || _snprintf_s(key, _TRUNCATE, "%s_%s_QuickRace", track, sub) < 0)
            return false;
        ((NormalizeKey_t)0x00530D40)(key);
        return !((LeaderboardExists_t)0x00788C40)(owner, key);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

// one screen, offline, Quick Play (not Season or a network setup); guarded by the callers
static bool SoloQuickPlay(const BYTE* setup)
{
    const BYTE* career = *(const BYTE* const*)0x00D64E40;
    const int type = *(const int*)setup;
    return career && !career[8] && type != 6 && type != 7 && !setup[0x9B2] && *(const int*)(setup + 0x9C) == 1 &&
           !OnlineSession();
}

// the local player's laps output, as dlcrecords.cpp's OriginalLaps reads it
static int RaceLaps(const BYTE* setup)
{
    const BYTE* resources = *(BYTE* const*)0x00D66B28;
    if (Ptr(resources, 0x14) != setup) return 0;
    const BYTE* logic = Ptr(resources, 0xE4);
    if (!Is(logic, 0x00BA9A74)) return 0;
    const DWORD local = *(const DWORD*)(setup + 0xD0);
    const DWORD count = *(const DWORD*)(logic + 0x18);
    if (count > 16 || local >= count) return 0;
    const BYTE* player = Ptr(Ptr(logic, 0x1C), local * 4);
    const DWORD id = *(const DWORD*)0x00D0321C;
    const BYTE* laps = Is(player, 0x00BA63D4) && id < 29 ? Ptr(player, 0xA4 + id * 4) : NULL;
    const BYTE* out = Is(laps, kLapsVt) ? Ptr(laps, 0x2C) : NULL;
    return out ? *(const int*)(out + 0xC) : 0;
}

// the rules of a finished race whose best is kept here (false: the game's or nobody's)
static bool FinishedRaceRules(const BYTE* setup, Rules* r)
{
    __try {
        if (!setup || !SoloQuickPlay(setup)) return false;
        const char* track = (const char*)(setup + 0xE0);
        const char* sub = (const char*)Ptr(setup, 0x1E0);
        const char* mode = (const char*)Ptr(setup, 0x988);
        r->layout = LayoutOf(track, sub);
        if (r->layout < 0 || !mode) return false;
        if (!_stricmp(mode, "QuickRace.params")) {
            const int laps = RaceLaps(setup), changed = LapMenuChangedLaps(setup);
            if (laps < 1 || laps > 16 || (changed ? changed != laps : !DefaultLapsKeptHere(r->layout, track, sub)))
                return false;
            r->kind = KIND_RACE;
            r->rule = (uint16_t)laps;
            return true;
        }
        const int bonus = DeadlineBonusSeconds();
        if (!IsDeadlineMode(mode) || bonus < 0) return false;
        r->kind = KIND_DEADLINE;
        r->rule = (uint16_t)bonus;
        return DeadlineCustomRules(setup, DeadlineStart(*r));
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
}

static void Describe(const Rules& r, char* out, size_t size)
{
    if (r.kind == KIND_RACE) _snprintf_s(out, size, _TRUNCATE, "%s Race, %u lap%s", kLayouts[r.layout].key, r.rule,
                                         r.rule == 1 ? "" : "s");
    else _snprintf_s(out, size, _TRUNCATE, "%s Deadline, no pickups, +%u s", kLayouts[r.layout].key, r.rule);
}

// the stored best for these rules (0 = none, or no profile ready)
static uint32_t StoredBest(const Rules& r, bool* ready)
{
    *ready = false;
    try {
        Locked lock;
        *ready = ProfileReady() && s_compatible;
        return *ready ? Shown(r.kind, r.rule, kLayouts[r.layout].key) : 0;
    } catch (...) {  // out of memory reading the file
        *ready = false;
        Log("custom bests: the bests could not be read (out of memory)");
        return 0;
    }
}

// ---- the results: the best is kept when the results list is complete (as the game's own record)

static const BYTE* s_resultHandled;
static const BYTE* s_resultFault;

// under the exclusive lock
static void KeepLocked(const Rules& r, uint32_t centis, const char* what)
{
    if (!ProfileReady(true)) {
        Log("custom bests: %s %u cs not kept: no profile file to keep it with", what, centis);
        return;
    }
    const char* layout = kLayouts[r.layout].key;
    const Table* waiting = Unsaved(s_stem);
    // a newer version's file: compared with this session's results only
    const uint32_t beat = s_compatible ? Shown(r.kind, r.rule, layout) : waiting ? waiting->Find(r.kind, r.rule, layout) : 0;
    const bool better = !beat || centis < beat;
    if (better) {
        // out of memory here keeps nothing of this result; what was waiting stays and is still tried below
        try {
            if (Table* u = Unsaved(s_stem)) {
                u->Offer(r.kind, r.rule, layout, centis);
            } else {
                std::pair<std::string, Table> entry(s_stem, Table());
                entry.second.Offer(r.kind, r.rule, layout, centis);
                s_unsaved.push_back(std::move(entry));
            }
        } catch (...) {
            Log("custom bests: %s %u cs not kept (out of memory)", what, centis);
            if (!Unsaved(s_stem)) return;
        }
    } else if (!waiting) {
        Log("custom bests: %s %u cs, best stays %u cs", what, centis, beat);
        return;
    }
    // also when the file was a newer version's: it may since have been replaced by one this version reads
    const WriteResult w = Flush();
    if (w == WRITTEN)
        Log("custom bests: %s %u cs%s, GlimpsePB-%s.sav written", what, centis, better ? " is a new best" : "", s_stem);
    else
        Log("custom bests: %s %u cs%s: GlimpsePB-%s.sav could not be written%s, the new bests are tried again with the "
            "next result", what, centis, better ? " is a new best" : "", s_stem,
            w == WRITE_REFUSED ? " (a newer version's file)" : "");
}

static void Keep(const Rules& r, uint32_t centis)
{
    char what[64];
    Describe(r, what, sizeof what);
    try {
        Locked lock;
        KeepLocked(r, centis, what);
    } catch (...) {
        Log("custom bests: %s %u cs not kept (out of memory)", what, centis);
    }
}

static void StoreResult(BYTE* screen)
{
    __try {
        BYTE* list = Ptr(screen, 0x4A0);
        if (!list || !list[0x30]) {
            s_resultHandled = s_resultFault = NULL;
            return;  // the result is not ready yet (a restart clears it)
        }
        if (list == s_resultHandled) return;
        const BYTE* setup = Ptr(list, 0);
        Rules r;
        if (!FinishedRaceRules(setup, &r)) return;
        // the local row, its car's own record collection and the time: as dlcrecords.cpp's StoreResult
        const DWORD count = *(const DWORD*)(list + 0x18);
        const DWORD local = *(const DWORD*)(setup + 0xD0);
        if (!count || count > 8) return;
        const BYTE* row = NULL;
        for (DWORD i = 0; i < count; i++) {
            const BYTE* entry = list + 0x2F4 + i * 0x3C;
            if (!entry[0x2D]) return;  // the game's completion gate (0x802B84)
            if (*(const DWORD*)entry == local) row = entry;
        }
        if (!row || !row[0x2C]) return;
        s_resultHandled = list;
        char what[64];
        Describe(r, what, sizeof what);
        const BYTE* collection = Ptr(row, 0x34);
        const BYTE* resources = *(BYTE* const*)0x00D66B28;
        const BYTE* logic = Ptr(resources, 0xE4);
        const DWORD id = *(const DWORD*)0x00D03C78;
        const BYTE* player = Is(logic, 0x00BA9A74) && local < *(const DWORD*)(logic + 0x18) && local < 16
                                 ? Ptr(Ptr(logic, 0x1C), local * 4) : NULL;
        if (!Is(player, 0x00BA63D4) || id >= 29 || collection != Ptr(player, 0xC + id * 4)) {
            Log("custom bests: %s: the local result could not be identified", what);
            return;
        }
        const BYTE* dq = Ptr(collection, 0x34);
        if (row[0x2F] || !Is(collection, kCollectionVt) || !Is(dq, kIntVt) || *(const int*)(dq + 0xC) == 1) {
            Log("custom bests: %s: did not finish, nothing kept", what);
            return;
        }
        const BYTE* time = Ptr(collection, 0xC);
        if (*(const int*)(list + 0x2C) != 1 || !Is(time, kTimeVt)) return;
        uint64_t value = *(const uint64_t*)(time + 0x10);
        if (r.kind == KIND_DEADLINE) {
            const uint64_t start = 100ull * DeadlineStart(r);
            // the native save can run before the results screen turns the clock into time left (dlcrivals.cpp)
            if (DeadlineRowShowsTimeLeft(time)) value = value && value < start ? start - value : 0;
            if (value >= start) value = 0;
        }
        if (!value || value >= kMaxCentis) return;
        Keep(r, (uint32_t)value);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        if (s_resultFault != screen) {
            s_resultFault = screen;
            Log("custom bests: the result could not be read");
        }
    }
}

static void __fastcall Hook_ResultsUpdate(BYTE* self, void*, float dt)
{
    StoreResult(self);
    s_origResultsUpdate(self, dt);
}

// ---- the finish card

static struct {
    const BYTE* setup;  // the race the card is for (NULL: not ours)
    char text[64];
} s_card;

// dlcpickups.cpp's cRaceEnd enter, before the card is shown: +0x810 (0x807730 set it from the game's own board,
// read at 0x80856A) is the new best against the bests kept here
void CustomBestsRaceEnd(BYTE* card)
{
    s_card.setup = NULL;
    s_resultHandled = s_resultFault = NULL;  // a new finish: its results are new, also in a reused list
    if (!s_installed) return;
    __try {
        const BYTE* setup = Ptr(card, 0x390);
        const char* shown = (const char*)Ptr(card, 0x814);
        Rules r;
        if (!shown || !*shown || !FinishedRaceRules(setup, &r)) return;
        const uint64_t value = *(const uint64_t*)(card + 0x808);
        const uint64_t limit = r.kind == KIND_DEADLINE ? 100ull * DeadlineStart(r) : kMaxCentis;
        bool ready;
        const uint32_t best = StoredBest(r, &ready);
        if (!ready || !value || value >= limit) return;  // the game's card as it is (the lap choice's notice)
        const bool newBest = !best || value < best;
        card[0x810] = newBest ? 1 : 0;
        // as short as the lap choice's "NO RECORD: LAPS CHANGED", which the card shows in full
        if (r.kind == KIND_RACE) sprintf_s(s_card.text, "NEW BEST: %u LAP%s", r.rule, r.rule == 1 ? "" : "S");
        else if (r.rule) sprintf_s(s_card.text, "NEW BEST: +%u S BONUS", r.rule);
        else strcpy_s(s_card.text, "NEW BEST: NO PICKUPS");
        s_card.setup = setup;
        char what[64];
        Describe(r, what, sizeof what);
        Log("custom bests: finish card %s %llu cs, best %u cs: %s", what, value, best, newBest ? "new best" : "no new best");
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        s_card.setup = NULL;
        Log("custom bests: the finish card could not be read");
    }
}

static bool MovieIs(void* movie, const char* name)
{
    char got[48];
    return ReadMovieName(movie, got, sizeof got) && !_stricmp(got, name);
}

// the card's "NEW PERSONAL BEST" line names the rules instead; true when out[] (room for count values) holds the arguments to use
bool CustomBestsInvokeArgs(void* movie, const char* path, const GFxValue* args, unsigned count, GFxValue* out)
{
    if (!s_card.setup || !args || count > 8) return false;
    int at = -1;
    __try {
        for (unsigned i = 0; i < count; i++)
            if (args[i].type == GFX_STRING && args[i].str && !strcmp(args[i].str, "TEXT_NEW_PERSONAL_BEST")) at = (int)i;
        if (at < 0 || Ptr(*(BYTE* const*)0x00D66B28, 0x14) != s_card.setup) return false;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return false;
    }
    if (!MovieIs(movie, "RaceEnd.gfx")) return false;
    memcpy(out, args, count * sizeof(GFxValue));
    out[at].str = s_card.text;
    Log("custom bests: finish card \"%s\" (%s)", s_card.text, path ? path : "?");
    return true;
}

// ---- the Quick Play track card

struct TrackBest {
    const void* movie;  // the card's movie (NULL: the card is the game's)
    bool shown;         // a best for these rules: text; else the game's best is hidden
    char text[24];
};
static thread_local const TrackBest* s_trackBest;
static const BYTE* s_cardList;  // the track list whose selected card was updated last (for CustomBestsLapsChanged)

// the rules a race on this track would get from the menu's settings now; false: the game's own board (or
// dlcrecords.cpp) shows what applies
static bool MenuRules(const char* track, const char* sub, const char* mode, Rules* r)
{
    r->layout = LayoutOf(track, sub);
    if (r->layout < 0 || !mode) return false;
    if (!_stricmp(mode, "QuickRace.params")) {
        char key[48];
        int def = 0;
        if (_snprintf_s(key, _TRUNCATE, "%s_%s", track, sub) < 0) return false;
        int laps = LapMenuTrackLaps(key, &def);
        if (!laps) {  // the track's own laps (without LapSelect not read: the layout's)
            if (!DefaultLapsKeptHere(r->layout, track, sub)) return false;
            laps = def ? def : kLayouts[r->layout].noPcBoardLaps;
        }
        if (laps < 1 || laps > 16) return false;
        r->kind = KIND_RACE;
        r->rule = (uint16_t)laps;
        return true;
    }
    const int bonus = DeadlineBonusSeconds();
    if (!IsDeadlineMode(mode) || bonus < 0) return false;
    r->kind = KIND_DEADLINE;
    r->rule = (uint16_t)bonus;
    return true;
}

static void FormatTime(unsigned cs, char (&text)[24])
{
    sprintf_s(text, "%02u:%02u.%02u", cs / 6000, (cs / 100) % 60, cs % 100);
}

// the card is drawn again often: a line when what it shows changes
static void NoteCard(const char* what, const char* shown)
{
    static char last[128];
    char line[128];
    if (_snprintf_s(line, _TRUNCATE, "%s: %s", what, shown) < 0 || !strcmp(line, last)) return;
    strcpy_s(last, line);
    Log("custom bests: track card %s", line);
}

// the selected track card's row, as dlcrecords.cpp's PrepareTrackBest finds it (the same checks)
static void PrepareTrackBest(TrackBest& best, const BYTE* self, DWORD index, DWORD widget)
{
    __try {
        const char* name = (const char*)Ptr((const BYTE*)widget, 4);
        if (!name || strcmp(name, "default")) return;  // the track card, at 0x485C7A
        const BYTE* list = Ptr(self, 4);
        const BYTE* screen = Ptr(list, 0x18);
        if (!screen || *(const DWORD*)(screen + 0x240) != 1) return;
        const BYTE* setup = (const BYTE*)0x00D6EE78;  // the frontend setup 0x453300 returns
        const int type = *(const int*)setup;
        if (type == 6 || type == 7 || *(const int*)(setup + 0x9C) != 1 || OnlineSession()) return;
        if (index >= *(const DWORD*)(list + 8)) return;
        const BYTE* menu = Ptr(list, 0);
        if (!menu) return;
        const DWORD count = *(const DWORD*)(menu + 0x60);
        const DWORD current = count ? ((const DWORD*)Ptr(menu, 0x64))[count - 1] : *(const DWORD*)(menu + 0x58);
        if (index != current) return;
        const BYTE* rows = Ptr(list, 0xC);
        if (!rows) return;
        const BYTE* item = rows + index * 8;
        const BYTE* track = Ptr(item, 0);
        const char* trackName = (const char*)Ptr(track, 0);
        const char* subtrack = (const char*)Ptr(track, 0x48);
        s_cardList = list;
        Rules r;
        if (!MenuRules(trackName, subtrack, (const char*)Ptr(setup, 0x988), &r)) {
            char card[64];
            if (trackName && subtrack && _snprintf_s(card, _TRUNCATE, "%s %s", trackName, subtrack) >= 0)
                NoteCard(card, "the game's own card");
            return;
        }
        char what[64];
        Describe(r, what, sizeof what);
        using Locked_t = bool(__thiscall*)(const BYTE*);
        const BYTE* career = *(const BYTE* const*)0x00D64E40;
        char newTrackKey[64];
        const char* key = newTrackKey;
        using IsNew_t = bool(__thiscall*)(const BYTE*, const char* const*);
        if (((Locked_t)0x004851C0)(item) || ((Locked_t)0x00479670)(screen) || !career
            || _snprintf_s(newTrackKey, _TRUNCATE, "%s%s", trackName, subtrack) < 0
            || ((IsNew_t)0x00772CB0)(career, &key)) {
            NoteCard(what, "locked or new, the game's own card");
            return;
        }
        bool ready;
        uint32_t cs = StoredBest(r, &ready);
        if (r.kind == KIND_DEADLINE) {  // shown as the time left, as the DLC board's
            const uint32_t start = 100u * DeadlineStart(r);
            cs = cs && cs < start ? start - cs : 0;
        }
        best.shown = ready && cs;
        if (best.shown) FormatTime(cs, best.text);
        best.movie = Ptr(Ptr((const BYTE*)widget, 0xC), 4);
        NoteCard(what, best.shown ? best.text : ready ? "no best" : "no usable file");
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        best.movie = NULL;
    }
}

void CustomBestsUpdateTrack(QpItemUpdate_t original, void* self, DWORD index, DWORD selected, DWORD widget)
{
    if (!s_trackCards) {
        DlcRecordsUpdateTrack(original, self, index, selected, widget);
        return;
    }
    TrackBest best = {};
    if ((BYTE)selected) PrepareTrackBest(best, (const BYTE*)self, index, widget);
    const TrackBest* previous = s_trackBest;
    s_trackBest = best.movie ? &best : NULL;
    __try {
        DlcRecordsUpdateTrack(original, self, index, selected, widget);
    } __finally {
        s_trackBest = previous;
    }
}

// lap_menu.cpp's lap choice changed the laps on the track select (screen: the cNewQuickPlay it checked): the
// selected card shows the best of the old laps until its item update runs again. The track list's carousel has a
// "refresh" flag (+0xE4: set by the list itself at 0x48548C, read and cleared at 0x45F3B5 before 0x45E310 updates the
// visible items), so the game's own update draws the card again with the best for the new laps (or its own best).
// The list is the screen's own (+0x140, the object 0x4866A0 checks at 0x47A469), its carousel at +0.
void CustomBestsLapsChanged(const BYTE* screen)
{
    if (!s_trackCards || !s_cardList || !screen) return;
    __try {
        BYTE* menu = Ptr(s_cardList, 0);
        if (s_cardList != screen + 0x140 || Ptr(s_cardList, 0x18) != screen || !menu ||
            *(const DWORD*)(screen + 0x240) != 1) {
            static bool logged;
            if (!logged) Log("custom bests: the track card's list is not the screen's, not refreshed for the new laps");
            logged = true;
            return;
        }
        menu[0xE4] = 1;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

// PlaySelectedAnim(best text, shown): the best for the rules in force, in place of the game's or the DLC board's
bool CustomBestsTrackArgs(void* movie, const char* path, const GFxValue* args, unsigned count, GFxValue* out)
{
    const TrackBest* best = s_trackBest;
    if (!best || best->movie != movie || count != 2 || path != kPlaySelectedAnim || !args || args[0].type != GFX_STRING ||
        args[1].type != GFX_BOOL)
        return false;
    out[0] = args[0];
    out[0].str = best->shown ? best->text : "";
    out[1] = args[1];
    out[1].boolean = best->shown ? 1 : 0;
    return true;
}

// ---- Deadline's timer: "BEST" with the time left of the best, at the start (dlcpickups.cpp, Pickups=0)

void CustomBestsDeadlineHud(const BYTE* resources, float start)
{
    if (!s_hud) return;
    __try {
        const BYTE* setup = Ptr(resources, 0x14);
        Rules r;
        if (!setup || !SoloQuickPlay(setup) ||
            !MenuRules((const char*)(setup + 0xE0), (const char*)Ptr(setup, 0x1E0), (const char*)Ptr(setup, 0x988), &r) ||
            r.kind != KIND_DEADLINE || start != (float)DeadlineStart(r))
            return;
        bool ready;
        const uint32_t cs = StoredBest(r, &ready);
        const unsigned countdown = 100u * DeadlineStart(r);
        if (!cs || cs >= countdown) return;
        const unsigned left = countdown - cs;
        BYTE* timer = Ptr(Ptr(Ptr(resources, 0xCC), 0x128), 0x114);  // the stock HUD initializer's (0x4C357C / 0x4C374F)
        if (!timer || !timer[9] || !Ptr(Ptr(timer, 0x158), 4)) return;
        typedef void(__thiscall* Label_t)(void*, const char*);
        typedef void(__thiscall* Time_t)(void*, unsigned, unsigned, unsigned);
        ((Label_t)0x00560600)(timer, "TEXT_BEST");
        ((Time_t)0x00560570)(timer, left / 6000, (left / 100) % 60, left % 100);
        Log("custom bests: Deadline timer shows the best, %u cs left", left);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("custom bests: Deadline best-time display unavailable");
    }
}

// ---- install

// cRaceResults::Update's slot holds the game's function or a hook of this DLL (lap_menu.cpp, dlcrecords.cpp)
extern "C" IMAGE_DOS_HEADER __ImageBase;

static bool ResultsSlotKnown()
{
    HMODULE owner = NULL;
    const void* fn = kResultsVtable[3];
    return (DWORD)fn == 0x00802AF0 ||
           (GetModuleHandleExA(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                               (LPCSTR)fn, &owner) && owner == (HMODULE)&__ImageBase);
}

void InstallCustomBests()
{
    if (!g_cfg.customBests) return;
    if (CurrentBuild() != BUILD_STEAM || !(g_cfg.patchMask & PATCH_CUSTOM_BESTS)) {
        Log("custom bests: disabled by the build or PatchMask");
        return;
    }
    __try {
        if (!ClassIs(kResultsVtable, 0x00C972C0, ".?AVcRaceResults@InGameUI@@") || !ResultsSlotKnown() ||
            !BytesMatch((void*)0x00802AF0, "6AFF686861B600") ||
            !BytesMatch((void*)0x00802B69, "8BBEA0040000807F3000742D8B5718") ||
            !BytesMatch((void*)0x00802B97, "8B8EA0040000E8CEFCFFFF") ||
            !BytesMatch((void*)0x0079A34F, "8B4E4C505255E8A6900600") ||
            !BytesMatch((void*)0x004467E0, "8B411C8B4C24048B048883C008") ||
            !BytesMatch((void*)0x0043FFC0, "8B56308B42048B40208B0083F806") ||
            !BytesMatch((void*)0x00807758, "8BBC243001000089BB0808000089830C080000C6831008000000") ||
            !BytesMatch((void*)0x0041CDE0, "53568B35204ED6005781C6CC070000BB5875D600") ||
            !BytesMatch((void*)0x00788C40, "53558B6C240C85ED8BD9") ||
            !BytesMatch((void*)0x00530D40, "53558B6C240C575533DB")) {
            Log("custom bests: results, finish card or profile signature mismatch, no custom bests");
            return;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("custom bests: signature check failed, no custom bests");
        return;
    }
    if (!InstallDlcRaceEnd()) {
        Log("custom bests: finish card hook could not be installed, no custom bests");
        return;
    }
    s_origResultsUpdate = (ResultsUpdate_t)kResultsVtable[3];
    if (!WriteSlot(&kResultsVtable[3], (void*)Hook_ResultsUpdate)) {
        Log("custom bests: results slot could not be written, no custom bests");
        return;
    }
    s_installed = true;

    bool cards = false;
    __try {
        cards = BytesMatch((void*)0x00485C55, "8B45048B40183BC35657") &&
                BytesMatch((void*)0x00485C73, "228424A402000068F42FBA00") &&
                BytesMatch((void*)0x00486206, "8B4E0C578D9424940000005268D822BB00") &&
                BytesMatch((void*)0x00453300, "B878EED600C3") && BytesMatch((void*)0x004851C0, "53558BE98B550085D25657") &&
                BytesMatch((void*)0x00479670, "81C1B0010000E9C5D80000") &&
                BytesMatch((void*)0x00772CB0, "535556578BE933FF397D70") &&
                BytesMatch((void*)0x00536AC0, "83EC108B54241C8B49048B018B4048");
        s_hud = BytesMatch((void*)0x004C3739, "8B560C8B8A280100008B8914010000") &&
                BytesMatch((void*)0x00560570, "83EC58568BF1807E0900") &&
                BytesMatch((void*)0x00560600, "83EC18568BF18B8658010000");
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        cards = s_hud = false;
    }
    // the Scaleform Invoke hook names the rules on the finish card, and shows the bests on the track card
    const bool steamLan = g_cfg.steamLan && (g_cfg.patchMask & PATCH_ONLINE);
    if (!steamLan) InstallMenuHook(false, true);
    const bool invoke = steamLan ? OnlineMenuHookInstalled() : MenuHookInstalled();
    s_trackCards = cards && invoke && DlcInstallTrackListHook();
    Log("custom bests: kept in GlimpsePB-<profile>.sav; Race with picked laps %s, Quarry's default laps without a "
        "native board, Deadline without pickups %s; track card %s, finish card line %s, Deadline timer %s",
        LapMenuInstalled() ? "on" : "off (LapSelect is off)",
        DeadlineBonusSeconds() >= 0 ? "on" : "off (needs Modes=1, Pickups=0 and the mode pack)",
        s_trackCards ? "on" : "unavailable", invoke ? "on" : "the game's own", s_hud ? "on" : "unavailable");
}
