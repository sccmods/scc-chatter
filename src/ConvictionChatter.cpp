// ConvictionChatter - Ultimate ASI Loader plugin for Splinter Cell: Conviction (PC, Conviction_game.exe retail 1.04
// and the Ubisoft Connect 2015 build; other builds: nothing is patched).
//
// Stops guards in Deniable Ops from opening with the same conversation every time ("Popov was a rat, and
// rats have no friends...") and gives their conversation points the level's other ambient conversations.
//
// Why vanilla repeats itself (see notes\conversations.md for the full write-up):
//   * Conversations only play from conversation points (EAIConversationPoint, EAIPatrolConversationPoint,
//     AEMovingPoint). Each point has a list of conversation names (m_SpecificConversations, +0x4D4) that it
//     steps through round-robin (+0x54C), starting at index 0, and only shuffles it if m_eForcedConvOrder
//     (+0x4F0) is ecoRandom. Every point on the four Russian maps is ecoSequential, and their lists all start
//     with the same entry (C01: CoffeeTalk_B on ~16 points), so the first conversation you hear from any
//     pair of guards is always that one. Many points also stop after one pass (m_eAutoConvDisableType = 2).
//   * Each level's conversation table (LevelInfo.m_Conversations) has far more recorded ambient
//     conversations than the Deniable Ops points list: 163 two-man conversations across the 8 maps are
//     never played in Deniable Ops at all.
//
// What this plugin does (ConvictionChatter.ini):
//   1. Point init (0x6B2A48, vtable +0x4DC of all three point classes, before vanilla runs):
//      AddConversations: adds the level's ambient conversations (first line's sound name contains one of
//        AmbientTags, no female parts, same number of men as the point's own list, same speaker voice
//        family as the point's own lines, not in Exclude) to the point's list.
//      FillEmptyPoints: does the same for points with an empty list (vanilla falls back to a generic query).
//      Shuffle: sets m_eForcedConvOrder = ecoRandom, so vanilla shuffles the list now and on every wrap.
//   2. Picker (call at 0x6B2E3E to 0x6B2C28): AvoidRecentSeconds - if the conversation the point is about
//      to play was played anywhere on the level within that many seconds, swaps it in the point's list
//      with a later one that was not (vanilla keeps a level-wide last-played time per conversation).
// Everything uses game state only (the shuffle uses the game's RNG, which is synced in co-op), so it stays
// in step between co-op peers - but BOTH players need the plugin (Conviction.Sync gives the guest the
// host's settings). The per-level cache is rebuilt whenever the level's time starts over (new map or
// a replay of the same one), seen from the engine tick (UGameEngine vtable +0x5C, chained), so a map
// replayed at the same addresses doesn't keep the last play's voice families or filled points.
// Every address is checked against its expected bytes first; a mismatch disables only what needs it.
// Addresses in comments are retail 1.04 ones.

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <stdarg.h>
#include <share.h>
#define SCC_LOG_LOCK  // Log() serialises on g_logLock
#include "scc.h"

using scc::g_log;
using scc::g_logLock;
using scc::OpenLog;
using scc::Log;
using scc::Trim;
using scc::CheckBytes;
using scc::WriteCode;
using scc::IsGameProcess;
using scc::PatchSlot;

namespace {

// ---------------------------------------------------------------------------------------------
// Game addresses (Conviction_game.exe, image base 0x400000, no ASLR): scc::VA(retail 1.04, Ubisoft Connect).
// 0 on any other build (Install() then patches nothing).
// ---------------------------------------------------------------------------------------------
const DWORD FN_PointInit = scc::VA(0x006B2A48, 0x006B2CEC);   // void __thiscall(point): timers, slot setup, shuffle if ecoRandom
const DWORD FN_Pick = scc::VA(0x006B2C28, 0x006B2ECC);        // int __thiscall(point): picks + starts the next conversation
const DWORD SITE_PickCall = scc::VA(0x006B2E3E, 0x006B30E2);  // call FN_Pick (only caller)
const DWORD FN_AddConv = scc::VA(0x006B1FB9, 0x006B225D);     // int __thiscall(point, FName*): AddUnique to m_SpecificConversations
const DWORD FN_NameStr = scc::VA(0x0045BBCC, 0x0045C373);     // const char* __thiscall(nameTable, int index)
const DWORD VA_NameTable = scc::VA(0x014180B0, 0x01419170);   // ecx for FN_NameStr
const DWORD FN_MovingInit = scc::VA(0x006B437F, 0x006B481F);  // AEMovingPoint vtable +0x4DC, calls FN_PointInit
const DWORD FN_GetLevelInfo = scc::VA(0x00592735, 0x00592CA9);  // ALevelInfo* __cdecl()
const DWORD VT_GameEngine = scc::VA(0x010B7FEC, 0x010B8044);
constexpr DWORD SLOT_Tick = 0x5C;             // void __thiscall(engine, float dt), ret 4
const DWORD FN_Tick = scc::VA(0x0079F0D9, 0x0079F601);

const DWORD VT_ConvPoint = scc::VA(0x0104F10C, 0x0104F174);
const DWORD VT_PatrolConvPoint = scc::VA(0x0104F5FC, 0x0104F664);
const DWORD VT_MovingPoint = scc::VA(0x0104FAF4, 0x0104FB5C);

// Field offsets
constexpr DWORD OBJ_Name = 0x20;          // FName {index:19 | number:13}
constexpr DWORD ACT_Level = 0x130;        // ALevelInfo*
constexpr DWORD PT_List = 0x4D4;          // TArray<FName> m_SpecificConversations {data, num, max}
constexpr DWORD PT_ListNum = 0x4D8;
constexpr DWORD PT_Order = 0x4F0;         // byte m_eForcedConvOrder (0 sequential, 1 random)
constexpr DWORD PT_AutoDisable = 0x4F1;   // byte m_eAutoConvDisableType
constexpr DWORD PT_Males = 0x524;         // available male slots
constexpr DWORD PT_Females = 0x538;       // available female slots
constexpr DWORD PT_Index = 0x54C;         // round-robin index
constexpr DWORD LI_Convs = 0x1310;        // TArray<sConversation> m_Conversations (0x20 each)
constexpr DWORD LI_ConvsNum = 0x1314;
constexpr DWORD LI_Time = 0x688;          // float TimeSeconds
constexpr DWORD LI_GameInfo = 0x7FC;
constexpr DWORD GI_Mode = 0x3FC;
constexpr DWORD CV_Size = 0x20;
constexpr DWORD CV_Quotes = 0x04;         // TArray<sQuote> (0x10 each, USound* at +0)
constexpr DWORD CV_QuotesNum = 0x08;
constexpr DWORD CV_Females = 0x14;
constexpr DWORD CV_LastUsed = 0x18;       // float, LevelInfo time it last started (0 = never)
constexpr DWORD CV_Males = 0x1C;
constexpr DWORD QT_Size = 0x10;

struct Sig {
    DWORD va;
    const char* hex;
    const char* what;
    const char* ubiHex;  // the Ubisoft Connect bytes where they differ (an embedded address); null = same as hex
};

const char* SigHex(const Sig& s) {
    return (s.ubiHex && scc::GameBuild() == scc::BUILD_UBI2015) ? s.ubiHex : s.hex;
}

const Sig kCoreSigs[] = {
    {FN_NameStr, "55 8B EC 56 8B F1 EB 08 6A 00 FF 15 2C 93 F2 00", "FName -> string"},
    {scc::VA(0x006B2914, 0x006B2BB8), "8B 0D B0 80 41 01", "name table pointer", "8B 0D 70 91 41 01"},
    {scc::VA(0x0045BBE7, 0x0045C38E), "A1 7C 80 41 01", "GNames", "A1 3C 91 41 01"},
};
const Sig kInitSigs[] = {
    {FN_PointInit, "55 8B EC 51 56 8B F1 F3 0F 10 86 EC 04 00 00", "conversation point init"},
    {scc::VA(0x006B2ADF, 0x006B2D83), "80 BE F0 04 00 00 01 5F 75 07 8B CE E8", "init shuffles if point+0x4F0 == 1"},
    {FN_AddConv, "8B 91 D8 04 00 00 53 8B 5C 24 08 56 57 33 FF 85", "AddConversationUnique"},
    {scc::VA(0x006B438A, 0x006B482A), "E8 B9 E6 FF FF", "AEMovingPoint init calls point init", "E8 BD E4 FF FF"},
};
const Sig kTickSigs[] = {
    {FN_Tick, "55 8D 6C 24 8C 81 EC 0C 01 00 00 53 56 57 33 FF", "UGameEngine::Tick"},
    {FN_GetLevelInfo, "E8 29 05 20 00 85 C0 74 0C 8B 10 8B C8 FF 92 04 01 00 00", "GetLevelInfo",
     "E8 1E 02 20 00 85 C0 74 0C 8B 10 8B C8 FF 92 04 01 00 00"},
};
const Sig kPickSigs[] = {
    {FN_Pick, "55 8B EC 83 EC 28 56 8B F1 8B 86 D8 04 00 00", "conversation picker"},
    {SITE_PickCall, "E8 E5 FD FF FF 85 C0", "picker call"},
    {scc::VA(0x006B2C52, 0x006B2EF6), "8B 8E 24 05 00 00", "point+0x524 male slots"},
    {scc::VA(0x006B2C5B, 0x006B2EFF), "8B 8E 38 05 00 00", "point+0x538 female slots"},
    {scc::VA(0x006B2C62, 0x006B2F06), "8B 9E 30 01 00 00", "point+0x130 level"},
    {scc::VA(0x006B2C7E, 0x006B2F22), "8B 8B 14 13 00 00", "level+0x1314 conversation count"},
    {scc::VA(0x006B2C8D, 0x006B2F31), "8B 86 D4 04 00 00", "point+0x4D4 list"},
    {scc::VA(0x006B2C96, 0x006B2F3A), "8B BB 10 13 00 00", "level+0x1310 conversations"},
    {scc::VA(0x006B2CEB, 0x006B2F8F), "8D 86 4C 05 00 00", "point+0x54C round-robin index"},
    {scc::VA(0x006B2D0C, 0x006B2FB0), "80 BE F0 04 00 00 01", "picker shuffles on wrap"},
    {scc::VA(0x006B2D78, 0x006B301C), "D9 80 88 06 00 00 D9 59 18", "conversation+0x18 = level time"},
};

// scc::InstallLevelGen() only knows the retail site. The same shared hook on the Ubisoft Connect exe:
// LoadMap's call 0x7A1D92 -> 0x7955A6 (retail 0x7A186A -> 0x795364). Belongs in scc.h.
bool InstallLevelGen() {
    if (scc::GameBuild() != scc::BUILD_UBI2015) return scc::InstallLevelGen();
    scc::LevelShared* s = scc::LevelBlock();
    if (!s) return false;
    if (s->hooked) return true;
    scc::PatchLock lock;
    if (s->hooked) return true;
    int r = scc::ChainCall5(0x007A1D92, 0x007955A6, reinterpret_cast<void*>(&scc::LevelLoadStub), &scc::g_levelNext);
    if (r > 0) s->hooked = 1;
    return r > 0;
}

const char* ModeName(int m) {
    switch (m) {
    case 1: return "Hunter";
    case 2: return "Story";
    case 3: return "LastStand";
    case 4: return "FaceOff";
    case 5: return "Infiltration";
    }
    return "?";
}

// ---------------------------------------------------------------------------------------------
// Config / log
// ---------------------------------------------------------------------------------------------
constexpr int kMaxTags = 8;
constexpr int kMaxExcl = 128;

struct Config {
    bool enabled = true;
    unsigned modes = (1u << 1) | (1u << 3) | (1u << 4) | (1u << 5);
    bool shuffle = true;
    bool add = true;
    bool fillEmpty = true;
    int fillMales = 2;
    bool matchVoices = true;
    bool sameMales = true;
    int maxPerPoint = 0;
    float avoidRecent = 180.0f;
    bool log = false;
    bool logLists = false;
    char tags[kMaxTags][24];
    int nTags = 0;
    char excl[kMaxExcl][64];
    int nExcl = 0;
};
Config g_cfg;
char g_dir[MAX_PATH];
char g_ini[MAX_PATH];

bool ReadStr(const char* sec, const char* key, char* out, DWORD n) {
    GetPrivateProfileStringA(sec, key, "", out, n, g_ini);
    char* c = strstr(out, " ;");
    if (c) *c = 0;
    Trim(out);
    return out[0] != 0;
}

char* NextToken(char** cur) {
    char* s = *cur;
    if (!s) return nullptr;
    while (*s == ' ' || *s == '\t' || *s == ',') ++s;
    if (!*s) { *cur = s; return nullptr; }
    char* e = s;
    while (*e && *e != ',') ++e;
    if (*e) *e++ = 0;
    *cur = e;
    Trim(s);
    return s;
}

void LoadConfig() {
    snprintf(g_ini, sizeof(g_ini), "%s\\ConvictionChatter.ini", g_dir);
    const char* S = "General";
    g_cfg.enabled = GetPrivateProfileIntA(S, "Enabled", 1, g_ini) != 0;
    g_cfg.shuffle = GetPrivateProfileIntA(S, "Shuffle", 1, g_ini) != 0;
    g_cfg.add = GetPrivateProfileIntA(S, "AddConversations", 1, g_ini) != 0;
    g_cfg.fillEmpty = GetPrivateProfileIntA(S, "FillEmptyPoints", 1, g_ini) != 0;
    g_cfg.fillMales = (int)GetPrivateProfileIntA(S, "FillEmptyMen", 2, g_ini);
    g_cfg.matchVoices = GetPrivateProfileIntA(S, "MatchVoices", 1, g_ini) != 0;
    g_cfg.sameMales = GetPrivateProfileIntA(S, "SameNumberOfMen", 1, g_ini) != 0;
    g_cfg.maxPerPoint = (int)GetPrivateProfileIntA(S, "MaxAddedPerPoint", 0, g_ini);
    g_cfg.avoidRecent = (float)GetPrivateProfileIntA(S, "AvoidRecentSeconds", 180, g_ini);
    g_cfg.log = GetPrivateProfileIntA(S, "Log", 0, g_ini) != 0;
    g_cfg.logLists = GetPrivateProfileIntA(S, "LogLists", 0, g_ini) != 0;

    char buf[4096];
    g_cfg.modes = Config().modes;  // a reload must not keep the previous value when the key is gone
    if (ReadStr(S, "Modes", buf, sizeof(buf))) {
        g_cfg.modes = 0;
        char* cur = buf;
        for (char* t; (t = NextToken(&cur)) != nullptr;) {
            if (!_stricmp(t, "All")) g_cfg.modes |= 0x3E;
            for (int m = 1; m <= 5; ++m)
                if (!_stricmp(t, ModeName(m))) g_cfg.modes |= 1u << m;
            if (!_stricmp(t, "DeniableOps")) g_cfg.modes |= (1u << 1) | (1u << 3) | (1u << 4) | (1u << 5);
        }
    }
    g_cfg.nTags = 0;
    if (!ReadStr(S, "AmbientTags", buf, sizeof(buf))) strcpy_s(buf, "_EVEN, _GEN_CONVO");
    {
        char* cur = buf;
        for (char* t; (t = NextToken(&cur)) != nullptr && g_cfg.nTags < kMaxTags;)
            strncpy_s(g_cfg.tags[g_cfg.nTags++], t, _TRUNCATE);
    }
    g_cfg.nExcl = 0;
    if (ReadStr(S, "Exclude", buf, sizeof(buf))) {
        char* cur = buf;
        for (char* t; (t = NextToken(&cur)) != nullptr && g_cfg.nExcl < kMaxExcl;)
            strncpy_s(g_cfg.excl[g_cfg.nExcl++], t, _TRUNCATE);
    }
}

bool CheckAll(const Sig* s, size_t n, const char* feature) {
    bool ok = true;
    for (size_t i = 0; i < n; ++i) {
        if (!CheckBytes(s[i].va, SigHex(s[i]))) {
            Log("Signature mismatch at %08lX (%s): %s disabled", s[i].va, s[i].what, feature);
            ok = false;
        }
    }
    return ok;
}

// ---------------------------------------------------------------------------------------------
// Small helpers
// ---------------------------------------------------------------------------------------------
inline int& I32(BYTE* p, DWORD off) { return *reinterpret_cast<int*>(p + off); }
inline DWORD& U32(BYTE* p, DWORD off) { return *reinterpret_cast<DWORD*>(p + off); }
inline float& F32(BYTE* p, DWORD off) { return *reinterpret_cast<float*>(p + off); }
inline BYTE*& PTR(BYTE* p, DWORD off) { return *reinterpret_cast<BYTE**>(p + off); }

bool WriteRel(DWORD at, BYTE op, const void* to, size_t len) {
    BYTE b[16];
    if (len < 5 || len > sizeof(b)) return false;
    b[0] = op;
    *reinterpret_cast<DWORD*>(b + 1) = reinterpret_cast<DWORD>(to) - (at + 5);
    for (size_t i = 5; i < len; ++i) b[i] = 0x90;
    return WriteCode(at, b, len);
}

void* MakeTrampoline(DWORD target, size_t n) {
    auto t = static_cast<BYTE*>(VirtualAlloc(nullptr, 32, MEM_COMMIT | MEM_RESERVE, PAGE_EXECUTE_READWRITE));
    if (!t) return nullptr;
    memcpy(t, reinterpret_cast<void*>(target), n);
    t[n] = 0xE9;
    *reinterpret_cast<DWORD*>(t + n + 1) = (target + n) - reinterpret_cast<DWORD>(t + n + 5);
    FlushInstructionCache(GetCurrentProcess(), t, 32);
    return t;
}

bool HookEntry(DWORD target, size_t n, void* repl, void** orig) {
    void* t = MakeTrampoline(target, n);
    if (!t) return false;
    *orig = t;
    return WriteRel(target, 0xE9, repl, n);
}

bool VtHolds(DWORD vt, DWORD slot, DWORD fn) { return *reinterpret_cast<DWORD*>(vt + slot) == fn; }

// FName -> "Name" / "Name_N" (into a caller buffer). Uses the game's own lookup (pages the name in).
using NameStrFn = const char*(__fastcall*)(void* table, void* edx, int index);
const char* NameOf(DWORD fname, char* out, size_t n) {
    out[0] = 0;
    __try {
        const char* s = reinterpret_cast<NameStrFn>(FN_NameStr)(*reinterpret_cast<void**>(VA_NameTable), nullptr,
                                                               (int)(fname & 0x7FFFF));
        DWORD num = fname >> 19;
        if (num) snprintf(out, n, "%s_%lu", s ? s : "?", num - 1);
        else strncpy_s(out, n, s ? s : "?", _TRUNCATE);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        strncpy_s(out, n, "?", _TRUNCATE);
    }
    return out;
}

bool WildMatchI(const char* pat, const char* s) {
    size_t n = strlen(pat);
    if (n && pat[n - 1] == '*') return _strnicmp(pat, s, n - 1) == 0;
    return _stricmp(pat, s) == 0;
}

bool Excluded(const char* name) {
    for (int i = 0; i < g_cfg.nExcl; ++i)
        if (WildMatchI(g_cfg.excl[i], name)) return true;
    return false;
}

bool ContainsI(const char* s, const char* sub) {
    size_t n = strlen(sub);
    if (!n) return false;
    for (; *s; ++s)
        if (!_strnicmp(s, sub, n)) return true;
    return false;
}

int CurrentMode(BYTE* li) {
    __try {
        BYTE* gi = PTR(li, LI_GameInfo);
        return gi ? I32(gi, GI_Mode) : 0;
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        return 0;
    }
}

bool ModeOn(BYTE* li) {
    int m = li ? CurrentMode(li) : 0;
    return m >= 1 && m <= 5 && (g_cfg.modes & (1u << m));
}

// ---------------------------------------------------------------------------------------------
// Conversation info: tag + speaker voice families, from the quotes' sound object names
//   "Play_VO_C01_BANYA_SE054_EVEN02_01MAF1_RGE" -> ambient (_EVEN), speaker MAF1 -> family "MAF"
// ---------------------------------------------------------------------------------------------
constexpr int kMaxFam = 6;
struct Families {
    char f[kMaxFam][8];
    int n = 0;
    void Add(const char* s) {
        for (int i = 0; i < n; ++i)
            if (!strcmp(f[i], s)) return;
        if (n < kMaxFam) strncpy_s(f[n++], s, _TRUNCATE);
    }
    bool Has(const char* s) const {
        for (int i = 0; i < n; ++i)
            if (!strcmp(f[i], s)) return true;
        return false;
    }
    bool SubsetOf(const Families& o) const {
        for (int i = 0; i < n; ++i)
            if (!o.Has(f[i])) return false;
        return true;
    }
    void Merge(const Families& o) {
        for (int i = 0; i < o.n; ++i) Add(o.f[i]);
    }
};

// Speaker family from one sound name: first "_DDLETTERS..." token.
bool SpeakerFamily(const char* s, char* out, size_t n) {
    for (const char* p = s; *p; ++p) {
        if (*p != '_' || !(p[1] >= '0' && p[1] <= '9') || !(p[2] >= '0' && p[2] <= '9')) continue;
        const char* q = p + 3;
        size_t k = 0;
        while (q[k] >= 'A' && q[k] <= 'Z' && k + 1 < n) {
            out[k] = q[k];
            ++k;
        }
        if (k >= 2) {
            out[k] = 0;
            return true;
        }
    }
    return false;
}

struct ConvInfo {
    bool ambient = false;
    Families fam;
};

void Inspect(BYTE* cv, ConvInfo& ci) {
    ci = ConvInfo();
    int nq = I32(cv, CV_QuotesNum);
    BYTE* q = PTR(cv, CV_Quotes);
    if (nq <= 0 || !q) return;
    char nm[160], fam[8];
    for (int i = 0; i < nq && i < 64; ++i) {
        BYTE* snd = PTR(q + i * QT_Size, 0);
        if (!snd) continue;
        NameOf(U32(snd, OBJ_Name), nm, sizeof(nm));
        if (i == 0)
            for (int t = 0; t < g_cfg.nTags; ++t)
                if (ContainsI(nm, g_cfg.tags[t])) ci.ambient = true;
        if (SpeakerFamily(nm, fam, sizeof(fam))) ci.fam.Add(fam);
    }
    if (!PTR(q, 0)) ci.ambient = false;  // first line has no sound
}

BYTE* FindConv(BYTE* li, DWORD name) {
    BYTE* cv = PTR(li, LI_Convs);
    int n = I32(li, LI_ConvsNum);
    for (int i = 0; i < n; ++i)
        if (U32(cv + i * CV_Size, 0) == name) return cv + i * CV_Size;
    return nullptr;
}

// Level cache: which conversations are eligible for adding, and the voice families of all points.
constexpr int kMaxConvs = 1024;
struct LevelCache {
    BYTE* li = nullptr;
    BYTE* data = nullptr;
    int num = 0;
    int nInfo = 0;
    ConvInfo info[kMaxConvs];
    bool eligible[kMaxConvs];
    Families allFam;  // families of every point's own list on this level (for empty points)
    int points = 0, added = 0, filled = 0;
    BYTE* filledPts[256];  // points whose list was empty before we filled it
    int nFilled = 0;
    bool stale = false;  // settings reloaded: rebuild the eligibility table at the next point init
    float maxTime = 0.0f;  // highest level time seen on this level (engine tick and point inits)
    DWORD gen = 0;               // scc::LevelGen() when built (point inits of one map load share it)
    bool initThisTick = false;   // a point init ran since the last engine tick
};
LevelCache g_lc;
bool g_tickOk = false;  // the engine tick hook runs, so maxTime follows the level's time

// The cache is keyed by heap addresses: a new map's LevelInfo and points can sit where the old ones were.
// Called from the engine tick when the map load counter moved: unless the new map's point inits ran
// meanwhile, it belongs to an older map (whose points NeedsFallback must not match).
void ForgetLevel() {
    if (g_lc.li) Log("New map: level %p cache dropped (%d filled points)", g_lc.li, g_lc.nFilled);
    g_lc.li = nullptr;
    g_lc.data = nullptr;
    g_lc.num = 0;
    g_lc.nInfo = 0;
    g_lc.nFilled = 0;
    g_lc.points = g_lc.added = g_lc.filled = 0;
    g_lc.allFam = Families();
    g_lc.maxTime = 0.0f;
}

void PrepareLevel(BYTE* li) {
    BYTE* data = PTR(li, LI_Convs);
    int num = I32(li, LI_ConvsNum);
    float now = F32(li, LI_Time);
    DWORD gen = scc::LevelGen();
    // Level time going back means the map was loaded again (the same map can come back at the same
    // addresses): what was learned from the last play's points no longer applies.
    bool restarted = g_lc.li == li && (now < g_lc.maxTime || gen != g_lc.gen);
    bool sameLevel = g_lc.li == li && g_lc.data == data && g_lc.num == num && !restarted;
    if (restarted || g_lc.li != li) g_lc.maxTime = now;
    else if (now > g_lc.maxTime) g_lc.maxTime = now;
    if (sameLevel && !g_lc.stale) return;
    g_lc.stale = false;
    g_lc.gen = gen;
    g_lc.li = li;
    g_lc.data = data;
    g_lc.num = num;
    g_lc.nInfo = num < kMaxConvs ? num : kMaxConvs;
    if (!sameLevel) {
        // A reload on the same level only rebuilds the eligibility table: the points filled so far
        // keep their empty-list fallback (NeedsFallback) and their voice families.
        g_lc.allFam = Families();
        g_lc.points = g_lc.added = g_lc.filled = g_lc.nFilled = 0;
    }
    int nAmb = 0, nElig = 0;
    char nm[96];
    for (int i = 0; i < g_lc.nInfo; ++i) {
        BYTE* cv = data + i * CV_Size;
        Inspect(cv, g_lc.info[i]);
        bool ok = g_lc.info[i].ambient && I32(cv, CV_Females) == 0 && I32(cv, CV_Males) > 0;
        nAmb += g_lc.info[i].ambient;
        if (ok && g_cfg.nExcl && Excluded(NameOf(U32(cv, 0), nm, sizeof(nm)))) ok = false;
        g_lc.eligible[i] = ok;
        nElig += ok;
    }
    Log("Level %p: mode %s, %d conversations, %d ambient, %d eligible to add%s", li, ModeName(CurrentMode(li)), num,
        nAmb, nElig, restarted ? " (level time started over: new play)" : "");
    if (g_cfg.logLists)
        for (int i = 0; i < g_lc.nInfo; ++i) {
            BYTE* cv = data + i * CV_Size;
            char fams[64] = "";
            for (int f = 0; f < g_lc.info[i].fam.n; ++f) {
                strcat_s(fams, f ? "," : "");
                strcat_s(fams, g_lc.info[i].fam.f[f]);
            }
            Log("  conv %-40s men=%d women=%d lines=%d voices=%s %s", NameOf(U32(cv, 0), nm, sizeof(nm)), I32(cv, CV_Males),
                I32(cv, CV_Females), I32(cv, CV_QuotesNum), fams,
                g_lc.eligible[i] ? "eligible" : (g_lc.info[i].ambient ? "ambient (excluded/needs women)" : "-"));
        }
}

// ---------------------------------------------------------------------------------------------
// 1. Point init
// ---------------------------------------------------------------------------------------------
using AddConvFn = int(__fastcall*)(BYTE* pt, void* edx, DWORD* name);

void LogList(BYTE* pt, const char* what) {
    char line[1024] = "", nm[96];
    int n = I32(pt, PT_ListNum);
    DWORD* list = reinterpret_cast<DWORD*>(PTR(pt, PT_List));
    for (int i = 0; i < n && list; ++i) {
        if (strlen(line) > sizeof(line) - 100) {
            strcat_s(line, " ...");
            break;
        }
        if (i) strcat_s(line, ", ");
        strcat_s(line, NameOf(list[i], nm, sizeof(nm)));
    }
    Log("    %s (%d): %s", what, n, line);
}

void OnPointInit(BYTE* pt) {
    if (!g_cfg.enabled) return;  // only after a reload: hooks are installed only when enabled at startup
    BYTE* li = PTR(pt, ACT_Level);
    if (!li || !ModeOn(li)) return;
    PrepareLevel(li);
    g_lc.initThisTick = true;
    ++g_lc.points;
    char ptName[96];
    NameOf(U32(pt, OBJ_Name), ptName, sizeof(ptName));

    int n0 = I32(pt, PT_ListNum);
    DWORD* list = reinterpret_cast<DWORD*>(PTR(pt, PT_List));
    // The point's own needs: number of men and speaker voice families of its list.
    int men = 0;
    Families fam;
    for (int i = 0; i < n0 && list; ++i) {
        BYTE* cv = FindConv(li, list[i]);
        if (!cv) continue;
        if (I32(cv, CV_Males) > men) men = I32(cv, CV_Males);
        int idx = (int)((cv - g_lc.data) / CV_Size);
        if (idx < g_lc.nInfo) fam.Merge(g_lc.info[idx].fam);
    }
    g_lc.allFam.Merge(fam);
    bool empty = n0 == 0;
    if (empty) {
        men = g_cfg.fillMales;
        fam = g_lc.allFam;  // voices the level's other points use (points init in level order)
    }

    int added = 0;
    if (g_cfg.add && (!empty || g_cfg.fillEmpty) && men > 0) {
        for (int i = 0; i < g_lc.nInfo; ++i) {
            if (!g_lc.eligible[i]) continue;
            if (g_cfg.maxPerPoint > 0 && added >= g_cfg.maxPerPoint) break;
            BYTE* cv = g_lc.data + i * CV_Size;
            int m = I32(cv, CV_Males);
            if (g_cfg.sameMales ? m != men : m > men) continue;
            if (g_cfg.matchVoices && fam.n && !g_lc.info[i].fam.SubsetOf(fam)) continue;
            DWORD name = U32(cv, 0);
            added += reinterpret_cast<AddConvFn>(FN_AddConv)(pt, nullptr, &name) != 0;
        }
    }
    g_lc.added += added;
    if (empty && added) {
        ++g_lc.filled;
        if (g_lc.nFilled < (int)_countof(g_lc.filledPts)) g_lc.filledPts[g_lc.nFilled++] = pt;
    }
    BYTE oldOrder = pt[PT_Order];
    if (g_cfg.shuffle && I32(pt, PT_ListNum) > 1) pt[PT_Order] = 1;
    Log("Point %s (%p): %d conversations + %d added, %d men, order %d->%d, auto-disable %d", ptName, pt, n0, added, men,
        oldOrder, pt[PT_Order], pt[PT_AutoDisable]);
    if (g_cfg.logLists) LogList(pt, "list");
}

using PointInitFn = void(__fastcall*)(BYTE* pt, void* edx);
PointInitFn g_origInit;

void __fastcall Hook_PointInit(BYTE* pt, void* edx) {
    __try {
        OnPointInit(pt);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("Point %p: init override faulted, left vanilla", pt);
    }
    g_origInit(pt, edx);
}

// ---------------------------------------------------------------------------------------------
// 2. Picker: avoid conversations played recently anywhere on the level
// ---------------------------------------------------------------------------------------------
constexpr int kMaxCand = 512;

void AvoidRecent(BYTE* pt) {
    BYTE* li = PTR(pt, ACT_Level);
    if (!li || !ModeOn(li)) return;
    int n = I32(pt, PT_ListNum);
    DWORD* list = reinterpret_cast<DWORD*>(PTR(pt, PT_List));
    if (n < 2 || !list) return;
    int men = I32(pt, PT_Males), women = I32(pt, PT_Females);
    // Same candidate list as vanilla: names found in the level table that fit the point's slots.
    static int candPos[kMaxCand];
    static BYTE* candConv[kMaxCand];
    int nc = 0;
    for (int i = 0; i < n && nc < kMaxCand; ++i) {
        BYTE* cv = FindConv(li, list[i]);
        if (cv && I32(cv, CV_Males) <= men && I32(cv, CV_Females) <= women && I32(cv, CV_QuotesNum) > 0) {
            candPos[nc] = i;
            candConv[nc] = cv;
            ++nc;
        }
    }
    if (nc < 2) return;
    int idx = I32(pt, PT_Index);
    if (idx >= nc || idx < 0) idx = 0;
    float now = F32(li, LI_Time);
    auto recent = [&](BYTE* cv) {
        float ts = F32(cv, CV_LastUsed);
        return ts != 0.0f && now - ts < g_cfg.avoidRecent;
    };
    if (!recent(candConv[idx])) return;
    // Prefer a later (not yet played this pass) conversation that has not played recently; then any
    // earlier one; if everything is recent, the one played longest ago.
    int j = -1;
    for (int k = idx + 1; k < nc && j < 0; ++k)
        if (!recent(candConv[k])) j = k;
    for (int k = 0; k < idx && j < 0; ++k)
        if (!recent(candConv[k])) j = k;
    if (j < 0) {
        float best = F32(candConv[idx], CV_LastUsed);
        for (int k = 0; k < nc; ++k)
            if (candConv[k] != candConv[idx] && F32(candConv[k], CV_LastUsed) < best) {
                best = F32(candConv[k], CV_LastUsed);
                j = k;
            }
    }
    if (j < 0 || candConv[j] == candConv[idx]) return;
    DWORD t = list[candPos[idx]];
    list[candPos[idx]] = list[candPos[j]];
    list[candPos[j]] = t;
    if (g_cfg.log) {
        char a[96], b[96], p[96];
        Log("Point %s: %s played %.0fs ago, playing %s instead", NameOf(U32(pt, OBJ_Name), p, sizeof(p)),
            NameOf(list[candPos[j]], a, sizeof(a)), now - F32(candConv[idx], CV_LastUsed),
            NameOf(list[candPos[idx]], b, sizeof(b)));
    }
}

// A point we filled whose slots fit none of its conversations (e.g. a one-man point): let vanilla use its
// empty-list fallback (generic query conversation) instead of staying silent. Only points filled on this
// level count (ForgetLevel); the current settings don't matter, since the added conversations stay in the
// point's list for the rest of the level.
bool NeedsFallback(BYTE* pt) {
    BYTE* li = PTR(pt, ACT_Level);
    if (!li || li != g_lc.li) return false;
    // Without the tick hook a stale cache is only ruled out when this level's point inits could run.
    if (!g_tickOk && (!g_cfg.enabled || !ModeOn(li))) return false;
    bool filled = false;
    for (int i = 0; i < g_lc.nFilled && !filled; ++i) filled = g_lc.filledPts[i] == pt;
    if (!filled) return false;
    int n = I32(pt, PT_ListNum);
    DWORD* list = reinterpret_cast<DWORD*>(PTR(pt, PT_List));
    int men = I32(pt, PT_Males), women = I32(pt, PT_Females);
    for (int i = 0; i < n && list; ++i) {
        BYTE* cv = FindConv(li, list[i]);
        if (cv && I32(cv, CV_Males) <= men && I32(cv, CV_Females) <= women && I32(cv, CV_QuotesNum) > 0) return false;
    }
    return n > 0;
}

using PickFn = int(__fastcall*)(BYTE* pt, void* edx);

int __fastcall Hook_Pick(BYTE* pt, void* edx) {
    int saved = -1;
    __try {
        if (NeedsFallback(pt)) {
            saved = I32(pt, PT_ListNum);
            I32(pt, PT_ListNum) = 0;
        } else if (g_cfg.enabled && g_cfg.avoidRecent > 0.0f) {
            AvoidRecent(pt);
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        Log("Point %p: picker override faulted", pt);
    }
    int r = reinterpret_cast<PickFn>(FN_Pick)(pt, edx);
    if (saved >= 0) I32(pt, PT_ListNum) = saved;
    return r;
}

// ---------------------------------------------------------------------------------------------
// Engine tick: follows the current level's time (for the restart check in PrepareLevel)
// ---------------------------------------------------------------------------------------------
using TickFn = void(__fastcall*)(BYTE* eng, void*, float dt);
TickFn g_origTick = reinterpret_cast<TickFn>(FN_Tick);

DWORD g_tickGen = 0;
bool g_tickGenSet = false;

void __fastcall Hook_Tick(BYTE* eng, void* edx, float dt) {
    g_origTick(eng, edx, dt);
    __try {
        DWORD gen = scc::LevelGen();
        if (!g_tickGenSet || gen != g_tickGen) {
            if (g_tickGenSet && !g_lc.initThisTick) ForgetLevel();
            g_tickGen = gen;
            g_tickGenSet = true;
        }
        g_lc.initThisTick = false;
        BYTE* li = reinterpret_cast<BYTE* (__cdecl*)()>(FN_GetLevelInfo)();
        if (li && li == g_lc.li) {
            float t = F32(li, LI_Time);
            if (t > g_lc.maxTime) g_lc.maxTime = t;
        }
    } __except (EXCEPTION_EXECUTE_HANDLER) {
    }
}

bool InstallTick() {
    if (!CheckAll(kTickSigs, _countof(kTickSigs), "map replay detection")) return false;
    DWORD tick = reinterpret_cast<const DWORD*>(VT_GameEngine)[SLOT_Tick / 4];
    if (tick != FN_Tick) {
        if (tick >= 0x400000 && tick < 0x1600000) {
            Log("UGameEngine::Tick slot holds %08lX, expected %08lX: map replay detection disabled", tick, FN_Tick);
            return false;
        }
        Log("UGameEngine::Tick already wrapped by another plugin (%08lX): chaining", tick);
    }
    g_origTick = reinterpret_cast<TickFn>(tick);
    return PatchSlot(VT_GameEngine, SLOT_Tick, reinterpret_cast<void*>(&Hook_Tick));
}

// ---------------------------------------------------------------------------------------------
// Install
// ---------------------------------------------------------------------------------------------
bool g_installOk = false;  // build checks passed at startup
bool g_initTried = false, g_pickTried = false;

void LogSettings(const char* what) {
    char modes[64] = "";
    for (int m = 1; m <= 5; ++m)
        if (g_cfg.modes & (1u << m)) {
            strcat_s(modes, modes[0] ? "," : "");
            strcat_s(modes, ModeName(m));
        }
    Log("%sModes: %s; shuffle=%d add=%d fillEmpty=%d matchVoices=%d avoidRecent=%.0fs; %d tags, %d exclusions", what,
        modes, g_cfg.shuffle, g_cfg.add, g_cfg.fillEmpty, g_cfg.matchVoices, g_cfg.avoidRecent, g_cfg.nTags,
        g_cfg.nExcl);
}

// Installs the hooks the current settings need (each at most once; they check the settings when they run).
void InstallHooks() {
    if (!g_cfg.enabled) return;
    if (!g_initTried && (g_cfg.shuffle || g_cfg.add)) {
        g_initTried = true;
        g_tickOk = InstallTick();
        if (!g_tickOk) Log("Without the tick hook a replay of the same map is only seen from point inits");
        if (CheckAll(kInitSigs, _countof(kInitSigs), "Shuffle / AddConversations"))
            Log(HookEntry(FN_PointInit, 5, reinterpret_cast<void*>(&Hook_PointInit), reinterpret_cast<void**>(&g_origInit))
                    ? "Point init hook installed"
                    : "Point init hook failed");
    }
    if (!g_pickTried && (g_cfg.avoidRecent > 0.0f || g_cfg.fillEmpty)) {
        g_pickTried = true;
        if (CheckAll(kPickSigs, _countof(kPickSigs), "AvoidRecentSeconds / empty-point fallback"))
            Log(WriteRel(SITE_PickCall, 0xE8, reinterpret_cast<void*>(&Hook_Pick), 5) ? "Picker hook installed"
                                                                                      : "Picker hook failed");
    }
}

void Install() {
    if (GetModuleHandleA(nullptr) != reinterpret_cast<HMODULE>(0x400000)) {
        Log("Unexpected image base; disabled");
        return;
    }
    if (scc::GameBuild() == scc::BUILD_UNKNOWN) {
        Log("Conviction_game.exe is not a known build (retail 1.04 or Ubisoft Connect 2015); disabled");
        return;
    }
    if (!CheckAll(kCoreSigs, _countof(kCoreSigs), "everything")) return;
    if (!(VtHolds(VT_ConvPoint, 0x4DC, FN_PointInit) && VtHolds(VT_PatrolConvPoint, 0x4DC, FN_PointInit) &&
          VtHolds(VT_MovingPoint, 0x4DC, FN_MovingInit) && VtHolds(VT_ConvPoint, 0x4D4, FN_AddConv))) {
        Log("Conversation point vtables differ from the expected build; disabled");
        return;
    }
    g_installOk = true;
    InstallLevelGen();
    LogSettings("");
    InstallHooks();
}

}  // namespace

BOOL APIENTRY DllMain(HMODULE mod, DWORD reason, LPVOID) {
    if (reason == DLL_PROCESS_ATTACH) {
        DisableThreadLibraryCalls(mod);
        if (!IsGameProcess()) return TRUE;
        InitializeCriticalSection(&g_logLock);
        GetModuleFileNameA(mod, g_dir, MAX_PATH);
        char* s = strrchr(g_dir, '\\');
        if (s) *s = 0;
        LoadConfig();
        if (g_cfg.log || g_cfg.logLists) {
            g_log = OpenLog(g_dir, "ConvictionChatter");
        }
        Log("ConvictionChatter loaded (enabled=%d, game build: %s)", g_cfg.enabled, scc::BuildName(scc::GameBuild()));
        Install();  // installs hooks only when enabled
    }
    return TRUE;
}

// Re-reads this mod's INI and applies every setting that can change while the game runs.
// Called by Conviction.Sync on the game thread, outside a running co-op match. Returns 1.
// The settings take effect at the next level's conversation point init (the hooks read them when they run);
// a hook the old settings did not need is installed now.
extern "C" __declspec(dllexport) int __cdecl ConvictionReload() {
    if (!g_dir[0]) return 1;
    LoadConfig();
    g_lc.stale = true;  // AmbientTags / Exclude decide which conversations are eligible
    Log("Settings reloaded (Conviction.Sync): enabled=%d", g_cfg.enabled);
    if (g_installOk) {
        LogSettings("  ");
        InstallHooks();
    }
    return 1;
}
