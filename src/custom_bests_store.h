// Changed-rules personal bests: the companion file's format and the table of bests (custom_bests.cpp).
// Plain C++ without game or Windows calls, so the format can be checked on its own.
//
// File (little endian): a 96-byte header, then count records of 32 bytes.
//   header: "GLIMPSPB", u32 version (1), u32 header size (96), u32 record size (32), u32 count,
//           u32 CRC-32 (IEEE) of the header with this field zero followed by the records,
//           char owner[68] (the profile's file stem in hex, as the game names _<stem>.sav; NUL padded)
//   record: u8 kind, u8 flags (0), u16 rule, u32 centiseconds, char layout[24] (NUL padded)
// Race: rule = the laps the race ran (1-16), centiseconds = the race time.
// Deadline: rule = the DeadlineBonus seconds (0-300), centiseconds = the time used of the start time.
// Lower is better. Records are written sorted, so the same table always gives the same file.
// Every later version keeps the magic, the version at +8 and the CRC-32 at +24 over the whole file (that field
// zero), so a damaged file is told from a newer one before the version is trusted.
#pragma once
#include <stdint.h>
#include <string.h>
#include <algorithm>
#include <vector>

namespace custombests {

enum Kind : uint8_t { KIND_RACE = 1, KIND_DEADLINE = 2 };
enum Status { FILE_MISSING, FILE_LOADED, FILE_DAMAGED, FILE_NEWER, FILE_OTHER_PROFILE };

static const char kMagic[8] = { 'G', 'L', 'I', 'M', 'P', 'S', 'P', 'B' };
static const uint32_t kVersion = 1;
static const size_t kHeaderSize = 96, kRecordSize = 32, kOwnerSize = 68, kLayoutSize = 24;
static const size_t kMaxRecords = 8192;  // 12 layouts x (16 lap counts + 301 bonus values) = 3,804
static const uint32_t kMaxCentis = 100000000;  // the game's time base (its scores are 100000000 - time)

struct Best {
    uint8_t kind;
    uint16_t rule;
    uint32_t centis;
    char layout[kLayoutSize];  // NUL terminated
};

inline bool RuleValid(uint8_t kind, uint32_t rule)
{
    return (kind == KIND_RACE && rule >= 1 && rule <= 16) || (kind == KIND_DEADLINE && rule <= 300);
}

// letters, digits and '_', 1-23 characters
inline bool LayoutValid(const char* s, size_t cap)
{
    size_t n = 0;
    for (; n < cap && s[n]; n++) {
        const char c = s[n];
        if (!((c >= 'A' && c <= 'Z') || (c >= '0' && c <= '9') || c == '_')) return false;
    }
    return n > 0 && n < cap;
}

// lower-case hex digits, 2-64 of them, an even count
inline bool OwnerValid(const char* s)
{
    size_t n = 0;
    for (; n < kOwnerSize && s[n]; n++)
        if (!((s[n] >= '0' && s[n] <= '9') || (s[n] >= 'a' && s[n] <= 'f'))) return false;
    return n >= 2 && n <= 64 && !(n & 1);
}

inline uint32_t Crc32(uint32_t crc, const uint8_t* p, size_t n)
{
    crc = ~crc;
    while (n--) {
        crc ^= *p++;
        for (int k = 0; k < 8; k++) crc = (crc >> 1) ^ (0xEDB88320u & (0u - (crc & 1)));
    }
    return ~crc;
}

inline uint32_t Get32(const uint8_t* p) { return p[0] | p[1] << 8 | p[2] << 16 | (uint32_t)p[3] << 24; }
inline void Put32(uint8_t* p, uint32_t v)
{
    p[0] = (uint8_t)v;
    p[1] = (uint8_t)(v >> 8);
    p[2] = (uint8_t)(v >> 16);
    p[3] = (uint8_t)(v >> 24);
}

inline int Compare(const Best& a, uint8_t kind, uint16_t rule, const char* layout)
{
    if (a.kind != kind) return a.kind < kind ? -1 : 1;
    const int c = strcmp(a.layout, layout);
    if (c) return c < 0 ? -1 : 1;
    return a.rule == rule ? 0 : a.rule < rule ? -1 : 1;
}

struct Table {
    std::vector<Best> bests;  // sorted by kind, layout, rule; one per key

    void Clear() { bests.clear(); }

    // the best time for this key, 0 = none
    uint32_t Find(uint8_t kind, uint16_t rule, const char* layout) const
    {
        for (const Best& b : bests)
            if (!Compare(b, kind, rule, layout)) return b.centis;
        return 0;
    }

    // keeps centis when it beats the stored time (or none is stored); true when it was kept
    bool Offer(uint8_t kind, uint16_t rule, const char* layout, uint32_t centis)
    {
        if (!RuleValid(kind, rule) || !LayoutValid(layout, kLayoutSize) || !centis || centis >= kMaxCentis) return false;
        size_t i = 0;
        while (i < bests.size() && Compare(bests[i], kind, rule, layout) < 0) i++;
        if (i < bests.size() && !Compare(bests[i], kind, rule, layout)) {
            if (centis >= bests[i].centis) return false;
            bests[i].centis = centis;
            return true;
        }
        if (bests.size() >= kMaxRecords) return false;
        Best b = {};
        b.kind = kind;
        b.rule = rule;
        b.centis = centis;
        strncpy(b.layout, layout, kLayoutSize - 1);
        bests.insert(bests.begin() + i, b);
        return true;
    }
};

// the file for owner (OwnerValid)
inline std::vector<uint8_t> Encode(const Table& t, const char* owner)
{
    std::vector<uint8_t> out(kHeaderSize + t.bests.size() * kRecordSize, 0);
    uint8_t* h = out.data();
    memcpy(h, kMagic, 8);
    Put32(h + 8, kVersion);
    Put32(h + 12, (uint32_t)kHeaderSize);
    Put32(h + 16, (uint32_t)kRecordSize);
    Put32(h + 20, (uint32_t)t.bests.size());
    strncpy((char*)h + 28, owner, kOwnerSize - 1);
    for (size_t i = 0; i < t.bests.size(); i++) {
        uint8_t* r = h + kHeaderSize + i * kRecordSize;
        const Best& b = t.bests[i];
        r[0] = b.kind;
        r[2] = (uint8_t)b.rule;
        r[3] = (uint8_t)(b.rule >> 8);
        Put32(r + 4, b.centis);
        strncpy((char*)r + 8, b.layout, kLayoutSize - 1);
    }
    Put32(h + 24, Crc32(0, out.data(), out.size()));
    return out;
}

// t gets the file's bests only with FILE_LOADED; any other status leaves it empty
inline Status Decode(const uint8_t* p, size_t n, const char* owner, Table& t)
{
    t.Clear();
    if (!p || !n) return FILE_MISSING;
    if (n < kHeaderSize || memcmp(p, kMagic, 8)) return FILE_DAMAGED;
    uint8_t head[kHeaderSize];
    memcpy(head, p, kHeaderSize);
    Put32(head + 24, 0);
    const uint32_t crc = Crc32(Crc32(0, head, kHeaderSize), p + kHeaderSize, n - kHeaderSize);
    if (crc != Get32(p + 24)) return FILE_DAMAGED;
    const uint32_t version = Get32(p + 8);
    if (version > kVersion) return FILE_NEWER;
    const uint32_t count = Get32(p + 20);
    if (version != kVersion || Get32(p + 12) != kHeaderSize || Get32(p + 16) != kRecordSize || count > kMaxRecords ||
        n != kHeaderSize + (size_t)count * kRecordSize)
        return FILE_DAMAGED;
    char fileOwner[kOwnerSize];
    memcpy(fileOwner, p + 28, kOwnerSize);
    if (fileOwner[kOwnerSize - 1] || !OwnerValid(fileOwner)) return FILE_DAMAGED;
    if (strcmp(fileOwner, owner)) return FILE_OTHER_PROFILE;
    Table read;
    for (uint32_t i = 0; i < count; i++) {
        const uint8_t* r = p + kHeaderSize + (size_t)i * kRecordSize;
        Best b = {};
        b.kind = r[0];
        b.rule = (uint16_t)(r[2] | r[3] << 8);
        b.centis = Get32(r + 4);
        memcpy(b.layout, r + 8, kLayoutSize);
        if (r[1] || !RuleValid(b.kind, b.rule) || !LayoutValid(b.layout, kLayoutSize) || !b.centis || b.centis >= kMaxCentis)
            return FILE_DAMAGED;
        for (size_t k = strlen(b.layout); k < kLayoutSize; k++)
            if (b.layout[k]) return FILE_DAMAGED;  // NUL padded, as written
        // written sorted with one record per key: anything else was not written by this format
        if (!read.bests.empty() && Compare(read.bests.back(), b.kind, b.rule, b.layout) >= 0) return FILE_DAMAGED;
        read.bests.push_back(b);
    }
    t.bests.swap(read.bests);
    return FILE_LOADED;
}

}  // namespace custombests
