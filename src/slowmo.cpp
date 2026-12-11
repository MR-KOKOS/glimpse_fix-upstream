// Split/Second PC fix - the crash and takedown slow motion above 30 fps (SlowMotionFix).
//
// Ported from Back on Air (MIT licence, https://github.com/xenophobentx/back-on-air, src/patch.cpp,
// "takedown_realtime" and "slow_half_steps"): the reverse engineering, the addresses and the byte checks are
// theirs; the hook, the photo mode handling, the timeline hook in .rdata, the replay steps and the general step
// scale are Glimpse's.
//
// Two slow motions give the game's update one 1/60 s tick instead of two:
//  - the cameras' slow motion: the in-game controller's update (0x4B4F90, called once by the race state's
//    update 0x417940 at 0x4179B5) runs with one tick, whatever the main loop counted, when in a one-player
//    race that is not a network one (race settings +0x9C == 1, the mode word [[0xD64E18]+8] not 2 or 3) the
//    takedown shots set the byte +0x2C of the camera output (race +0x30) or the byte +0x2A0 of the object at
//    race +0xCC (the inlined test at 0x4B4FE7). The Xbox 360 makes the same test (RESEARCH.md);
//  - the takedown replay: a slow-motion rewind playback (manager [0xD71264]: +0x100 playing, +0x108 slow),
//    which plays one tick of its records per update.
// At 30 fps an update holds two ticks, so one tick is half speed. At 60 fps (framerate.cpp) every update holds
// one tick already, so both slow motions ran at full speed and were over in half the time.
//
// The race state's update is slot 5 of its vtable (0xBA36B8 in .rdata, 0x417940), called once per main loop
// pass (0x55899E) with the tick count; it returns the next state, the state itself while it stays. Before it
// runs, the hook asks the controller's question from the same data (only read). In a playback only the
// replay counts (the rewind update ignores the tick count there), otherwise the cameras' request.
//
// SlowMotionFix=1 (smooth): a slowed update runs with its tick shortened to kSlow x (60 / frame rate) of
// 1/60 s, so every frame shows a new picture. The race update passes the tick time and the update time
// through 0x4AF810 (once, at 0x4B2730), which multiplies both by "Physics/Change Phys dt/Slow Motion cheat
// speed" (0xD113B8) while "Slow motion activated" (0xD71208) is set and the controller's step byte +0x1A745 is
// clear (0x4AF87D). For the one update the byte is set and the speed is the scale; what the update adds to the
// game clock (controller +0x1A740, += ticks/60 at 0x4B5083, not scaled) is scaled after it. The race's four
// timeline managers (race +0x150, +0x158, +0x15C, +0x160; slot 1 update(ticks, a, b) of four classes) move
// their timelines one frame of 1/60 s per tick whatever the scale, so they get floor(acc += ticks x scale)
// ticks, and no call when that is 0 (each call site sits behind "ticks > 0", the game's own case). The same goes
// while anyone else holds the game's time scale below 1 (the photo mode). The camera timelines (race +0x164,
// cCameraTimelineManager, a direct call at 0x4B364E) are not reached: they keep one frame per update.
// A slowed playback plays each one-tick record over n = 1/scale updates (60 fps: 2), the way a two-tick record
// plays at 30 fps. The record is given n ticks before its first update, so after it the record is under way (the
// post-loop "complete" query 0x7BDD90 answers 0, the step 0x7BDBC0 keeps it) and the players that follow the
// manager's tick position (0x7BDCE0: start + consumed - 1) are at its start tick. Before each further update but
// the last the consumed count is put back to 0, so the position stays there. Before the last it is n - 1 and the
// record's start tick (+4) n - 1 ticks earlier: the update consumes the n-th tick, the position is the record's
// own tick again and the query answers n, which the race update takes as the record's tick count for the
// timelines at race +0x150 and +0x15C and for the time of the effects (n x the scaled tick, 0x4B31F5): one
// 1/60 s tick for the record, as the game's own. After it the record is put back (start, one tick, consumed 1),
// so the next update leaves it as the game does. Of the two players that read a ring of their own one entry a
// call, the moving objects (race +0x1AC -> 0x7CCDC0) set their states from the same entry again and have their
// position (+0x24) put back after each update but the last; the Power Play states (race +0x208 -> 0x7C8810,
// matched by exact tick) are not called before the last (race +0x208 is 0 for those updates; the call at
// 0x4B2F1D and the race teardown 0x4ABCE6 both skip 0). If the playback goes otherwise, or anything stops the
// steps in between, the record is put back with one tick and none consumed: the next update plays it as the game
// does. Unknown playback code leaves replays to the game.
// SlowMotionFix=2 (30 steps a second): a slowed update is skipped when the one before it ran (the frame is drawn
// again), so a slow motion advances one tick per 1/30 s, exactly as at 30 fps; the AI (framerate.cpp) then runs
// in every update that runs, as at 30 fps.
// Photo mode (camera.cpp) and anyone else using the slow motion tweakables win: while the byte is set nothing
// here acts on the update. Split screen, network races and unknown code are left to the game.
#include "common.h"
#include <string.h>

typedef DWORD(__thiscall* StateUpdate_t)(void* self, DWORD ticks);
typedef DWORD(__thiscall* TimelineUpdate_t)(void* self, DWORD ticks, void* a, void* b);

static void** const kRunUpdateSlot = (void**)0x00BA36B8;  // cInGameRunState vtable 0xBA36A4, slot 5
static BYTE* const kRunUpdate = (BYTE*)0x00417940;
static void* const kRunState = (void*)0x00D66B14;          // the cInGameRunState object
static const DWORD kController = 0x00D66B24;               // run state +0x10: InGame::cInGameController
static const DWORD kControllerVt = 0x00BB642C;
static const DWORD kAiMgrVt = 0x00BC0A84;                  // race +0xBC: proves it is the race object
static const DWORD kModeObj = 0x00D64E18;
static const DWORD kRewindMgr = 0x00D71264;
static BYTE* const kSlowOn = (BYTE*)0x00D71208;            // "Slow motion activated"
static float* const kSlowSpeed = (float*)0x00D113B8;       // "Slow Motion cheat speed"
static BYTE* const kFastOn = (BYTE*)0x00D71210;            // "Fast motion activated"
static BYTE* const kTicksOverride = (BYTE*)0x00D71238;     // a debug tick count override (0x4B5043)
static BYTE* const kRewindDebug = (BYTE*)0x00D82664;       // "RewindTime/ManualToggleEnabled" (0x7BDF33)
static const DWORD kCtrlClock = 0x1A740, kCtrlStepByte = 0x1A745;
static const DWORD kRaceRewind = 0x1A8, kRaceMovers = 0x1AC, kRacePowerPlays = 0x208, kRaceCamTimelines = 0x164;
static const DWORD kMoversPos = 0x24;                      // the moving objects player's ring position
static const float kSlow = 0.5f;                           // the game's slow motion: half speed

// the four timeline manager classes: vtable slot 1 (thiscall, ret 0xC), the function and its first bytes
struct TimelineClass { void** slot; BYTE* fn; const char* sig; };
static const TimelineClass kTimelines[4] = {
    { (void**)0x00BD3F74, (BYTE*)0x0057DBE0, "538B5C240C56578BF98BCBE8" },  // standard, vtable 0xBD3F70
    { (void**)0x00BD423C, (BYTE*)0x00581DE0, "568BF183BE3014050000760A" },  // collision, 0xBD4238
    { (void**)0x00BD44F0, (BYTE*)0x00581F40, "568BF18B4610578D7E208D4C" },  // level load, 0xBD44EC
    { (void**)0x00BD4718, (BYTE*)0x00582E60, "6AFF68901AB30064A1000000" },  // vehicle, 0xBD4714
};

struct CodeSig { DWORD va; const char* hex; };
// the time scale's step byte test, factor choice and multiplications, its one call in the race update, the tick
// count override, the game clock
static const CodeSig kScaleCode[] = {
    { 0x004AF87D, "80BE45A70100007467" },
    { 0x004AF8ED, "803D0812D70000740AF30F1005B813D100EB19803D1012D70000740AF30F1005C013D100EB06" },
    { 0x004AF913, "F30F104424088B442414F30F1008F30F59C8F30F11088B442418F30F1008F30F59C8F30F1108" },
    { 0x004B2700, "F30F10450C8BF08D442410508D4C2440518D542450F30F2ACEF30F59C8528BCB89742454" },
    { 0x004B2724, "F30F11442448F30F114C241CE8DBD0FFFF" },
    { 0x004B5043, "803D3812D7000074198B80E401000083B8B4090000007E0A8BB8B4090000897C2418" },
    { 0x004B5065, "8A155C13D1008B8E54A70100F30F2AC7F30F5905200DBA00F30F11442414F30F588640A70100" },
    { 0x004B508B, "88542411F30F118640A70100" },
    // the four timeline calls: the tick count is the first argument, the result is not used
    { 0x004B324A, "8B116A00508B420456FFD0" }, { 0x004B3264, "8B116A00508B420456FFD0" },
    { 0x004B350B, "8B31528B56045057FFD2" }, { 0x004B3535, "8B31528B56045057FFD2" },
};
// the playback: its players in the tick loop, the ticks consumed, the rewind manager's update and record step,
// the tick position, the "record complete" query and its call (with the two timelines it feeds), the moving
// objects' and the Power Plays' players, the manual rewind toggle, the race teardown of the players
static const CodeSig kReplayCode[] = {
    { 0x004B2EBA, "8B88A8010000E8FBA8300083F80175588B53148B8AAC0100008D44244450E8E39E31008B4B148B89B0010000E8159B31" },
    { 0x004B2EEA, "008B53148B8AB4010000E8779231008B43148B90580100008B80BC010000528BC8E8A07931008B43148B880802000085" },
    { 0x004B2F1A, "C97405E83E683100" },
    { 0x004B2E24, "8B4B148B89A8010000E8EEA93000" },
    { 0x007BD820, "83813001000001C3" },
    { 0x007BDEA0, "568BF180BE1001000000578B7C240C742F8B8E000100008B861401000085C051898600010000C68610010000008BCE57" },
    { 0x007BDED0, "7507E859FAFFFFEB1DE842FBFFFFEB1683BE0001000000577507E821FCFFFFEB05E8CAFCFFFF83BE000100000075078B" },
    { 0x007BDF00, "C75F5EC2040083BE0801000000750F8BCEE86AFDFFFF8B40085F5EC204005FB8010000005EC2" },
    { 0x007BDBC0, "568BF18B8E2C0100008B862401000003C199F7BE20010000578BBE300100008D04528B961C0100003B7C82080F858500" },
    { 0x007BDBF0, "00008B860C010000C78630010000000000008986080100008B962801000083EA013BCA740E83C1015F898E2C0100005E" },
    { 0x007BDC20, "C2040083" },
    { 0x007BDC77, "5F5EC20400" },
    { 0x007BDCE0, "83EC088B813001000083E80185C05689442404C744240800000000" },
    { 0x007BDD90, "568BF183BE0001000000742283BE0801000000741983BE30010000007410E8CDFEFFFF8B8E300100003B4808750C8BCE" },
    { 0x007BDDC0, "E8BBFEFFFF8B40085EC333C05EC3" },
    { 0x007BDF30, "83EC10803D6426D80000578BF90F84EC000000" },
    { 0x004B31C4, "8B4C2424E8C3AB300085C08B53148B52508B0D58C2D600895424248A51508B7424248896880000008B53148B52508D71" },
    { 0x004B31F4, "30F30F2AC0F30F5944243C" },
    { 0x004B323B, "8B43148B88500100008B80540100008B116A00508B420456FFD08B43148B885C0100008B8054010000" },
    { 0x007CCDC0, "83EC285355568BF18B461C0346245799F77E1833ED8D4424105550896C24188BFAC1E70A037E14E87409D7FF8B4C2418" },
    { 0x007CCDF0, "83C408807E1100894C24140F8417010000" },
    { 0x007CCF0F, "C6461100E9150100008BCEE801FCFFFF396E0C" },
    { 0x007CD02D, "8D5424106A0052E84707D7FF8B4E208B462483E90183C4083BC17D0683C0018946245F5E5D5B83C428C2" },
    { 0x007CCB20, "5356578BF98B0D6412D700E8B011FFFF8BD88B4F283B4F400F8DA4000000" },
    { 0x007C9760, "80793C007405E925E7FFFFE9A0F0FFFF" },
    { 0x007C8D53, "8B464083E90183C4083BC1C6464C007D0683C0018946405F5E5B8BE55DC3" },
    { 0x004ABCCE, "8B8EAC0100003BCB899EB001000074088B118B026A01FFD08B8E080200003BCB899EAC010000740E8B118B026A01FFD0" },
};

// the pause: the controller's update asks the pause manager (0x7990B0: state +8 is 2 or 3); while it is paused
// the race update (0x4B2670) is not called, the paused one (0x4B2120) is
static const DWORD kPauseMgr = 0x00D66AD0;
static const CodeSig kPauseCode[] = {
    { 0x004B51B2, "8B0DD06AD600E8F33E2E00" },
    { 0x007990B0, "8B410883F802740883F803740333C0C3B801000000C3" },
};

enum { MODE_OFF, MODE_SMOOTH, MODE_SKIP };
static int s_mode;                      // as installed
static bool s_replayKnown;              // the playback code is the known build
static bool s_scaleKnown;               // the time scale and game clock code is the known build
static StateUpdate_t s_origRunUpdate;
static TimelineUpdate_t s_origTimeline[4];
static volatile float s_stepScale = 1.0f;  // the tick scale of the update running (1: the game's own)
static BYTE s_onBefore;                 // the tweakables before the scaled update that is running
static float s_speedBefore;

static bool Readable(DWORD p, size_t n) { return p && !IsBadReadPtr((const void*)p, n); }
static DWORD Rd(DWORD p) { return *(volatile DWORD*)p; }
static BYTE Rb(DWORD p) { return *(volatile BYTE*)p; }
static void Wr(DWORD p, DWORD v) { *(volatile DWORD*)p = v; }

static bool CodeKnown(const CodeSig* sigs, size_t n)
{
    for (size_t i = 0; i < n; i++)
        if (!BytesMatch((void*)sigs[i].va, sigs[i].hex)) return false;
    return true;
}

// the game is paused: nothing of the race runs, so nothing here acts (checked at install, kPauseCode)
static bool Paused()
{
    const DWORD pm = Rd(kPauseMgr);
    if (!Readable(pm, 12)) return false;
    const DWORD state = Rd(pm + 8);
    return state == 2 || state == 3;
}

// The tick scale of a slowed update: the game's half speed, of the 1/60 s tick a frame holds at this frame rate
// (60 fps: 0.5). A frame rate above 60 would scale every race update by 60 / rate on its own; the slow motion
// then runs at half of that.
static float SlowStepScale() { return kSlow * 60.0f / (float)g_cfg.frameRate; }
// the updates a one-tick record of the playback is played over (60 fps: 2)
static DWORD ReplaySteps() { return (DWORD)(1.0f / SlowStepScale() + 0.5f); }

// the in-game controller and its race object, when both look like the known build
static bool RaceObjects(DWORD* ctrl, DWORD* race)
{
    DWORD c = Rd(kController);
    if (!Readable(c, kCtrlStepByte + 1) || Rd(c) != kControllerVt) return false;
    DWORD r = Rd(c + 0x14);
    if (!Readable(r, kRacePowerPlays + 4)) return false;
    DWORD ai = Rd(r + 0xBC);
    if (!Readable(ai, 4) || Rd(ai) != kAiMgrVt) return false;
    *ctrl = c;
    *race = r;
    return true;
}

// one local player, not a network mode: the first two conditions of the controller's one-tick test
static bool SinglePlayerOffline(DWORD race)
{
    DWORD settings = Rd(race + 0x14);
    if (!settings || !Readable(settings + 0x9C, 4) || Rd(settings + 0x9C) != 1) return false;
    DWORD mode = Rd(kModeObj);
    if (!mode || !Readable(mode + 8, 4)) return false;
    DWORD m = Rd(mode + 8);
    return m != 2 && m != 3;
}

// the cameras ask for one tick (the rest of the test at 0x4B4FE7)
static bool CamerasAskOneTick(DWORD race)
{
    DWORD out = Rd(race + 0x30);
    if (out && Readable(out + 0x2C, 1) && Rb(out + 0x2C)) return true;
    DWORD o = Rd(race + 0xCC);
    return o && Readable(o + 0x2A0, 1) && Rb(o + 0x2A0);
}

// the camera timelines playing (race +0x164: +0xC count, +0x10 entries of 8 bytes, the timeline at +4, playing
// while its +0xC is 1), for the log: they are not scaled
static DWORD CameraTimelinesPlaying(DWORD race)
{
    DWORD mgr = Rd(race + kRaceCamTimelines);
    if (!Readable(mgr, 0x14)) return 0;
    DWORD n = Rd(mgr + 0xC), arr = Rd(mgr + 0x10), playing = 0;
    if (n > 64 || !Readable(arr, n * 8)) return 0;
    for (DWORD i = 0; i < n; i++) {
        DWORD t = Rd(arr + i * 8 + 4);
        if (Readable(t, 0x10) && Rd(t + 0xC) == 1) playing++;
    }
    return playing;
}

// ---------------------------------------------------------------- timelines in a scaled update

struct TimelineAcc { void* self; float acc; DWORD used; };
static TimelineAcc s_acc[8];
static DWORD s_accUse;

static DWORD TimelineRun(int k, void* self, DWORD ticks, void* a, void* b)
{
    float scale = s_stepScale;
    if (scale == 1.0f && *kSlowOn) {  // the game's own time scale held by someone else (photo mode: 0.000001)
        const float s = *kSlowSpeed;
        if (s >= 0.0f && s < 1.0f) scale = s;
    }
    if (scale == 1.0f || ticks == 0 || ticks > 64) return s_origTimeline[k](self, ticks, a, b);
    // one accumulator per manager; a new one takes the entry not called for the longest time
    TimelineAcc* e = NULL;
    for (TimelineAcc& x : s_acc) {
        if (x.self == self) {
            e = &x;
            break;
        }
        if (!e || x.used < e->used) e = &x;
    }
    if (e->self != self) {
        e->self = self;
        e->acc = 0;
    }
    e->used = ++s_accUse;
    e->acc += ticks * scale;
    DWORD n = (DWORD)(e->acc + 1e-4f);
    e->acc -= (float)n;
    if (e->acc < 0) e->acc = 0;
    return n ? s_origTimeline[k](self, n, a, b) : 0;
}

static DWORD __fastcall Hook_Timeline0(void* self, void*, DWORD t, void* a, void* b) { return TimelineRun(0, self, t, a, b); }
static DWORD __fastcall Hook_Timeline1(void* self, void*, DWORD t, void* a, void* b) { return TimelineRun(1, self, t, a, b); }
static DWORD __fastcall Hook_Timeline2(void* self, void*, DWORD t, void* a, void* b) { return TimelineRun(2, self, t, a, b); }
static DWORD __fastcall Hook_Timeline3(void* self, void*, DWORD t, void* a, void* b) { return TimelineRun(3, self, t, a, b); }
static void* const kTimelineHooks[4] = { (void*)Hook_Timeline0, (void*)Hook_Timeline1, (void*)Hook_Timeline2,
                                         (void*)Hook_Timeline3 };

// ---------------------------------------------------------------- one slowed stretch, for the log

static struct {
    bool on, camera, replay, whole;  // whole: this update runs in whole ticks (the skip): the AI runs every update
    unsigned updates, skipped, scaled, camTimelines, resets;
    const char* firstReset;
    float clock0;
    DWORD ctrl;
    LARGE_INTEGER t0;
} s_st;
static bool s_lastSkipped;     // the update before was skipped (never two in a row)
static DWORD s_lastNext;       // what the last update that ran returned
static DWORD s_holds;          // updates photo mode held a playback on its tick

// ---------------------------------------------------------------- the playback's record over several updates

static struct {
    bool on;               // given n ticks, not put back yet
    DWORD race, mgr, ring, ticksAt, start, index, left;  // left: updates still to come, the last included
} s_record;

static DWORD RecordTicksAt(DWORD m, DWORD index)
{
    DWORD ring = Rd(m + 0x11C), cap = Rd(m + 0x120), first = Rd(m + 0x124);
    if (!ring || cap == 0 || cap > 4096 || index >= cap) return 0;
    DWORD at = ring + ((first + index) % cap) * 12 + 8;
    return Readable(at - 4, 8) ? at : 0;
}

// the record's ring entry is still where it was, in the live race and playback manager it was planned in
static bool RecordThere()
{
    DWORD ctrl, race;
    const DWORD m = s_record.mgr;
    return RaceObjects(&ctrl, &race) && race == s_record.race && Rd(kRewindMgr) == m && Rd(race + kRaceRewind) == m &&
           Readable(m, 0x134) && Rd(m + 0x11C) == s_record.ring && RecordTicksAt(m, s_record.index) == s_record.ticksAt;
}

// ... and it is the current record of the playback, with its own start tick and n ticks
static bool RecordLive()
{
    const DWORD m = s_record.mgr;
    return RecordThere() && Rd(m + 0x100) && Rd(m + 0x12C) == s_record.index && Rd(s_record.ticksAt - 4) == s_record.start &&
           Rd(s_record.ticksAt) == ReplaySteps();
}

// The record as the game's own again: its start tick, one tick; when it is the current one and was started, none
// consumed, so the next update plays it as the game does, every player once. When its entry is not the same any
// more nothing is written (it may be gone). Logged once a stretch.
static void RecordReset(const char* why)
{
    if (!s_record.on) return;
    s_record.on = false;
    const DWORD m = s_record.mgr, n = ReplaySteps();
    if (RecordThere() && Rd(s_record.ticksAt) == n &&
        (Rd(s_record.ticksAt - 4) == s_record.start || Rd(s_record.ticksAt - 4) == s_record.start - (n - 1))) {
        Wr(s_record.ticksAt - 4, s_record.start);
        Wr(s_record.ticksAt, 1);
        if (Rd(m + 0x12C) == s_record.index && Rd(m + 0x130) >= 1) Wr(m + 0x130, 0);
    }
    if (why && !s_st.resets++) s_st.firstReset = why;
}

// ---------------------------------------------------------------- the stretch

static float Clock(DWORD ctrl) { return *(volatile float*)(ctrl + kCtrlClock); }

static void StretchEnd()
{
    if (!s_st.on) return;
    s_st.on = false;
    for (TimelineAcc& x : s_acc) x.acc = 0;
    LARGE_INTEGER now, freq;
    QueryPerformanceCounter(&now);
    QueryPerformanceFrequency(&freq);
    double wall = (double)(now.QuadPart - s_st.t0.QuadPart) / freq.QuadPart;
    DWORD ctrl, race;
    double game = RaceObjects(&ctrl, &race) && ctrl == s_st.ctrl ? Clock(ctrl) - s_st.clock0 : -1.0;
    Log("slow motion end (%s%s%s): %u updates, %u scaled, %u skipped, %.2f s, game clock %.2f s (x%.2f); "
        "camera timelines playing in %u",
        s_st.camera ? "cameras" : "", s_st.camera && s_st.replay ? " + " : "", s_st.replay ? "slow replay" : "",
        s_st.updates, s_st.scaled, s_st.skipped, wall, game, wall > 0 && game >= 0 ? game / wall : 0.0, s_st.camTimelines);
    if (s_st.resets) Log("slow motion: %u replay records played as the game's own, first: %s", s_st.resets, s_st.firstReset);
}

static void StretchStep(bool replay, DWORD ctrl, DWORD race)
{
    if (!s_st.on) {
        memset(&s_st, 0, sizeof(s_st));
        s_st.on = true;
        s_st.ctrl = ctrl;
        s_st.clock0 = Clock(ctrl);
        QueryPerformanceCounter(&s_st.t0);
    }
    (replay ? s_st.replay : s_st.camera) = true;
    s_st.updates++;
    if (CameraTimelinesPlaying(race)) s_st.camTimelines++;
}

// framerate.cpp: a slow motion in whole ticks is on, so the AI runs in every update, as at 30 fps
bool SlowMotionWholeSteps() { return s_st.on && s_st.whole; }

// ---------------------------------------------------------------- the race state's update

enum Action { RUN, SCALED, RECORD_KEEP, RECORD_LAST };

static DWORD RunUpdate(void* self, DWORD ticks)
{
    s_lastSkipped = false;
    s_lastNext = s_origRunUpdate(self, ticks);
    return s_lastNext;
}

// the game's time scale back as it was, also when the update is left by an exception
static void ScaleOff(float scale)
{
    s_stepScale = 1.0f;
    if (*kSlowOn == 1 && *kSlowSpeed == scale) {
        *kSlowOn = s_onBefore;
        *kSlowSpeed = s_speedBefore;
    } else {
        static bool said;
        if (!said) Log("slow motion: the time scale was changed during a scaled update, left as it was set");
        said = true;
    }
}

static DWORD GuardedRun(void* self, DWORD ticks, float scale)
{
    DWORD next = 0;
    __try {
        next = RunUpdate(self, ticks);
    } __finally {
        ScaleOff(scale);
    }
    return next;
}

// a scaled update can run: the game's own time scale is not in use and the controller steps as usual
static bool ScaleReady(DWORD ctrl)
{
    return s_mode == MODE_SMOOTH && !Rb(ctrl + kCtrlStepByte) && !*kSlowOn && !*kFastOn && !*kTicksOverride;
}

// the controller and race the update was planned for are still the live ones
static bool StillLive(DWORD ctrl, DWORD race)
{
    DWORD c, r;
    return RaceObjects(&c, &r) && c == ctrl && r == race;
}

static DWORD ScaledUpdate(void* self, DWORD ticks, DWORD ctrl, DWORD race, Action a)
{
    const float scale = SlowStepScale();
    volatile float* clock = (volatile float*)(ctrl + kCtrlClock);
    const float clockBefore = *clock;
    // a record's updates before its last: the Power Plays' player is not called, the moving objects' player is
    // put back to the same entry
    DWORD powerplays = 0, movers = 0, moversPos = 0;
    if (a == RECORD_KEEP) {
        powerplays = Rd(race + kRacePowerPlays);
        Wr(race + kRacePowerPlays, 0);
        movers = Rd(race + kRaceMovers);
        if (Readable(movers, kMoversPos + 4)) moversPos = Rd(movers + kMoversPos);
        else movers = 0;
    }
    s_onBefore = *kSlowOn;
    s_speedBefore = *kSlowSpeed;
    *kSlowSpeed = scale;
    *kSlowOn = 1;
    s_stepScale = scale;
    DWORD next = 0;
    __try {
        next = GuardedRun(self, ticks, scale);
    } __finally {  // left by an exception: the players and the record back as the game's own
        if (AbnormalTermination() && a != SCALED && StillLive(ctrl, race)) {
            if (a == RECORD_KEEP) {
                if (Rd(race + kRacePowerPlays) == 0) Wr(race + kRacePowerPlays, powerplays);
                if (movers && Rd(race + kRaceMovers) == movers && Rd(movers + kMoversPos) == moversPos + 1)
                    Wr(movers + kMoversPos, moversPos);
            }
            RecordReset("the update threw");
        }
    }
    if (!StillLive(ctrl, race)) {  // the race went inside the update: its memory is not ours to touch
        s_record.on = false;
        return next;
    }
    const float added = *clock - clockBefore;
    if (added > 0.0f && added < 0.5f) *clock = clockBefore + added * scale;
    if (a == RECORD_KEEP) {
        if (Rd(race + kRacePowerPlays) == 0) Wr(race + kRacePowerPlays, powerplays);
        if (movers && Rd(race + kRaceMovers) == movers && Rd(movers + kMoversPos) == moversPos + 1)
            Wr(movers + kMoversPos, moversPos);
        if (s_record.on && !(RecordLive() && Rd(s_record.mgr + 0x130) == 1)) RecordReset("the update did not start it");
    } else if (a == RECORD_LAST && s_record.on) {
        // the n-th tick consumed: the record back as the game's own, complete (one tick, consumed 1)
        const DWORD m = s_record.mgr, n = ReplaySteps();
        if (RecordThere() && Rd(m + 0x12C) == s_record.index && Rd(m + 0x130) == n && Rd(s_record.ticksAt) == n &&
            Rd(s_record.ticksAt - 4) == s_record.start - (n - 1)) {
            s_record.on = false;
            Wr(s_record.ticksAt - 4, s_record.start);
            Wr(s_record.ticksAt, 1);
            Wr(m + 0x130, 1);
        } else {
            RecordReset("the last update did not complete it");
        }
    }
    return next;
}

// Photo mode holds the world with the time scale, but a playback (takedown or crash replay) goes by updates:
// each update consumes a tick of its record. Held: the record's consumed count one lower, so the update
// consumes the same tick again (0x7BDBC0 stays, the cursor 0x7BDCE0 is the same); the Power Plays' player is
// not called and the moving objects' player is put back, as in a record's updates before its last.
static bool PhotoHold(DWORD m, DWORD race)
{
    if (!PhotoHoldsWorld() || !s_replayKnown || !Readable(m, 0x134) || !Rd(m + 0x100) || Rb(m + 0x110) ||
        Rd(race + kRaceRewind) != m || *kRewindDebug)
        return false;
    // a normal-speed playback runs all of a record's ticks in one update (0x7BDF06): held only when that is one
    const DWORD cur = Rd(m + 0x12C), at = RecordTicksAt(m, cur), consumed = Rd(m + 0x130);
    return at && cur < Rd(m + 0x128) && consumed >= 1 && consumed <= Rd(at) && (Rd(m + 0x108) || Rd(at) == 1);
}

static DWORD HeldUpdate(void* self, DWORD ticks, DWORD ctrl, DWORD race, DWORD m)
{
    const DWORD cur = Rd(m + 0x12C), consumed = Rd(m + 0x130), powerplays = Rd(race + kRacePowerPlays);
    DWORD movers = Rd(race + kRaceMovers), moversPos = 0;
    if (Readable(movers, kMoversPos + 4)) moversPos = Rd(movers + kMoversPos);
    else movers = 0;
    Wr(m + 0x130, consumed - 1);
    Wr(race + kRacePowerPlays, 0);
    DWORD next = 0;
    bool ran = false, mgrLive = false;
    __try {
        next = RunUpdate(self, ticks);
        ran = true;
    } __finally {  // also when the update is left by an exception: the players and the record as they were
        if (StillLive(ctrl, race)) {
            if (Rd(race + kRacePowerPlays) == 0) Wr(race + kRacePowerPlays, powerplays);
            if (movers && Rd(race + kRaceMovers) == movers && Rd(movers + kMoversPos) == moversPos + 1)
                Wr(movers + kMoversPos, moversPos);
            mgrLive = Rd(kRewindMgr) == m && Rd(race + kRaceRewind) == m && Readable(m, 0x134);
            if (mgrLive && !ran && Rd(m + 0x12C) == cur && Rd(m + 0x130) == consumed - 1) Wr(m + 0x130, consumed);
        }
    }
    static bool said;
    if (mgrLive && !said && (Rd(m + 0x12C) != cur || Rd(m + 0x130) != consumed)) {
        said = true;
        Log("slow motion: photo mode, the playback moved on from record %u (%u ticks consumed)", cur, consumed);
    }
    return next;
}

// A slowed playback in smooth mode: which record this update plays, and whether it is slow. Returns the action;
// *slowed says whether the update belongs to a slow motion.
static Action PlanReplay(DWORD m, DWORD ctrl, DWORD race, bool* slowed)
{
    if (!(s_mode == MODE_SMOOTH && ScaleReady(ctrl) && Rd(race + kRaceRewind) == m && !*kRewindDebug &&
          Readable(m, 0x134) && !Rb(m + 0x110))) {
        RecordReset("smooth steps not possible");
        return RUN;
    }
    const DWORD steps = ReplaySteps();
    if (s_record.on) {
        if (RecordLive() && Rd(m + 0x130) == 1) {
            *slowed = true;
            if (--s_record.left > 1) {
                Wr(m + 0x130, 0);  // the position stays at the record's start tick
                return RECORD_KEEP;
            }
            // the last update consumes the n-th tick: the position (start + n - 1) is the record's own tick
            Wr(m + 0x130, steps - 1);
            Wr(s_record.ticksAt - 4, s_record.start - (steps - 1));
            return RECORD_LAST;
        }
        RecordReset("the playback moved otherwise");
    }
    const DWORD cur = Rd(m + 0x12C), count = Rd(m + 0x128), consumed = Rd(m + 0x130);
    const DWORD curAt = RecordTicksAt(m, cur);
    if (!curAt || cur >= count) return RUN;
    // the record this update plays: the next one when the current is complete (its slowness then comes from
    // +0x10C, 0x7BDBF2)
    const bool leaves = consumed == Rd(curAt);
    const DWORD r = leaves ? cur + 1 : cur;
    const DWORD rConsumed = leaves ? 0 : consumed;
    const bool rSlow = (leaves ? Rd(m + 0x10C) : Rd(m + 0x108)) != 0;
    const DWORD rAt = r < count ? RecordTicksAt(m, r) : 0;
    if (r < count) *slowed = rSlow;
    if (!rSlow || !rAt || rConsumed != 0 || Rd(rAt) != 1 || steps < 2) return RUN;
    Wr(rAt, steps);
    s_record.on = true;
    s_record.race = race;
    s_record.mgr = m;
    s_record.ring = Rd(m + 0x11C);
    s_record.ticksAt = rAt;
    s_record.start = Rd(rAt - 4);
    s_record.index = r;
    s_record.left = steps;
    return RECORD_KEEP;
}

static DWORD __fastcall Hook_RunUpdate(void* self, void*, DWORD ticks)
{
    DWORD ctrl, race;
    if (self != kRunState) {
        static bool said;
        if (!said) Log("slow motion: the race update runs for another state object (%p), left to the game", self);
        said = true;
    }
    if (self == kRunState && FrameRate60() && PhotoHoldsWorld() && !Paused() && RaceObjects(&ctrl, &race) &&
        SinglePlayerOffline(race)) {
        StretchEnd();
        // the game clock goes at the photo mode's speed too (it adds whole ticks whatever the time scale)
        volatile float* clock = (volatile float*)(ctrl + kCtrlClock);
        const float clockBefore = *clock;
        const DWORD m = Rd(kRewindMgr);
        const bool hold = PhotoHold(m, race);  // a record of ours stays as it is
        if (hold) s_holds++;
        else RecordReset("the slow motion stopped");
        DWORD next = hold ? HeldUpdate(self, ticks, ctrl, race, m) : RunUpdate(self, ticks);
        if (!StillLive(ctrl, race) || !s_scaleKnown) return next;  // the race went inside the update
        const float added = *clock - clockBefore, speed = *kSlowSpeed;
        if (*kSlowOn == 1 && speed >= 0.0f && speed < 1.0f && added > 0.0f && added < 0.5f)
            *clock = clockBefore + added * speed;
        return next;
    }
    if (s_holds) {
        Log("slow motion: photo mode held a playback on its tick for %u updates", s_holds);
        s_holds = 0;
    }
    if (self != kRunState || !FrameRate60() || *kSlowOn || Paused() || (g_cfg.steamLan && OnlineSession()) ||
        !RaceObjects(&ctrl, &race) || !SinglePlayerOffline(race)) {
        RecordReset("the slow motion stopped");  // paused: the record as the game's own, played again after it
        StretchEnd();
        return RunUpdate(self, ticks);
    }
    bool playing = false, slowed = false;
    Action a = RUN;
    DWORD m = Rd(kRewindMgr);
    if (s_replayKnown && Readable(m, 0x134)) playing = Rd(m + 0x100) != 0;
    if (playing) {
        slowed = Rd(m + 0x108) != 0;
        a = PlanReplay(m, ctrl, race, &slowed);
    } else {
        RecordReset("the playback ended");
        slowed = CamerasAskOneTick(race);
        if (slowed && ScaleReady(ctrl)) a = SCALED;
    }
    if (!slowed) {
        StretchEnd();
        return RunUpdate(self, ticks);
    }
    StretchStep(playing, ctrl, race);
    if (a != RUN) {
        s_st.whole = false;  // the AI as usual in a scaled update (framerate.cpp)
        s_st.scaled++;
        return ScaledUpdate(self, ticks, ctrl, race, a);
    }
    // whole ticks: never two skipped in a row, and only while the state stays itself
    s_st.whole = true;
    if (!s_lastSkipped && s_lastNext == (DWORD)self) {
        s_lastSkipped = true;
        s_st.skipped++;
        return (DWORD)self;
    }
    return RunUpdate(self, ticks);
}

// photo mode: the tweakables to put back when it ends are the ones from before a scaled update
void SlowMotionTweakables(BYTE* on, float* speed)
{
    if (s_stepScale == 1.0f) return;
    *on = s_onBefore;
    *speed = s_speedBefore;
}

static void UnhookTimelines(int n)
{
    for (int j = 0; j < n; j++) {
        void* was;
        SwapSlotChecked(kTimelines[j].slot, kTimelineHooks[j], kTimelines[j].fn, &was);
        s_origTimeline[j] = NULL;
    }
}

static bool HookTimelines()
{
    for (const TimelineClass& c : kTimelines)
        if (*c.slot != c.fn || !BytesMatch(c.fn, c.sig)) return false;
    for (int k = 0; k < 4; k++) {
        if (!SwapSlotChecked(kTimelines[k].slot, kTimelines[k].fn, kTimelineHooks[k], (void**)&s_origTimeline[k])) {
            UnhookTimelines(k);  // put back the ones already taken
            return false;
        }
    }
    return true;
}

void InstallSlowMotionFix()
{
    if (!g_cfg.slowMotionFix) return;
    if (!FrameRate60()) {
        if (g_cfg.frameRate == 60) Log("slow motion: the 60 fps is not active, SlowMotionFix not used");
        else Log("slow motion: the game's own at 30 fps, SlowMotionFix not needed");
        return;
    }
    if (CurrentBuild() != BUILD_STEAM) {
        Log("slow motion: Steam build only (%s), left at double speed", BuildName());
        return;
    }
    // the main loop's update call, the race state's update, its call of the controller and the one-tick test
    if (*kRunUpdateSlot != kRunUpdate || !BytesMatch(kRunUpdate, "64A1000000006AFF6871FDB200") ||
        !BytesMatch((void*)0x00558996, "8B178B4214568BCFFFD0") || !BytesMatch((void*)0x004179B2, "8B4E10E8D6D50900") ||
        !BytesMatch((void*)0x004B4FE7,
                    "8B0D184ED6008B41088B7C244083C40483F803897C2418740983F802740432D2EB02B2018B46148B481439A99C00") ||
        !BytesMatch((void*)0x004B5015,
                    "0000752A84D275268B5030807A2C00751739A99C00000075158B88CC00000080B9A00200000074068BFD896C2418")) {
        Log("slow motion: race update not recognised, left at double speed");
        return;
    }
    if (!CodeKnown(kPauseCode, sizeof(kPauseCode) / sizeof(kPauseCode[0]))) {
        Log("slow motion: pause check not recognised, left at double speed");
        return;
    }
    int mode = g_cfg.slowMotionFix == 2 ? MODE_SKIP : MODE_SMOOTH;
    bool timelines = false;
    if (mode == MODE_SMOOTH) {
        timelines = CodeKnown(kScaleCode, sizeof(kScaleCode) / sizeof(kScaleCode[0])) && HookTimelines();
        if (!timelines) {
            Log("slow motion: time scale or timelines not recognised, SlowMotionFix=2 used instead");
            mode = MODE_SKIP;
        }
    }
    s_replayKnown = CodeKnown(kReplayCode, sizeof(kReplayCode) / sizeof(kReplayCode[0]));
    s_scaleKnown = CodeKnown(kScaleCode, sizeof(kScaleCode) / sizeof(kScaleCode[0]));
    s_mode = mode;
    if (!SwapSlotChecked(kRunUpdateSlot, kRunUpdate, (void*)Hook_RunUpdate, (void**)&s_origRunUpdate)) {
        if (timelines) UnhookTimelines(4);
        s_mode = MODE_OFF;
        Log("slow motion: race update slot cannot be written, left at double speed");
        return;
    }
    const char* replay = s_replayKnown ? (mode == MODE_SMOOTH ? "in steps too" : "too") : "not recognised, left to the game";
    if (mode == MODE_SMOOTH)
        Log("slow motion at %d fps: smooth, every update at %.2f of a tick; takedown replay %s", g_cfg.frameRate,
            SlowStepScale(), replay);
    else
        Log("slow motion at %d fps: 30 steps a second, as at 30 fps; takedown replay %s", g_cfg.frameRate, replay);
}
