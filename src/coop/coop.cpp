#include "coop/coop.hpp"
#include "coop/enemysync.hpp"
#include "coop/worldsync.hpp"
#include "coop/update.hpp"
#include "coop/logshare.hpp"
#include "coop/audiosync.hpp"
#include "coop/version.hpp"

#include "engine/script.hpp"
#include "engine/structs.hpp"
#include "engine/draw.hpp"
#include "net-session.hpp"
#include "net-steam.hpp"
#include "net-engine.hpp"
#include "net-hooks.hpp"
#include "net-player.hpp"
#include "anim.hpp"
#include "net-protocol.hpp"
#include "log.hpp"
#include "sid/sidbase.hpp"
#include "loader/config.hpp"
#include "net-common.hpp"   // g_base
#include "engine/gameinfo.hpp"

#include <safetyhook.hpp>

#include <Windows.h>
#include <mmdeviceapi.h>
#include <audiopolicy.h>
#pragma comment(lib, "ole32.lib")
#include <cstdio>
#include <cstring>
#include <fstream>
#include <functional>
#include <string>
#include <vector>
#include <unordered_map>
#include <atomic>
#include <mutex>
#include <bit>
#include <algorithm>
#include <cmath>
#include <intrin.h>   // _ReturnAddress
extern "C" IMAGE_DOS_HEADER __ImageBase;

extern bool multiplayer;   // match.cpp: gates the session/replication half of NetTick

namespace coop {

    namespace {

        // ---------------------------------------------------------------- config
        struct Config {
            std::string name = "Player";
            std::string look = "auto";          // "auto" = the look of the local player's own spawner
            std::string joinIp;                 // empty = F8 joins a Steam friend who is hosting
            std::vector<std::string> spawners;  // optional override: puppet spawner names to try first
            bool overlay = true;
            bool nametags = true;               // partner name above their character
            bool friendlyFire = false;          // players' bullets hurt each other (the host's setting counts)
            bool godMode = false;               // test only: godmode=1, the local player takes no damage (F3 toggles)
            bool updateCheck = true;            // update_check=0: never ask GitHub for a newer build
            bool shareLog = true;               // share_log=0: do not stream our log to the partner
            bool localEnemyAi = true;           // M3.80 default (M3.78: option): enemies=local, the joined player's enemies keep their own AI
            bool enemyAnim = true;              // M3.137 enemy_anim=0: the joined player's enemies never show the host's animation
            bool cutscenePull = true;           // M3.99 cutscene_pull=0: a cutscene the friend starts does not move us there
            std::string bootNode, bootTask;     // test only: boot_task=<node>/<task>, loaded from the main menu
            bool menuTest = false;             // test only: menu_selftest=1 opens the co-op menu on the main menu and steps through its pages
            int nrSelfTest = 0;                 // test only: nr_selftest=1 (M3.135, TickNrSelfTest), 2 = only the encounter + enemy test, 3 = who enemies fight, 4 = the shader waiting
            uint32_t nrSeed = 0;                // test only: No Return seed to force (nr_seed=<hex>), 0 = off
        };
        Config g_cfg;
        std::atomic<bool> g_hostFriendlyFire{ false };   // guest: the host's setting (NEVT_COOP_WHERE)

        std::string Trim(std::string s)
        {
            const char* ws = " \t\r\n";
            s.erase(0, s.find_first_not_of(ws));
            const size_t e = s.find_last_not_of(ws);
            if (e == std::string::npos) return {};
            s.erase(e + 1);
            return s;
        }

        std::string GameDir()
        {
            char path[MAX_PATH];
            const DWORD n = GetModuleFileNameA(nullptr, path, MAX_PATH);
            if (n == 0 || n >= MAX_PATH) return {};
            std::string s(path, n);
            const size_t slash = s.find_last_of("\\/");
            return slash == std::string::npos ? std::string{} : s.substr(0, slash + 1);
        }

        void WriteDefaultConfig(const std::string& path)
        {
            std::ofstream f(path);
            if (!f) return;
            f << "; TLOU2 campaign co-op settings. Lines starting with ; are comments.\n"
                 "; name    = shown to your partner\n"
                 "; look    = how your partner sees you. auto = your current campaign character\n"
                 "; join_ip = leave empty to join Steam friends with F8. Only set an IP for LAN play.\n"
                 "; spawner = optional, comma separated NPC spawner names to use for the partner puppet\n"
                 "; overlay = 1 shows the co-op status line in the top-left corner\n"
                 "; nametags = 1 shows your partner's name above their character\n"
                 "; friendlyfire = 1 lets your shots hurt your partner (the host's setting counts for both)\n"
                 "; update_check = 1 checks GitHub for a newer build at startup (F4 installs it; 0 = never check)\n"
                 "; share_log = 1 sends your tlou2-coop.log to your partner while connected (0 = never)\n"
                 "; enemies = how enemies act for the player who joins. local (recommended) = they run their own AI: they move, aim and hold guns like single player; deaths and health are shared, but they can stand a few metres apart on the two screens. host = UNFINISHED, not recommended: they copy the host's enemies exactly, but jitter, aim at the wrong spot and hold no guns\n"
                 "; enemy_anim = 1 shows the host's own enemy animations and places on the joined player's screen while an enemy fights the host (0 = never)\n"
                 "; cutscene_pull = 1 moves you to where your friend started a cutscene, so it plays for you too (0 = never)\n"
                 "name=Player\n"
                 "look=auto\n"
                 "join_ip=\n"
                 "spawner=\n"
                 "overlay=1\n"
                 "nametags=1\n"
                 "friendlyfire=0\n"
                 "update_check=1\n"
                 "share_log=1\n"
                 "enemies=local\n"
                 "enemy_anim=1\n"
                 "cutscene_pull=1\n";
        }

        void LoadConfig()
        {
            const std::string path = GameDir() + "tlou2-coop.ini";
            std::ifstream f(path);
            if (!f) {
                WriteDefaultConfig(path);
                TO1_LOG("[coop] no tlou2-coop.ini -- wrote defaults to %s\n", path.c_str());
                return;
            }
            std::string line;
            while (std::getline(f, line)) {
                line = Trim(line);
                if (line.empty() || line[0] == ';' || line[0] == '#') continue;
                const size_t eq = line.find('=');
                if (eq == std::string::npos) continue;
                const std::string key = Trim(line.substr(0, eq));
                const std::string val = Trim(line.substr(eq + 1));
                if (key == "name" && !val.empty())        g_cfg.name = val.substr(0, 23);
                else if (key == "look" && !val.empty())   g_cfg.look = val.substr(0, 39);
                else if (key == "join_ip")                g_cfg.joinIp = val;
                else if (key == "overlay")                g_cfg.overlay = (val != "0");
                else if (key == "nametags")               g_cfg.nametags = (val != "0");
                else if (key == "friendlyfire")           g_cfg.friendlyFire = (val == "1");
                else if (key == "godmode")                g_cfg.godMode = (val == "1");
                else if (key == "update_check")           g_cfg.updateCheck = (val != "0");
                else if (key == "share_log")              g_cfg.shareLog = (val != "0");
                else if (key == "enemies")                g_cfg.localEnemyAi = (val != "host");   // M3.80: anything but host = local
                else if (key == "enemy_anim")             g_cfg.enemyAnim = (val != "0");
                else if (key == "cutscene_pull")          g_cfg.cutscenePull = (val != "0");
                else if (key == "boot_task") {
                    const size_t slash = val.find('/');
                    if (slash != std::string::npos) { g_cfg.bootNode = Trim(val.substr(0, slash)); g_cfg.bootTask = Trim(val.substr(slash + 1)); }
                }
                else if (key == "menu_selftest")          g_cfg.menuTest = atoi(val.c_str()) != 0;
                else if (key == "nr_selftest")            g_cfg.nrSelfTest = atoi(val.c_str());
                else if (key == "nr_seed")                g_cfg.nrSeed = static_cast<uint32_t>(strtoul(val.c_str(), nullptr, 16));
                else if (key == "spawner") {
                    size_t start = 0;
                    while (start <= val.size()) {
                        const size_t comma = val.find(',', start);
                        const std::string one = Trim(val.substr(start, comma == std::string::npos ? std::string::npos : comma - start));
                        if (!one.empty()) g_cfg.spawners.push_back(one);
                        if (comma == std::string::npos) break;
                        start = comma + 1;
                    }
                }
            }
            TO1_LOG("[coop] config: name=\"%s\" look=\"%s\" join_ip=%s spawners=%zu overlay=%d enemies=%s\n",
                g_cfg.name.c_str(), g_cfg.look.c_str(), g_cfg.joinIp.c_str(), g_cfg.spawners.size(), g_cfg.overlay ? 1 : 0,
                g_cfg.localEnemyAi ? "local (own AI when joined)" : "host (copy the host's enemies -- unfinished)");
        }

        // ---------------------------------------------------------------- safe memory reads
        // Everything below walks engine memory we only partly understand. An access violation
        // must never happen at all: the game's crash reporter (crs-client) takes the fault
        // before our __except sees it and the process dies. So every address is checked with
        // VirtualQuery first (committed, readable, not a guard page) -- the __try stays only as
        // a second line for pages freed between the check and the read.
        bool Readable(uintptr_t addr, size_t n, bool write = false)
        {
            if (addr < 0x10000 || addr > 0x7FFFFFFFFFFFull || n == 0) return false;
            // M3.110: the last 16 regions known good (was only the last one: reads that hop
            // between spawners, levels and processes asked VirtualQuery almost every time --
            // the M3.108 level scan froze the game for 2 s). A region freed since is still
            // caught by the __try in SafeRead / SafeWrite8.
            struct Region { uintptr_t lo, hi; bool writable; };
            static Region s_reg[16] = {};
            static unsigned s_next = 0;
            const uintptr_t end = addr + n;
            for (const Region& r : s_reg)
                if (addr >= r.lo && end <= r.hi && (!write || r.writable)) return true;

            uintptr_t cur = addr;
            while (cur < end) {
                MEMORY_BASIC_INFORMATION mbi{};
                if (!VirtualQuery(reinterpret_cast<const void*>(cur), &mbi, sizeof(mbi))) return false;
                if (mbi.State != MEM_COMMIT) return false;
                const DWORD p = mbi.Protect;
                if (p & (PAGE_GUARD | PAGE_NOACCESS)) return false;
                const DWORD readMask = PAGE_READONLY | PAGE_READWRITE | PAGE_WRITECOPY |
                    PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
                const DWORD writeMask = PAGE_READWRITE | PAGE_WRITECOPY | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
                if (!(p & (write ? writeMask : readMask))) return false;
                const uintptr_t regionEnd = reinterpret_cast<uintptr_t>(mbi.BaseAddress) + mbi.RegionSize;
                if (cur == addr && end <= regionEnd)
                    s_reg[s_next++ % 16] = { reinterpret_cast<uintptr_t>(mbi.BaseAddress), regionEnd, (p & writeMask) != 0 };
                cur = regionEnd;
            }
            return true;
        }

        bool SafeRead(uintptr_t addr, void* out, size_t n)
        {
            if (!Readable(addr, n)) return false;
            __try { memcpy(out, reinterpret_cast<const void*>(addr), n); return true; }
            __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
        }

        bool SafeWrite8(uintptr_t addr, uint8_t v)
        {
            if (!Readable(addr, 1, true)) return false;
            __try { *reinterpret_cast<volatile uint8_t*>(addr) = v; return true; }
            __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
        }

        bool SafeWriteF32(uintptr_t addr, float v)
        {
            if (!Readable(addr, 4, true)) return false;
            __try { *reinterpret_cast<volatile float*>(addr) = v; return true; }
            __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
        }

        bool SafeWrite64(uintptr_t addr, uint64_t v)
        {
            if (!Readable(addr, 8, true)) return false;
            __try { *reinterpret_cast<volatile uint64_t*>(addr) = v; return true; }
            __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
        }

        bool UnitQuat(const float* q)
        {
            for (int i = 0; i < 4; ++i) if (!(q[i] == q[i]) || q[i] < -1.01f || q[i] > 1.01f) return false;
            const float len = q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3];
            return len > 0.98f && len < 1.02f;
        }

        bool PlausiblePtr(uintptr_t p) { return p >= 0x10000 && p <= 0x7FFFFFFFFFFFull && (p & 7) == 0; }

        // Reads a NUL-terminated asset-style name ("npc-dina-03", "ellie_backpack"): 3..95 chars of
        // [a-z0-9-_.]. Anything else is treated as "not a name".
        bool ReadName(uintptr_t addr, std::string& out)
        {
            char buf[96];
            if (!SafeRead(addr, buf, sizeof(buf))) {
                // the string may sit near the end of a page: retry short
                if (!SafeRead(addr, buf, 32)) return false;
                buf[31] = 0;
            }
            size_t n = 0;
            for (; n < sizeof(buf); ++n) {
                const char c = buf[n];
                if (c == 0) break;
                const bool ok = (c >= 'a' && c <= 'z') || (c >= '0' && c <= '9') || c == '-' || c == '_' || c == '.';
                if (!ok) return false;
            }
            if (n < 3 || n >= sizeof(buf)) return false;
            out.assign(buf, n);
            return true;
        }

        // A pointer is a spawner when its name field (+0x50) reads as a name AND the engine's own
        // get-spawner lookup of that name hands back the very same pointer.
        bool IsSpawner(uintptr_t sp, std::string* nameOut = nullptr)
        {
            if (!PlausiblePtr(sp)) return false;
            // Layout checks first, so the engine lookup below only ever sees real names:
            // a unit rotation at +0x10, a process type, a level pointer, and a name at +0x50.
            uint8_t head[sizeof(Spawner)];
            if (!SafeRead(sp, head, sizeof(head))) return false;
            const Spawner& s = *reinterpret_cast<const Spawner*>(head);
            if (!UnitQuat(&s.m_rot.x)) return false;
            if (s.m_processType == 0) return false;
            if (!PlausiblePtr(reinterpret_cast<uintptr_t>(s.m_pLevel))) return false;
            const uintptr_t namePtr = reinterpret_cast<uintptr_t>(s.m_spawnerName);
            std::string name;
            if (!PlausiblePtr(namePtr & ~7ull) || !ReadName(namePtr, name)) return false;
            if (reinterpret_cast<uintptr_t>(ENTITY::GET_SPAWNER(name.c_str())) != sp) return false;
            if (nameOut) *nameOut = name;
            return true;
        }

        std::string SpawnerArtGroup(uintptr_t sp)
        {
            uintptr_t p = 0; std::string s;
            if (SafeRead(sp + offsetof(Spawner, m_artGroup), &p, sizeof(p)) && ReadName(p, s)) return s;
            return {};
        }

        // The look-name buffer TW's model-changer writes into (spawner + 0x188). Only meaningful
        // for player/NPC spawners that carry a look override.
        std::string SpawnerLook(uintptr_t sp)
        {
            std::string s;
            if (ReadName(sp + 0x188, s)) return s;
            return {};
        }

        StringId64 SpawnerProcessType(uintptr_t sp)
        {
            StringId64 t = 0;
            SafeRead(sp + offsetof(Spawner, m_processType), &t, sizeof(t));
            return t;
        }

        const char* GuessProcessTypeName(StringId64 t)
        {
            static const char* kNames[] = {
                "npc", "player", "buddy", "buddy-npc", "npc-buddy", "npc-human", "npc-infected", "human-npc",
                "infected-npc", "simple-npc", "npc-simple", "character", "process-character", "actor",
                "process-npc", "npc-process", "horse", "dog", "npc-dog", "simple-entity", "process-simple",
            };
            for (const char* n : kNames)
                if (ToStringId64(n) == t) return n;
            return "?";
        }

        // ---- Spawner tables (read from the exe, build 4188655) --------------------------------
        // get-spawner -> FUN_141c45f00(sid): a 32-entry cache, else engine component #6 (the level
        // manager) -> FUN_141a52200, which walks the manager's level array ([mgr+0x1E0], u32 count at
        // [mgr+0x1D8]) and asks each level FUN_141e9f780 -> FUN_14207a310. Per level, the level data
        // [level+0x100] holds every spawner of the level: Spawner** at +0x08, int count at +0x10
        // (plus a sorted {sid, spawner} index at +0x138 / +0x140). A spawner's name hash is at
        // +0x38 (that is what spawn-entity-at-with-look looks up), a second hash at +0x48.
        constexpr uintptr_t kMgrLvlArr = 0x1E0, kMgrLvlCount = 0x1D8;   // component #6
        constexpr uintptr_t kMgrLevels = 0x310, kMgrCount = 0x918;      // the FUN_1417ac5d0 view (fallback)
        constexpr uint32_t  kMaxLevels = 0x200;
        constexpr uintptr_t kLvlSpawnData = 0x100, kSdArray = 0x08, kSdCount = 0x10;
        constexpr uintptr_t kSpNameSid = 0x38, kSpSid2 = 0x48;

        uintptr_t ReadPtr(uintptr_t a) { uintptr_t v = 0; return (SafeRead(a, &v, 8) && PlausiblePtr(v)) ? v : 0; }

        // ---- level manager capture (fallback) -------------------------------------------------
        // FUN_1417ac5d0(levelMgr, ...) is called for every level-placed process the game spawns;
        // remembering its rcx gives the manager even if the component table read fails.
        constexpr uint32_t kRvaLookupAllLevels = 0x17AC5D0;
        SafetyHookInline g_hkLookupAllLevels;
        volatile uintptr_t g_capturedMgr = 0;

        uint8_t __fastcall hk_LookupAllLevels(uintptr_t mgr, uint64_t id, uintptr_t* outLevel, uintptr_t* outA, uintptr_t* outEnt)
        {
            if (mgr) g_capturedMgr = mgr;
            return g_hkLookupAllLevels.unsafe_fastcall<uint8_t>(mgr, id, outLevel, outA, outEnt);
        }

        void InstallLevelMgrCapture()
        {
            g_hkLookupAllLevels = safetyhook::create_inline(reinterpret_cast<void*>(g_base + kRvaLookupAllLevels),
                reinterpret_cast<void*>(hk_LookupAllLevels));
            TO1_LOG("[coop] level-manager capture hook %s\n", g_hkLookupAllLevels ? "installed" : "FAILED");
        }

        void ReadLevelArray(uintptr_t arr, uint32_t n, std::vector<uintptr_t>& out)
        {
            for (uint32_t i = 0; i < n && i < kMaxLevels; ++i)
                if (const uintptr_t l = ReadPtr(arr + i * 8)) out.push_back(l);
        }

        // Every loaded level, preferring the exact list get-spawner itself walks.
        void LoadedLevels(std::vector<uintptr_t>& out, bool verbose = false)
        {
            const uintptr_t comp6 = reinterpret_cast<uintptr_t>(engine::GetEngineComponent(6));
            if (PlausiblePtr(comp6)) {
                uint32_t n = 0;
                const uintptr_t arr = ReadPtr(comp6 + kMgrLvlArr);
                if (arr && SafeRead(comp6 + kMgrLvlCount, &n, 4) && n > 0 && n <= kMaxLevels) {
                    ReadLevelArray(arr, n, out);
                    if (verbose) TO1_LOG("[coop] level manager (component 6) %p: %u levels\n", reinterpret_cast<void*>(comp6), n);
                    return;
                }
                if (verbose) TO1_LOG("[coop] component 6 %p: no level array (arr=%p n=%u)\n",
                    reinterpret_cast<void*>(comp6), reinterpret_cast<void*>(arr), n);
            }
            if (const uintptr_t mgr = g_capturedMgr) {
                uint32_t n = 0;
                if (SafeRead(mgr + kMgrCount, &n, 4) && n > 0 && n <= (kMgrCount - kMgrLevels) / 8) {
                    ReadLevelArray(mgr + kMgrLevels, n, out);
                    if (verbose) TO1_LOG("[coop] level manager (captured) %p: %u levels\n", reinterpret_cast<void*>(mgr), n);
                }
            }
        }

        // All spawners of one level.
        void LevelSpawners(uintptr_t level, std::vector<uintptr_t>& out)
        {
            const uintptr_t sd = ReadPtr(level + kLvlSpawnData);
            if (!sd) return;
            const uintptr_t arr = ReadPtr(sd + kSdArray);
            int32_t n = 0;
            if (!arr || !SafeRead(sd + kSdCount, &n, 4) || n <= 0 || n > 100000) return;
            for (int32_t i = 0; i < n; ++i)
                if (const uintptr_t sp = ReadPtr(arr + static_cast<uintptr_t>(i) * 8)) out.push_back(sp);
        }

        StringId64 SpawnerSid(uintptr_t sp) { StringId64 v = 0; SafeRead(sp + kSpNameSid, &v, 8); return v; }

        const char* SidName(StringId64 sid);   // below

        // ---- M3.108: which level a spawner's NPC belongs to (read from the exe, build 4188655) ----
        // FUN_141bc5290 (the spawner spawn behind spawn-entity-at-with-look) creates the process,
        // then calls process->vtable[0x118](process, level) with level = [spawner+0x88] (unless
        // the spawner has an "associate-with-level" tag). get-spawner-level reads the same
        // pointer; the level's name hash is at level+0x50. Level state (u32 at level+0x40):
        // 0xB / 0xC = loaded (is-level-fully-spawned? -> FUN_141e9dd90 also wants 0xC when
        // level+0x2 bit 0 is set), 1..10 = still loading. (M3.108 spawned copies into another
        // level -- the busiest one -- for the call: the copies still vanished, and counting
        // every level's living objects froze the game for 2 s per try. Removed in M3.110.)
        constexpr uintptr_t kLvlFlags = 0x02, kLvlState = 0x40, kLvlNameSid = 0x50;
        constexpr uintptr_t kSpLevel = 0x88;

        uintptr_t  SpawnerLevel(uintptr_t sp) { return ReadPtr(sp + kSpLevel); }
        uint32_t   LevelState(uintptr_t lvl) { uint32_t v = 0; SafeRead(lvl + kLvlState, &v, 4); return v; }
        uint8_t    LevelFlags(uintptr_t lvl) { uint8_t v = 0; SafeRead(lvl + kLvlFlags, &v, 1); return v; }
        StringId64 LevelNameSid(uintptr_t lvl) { StringId64 v = 0; SafeRead(lvl + kLvlNameSid, &v, 8); return v; }
        bool       LevelLoaded(uintptr_t lvl) { const uint32_t s = LevelState(lvl); return s == 0xB || s == 0xC; }
        // M3.115: state C = the level is active; copies from a state B level's spawner are removed at once
        bool       SpawnerActive(uintptr_t sp) { const uintptr_t l = SpawnerLevel(sp); return l && LevelState(l) == 0xC; }

        std::string LevelLabel(uintptr_t lvl)
        {
            const StringId64 sid = LevelNameSid(lvl);
            if (const char* n = SidName(sid)) return n;
            char b[24];
            snprintf(b, sizeof b, "%016llX", static_cast<unsigned long long>(sid));
            return b;
        }

        // The readable name, if the spawner keeps one (Twelve Weeks' layout puts a char* at +0x50).
        std::string SpawnerName(uintptr_t sp)
        {
            uintptr_t p = 0; std::string s;
            if (SafeRead(sp + offsetof(Spawner, m_spawnerName), &p, 8) && p >= 0x10000 && p <= 0x7FFFFFFFFFFFull && ReadName(p, s)) return s;
            return {};
        }

        struct SpawnerInfo { uintptr_t sp; StringId64 sid; std::string name; StringId64 type; std::string art; };

        void CollectSpawners(std::vector<SpawnerInfo>& out, bool verbose)
        {
            std::vector<uintptr_t> levels;
            LoadedLevels(levels, verbose);
            for (uintptr_t lvl : levels) {
                std::vector<uintptr_t> sps;
                LevelSpawners(lvl, sps);
                for (uintptr_t sp : sps)
                    out.push_back({ sp, SpawnerSid(sp), SpawnerName(sp), SpawnerProcessType(sp), SpawnerArtGroup(sp) });
            }
            if (verbose) TO1_LOG("[coop] %zu spawners in %zu levels\n", out.size(), levels.size());
        }

        // A character spawner: its art group reads like a character / NPC look.
        bool LooksLikeCharacter(const SpawnerInfo& s)
        {
            static const char* kHints[] = {
                "npc", "male", "female", "wlf", "militia", "scar", "seraph", "infected", "runner", "clicker",
                "stalker", "shambler", "dina", "jesse", "tommy", "joel", "lev", "yara", "manny", "mel", "owen",
                "jordan", "nora", "isaac", "dog", "rattler", "ellie", "abby", "human",
            };
            const std::string& a = s.art.empty() ? s.name : s.art;
            if (a.empty()) return false;
            for (const char* h : kHints) if (a.find(h) != std::string::npos) return true;
            return false;
        }

        uintptr_t g_playerSpawner = 0;
        std::string g_playerLook;

        // The local player's spawner: a spawner whose name or art group says "player".
        uintptr_t PlayerSpawner()
        {
            std::vector<SpawnerInfo> all;
            CollectSpawners(all, false);
            for (const SpawnerInfo& s : all)
                if (s.sid == SID("player") || s.name == "player") return s.sp;
            return 0;
        }

        void HexDump(const char* tag, uintptr_t addr, size_t n)
        {
            uint8_t buf[0x100];
            if (n > sizeof(buf)) n = sizeof(buf);
            if (!SafeRead(addr, buf, n)) { TO1_LOG("[coop]   %s %p: unreadable\n", tag, reinterpret_cast<void*>(addr)); return; }
            for (size_t row = 0; row < n; row += 16) {
                char line[128]; int k = 0;
                for (size_t i = row; i < row + 16 && i < n; i += 8)
                    k += snprintf(line + k, sizeof(line) - k, " %016llX", *reinterpret_cast<unsigned long long*>(buf + i));
                TO1_LOG("[coop]   %s +%02zX:%s\n", tag, row, line);
            }
        }

        // ---- current story task (for "load where the host is") ------------------------------
        // task-get-current (no args) returns the current task object; task-play-debug! takes
        // (a, b, c) and plays TaskMgr.Find(a, b) -- a graph node and a task inside it. This probe
        // dumps the task object and names every string id in it (and one pointer deeper), so
        // the offsets of a and b can be read from the log. Names come from a sidbase.bin if one
        // is on disk (Twelve Weeks leaves one in tlou-ii-mp\); without it only hashes show.
        const char* SidName(StringId64 sid)
        {
            static bool tried = false;
            if (!tried) {
                tried = true;
                if (!NdGameSdk::Sidbase::InitSidbase(PROJECT_DATA_DIR "/sidbase.bin"))
                    NdGameSdk::Sidbase::InitSidbase("tlou-ii-mp/sidbase.bin");
            }
            const char* s = NdGameSdk::Sidbase::StringIdToStringInternal(sid);
            return (s && s[0] != '#') ? s : nullptr;
        }

        void ProbeTask()
        {
            const uintptr_t task = static_cast<uintptr_t>(DC::Call<"task-get-current">());
            TO1_LOG("[coop] current task object: %p\n", reinterpret_cast<void*>(task));
            if (!PlausiblePtr(task)) return;
            HexDump("task", task, 0x100);
            for (uintptr_t off = 0; off < 0x200; off += 8) {
                uint64_t q = 0;
                if (!SafeRead(task + off, &q, 8)) continue;
                if (const char* n = SidName(q))
                    TO1_LOG("[coop]   task+0x%03llX = %016llX \"%s\"\n", static_cast<unsigned long long>(off), static_cast<unsigned long long>(q), n);
                else if (PlausiblePtr(q)) {
                    for (uintptr_t o2 = 0; o2 < 0x80; o2 += 8) {
                        uint64_t q2 = 0;
                        if (!SafeRead(q + o2, &q2, 8)) continue;
                        if (const char* n2 = SidName(q2))
                            TO1_LOG("[coop]   task+0x%03llX -> +0x%02llX = %016llX \"%s\"\n", static_cast<unsigned long long>(off),
                                static_cast<unsigned long long>(o2), static_cast<unsigned long long>(q2), n2);
                    }
                }
            }
        }

        void ProbeAroundPlayer()
        {
            TO1_LOG("[coop] ===== discovery probe =====\n");
            ProbeTask();
            std::vector<SpawnerInfo> all;
            CollectSpawners(all, true);
            int dumped = 0, chars = 0, shown = 0;
            for (const SpawnerInfo& s : all) {
                const bool ch = LooksLikeCharacter(s);
                chars += ch ? 1 : 0;
                if (dumped < 2) { HexDump(dumped == 0 ? "spawner[0]" : "spawner[1]", s.sp, 0xC0); ++dumped; }
                if (shown < 400 && (ch || shown < 60)) {
                    ++shown;
                    TO1_LOG("[coop]   %s sid=%016llX name=\"%s\" type=%016llX(%s) art=\"%s\" look=\"%s\"\n",
                        ch ? "CHAR" : "    ", static_cast<unsigned long long>(s.sid), s.name.c_str(),
                        static_cast<unsigned long long>(s.type), GuessProcessTypeName(s.type), s.art.c_str(), SpawnerLook(s.sp).c_str());
                }
            }
            TO1_LOG("[coop] ===== probe done: %zu spawners, %d look like characters =====\n", all.size(), chars);
        }

        // The look the local player is wearing: the player process points at its look name
        // somewhere in its first pages. Any pointer there that reads as an "ellie..." / "abby..."
        // (or other playable) name AND exists in the look2/characters module is taken.
        std::string PlayerLookFromProcess()
        {
            const uintptr_t proc = static_cast<uintptr_t>(DcManager::LookupObject(SID("player")));
            if (!PlausiblePtr(proc)) return {};
            static const char* kPrefixes[] = { "ellie", "abby", "lev", "dina", "joel", "yara" };
            for (uintptr_t off = 0; off < 0x4000; off += 8) {
                uintptr_t p = 0;
                if (!SafeRead(proc + off, &p, 8) || p < 0x10000 || p > 0x7FFFFFFFFFFFull) continue;
                std::string n;
                if (!ReadName(p, n)) continue;
                bool pref = false;
                for (const char* k : kPrefixes) pref |= (n.rfind(k, 0) == 0);
                if (!pref) continue;
                if (!DcManager::LookupInModule(ToStringId64(n.c_str()), SID("look2/characters"))) continue;
                TO1_LOG("[coop] player look from process+0x%llX: \"%s\"\n", static_cast<unsigned long long>(off), n.c_str());
                return n;
            }
            TO1_LOG("[coop] no look name found in the player process\n");
            return {};
        }

        // NPC spawners: level designers name them "npc-..." and they share one process type
        // (0x99ABC3A158822080 in the Seattle levels). The type is learned from the "npc-" names
        // so other chapters work too. Human NPCs come first (closest skeleton to the player).
        // M3.103: spawners whose partner copy vanished right after the spawn (see OnPartnerPuppetLostWithLevel)
        std::vector<StringId64> g_badSpawners;
        bool IsBadSpawner(StringId64 s) { return std::find(g_badSpawners.begin(), g_badSpawners.end(), s) != g_badSpawners.end(); }

        bool IsInfectedArt(const std::string& a)
        {
            static const char* kInf[] = { "infected", "clicker", "runner", "stalker", "shambler", "bloater", "rattler", "dog" };
            for (const char* k : kInf) if (a.find(k) != std::string::npos) return true;
            return false;
        }

        StringId64 CurrentWorld();                         // below

        void PuppetSpawnerCandidates(std::vector<SpawnerInfo>& out)
        {
            for (const std::string& n : g_cfg.spawners) {
                const uintptr_t sp = reinterpret_cast<uintptr_t>(ENTITY::GET_SPAWNER(n.c_str()));
                if (sp) out.push_back({ sp, SpawnerSid(sp), n, SpawnerProcessType(sp), SpawnerArtGroup(sp) });
                else TO1_LOG("[coop] ini spawner \"%s\" is not in this level\n", n.c_str());
            }
            // Only HUMAN NPC spawners, ever. A dog or infected spawner given a human look puts a
            // human skeleton's joint indices on a dog body and crashes the engine's joint code
            // (seen with "npc-res-dog-on-leash-*", the first "npc-" spawner in Hillcrest).
            // The human NPC type is the most common process type among "npc-" spawners whose art
            // group names a person; spawners with an empty art group are skipped (no way to tell).
            std::vector<SpawnerInfo> all;
            CollectSpawners(all, false);
            auto isPersonArtOnly = [](const std::string& a) {
                if (a.empty() || IsInfectedArt(a)) return false;
                static const char* kPerson[] = { "militia", "scar", "wlf", "seraph", "male", "female", "human" };
                for (const char* k : kPerson) if (a.find(k) != std::string::npos) return true;
                return false;
            };
            // M3.129 (No Return: the partner was never shown): No Return's enemies come from the wave
            // manager's spawners ("npc-slaver-police-club-1", "npc-wlf-..."), whose art group is
            // empty, so none counted as human. In No Return an empty art group passes when the
            // spawner's name names a human faction (and no infected / dog word -- see below).
            const bool noReturnWorld = CurrentWorld() == SID("world-rogue");
            auto isPersonArt = [&](const std::string& a) { return isPersonArtOnly(a) || (noReturnWorld && a.empty()); };
            auto factionName = [](const std::string& n) {
                static const char* kFaction[] = { "slaver", "wlf", "scar", "seraph", "militia", "rattler", "human" };
                for (const char* k : kFaction) if (n.find(k) != std::string::npos) return true;
                return false;
            };
            // M3.104: the "dog" name rule keeps dog spawners out, but not "npc-...-human-with-dog-*"
            // (a person, art militia-...): Hillcrest's store has five of those and only two other
            // human spawners, whose copies the level removes at once (M3.102 / M3.103 tests)
            // M3.106: IsInfectedArt(name) counts "dog" too, which still dropped them in M3.104 --
            // with "human" in the name, the dog word is ignored
            auto isHumanSpawner = [&](const SpawnerInfo& s, StringId64 type) {
                if (!s.sid || s.type != type || s.name.rfind("npc-", 0) != 0 || !isPersonArt(s.art)) return false;
                if (s.art.empty() && !factionName(s.name)) return false;   // M3.129 (No Return only)
                const bool human = s.name.find("human") != std::string::npos;
                std::string n = s.name;
                if (human) for (size_t at; (at = n.find("dog")) != std::string::npos;) n.replace(at, 3, "---");
                if (IsInfectedArt(n)) return false;
                return human || s.name.find("dog") == std::string::npos;
            };
            std::vector<std::pair<StringId64, int>> votes;
            for (const SpawnerInfo& s : all) {
                if (!s.type || s.name.rfind("npc-", 0) != 0 || !isPersonArt(s.art)) continue;
                if (s.art.empty() && (!factionName(s.name) || IsInfectedArt(s.name))) continue;   // M3.129
                bool found = false;
                for (auto& v : votes) if (v.first == s.type) { ++v.second; found = true; }
                if (!found) votes.push_back({ s.type, 1 });
            }
            StringId64 humanType = 0; int best = 0;
            for (auto& v : votes) if (v.second > best) { best = v.second; humanType = v.first; }
            // M3.103: spawners whose copies vanish at once are skipped (IsBadSpawner, in
            // SpawnPartnerNpc); when no human one is left, the fallbacks below are added
            auto usableCount = [&]() { size_t n = 0; for (const SpawnerInfo& s : out) if (!IsBadSpawner(s.sid)) ++n; return n; };
            // M3.115: copies from spawners whose level is in state B were removed by the game within
            // 0.05 s every time (23 of 23 in the M3.113 test logs, e.g. after a checkpoint reload at
            // the stairs before the bow); state C levels kept theirs. The fallbacks below are added
            // unless a usable spawner sits in a state C level; SpawnPartnerNpc tries those first.
            auto activeCount = [&]() { size_t n = 0; for (const SpawnerInfo& s : out) if (!IsBadSpawner(s.sid) && SpawnerActive(s.sp)) ++n; return n; };
            size_t humans = 0;
            if (humanType)
                for (const SpawnerInfo& s : all)
                    if (isHumanSpawner(s, humanType)) { out.push_back(s); ++humans; }
            const size_t humanUsable = usableCount(), humanActive = activeCount();
            TO1_LOG("[coop] %zu human NPC spawner candidates, %zu usable, %zu in an active level (type %016llX)\n", humans, humanUsable, humanActive,
                static_cast<unsigned long long>(humanType));
            if (!humanActive) {
                // Fallback (Seattle's open-world hub loads only infected NPC spawners): borrow a
                // humanoid INFECTED spawner. Infected are humans underneath, so a human look fits
                // their skeleton; dogs and the big / deformed ones (clicker, bloater, shambler,
                // rat king, stalker) have other skeletons and are never used. The puppet's AI is
                // switched off right after the spawn either way.
                // M3.104: "infected" / "-inf-" in the name, not just "inf" ("npc-res-store-reinf-1"
                // is a human reinforcement)
                auto infName = [](const std::string& n) { return n.find("infected") != std::string::npos || n.find("-inf-") != std::string::npos; };
                std::vector<std::pair<StringId64, int>> infVotes;
                for (const SpawnerInfo& s : all) {
                    if (!s.type || s.name.rfind("npc-", 0) != 0) continue;
                    if (!infName(s.name) && !IsInfectedArt(s.art)) continue;
                    if (s.type == humanType) continue;
                    bool found = false;
                    for (auto& v : infVotes) if (v.first == s.type) { ++v.second; found = true; }
                    if (!found) infVotes.push_back({ s.type, 1 });
                }
                StringId64 infType = 0; int infBest = 0;
                for (auto& v : infVotes) if (v.second > infBest) { infBest = v.second; infType = v.first; }
                // (not "horse": the Sea Horse Hotel names all of Seattle's hub infected "npc-sea-horse-hotel-...")
                static const char* kNotHumanoid[] = { "dog", "clicker", "bloater", "shambler", "rat-king", "ratking", "stalker" };
                size_t inf = 0;
                for (const SpawnerInfo& s : all) {
                    if (!s.sid || !infType || s.type != infType || s.name.rfind("npc-", 0) != 0) continue;
                    bool bad = false;
                    for (const char* k : kNotHumanoid) bad |= (s.name.find(k) != std::string::npos || s.art.find(k) != std::string::npos);
                    if (!bad) { out.push_back(s); ++inf; }
                }
                TO1_LOG("[coop] no usable human NPC spawner in an active level -- fallback: %zu humanoid infected spawner candidates (type %016llX)\n",
                    inf, static_cast<unsigned long long>(infType));
            }
            // (M3.104 tried the story companions' spawners -- Dina, Jesse -- as a last resort:
            // the M3.105 test crashed the host's game right after a copy from "cd-flo-theater-1"
            // appeared. Removed in M3.106: never use companion spawners.)
            // M3.107 (safe areas -- no human enemies, no infected): other kinds of human "npc-"
            // spawners (townsfolk, patrols, ...), each process type in turn, most common first.
            // Never the story companions' kind: a type that any companion spawner uses (a name
            // not starting "npc-" with art dina / jesse / ...) is skipped -- a copy from one
            // crashed the host's game in the M3.105 test.
            if (!activeCount()) {
                static const char* kBuddyArt[] = { "dina", "jesse", "lev", "yara", "manny", "mel", "owen", "tommy", "joel", "ellie", "abby" };
                std::vector<StringId64> buddyTypes;
                for (const SpawnerInfo& s : all) {
                    if (!s.type || s.name.rfind("npc-", 0) == 0) continue;
                    bool art = false;
                    for (const char* k : kBuddyArt) art |= s.art.rfind(k, 0) == 0;
                    if (art && std::find(buddyTypes.begin(), buddyTypes.end(), s.type) == buddyTypes.end()) buddyTypes.push_back(s.type);
                }
                std::vector<std::pair<StringId64, int>> other;
                for (const auto& v : votes)
                    if (v.first != humanType && std::find(buddyTypes.begin(), buddyTypes.end(), v.first) == buddyTypes.end()) other.push_back(v);
                std::sort(other.begin(), other.end(), [](const auto& a, const auto& b) { return a.second > b.second; });
                size_t added = 0;
                for (const auto& v : other)
                    for (const SpawnerInfo& s : all)
                        if (isHumanSpawner(s, v.first)) { out.push_back(s); ++added; }
                TO1_LOG("[coop] no usable enemy spawner -- %zu other human NPC spawner candidates in %zu other type(s) (%zu companion type(s) left out)\n",
                    added, other.size(), buddyTypes.size());
            }
            if (!usableCount()) {
                TO1_LOG("[coop] no usable NPC spawner here -- the partner's character can't be shown in this area\n");
                // M3.107: what this area has, once per set of loaded levels (for finding spawners
                // in safe areas): every spawner that looks like a character
                static size_t s_loggedFor = ~size_t(0);
                size_t key = all.size();
                for (const SpawnerInfo& s : all) key = key * 31 + static_cast<size_t>(s.sid);
                if (key != s_loggedFor) {
                    s_loggedFor = key;
                    int n = 0;
                    for (const SpawnerInfo& s : all) {
                        if (!LooksLikeCharacter(s) || s.name.rfind("cp-", 0) == 0 || s.name.rfind("obj-", 0) == 0) continue;
                        if (++n > 80) { TO1_LOG("[coop]   ... (more not listed)\n"); break; }
                        TO1_LOG("[coop]   area spawner: \"%s\" type %016llX art \"%s\"%s\n", s.name.c_str(),
                            static_cast<unsigned long long>(s.type), s.art.c_str(), IsBadSpawner(s.sid) ? " (its copy vanished)" : "");
                    }
                    TO1_LOG("[coop]   %d character spawner(s) listed of %zu spawners loaded\n", n, all.size());
                }
            }
        }

        // ---------------------------------------------------------------- guest save block
        // A joined partner plays the HOST's chapter, so any save it writes would overwrite its own
        // campaign progress. Every save request (checkpoints, manual saves, settings) runs through
        // exe 0x141e38290(req): it starts the writer on [req+0x108], waits for it, and returns the
        // writer's status ([[req+0x108]+0x14], 0 = OK, negative = SCE error). While blocked, the
        // writer is never started: the status is set to 0 and 0 returned, so the game carries on
        // as after a normal save. Runs on the save thread, hence the atomics.
        constexpr uint32_t kRvaSaveRequest = 0x1E38290;
        SafetyHookInline g_hkSaveRequest;
        std::atomic<bool> g_blockSaves{ false };
        std::atomic<int>  g_savesBlocked{ 0 };
        bool g_testBlockSaves = false;                     // Shift+F10, for solo testing

        uint32_t __fastcall hk_SaveRequest(uintptr_t req)
        {
            if (g_blockSaves.load(std::memory_order_relaxed)) {
                int slot = -1;
                SafeRead(req + 0x14, &slot, 4);
                const uintptr_t writer = ReadPtr(req + 0x108);
                if (writer) {
                    uint32_t ok = 0;
                    if (Readable(writer + 0x14, 4, true)) memcpy(reinterpret_cast<void*>(writer + 0x14), &ok, 4);
                }
                g_savesBlocked.fetch_add(1, std::memory_order_relaxed);
                TO1_LOG("[coop] save blocked (slot %d) -- saving is off (guest or test session), your own save is untouched\n", slot);
                return 0;
            }
            return g_hkSaveRequest.unsafe_fastcall<uint32_t>(req);
        }

        void InstallSaveBlock()
        {
            static const uint8_t kExpect[16] = { 0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x48, 0x8B, 0xD9, 0x48, 0x8B, 0x89, 0x08, 0x01, 0x00, 0x00 };
            const uintptr_t f = g_base + kRvaSaveRequest;
            if (!Readable(f, sizeof(kExpect)) || memcmp(reinterpret_cast<const void*>(f), kExpect, sizeof(kExpect)) != 0) {
                TO1_LOG("[coop] save block NOT installed: save function prologue differs (other game build?)\n");
                return;
            }
            g_hkSaveRequest = safetyhook::create_inline(reinterpret_cast<void*>(f), reinterpret_cast<void*>(hk_SaveRequest));
            TO1_LOG("[coop] save block hook %s\n", g_hkSaveRequest ? "installed" : "FAILED");
        }

        // ---------------------------------------------------------------- No Return co-op (M3.123)
        // The host's run, from NEVT_COOP_NRRUN (partner side). The seed hook below gives the
        // partner's next new run this seed while joined.
        std::atomic<uint32_t> g_nrHostSeed{ 0 };
        // M3.134: the host's run as last told (see "the run manager" below)
        struct NrHost { bool have = false; float at = -100.0f; CoopNrRunEvent e{}; } g_nrHost;
        StringId64 CurrentWorld();                         // below (No Return discovery)

        // ---------------------------------------------------------------- No Return seed (NR1c)
        // The run's random numbers come from one state object (exe 0x144162cd0, build 4188655):
        // the primary seed sits at +0x72CC (rogue-get-primary-seed reads it, unless a custom
        // run's override seed is active), and per-category generators (0x150-byte entries at
        // +0x72F0, count +0x7300) are seeded from it. Both setters below are what the
        // rogue-set-prng-seed / rogue-set-prng-category-seed natives call.
        //  - Every call is logged with the caller, to see when a new run picks its seed.
        //  - nr_seed=<hex> in tlou2-coop.ini (test only) replaces the seed the game sets: does
        //    the same seed give the same encounter board and factions? (co-op idea: the joined
        //    player's run uses the host's seed)
        constexpr uint32_t kRvaRogueSetSeed = 0x104BF60;           // (state*, u32 seed)
        constexpr uint32_t kRvaRogueSetCategorySeed = 0x104BE60;   // (state*, u64 category, u32 seed)
        SafetyHookInline g_hkRogueSetSeed, g_hkRogueSetCategorySeed;
        std::atomic<int> g_seedLogs{ 0 }, g_catLogs{ 0 };

        uint64_t __fastcall hk_RogueSetSeed(uintptr_t state, uint32_t seed)
        {
            const unsigned long long caller = reinterpret_cast<uintptr_t>(_ReturnAddress()) - g_base;
            uint32_t use = seed;
            const char* why = nullptr;
            const uint32_t hostSeed = g_nrHostSeed.load(std::memory_order_relaxed);
            if (g_cfg.nrSeed) { use = g_cfg.nrSeed; why = "nr_seed"; }
            // M3.123: joined to a host playing No Return -> our new run is the host's run
            else if (hostSeed && net::session::IsConnected() && !net::session::IsHost()) { use = hostSeed; why = "the host's run seed"; }
            if (g_seedLogs.fetch_add(1) < 60) {
                if (use != seed) TO1_LOG("[nr] seed set %08X -> replaced by %s %08X (from exe+%llX)\n", seed, why, use, caller);
                else TO1_LOG("[nr] seed set %08X (from exe+%llX)\n", seed, caller);
            }
            return g_hkRogueSetSeed.unsafe_fastcall<uint64_t>(state, use);
        }

        uint64_t __fastcall hk_RogueSetCategorySeed(uintptr_t state, uint64_t category, uint32_t seed)
        {
            if (g_catLogs.fetch_add(1) < 200)
                TO1_LOG("[nr] category seed %016llX = %08X (from exe+%llX)\n", static_cast<unsigned long long>(category), seed,
                    static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(_ReturnAddress()) - g_base));
            return g_hkRogueSetCategorySeed.unsafe_fastcall<uint64_t>(state, category, seed);
        }

        void InstallRogueSeedHooks()
        {
            static const uint8_t kSeed[10] = { 0x48, 0x89, 0x5C, 0x24, 0x08, 0x57, 0x48, 0x83, 0xEC, 0x20 };
            static const uint8_t kCat[15] = { 0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10, 0x57, 0x48, 0x83, 0xEC, 0x30 };
            const uintptr_t s = g_base + kRvaRogueSetSeed, c = g_base + kRvaRogueSetCategorySeed;
            if (Readable(s, sizeof(kSeed)) && memcmp(reinterpret_cast<const void*>(s), kSeed, sizeof(kSeed)) == 0)
                g_hkRogueSetSeed = safetyhook::create_inline(reinterpret_cast<void*>(s), reinterpret_cast<void*>(hk_RogueSetSeed));
            if (Readable(c, sizeof(kCat)) && memcmp(reinterpret_cast<const void*>(c), kCat, sizeof(kCat)) == 0)
                g_hkRogueSetCategorySeed = safetyhook::create_inline(reinterpret_cast<void*>(c), reinterpret_cast<void*>(hk_RogueSetCategorySeed));
            TO1_LOG("[nr] seed hooks: primary %s, category %s; nr_seed %s%08X\n",
                g_hkRogueSetSeed ? "installed" : "NOT installed", g_hkRogueSetCategorySeed ? "installed" : "NOT installed",
                g_cfg.nrSeed ? "= " : "off ", g_cfg.nrSeed);
        }

        // ---------------------------------------------------------------- session control
        enum class Want { None, Host, Join };

        float g_lastSpawnTry = -100.0f;
        int   g_spawnFails = 0;
        bool  g_spawnWaitingForLevel = false;              // M3.116: the last try found only inactive spawners
        float g_clock = 0.0f;
        bool  g_hooksOn = false;
        std::atomic<bool> g_cutscenePlaying{ false };     // M3.98: a cutscene plays on our screen (TickCutsceneCollision)
        std::atomic<bool> g_sceneHide{ false };           // M3.113: a short scripted scene (animated camera) plays here
        // M3.114: a cutscene or an animated camera (in combat too) is on now / last ended / last
        // started -- a loading screen right after one is the story moving on, not a restart
        bool  g_sceneNow = false;
        float g_lastSceneEndAt = -100.0f, g_lastSceneStartAt = -100.0f;
        // M3.105 cutscene hold (TickCutsceneHold): our cutscene is paused at its start until the
        // partner's starts too; and the partner's chapter part / cutscene (NEVT_COOP_PART)
        bool g_cutHoldActive = false;
        struct PartnerPart { bool known = false; float at = -100.0f; StringId64 node = 0; uint64_t cin = 0; } g_partnerPart;

        // M3.103: a spawner whose partner copy vanished right after the spawn (M3.102 test:
        // "npc-res-store-reinf-2" in Hillcrest -- every copy gone within 10 ms, a new try every
        // 3 s, the 0.2 s spawn each time = steady stutter, and nobody saw the other). It is not
        // used again; the list is forgotten after 2 minutes (levels change).
        StringId64 g_lastSpawnSpawner = 0;
        std::string g_lastSpawnName;
        float      g_lastSpawnAt = -100.0f;
        // M3.110: no usable spawner here -> no new try for 30 s unless the loaded levels change
        // (each try reads every spawner: a ~0.2 s hitch)
        float      g_noSpawnerAt = -100.0f;
        size_t     g_noSpawnerLevels = 0;
        // M3.111: the pop-up saying so -- once per set of loaded levels, at most every 2 minutes
        float      g_noSpawnerFlashAt = -1000.0f;
        size_t     g_noSpawnerFlashLevels = 0;
        float      g_badSpawnersSince = -100.0f;          // (g_badSpawners / IsBadSpawner: above PuppetSpawnerCandidates)

        // A freshly spawned partner copy (co-op partner or the F10 test copy) flickers for its first
        // ~12 s -- its pelvis is bent for single frames after the animation is done, then it settles
        // by itself (its placement and finished animation are steady; cause not pinned down). The
        // copy stays invisible until that is over: the partner just appears a few seconds later.
        constexpr float kCopyHideSeconds = 15.0f;
        constexpr bool  kHideNewCopies = false;     // switched off for now (user, 2026-11-29)
        struct HiddenCopy { StringId64 npc; float until; };
        std::vector<HiddenCopy> g_hiddenCopies;

        void HideNewCopy(StringId64 npc)
        {
            ENTITY::SET_VISIBLE(npc, false);
            g_hiddenCopies.push_back({ npc, g_clock + kCopyHideSeconds });
            TO1_LOG("[coop] new copy %016llX hidden for %.0f s while it settles\n", static_cast<unsigned long long>(npc), kCopyHideSeconds);
        }

        void TickHiddenCopies()
        {
            for (size_t i = 0; i < g_hiddenCopies.size();) {
                const HiddenCopy& h = g_hiddenCopies[i];
                if (!ENTITY::DOES_EXIST(h.npc)) { g_hiddenCopies.erase(g_hiddenCopies.begin() + i); continue; }
                if (g_clock >= h.until) {
                    ENTITY::SET_VISIBLE(h.npc, true);
                    TO1_LOG("[coop] copy %016llX shown\n", static_cast<unsigned long long>(h.npc));
                    g_hiddenCopies.erase(g_hiddenCopies.begin() + i);
                    continue;
                }
                ++i;
            }
        }
        int   g_guestOwnDifficulty = -1;               // our difficulty before matching the host's
        float g_nextBeacon = 0.0f;
        void Flash(const char* msg);
        extern char  g_flash[160];
        extern float g_flashUntil;
        void BeginSteamSearch();
        bool     g_searching = false;                      // F8: looking for a hosting friend (Steam friend lobby, below)
        uint64_t g_joinTarget = 0;                         // M3.85: StartSession(Join) joins this friend directly

        void EnsureLocalIdentity()
        {
            // "Player" (the default) -> the Steam name, so the partner sees who they joined.
            const bool useSteamName = (g_cfg.name == "Player") && net::steam::Available();
            net::session::SetLocalName(useSteamName ? net::steam::MyName() : g_cfg.name.c_str());

            std::string look = g_cfg.look;
            if (look == "auto") {
                // The current story day says whose day it is (see LocalCharacterLook).
                look = coop::LocalCharacterLook();
                TO1_LOG("[coop] auto look -> \"%s\"\n", look.c_str());
            }
            net::session::SetLocalLook(look.c_str());
        }

        void StartSession(Want w)
        {
            // Hosting needs a loaded game (the host decides where everyone plays). Joining works
            // from the main menu too: the host's NEVT_COOP_WHERE then loads its story task.
            if (w == Want::Host && !ENTITY::DOES_EXIST(SID("player"))) {
                TO1_LOG("[coop] host ignored: load into the campaign first\n");
                Flash("Load into the campaign first, then press F7 to host");
                return;
            }
            EnsureLocalIdentity();
            if (!g_hooksOn) { net::hooks::InstallCoopHooks(); g_hooksOn = true; }
            multiplayer = true;
            g_spawnFails = 0;
            coop::enemies::Reset(); coop::logshare::Reset();
            coop::world::Reset();
            g_lastSpawnTry = -100.0f;
            g_badSpawners.clear();
            g_lastSpawnSpawner = 0;

            if (w == Want::Host) {
                TO1_LOG("[coop] F7: hosting (Steam friends + UDP 7777)\n");
                net::session::HostGame();
                g_nextBeacon = 0.0f;
                Flash(net::steam::Available() ? "Hosting - your friend presses Insert and picks Join a friend"
                                              : "Hosting on UDP 7777 (Steam unavailable)");
            }
            else if (g_joinTarget) {                        // M3.85: picked in the menu's join list
                const uint64_t to = g_joinTarget;
                g_joinTarget = 0;
                g_searching = false;
                char line[160];
                snprintf(line, sizeof(line), "Joining %s...", net::steam::FriendName(to));
                Flash(line);
                TO1_LOG("[coop] menu: joining Steam friend %s\n", net::steam::FriendName(to));
                net::session::JoinGameSteam(to);
            }
            else if (!g_cfg.joinIp.empty()) {
                TO1_LOG("[coop] F8: joining %s:7777\n", g_cfg.joinIp.c_str());
                net::session::JoinGame(g_cfg.joinIp.c_str());
                Flash("Joining by IP...");
            }
            else {
                BeginSteamSearch();
            }
        }

        // ---------------------------------------------------------------- "join where the host is"
        // The current story task, read off task-get-current's object (offsets from the task
        // probe, build 4188655): task+0x08 = task name, [task+0x120]+0x08 = parent node,
        // [task+0x120]+0x48 = the day's display name ("Ellie Day 2", "Abby Day 1", ...).
        // task-play-debug!(node, task, 0) loads exactly that task, from the menu or in game.
        struct TaskId { StringId64 node = 0, task = 0, day = 0; };

        bool CurrentTask(TaskId& out)
        {
            const uintptr_t t = static_cast<uintptr_t>(DC::Call<"task-get-current">());
            if (!PlausiblePtr(t)) return false;
            uint64_t task = 0;
            if (!SafeRead(t + 0x08, &task, 8) || !task) return false;
            const uintptr_t node = ReadPtr(t + 0x120);
            uint64_t nodeName = 0, day = 0;
            if (!node || !SafeRead(node + 0x08, &nodeName, 8) || !nodeName) return false;
            SafeRead(node + 0x48, &day, 8);
            out = { nodeName, task, day };
            return true;
        }

        void TeleportPlayer(const Vector3& p, const Quaternion& q)
        {
            DC::Call<"send-event">(SID("teleport-player"), SID("player"),
                MEMORY::NEW_BOXED_VALUE(BoxedValueType::kBoundFrame, MEMORY::ALLOC_BOUND_FRAME(p, q)));
        }

        // Are we in No Return? (looked up twice a second; kept while a loading screen has no task)
        bool InNoReturn()
        {
            static bool s_in = false;
            static float s_at = -100.0f;
            if (g_clock - s_at > 0.5f || g_clock < s_at) {
                s_at = g_clock;
                if (const StringId64 w = CurrentWorld()) s_in = w == SID("world-rogue");
            }
            return s_in;
        }

        // Host: every 2 s while a partner is connected.
        float g_nextWhere = 0.0f;

        // The host's "life": +1 whenever its player is recreated (death -> checkpoint restart,
        // a reload, a restart). Seen as a new player process, or as the player leaving the Death
        // state. The partner reloads with the host when it changes (OnWhere / TickWhereClient).
        uint32_t  g_hostLife = 0;
        uintptr_t g_hostProc = 0;
        bool      g_hostWasDead = false;

        // M2.8 counted the "Death" player state and every player-process change, and both flicker
        // in normal play (8 false "lives" in 80 s, each one reloading the partner). Only two
        // solid signals count now:
        //  - a real death: health 0 for at least 0.5 s, then alive again;
        //  - a real reload: a new player process AND the position jumped > 15 m at that moment.
        float   g_hostDeadSince = -1.0f;
        Vector3 g_hostLastPos{};
        uint64_t g_hostShortGoneAtMs = 0;              // host player came back after a short gap
        uint64_t g_puppetLostAtMs = 0;                 // our partner copy vanished with the level

        // After the host's world went back to a checkpoint, the partner's game still runs the
        // old fight until our "reload" reaches it: kills, damage and hits from it would land on
        // the fresh enemies (M3.59 test: a partner execution killed a respawned enemy 2.7 s
        // after the restart). Their enemy events are ignored this long.
        constexpr uint64_t kRestartFenceMs = 6000;
        uint64_t g_restartFenceUntilMs = 0;

        void BumpHostLife(const char* why)
        {
            static float s_lastBump = -100.0f;              // one count per event, even if several signals fire
            if (g_clock - s_lastBump <= 5.0f) return;
            s_lastBump = g_clock;
            // M3.134: No Return has no checkpoints; each load is the way into / out of an encounter
            if (InNoReturn()) { TO1_LOG("[nr] host player %s -> an encounter / hideout load, not a restart\n", why); return; }
            g_restartFenceUntilMs = GetTickCount64() + kRestartFenceMs;
            ++g_hostLife;
            g_nextWhere = 0.0f;                          // tell the partner right away
            coop::world::OnHostWorldReset();             // taken pickups / opened doors since the checkpoint are back
            TO1_LOG("[coop] host %s -> life %u\n", why, g_hostLife);
        }

        void TrackHostLife()
        {
            const uintptr_t proc = static_cast<uintptr_t>(DcManager::LookupObject(SID("player")));

            // "Restart Encounter" / "Restart from Checkpoint" from the pause menu (and any reload)
            // runs a loading screen: the player is gone for a moment and comes back, often at
            // nearly the same spot, so the 15 m jump test below misses it. Count a player that was
            // SEEN missing for at least 0.7 s and is back. (Real time, and only gaps we watched
            // start: a frozen game while tabbed out never shows a missing player.)
            // M3.59 test: the game barely ticks during that loading screen, so a restart showed
            // the player missing for only 0.4 s. A short gap counts too when our copy of the
            // partner vanished with the level within 3 s of it (OnPartnerPuppetLostWithLevel) --
            // the two together only happen on a reload.
            static uint64_t s_goneSinceMs = 0;
            static bool     s_hadPlayer = false;
            const uint64_t nowMs = GetTickCount64();
            if (!proc) {
                if (s_hadPlayer && !s_goneSinceMs) s_goneSinceMs = nowMs ? nowMs : 1;
                return;
            }
            uint64_t goneMs = 0;
            if (s_goneSinceMs) {
                goneMs = nowMs - s_goneSinceMs;
                s_goneSinceMs = 0;
                if (goneMs >= 150) {
                    g_hostShortGoneAtMs = nowMs;
                    TO1_LOG("[coop] host player was gone for %.2f s\n", goneMs / 1000.0);
                }
            }
            s_hadPlayer = true;

            const Vector3 pos = LOCATOR::GET_TRANSFORM(SID("player")).Position;
            const int hp = PLAYER::GET_HEALTH();

            const char* why = nullptr;
            if (goneMs >= 700) why = "restarted / reloaded (loading screen)";
            else if (goneMs >= 150 && g_puppetLostAtMs && nowMs - g_puppetLostAtMs < 3000)
                why = "restarted / reloaded (player gone + partner copy unloaded)";
            if (hp <= 0) {
                if (g_hostDeadSince < 0.0f) g_hostDeadSince = g_clock;
                if (g_clock - g_hostDeadSince >= 0.5f) g_hostWasDead = true;
            }
            else {
                g_hostDeadSince = -1.0f;
                if (g_hostWasDead) { g_hostWasDead = false; if (!why) why = "died and respawned"; }
            }
            if (g_hostProc && proc != g_hostProc) {
                const float dx = pos.x - g_hostLastPos.x, dy = pos.y - g_hostLastPos.y, dz = pos.z - g_hostLastPos.z;
                const float jump = std::sqrt(dx * dx + dy * dy + dz * dz);
                // (The lookup hands out a different process pointer many times a second in
                // normal play, so only a real jump is worth a log line.)
                if (jump > 15.0f) {
                    if (!why) why = "reloaded (new player, moved far)";
                    TO1_LOG("[coop] host player process changed and moved %.1f m\n", jump);
                }
            }
            g_hostProc = proc;
            g_hostLastPos = pos;

            // M3.114 (M3.113 test: life 1 -> 4 in five minutes, each time the partner reloaded
            // our task -- its cutscenes were cut short and once it was sent back a part): the
            // game also runs a loading screen / swaps the player when the story moves on -- right
            // after a cutscene or a scripted scene (animated camera), or just before the next
            // cutscene. Such a gap is not a restart. Dying still counts at once; any other gap
            // waits 2.5 s and is dropped if a cutscene or scene starts meanwhile.
            static const char* s_pendingWhy = nullptr;
            static float s_pendingAt = 0.0f;
            const bool died = why && std::strcmp(why, "died and respawned") == 0;
            if (why && !died) {
                if (g_sceneNow || g_clock - g_lastSceneEndAt < 8.0f) {
                    TO1_LOG("[coop] host player %s -- but %s -> the story moving on, not a restart\n", why,
                        g_sceneNow ? "a cutscene / scripted scene is on" : "right after a cutscene / scripted scene");
                }
                else { s_pendingWhy = why; s_pendingAt = g_clock; }
                why = nullptr;
            }
            if (s_pendingWhy && g_clock - s_pendingAt >= 2.5f) {
                if (g_sceneNow || g_lastSceneStartAt >= s_pendingAt)
                    TO1_LOG("[coop] host player %s -- a cutscene / scripted scene started right after -> the story moving on, not a restart\n", s_pendingWhy);
                else
                    BumpHostLife(s_pendingWhy);
                s_pendingWhy = nullptr;
            }
            if (why) BumpHostLife(why);
        }

        // ---- M3.134: the No Return run manager ------------------------------------------------
        // (user: "look through no return and fix everything". M3.132 test: the joined player had WLF,
        // the host infected, other spawn spots, another start time.) The game's scripts, read from
        // bin.psarc, show how an encounter really starts. The board only says
        //     broadcast-event('player-next-task, index)
        // and ss-encounter-manager-1 (state "respite") does the rest: the encounter-index stat, the
        // faction for the wave manager, the layout, the modifiers, the save, the load, and its own
        // state "encounter", which also runs the end of the encounter. M3.128 - M3.133 only did the
        // load, so the encounter was "not in the run": default faction and layout, unseeded waves, a
        // random loadout, no way on. Now the joined player's game gets the same event.
        // The board itself comes from the seed AND from what each player has unlocked (modes,
        // bosses, factions), so the same seed can still give two boards: the host sends the picked
        // encounter's own fields and they are written into our run at that place first. The number of
        // finished encounters (it sets the wave strength) is the host's too.
        constexpr StringId64 kNrEnc = SID("ss-encounter-manager-1");
        constexpr StringId64 kNrKeys[kNrFields] = { SID("task"), SID("subtask"), SID("id"), SID("mode"),
            SID("encounter-master-seed"), SID("layout"), SID("faction-enum"), SID("buddy") };
        constexpr const char* kNrKeyNames[kNrFields] = { "task", "subtask", "id", "mode", "seed", "layout", "faction", "buddy" };
        constexpr int kNrBuddy = 7;

        int  NrStat(StringId64 name) { return static_cast<int>(DC::Call<"stat-value?">(name)); }
        void NrSetStat(StringId64 name, int v) { DC::Call<"set-svar-value">(name, static_cast<uint64_t>(static_cast<uint32_t>(v))); }

        uintptr_t ScriptFunctionSlot(StringId64 sid);
        bool InExeCode(uintptr_t a);

        // Every native used here, checked once: without one of them (another game build) the joined
        // player has to pick on the board, as before.
        bool NrReady()
        {
            static int s_state = -1;
            if (s_state >= 0) return s_state == 1;
            static constexpr const char* kNeed[] = { "broadcast-event", "send-event", "new-boxed-value", "get-script-state",
                "force-state-change", "get-symbol", "get-int32", "set-int32", "darray-count", "darray-at", "darray-create",
                "darray-append", "ddict-get", "ddict-set", "ddict-remove", "ddict-is-valid?", "stat-value?", "set-svar-value",
                "rogue-get-run-structure", "rogue-player-in-hub?" };
            int missing = 0;
            for (const char* n : kNeed)
                if (!InExeCode(ScriptFunctionSlot(ToStringId64(n)))) { ++missing; TO1_LOG("[nr] the game function %s is not there\n", n); }
            s_state = missing ? 0 : 1;
            TO1_LOG("[nr] run manager: %s\n", missing ? "OFF (game functions missing)" : "ready");
            return s_state == 1;
        }

        // A boxed script value: the value at +0, its type (u16) at +12.
        struct NrBox { uint8_t type = 0; uint64_t v = 0; };
        NrBox NrUnbox(uint64_t boxed)
        {
            NrBox b;
            uint16_t type = 0; uint64_t v = 0;
            if (!PlausiblePtr(boxed) || !SafeRead(boxed, &v, 8) || !SafeRead(boxed + 12, &type, 2)) return b;
            if (type < 1 || type > 7 || type == 6) return b;       // bool, ints, pointer, symbol
            b.type = static_cast<uint8_t>(type);
            b.v = type == 1 ? (v & 0xFF) : type <= 3 ? (v & 0xFFFFFFFFull) : v;
            return b;
        }

        // The run's list of encounters, and the data (a "ddict") of the one at an index.
        uint64_t NrEncounterAt(uint64_t run, int index)
        {
            if (!run || run == ~0ull || index < 0) return 0;
            if (index >= static_cast<int>(DC::Call<"darray-count">(run))) return 0;
            const NrBox b = NrUnbox(DC::Call<"darray-at">(run, static_cast<uint64_t>(index)));
            if (b.type != 7 && b.type != 5 && b.type != 4) return 0;
            return (DC::Call<"ddict-is-valid?">(b.v) & 0xFF) ? b.v : 0;
        }
        uint64_t NrManagerRun() { return DC::Call<"get-symbol">(SID("darray-run-structure"), kNrEnc); }

        int NrSkulls(uint64_t enc, NetSid64 out[kNrSkulls])
        {
            const NrBox list = NrUnbox(DC::Call<"ddict-get">(enc, SID("skulls")));
            if (!list.type || !list.v) return 0;
            const int n = (std::min)(static_cast<int>(DC::Call<"darray-count">(list.v)), kNrSkulls);
            int got = 0;
            for (int i = 0; i < n; ++i) {
                const NrBox b = NrUnbox(DC::Call<"darray-at">(list.v, static_cast<uint64_t>(i)));
                if (b.type && b.v) out[got++] = b.v;
            }
            return got;
        }

        // Each mode's own manager: the countdown to a wave runs in it, one step a second.
        struct NrMode { const char* name; StringId64 ent[2]; StringId64 prep, prepCd, active, activeCd, recovery, recoveryCd, done; };
        constexpr NrMode kNrModes[] = {
            { "assault", { SID("ss-assault-manager-1"), SID("ss-assault-manager") }, SID("assault-preparation"), SID("assault-time-countdown"),
              SID("assault-wave-active"), 0, SID("assault-recovery-phase"), SID("assault-recovery-time-countdown"), SID("assault-complete-success") },
            { "hunted", { SID("ss-survival-manager-1"), SID("ss-survival-manager") }, SID("survival-preparation"), SID("survival-time-countdown"),
              SID("survival-wave-active"), SID("survival-time-countdown"), 0, 0, SID("survival-complete-success") },
            { "holdout", { SID("ss-siege-manager-1"), SID("ss-siege-manager") }, SID("siege-preparation"), SID("siege-time-countdown"),
              SID("siege-wave-active"), 0, SID("siege-recovery-phase"), SID("siege-recovery-time-countdown"), SID("siege-complete-success") },
            { "hard assault", { SID("ss-hard-assault-manager-1"), SID("ss-hard-assault-manager") }, SID("preparation"), SID("hard-assault-time-countdown"),
              SID("wave-active"), 0, 0, 0, SID("wrap-up") },
            { "capture", { SID("ss-capture-manager-1"), SID("ss-capture-manager") }, SID("capture-preparation"), 0,
              SID("capture-active"), 0, 0, 0, SID("capture-complete-success") },
        };
        struct NrPhase { int mode = -1; int phase = kNrPhaseNone; int wave = 0; int count = 0; StringId64 ent = 0; StringId64 cd = 0; };

        NrPhase NrCurrentPhase()
        {
            NrPhase r;
            for (int m = 0; m < static_cast<int>(std::size(kNrModes)); ++m) {
                const NrMode& k = kNrModes[m];
                for (StringId64 ent : k.ent) {
                    const StringId64 st = DC::Call<"get-script-state">(ent);
                    if (!st || st == ~0ull) continue;
                    if (st == k.prep) { r.phase = kNrPhasePrep; r.cd = k.prepCd; }
                    else if (st == k.active) { r.phase = kNrPhaseWave; r.cd = k.activeCd; }
                    else if (k.recovery && st == k.recovery) { r.phase = kNrPhaseRecovery; r.cd = k.recoveryCd; }
                    else if (st == k.done) r.phase = kNrPhaseDone;
                    else continue;
                    r.mode = m; r.ent = ent;
                    r.wave = static_cast<int>(DC::Call<"get-int32">(SID("current-wave-num"), ent));
                    if (r.cd) r.count = static_cast<int>(DC::Call<"get-int32">(r.cd, ent));
                    return r;
                }
            }
            return r;
        }
        // One number for "how far along": before wave 1 = 0, wave 1 = 1, the break after it = 2, ...
        int NrProgress(int phase, int wave)
        {
            switch (phase) {
            case kNrPhasePrep:     return 0;
            case kNrPhaseWave:     return (std::max)(wave * 2 - 1, 1);
            case kNrPhaseRecovery: return (std::max)(wave * 2, 2);
            case kNrPhaseDone:     return 1000;
            default:               return -1;
            }
        }

        // New place in the run: the old encounter's enemy pairs, tries and taken items are over.
        void NrPlaceChanged(const TaskId& cur)
        {
            static StringId64 s_node = 0, s_task = 0;
            if (cur.node == s_node && cur.task == s_task) return;
            const bool first = !s_task;
            s_node = cur.node; s_task = cur.task;
            if (first) return;
            coop::enemies::Reset();
            coop::world::Reset();
            TO1_LOG("[nr] new place in the run -> enemy and item sync start fresh\n");
        }

        // Host: the run, the pick and the wave countdown -- twice a second, and at once on a pick.
        void TickNrHost()
        {
            if (!InNoReturn() || !NrReady()) return;
            static float s_check = -100.0f, s_sent = -100.0f;
            static StringId64 s_state = 0;
            if (g_clock - s_check < 0.1f) return;
            s_check = g_clock;
            TaskId id;
            if (!ENTITY::DOES_EXIST(SID("player")) || !CurrentTask(id) || CurrentWorld() != SID("world-rogue")) return;
            NrPlaceChanged(id);
            const StringId64 state = DC::Call<"get-script-state">(kNrEnc);
            const bool changed = state != s_state;
            if (changed) {
                s_state = state;
                TO1_LOG("[nr] our run manager: %016llX \"%s\"\n", static_cast<unsigned long long>(state), SidName(state) ? SidName(state) : "?");
            }
            if (!changed && g_clock - s_sent < 0.5f) return;
            s_sent = g_clock;
            CoopNrRunEvent r{};
            r.seed = static_cast<uint32_t>(DC::Call<"rogue-get-primary-seed">());
            r.character = static_cast<uint32_t>(DC::Call<"rogue-get-player-character">());
            r.look = DC::Call<"rogue-get-player-character-look">();
            if (id.node == SID("t2r-hub-proto")) r.flags |= kNrInHub;
            if (state == SID("encounter")) r.flags |= kNrPicked;
            if (state == SID("encounter-fail") || state == SID("wait-for-post-flow-run-complete")) r.flags |= kNrRunEnded;
            const int index = NrStat(SID("encounter-index"));
            r.index = static_cast<uint8_t>(index);
            r.depth = static_cast<uint8_t>(NrStat(SID("encounter-depth")));
            r.completed = static_cast<uint32_t>(NrStat(SID("completed-encounters")));
            if (r.flags & kNrPicked) {
                if (const uint64_t enc = NrEncounterAt(NrManagerRun(), index)) {
                    for (int i = 0; i < kNrFields; ++i) {
                        const NrBox b = NrUnbox(DC::Call<"ddict-get">(enc, kNrKeys[i]));
                        r.fieldType[i] = b.type; r.field[i] = b.v;
                    }
                    r.skullCount = static_cast<uint8_t>(NrSkulls(enc, r.skulls));
                }
                else r.flags &= ~kNrPicked;
            }
            const NrPhase ph = NrCurrentPhase();
            r.mode = static_cast<uint8_t>(ph.mode + 1);
            r.phase = static_cast<uint8_t>(ph.phase);
            r.wave = static_cast<uint8_t>(ph.wave);
            r.countdown = static_cast<int16_t>((std::max)(-1, (std::min)(ph.count, 30000)));
            net::session::SendEvent(NEVT_COOP_NRRUN, r);

            static uint32_t s_seedLogged = 0;
            if (r.seed != s_seedLogged) {
                s_seedLogged = r.seed;
                TO1_LOG("[nr] our No Return run: seed %08X, character %u (look %016llX \"%s\") -> sent to the partner\n", r.seed, r.character,
                    static_cast<unsigned long long>(r.look), SidName(r.look) ? SidName(r.look) : "?");
            }
            if (changed && (r.flags & kNrPicked))
                TO1_LOG("[nr] we picked encounter %d (finished %u): task %016llX / %016llX, seed %08llX, layout %llu, faction %llu, %u modifier(s) -> told the partner\n",
                    index, r.depth, static_cast<unsigned long long>(r.field[0]), static_cast<unsigned long long>(r.field[1]),
                    static_cast<unsigned long long>(r.field[4]), static_cast<unsigned long long>(r.field[5]),
                    static_cast<unsigned long long>(r.field[6]), r.skullCount);
            static int s_ph = -1;
            const int phKey = ph.mode * 100000 + ph.phase * 1000 + ph.wave;
            if (phKey != s_ph) {
                s_ph = phKey;
                TO1_LOG("[nr] our encounter: %s, phase %d, wave %d, countdown %d\n", ph.mode < 0 ? "-" : kNrModes[ph.mode].name, ph.phase, ph.wave, ph.count);
            }
        }

        // Joined player: write the host's encounter into our run at its place, where ours differs.
        bool NrCopyHostEncounter(const CoopNrRunEvent& h)
        {
            const uint64_t a = NrEncounterAt(NrManagerRun(), h.index);
            const uint64_t b = NrEncounterAt(DC::Call<"rogue-get-run-structure">(), h.index);
            if (!a) { TO1_LOG("[nr] follow: our run has no encounter %u\n", h.index); return false; }
            for (uint64_t enc : { a, b }) {
                if (!enc) continue;
                for (int i = 0; i < kNrFields; ++i) {
                    const NrBox ours = NrUnbox(DC::Call<"ddict-get">(enc, kNrKeys[i]));
                    if (!h.fieldType[i]) {
                        if (i == kNrBuddy && ours.type) {
                            DC::Call<"ddict-remove">(enc, kNrKeys[i]);
                            TO1_LOG("[nr] follow: our encounter %u had a buddy, the host's has none -> removed\n", h.index);
                        }
                        continue;
                    }
                    if (ours.type && ours.v == h.field[i]) continue;
                    DC::Call<"ddict-set">(enc, kNrKeys[i], MEMORY::NEW_BOXED_VALUE(static_cast<BoxedValueType>(h.fieldType[i]), h.field[i]));
                    const NrBox now = NrUnbox(DC::Call<"ddict-get">(enc, kNrKeys[i]));
                    TO1_LOG("[nr] follow: our encounter %u %s %llX -> the host's %llX%s\n", h.index, kNrKeyNames[i],
                        static_cast<unsigned long long>(ours.v), static_cast<unsigned long long>(h.field[i]), now.v == h.field[i] ? "" : "  (NOT taken)");
                    if (now.v != h.field[i]) return false;
                }
                // the modifiers ("skulls") and gambits of the encounter
                NetSid64 mine[kNrSkulls] = {};
                const int n = NrSkulls(enc, mine);
                const int hn = (std::min)(static_cast<int>(h.skullCount), kNrSkulls);
                bool same = n == hn;
                for (int i = 0; same && i < n; ++i) same = mine[i] == h.skulls[i];
                if (!same) {
                    const uint64_t list = DC::Call<"darray-create">(kNrEnc, 0xFFFFFFFFull, 0ull);
                    for (int i = 0; i < hn; ++i)
                        DC::Call<"darray-append">(list, MEMORY::NEW_BOXED_VALUE(BoxedValueType::kSymbol, static_cast<uint64_t>(h.skulls[i])), 0ull);
                    DC::Call<"ddict-set">(enc, SID("skulls"), MEMORY::NEW_BOXED_VALUE(BoxedValueType::kSymbol, list));
                    TO1_LOG("[nr] follow: our encounter %u had %d modifier(s) -> the host's %d\n", h.index, n, hn);
                }
                if (b == a) break;                         // one shared object
            }
            return true;
        }

        // Joined player, in the same encounter as the host: our countdown to the next wave is the
        // host's, so the waves come at the same moment (a wave picks its spawn spots from where the
        // player stands right then). Host not there yet (still loading) or still in the last wave:
        // ours waits at 3 s. Host already further: ours starts now.
        void TickNrCountdown(const CoopNrRunEvent& h, bool hostFresh, bool samePlace)
        {
            static float s_next = -100.0f, s_holdSince = -1.0f;
            static int s_key = -1;
            if (g_clock - s_next < 0.0f && s_next - g_clock < 1.0f) return;
            s_next = g_clock + 0.25f;
            const NrPhase me = NrCurrentPhase();
            const int key = me.mode * 100000 + me.phase * 1000 + me.wave;
            if (key != s_key) {
                s_key = key; s_holdSince = -1.0f;
                TO1_LOG("[nr] our encounter: %s, phase %d, wave %d, countdown %d (host: phase %u, wave %u, countdown %d)\n",
                    me.mode < 0 ? "-" : kNrModes[me.mode].name, me.phase, me.wave, me.count, h.phase, h.wave, h.countdown);
            }
            if (me.mode < 0 || !me.cd || me.phase == kNrPhaseDone) return;
            const bool there = hostFresh && samePlace && h.mode == me.mode + 1;
            const int ours = NrProgress(me.phase, me.wave);
            const int host = there ? NrProgress(h.phase, h.wave) : -1;
            if (host >= 1000) return;                      // the host is done: no new wave here (NrFinishEncounter)
            if (host < 0 && me.phase == kNrPhaseRecovery) return;   // the host left, or is between two states
            int want = me.count;
            const char* why = "";
            if (host == ours) {
                s_holdSince = -1.0f;
                const int diff = me.count - h.countdown;
                // (hunted: the clock of the whole wave; left alone near its end, where the game has cues)
                if (me.phase == kNrPhaseWave && (me.count < 20 || h.countdown < 20)) return;
                if (diff > 1 || diff < -1) { want = (std::max)(static_cast<int>(h.countdown), 0); why = "the host's countdown"; }
            }
            else if (me.phase == kNrPhaseWave) return;
            else if (host > ours) { if (me.count > 0) { want = 0; why = "the host's wave is already on"; } }
            else if (me.count < 3) {                       // the host is not there yet
                if (s_holdSince < 0.0f) { s_holdSince = g_clock; Flash("Waiting for your friend..."); }
                if (g_clock - s_holdSince > 60.0f) return; // (never forever)
                want = 3; why = "waiting for the host";
            }
            if (want == me.count) return;
            DC::Call<"set-int32">(me.cd, static_cast<uint64_t>(static_cast<uint32_t>(want)), me.ent);
            static float s_logAt = -100.0f;
            if (g_clock - s_logAt > 5.0f) {
                s_logAt = g_clock;
                TO1_LOG("[nr] our countdown %d -> %d (%s)\n", me.count, want, why);
            }
        }

        // Joined player: the host finished the encounter and ours goes on (a wave of ours was
        // still up): end ours the game's own way, so both come back to the hideout.
        // M3.137: Hunted brings one enemy at a time on each game's own timer, so enemies stood on one
        // screen 2-5 s (30 m of walking) before the other. The joined player's timer follows the
        // host's numbers: fewer enemies than the host -> the next one comes now; not fewer -> it
        // waits for the host's next one (20 s at most, in case the host's wave manager is stuck).
        void TickNrHuntedSpawns(const CoopNrRunEvent& h, bool hostFresh, bool samePlace)
        {
            static float s_next = -100.0f, s_holdSince = -1.0f, s_pushAt = -100.0f;
            if (g_clock < s_next && s_next - g_clock < 1.0f) return;
            s_next = g_clock + 0.2f;
            const NrPhase me = NrCurrentPhase();
            int lead = 0;
            if (me.mode != 1 || me.phase != kNrPhaseWave || me.count <= 11 || !hostFresh || !samePlace || h.mode != 2 ||
                h.phase != kNrPhaseWave || !coop::enemies::HostEnemyLead(&lead)) { s_holdSince = -1.0f; return; }
            const int left = static_cast<int>(DC::Call<"get-int32">(SID("survival-time-to-next-spawn"), me.ent));
            if (lead > 0) {
                s_holdSince = -1.0f;
                if (left <= 1 || g_clock - s_pushAt < 1.5f) return;     // (one at a time: it must arrive first)
                s_pushAt = g_clock;
                DC::Call<"set-int32">(SID("survival-time-to-next-spawn"), 1, me.ent);
                TO1_LOG("[nr] the host has %d more enemies -> our next one comes now (was in %d s)\n", lead, left);
            }
            else if (left < 2) {
                if (s_holdSince < 0.0f) s_holdSince = g_clock;
                if (g_clock - s_holdSince < 20.0f) DC::Call<"set-int32">(SID("survival-time-to-next-spawn"), 2, me.ent);
                else if (g_clock - s_holdSince > 25.0f) s_holdSince = -1.0f;
            }
        }

        void NrFinishEncounter()
        {
            const NrPhase me = NrCurrentPhase();
            if (me.phase == kNrPhaseDone) return;          // ours is ending by itself
            const int removed = coop::enemies::RemoveAll();
            if (me.mode >= 0) DC::Call<"force-state-change">(me.ent, kNrModes[me.mode].done);
            else DC::Call<"broadcast-event">(SID("encounter-complete"));
            TO1_LOG("[nr] the host finished the encounter, ours was still on (%s) -> %d enemies removed, ours ends too\n",
                me.mode >= 0 ? kNrModes[me.mode].name : "no mode manager", removed);
            Flash("Your friend finished the encounter");
        }

        // ---------------------------------------------------------------- shader building (M3.140)
        // "make the players wait for each other if one needs to compile shaders". The PC version builds
        // them while it starts and in its loading screens ("Compiling PSOs (%d pending)", 0x347B83);
        // ShadersPending is that number. (Not PsoPreLoading::GetStatus / 0xFF49E0, the count behind the
        // main menu's warning: that system is off on PC, its numbers stay empty.) Each game tells the
        // other its count. Ours unfinished on the main menu: we do not join yet (ShadersHoldJoin). The
        // friend's unfinished on their menu / loading screen while we are in the game: our game is
        // paused until they are done (TickShaderHold).
        int ShadersPending()
        {
            const uintptr_t builder = g_base + 0x46ADD00 + 0x3C10;
            for (const uintptr_t off : { 0x40F8ull, 0x4100ull, 0x4108ull })
                if (!*reinterpret_cast<const uintptr_t*>(builder + off)) return -1;      // not set up yet
            const int64_t n = reinterpret_cast<int64_t(__fastcall*)(uintptr_t)>(g_base + 0x1586830)(builder);
            return n < 0 ? 0 : n > 10000000 ? -1 : static_cast<int>(n);
        }
        struct ShaderSide {
            int   pending = -1, total = 0;
            bool  inGame = false;
            float at = -100.0f, since = -1.0f, movedAt = 0.0f, busyAt = -100.0f;   // last report, building since, count last changed, last not 0
            static constexpr float kQuiet = 2.5f;          // (done = nothing left for this long: the count touches 0 between batches)
            void Set(int p, int t, bool game)
            {
                at = g_clock;
                if (p != pending) movedAt = g_clock;
                if (p > 0) { if (since < 0.0f) since = g_clock; busyAt = g_clock; }
                else if (g_clock - busyAt > kQuiet) since = -1.0f;
                pending = p; total = t; inGame = game;
            }
            // (2 s: the count blinks up for a moment while the game starts; 120 s without one shader
            // finished: it is stuck or paused, nobody waits for that; 15 s without a report: unknown)
            bool Building() const
            {
                return since >= 0.0f && busyAt - since > 2.0f && g_clock - movedAt < 120.0f && g_clock - at < 15.0f;
            }
            int Percent() const { return total > 0 ? (std::max)(0, (std::min)(99, static_cast<int>(100.0f * (1.0f - static_cast<float>(pending) / static_cast<float>(total))))) : 0; }
        };
        ShaderSide g_shOwn, g_shFriend;
        bool g_shTestOwn = false;                          // nr_selftest=4: the numbers are made up
        int  g_shTestFriend = 0;                           // 1 = a made-up friend builds shaders, 2 = done

        // Keeps one progress line on screen; any other message is left alone for its 5 s.
        void ShaderNote(const char* text)
        {
            static float s_next = 0.0f;
            if (g_clock < s_next) return;
            s_next = g_clock + 1.0f;
            if (g_flash[0] && g_clock < g_flashUntil && !strstr(g_flash, "shaders")) return;
            Flash(text);
        }

        void TickShaders()
        {
            static float s_next = 0.0f;
            if (g_clock < s_next && s_next - g_clock < 2.0f) return;
            s_next = g_clock + 1.0f;
            const bool inGame = ENTITY::DOES_EXIST(SID("player"));
            if (!g_shTestOwn) {
                const int p = ShadersPending();
                static int s_peak = 0, s_lastP = -2; static float s_logAt = -100.0f, s_busyAt = -100.0f;
                if (p > 0) { s_peak = (std::max)(s_peak, p); s_busyAt = g_clock; }
                else if (g_clock - s_busyAt > ShaderSide::kQuiet) s_peak = 0;
                const int t = s_peak;
                if (p != s_lastP && (p < 0 || s_lastP < 0 || (p == 0) != (s_lastP == 0) || g_clock - s_logAt > 5.0f)) {
                    static int s_logs = 0;
                    if (++s_logs <= 200) TO1_LOG("[shaders] ours: %d left of %d%s\n", p, t, inGame ? ", in the game" : "");
                    s_lastP = p; s_logAt = g_clock;
                }
                g_shOwn.Set(p, t, inGame);
            }
            if (net::session::IsRunning() && net::session::IsConnected()) {
                CoopShadersEvent e{ g_shOwn.pending, g_shOwn.total, static_cast<uint8_t>(inGame ? 1 : 0) };
                net::session::SendEvent(NEVT_COOP_SHADERS, e);
            }
            else if (!g_shTestFriend) g_shFriend = ShaderSide{};
        }

        // Joined player on the main menu with shaders left to build: not into the host's game yet.
        bool ShadersHoldJoin()
        {
            static bool s_held = false;
            const bool hold = g_shOwn.Building() && !ENTITY::DOES_EXIST(SID("player")) && MENU2::GET_TOP_PAGE_IN_STACK(MenuStack::main);
            if (hold != s_held) {
                s_held = hold;
                TO1_LOG("[shaders] %s\n", hold ? "ours are not finished -> we join when they are" : "ours are finished (or stuck) -> joining now");
            }
            if (!hold) return false;
            char m[128];
            snprintf(m, sizeof(m), "Building shaders: %d%% - you join your friend when it is done", g_shOwn.Percent());
            ShaderNote(m);
            return true;
        }

        void TickWhereHost()
        {
            if (!net::session::IsHost()) return;
            TrackHostLife();
            if (!net::session::IsConnected()) return;
            TickNrHost();                                  // M3.134
            if (g_clock < g_nextWhere) return;
            g_nextWhere = g_clock + 2.0f;
            TaskId id;
            if (!ENTITY::DOES_EXIST(SID("player")) || !CurrentTask(id)) return;
            if (id.node == SID("main-menu")) return;       // M3.134: a No Return run that ended goes there; nothing to follow
            const Transform t = LOCATOR::GET_TRANSFORM(SID("player"));
            CoopWhereEvent e{};
            e.node = id.node; e.task = id.task;
            e.pos[0] = t.Position.x; e.pos[1] = t.Position.y; e.pos[2] = t.Position.z;
            e.rot[0] = t.Rotation.x; e.rot[1] = t.Rotation.y; e.rot[2] = t.Rotation.z; e.rot[3] = t.Rotation.w;
            e.life = g_hostLife;
            const uint64_t diff = DC::Call<"get-difficulty">();
            e.difficulty = diff <= 0xFE ? static_cast<uint8_t>(diff) : 0xFF;
            e.flags = g_cfg.friendlyFire ? kCoopWhereFriendlyFire : 0;
            if (g_cutscenePlaying.load(std::memory_order_relaxed)) e.flags |= kCoopWhereHostInCutscene;   // M3.103
            if (CurrentWorld() == SID("world-rogue")) e.flags |= kCoopWhereNoReturn;   // M3.123 (the run itself: TickNrHost)
            static uint64_t s_loggedDiff = ~0ull;
            if (diff != s_loggedDiff) { s_loggedDiff = diff; TO1_LOG("[coop] host difficulty = %llu\n", static_cast<unsigned long long>(diff)); }
            net::session::SendEvent(NEVT_COOP_WHERE, e);
            coop::enemies::SendAliveSnapshot();          // late-join reconcile on the partner
        }

        // A story task the mod loads from the main menu (boot_task, joining from the menu) leaves
        // the front-end menu stack up behind the game, so the menu keeps the mouse and the
        // camera cannot be moved. Two seconds after the player exists the mod closes it:
        // menu2-pop-page until the main stack is empty, then menu2-hide-page-stack. Only after
        // the mod's own loads -- never a menu the player opened.
        bool  g_closeMenuAfterLoad = false;
        float g_menuLoadPlayerSince = -1.0f;

        void PlayTaskFromMod(StringId64 node, StringId64 task)
        {
            if (!ENTITY::DOES_EXIST(SID("player"))) {
                g_closeMenuAfterLoad = true;
                g_menuLoadPlayerSince = -1.0f;
            }
            DEBUG::PLAY_TASK(node, task, 0);
        }

        void TickCloseMenuAfterLoad()
        {
            if (!g_closeMenuAfterLoad) return;
            if (!ENTITY::DOES_EXIST(SID("player"))) { g_menuLoadPlayerSince = -1.0f; return; }
            if (g_menuLoadPlayerSince < 0.0f) { g_menuLoadPlayerSince = g_clock; return; }
            if (g_clock - g_menuLoadPlayerSince < 2.0f) return;
            g_closeMenuAfterLoad = false;
            const StringId64 first = MENU2::GET_TOP_PAGE_IN_STACK(MenuStack::main);
            int pops = 0;
            for (; pops < 10 && MENU2::GET_TOP_PAGE_IN_STACK(MenuStack::main); ++pops)
                DC::Call<"menu2-pop-page">(static_cast<uint64_t>(MenuStack::main), 0ull);
            // M3.101: hide the main stack whenever it is still shown, empty or not. Joining from
            // the main menu through the co-op menu (it hides main, and shows it again on close --
            // in the middle of the join's load) left it shown with no page, and the joined player's
            // Esc no longer opened the pause menu. The pause menu is the separate "ingame" stack.
            if (MENU2::GET_TOP_PAGE_IN_STACK(MenuStack::main)
                || (DC::Call<"menu2-is-page-stack-shown?">(static_cast<uint64_t>(MenuStack::main)) & 0xFF))
                DC::Call<"menu2-hide-page-stack">(static_cast<uint64_t>(MenuStack::main), 1ull);
            const StringId64 left = MENU2::GET_TOP_PAGE_IN_STACK(MenuStack::main);
            const uint64_t shown = DC::Call<"menu2-is-page-stack-shown?">(static_cast<uint64_t>(MenuStack::main));
            TO1_LOG("[coop] closed the main menu after our load: top page %016llX, %d pop(s), now %016llX, stack shown %llu\n",
                static_cast<unsigned long long>(first), pops, static_cast<unsigned long long>(left),
                static_cast<unsigned long long>(shown & 0xFF));
        }

        // Partner: load the host's chapter part when not in it, then stand next to the host.
        // Within the same part (node) a different task is NOT reloaded -- tasks change at every
        // checkpoint and the partner normally walks through them alongside the host.
        struct WhereState {
            bool  have = false;
            CoopWhereEvent w{};
            bool  loadIssued = false;
            float loadAt = 0.0f;
            bool  placed = false;
            float playerSince = -1.0f;
            uintptr_t playerProc = 0;                      // our player process (changes on death / reload)
            uint32_t  life = 0;                            // the host's life we last followed
            bool      lifeKnown = false;
            bool      forceReload = false;                 // the host died / reloaded: reload with it
            float     lostPlayerAt = -100.0f;              // our player vanished (a loading screen started)
            bool      hadPlayer = false;                   // we had a player since joining (not the main menu)
            StringId64 placedNode = 0;                     // the chapter part we were last placed in
            float     aheadSince = -1.0f;                  // we walked into the next part before the host
            float     lastPos[3] = {};                     // our player's position last frame
            bool      joinReload = false;                  // the forced reload is the join's, not a host restart
        } g_where;
        float g_joinHideUntil = -1.0f;                     // M3.81: guest invisible to the AI until then (TickJoinStealth)

        // How long the partner may stand in the next chapter part, after walking into it before
        // the host, waiting for the host to arrive (the host's own loading screen) before it is
        // taken back to the host's part.
        constexpr float kAheadWait = 25.0f;

        // ---- M3.135: joining a No Return run (user: "work on joining"). M3.134 test: the partner was
        // already in the hideout with a run of its own when it connected; it had to quit to the menu
        // and start a new run by hand, 100 s in which the host's encounter had begun. Now:
        //  - on the No Return menu page: the game's own "start a new run" step runs with the host's
        //    character and (seed hook) the host's seed -- the menu's OK button calls the same function.
        //    Never from the page before it: the No Return button switches the game's mode, which loads
        //    the No Return save. (Solo test: started one page too early, the campaign's opening loaded
        //    instead, and the unlocks were not loaded yet.)
        //  - on the main menu before that (M3.136, user: "if he presses join in the menu it loads him
        //    into the hideout"): the mod sends the menu the No Return button's own event, so its own
        //    checks and questions still run, and the No Return page comes up by itself;
        //  - in the hideout with a run where nothing is done yet: the run manager's own
        //    "generate-run" state builds the run again, with the host's seed, on the spot;
        //  - a run with progress is never thrown away unasked: F8 does it.
        constexpr uint32_t kRvaNewRunStep = 0xFD9A00;      // void(int step); 9 = start it
        constexpr uint32_t kRvaRunInProgress = 0x104C530;  // bool(): the "you still have a run" check of that menu
        constexpr uint32_t kRvaNewRunMode = 0x4144614;     // int: 0 standard, 1 custom, 2 daily
        constexpr uint32_t kRvaGetMenuMode = 0x1C8FD40;    // int*(int* out): the game's mode now
        constexpr uint32_t kRvaModeNoReturn = 0x38020B0;   // int constant the menu compares it with (2)
        constexpr uint32_t kRvaGetMainMenu = 0xFEADD0;     // MainMenu*(): null when it is not up
        constexpr uint32_t kRvaMainMenuVtbl = 0x2D5FFD0;   // its class...
        constexpr uint32_t kRvaMainMenuEvent = 0xFE0E90;   // ...and its slot 0x70: void(menu, event*), [event] = name
        struct NrJoin {
            uint32_t startedSeed = 0;                      // the host's run we started from the menu by ourselves (once)
            uint32_t regenSeed = 0; int regenTries = 0;
            float startedAt = -1000.0f, regenAt = -1000.0f, menuSince = -1.0f, noteAt = -1000.0f;
            StringId64 page = 0;
            bool offer = false;                            // "press F8" is on offer
            bool want = false;                             // ... and F8 was pressed
            float pressedAt = -1000.0f;                    // we pressed the menu's No Return button
            uint32_t pressedSeed = 0;                      // ... by ourselves for this run of the host (once)
            uint32_t joinedKey = 0;                        // the host's encounter we were in (never followed twice)
        } g_nrJoin;

        bool NrMenuStartReady()
        {
            static int s_state = -1;
            if (s_state >= 0) return s_state == 1;
            static const uint8_t kStep[24] = { 0x48, 0x89, 0x5C, 0x24, 0x08, 0x48, 0x89, 0x74, 0x24, 0x10, 0x48, 0x89, 0x7C, 0x24, 0x18, 0x55,
                0x48, 0x8D, 0xAC, 0x24, 0xE0, 0xFC, 0xFF, 0xFF };
            static const uint8_t kProg[9] = { 0x40, 0x53, 0x48, 0x83, 0xEC, 0x20, 0x0F, 0xB6, 0x1D };
            static const uint8_t kMode[12] = { 0x8B, 0x05, 0xCA, 0x0B, 0x71, 0x07, 0x89, 0x01, 0x48, 0x8B, 0xC1, 0xC3 };
            const uintptr_t a = g_base + kRvaNewRunStep, b = g_base + kRvaRunInProgress, c = g_base + kRvaGetMenuMode;
            const bool ok = Readable(a, sizeof(kStep)) && memcmp(reinterpret_cast<const void*>(a), kStep, sizeof(kStep)) == 0
                && Readable(b, sizeof(kProg)) && memcmp(reinterpret_cast<const void*>(b), kProg, sizeof(kProg)) == 0
                && Readable(c, sizeof(kMode)) && memcmp(reinterpret_cast<const void*>(c), kMode, sizeof(kMode)) == 0
                && *reinterpret_cast<const int*>(g_base + kRvaModeNoReturn) == 2
                && InExeCode(ScriptFunctionSlot(SID("rogue-menu-set-player-character")));
            s_state = ok ? 1 : 0;
            TO1_LOG("[nr] starting the run from the menu: %s\n", ok ? "ready" : "OFF (other game build)");
            return ok;
        }
        bool NrRunInProgress() { return reinterpret_cast<bool(__fastcall*)()>(g_base + kRvaRunInProgress)(); }

        // The game is in No Return (its own save loaded), not in the campaign or on the first menu page.
        bool NrModeOn()
        {
            int mode = -1;
            reinterpret_cast<int*(__fastcall*)(int*)>(g_base + kRvaGetMenuMode)(&mode);
            return mode == *reinterpret_cast<const int*>(g_base + kRvaModeNoReturn);
        }

        // What a click on the main menu's No Return button does.
        bool NrPressNoReturn()
        {
            static const uint8_t kEvent[15] = { 0x48, 0x89, 0x5C, 0x24, 0x18, 0x55, 0x56, 0x57, 0x41, 0x54, 0x41, 0x55, 0x41, 0x56, 0x41 };
            static const uint8_t kGet[5] = { 0x48, 0x83, 0xEC, 0x28, 0xE8 };
            const uintptr_t get = g_base + kRvaGetMainMenu, ev = g_base + kRvaMainMenuEvent;
            if (!Readable(get, sizeof(kGet)) || memcmp(reinterpret_cast<const void*>(get), kGet, sizeof(kGet)) != 0
                || !Readable(ev, sizeof(kEvent)) || memcmp(reinterpret_cast<const void*>(ev), kEvent, sizeof(kEvent)) != 0) return false;
            const uintptr_t menu = reinterpret_cast<uintptr_t(__fastcall*)()>(get)();
            if (!menu || !Readable(menu, 8) || *reinterpret_cast<const uintptr_t*>(menu) != g_base + kRvaMainMenuVtbl
                || *reinterpret_cast<const uintptr_t*>(g_base + kRvaMainMenuVtbl + 0x70) != ev) return false;
            alignas(16) uint64_t event[64] = {};           // name, arguments (none), count at +0x128
            event[0] = SID("buttonRogue");
            reinterpret_cast<void(__fastcall*)(uintptr_t, void*)>(ev)(menu, event);
            return true;
        }

        // The two hideouts: Abby's people live in the aquarium, Ellie's in the theater.
        StringId64 NrHubTask(uint32_t character)
        {
            switch (character) {
            case 1: case 4: case 6: case 8: case 9: case 10: return SID("t2r-aquarium-hub");
            default: return SID("t2r-theater-hub");
            }
        }

        bool NrStartRun(const CoopNrRunEvent& h, const char* why)
        {
            if (h.character > 11 || !NrMenuStartReady() || !NrModeOn()) return false;
            g_nrJoin.startedAt = g_clock;
            g_nrJoin.startedSeed = h.seed;
            g_nrJoin.joinedKey = 0;
            g_nrJoin.menuSince = -1.0f;
            TO1_LOG("[nr] join: starting the host's run here (%s): seed %08X, character %u, look %016llX\n", why, h.seed, h.character,
                static_cast<unsigned long long>(h.look));
            Flash("Joining your friend's No Return run...");
            DC::Call<"rogue-menu-set-player-character">(static_cast<uint64_t>(h.character), static_cast<uint64_t>(h.look));
            *reinterpret_cast<volatile uint32_t*>(g_base + kRvaNewRunMode) = 0;
            if (!ENTITY::DOES_EXIST(SID("player"))) { g_closeMenuAfterLoad = true; g_menuLoadPlayerSince = -1.0f; }
            reinterpret_cast<void(__fastcall*)(int)>(g_base + kRvaNewRunStep)(9);
            return true;
        }

        // A menu page a run may be started from: No Return's own pages.
        bool NrStartPage(StringId64 page)
        {
            static constexpr StringId64 kPages[] = { SID("canvas.menuRoot.main.menu/page-rogue"),
                SID("canvas.menuRoot.main.menu/page-new-run"), SID("canvas.menuRoot.main.menu/page-new-run-difficulty"),
                SID("canvas.menuRoot.main.t2r-menu-character-select/t2r-character-select") };
            for (StringId64 p : kPages) if (p == page) return true;
            return false;
        }

        // Not in No Return: on the main menu the host's run starts by itself.
        void NrJoinFromMenu(const CoopNrRunEvent& h, bool hostOn, bool hasPlayer)
        {
            NrJoin& j = g_nrJoin;
            const StringId64 page = hasPlayer ? 0 : MENU2::GET_TOP_PAGE_IN_STACK(MenuStack::main);
            if (page != j.page) {
                j.page = page;
                j.menuSince = page ? g_clock : -1.0f;
                if (page) TO1_LOG("[nr] join: menu page %016llX \"%s\"%s, No Return mode %s\n", static_cast<unsigned long long>(page),
                    SidName(page) ? SidName(page) : "?", NrStartPage(page) ? "" : " (not one to start from)",
                    !NrMenuStartReady() ? "?" : NrModeOn() ? "on" : "off");
            }
            const bool note = g_clock - j.noteAt > 20.0f;
            if (hasPlayer) {
                if (note) { j.noteAt = g_clock; Flash("Your friend plays No Return - go to the main menu, the rest happens by itself"); }
                return;
            }
            if (!hostOn || g_clock - j.startedAt < 90.0f) return;   // (loading)
            if (j.menuSince < 0.0f || g_clock - j.menuSince < 2.0f) return;
            // M3.136: the main menu: press No Return for them, once per run of the host, or on F8.
            if (page == SID("canvas.menuRoot.main.menu/page-game-select") && NrReady() && NrMenuStartReady()
                && g_clock - j.pressedAt > 15.0f) {
                if (j.want || (j.startedSeed != h.seed && j.pressedSeed != h.seed)) {
                    const bool asked = j.want;
                    j.want = false;                        // (a saved run with progress is asked about on the next page)
                    j.pressedAt = g_clock; j.pressedSeed = h.seed;
                    j.noteAt = g_clock;
                    Flash("Joining your friend's No Return run...");
                    const bool ok = NrPressNoReturn();
                    TO1_LOG("[nr] join: No Return button (%s): %s\n", asked ? "F8" : "by itself", ok ? "pressed" : "NOT possible, the player clicks it");
                    if (!ok) { j.noteAt = -1000.0f; j.pressedAt = -1000.0f; }
                    return;
                }
                if (j.startedSeed == h.seed) {             // back from the host's run (died, quit)
                    j.offer = true;
                    if (note) { j.noteAt = g_clock; Flash("Press F8 to go back into your friend's run"); }
                    return;
                }
            }
            if (!NrStartPage(page) || (NrMenuStartReady() && !NrModeOn())) {
                if (note) { j.noteAt = g_clock; Flash("Your friend plays No Return - click No Return in the menu, the rest happens by itself"); }
                return;
            }
            if (!NrReady() || !NrMenuStartReady()) {
                if (note) { j.noteAt = g_clock; Flash("Your friend plays No Return - start a NEW No Return run (it becomes your friend's run)"); }
                return;
            }
            const int done = NrRunInProgress() ? NrStat(SID("encounter-depth")) : 0;
            if (j.want || (done <= 0 && (j.startedSeed != h.seed || g_clock - j.pressedAt < 30.0f))) {
                const bool asked = j.want;
                j.want = false;
                j.pressedAt = -1000.0f;
                NrStartRun(h, asked ? "F8" : "from the main menu");
                return;
            }
            j.offer = true;
            if (!note) return;
            j.noteAt = g_clock;
            static char s_msg[200];
            if (done > 0 && static_cast<uint32_t>(DC::Call<"rogue-get-primary-seed">()) == h.seed)
                Flash("Your run with your friend is saved - continue it in the No Return menu (or press F8 to join with a new one)");
            else if (done > 0) {
                snprintf(s_msg, sizeof(s_msg), "You have a No Return run of your own (%d done) - press F8 to give it up and join your friend's", done);
                Flash(s_msg);
            }
            else Flash("Press F8 to go back into your friend's run");
            TO1_LOG("[nr] join: waiting for F8 (our saved run: %d encounter(s) done)\n", done);
        }

        // In the hideout with another run than the host's: make it the host's.
        void NrJoinFromHideout(const CoopNrRunEvent& h, bool hostOn, const TaskId& cur, StringId64 state)
        {
            NrJoin& j = g_nrJoin;
            if (!hostOn || state != SID("respite") || g_clock - g_where.playerSince < 3.0f || g_clock - j.regenAt < 10.0f
                || g_clock - j.startedAt < 10.0f || g_cutscenePlaying.load(std::memory_order_relaxed)
                || !(DC::Call<"rogue-player-in-hub?">() & 0xFF)) return;
            const int done = NrStat(SID("encounter-depth"));
            if (j.regenSeed != h.seed) { j.regenSeed = h.seed; j.regenTries = 0; }
            if (j.want || (done <= 0 && j.regenTries < 2)) {
                j.want = false;
                ++j.regenTries;
                j.regenAt = g_clock;
                j.joinedKey = 0;
                // the host's hideout is the other one: only a new start gets us there
                if (NrHubTask(h.character) != cur.task && NrStartRun(h, "the host's hideout is the other one")) return;
                TO1_LOG("[nr] join: our own run (%d done) -> building the host's run here, seed %08X (try %d)\n", done, h.seed, j.regenTries);
                Flash("Switching to your friend's run...");
                DC::Call<"force-state-change">(kNrEnc, SID("generate-run"));
                return;
            }
            j.offer = true;
            if (g_clock - j.noteAt < 20.0f) return;
            j.noteAt = g_clock;
            static char s_msg[200];
            snprintf(s_msg, sizeof(s_msg), "This is your own run (%d done) - press F8 to give it up and join your friend's", done);
            Flash(s_msg);
            TO1_LOG("[nr] join: our own run has %d encounter(s) done -> waiting for F8\n", done);
        }

        // ---- M3.123: No Return co-op (user: "work on no return"). The host plays No Return: the
        // partner plays its own run with the host's seed, follows each encounter the host picks
        // (M3.134: through the game's own pick event, see the run manager above) and is placed next
        // to the host when both stand in the same task (the hideout, or the same encounter). The
        // host's task is never loaded with task-play-debug! (it starts an encounter outside the run).
        void TickWhereNoReturn(bool hasPlayer, bool haveTask, const TaskId& cur)
        {
            static StringId64 s_hostTaskNoted = 0;
            static int s_runState = -1;                    // 0 another run, 1 the host's run (logged on change)
            g_where.forceReload = false;                   // never a task load in No Return
            g_where.joinReload = false;
            g_where.loadIssued = false;
            g_nrJoin.offer = false;
            if (!g_nrHost.have) return;
            const CoopNrRunEvent& h = g_nrHost.e;
            const bool fresh = g_clock - g_nrHost.at < 3.0f;
            const bool hostOn = fresh && !(h.flags & kNrRunEnded);
            if (hasPlayer ? haveTask && CurrentWorld() != SID("world-rogue") : CurrentWorld() != SID("world-rogue") || g_nrJoin.menuSince >= 0.0f
                || MENU2::GET_TOP_PAGE_IN_STACK(MenuStack::main) != 0) {
                g_where.placed = false;
                if (hasPlayer || MENU2::GET_TOP_PAGE_IN_STACK(MenuStack::main)) s_runState = -1;   // (not on a loading screen)
                NrJoinFromMenu(h, hostOn, hasPlayer);
                return;
            }
            g_nrJoin.menuSince = -1.0f; g_nrJoin.page = 0;
            if (!hasPlayer || !haveTask) return;
            if (g_clock - g_nrJoin.startedAt > 15.0f) g_nrJoin.startedAt = -1000.0f;   // arrived: a quit to the menu may start again at once
            NrPlaceChanged(cur);
            const bool hub = cur.node == SID("t2r-hub-proto");
            // our run against the host's
            const uint32_t ours = static_cast<uint32_t>(DC::Call<"rogue-get-primary-seed">());
            const uint32_t ourChar = static_cast<uint32_t>(DC::Call<"rogue-get-player-character">());
            const int runState = ours == h.seed ? 1 : 0;
            if (runState != s_runState) {
                s_runState = runState;
                TO1_LOG("[nr] our run: seed %08X character %u | host's run: seed %08X character %u -> %s\n", ours, ourChar, h.seed,
                    h.character, runState ? "the same run" : "another run");
                if (runState) Flash("You are on your friend's run - your friend picks the encounters, you follow");
            }
            const bool same = cur.node == g_where.w.node && cur.task == g_where.w.task;
            if (g_where.w.task != s_hostTaskNoted) {
                s_hostTaskNoted = g_where.w.task;
                TO1_LOG("[nr] the host is in %016llX \"%s\" / %016llX \"%s\"%s\n", static_cast<unsigned long long>(g_where.w.node),
                    SidName(g_where.w.node) ? SidName(g_where.w.node) : "?", static_cast<unsigned long long>(g_where.w.task),
                    SidName(g_where.w.task) ? SidName(g_where.w.task) : "?", same ? " -- so are we" : "");
                if (!same && g_where.w.node == SID("t2r-hub-proto")) Flash("Your friend is back in the hideout");
            }

            if (NrReady()) {
                static StringId64 s_state = 0;             // our run manager's state (logged on change)
                uint32_t& s_joinedKey = g_nrJoin.joinedKey;
                static uint32_t s_triedKey = 0;
                static int s_joinedIndex = -1, s_tries = 0;
                static float s_triedAt = -100.0f, s_hostDoneAt = -1.0f;
                static bool s_endNoted = false;
                const StringId64 state = DC::Call<"get-script-state">(kNrEnc);
                if (state != s_state) {
                    s_state = state;
                    TO1_LOG("[nr] our run manager: %016llX \"%s\"\n", static_cast<unsigned long long>(state), SidName(state) ? SidName(state) : "?");
                }
                const bool picked = fresh && (h.flags & kNrPicked);
                const uint32_t key = 1u + h.index + (static_cast<uint32_t>(h.depth) << 8) + (h.seed << 16);
                if (picked && same && !hub && state == SID("encounter") && s_joinedKey != key) {
                    s_joinedKey = key; s_joinedIndex = h.index; s_hostDoneAt = -1.0f;
                    TO1_LOG("[nr] we are in the host's encounter %u, inside the run\n", h.index);
                }

                if (runState) g_nrJoin.want = false;
                if (hub && !runState) NrJoinFromHideout(h, hostOn, cur, state);   // M3.135

                // The host picked: do the same pick here, at once (the host is still fading out).
                if (picked && hub && runState && state == SID("respite") && s_joinedKey != key
                    && g_clock - g_where.playerSince > 2.0f && !g_cutscenePlaying.load(std::memory_order_relaxed)
                    && (DC::Call<"rogue-player-in-hub?">() & 0xFF)) {
                    if (s_triedKey != key) { s_triedKey = key; s_tries = 0; s_triedAt = -100.0f; }
                    if (s_tries < 2 && g_clock - s_triedAt > 5.0f) {
                        ++s_tries;
                        s_triedAt = g_clock;
                        const int depth = NrStat(SID("encounter-depth"));
                        const int runLength = static_cast<int>(DC::Call<"get-int32">(SID("run-length"), kNrEnc));
                        TO1_LOG("[nr] follow: the host picked encounter %u (it finished %u, we %d of %d) -> the same pick here (try %d)\n",
                            h.index, h.depth, depth, runLength, s_tries);
                        if (h.depth < runLength && NrCopyHostEncounter(h)) {
                            if (depth != h.depth) NrSetStat(SID("encounter-depth"), h.depth);
                            if (static_cast<uint32_t>(NrStat(SID("completed-encounters"))) != h.completed)
                                NrSetStat(SID("completed-encounters"), static_cast<int>(h.completed));
                            DC::Call<"broadcast-event">(SID("player-next-task"),
                                MEMORY::NEW_BOXED_VALUE(BoxedValueType::kI32, static_cast<uint64_t>(h.index)));
                            s_joinedIndex = h.index; s_hostDoneAt = -1.0f;
                            Flash("Following your friend into the encounter");
                        }
                        else Flash("Your friend started an encounter - pick the same one on your board");
                    }
                    else if (s_tries == 2 && g_clock - s_triedAt > 5.0f) {
                        ++s_tries;
                        TO1_LOG("[nr] follow: our run manager did not take the pick -> the player picks it on the board\n");
                        Flash("Could not follow your friend - pick the same encounter on your board");
                    }
                }

                // In the host's encounter: the same countdowns, and the same end.
                if (!hub && s_joinedIndex >= 0 && state == SID("encounter")) {
                    TickNrCountdown(h, fresh, same);
                    TickNrHuntedSpawns(h, fresh, same);      // M3.137
                    const bool hostDone = fresh && !(h.flags & kNrPicked) && !(h.flags & kNrRunEnded)
                        && s_joinedIndex < 32 && ((h.completed >> s_joinedIndex) & 1u);
                    if (!hostDone) s_hostDoneAt = -1.0f;
                    else if (s_hostDoneAt < 0.0f) s_hostDoneAt = g_clock;
                    else if (g_clock - s_hostDoneAt > 8.0f) {
                        // (no wave manager phase and no enemies: opening the safe, a boss's last scene)
                        if (NrCurrentPhase().mode >= 0 || !FEDRA::GET_ALL_ENEMIES().empty() || g_clock - s_hostDoneAt > 40.0f) {
                            s_joinedIndex = -1;
                            NrFinishEncounter();
                        }
                    }
                }
                if (hub && g_clock - s_triedAt > 15.0f) s_joinedIndex = -1;   // (the pick fades out for 2 s first)

                const bool ended = fresh && (h.flags & kNrRunEnded);
                if (ended && !s_endNoted) {
                    TO1_LOG("[nr] the host's run is over\n");
                    Flash("Your friend's run is over - go to the No Return menu, you join their next run from there");
                }
                if (fresh) s_endNoted = ended;
            }

            if (!same) {
                if (g_where.placed) TO1_LOG("[nr] the host and we are no longer in the same place\n");
                g_where.placed = false;
                return;
            }
            if (!g_where.placed && g_clock - g_where.playerSince > 3.0f && !g_cutscenePlaying.load(std::memory_order_relaxed)) {
                g_where.placed = true;
                g_where.placedNode = cur.node;
                g_joinHideUntil = g_clock + 3.0f;
                const Vector3 p{ g_where.w.pos[0] + 1.2f, g_where.w.pos[1], g_where.w.pos[2] };
                const Quaternion q{ g_where.w.rot[0], g_where.w.rot[1], g_where.w.rot[2], g_where.w.rot[3] };
                TeleportPlayer(p, q);
                TO1_LOG("[nr] same place as the host -> placed next to them at %.1f %.1f %.1f\n", p.x, p.y, p.z);
                Flash("You are next to your friend");
            }
        }

        StringId64 TestMate();                             // the F10 copy, but one that enemies see (below)
        // ---------------------------------------------------------------- nr_selftest (testing, M3.135)
        // nr_selftest=1 in tlou2-coop.ini: on the main menu, alone, the No Return joining code runs
        // against a made-up host: (1) a run starts from the menu, (2) the host's seed changes -> the
        // run is built again in the hideout, (3) the host has a character of the other hideout,
        // (4) the host picks encounter 0. Saving is off for that game session.
        void NrLogRun(const char* what)
        {
            const uint64_t run = NrManagerRun();
            const int n = run && run != ~0ull ? static_cast<int>(DC::Call<"darray-count">(run)) : 0;
            TO1_LOG("[test] %s: seed %08X, character %u, %d encounters\n", what, static_cast<uint32_t>(DC::Call<"rogue-get-primary-seed">()),
                static_cast<uint32_t>(DC::Call<"rogue-get-player-character">()), n);
            for (int i = 0; i < n && i < 12; ++i) {
                const uint64_t enc = NrEncounterAt(run, i);
                if (!enc) continue;
                uint64_t f[kNrFields] = {};
                for (int k = 0; k < kNrFields; ++k) f[k] = NrUnbox(DC::Call<"ddict-get">(enc, kNrKeys[k])).v;
                TO1_LOG("[test]   %d: task %016llX/%016llX seed %08llX layout %llu faction %llu\n", i, static_cast<unsigned long long>(f[0]),
                    static_cast<unsigned long long>(f[1]), static_cast<unsigned long long>(f[4]), static_cast<unsigned long long>(f[5]),
                    static_cast<unsigned long long>(f[6]));
            }
        }

        void TickNrSelfTest()
        {
            if (!g_cfg.nrSelfTest || net::session::IsRunning()) return;
            static int s_step = g_cfg.nrSelfTest >= 2 ? 3 : 0;          // 2 = straight to the encounter and the enemy test
            static float s_okSince = -1.0f;
            static uintptr_t s_proc = 0;
            constexpr uint32_t kSeeds[] = { 0x2F9015E0, 0x2F901638, 0x2F9015E0, 0x2F9015E0 };
            if (s_step == 6) return;
            g_testBlockSaves = true;
            if (s_step == 5) {                             // M3.137: the enemy sync, one enemy leading another
                if (!g_hooksOn) { net::hooks::InstallCoopHooks(); g_hooksOn = true; }   // the body guards (else only with a session)
                static bool s_badTested = false;
                if (!s_badTested) { s_badTested = true; TO1_LOG("[test] reading through bad pointers: %s\n", NetBonesBadPointerTest() ? "skipped, no crash" : "FAILED (something was read)"); }
                static float s_log = 0.0f, s_push = 0.0f;
                if (g_clock >= s_push) {                   // Hunted: does the spawn timer obey?
                    s_push = g_clock + 1.0f;
                    const NrPhase me = NrCurrentPhase();
                    const int left = me.mode == 1 ? static_cast<int>(DC::Call<"get-int32">(SID("survival-time-to-next-spawn"), me.ent)) : -1;
                    if (me.mode >= 0 && me.phase == kNrPhasePrep && me.count > 5) DC::Call<"set-int32">(me.cd, 3, me.ent);
                    if (left > 1 && me.phase == kNrPhaseWave) DC::Call<"set-int32">(SID("survival-time-to-next-spawn"), 1, me.ent);
                    if (g_clock >= s_log) {
                        s_log = g_clock + 5.0f;
                        TO1_LOG("[test] encounter mode %d phase %d wave %d countdown %d, next enemy in %d s, alive %d\n", me.mode, me.phase, me.wave, me.count, left,
                            static_cast<int>(FEDRA::GET_ALL_ENEMIES().size()));   // (wave-manager-get-npc-alive-count is a script function: DC::Call on it crashes)
                    }
                }
                if (g_cfg.nrSelfTest == 4) {               // M3.140: the shader waiting
                    if (!g_shTestFriend) g_shTestFriend = 1;
                    if (g_shTestFriend == 2) { s_step = 6; TO1_LOG("[test] nr_selftest: enemy test done\n"); }
                    return;
                }
                if (g_cfg.nrSelfTest == 3) {
                    static StringId64 s_mate = 0;
                    static float s_mateAt = 0.0f;
                    if (!s_mate) {
                        if (FEDRA::GET_ALL_ENEMIES().empty() || g_clock < s_mateAt) return;
                        s_mateAt = g_clock + 2.0f;
                        s_mate = TestMate();
                        return;
                    }
                    if (coop::enemies::SelfTestMateTick(TIME::GET_DELTA_TIME(), s_mate)) { s_step = 6; TO1_LOG("[test] nr_selftest: enemy test done\n"); Flash("enemy test done"); }
                    return;
                }
                if (coop::enemies::SelfTestTick(TIME::GET_DELTA_TIME())) { s_step = 6; TO1_LOG("[test] nr_selftest: enemy test done\n"); Flash("enemy test done"); }
                return;
            }
            const int i = (std::min)(s_step, 3);
            g_cfg.nrSeed = kSeeds[i];                      // what the seed hook does while joined
            const uintptr_t proc = static_cast<uintptr_t>(DcManager::LookupObject(SID("player")));
            if ((proc != 0) != (s_proc != 0)) { g_where.playerSince = proc ? g_clock : -1.0f; g_where.placed = false; }
            s_proc = proc;
            g_where.playerProc = proc;
            CoopNrRunEvent& e = g_nrHost.e;
            g_nrHost.have = true; g_nrHost.at = g_clock;
            e.seed = kSeeds[i];
            e.character = s_step >= 2 ? 1 : 0;
            e.look = 0;
            e.flags = s_step >= 3 ? kNrPicked : kNrInHub;
            g_where.have = true;
            g_where.w.flags |= kCoopWhereNoReturn;
            g_where.w.node = SID("t2r-hub-proto");
            g_where.w.task = NrHubTask(e.character);
            if (proc) {
                const Vector3 p = LOCATOR::GET_TRANSFORM(SID("player")).Position;
                g_where.w.pos[0] = p.x - 1.2f; g_where.w.pos[1] = p.y; g_where.w.pos[2] = p.z;
                g_where.w.rot[3] = 1.0f;
            }
            TaskId cur;
            const bool haveTask = proc && CurrentTask(cur);
            const bool rogue = haveTask && CurrentWorld() == SID("world-rogue");
            const StringId64 state = rogue ? static_cast<StringId64>(DC::Call<"get-script-state">(kNrEnc)) : 0;
            if (s_step == 3 && rogue && !e.fieldType[0]) {
                if (const uint64_t enc = NrEncounterAt(NrManagerRun(), 0))
                    for (int k = 0; k < kNrFields; ++k) {
                        const NrBox b = NrUnbox(DC::Call<"ddict-get">(enc, kNrKeys[k]));
                        e.fieldType[k] = b.type; e.field[k] = b.v;
                    }
            }
            if (g_cfg.nrSelfTest == 4 && !proc) {          // M3.140: our own shaders "take" 12 s of the main menu
                static float s_t0 = -1.0f;
                if (s_t0 < 0.0f && MENU2::GET_TOP_PAGE_IN_STACK(MenuStack::main) && g_shOwn.at > 0.0f) s_t0 = g_clock;
                g_shTestOwn = s_t0 >= 0.0f && g_clock - s_t0 < 12.0f;
                if (g_shTestOwn) { g_shOwn.Set(900 - static_cast<int>((g_clock - s_t0) * 70.0f), 900, false); if (!ShadersHoldJoin()) return; }
                if (ShadersHoldJoin()) return;
            }
            TickWhereNoReturn(proc != 0, haveTask, cur);
            const bool ok = s_step == 3
                ? rogue && state == SID("encounter") && cur.node != SID("t2r-hub-proto")
                : rogue && state == SID("respite") && cur.task == g_where.w.task
                    && static_cast<uint32_t>(DC::Call<"rogue-get-primary-seed">()) == e.seed;
            if (!ok) { s_okSince = -1.0f; return; }
            if (s_okSince < 0.0f) { s_okSince = g_clock; return; }
            if (g_clock - s_okSince < 12.0f) return;
            s_okSince = -1.0f;
            static const char* kDone[] = { "step 1, started from the menu", "step 2, built again in the hideout",
                "step 3, the other hideout", "step 4, inside encounter 0" };
            NrLogRun(kDone[s_step]);
            Flash(kDone[s_step]);
            if (++s_step == 4) { s_step = 5; g_where = WhereState{}; g_nrHost = NrHost{}; g_cfg.nrSeed = 0; TO1_LOG("[test] nr_selftest: all steps done\n"); }
        }

        void TickWhereClient()
        {
            if (!g_where.have || net::session::IsHost() || !net::session::IsRunning()) return;
            if (ShadersHoldJoin()) return;                 // M3.140
            const uintptr_t proc = static_cast<uintptr_t>(DcManager::LookupObject(SID("player")));
            const bool hasPlayer = proc != 0;
            // The lookup can hand out a different process pointer for the SAME player (no death,
            // no load): M3.61 guest log, 4 "recreated" in 3 minutes, each one teleporting the
            // guest back to the host mid-fight. A pointer swap only counts as a new player when
            // there was a gap (no player: a loading screen) or the player jumped > 15 m.
            if (proc && g_where.playerProc && proc != g_where.playerProc) {
                const Vector3 pos = LOCATOR::GET_TRANSFORM(SID("player")).Position;
                const float dx = pos.x - g_where.lastPos[0], dy = pos.y - g_where.lastPos[1], dz = pos.z - g_where.lastPos[2];
                const float jump = std::sqrt(dx * dx + dy * dy + dz * dz);
                if (jump <= 15.0f) {
                    static float s_loggedAt = -100.0f;
                    if (g_clock - s_loggedAt > 10.0f) {
                        s_loggedAt = g_clock;
                        TO1_LOG("[coop] our player object changed without a reload (moved %.1f m) -> staying where we are\n", jump);
                    }
                    g_where.playerProc = proc;
                }
            }
            if (proc) {
                const Vector3 pos = LOCATOR::GET_TRANSFORM(SID("player")).Position;
                g_where.lastPos[0] = pos.x; g_where.lastPos[1] = pos.y; g_where.lastPos[2] = pos.z;
            }
            if (proc != g_where.playerProc) {
                // Our player was recreated: a load finished, or WE died and the checkpoint
                // restarted. Either way, stand next to the host again once it has settled.
                if (g_where.placed && proc) {
                    TO1_LOG("[coop] our player was recreated (death / reload) -> placing next to the host again\n");
                    Flash("Respawned - moving you back to the host");
                }
                if (!proc && g_where.playerProc) g_where.lostPlayerAt = g_clock;
                if (proc) g_where.hadPlayer = true;
                g_where.playerProc = proc;
                g_where.placed = false;
                g_where.playerSince = proc ? g_clock : -1.0f;
            }

            TaskId cur;
            const bool haveTask = hasPlayer && CurrentTask(cur);
            if (g_where.w.flags & kCoopWhereNoReturn) { TickWhereNoReturn(hasPlayer, haveTask, cur); return; }   // M3.123
            const bool inPart = haveTask && cur.node == g_where.w.node;
            if (inPart) {
                g_where.loadIssued = false;                // arrived: a later part change is a new event
                if (g_where.aheadSince >= 0.0f) {
                    g_where.aheadSince = -1.0f;
                    TO1_LOG("[coop] the host reached our chapter part -> placing next to them\n");
                }
            }
            // M3.103: still joining (never placed next to the host yet) while a cutscene plays on
            // the host's screen: wait. Loading the host's task now starts that cutscene from the
            // beginning for us alone (M3.102 test); once it ends the host is on the next task.
            {
                static bool s_waitNoted = false;
                const bool joining = g_where.placedNode == 0;
                const bool hostCut = (g_where.w.flags & kCoopWhereHostInCutscene) != 0;
                const bool wantLoad = (inPart && g_where.forceReload && g_where.joinReload)
                    || (!inPart && (!g_where.loadIssued || g_clock - g_where.loadAt > 60.0f));
                if (joining && hostCut && wantLoad) {
                    if (!s_waitNoted) {
                        s_waitNoted = true;
                        TO1_LOG("[coop] the host is watching a cutscene -> joining when it ends\n");
                        Flash("Your friend is watching a cutscene - joining when it ends...");
                    }
                    return;
                }
                if (s_waitNoted && !hostCut) {
                    s_waitNoted = false;
                    TO1_LOG("[coop] the host's cutscene ended -> joining now\n");
                }
            }
            if (inPart && g_where.forceReload) {
                // The host died or reloaded a checkpoint: its world reset, so reload ours too
                // (the enemy reconcile then matches the host's enemies again).
                g_where.forceReload = false;
                g_where.loadIssued = true;
                g_where.loadAt = g_clock;
                g_where.placed = false;
                g_where.playerSince = g_clock;
                coop::enemies::Reset(); coop::logshare::Reset();
                coop::world::Reset();
                if (g_where.joinReload) {
                    TO1_LOG("[coop] joining in the host's map -> loading the host's checkpoint\n");
                    Flash("Joining - loading the host's checkpoint...");
                }
                else {
                    TO1_LOG("[coop] host life %u -> reloading the host's task with it\n", g_where.life);
                    Flash("The host restarted - reloading with them...");
                }
                g_where.joinReload = false;
                PlayTaskFromMod(g_where.w.node, g_where.w.task);
                return;
            }
            if (!inPart) {
                g_where.forceReload = false;               // a full load is coming anyway
                g_where.joinReload = false;
                g_where.placed = false;
                // No player while we had one: a loading screen is running (the game's own chapter
                // change, or a load we started). Never start a load on top of it; wait until it
                // is done. (On the main menu there never was a player: load right away.)
                if (!hasPlayer && g_where.hadPlayer && g_clock - g_where.lostPlayerAt < 90.0f) return;
                // We walked into the next chapter part before the host (the host is still in the
                // part we were placed in): wait here for the host -- usually only its loading
                // screen behind -- and go back to the host only if it does not come.
                if (haveTask && !g_where.loadIssued && g_where.placedNode
                    && cur.node != g_where.placedNode && g_where.w.node == g_where.placedNode) {
                    if (g_where.aheadSince < 0.0f) {
                        g_where.aheadSince = g_clock;
                        TO1_LOG("[coop] we reached the next chapter part %016llX before the host -> waiting up to %.0f s\n",
                            static_cast<unsigned long long>(cur.node), kAheadWait);
                        Flash("You reached the next chapter first - waiting for the host...");
                    }
                    // M3.105: our cutscene waits (paused) for the host to reach it: keep waiting
                    if (g_cutHoldActive) g_where.aheadSince = g_clock;
                    if (g_clock - g_where.aheadSince < kAheadWait) return;
                    g_where.aheadSince = -1.0f;
                    TO1_LOG("[coop] the host did not follow into the next part -> back to the host\n");
                    Flash("The host is still behind - taking you back to them...");
                    g_where.loadIssued = true;
                    g_where.loadAt = g_clock;
                    PlayTaskFromMod(g_where.w.node, g_where.w.task);
                    return;
                }
                g_where.aheadSince = -1.0f;
                if (!g_where.loadIssued || g_clock - g_where.loadAt > 60.0f) {
                    g_where.loadIssued = true;
                    g_where.loadAt = g_clock;
                    TO1_LOG("[coop] loading the host's task %016llX / %016llX\n",
                        static_cast<unsigned long long>(g_where.w.node), static_cast<unsigned long long>(g_where.w.task));
                    Flash("Loading the host's game...");
                    PlayTaskFromMod(g_where.w.node, g_where.w.task);
                }
                return;
            }
            // In the host's part: once the level has settled, stand 1.2 m beside the host.
            // M3.81: until then and for 3 s after, enemies cannot see us (time to get our bearings)
            if (!g_where.placed) g_joinHideUntil = g_clock + 3.0f;
            // M3.103: never moved while a cutscene plays on our screen (M3.102: placed mid-cutscene)
            if (!g_where.placed && g_clock - g_where.playerSince > 3.0f && !g_cutscenePlaying.load(std::memory_order_relaxed)) {
                g_where.placed = true;
                g_where.placedNode = cur.node;
                const Vector3 p{ g_where.w.pos[0] + 1.2f, g_where.w.pos[1], g_where.w.pos[2] };
                const Quaternion q{ g_where.w.rot[0], g_where.w.rot[1], g_where.w.rot[2], g_where.w.rot[3] };
                TeleportPlayer(p, q);
                TO1_LOG("[coop] placed next to the host at %.1f %.1f %.1f\n", p.x, p.y, p.z);
                Flash("Joined - you are next to the host");
            }
        }

        // ---------------------------------------------------------------- join grace (M3.81)
        // Enemies spotted the player who joined at once. For a moment after joining nobody can
        // see them: set-object-invisible-to-ai(object, on) (the call Twelve Weeks used on its
        // puppets), re-applied twice a second while it lasts (a load replaces the object).
        //  - GUEST: our own player, from the moment the host's part is loaded until 3 s after
        //    we were placed next to the host.
        //  - BOTH: every partner copy, from when it appears until it has stood within 5 m of our
        //    player for 3 s (it may first appear at the checkpoint start, before the partner is
        //    placed next to the host), 15 s at most.
        //  - M3.102, after that: a partner copy stays hidden from our enemies until enemies in
        //    the partner's OWN game see the partner (its stealth status / alerts), and is hidden
        //    again 6 s after they stop. Detection starts in the partner's game, then comes here.
        void TickJoinStealth()
        {
            {
                static bool s_on = false;
                static float s_next = 0.0f;
                const bool want = net::session::IsRunning() && !net::session::IsHost() && g_clock < g_joinHideUntil;
                const bool have = DcManager::LookupObject(SID("player")) != 0;
                if (want && have && (!s_on || g_clock >= s_next)) {
                    s_next = g_clock + 0.5f;
                    DC::Call<"set-object-invisible-to-ai">(SID("player"), 1ull);
                    DC::Call<"set-unsmellable-to-npcs">(SID("player"), 1ull);   // M3.94: dogs track by smell
                    if (!s_on) TO1_LOG("[coop] joining: enemies can't see you until 3 s after you are next to the host\n");
                    s_on = true;
                }
                else if (!want && s_on) {
                    s_on = false;
                    if (have) { DC::Call<"set-object-invisible-to-ai">(SID("player"), 0ull); DC::Call<"set-unsmellable-to-npcs">(SID("player"), 0ull); }
                    TO1_LOG("[coop] joining: enemies can see you now\n");
                }
            }
            struct Hide { StringId64 key = 0; float spawnAt = 0.0f, nearSince = -1.0f, next = 0.0f; bool on = false, done = false, stealth = false; };
            static Hide s_hide[kMaxNetPlayers];
            if (!net::session::IsRunning()) return;
            const Vector3 me = LOCATOR::GET_TRANSFORM(SID("player")).Position;
            for (NetPlayer& p : NetPlayers::Remotes()) {
                if (p.netSlot < 0 || p.netSlot >= kMaxNetPlayers) continue;
                Hide& h = s_hide[p.netSlot];
                const StringId64 npc = (p.spawned && p.npcSid && ENTITY::DOES_EXIST(p.npcSid)) ? p.npcSid : 0;
                const uintptr_t obj = npc ? static_cast<uintptr_t>(DcManager::LookupObject(npc)) : 0;
                // M3.95: keyed on the copy itself, not its game object: the lookup flicks between
                // objects for the same copy, and each flick restarted the hiding (20+ times a second)
                const StringId64 key = obj ? npc : 0;
                if (key != h.key) { h = Hide{}; h.key = key; h.spawnAt = g_clock; }
                if (!obj) continue;
                // join grace (M3.81/M3.94)
                bool grace = false;
                if (!h.done) {
                    const Vector3 pp = LOCATOR::GET_TRANSFORM(npc).Position;
                    const float dx = pp.x - me.x, dy = pp.y - me.y, dz = pp.z - me.z;
                    if (dx * dx + dy * dy + dz * dz < 25.0f) { if (h.nearSince < 0.0f) h.nearSince = g_clock; }
                    else h.nearSince = -1.0f;
                    // M3.94: and at least 8 s after it appeared -- after a checkpoint load both players start
                    // on the same spot, so "next to us" began while the partner was still loading
                    const bool over = (h.nearSince >= 0.0f && g_clock - h.nearSince > 3.0f && g_clock - h.spawnAt > 8.0f) || g_clock - h.spawnAt > 15.0f;
                    if (over) {
                        h.done = true;
                        TO1_LOG("[coop] slot %d's character: join grace over (%.1f s after it appeared)\n", p.netSlot, g_clock - h.spawnAt);
                    }
                    else grace = true;
                }
                // M3.102: after that, hidden from our enemies until enemies in the partner's own game
                // see the partner (their game reports it; coop::enemies::PartnerHiddenFromEnemies)
                const bool stealth = !grace && coop::enemies::PartnerHiddenFromEnemies(p.netSlot);
                const bool hide = grace || stealth;
                static int s_logs = 0;
                if (!hide) {
                    if (h.on) {
                        h.on = false;
                        DC::Call<"set-object-invisible-to-ai">(npc, 0ull);
                        DC::Call<"set-unsmellable-to-npcs">(npc, 0ull);
                        if (++s_logs <= 40 || s_logs % 50 == 0)
                            TO1_LOG("[coop] slot %d's character: enemies can see it now (%s, #%d)\n", p.netSlot,
                                h.stealth ? "enemies in its own game see it" : "join grace over", s_logs);
                    }
                    continue;
                }
                if (!h.on || g_clock >= h.next || h.stealth != stealth) {
                    h.next = g_clock + 0.5f;
                    DC::Call<"set-object-invisible-to-ai">(npc, 1ull);
                    DC::Call<"set-unsmellable-to-npcs">(npc, 1ull);
                    if ((!h.on || h.stealth != stealth) && (++s_logs <= 40 || s_logs % 50 == 0))
                        TO1_LOG("[coop] slot %d's character: hidden from enemies (%s, #%d)\n", p.netSlot,
                            stealth ? "enemies in its own game do not see it" : "just appeared: until it has been next to us for 3 s", s_logs);
                    h.on = true;
                    h.stealth = stealth;
                }
            }
        }

        // ---------------------------------------------------------------- after a cutscene (M3.82)
        // Each game plays the cutscene for its own player and puts it at the same scripted spot
        // afterwards -- where the partner's copy then stands too: the two ended up inside each
        // other. cinematic-playing?(0) (exe+1B2E610; 0 = the current cinematic) is polled 5 times
        // a second; when a cutscene ends, every partner copy loses its character collider
        // (npc-disable-character-collider, exe+634FD0, vtable[0x1848]) until it has stood more
        // than 1.5 m from our player for 1 s (or 20 s), then gets it back
        // (npc-enable-character-collider, exe+636180, vtable[0x1840]). Both games do this with
        // their copy, so neither player is blocked.
        // M3.97 (cutscene research step 1): which cutscene is playing. The cinematic manager is
        // the global at exe+92B7320 (getter exe+1B31910, used by cinematic-playing?): +0x98 the
        // current cinematic's name id (cinematic-playing? looks the process up by it), +0xA8 a
        // handle {object, process id} to its process (name id at process+0xC0). Ids go to the log
        // raw (decoded offline with the name list), with the manager bytes around them and the
        // cutscene's frame (cinematic-get-current-frame, no arguments).
        // M3.98 (from the M3.97 log, Nora confrontation): manager +0x98 stayed 0 -- the name is
        // the cutscene PROCESS's name id (+0xC0), e.g. cin-nor-nora-confrontation-1. The frame
        // is a float (cinematic frames at 30 per second), logged as one now.
        uint64_t CurrentCutsceneName()
        {
            const uintptr_t mgr = ReadPtr(g_base + 0x92B7320);
            uint64_t hObj = 0, procName = 0;
            uint32_t hPid = 0;
            if (mgr) {
                SafeRead(mgr + 0xA8, &hObj, 8);
                SafeRead(mgr + 0xB0, &hPid, 4);
                if (const uintptr_t p = PlausiblePtr(hObj) ? ReadPtr(hObj + 8) : 0) {
                    uint32_t pid = 0;
                    if (SafeRead(p + 0x94, &pid, 4) && pid == hPid) SafeRead(p + 0xC0, &procName, 8);
                }
            }
            return procName;
        }

        void LogCutsceneInfo(const char* when)
        {
            const float frame = std::bit_cast<float>(static_cast<uint32_t>(DC::Call<"cinematic-get-current-frame">()));
            TO1_LOG("[cutscene] %s: %016llX, frame %.0f\n", when, static_cast<unsigned long long>(CurrentCutsceneName()), frame);
        }

        // ---------------------------------------------------------------- cutscene pull (M3.99)
        // Cutscene step 3: each game starts a cutscene only for the player who walked into its
        // trigger. Whoever starts one now tells the other game (NEVT_COOP_CUTSCENE: its name, the
        // chapter part, and where that player stood just before it began); the other player is
        // moved to that spot so its own game starts the same cutscene the normal way (the story
        // scripts around it run as usual). Not when: cutscene_pull=0, no player / dead, a
        // cutscene already plays here, or we are in another chapter part. A cutscene that starts
        // from an interaction (a door, a button) is not started by standing there -- M3.109:
        // the object the friend used comes with the message and is used here (request-interact).
        struct PosSample { float t = -100.0f; Vector3 p{}; Quaternion q{}; bool cin = false; };
        PosSample g_posHist[8];
        int       g_posHistAt = 0;
        float     g_nextPosSample = 0.0f;
        // M3.109: the object our player could use (the button prompt's target), sampled with
        // the position -- sent with a cutscene start so the friend can use the same door
        uint64_t  g_lastInteract = 0;
        float     g_lastInteractAt = -100.0f;
        struct CutPull {
            bool pending = false;                          // an event arrived, not handled yet
            float recvAt = 0.0f;
            CoopCutsceneEvent e{};
            uint64_t name = 0;                             // the cutscene we were moved for
            float at = -100.0f;                            // when we were moved
            bool watching = false;                         // waiting to see whether ours starts
            uint64_t interact = 0;                         // M3.109: the object the friend used
            int presses = 0;                               // M3.111: 1 = interact-with was used
            bool lateMoved = false;                        // M3.116: moved on to the friend's last spot
        } g_cutPull;

        // ---- M3.117: skipping a cutscene skips it for the friend too ------------------------
        // (M3.116 test: the host skipped two cutscenes, the joined player had to watch them.)
        // The pause menu's "Skip Cinematic" action (exe+FE75EB, right before it looks up the
        // playing cinematic: exe+1B31910 -> manager, exe+1B32210(manager, &a, &b) -> cinematic)
        // sends the message 'cinematic-skip to the cinematic process (exe+1B8B1D0(target
        // exe+934C9C0, msg, a1..a4), a/b as boxed values of type 7); the cinematic handles it by
        // jumping to its end (exe+1B2F982). A mid hook on that menu action tells us our player
        // skipped; the friend's skip is done here the same way the menu does it.
        constexpr uint64_t kMsgCinematicSkip = 0x05B2E3E8D836C5E6ull;   // "cinematic-skip"
        std::atomic<bool> g_skipPressed{ false };
        SafetyHookMid g_hkSkipMenu;
        void hk_SkipMenu(safetyhook::Context& ctx) { (void)ctx; g_skipPressed.store(true, std::memory_order_relaxed); }
        struct SkipIn { uint64_t cin = 0; float at = -100.0f; bool waitLogged = false; } g_skipIn;
        struct SkipCheck { uint64_t cin = 0; float at = -100.0f; int tries = 0; } g_skipCheck;   // M3.118: did the seek end it?
        // cutscenes that played here lately (a friend's cutscene we already saw is not joined again)
        struct SeenCin { uint64_t cin = 0; float at = -100.0f; } g_cinSeen[8];
        int g_cinSeenAt = 0;
        bool SawCutsceneLately(uint64_t cin, float within)
        {
            for (const SeenCin& s : g_cinSeen) if (s.cin == cin && g_clock - s.at < within) return true;
            return false;
        }

        // M3.118 (M3.117 test: "skipped here too" 4 times, the cutscene played on every time). The
        // 'cinematic-skip message has no handler in the game's code: the only other user of that
        // id (exe+1B2F982) is the debug cinematic controller, reading it as a pad button. That
        // controller's skip is what is done here: the playing cinematic's process (cinematic
        // manager exe+92B7320, handle at +0xA8) is sought to its last frame with the game's seek,
        // exe+1DEB740(process, seconds) (stores the time at process+0x4AC, applied on its next
        // update), seconds = (frames - 1) / 30, frames = exe+1859040(animation, 1, -1) of
        // exe+1DE5DD0(process). The cinematic then ends the normal way.
        // 0 = sought to its end, 1 = not ready yet (try again next frame), 2 = no cinematic here
        int SkipCutsceneHere(int& framesOut)
        {
            framesOut = 0;
            const uintptr_t mgr = ReadPtr(g_base + 0x92B7320);
            if (!mgr) return 2;
            uint64_t hObj = 0;
            uint32_t hPid = 0, pid = 0;
            SafeRead(mgr + 0xA8, &hObj, 8);
            SafeRead(mgr + 0xB0, &hPid, 4);
            const uintptr_t proc = PlausiblePtr(hObj) ? ReadPtr(hObj + 8) : 0;
            if (!proc || !SafeRead(proc + 0x94, &pid, 4) || pid != hPid) return 2;
            using PlayingFn = bool(__fastcall*)(uintptr_t);
            using AnimFn = uintptr_t(__fastcall*)(uintptr_t);
            using FramesFn = int64_t(__fastcall*)(uintptr_t, int, int);
            using SeekFn = void(__fastcall*)(uintptr_t, float);
            if (!reinterpret_cast<PlayingFn>(g_base + 0x1DE7EE0)(proc)) return 1;
            const uintptr_t anim = reinterpret_cast<AnimFn>(g_base + 0x1DE5DD0)(proc);
            if (!anim) return 1;
            const int64_t frames = reinterpret_cast<FramesFn>(g_base + 0x1859040)(anim, 1, -1);
            framesOut = static_cast<int>(frames);
            if (frames < 2 || frames > 1000000) return 1;
            reinterpret_cast<SeekFn>(g_base + 0x1DEB740)(proc, (static_cast<float>(frames) - 1.0f) / 30.0f);
            return 0;
        }

        // ---- M3.112: story interactions without a cutscene ----------------------------------
        // A scripted door to the next part (Hillcrest's red "EXIT" doors) plays no cutscene and
        // is not a physical door, so neither the cutscene pull nor the door sync saw it: the
        // partner stayed behind. The game's send-event routine (exe+15734D0: out, from handle*,
        // message sid, target handle*, 4 argument pointers) carries every 'interact -- the
        // button's path (exe+1BB947E) and interact-with (exe+1BB454C) both go through it. When
        // the target is the object our own button prompt is for, our player used it. If our
        // story part then changes within 15 s (and no cutscene took the job), the partner is
        // told; a partner still in the old part is moved there and uses the same object.
        constexpr uint64_t kMsgInteract = 0xE86873F0FA4FE5EFull;   // "interact"
        std::atomic<uint64_t> g_promptObjA{ 0 };            // g_lastInteract while fresh (read by the hook)
        std::atomic<uint64_t> g_usedSeen{ 0 };              // set by the hook: our player used this object
        struct UsedObj { uint64_t obj = 0; float at = -100.0f; TaskId task{}; Vector3 p{}; Quaternion q{}; } g_used;
        struct IntPull {
            bool pending = false;                          // a message arrived, not handled yet
            float recvAt = 0.0f;
            CoopInteractEvent e{};
            int stage = 0;                                 // 1 = moved, waiting to use; 2 = used, watching
            float at = -100.0f;
            uint64_t echoObj = 0;                          // an object the sync itself used here
            float echoAt = -100.0f;
            // M3.121: the follow failed (the store exit door in Hillcrest, M3.117 test): until then
            // a joined player still in task stuckTask loads the host's task once the host is past it
            float stuckUntil = -100.0f;
            uint64_t stuckObj = 0;
            StringId64 stuckNode = 0, stuckTask = 0;
        } g_intPull;
        // M3.115: objects our player used lately (a friend's door we already went through is not used again)
        struct RecentUse { uint64_t obj = 0; float at = -100.0f; } g_usedRecent[8];
        int g_usedRecentAt = 0;
        bool UsedLately(uint64_t obj, float within)
        {
            for (const RecentUse& r : g_usedRecent) if (r.obj == obj && g_clock - r.at < within) return true;
            return false;
        }

        SafetyHookInline g_hkSendEvent;
        uintptr_t __fastcall hk_SendEvent(uintptr_t out, uintptr_t from, uint64_t msg, uintptr_t to,
            uintptr_t a5, uintptr_t a6, uintptr_t a7, uintptr_t a8)
        {
            if (msg == kMsgInteract && to) {
                const uint64_t want = g_promptObjA.load(std::memory_order_relaxed);
                uintptr_t h = 0, proc = 0; uint32_t id = 0, pid = 0; uint64_t name = 0;
                if (want && SafeRead(to, &h, 8) && SafeRead(to + 8, &id, 4) && h && SafeRead(h + 8, &proc, 8) && proc &&
                    SafeRead(proc + 0x94, &pid, 4) && pid == id && SafeRead(proc + 0xC0, &name, 8) && name == want)
                    g_usedSeen.store(name, std::memory_order_relaxed);
            }
            return g_hkSendEvent.call<uintptr_t>(out, from, msg, to, a5, a6, a7, a8);
        }

        void SamplePlayerPos()
        {
            if (g_clock < g_nextPosSample) return;
            g_nextPosSample = g_clock + 0.1f;
            const Transform t = LOCATOR::GET_TRANSFORM(SID("player"));
            if (!std::isfinite(t.Position.x) || !std::isfinite(t.Position.z)) return;
            g_posHist[g_posHistAt] = { g_clock, t.Position, t.Rotation, g_cutscenePlaying.load(std::memory_order_relaxed) };
            g_posHistAt = (g_posHistAt + 1) % 8;
            // get-best-nearby-interactable (exe+ACAF60, no arguments): the name of the object the
            // player's button prompt is for, 0 = none
            if (const uint64_t it = DC::Call<"get-best-nearby-interactable">()) {
                g_lastInteract = it;
                g_lastInteractAt = g_clock;
            }
            g_promptObjA.store(g_clock - g_lastInteractAt < 1.5f ? g_lastInteract : 0, std::memory_order_relaxed);
        }

        // where our player stood ~0.4 s before now (the cutscene may already have moved it)
        bool PosBeforeCutscene(Vector3& p, Quaternion& q)
        {
            const PosSample* best = nullptr;
            for (const PosSample& s : g_posHist) {
                if (s.t < g_clock - 2.0f) continue;
                if (s.t <= g_clock - 0.4f) { if (!best || s.t > best->t) best = &s; }
            }
            if (!best)                                     // no sample that old: the oldest recent one
                for (const PosSample& s : g_posHist)
                    if (s.t >= g_clock - 2.0f && (!best || s.t < best->t)) best = &s;
            if (!best) return false;
            p = best->p; q = best->q;
            return true;
        }

        // M3.116: the last sample taken before the cutscene began (no cutscene on yet), within 1 s
        bool PosLastBeforeCutscene(Vector3& p)
        {
            const PosSample* best = nullptr;
            for (const PosSample& s : g_posHist)
                if (!s.cin && s.t >= g_clock - 1.0f && (!best || s.t > best->t)) best = &s;
            if (!best) return false;
            p = best->p;
            return true;
        }

        void SendCutsceneStart(uint64_t name)
        {
            if (g_cutPull.name && name == g_cutPull.name && g_clock - g_cutPull.at < 20.0f) {
                TO1_LOG("[cutscene] it started here because we were moved for it -> not sent back\n");
                return;
            }
            // M3.103: a joined player not yet placed next to the host: the cutscene comes from
            // the join's load (the host saw it already) -- never pull the host into it
            if (!net::session::IsHost() && !g_where.placed && g_where.placedNode == 0) {
                TO1_LOG("[cutscene] started while we are still joining -> not sent to the friend\n");
                return;
            }
            CoopCutsceneEvent e{};
            TaskId id;
            Vector3 p; Quaternion q;
            if (!CurrentTask(id) || !PosBeforeCutscene(p, q)) {
                TO1_LOG("[cutscene] not sent to the friend (no chapter part or position)\n");
                return;
            }
            e.cin = name; e.node = id.node;
            e.pos[0] = p.x; e.pos[1] = p.y; e.pos[2] = p.z;
            e.rot[0] = q.x; e.rot[1] = q.y; e.rot[2] = q.z; e.rot[3] = q.w;
            e.interact = (g_lastInteract && g_clock - g_lastInteractAt < 1.5f) ? g_lastInteract : 0;
            Vector3 late = p;
            PosLastBeforeCutscene(late);
            e.late[0] = late.x; e.late[1] = late.y; e.late[2] = late.z;
            if (g_used.obj && (g_used.obj == e.interact || g_clock - g_used.at < 15.0f)) {
                TO1_LOG("[interact] a cutscene started after we used %016llX -> the cutscene pull takes it\n",
                    static_cast<unsigned long long>(g_used.obj));
                g_used = UsedObj{};
            }
            net::session::SendEvent(NEVT_COOP_CUTSCENE, e);
            TO1_LOG("[cutscene] told the friend: %016llX started here, at %.1f %.1f %.1f, last at %.1f %.1f %.1f (object used: %016llX %s)\n",
                static_cast<unsigned long long>(name), p.x, p.y, p.z, late.x, late.y, late.z, static_cast<unsigned long long>(e.interact),
                e.interact ? (SidName(e.interact) ? SidName(e.interact) : "?") : "none");
        }

        void TickCutscenePull(bool playing)
        {
            // M3.117: which cutscene plays here (remembered), our skip, the friend's skip
            static uint64_t s_cur = 0;
            if (playing) {
                const uint64_t now = CurrentCutsceneName();
                if (now && now != s_cur) {
                    s_cur = now;
                    g_cinSeen[g_cinSeenAt] = { now, g_clock }; g_cinSeenAt = (g_cinSeenAt + 1) % 8;
                }
                for (SeenCin& s : g_cinSeen) if (s.cin == s_cur) s.at = g_clock;
            }
            if (g_skipPressed.exchange(false, std::memory_order_relaxed)) {
                const uint64_t cin = playing ? CurrentCutsceneName() : s_cur;
                if (cin && net::session::IsConnected()) {
                    const NetSid64 e = cin;
                    net::session::SendEvent(NEVT_COOP_CUTSKIP, e);
                    TO1_LOG("[cutscene] we skipped %016llX -> told the friend\n", static_cast<unsigned long long>(cin));
                }
                else TO1_LOG("[cutscene] we skipped %016llX\n", static_cast<unsigned long long>(cin));
            }
            if (g_skipIn.cin) {
                if (g_clock - g_skipIn.at > 60.0f) {
                    TO1_LOG("[cutscene] the friend's skip of %016llX: that cutscene did not play here within 60 s\n", static_cast<unsigned long long>(g_skipIn.cin));
                    g_skipIn = SkipIn{};
                }
                else if (!g_cfg.cutscenePull) g_skipIn = SkipIn{};
                else if (playing && CurrentCutsceneName() == g_skipIn.cin) {
                    int frames = 0;
                    const int r = SkipCutsceneHere(frames);
                    if (r == 0) {
                        TO1_LOG("[cutscene] the friend skipped %016llX -> jumped to its end here too (frame %d of %d)\n",
                            static_cast<unsigned long long>(g_skipIn.cin), frames - 1, frames);
                        Flash("Your friend skipped the cutscene");
                        g_skipCheck = SkipCheck{ g_skipIn.cin, g_clock, 1 };
                        g_skipIn = SkipIn{};
                    }
                    else if (r == 2) {
                        TO1_LOG("[cutscene] the friend skipped %016llX -> could not skip here (no cinematic process found)\n", static_cast<unsigned long long>(g_skipIn.cin));
                        g_skipIn = SkipIn{};
                    }
                    else if (!g_skipIn.waitLogged) {
                        g_skipIn.waitLogged = true;           // tried again every frame until it is ready
                        TO1_LOG("[cutscene] the friend skipped %016llX -> not ready to skip yet here (frames %d), trying again\n",
                            static_cast<unsigned long long>(g_skipIn.cin), frames);
                    }
                }
            }
            // M3.118: still the same cutscene 2 s after the jump -> once more, then report it
            if (g_skipCheck.cin && g_clock - g_skipCheck.at > 2.0f) {
                if (playing && CurrentCutsceneName() == g_skipCheck.cin) {
                    const float frame = std::bit_cast<float>(static_cast<uint32_t>(DC::Call<"cinematic-get-current-frame">()));
                    if (g_skipCheck.tries < 2) {
                        int frames = 0;
                        const int r = SkipCutsceneHere(frames);
                        TO1_LOG("[cutscene] %016llX still plays 2 s after the jump (frame %.0f) -> jumping again (%d)\n",
                            static_cast<unsigned long long>(g_skipCheck.cin), frame, r);
                        g_skipCheck.at = g_clock; ++g_skipCheck.tries;
                    }
                    else {
                        TO1_LOG("[cutscene] %016llX still plays after 2 jumps to its end (frame %.0f) -> the skip did not work here\n",
                            static_cast<unsigned long long>(g_skipCheck.cin), frame);
                        g_skipCheck = SkipCheck{};
                    }
                }
                else {
                    TO1_LOG("[cutscene] the friend's skip worked here: %016llX is over\n", static_cast<unsigned long long>(g_skipCheck.cin));
                    g_skipCheck = SkipCheck{};
                }
            }

            CutPull& c = g_cutPull;
            if (c.pending) {
                c.pending = false;
                const CoopCutsceneEvent& e = c.e;
                const char* skip = nullptr;
                TaskId id;
                if (g_clock - c.recvAt > 3.0f) skip = "the message is too old (we were loading)";
                else if (!g_cfg.cutscenePull) skip = "Join friend's cutscenes is off";
                else if (!ENTITY::DOES_EXIST(SID("player")) || ENTITY::GET_HEALTH(SID("player")) <= 0.0f) skip = "no player here (loading or dead)";
                else if (playing) skip = "a cutscene already plays here";
                else if (!CurrentTask(id) || id.node != e.node) skip = "we are in another chapter part";
                // M3.117 (M3.116 test: the host had skipped ahead; the joined player's later start
                // of the same cutscene pulled the host 615 m back into the old area)
                else if (SawCutsceneLately(e.cin, 900.0f)) skip = "we saw that cutscene already (we are past it)";
                else {
                    const Vector3 me = LOCATOR::GET_TRANSFORM(SID("player")).Position;
                    const float fx = e.pos[0] - me.x, fy = e.pos[1] - me.y, fz = e.pos[2] - me.z;
                    if (fx * fx + fy * fy + fz * fz > 150.0f * 150.0f) skip = "it is more than 150 m away (we are probably past it)";
                }
                if (skip) {
                    TO1_LOG("[cutscene] the friend started %016llX -> not moved there: %s\n", static_cast<unsigned long long>(e.cin), skip);
                }
                else {
                    const Vector3 p{ e.pos[0], e.pos[1], e.pos[2] };
                    const Vector3 me = LOCATOR::GET_TRANSFORM(SID("player")).Position;
                    const float dx = p.x - me.x, dy = p.y - me.y, dz = p.z - me.z;
                    const float d = std::sqrt(dx * dx + dy * dy + dz * dz);
                    if (d > 2.0f) TeleportPlayer(p, Quaternion{ e.rot[0], e.rot[1], e.rot[2], e.rot[3] });
                    c.name = e.cin; c.at = g_clock; c.watching = true;
                    c.interact = e.interact; c.presses = 0; c.lateMoved = false;
                    Flash("Your friend started a cutscene - joining it");
                    TO1_LOG("[cutscene] the friend started %016llX -> %s (%.1f m away)\n",
                        static_cast<unsigned long long>(e.cin), d > 2.0f ? "moved to where it started" : "already there", d);
                }
            }
            if (c.watching) {
                if (playing) {
                    c.watching = false;
                    const uint64_t here = CurrentCutsceneName();
                    TO1_LOG("[cutscene] the cutscene started here too, %.1f s after we were moved (%s)\n", g_clock - c.at,
                        here == c.name ? "the same one" : "a DIFFERENT one");
                }
                // M3.109: a cutscene that starts from an interaction (a door) does not start by
                // standing there -- use the same object the friend used. M3.111: request-interact
                // (M3.109) only marks the object as wanted, the player still had to press the
                // button. interact-with(object, character, #f) (exe+1BB4320) does what the button
                // does: the object's interaction controller ([object process+0x4A8] -> vtable[0x10])
                // is given the character (no character -> the player) and the object gets the
                // 'interact event. M3.118: the mod passed (player, object) until M3.117, so the
                // game looked for an interaction controller on the player and nothing happened
                // (M3.117 test: the store's exit door). Doors that seemed to work started their
                // cutscene from the spot alone. Once only (a second one
                // during the door animation could break it), as soon as our own button prompt is
                // for that object, or after 3 s anyway.
                else if (c.interact && c.presses == 0 && g_clock - c.at > 0.6f) {
                    const uint64_t ours = DC::Call<"get-best-nearby-interactable">();
                    if (!ENTITY::DOES_EXIST(c.interact)) {
                        TO1_LOG("[cutscene] the object the friend used (%016llX) is not here -> not used\n",
                            static_cast<unsigned long long>(c.interact));
                        c.presses = 1;
                    }
                    else if (ours == c.interact || g_clock - c.at > 3.0f) {
                        c.presses = 1;
                        g_intPull.echoObj = c.interact; g_intPull.echoAt = g_clock;
                        DC::Call<"interact-with">(c.interact, SID("player"), 0ull);
                        TO1_LOG("[cutscene] the cutscene did not start by standing there -> using the object the friend used: %016llX \"%s\" (%.1f s after the move; our button prompt is for %016llX)\n",
                            static_cast<unsigned long long>(c.interact), SidName(c.interact) ? SidName(c.interact) : "?",
                            g_clock - c.at, static_cast<unsigned long long>(ours));
                    }
                }
                // M3.116 (M3.115 test: the friend vaulted down into the Jesse cutscene; the spot ~0.4 s
                // before was still up on the ledge, 1.3 m from the host, whose cutscene never
                // started until it jumped down too): not started 1.2 s after the move -> move on to
                // where the friend stood in its last sample before the cutscene
                else if (!c.interact && !c.lateMoved && g_clock - c.at > 1.2f) {
                    c.lateMoved = true;
                    const Vector3 late{ c.e.late[0], c.e.late[1], c.e.late[2] };
                    const Vector3 me = LOCATOR::GET_TRANSFORM(SID("player")).Position;
                    const float dx = late.x - me.x, dy = late.y - me.y, dz = late.z - me.z;
                    const float d = std::sqrt(dx * dx + dy * dy + dz * dz);
                    if (std::isfinite(d) && (late.x != 0.0f || late.y != 0.0f || late.z != 0.0f) && d > 0.5f) {
                        TeleportPlayer(late, Quaternion{ c.e.rot[0], c.e.rot[1], c.e.rot[2], c.e.rot[3] });
                        TO1_LOG("[cutscene] not started 1.2 s after the move -> moved on to where the friend was last (%.1f m away)\n", d);
                    }
                    else TO1_LOG("[cutscene] not started 1.2 s after the move; already at the friend's last spot (%.1f m away)\n", d);
                }
                else if (g_clock - c.at > 6.0f) {
                    c.watching = false;
                    TO1_LOG("[cutscene] the cutscene did NOT start here within 6 s of being moved (%016llX; it probably starts from an interaction, or our story is not that far yet)\n",
                        static_cast<unsigned long long>(c.name));
                    Flash("The cutscene did not start here - catch up with your friend");
                }
            }
        }

        void TickInteractPull(bool playing)
        {
            // M3.134: not in No Return -- the run manager follows the host there. (M3.132 test: the
            // host's use of the map board was replayed in the joined player's hideout.)
            if (InNoReturn()) {
                g_usedSeen.store(0, std::memory_order_relaxed);
                g_used = UsedObj{};
                g_intPull.pending = false; g_intPull.stage = 0;
                return;
            }
            // ---- sender: our player used an object; did the story go on?
            if (const uint64_t u = g_usedSeen.exchange(0, std::memory_order_relaxed)) {
                TaskId id; Vector3 p; Quaternion q;
                if (u == g_intPull.echoObj && g_clock - g_intPull.echoAt < 20.0f) {   // the sync used it here
                    TO1_LOG("[interact] the game took our use of %016llX (the follow)\n", static_cast<unsigned long long>(u));
                }
                else if (CurrentTask(id) && PosBeforeCutscene(p, q)) {
                    g_used = UsedObj{ u, g_clock, id, p, q };
                    g_usedRecent[g_usedRecentAt] = { u, g_clock }; g_usedRecentAt = (g_usedRecentAt + 1) % 8;
                    TO1_LOG("[interact] we used %016llX \"%s\" (part %016llX task %016llX)\n", static_cast<unsigned long long>(u),
                        SidName(u) ? SidName(u) : "?", static_cast<unsigned long long>(id.node), static_cast<unsigned long long>(id.task));
                }
            }
            // M3.115: when our own scripted scene (animated camera, outside combat) began
            static float s_sceneSince = -1.0f;
            if (!g_sceneHide.load(std::memory_order_relaxed)) s_sceneSince = -1.0f;
            else if (s_sceneSince < 0.0f) s_sceneSince = g_clock;
            if (g_used.obj) {
                TaskId id;
                if (g_clock - g_used.at > 15.0f) {
                    g_used = UsedObj{};                    // an ordinary use (a drawer, a pickup): nothing to share
                }
                // M3.115 (M3.113 test: the store's exit door was not followed): its door animation is
                // a 17 s scripted scene and the story part only changes after it, past the 15 s
                // above. A scene of 4 s or more that starts within 3 s of using the object is told
                // to the friend at once, with newTask == oldTask (short climbs / squeezes are skipped)
                else if (!playing && s_sceneSince >= 0.0f && s_sceneSince - g_used.at < 3.0f && g_clock - s_sceneSince >= 4.0f &&
                    CurrentTask(id) && id.task == g_used.task.task) {
                    CoopInteractEvent e{};
                    e.obj = g_used.obj; e.node = g_used.task.node; e.oldTask = g_used.task.task; e.newTask = g_used.task.task;
                    e.pos[0] = g_used.p.x; e.pos[1] = g_used.p.y; e.pos[2] = g_used.p.z;
                    e.rot[0] = g_used.q.x; e.rot[1] = g_used.q.y; e.rot[2] = g_used.q.z; e.rot[3] = g_used.q.w;
                    net::session::SendEvent(NEVT_COOP_INTERACT, e);
                    TO1_LOG("[interact] using %016llX started a scripted scene (%.1f s so far) -> told the friend\n",
                        static_cast<unsigned long long>(e.obj), g_clock - s_sceneSince);
                    g_used = UsedObj{};
                }
                else if (!playing && CurrentTask(id) && id.task && id.task != g_used.task.task) {
                    CoopInteractEvent e{};
                    e.obj = g_used.obj; e.node = g_used.task.node; e.oldTask = g_used.task.task; e.newTask = id.task;
                    e.pos[0] = g_used.p.x; e.pos[1] = g_used.p.y; e.pos[2] = g_used.p.z;
                    e.rot[0] = g_used.q.x; e.rot[1] = g_used.q.y; e.rot[2] = g_used.q.z; e.rot[3] = g_used.q.w;
                    net::session::SendEvent(NEVT_COOP_INTERACT, e);
                    TO1_LOG("[interact] the story went on %.1f s after we used %016llX (task %016llX -> %016llX) -> told the friend\n",
                        g_clock - g_used.at, static_cast<unsigned long long>(e.obj),
                        static_cast<unsigned long long>(e.oldTask), static_cast<unsigned long long>(e.newTask));
                    g_used = UsedObj{};
                }
            }

            // ---- receiver: follow the friend through the same object
            IntPull& r = g_intPull;
            if (r.pending) {
                r.pending = false;
                const CoopInteractEvent& e = r.e;
                const char* skip = nullptr;
                TaskId id;
                if (g_clock - r.recvAt > 3.0f) skip = "the message is too old (we were loading)";
                else if (!g_cfg.cutscenePull) skip = "Join friend's cutscenes is off";
                else if (!ENTITY::DOES_EXIST(SID("player")) || ENTITY::GET_HEALTH(SID("player")) <= 0.0f) skip = "no player here (loading or dead)";
                else if (playing) skip = "a cutscene plays here";
                else if (!CurrentTask(id)) skip = "no story part here";
                else if (id.node != e.node || id.task != e.oldTask) skip = "we are not in that story part (past it already, or elsewhere)";
                else if (!ENTITY::DOES_EXIST(e.obj)) skip = "that object is not here";
                else if (UsedLately(e.obj, 120.0f)) skip = "we used it ourselves already";
                else if (e.newTask == e.oldTask && g_sceneHide.load(std::memory_order_relaxed)) skip = "a scripted scene plays here";
                else if (e.newTask == e.oldTask && DC::Call<"player-in-combat?">() != 0) skip = "we are in a fight";
                if (skip) {
                    TO1_LOG("[interact] the friend used %016llX%s -> not followed: %s\n", static_cast<unsigned long long>(e.obj),
                        e.newTask == e.oldTask ? " (a scripted scene)" : " and went on", skip);
                }
                else {
                    const Vector3 p{ e.pos[0], e.pos[1], e.pos[2] };
                    const Vector3 me = LOCATOR::GET_TRANSFORM(SID("player")).Position;
                    const float dx = p.x - me.x, dy = p.y - me.y, dz = p.z - me.z;
                    const float d = std::sqrt(dx * dx + dy * dy + dz * dz);
                    if (d > 2.0f) TeleportPlayer(p, Quaternion{ e.rot[0], e.rot[1], e.rot[2], e.rot[3] });
                    r.stage = 1; r.at = g_clock;
                    Flash(e.newTask == e.oldTask ? "Your friend opened the way - following them" : "Your friend went on - following them");
                    TO1_LOG("[interact] the friend used %016llX \"%s\"%s -> %s (%.1f m away)\n", static_cast<unsigned long long>(e.obj),
                        SidName(e.obj) ? SidName(e.obj) : "?", e.newTask == e.oldTask ? " (a scripted scene)" : " and went on",
                        d > 2.0f ? "moved there" : "already there", d);
                }
            }
            if (r.stage == 1) {
                if (playing) { r.stage = 0; TO1_LOG("[interact] a cutscene started here -> following done\n"); }
                else if (g_clock - r.at > 0.6f) {
                    const uint64_t ours = DC::Call<"get-best-nearby-interactable">();
                    if (ours == r.e.obj || g_clock - r.at > 3.0f) {
                        r.echoObj = r.e.obj; r.echoAt = g_clock;
                        DC::Call<"interact-with">(r.e.obj, SID("player"), 0ull);
                        TO1_LOG("[interact] used %016llX here (%.1f s after the move; our button prompt is for %016llX)\n",
                            static_cast<unsigned long long>(r.e.obj), g_clock - r.at, static_cast<unsigned long long>(ours));
                        r.stage = 2; r.at = g_clock;
                    }
                }
            }
            else if (r.stage == 2) {
                TaskId id;
                const bool sceneHere = r.e.newTask == r.e.oldTask && g_sceneHide.load(std::memory_order_relaxed);   // M3.115
                if (playing || sceneHere || (CurrentTask(id) && id.task && id.task != r.e.oldTask)) {
                    TO1_LOG("[interact] followed the friend: %s %.1f s after using the object\n",
                        playing ? "a cutscene started" : sceneHere ? "the scripted scene started" : "new story part", g_clock - r.at);
                    r.stage = 0;
                }
                else if (g_clock - r.at > 15.0f) {
                    TO1_LOG("[interact] the story did not go on here within 15 s of using the object\n");
                    r.stage = 0;
                    if (!net::session::IsHost() && g_where.have) {
                        r.stuckUntil = g_clock + 90.0f; r.stuckObj = r.e.obj;
                        r.stuckNode = r.e.node; r.stuckTask = r.e.oldTask;
                        TO1_LOG("[interact] backup: if the host's story goes past task %016llX in the next 90 s while we are still in it, we load the host's checkpoint\n",
                            static_cast<unsigned long long>(r.stuckTask));
                        Flash("Could not follow your friend - you will be loaded to them once they are through");
                    }
                    else Flash("Could not follow your friend - go through where they went");
                }
            }

            // ---- M3.121 backup: the follow failed and we are stuck before the door. Once the host's
            // story is past that task (same chapter part), load the host's checkpoint -- the same
            // load as when the host reloads. The chapter-part follow does not do it: within one part
            // a different task is never loaded (M3.117 test: stuck until the host reloaded).
            if (r.stuckUntil > 0.0f) {
                TaskId id;
                const bool haveTask = ENTITY::DOES_EXIST(SID("player")) && CurrentTask(id);
                const char* done = nullptr;
                // a cutscene on the host's screen right after the door does not use up the 90 s
                if (g_where.w.flags & kCoopWhereHostInCutscene) r.stuckUntil = (std::max)(r.stuckUntil, g_clock + 15.0f);
                if (g_clock > r.stuckUntil) done = "the host's story did not go on within 90 s -> backup off";
                else if (haveTask && id.task != r.stuckTask) done = "our story went on by itself -> backup not needed";
                else if (!net::session::IsConnected() || !g_where.have) done = "no longer connected";
                else if (haveTask && !playing && g_where.w.node == r.stuckNode && g_where.w.task && g_where.w.task != r.stuckTask
                    && !(g_where.w.flags & kCoopWhereHostInCutscene) && !g_where.forceReload && !g_where.loadIssued) {
                    TO1_LOG("[interact] backup: the host is past %016llX \"%s\" (host task %016llX, ours still %016llX) -> loading the host's checkpoint\n",
                        static_cast<unsigned long long>(r.stuckObj), SidName(r.stuckObj) ? SidName(r.stuckObj) : "?",
                        static_cast<unsigned long long>(g_where.w.task), static_cast<unsigned long long>(id.task));
                    Flash("Your friend is through - loading you to them...");
                    g_where.loadIssued = true;
                    g_where.loadAt = g_clock;
                    g_where.placed = false;
                    g_where.playerSince = g_clock;
                    coop::enemies::Reset(); coop::logshare::Reset();
                    coop::world::Reset();
                    PlayTaskFromMod(g_where.w.node, g_where.w.task);
                    r.stuckUntil = -100.0f;
                }
                if (done) {
                    TO1_LOG("[interact] backup: %s\n", done);
                    r.stuckUntil = -100.0f;
                }
            }
        }

        // ---- M3.116: pushed objects (M3.115 test screenshot: a dumpster the host pushed stayed
        // put on the joined player's screen) ------------------------------------------------
        // Push objects (dumpsters, carts) are interactables: the button prompt is for them while
        // the player grabs one. Every object the prompt was for in the last 30 s is watched; one
        // that moved more than 0.3 m from where it was first seen, within 5 m of our player, is
        // being moved by us -> its position goes to the partner ~7 times a second, and once more
        // when it stood still for 1 s. Doors (rotated, synced on their own) and objects that went
        // away (pickups) are left out. The receiver puts its copy there (set-object-locator).
        struct Movable { uint64_t obj = 0; Vector3 home{}; float seenAt = -100.0f, sentAt = -100.0f, stillSince = -1.0f, rxAt = -100.0f; Vector3 sent{}; bool moving = false; };
        Movable g_movables[8];
        struct ObjMoveIn { bool pending = false; float at = 0.0f; CoopObjMoveEvent e{}; };
        ObjMoveIn g_objIn[8];
        // M3.118 (M3.117 test: only the first dumpster synced; every later one came in as "not
        // here"): pushed objects spawned at run time get a different id in each game. The friend's
        // id -> our own object, found by the spot it stood at before the push (CoopObjMoveEvent.home)
        struct ObjMap { uint64_t remote = 0, local = 0; float at = -100.0f; } g_objMap[16];
        int g_objMapAt = 0;

        float Dist3(const Vector3& a, const Vector3& b)
        {
            const float dx = a.x - b.x, dy = a.y - b.y, dz = a.z - b.z;
            return std::sqrt(dx * dx + dy * dy + dz * dz);
        }

        // a pickup (a bottle) moves because it is carried, not pushed
        bool PickupName(uint64_t obj)
        {
            const char* n = SidName(obj);
            // M3.122 (M3.121 test, the bow stalker): the bow on the corpse ("holster-long-gun-19")
            // and the corpse's grab prompt ("int-res-yard-bow-grab-1") were "pushed" to the friend
            return n && (std::strstr(n, "pickup") || std::strncmp(n, "item-", 5) == 0
                || std::strncmp(n, "holster-", 8) == 0 || std::strncmp(n, "int-", 4) == 0);
        }

        // M3.118: the game's list of interactable objects (what get-closest-enabled-interactable,
        // exe+ACAFA0, walks): count at exe+40E9CE8, entries of 0x18 bytes at exe+40E9CF0 = {handle
        // object (+8 = process), process id}, current while [system 1 (exe+1270A80(1, 0)) + 0x40]
        // == [exe+40EAEF0]. The nearest one (not a door or a pickup) within maxDist of pos.
        // -1 = the list is not current right now (try again), else the number of entries looked at.
        int NearestInteractable(const Vector3& pos, float maxDist, uint64_t& found, float& foundDist)
        {
            found = 0; foundDist = maxDist;
            using SysFn = uintptr_t(__fastcall*)(int, int);
            const uintptr_t sys1 = reinterpret_cast<SysFn>(g_base + 0x1270A80)(1, 0);
            uint64_t gen = 0, listGen = 0;
            if (!sys1 || !SafeRead(sys1 + 0x40, &gen, 8) || !SafeRead(g_base + 0x40EAEF0, &listGen, 8) || gen != listGen) return -1;
            int32_t n = 0;
            if (!SafeRead(g_base + 0x40E9CE8, &n, 4) || n <= 0) return 0;
            if (n > 2048) n = 2048;
            for (int i = 0; i < n; ++i) {
                const uintptr_t entry = g_base + 0x40E9CF0 + static_cast<uintptr_t>(i) * 0x18;
                uint64_t h = 0; uint32_t pid = 0, procPid = 0; uint64_t name = 0;
                if (!SafeRead(entry, &h, 8) || !SafeRead(entry + 8, &pid, 4) || !h || !pid || !PlausiblePtr(h)) continue;
                const uintptr_t proc = ReadPtr(h + 8);
                if (!proc || !SafeRead(proc + 0x94, &procPid, 4) || procPid != pid || !SafeRead(proc + 0xC0, &name, 8) || !name) continue;
                if (PickupName(name)) continue;
                if (const char* nm = SidName(name); nm && std::strncmp(nm, "door-", 5) == 0) continue;
                const Vector3 at = LOCATOR::GET_TRANSFORM(name).Position;
                if (!std::isfinite(at.x)) continue;
                const float d = Dist3(at, pos);
                if (d < foundDist) { foundDist = d; found = name; }
            }
            return n;
        }

        Movable* FindMovable(uint64_t obj, bool add)
        {
            for (Movable& m : g_movables) if (m.obj == obj) return &m;
            if (!add) return nullptr;
            Movable* slot = nullptr;
            for (Movable& m : g_movables) if (!m.obj) { slot = &m; break; }
            if (!slot)                                         // the oldest one that is not moving
                for (Movable& m : g_movables) if (!m.moving && (!slot || m.seenAt < slot->seenAt)) slot = &m;
            if (!slot) return nullptr;
            *slot = Movable{};
            slot->obj = obj;
            return slot;
        }

        void TickObjSync()
        {
            // ---- receiver: apply the partner's latest positions
            for (ObjMoveIn& in : g_objIn) {
                if (!in.pending) continue;
                in.pending = false;
                const CoopObjMoveEvent& e = in.e;
                // which object here: the same id (named objects), one found before, or the nearest
                // interactable at the spot it stood at in the friend's game before this push
                uint64_t obj = 0;
                const char* how = "same id";
                if (ENTITY::DOES_EXIST(e.obj)) obj = e.obj;
                else {
                    for (ObjMap& mp : g_objMap)
                        if (mp.remote == e.obj && mp.local && ENTITY::DOES_EXIST(mp.local)) { obj = mp.local; mp.at = g_clock; how = "found before"; break; }
                    if (!obj) {
                        const Vector3 home{ e.home[0], e.home[1], e.home[2] };
                        uint64_t found = 0; float dist = 0.0f;
                        const int looked = NearestInteractable(home, 1.5f, found, dist);
                        if (looked < 0 && g_clock - in.at < 1.0f) { in.pending = true; continue; }   // the list is not current this frame
                        if (!found) {
                            static uint64_t s_missLogged = 0;
                            if (s_missLogged != e.obj) {
                                s_missLogged = e.obj;
                                TO1_LOG("[objsync] the friend moves %016llX (from %.1f %.1f %.1f): nothing here at that spot (%d interactables looked at)\n",
                                    static_cast<unsigned long long>(e.obj), home.x, home.y, home.z, looked);
                            }
                            continue;
                        }
                        ObjMap& mp = g_objMap[g_objMapAt]; g_objMapAt = (g_objMapAt + 1) % 16;
                        mp = ObjMap{ e.obj, found, g_clock };
                        obj = found;
                        TO1_LOG("[objsync] the friend's %016llX is our %016llX \"%s\" (%.2f m from where it stood in their game)\n",
                            static_cast<unsigned long long>(e.obj), static_cast<unsigned long long>(found), SidName(found) ? SidName(found) : "?", dist);
                        how = "found by its spot";
                    }
                }
                Movable* m = FindMovable(obj, true);
                // both push it at once: the host's push wins (M3.117 test: it went back and forth)
                if (m && m->moving && g_clock - m->sentAt < 0.5f && net::session::IsHost()) {
                    static float s_conflictLogged = -100.0f;
                    if (g_clock - s_conflictLogged > 5.0f) {
                        s_conflictLogged = g_clock;
                        TO1_LOG("[objsync] we both move %016llX -> ours wins (host)\n", static_cast<unsigned long long>(obj));
                    }
                    continue;
                }
                const Vector3 p{ e.pos[0], e.pos[1], e.pos[2] };
                LOCATOR::SET_OBJECT_LOCATOR(obj, MEMORY::ALLOC_BOUND_FRAME(p, Quaternion{ e.rot[0], e.rot[1], e.rot[2], e.rot[3] }));
                if (m) {
                    if (g_clock - m->rxAt > 5.0f)
                        TO1_LOG("[objsync] the friend moves %016llX \"%s\" (%s) -> moved here too (%.1f %.1f %.1f)\n", static_cast<unsigned long long>(obj),
                            SidName(obj) ? SidName(obj) : "?", how, p.x, p.y, p.z);
                    m->rxAt = g_clock; m->home = p; m->sent = p; m->moving = false; m->stillSince = -1.0f; m->seenAt = g_clock;
                }
                if (e.final) TO1_LOG("[objsync] %016llX stopped at %.1f %.1f %.1f (the friend's push)\n", static_cast<unsigned long long>(obj), p.x, p.y, p.z);
            }

            // ---- sender: watch what our button prompt is for
            static float s_next = 0.0f;
            if (g_clock < s_next) return;
            s_next = g_clock + 0.1f;
            if (!ENTITY::DOES_EXIST(SID("player"))) return;
            if (g_lastInteract && g_clock - g_lastInteractAt < 0.5f) {
                const char* n = SidName(g_lastInteract);
                const bool door = n && std::strncmp(n, "door-", 5) == 0;
                if (!door && !PickupName(g_lastInteract) && ENTITY::DOES_EXIST(g_lastInteract)) {   // M3.118: no pickups
                    Movable* m = FindMovable(g_lastInteract, false);
                    if (!m && (m = FindMovable(g_lastInteract, true)) != nullptr) {
                        m->home = m->sent = LOCATOR::GET_TRANSFORM(g_lastInteract).Position;
                    }
                    if (m) m->seenAt = g_clock;
                }
            }
            const Vector3 me = LOCATOR::GET_TRANSFORM(SID("player")).Position;
            // M3.122 (M3.121 test: the host's bow pickup moved by its pick-up scene was sent as a
            // push -- the friend's PC has no names, so the name filter above does nothing there):
            // what moves during a cutscene / scripted scene, or within 2 s after, is the scene's
            // doing. A push not under way yet starts again from where the object is now.
            const bool sceneNow = SceneWithin(2.0f);
            for (Movable& m : g_movables) {
                if (!m.obj) continue;
                if (!ENTITY::DOES_EXIST(m.obj) || (!m.moving && g_clock - m.seenAt > 30.0f)) { m = Movable{}; continue; }
                if (g_clock - m.rxAt < 2.0f) continue;         // the partner moves it right now
                const Transform t = LOCATOR::GET_TRANSFORM(m.obj);
                if (!std::isfinite(t.Position.x)) continue;
                if (sceneNow && !m.moving) { m.home = m.sent = t.Position; continue; }
                const bool isNear = Dist3(t.Position, me) < 5.0f;
                const float step = Dist3(t.Position, m.sent);
                auto send = [&](uint8_t fin) {
                    CoopObjMoveEvent e{};
                    e.obj = m.obj;
                    e.pos[0] = t.Position.x; e.pos[1] = t.Position.y; e.pos[2] = t.Position.z;
                    e.rot[0] = t.Rotation.x; e.rot[1] = t.Rotation.y; e.rot[2] = t.Rotation.z; e.rot[3] = t.Rotation.w;
                    e.final = fin;
                    e.home[0] = m.home.x; e.home[1] = m.home.y; e.home[2] = m.home.z;   // M3.118: where this push began
                    net::session::SendEvent(NEVT_COOP_OBJMOVE, e);
                    m.sent = t.Position; m.sentAt = g_clock; m.seenAt = g_clock;
                };
                // M3.118 (M3.117 test: a bottle the friend picked up was "pushed"): lifted more than
                // 0.6 m -> carried, not pushed; forgotten
                if (std::fabs(t.Position.y - m.home.y) > 0.6f) {
                    TO1_LOG("[objsync] %016llX was lifted %.1f m -> carried, not pushed: not synced\n",
                        static_cast<unsigned long long>(m.obj), t.Position.y - m.home.y);
                    if (m.moving) send(1);
                    m = Movable{};
                    continue;
                }
                if (!m.moving) {
                    if (isNear && Dist3(t.Position, m.home) > 0.3f) {
                        m.moving = true; m.stillSince = -1.0f;
                        TO1_LOG("[objsync] we move %016llX \"%s\" (%.1f m from where it was) -> sending it to the friend\n",
                            static_cast<unsigned long long>(m.obj), SidName(m.obj) ? SidName(m.obj) : "?", Dist3(t.Position, m.home));
                        send(0);
                    }
                    continue;
                }
                if (step > 0.05f) {
                    m.stillSince = -1.0f;
                    if (g_clock - m.sentAt >= 0.15f) send(0);
                }
                else if (m.stillSince < 0.0f) m.stillSince = g_clock;
                else if (g_clock - m.stillSince > 1.0f) {
                    send(1);
                    m.moving = false; m.home = t.Position;
                    TO1_LOG("[objsync] %016llX stopped at %.1f %.1f %.1f -> told the friend\n", static_cast<unsigned long long>(m.obj), t.Position.x, t.Position.y, t.Position.z);
                }
            }
        }

        // ---- M3.120: riding a vehicle (user: the car scene at the end of Hillcrest "isnt synced
        // at all") ---------------------------------------------------------------------------
        // Jesse's truck chase (story tasks res-downhill-*) runs in each game on its own, so the
        // partner's world position was nowhere near our truck. The player rides the truck
        // (parented to it: get-object-parent, exe+D46360, gives the parent's name), and the chase
        // vehicles move along the game's two rail movers (exe+4182068, 0x48 bytes each; the
        // distance along the path is a float at +0x20 -- rail-mover-offset-arc-length,
        // exe+113C6D0, only adds to it; a mover number above 1 asserts). Each game sends, 15 times
        // a second while riding or while a mover moves, its player's place in the vehicle's space
        // and both distances (NEVT_COOP_RIDE). The receiver puts the partner's copy at that spot
        // of its own vehicle (RidePlacement, collision off meanwhile); the joined player's movers
        // follow the host's (same story task, ours moving too), so both trucks are at one place.
        constexpr uintptr_t kRailMovers = 0x4182068;
        float RailArc(int i) { float f = 0.0f; SafeRead(g_base + kRailMovers + static_cast<uintptr_t>(i) * 0x48 + 0x20, &f, 4); return f; }
        bool SetRailArc(int i, float v) { return std::isfinite(v) && SafeWriteF32(g_base + kRailMovers + static_cast<uintptr_t>(i) * 0x48 + 0x20, v); }
        struct RideIn { bool have = false, fresh = false; float at = -100.0f, prevAt = -100.0f; float prevArc[2]{}; float vel[2]{}; CoopRideEvent e{}; };
        RideIn g_rideIn[kMaxNetPlayers];
        bool g_rideColliderOff[kMaxNetPlayers] = {};
        StringId64 g_rideCopy[kMaxNetPlayers] = {};
        uint64_t g_myParent = 0;
        Vector3 g_myLpos{};

        void TickRide()
        {
            static float s_next = 0.0f, s_log = 0.0f, s_railLog = 0.0f;
            static float s_last[2] = { 0.0f, 0.0f }, s_moveAt[2] = { -100.0f, -100.0f };
            static uint64_t s_parentLogged = 0;
            static bool s_wasSending = false;
            float arc[2];
            for (int i = 0; i < 2; ++i) {
                arc[i] = RailArc(i);
                if (std::fabs(arc[i] - s_last[i]) > 0.001f) s_moveAt[i] = g_clock;
                s_last[i] = arc[i];
            }
            const bool moving[2] = { g_clock - s_moveAt[0] < 0.5f, g_clock - s_moveAt[1] < 0.5f };

            uint64_t parent = 0;
            if (ENTITY::DOES_EXIST(SID("player"))) {
                parent = DC::Call<"get-object-parent">(SID("player"));
                if (parent && !ENTITY::DOES_EXIST(parent)) parent = 0;
            }
            if (parent != s_parentLogged) {
                if (parent) {
                    const Vector3 pp = LOCATOR::GET_TRANSFORM(parent).Position;
                    TO1_LOG("[ride] our player rides on %016llX \"%s\" (at %.1f %.1f %.1f) | rail 0: %.1f, rail 1: %.1f\n", static_cast<unsigned long long>(parent),
                        SidName(parent) ? SidName(parent) : "?", pp.x, pp.y, pp.z, arc[0], arc[1]);
                }
                else TO1_LOG("[ride] our player got off %016llX \"%s\"\n", static_cast<unsigned long long>(s_parentLogged),
                    SidName(s_parentLogged) ? SidName(s_parentLogged) : "?");
                s_parentLogged = parent;
            }
            // M3.122 (M3.121 test: the bow stalker's struggle parented the player to the planks for
            // 0.4 s and the friend's copy jumped there): a parent counts as a ride after 1 s
            static uint64_t s_heldParent = 0;
            static float s_heldSince = 0.0f;
            if (parent != s_heldParent) { s_heldParent = parent; s_heldSince = g_clock; }
            if (parent && g_clock - s_heldSince < 1.0f) parent = 0;
            g_myParent = parent;
            Vector3 lpos{}; Quaternion lrot{};
            if (parent) {
                const Transform me = LOCATOR::GET_TRANSFORM(SID("player"));
                const Transform pt = LOCATOR::GET_TRANSFORM(parent);
                const Quaternion inv{ -pt.Rotation.x, -pt.Rotation.y, -pt.Rotation.z, pt.Rotation.w };
                lpos = inv.rotate(me.Position - pt.Position);
                lrot = inv * me.Rotation;
                g_myLpos = lpos;
            }

            // ---- send
            const bool want = parent || moving[0] || moving[1];
            if ((want || s_wasSending) && g_clock >= s_next && net::session::IsConnected()) {
                s_next = g_clock + 1.0f / 15.0f;
                CoopRideEvent e{};
                TaskId id;
                e.parent = parent;
                e.task = CurrentTask(id) ? id.task : 0;
                e.lpos[0] = lpos.x; e.lpos[1] = lpos.y; e.lpos[2] = lpos.z;
                e.lrot[0] = lrot.x; e.lrot[1] = lrot.y; e.lrot[2] = lrot.z; e.lrot[3] = lrot.w;
                e.arc[0] = arc[0]; e.arc[1] = arc[1];
                e.flags = (parent ? 1 : 0) | (moving[0] ? 2 : 0) | (moving[1] ? 4 : 0);
                net::session::SendEvent(NEVT_COOP_RIDE, e);
                s_wasSending = want;
            }
            if (want && g_clock - s_log > 2.0f) {
                s_log = g_clock;
                TO1_LOG("[ride] %s%s%s | rail 0: %.1f%s | rail 1: %.1f%s | in the vehicle at %.2f %.2f %.2f\n", parent ? "riding " : "not riding",
                    parent ? (SidName(parent) ? SidName(parent) : "?") : "", "", arc[0], moving[0] ? " (moving)" : "", arc[1], moving[1] ? " (moving)" : "",
                    lpos.x, lpos.y, lpos.z);
            }

            // ---- joined player: our rail movers follow the host's (same story task, ours moving too)
            if (!net::session::IsHost()) {
                RideIn& h = g_rideIn[0];                       // the host is slot 0
                if (h.have && h.fresh && g_clock - h.at < 0.5f) {
                    h.fresh = false;
                    TaskId id;
                    if (CurrentTask(id) && id.task && id.task == h.e.task) {
                        for (int i = 0; i < 2; ++i) {
                            if (!(h.e.flags & (2 << i)) || !moving[i]) continue;
                            const float target = h.e.arc[i] + h.vel[i] * 0.07f;   // ~half the ping ahead
                            const float diff = target - arc[i];
                            const char* how = nullptr;
                            if (std::fabs(diff) > 20.0f) { SetRailArc(i, target); how = "jumped"; }
                            else if (std::fabs(diff) > 0.25f) { SetRailArc(i, arc[i] + diff * 0.3f); how = "pulled"; }
                            if (how && g_clock - s_railLog > 2.0f) {
                                s_railLog = g_clock;
                                TO1_LOG("[ride] rail %d: host %.1f (speed %.1f), ours %.1f -> %s toward the host's\n", i, h.e.arc[i], h.vel[i], arc[i], how);
                            }
                        }
                    }
                }
            }

            // ---- copies no longer placed in a vehicle: collision back on
            for (int k = 0; k < kMaxNetPlayers; ++k) {
                if (!g_rideColliderOff[k]) continue;
                const RideIn& r = g_rideIn[k];
                if (r.have && g_clock - r.at < 0.5f && (r.e.flags & 1) && r.e.parent && ENTITY::DOES_EXIST(r.e.parent)) continue;
                if (g_rideCopy[k] && ENTITY::DOES_EXIST(g_rideCopy[k])) DC::Call<"npc-enable-character-collider">(g_rideCopy[k]);
                TO1_LOG("[ride] slot %d no longer rides -> placed by its own position again, collision on\n", k);
                g_rideColliderOff[k] = false; g_rideCopy[k] = 0;
            }
        }

        // M3.112: "couldn't use listen mode" (M3.111 test, the joined player). Logged when the
        // listen button is pressed: the game's own option check is-listen-mode-player-enabled?
        // (exe+417D30, no arguments: [component 0 + 0x47E8] != 0; 2 = toggle mode, see
        // is-toggle-listen-mode-enabled? exe+418E80). At most once every 3 s.
        void TickListenLog()
        {
            static bool s_was = false;
            static float s_lastLog = -100.0f;
            const bool down = DC::JOYPAD_COMMAND_ACTIVE(SID("listen-hold")) || DC::JOYPAD_COMMAND_ACTIVE(SID("listen"));
            if (down && !s_was && g_clock - s_lastLog > 3.0f) {
                s_lastLog = g_clock;
                TaskId id;
                const bool haveTask = CurrentTask(id);
                TO1_LOG("[listen] listen button pressed: listen mode enabled in the game's options=%llu, toggle mode=%llu | task %016llX%s\n",
                    static_cast<unsigned long long>(DC::Call<"is-listen-mode-player-enabled?">()),
                    static_cast<unsigned long long>(DC::Call<"is-toggle-listen-mode-enabled?">()),
                    static_cast<unsigned long long>(haveTask ? id.task : 0), net::session::IsHost() ? " (host)" : " (joined)");
            }
            s_was = down;
        }

        // M3.98 (cutscene step 2): while a cutscene plays on our screen the partner's character
        // is hidden there -- hide-object-for-one-frame(object) (exe+D4B040: one object argument,
        // its vtable[0x980]) every frame, so it comes back by itself the moment we stop calling
        // it -- and its name tag is not drawn. (g_cutscenePlaying is declared near the top.)

        void TickCutsceneCollision()
        {
            static bool  s_playing = false;
            static float s_startedAt = 0.0f, s_lastFrameLog = 0.0f;
            struct Off { uintptr_t obj = 0; StringId64 npc = 0; float since = 0.0f, apartSince = -1.0f; };
            static Off s_off[kMaxNetPlayers];
            // M3.97 (cutscene research step 1): cutscenes are logged with their name also when
            // playing alone; the collision part below only runs in a co-op session
            const bool coopOn = net::session::IsRunning();
            if (!ENTITY::DOES_EXIST(SID("player")) && !s_playing) return;
            {
                // M3.98: checked every frame now (was 5 a second): the partner must be hidden from
                // the cutscene's first frame
                const bool playing = DC::Call<"cinematic-playing?">(0ull) != 0;
                g_cutscenePlaying.store(playing, std::memory_order_relaxed);
                // M3.113: short scripted scenes (the drop-down into Hillcrest's first human fight)
                // are not cinematics: the game moves the camera along an animation instead.
                // is-camera-animated? (exe+D4B420, no arguments: the game camera's own check)
                // hides the partner too -- but not while our player is in combat
                // (player-in-combat?, exe+CA06F0), where takedowns may animate the camera.
                bool scene = false, camOn = false;
                if (coopOn && !playing) {
                    static bool s_cam = false, s_scene = false;
                    static float s_camAt = 0.0f;
                    const bool cam = DC::Call<"is-camera-animated?">() != 0;
                    camOn = cam;
                    const bool combat = cam && DC::Call<"player-in-combat?">() != 0;
                    // M3.115: a scene that started outside combat stays hidden to its end, even when
                    // the game counts combat as on partway (the drop-down into Hillcrest's first
                    // human fight: in combat 8 s into the 17 s scene, M3.113 test)
                    scene = cam && (s_scene || !combat);
                    if (cam != s_cam || scene != s_scene) {
                        if (cam && !s_cam) s_camAt = g_clock;
                        TO1_LOG("[scene] animated camera %s%s -> the partner's character is %s\n", cam ? "on" : "off",
                            cam ? (combat ? " (in combat)" : "") : "", scene ? "hidden" : "shown");
                        if (!cam && s_cam) TO1_LOG("[scene]   (the animated camera lasted %.1f s)\n", g_clock - s_camAt);
                        s_cam = cam; s_scene = scene;
                    }
                }
                g_sceneHide.store(scene, std::memory_order_relaxed);
                {
                    const bool now = playing || camOn;             // M3.114 (see TrackHostLife)
                    if (now && !g_sceneNow) g_lastSceneStartAt = g_clock;
                    if (!now && g_sceneNow) g_lastSceneEndAt = g_clock;
                    g_sceneNow = now;
                }
                static bool s_hidPrev = false;                     // M3.114: logged once per hide, not every frame
                // M3.119 (user: "in the mini cutscenes the model is not there but all the clothing
                // and hair are"): hide-object-for-one-frame (exe+D4B040 -> object vtable[0x980])
                // hides the body only; clothing and hair are separate attached parts. set-visible
                // (exe+D5E910 -> exe+D6EAC0) sends the character 'HideObject / 'ShowObject, the way
                // the story scripts hide a whole character: once when the hide starts, shown again
                // when it ends. The per-frame hide stays for the very first frame.
                static StringId64 s_visHidden[kMaxNetPlayers] = {};
                const bool hideNow = (playing || scene) && coopOn;
                if (hideNow) {
                    static int s_hideLogs = 0;
                    for (NetPlayer& p : NetPlayers::Remotes()) {
                        if (!p.spawned || !p.npcSid || !ENTITY::DOES_EXIST(p.npcSid)) continue;
                        DC::Call<"hide-object-for-one-frame">(p.npcSid);
                        if (p.netSlot >= 0 && p.netSlot < kMaxNetPlayers && s_visHidden[p.netSlot] != p.npcSid) {
                            const StringId64 old = s_visHidden[p.netSlot];
                            if (old && ENTITY::DOES_EXIST(old)) ENTITY::SET_VISIBLE(old, true);   // the copy was replaced
                            ENTITY::SET_VISIBLE(p.npcSid, false);
                            s_visHidden[p.netSlot] = p.npcSid;
                        }
                        if (!s_hidPrev && s_hideLogs++ < 50)
                            TO1_LOG("[cutscene] slot %d's character is hidden on this screen during the %s (body, clothing and hair)\n", p.netSlot, playing ? "cutscene" : "scripted scene");
                    }
                }
                else {
                    for (int k = 0; k < kMaxNetPlayers; ++k) {
                        if (!s_visHidden[k]) continue;
                        if (ENTITY::DOES_EXIST(s_visHidden[k])) ENTITY::SET_VISIBLE(s_visHidden[k], true);
                        s_visHidden[k] = 0;
                    }
                }
                s_hidPrev = hideNow;
                if (!playing && ENTITY::DOES_EXIST(SID("player"))) SamplePlayerPos();
                if (playing && !s_playing) {
                    s_startedAt = g_clock;
                    LogCutsceneInfo("started");
                    if (coopOn) SendCutsceneStart(CurrentCutsceneName());   // M3.99
                }
                else if (playing && g_clock - s_lastFrameLog >= 5.0f) {
                    s_lastFrameLog = g_clock;
                    LogCutsceneInfo("playing");
                }
                if (coopOn) { TickCutscenePull(playing); TickInteractPull(playing); TickListenLog(); TickObjSync(); TickRide(); }
                else { g_cutPull = CutPull{}; g_used = UsedObj{}; g_intPull.stage = 0; g_intPull.pending = false; }
                if (playing && !s_playing) s_lastFrameLog = g_clock;
                if (!playing && s_playing && !coopOn) {
                    TO1_LOG("[cutscene] the cutscene ended (%.1f s)\n", g_clock - s_startedAt);
                }
                else if (!playing && s_playing) {
                    TO1_LOG("[cutscene] the cutscene ended (%.1f s) -> the partner's character is shown again, no collision with the partner's character until you are apart\n", g_clock - s_startedAt);
                    for (NetPlayer& p : NetPlayers::Remotes()) {
                        if (p.netSlot < 0 || p.netSlot >= kMaxNetPlayers || !p.spawned || !p.npcSid || !ENTITY::DOES_EXIST(p.npcSid)) continue;
                        Off& o = s_off[p.netSlot];
                        o.npc = p.npcSid;
                        o.obj = static_cast<uintptr_t>(DcManager::LookupObject(p.npcSid));
                        o.since = g_clock;
                        o.apartSince = -1.0f;
                        DC::Call<"npc-disable-character-collider">(p.npcSid);
                    }
                }
                s_playing = playing;
            }
            const Vector3 me = LOCATOR::GET_TRANSFORM(SID("player")).Position;
            for (int k = 0; k < kMaxNetPlayers; ++k) {
                Off& o = s_off[k];
                if (!o.npc) continue;
                // the copy is gone or was replaced (its new object has its collider anyway)
                if (!ENTITY::DOES_EXIST(o.npc) || static_cast<uintptr_t>(DcManager::LookupObject(o.npc)) != o.obj) { o = Off{}; continue; }
                const Vector3 pp = LOCATOR::GET_TRANSFORM(o.npc).Position;
                const float dx = pp.x - me.x, dz = pp.z - me.z;
                if (dx * dx + dz * dz > 1.5f * 1.5f) { if (o.apartSince < 0.0f) o.apartSince = g_clock; }
                else o.apartSince = -1.0f;
                const bool apart = o.apartSince >= 0.0f && g_clock - o.apartSince > 1.0f;
                if (apart || g_clock - o.since > 20.0f) {
                    DC::Call<"npc-enable-character-collider">(o.npc);
                    TO1_LOG("[cutscene] slot %d's character has collision again (%s, %.1f s after the cutscene)\n",
                        k, apart ? "you are apart" : "time", g_clock - o.since);
                    o = Off{};
                }
            }
        }

        // ---------------------------------------------------------------- scripted scenes (M3.100)
        // Logging only. The scripted scenes with button prompts (struggles, boss moves, story
        // moments: "IGCs", names igc-...) are animation clips on the player, not cutscenes. Our
        // animation capture (anim-tx.cpp, runs in a co-op session) spots any clip from the game's
        // igc- name list; here we log when one starts, changes (e.g. to its -fail- version) and
        // ends, whether the cutscene system counted it as a cutscene, the story part, our
        // health and where we stood -- so a test shows how these scenes have to be shared.
        void TickIgcLog()
        {
            static uint64_t    s_cur = 0;
            static const char* s_name = "";
            static float       s_since = 0.0f, s_last = 0.0f;
            static bool        s_noted = false;
            if (!net::session::IsRunning()) { s_cur = 0; return; }
            if (!s_noted) { s_noted = true; TO1_LOG("[igc] scripted-scene log is on (igc- clips on our player, co-op only)\n"); }
            long age = 0;
            const char* name = "?";
            const uint64_t id = NetTakeLocalIgc(&age, &name);
            const bool live = id && age >= 0 && age < 400;
            if (live && id != s_cur) {
                TaskId t;
                const bool haveTask = CurrentTask(t);
                const Vector3 p = LOCATOR::GET_TRANSFORM(SID("player")).Position;
                if (s_cur)
                    TO1_LOG("[igc] changed: %s -> %s (%016llX) after %.1f s\n", s_name, name, static_cast<unsigned long long>(id), g_clock - s_since);
                else
                    TO1_LOG("[igc] started: %s (%016llX) | cutscene system: %s | task %016llX / %016llX | health %.0f | at %.1f %.1f %.1f | %s\n",
                        name, static_cast<unsigned long long>(id), g_cutscenePlaying.load(std::memory_order_relaxed) ? "yes" : "no",
                        static_cast<unsigned long long>(haveTask ? t.node : 0), static_cast<unsigned long long>(haveTask ? t.task : 0),
                        ENTITY::GET_HEALTH(SID("player")), p.x, p.y, p.z, net::session::IsHost() ? "host" : "joined");
                s_cur = id; s_name = name; s_since = g_clock;
            }
            if (live) s_last = g_clock;
            if (s_cur && g_clock - s_last > 0.5f) {
                const bool alive = ENTITY::DOES_EXIST(SID("player")) && ENTITY::GET_HEALTH(SID("player")) > 0.0f;
                TO1_LOG("[igc] ended: %s after %.1f s | %s | cutscene system: %s\n", s_name, g_clock - s_since,
                    alive ? "we are alive" : "we are DEAD (failed?)", g_cutscenePlaying.load(std::memory_order_relaxed) ? "yes" : "no");
                s_cur = 0;
            }
        }

        // ---------------------------------------------------------------- Steam friend lobby
        // Channel 1 carries two one-byte messages. 'Q' = "is anyone hosting?" (joiner -> each
        // friend in this game), 'H' = "I am hosting" (host -> each friend in this game, every 2 s,
        // and as the answer to 'Q'). Sending to a friend also opens the Steam session with them,
        // so after this exchange the game packets on channel 0 flow both ways.
        float g_searchUntil = 0.0f, g_nextQuery = 0.0f;
        // M3.85: every friend whose 'H' (hosting) reached us recently, for the menu's join list
        struct HostSeen { uint64_t id; float lastSeen; };
        std::vector<HostSeen> g_hostsSeen;
        bool  g_browsing = false;                          // the menu's join list is open: keep asking
        float g_nextBrowseQuery = 0.0f;

        void SendToFriendsInGame(char what)
        {
            std::vector<uint64_t> friends;
            net::steam::FriendsInThisGame(friends);
            for (uint64_t f : friends) net::steam::Send(f, &what, 1, net::steam::kChannelLobby);
        }

        void BeginSteamSearch()
        {
            if (!net::steam::Available()) {
                Flash("Steam is not available - set join_ip in tlou2-coop.ini for LAN play");
                return;
            }
            std::vector<uint64_t> friends;
            net::steam::FriendsInThisGame(friends);
            TO1_LOG("[coop] F8: looking for a hosting friend among %zu friend(s) in this game\n", friends.size());
            if (friends.empty()) {
                Flash("None of your Steam friends are playing TLOU2 right now");
                return;
            }
            g_searching = true;
            g_searchUntil = g_clock + 20.0f;
            g_nextQuery = 0.0f;
            Flash("Looking for a friend who is hosting...");
        }

        void LobbyTick()
        {
            if (!net::steam::Available()) return;
            const bool hosting = net::session::IsRunning() && net::session::IsHost();

            char msg[16];
            uint64_t from = 0;
            for (int guard = 0; guard < 32; ++guard) {
                const int n = net::steam::Recv(net::steam::kChannelLobby, msg, sizeof(msg), &from);
                if (n < 0) break;
                if (n < 1 || !from) continue;
                if (msg[0] == 'Q' && hosting) {
                    const char h = 'H';
                    net::steam::Send(from, &h, 1, net::steam::kChannelLobby);
                    TO1_LOG("[coop] %s (%llu) asked who is hosting -- answered\n", net::steam::FriendName(from),
                        static_cast<unsigned long long>(from));
                }
                if (msg[0] == 'H') {                       // remember every hosting friend (menu join list)
                    bool known = false;
                    for (HostSeen& h : g_hostsSeen) if (h.id == from) { h.lastSeen = g_clock; known = true; }
                    if (!known && g_hostsSeen.size() < 32) {
                        g_hostsSeen.push_back({ from, g_clock });
                        TO1_LOG("[coop] %s is hosting\n", net::steam::FriendName(from));
                    }
                }
                if (msg[0] == 'H' && g_searching) {
                    g_searching = false;
                    char line[160];
                    snprintf(line, sizeof(line), "Joining %s...", net::steam::FriendName(from));
                    Flash(line);
                    TO1_LOG("[coop] joining Steam friend %s (%llu)\n", net::steam::FriendName(from),
                        static_cast<unsigned long long>(from));
                    net::session::JoinGameSteam(from);
                }
            }

            if (hosting && g_clock >= g_nextBeacon) {
                g_nextBeacon = g_clock + 2.0f;
                SendToFriendsInGame('H');
            }
            // the menu's join list: ask every 1.5 s while it is open; a host is listed until it
            // has not answered (nor sent its 2 s beacon) for 6 s
            if (g_browsing && !net::session::IsRunning() && g_clock >= g_nextBrowseQuery) {
                g_nextBrowseQuery = g_clock + 1.5f;
                SendToFriendsInGame('Q');
            }
            g_hostsSeen.erase(std::remove_if(g_hostsSeen.begin(), g_hostsSeen.end(),
                [](const HostSeen& h) { return g_clock - h.lastSeen > 6.0f; }), g_hostsSeen.end());
            if (g_searching) {
                if (g_clock >= g_nextQuery) { g_nextQuery = g_clock + 1.0f; SendToFriendsInGame('Q'); }
                if (g_clock > g_searchUntil) {
                    g_searching = false;
                    Flash("No friend is hosting - ask them to press F7 first");
                    TO1_LOG("[coop] F8: no hosting friend answered in 20 s\n");
                }
            }
        }

        void StopSession()
        {
            if (net::session::IsRunning()) {
                TO1_LOG("[coop] F6: leaving the session\n");
                net::session::Leave();
            }
            multiplayer = false;
            coop::enemies::Reset(); coop::logshare::Reset();
            coop::world::Reset();
            coop::audio::Reset();
            g_where = WhereState{};
            g_nrHost = NrHost{}; g_nrHostSeed.store(0); g_nrJoin = NrJoin{};   // M3.135: the next session joins from scratch
            g_hostFriendlyFire = false;
            if (g_guestOwnDifficulty >= 0) {                // put our own difficulty back
                if (ENTITY::DOES_EXIST(SID("player"))) DC::Call<"set-difficulty">(static_cast<uint64_t>(g_guestOwnDifficulty));
                TO1_LOG("[coop] difficulty restored to our own %d\n", g_guestOwnDifficulty);
                g_guestOwnDifficulty = -1;
            }
            if (g_hooksOn) { net::hooks::RemoveMultiplayerHooks(); g_hooksOn = false; }
        }

        bool GameFocused()
        {
            HWND fg = GetForegroundWindow();
            if (!fg) return false;
            DWORD pid = 0;
            GetWindowThreadProcessId(fg, &pid);
            return pid == GetCurrentProcessId();
        }

        bool Pressed(int vk)
        {
            static bool down[256] = {};
            const bool now = (GetAsyncKeyState(vk) & 0x8000) != 0;
            const bool edge = now && !down[vk & 0xFF];
            down[vk & 0xFF] = now;
            return edge;
        }

        // One-line on-screen message under the status line (F10 results etc.), shown for a few seconds.
        char  g_flash[160] = {};
        float g_flashUntil = 0.0f;
        void Flash(const char* msg)
        {
            snprintf(g_flash, sizeof(g_flash), "%s", msg);
            g_flashUntil = g_clock + 5.0f;
        }

        // ---------------------------------------------------------------- solo test puppet (F10)
        // Spawns an inert copy of the local player 3 m ahead, through exactly the same spawner /
        // look path the partner puppet uses -- lets one person check M1 spawning without a
        // second PC. F10 again removes it.
        StringId64 g_testPuppet = 0;
        Transform  g_testPuppetHome{};   // where the F10 copy is held
        float      g_testPuppetSpawnClock = 0.0f;
        // jump detector state (see TrackCopyJumps)
        bool  g_jtHave = false; float g_jtCopy[6 * 8] = {}, g_jtMe[6 * 8] = {};
        int   g_jtFrames = 0, g_jtRead = 0, g_jtLogged = 0;
        float g_jtMaxCopy = 0.0f, g_jtMaxMe = 0.0f;

        void ToggleTestPuppet()
        {
            if (g_testPuppet) {
                net::hooks::SetGuardedTestPuppet(0);
                if (ENTITY::DOES_EXIST(g_testPuppet)) ENTITY::KILL_ENTITY(g_testPuppet);
                TO1_LOG("[coop] F10: test puppet removed\n"); Flash("F10: test puppet removed");
                g_testPuppet = 0;
                return;
            }
            EnsureLocalIdentity();
            const Transform t = LOCATOR::GET_TRANSFORM(SID("player"));
            const Vector3 pos = LOCATOR::GET_POSITION_IN_FRONT_OF(SID("player"), 3.0f);
            const StringId64 npc = SpawnPartnerNpc(pos, t.Rotation, net::session::LocalLook());
            if (!npc) { TO1_LOG("[coop] F10: test puppet spawn FAILED\n"); Flash("F10: test spawn failed - no usable spawner found (see tlou2-coop.log)"); return; }

            // The same inert setup as a real partner copy (NetPlayer::Spawn) ...
            DC::Call<"npc-set-script-mode">(npc, 0x2, 0x1);
            DC::Call<"npc-set-ragdoll-allowed">(npc, 1ull, 0ull);
            DC::Call<"npc-enable-hit-reactions">(npc, 0ull);
            DC::Call<"npc-enable-stun">(npc, 0ull);
            DC::Call<"npc-enable-dodges">(npc, 0ull);
            DC::Call<"npc-set-blind">(npc, 1ull);
            DC::Call<"npc-set-deaf">(npc, 1ull);
            DC::Call<"npc-set-allow-adjust-to-other-chars">(npc, 0ull);   // no pushing away from us
            DC::Call<"npc-set-ignore">(npc, 1ull);                        // (test only: enemies leave it alone)
            DC::Call<"set-object-invisible-to-ai">(npc, 1ull);
            // ... and the same body guards (root locator ours alone, no engine teleports, no leg /
            // foot-plant IK), which are only installed with a co-op session otherwise.
            if (!g_hooksOn) { net::hooks::InstallCoopHooks(); g_hooksOn = true; }
            net::hooks::SetGuardedTestPuppet(static_cast<uintptr_t>(DcManager::LookupObject(npc)));
            NPC::SET_FACTION_ID(npc, Faction::Buddy);
            g_testPuppet = npc;
            g_testPuppetSpawnClock = g_clock; g_jtHave = false; g_jtLogged = 0; NetResetPostAnimLog();
            g_testPuppetHome = Transform{};
            g_testPuppetHome.Position = pos; g_testPuppetHome.Rotation = t.Rotation;
            TO1_LOG("[coop] F10: test puppet spawned %016llX\n", static_cast<unsigned long long>(npc)); Flash("F10: test puppet spawned 3 m ahead (F10 again removes it)");
        }

        // nr_selftest=3: the F10 copy, but seen by enemies like a real partner's copy (NetPlayer::Spawn)
        StringId64 TestMate()
        {
            if (!g_testPuppet) ToggleTestPuppet();
            if (!g_testPuppet) return 0;
            DC::Call<"npc-set-ignore">(g_testPuppet, 0ull);
            DC::Call<"set-object-invisible-to-ai">(g_testPuppet, 0ull);
            NPC::SET_FACTION_ID(g_testPuppet, Faction::Player);
            return g_testPuppet;
        }

        // ---------------------------------------------------------------- F11: npc-move-to sweep
        // npc-move-to(npc, location, int32, int32, symbol, bool, bool, symbol) -- the argument
        // types come from the engine's readers, their meaning does not. F11 runs every variant
        // below on the F10 test Ellie (4 s each): she is put back 3 m ahead, sent ~6 m further,
        // and how far she actually moved after 1 s and 3 s is logged. Walking shows up as a
        // steady distance, running as a bigger one, a refused variant as ~0.
        struct MoveVariant { int32_t a, b; const char* s1; bool b1, b2; const char* s2; };
        const MoveVariant kMoveVariants[] = {
            { 0, 0, nullptr, false, false, nullptr },
            { 1, 0, nullptr, false, false, nullptr },
            { 2, 0, nullptr, false, false, nullptr },
            { 3, 0, nullptr, false, false, nullptr },
            { 0, 1, nullptr, false, false, nullptr },
            { 0, 2, nullptr, false, false, nullptr },
            { 0, 0, "walk",  false, false, nullptr },
            { 0, 0, "run",   false, false, nullptr },
            { 0, 0, nullptr, false, false, "walk" },
            { 0, 0, nullptr, false, false, "run" },
            { 0, 0, nullptr, true,  false, nullptr },
            { 0, 0, nullptr, false, true,  nullptr },
        };
        constexpr int kNumMoveVariants = sizeof(kMoveVariants) / sizeof(kMoveVariants[0]);
        int     g_sweepIdx = -1;                           // -1 = not running
        float   g_sweepAt = 0.0f;
        bool    g_sweepLogged1 = false;
        Vector3 g_sweepStart{};

        float Dist(const Vector3& a, const Vector3& b)
        {
            const float dx = a.x - b.x, dy = a.y - b.y, dz = a.z - b.z;
            return std::sqrt(dx * dx + dy * dy + dz * dz);
        }

        void StartMoveVariant(int i)
        {
            const MoveVariant& v = kMoveVariants[i];
            const Transform pt = LOCATOR::GET_TRANSFORM(SID("player"));
            const Vector3 start = LOCATOR::GET_POSITION_IN_FRONT_OF(SID("player"), 3.0f);
            const Vector3 goal = LOCATOR::GET_POSITION_IN_FRONT_OF(SID("player"), 9.0f);
            DC::Call<"npc-teleport-to">(g_testPuppet, MEMORY::ALLOC_BOUND_FRAME(start, pt.Rotation));
            const uint64_t rc = DC::Call<"npc-move-to">(g_testPuppet, MEMORY::ALLOC_BOUND_FRAME(goal, pt.Rotation),
                static_cast<uint64_t>(static_cast<uint32_t>(v.a)), static_cast<uint64_t>(static_cast<uint32_t>(v.b)),
                v.s1 ? ToStringId64(v.s1) : 0ull, v.b1 ? 1ull : 0ull, v.b2 ? 1ull : 0ull, v.s2 ? ToStringId64(v.s2) : 0ull);
            g_sweepStart = LOCATOR::GET_TRANSFORM(g_testPuppet).Position;
            g_sweepAt = g_clock;
            g_sweepLogged1 = false;
            TO1_LOG("[movetest] variant %d: a=%d b=%d s1=%s b1=%d b2=%d s2=%s -> rc %llu\n", i, v.a, v.b,
                v.s1 ? v.s1 : "-", v.b1, v.b2, v.s2 ? v.s2 : "-", static_cast<unsigned long long>(rc));
            char line[96];
            snprintf(line, sizeof(line), "F11 move test: variant %d of %d", i + 1, kNumMoveVariants);
            Flash(line);
        }

        void TickMoveSweep()
        {
            if (g_sweepIdx < 0) return;
            if (!g_testPuppet || !ENTITY::DOES_EXIST(g_testPuppet)) {
                TO1_LOG("[movetest] stopped: the F10 test Ellie is gone\n");
                g_sweepIdx = -1;
                return;
            }
            const float t = g_clock - g_sweepAt;
            const float moved = Dist(LOCATOR::GET_TRANSFORM(g_testPuppet).Position, g_sweepStart);
            if (!g_sweepLogged1 && t >= 1.0f) { g_sweepLogged1 = true; TO1_LOG("[movetest] variant %d: moved %.2f m after 1 s\n", g_sweepIdx, moved); }
            if (t >= 3.0f) {
                TO1_LOG("[movetest] variant %d: moved %.2f m after 3 s\n", g_sweepIdx, moved);
                if (++g_sweepIdx >= kNumMoveVariants) {
                    g_sweepIdx = -1;
                    TO1_LOG("[movetest] sweep done\n");
                    Flash("F11 move test done - close the game or press F10 to remove her");
                    return;
                }
                StartMoveVariant(g_sweepIdx);
            }
        }

        // ---------------------------------------------------------------- F2: enemies ignore you
        // Solo testing aid: every enemy is made blind and deaf (the engine's npc-set-blind /
        // npc-set-deaf, as on the partner's enemy copies), re-applied every second so enemies
        // that spawn later are covered too. F2 again gives them their senses back. Followers
        // (the partner's enemy copies) are left alone: they are blind and deaf on purpose.
        bool g_aiIgnore = false;
        float g_nextAiIgnore = 0.0f;
        std::vector<StringId64> g_aiIgnored;              // enemies this switched off, to switch back on

        bool IsFollower(StringId64 npc)
        {
            const uintptr_t p = static_cast<uintptr_t>(DcManager::LookupObject(npc));
            return p && coop::enemies::IsFollowerPtr(p);
        }

        void SetAiIgnore(bool on)
        {
            g_aiIgnore = on;
            g_nextAiIgnore = 0.0f;
            if (!on) {
                int n = 0;
                for (StringId64 npc : g_aiIgnored)
                    if (ENTITY::DOES_EXIST(npc) && !IsFollower(npc)) {
                        DC::Call<"npc-set-blind">(npc, 0ull);
                        DC::Call<"npc-set-deaf">(npc, 0ull);
                        ++n;
                    }
                g_aiIgnored.clear();
                TO1_LOG("[test] F2: enemies can see and hear you again (%d restored)\n", n);
                Flash("F2: enemies can see you again");
            }
            else {
                TO1_LOG("[test] F2: enemies ignore you (blind + deaf)\n");
                Flash("F2: enemies ignore you (F2 again to undo)");
            }
        }

        void TickAiIgnore()
        {
            if (!g_aiIgnore || g_clock < g_nextAiIgnore) return;
            g_nextAiIgnore = g_clock + 1.0f;
            if (!ENTITY::DOES_EXIST(SID("player"))) return;
            for (StringId64 npc : FEDRA::GET_ALL_ENEMIES()) {
                if (!npc || !ENTITY::DOES_EXIST(npc) || IsFollower(npc)) continue;
                DC::Call<"npc-set-blind">(npc, 1ull);
                DC::Call<"npc-set-deaf">(npc, 1ull);
                if (std::find(g_aiIgnored.begin(), g_aiIgnored.end(), npc) == g_aiIgnored.end()) g_aiIgnored.push_back(npc);
            }
        }

        // ---------------------------------------------------------------- Shift+F6: animation mirror
        // Solo test for copying an enemy's animation (the planned partner-melee fix): enemy B
        // copies enemy A's animation every frame, through exactly the pipeline the network
        // uses for the partner character -- capture A's AnimCmdList, pack it, unpack it into a
        // spare replay slot, replay it onto B -- with the network step skipped. Melee A and B
        // should react the same. Alone only (the capture source is borrowed from the player).
        StringId64 g_mirrorSrc = 0, g_mirrorDst = 0;
        std::vector<StringId64> g_mirrorCands;           // copier candidates, nearest first
        size_t g_mirrorCand = 0;
        uint32_t   g_mirrorSeq = 0;
        float      g_mirrorNextLog = 0.0f;
        int        g_mirrorFrames = 0, g_mirrorLists = 0;
        constexpr int kMirrorSlot = kMaxNetPlayers - 1;   // never a real partner's slot when alone

        bool NpcDead(StringId64 npc) { return DC::Call<"character-is-dead?">(npc) != 0; }

        void StopMirror(const char* why)
        {
            if (!g_mirrorSrc) return;
            NetClearRemoteAnim(kMirrorSlot, true);
            NetClearSlotOwnRig(kMirrorSlot);
            NetSetSlotStreamAlive(kMirrorSlot, false);
            NetSetEnemyCaptureSource(0);
            TO1_LOG("[mirror] stopped (%s) after %d frames, %d lists\n", why, g_mirrorFrames, g_mirrorLists);
            Flash("Shift+F6: mirror test off");
            g_mirrorSrc = g_mirrorDst = 0;
        }

        void StartMirror()
        {
            if (net::session::IsRunning()) { Flash("Shift+F6: mirror test works alone only (not in a co-op session)"); return; }
            const Vector3 me = LOCATOR::GET_TRANSFORM(SID("player")).Position;
            std::vector<std::pair<float, StringId64>> cands;
            for (StringId64 npc : FEDRA::GET_ALL_ENEMIES()) {
                if (!npc || !ENTITY::DOES_EXIST(npc) || NpcDead(npc) || npc == g_testPuppet) continue;
                const Vector3 p = LOCATOR::GET_TRANSFORM(npc).Position;
                const float d = (p.x - me.x) * (p.x - me.x) + (p.y - me.y) * (p.y - me.y) + (p.z - me.z) * (p.z - me.z);
                if (d < 30.0f * 30.0f) cands.push_back({ d, npc });
            }
            std::sort(cands.begin(), cands.end());
            if (cands.size() < 2) { Flash("Shift+F6: need two living enemies within 30 m"); TO1_LOG("[mirror] need two enemies within 30 m (%zu)\n", cands.size()); return; }
            g_mirrorSrc = cands[0].second;          // the nearest: the one you melee
            g_mirrorCands.clear();
            for (size_t i = 1; i < cands.size(); ++i) g_mirrorCands.push_back(cands[i].second);
            g_mirrorCand = 0;
            g_mirrorDst = g_mirrorCands[0];         // the next one copies it (if its skeleton matches)
            g_mirrorSeq = 0; g_mirrorFrames = 0; g_mirrorLists = 0; g_mirrorNextLog = 0.0f;
            NetAnimClearSlot(kMirrorSlot);              // fresh sequence baseline (restarts were rejected for seconds)
            NetSetEnemyCaptureSource(g_mirrorSrc);      // the enemy channel, exactly as a melee stream uses it
            TO1_LOG("[mirror] start: %016llX (nearest, %.1f m) -> copied by %016llX (%.1f m)\n",
                static_cast<unsigned long long>(g_mirrorSrc), std::sqrt(cands[0].first),
                static_cast<unsigned long long>(g_mirrorDst), std::sqrt(cands[1].first));
            Flash("Shift+F6: mirror on - the 2nd nearest enemy copies the nearest");
        }

        void TickMirror()
        {
            if (!g_mirrorSrc) return;
            if (net::session::IsRunning()) { StopMirror("a co-op session started"); return; }
            if (!ENTITY::DOES_EXIST(g_mirrorSrc) || !ENTITY::DOES_EXIST(g_mirrorDst)) { StopMirror("an enemy is gone"); return; }
            // a dying / dead NPC must not keep being replayed onto (Twelve Weeks: corrupts its joints)
            if (NpcDead(g_mirrorDst)) { StopMirror("the copying enemy died"); return; }
            if (NpcDead(g_mirrorSrc)) { StopMirror("the source enemy died"); return; }

            // the same path a partner's melee reaction takes: enemy channel, raw list, own-rig slot
            if (!NetSetSlotOwnRig(kMirrorSlot, g_mirrorDst)) { ++g_mirrorFrames; return; }   // rig learned next frame
            // In co-op the copy is the SAME enemy (same skeleton). Two different enemies may not
            // share one (male / female / brute): then try the next nearest as the copier.
            {
                static uint8_t probeBuf[64];
                uint32_t srcSkel = 0;
                NetGetEnemyAnimCmdsRaw(probeBuf, 0, &srcSkel);   // 0 bytes: just the source skeleton id
                const uint32_t dstSkel = NetSlotOwnRigSkelId(kMirrorSlot);
                if (srcSkel && dstSkel && srcSkel != dstSkel) {
                    TO1_LOG("[mirror] %016llX has another skeleton (%08X, source %08X) -- trying the next enemy\n",
                        static_cast<unsigned long long>(g_mirrorDst), dstSkel, srcSkel);
                    NetClearRemoteAnim(kMirrorSlot, true);
                    NetClearSlotOwnRig(kMirrorSlot);
                    if (++g_mirrorCand >= g_mirrorCands.size()) { StopMirror("no enemy nearby shares the source's skeleton"); return; }
                    g_mirrorDst = g_mirrorCands[g_mirrorCand];
                    return;
                }
            }
            float spine[20];
            NetGetObjectSpine(g_mirrorSrc, spine);
            static uint8_t buf[kMaxAnimCmdBytes];
            uint32_t skelId = 0;
            const uint16_t bits = NetGetEnemyAnimCmdsRaw(buf, static_cast<uint16_t>(3800), &skelId);
            if (bits && NetAnimRxIngest(kMirrorSlot, ++g_mirrorSeq)) {
                NetSetRemoteAnimCmds(kMirrorSlot, buf, bits, skelId, 0, NetAnimClockMs());
                ++g_mirrorLists;
            }
            NetApplyRemoteAnim(kMirrorSlot, g_mirrorDst, spine);
            NetSetSlotStreamAlive(kMirrorSlot, true);
            ++g_mirrorFrames;
            if (g_clock >= g_mirrorNextLog) {
                g_mirrorNextLog = g_clock + 2.0f;
                TO1_LOG("[mirror] frames %d, lists %d (last %u bits, skel %08X)\n", g_mirrorFrames, g_mirrorLists, bits, skelId);
            }
        }

        // ---------------------------------------------------------------- F10 copy copies you
        // Alone, the F10 test copy replays YOUR animation every frame through exactly the path
        // it takes to a partner (player capture -> packed list -> replay slot -> the copy), so
        // how the partner's copy of you looks and moves -- Ellie or Abby -- can be checked solo.
        uint32_t g_selfMirrorSeq = 0;
        bool     g_selfMirrorOn = false;
        int      g_selfMirrorLists = 0;
        float    g_selfMirrorNextLog = 0.0f;

        // Jump detector (copy jumps). The script joint locators read back 0,0,0 for these copies, so
        // this reads the animated pose itself: the first 6 joints (root, spine) of the copy and of
        // us. A frame where the copy's pose changes far more than ours did is a jump; logged with
        // what the replayed list did that frame.
        int   g_jumpCount = 0;
        float g_jumpMax = 0.0f;
        uint16_t g_lastBits = 0;

        // Biggest per-joint change between two poses: rotation angle (rad) * 0.5 m + translation (m).
        float PoseDelta(const float* a, const float* b, int& worst)
        {
            float best = 0.0f; worst = -1;
            for (int j = 0; j < 6; ++j) {
                const float* x = a + j * 8; const float* y = b + j * 8;
                float dot = std::fabs(x[0] * y[0] + x[1] * y[1] + x[2] * y[2] + x[3] * y[3]);
                if (dot > 1.0f) dot = 1.0f;
                const float ang = 2.0f * std::acos(dot);
                const float tx = x[4] - y[4], ty = x[5] - y[5], tz = x[6] - y[6];
                const float sc = ang * 0.5f + std::sqrt(tx * tx + ty * ty + tz * tz);
                if (sc > best) { best = sc; worst = j; }
            }
            return best;
        }

        void TrackCopyJumps(uint16_t bits)
        {
            float c[6 * 8], m[6 * 8];
            ++g_jtFrames;
            const bool hc = NetGetObjectJoints(g_testPuppet, 6, c);
            const bool hm = NetGetObjectJoints(SID("player"), 6, m);
            if (hc) ++g_jtRead;
            if (hc && hm && g_jtHave) {
                int wc = -1, wm = -1;
                const float dc = PoseDelta(c, g_jtCopy, wc), dm = PoseDelta(m, g_jtMe, wm);
                if (dc > g_jtMaxCopy) g_jtMaxCopy = dc;
                if (dm > g_jtMaxMe) g_jtMaxMe = dm;
                if (dc > 0.10f && dc > dm * 3.0f + 0.05f) {
                    ++g_jumpCount;
                    if (dc > g_jumpMax) g_jumpMax = dc;
                    if (g_jtLogged < 60) {
                        ++g_jtLogged;
                        TO1_LOG("[jump] t+%.2f s: copy joint %d changed %.2f in one frame (ours %.2f) | list %u bits (prev %u)%s\n",
                            g_clock - g_testPuppetSpawnClock, wc, dc, dm, bits, g_lastBits,
                            (bits && g_lastBits && (bits * 4 > g_lastBits * 5 || bits * 5 < g_lastBits * 4)) ? " LIST CHANGED SHAPE" : "");
                    }
                }
            }
            g_jtHave = hc && hm;
            if (hc) memcpy(g_jtCopy, c, sizeof c);
            if (hm) memcpy(g_jtMe, m, sizeof m);
            if (bits) g_lastBits = bits;
        }

        void TickSelfMirror()
        {
            const bool want = g_testPuppet && ENTITY::DOES_EXIST(g_testPuppet) && !net::session::IsRunning() && !g_mirrorSrc;
            if (!want) {
                if (g_selfMirrorOn) {
                    NetClearRemoteAnim(kMirrorSlot, true);
                    NetSetSlotStreamAlive(kMirrorSlot, false);
                    TO1_LOG("[selfmirror] off (%d lists)\n", g_selfMirrorLists);
                    g_selfMirrorOn = false;
                }
                return;
            }
            if (!g_selfMirrorOn) {
                NetClearSlotOwnRig(kMirrorSlot);           // the player's rig, as for a real partner
                NetAnimClearSlot(kMirrorSlot);
                g_selfMirrorOn = true; g_selfMirrorLists = 0; g_selfMirrorNextLog = 0.0f;
                TO1_LOG("[selfmirror] on: the F10 copy replays your animation (look \"%s\")\n", net::session::LocalLook());
            }
            float spine[20];
            NetCaptureLocalAnim(spine);
            static uint8_t buf[kMaxAnimCmdBytes];
            uint32_t skelId = 0; uint8_t epoch = 0;
            const uint16_t bits = NetGetLocalAnimCmds(buf, static_cast<uint16_t>(kMaxAnimCmdBytes), &skelId, &epoch);
            if (bits && NetAnimRxIngest(kMirrorSlot, ++g_selfMirrorSeq)) {
                NetSetRemoteAnimCmds(kMirrorSlot, buf, bits, skelId, epoch, NetAnimClockMs());
                ++g_selfMirrorLists;
            }
            // Held at its spawn spot every frame (a real partner copy gets its locator every frame
            // too). Not beside the player any more: a copy swung round with our facing looked like
            // a jump itself. With the partner body guards on, any jump left is the animation.
            LOCATOR::SET_OBJECT_LOCATOR(g_testPuppet, MEMORY::ALLOC_BOUND_FRAME(g_testPuppetHome.Position, g_testPuppetHome.Rotation));
            if (const uintptr_t pp = static_cast<uintptr_t>(DcManager::LookupObject(g_testPuppet)))
                net::hooks::SetGuardedTestPuppet(pp);
            NetApplyRemoteAnim(kMirrorSlot, g_testPuppet, spine);
            NetSetSlotStreamAlive(kMirrorSlot, true);
            TrackCopyJumps(bits);
            if (g_clock >= g_selfMirrorNextLog) {
                g_selfMirrorNextLog = g_clock + 3.0f;
                long ok = 0, fail = 0, torn = 0, hold = 0, native = 0;
                NetTakeReplayStats(kMirrorSlot, &ok, &fail, &torn, &hold, &native);
                TO1_LOG("[selfmirror] lists %d (last %u bits, skel %08X) | 3 s: replayed %ld, failed %ld, torn %ld, held %ld, native %ld | overlay remap %s, smoothing %s, spine overlay %s\n",
                    g_selfMirrorLists, bits, skelId, ok, fail, torn, hold, native, g_txOverlayRemap ? "ON" : "off", g_animInterp ? "ON" : "off",
                    g_animSpineOverlay ? "ON" : "off");
                long cOk = 0, cMiss = 0, fEmpty = 0, caps = 0, capJumps = 0, capEmpty = 0;
                uint64_t ids[8] = {};
                NetTakeClipStats(kMirrorSlot, &cOk, &cMiss, &fEmpty, ids);
                NetTakeCaptureStats(&caps, &capJumps, &capEmpty);
                const long foundOther = fEmpty >> 20; fEmpty &= 0xFFFFF;
                TO1_LOG("[selfmirror]   clips found %ld (of which in other layers %ld), MISSING %ld, empty feathers %ld | player captures %ld (length jumps %ld, empty %ld)\n",
                    cOk, foundOther, cMiss, fEmpty, caps, capJumps, capEmpty);
                TO1_LOG("[selfmirror]   detected copy jumps %d (biggest %.2f) | pose read %d of %d frames, biggest per-frame change copy %.3f / you %.3f\n",
                    g_jumpCount, g_jumpMax, g_jtRead, g_jtFrames, g_jtMaxCopy, g_jtMaxMe);
                TO1_LOG("[selfmirror]   copy joint0 q (%.2f %.2f %.2f %.2f) t (%.2f %.2f %.2f) | joint1 q (%.2f %.2f %.2f %.2f) t (%.2f %.2f %.2f)\n",
                    g_jtCopy[0], g_jtCopy[1], g_jtCopy[2], g_jtCopy[3], g_jtCopy[4], g_jtCopy[5], g_jtCopy[6],
                    g_jtCopy[8], g_jtCopy[9], g_jtCopy[10], g_jtCopy[11], g_jtCopy[12], g_jtCopy[13], g_jtCopy[14]);
                g_jumpCount = 0; g_jumpMax = 0.0f; g_jtRead = g_jtFrames = 0; g_jtMaxCopy = g_jtMaxMe = 0.0f;
                long paF = 0, paBigPost = 0, paBigPre = 0; float paMaxPost = 0.0f, paMaxPre = 0.0f;
                NetTakePostAnimStats(kMirrorSlot, &paF, &paBigPost, &paMaxPost, &paBigPre, &paMaxPre);
                TO1_LOG("[selfmirror]   pelvis: %ld post-anim frames | post-anim turned it >8 deg %ld times (max %.1f) | animation jumped >8 deg %ld times (max %.1f)\n",
                    paF, paBigPost, paMaxPost, paBigPre, paMaxPre);
                long pj = 0, psp = 0, pmj = -1; float pmd = 0.0f;
                NetTakePoseStats(kMirrorSlot, &pj, &psp, &pmd, &pmj);
                TO1_LOG("[selfmirror]   drawn pose: %ld joints | one-frame spikes %ld | biggest per-frame joint turn %.1f deg (joint %ld)\n",
                    pj, psp, pmd, pmj);
                long rj = 0; float rmv = 0.0f, rtn = 0.0f;
                NetTakeRootStats(kMirrorSlot, &rj, &rmv, &rtn);
                TO1_LOG("[selfmirror]   body placement at post-anim: %ld jumps | biggest move %.3f m, turn %.1f deg per frame\n", rj, rmv, rtn);
                long rIn = 0, rDec = 0, rRig = 0, rInv = 0;
                NetTakeRejectStats(kMirrorSlot, &rIn, &rDec, &rRig, &rInv);
                TO1_LOG("[selfmirror]   lists in %ld, DROPPED: undecodable %ld, rig %ld, invalid %ld\n", rIn, rDec, rRig, rInv);
                g_jumpCount = 0; g_jumpMax = 0.0f;
                static bool s_layersLogged = false;
                if (!s_layersLogged) {
                    s_layersLogged = true;
                    NetDiagPlayerLayers([](const char* l) { TO1_LOG("[selfmirror]   %s\n", l); });
                }
                uint64_t lastId = 0;
                for (uint64_t id : ids)
                    if (id && id != lastId) {
                        lastId = id;
                        const char* n = SidName(id);
                        const uint64_t layer = NetDiagFindClipLayer(id);
                        TO1_LOG("[selfmirror]   missing clip %016llX \"%s\" -> other layer %016llX\n",
                            static_cast<unsigned long long>(id), n ? n : "?", static_cast<unsigned long long>(layer));
                    }
            }
        }

        // ---------------------------------------------------------------- boot_task (testing)
        // boot_task=<node>/<task> in tlou2-coop.ini: a few seconds after the main menu is up, the
        // game loads that story task (task-play-debug!, the call menu joining uses). Saving is
        // switched off for that game session so the test cannot overwrite the campaign autosave.
        void TickBootTask()
        {
            static bool done = false;
            static float menuSince = -1.0f;
            static StringId64 lastPage = ~0ull;
            if (done || g_cfg.bootTask.empty()) return;
            if (ENTITY::DOES_EXIST(SID("player")) || net::session::IsRunning()) { done = true; return; }   // already playing / joining
            // Wait for the main menu: a page on the main menu stack, steady for 3 s (logos and
            // the title screen come and go before it).
            const StringId64 page = MENU2::GET_TOP_PAGE_IN_STACK(MenuStack::main);
            if (page != lastPage) {
                lastPage = page;
                menuSince = page ? g_clock : -1.0f;
                const char* n = SidName(page);
                TO1_LOG("[test] boot_task: main menu page %016llX \"%s\"\n", static_cast<unsigned long long>(page), n ? n : "?");
            }
            if (menuSince < 0.0f || g_clock - menuSince < 3.0f) return;
            done = true;
            g_testBlockSaves = true;
            TO1_LOG("[test] boot_task: loading %s / %s (saving off for this session)\n", g_cfg.bootNode.c_str(), g_cfg.bootTask.c_str());
            Flash("Test boot: loading the test area (saving off)");
            PlayTaskFromMod(ToStringId64(g_cfg.bootNode.c_str()), ToStringId64(g_cfg.bootTask.c_str()));
        }

        // Runs the discovery probe once per level, a few seconds after the player appears, so a
        // test run's log always has the spawner list without anyone pressing F9.
        void AutoProbe()
        {
            static float playerSince = -1.0f;
            static bool probed = false;
            if (!ENTITY::DOES_EXIST(SID("player"))) { playerSince = -1.0f; probed = false; g_testPuppet = 0; net::hooks::SetGuardedTestPuppet(0); return; }
            if (playerSince < 0.0f) playerSince = g_clock;
            // The full spawner dump (a short hitch, ~400 log lines) only while a co-op session
            // runs; playing alone it is F9 only.
            if (!probed && multiplayer && g_clock - playerSince > 5.0f) {
                probed = true;
                ProbeAroundPlayer();
            }
        }

        // ---------------------------------------------------------------- No Return discovery (NR1)
        // The game world of the current task ([[task]+0x120]+0x18): "world-rogue" in No Return.
        StringId64 CurrentWorld()
        {
            const uintptr_t t = static_cast<uintptr_t>(DC::Call<"task-get-current">());
            if (!PlausiblePtr(t)) return 0;
            const uintptr_t node = ReadPtr(t + 0x120);
            uint64_t w = 0;
            return (node && SafeRead(node + 0x18, &w, 8)) ? w : 0;
        }

        // The exe's executable section: a script symbol whose function slot points in here is a
        // native (C++) script function, callable like DC::Call does.
        bool InExeCode(uintptr_t a)
        {
            static uintptr_t lo = 0, hi = 0;
            if (!lo) {
                const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(g_base);
                const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(g_base + dos->e_lfanew);
                const IMAGE_SECTION_HEADER* sec = IMAGE_FIRST_SECTION(nt);
                for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i)
                    if (sec[i].Characteristics & IMAGE_SCN_MEM_EXECUTE) {
                        lo = g_base + sec[i].VirtualAddress;
                        hi = lo + sec[i].Misc.VirtualSize;
                        break;
                    }
            }
            return a >= lo && a < hi;
        }

        // The function slot of a script symbol (0 if the symbol does not exist).
        uintptr_t ScriptFunctionSlot(StringId64 sid)
        {
            const DcValue* v = DcManager::Lookup(sid);
            uint64_t f = 0;
            if (!v || !SafeRead(reinterpret_cast<uintptr_t>(&v->val[SCRIPT_FUNC_INDEX]), &f, 8)) return 0;
            return f ? f : 1;                              // exists, but no function in that slot
        }

        // Where the game is, in the log whenever it changes (campaign chapter part / task, No
        // Return hideout / encounter): one line per change, plus the task object's names when
        // the part (node) changes. Cheap (one script call a second), runs solo too -- it is
        // how the No Return modes get mapped.
        void LogWhereWeAre()
        {
            static float next = 0.0f;
            static TaskId last{};
            if (g_clock < next) return;
            next = g_clock + 1.0f;
            if (!ENTITY::DOES_EXIST(SID("player"))) return;
            TaskId cur;
            if (!CurrentTask(cur)) return;
            const bool noReturn = CurrentWorld() == SID("world-rogue");
            if (cur.node == last.node && cur.task == last.task && cur.day == last.day) return;
            const bool newNode = cur.node != last.node;
            last = cur;
            auto name = [](StringId64 s) { const char* n = SidName(s); return n ? n : "?"; };
            TO1_LOG("[where] node %016llX \"%s\"  task %016llX \"%s\"  day %016llX \"%s\"  difficulty %llu%s\n",
                static_cast<unsigned long long>(cur.node), name(cur.node),
                static_cast<unsigned long long>(cur.task), name(cur.task),
                static_cast<unsigned long long>(cur.day), name(cur.day),
                static_cast<unsigned long long>(DC::Call<"get-difficulty">()), noReturn ? "  [No Return]" : "");
            if (newNode || noReturn) ProbeTask();          // No Return: every task (hideout, each encounter)
        }

        // Name tags: the partner's name centred 2.1 m above its puppet. Screen space is the
        // engine's virtual 1280x720 (world-space-to-screen-space, the same space DrawTextPrintV
        // uses). Hidden behind the camera (camera +Z is forward) and beyond 80 m.
        void DrawNameTagFor(StringId64 npc, const char* name, const Vector3& camPos, float fx, float fy, float fz)
        {
            if (!npc || !ENTITY::DOES_EXIST(npc)) return;
            for (const HiddenCopy& h : g_hiddenCopies)      // no tag while the copy is still hidden
                if (h.npc == npc) return;
            Vector3 head = LOCATOR::GET_TRANSFORM(npc).Position;
            head.y += 2.1f;
            const float dx = head.x - camPos.x, dy = head.y - camPos.y, dz = head.z - camPos.z;
            const float dist = std::sqrt(dx * dx + dy * dy + dz * dz);
            if (dist > 80.0f || dx * fx + dy * fy + dz * fz <= 0.0f) return;
            const Vector2 s = SYSTEM::WORLD_TO_SCREEN(head);
            if (!std::isfinite(s.x) || !std::isfinite(s.y) || s.x < 0.0f || s.x > 1280.0f || s.y < 0.0f || s.y > 720.0f) return;
            const float scale = dist < 15.0f ? 0.7f : 0.55f;
            const vec2 sz = DebugDrawCommon::GetTextWidthHeight(name, scale);
            DebugDrawCommon::DrawTextPrintV(s.x - sz.x * 0.5f, s.y - sz.y, scale, _rgb(255, 255, 255), "%s", name);
        }

        void DrawNameTags()
        {
            if (!g_cfg.nametags || !ENTITY::DOES_EXIST(SID("player"))) return;
            const bool connected = net::session::IsConnected();
            if (!connected && !g_testPuppet) return;
            const uintptr_t camLoc = CAMERA::GET_CAMERA_LOCATOR();
            if (!camLoc) return;
            const Vector3 camPos = LOCATOR::GET_LOCATOR_POSITION(camLoc);
            const Quaternion cq = LOCATOR::GET_LOCATOR_ROTATION(camLoc);
            // rotate (0,0,1) by the camera quaternion
            const float fx = 2.0f * (cq.x * cq.z + cq.w * cq.y);
            const float fy = 2.0f * (cq.y * cq.z - cq.w * cq.x);
            const float fz = 1.0f - 2.0f * (cq.x * cq.x + cq.y * cq.y);

            if (connected)
                for (NetPlayer& p : NetPlayers::Remotes())
                    if (p.spawned) DrawNameTagFor(p.npcSid, p.name[0] ? p.name : "Partner", camPos, fx, fy, fz);

            // The F10 test Ellie gets a tag too (our own name), so tags can be checked solo.
            if (g_testPuppet) DrawNameTagFor(g_testPuppet, net::session::LocalName(), camPos, fx, fy, fz);
        }

        // M3.85: the status line in the top-left corner is gone (the user asked for it to go):
        // the CO-OP menu (Insert) shows the connection, the ping and updates; short notices
        // (Flash) are drawn as a toast at the top of the screen (DrawToast, below).
        void DrawOverlay()
        {
            if (!g_cutscenePlaying.load(std::memory_order_relaxed) && !g_sceneHide.load(std::memory_order_relaxed))   // M3.98 / M3.113: no name tag over a cutscene or scene
                DrawNameTags();
        }

        // ---------------------------------------------------------------- CO-OP menu (M3.83)
        // Insert opens / closes it (Esc closes it too). Drawn by the mod with the engine's debug
        // draw (rectangles + text in the virtual 1280x720 the status line uses) and used with
        // the mouse: our own pointer follows the Windows cursor (mapped from the game window's
        // client area), a left click presses. While it is open every game command is off (no
        // camera, shooting or pause), a game menu on screen is hidden, and the game's own
        // SetCursorPos / ClipCursor calls are held back so the cursor can move freely.
        std::atomic<bool> g_menuOpen{ false };
        int        g_menuTab = 0;                          // 0 session, 1 settings, 2 about
        bool       g_menuJoinList = false;                 // M3.85: the session tab shows the hosting-friends list
        bool       g_menuJustOpened = false;               // M3.89: the pause note is logged once per opening
        // M3.91: the game's OWN pause while the menu is open (M3.89/M3.90 froze only the game
        // clock: scripted events and their sound went on). The menu manager's update (exe+FEFB00)
        // opens the pause menu when the "pause" command is pressed; it asks the input system
        // through exe+158F370 (input, command sid, 0, -1). For a couple of frames that check
        // answers "pressed" for "pause": the game pauses itself (game, scripts, sound) and its
        // pause menu is hidden under ours. Closing ours shows it again and presses "pause" once
        // more, which resumes.
        constexpr uint64_t kCmdPause = 0x49C3DAA7C502684Dull;    // "pause"
        SafetyHookInline   g_hkCmdActive;
        std::atomic<int>   g_injectPause{ 0 };                   // frames left that "pause" reads as pressed (resume)
        // M3.92 (M3.91 test: paused, then unpaused itself a moment later): two frames of
        // "pressed" when opening -- the first opened the pause menu, the second reached that
        // pause menu and closed it again. Opening now uses ONE press: the first check of "pause"
        // takes it.
        std::atomic<bool>  g_injectPauseOnce{ false };
        bool __fastcall hk_CmdActive(uintptr_t input, uint64_t cmd, char a3, int a4)
        {
            if (cmd == kCmdPause) {
                if (g_injectPauseOnce.exchange(false, std::memory_order_relaxed)) return true;
                if (g_injectPause.load(std::memory_order_relaxed) > 0) return true;
            }
            return g_hkCmdActive.fastcall<bool>(input, cmd, a3, a4);
        }
        enum class MenuPause { None, Requesting, Paused, Resuming };
        MenuPause  g_menuPause = MenuPause::None;
        ULONGLONG  g_menuPauseAt = 0;                            // real time (the game clock stops)
        bool       g_menuPauseHid = false;                       // we hid the game's pause menu
        bool       g_menuPausedGame = false;                     // (M3.90 clock pause; no longer used)

        // M3.90: the clock pause leaves the sound playing (M3.89 test). While the menu has the
        // game paused, the game's own Windows audio session is muted (ISimpleAudioVolume of this
        // process's default session on the default output), and unmuted when it closes -- only
        // if it was not muted already.
        bool g_menuMutedAudio = false;
        bool SetGameAudioMuted(bool mute)
        {
            const HRESULT ci = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
            bool ok = false, wasMuted = false;
            IMMDeviceEnumerator* en = nullptr;
            IMMDevice* dev = nullptr;
            IAudioSessionManager* mgr = nullptr;
            ISimpleAudioVolume* vol = nullptr;
            if (SUCCEEDED(CoCreateInstance(__uuidof(MMDeviceEnumerator), nullptr, CLSCTX_ALL, __uuidof(IMMDeviceEnumerator), reinterpret_cast<void**>(&en))) &&
                SUCCEEDED(en->GetDefaultAudioEndpoint(eRender, eConsole, &dev)) &&
                SUCCEEDED(dev->Activate(__uuidof(IAudioSessionManager), CLSCTX_ALL, nullptr, reinterpret_cast<void**>(&mgr))) &&
                SUCCEEDED(mgr->GetSimpleAudioVolume(nullptr, FALSE, &vol))) {
                BOOL m = FALSE;
                vol->GetMute(&m);
                wasMuted = m != FALSE;
                if (mute && !wasMuted) { ok = SUCCEEDED(vol->SetMute(TRUE, nullptr)); g_menuMutedAudio = ok; }
                else if (!mute && g_menuMutedAudio) { ok = SUCCEEDED(vol->SetMute(FALSE, nullptr)); g_menuMutedAudio = false; }
            }
            if (vol) vol->Release();
            if (mgr) mgr->Release();
            if (dev) dev->Release();
            if (en) en->Release();
            if (SUCCEEDED(ci)) CoUninitialize();
            // Windows can remember a muted app across starts: a marker file while we hold the
            // mute, so the next start unmutes if the game quit with the menu open (FixLeftMute)
            const std::string marker = GameDir() + "tlou2-coop-muted.flag";
            if (mute && ok) { std::ofstream(marker) << "the co-op menu muted the game; the next start unmutes it\n"; }
            else if (!mute) DeleteFileA(marker.c_str());
            TO1_LOG("[menu] game sound %s: %s\n", mute ? "muted" : "unmuted", ok ? "ok" : (mute && wasMuted ? "it was muted already" : "FAILED"));
            return ok;
        }

        // At start: the game quit while our menu had it muted -> unmute
        void FixLeftMute()
        {
            const std::string marker = GameDir() + "tlou2-coop-muted.flag";
            if (GetFileAttributesA(marker.c_str()) == INVALID_FILE_ATTRIBUTES) return;
            TO1_LOG("[menu] the game quit while the co-op menu had it muted -> unmuting\n");
            g_menuMutedAudio = true;
            SetGameAudioMuted(false);
        }
        StringId64 g_menuShownCheck = 0;                   // M3.88: game menu stack we asked to come back ...
        float      g_menuShownCheckAt = 0.0f;              // ... and when to check it did (log; show again if not)
        StringId64 g_menuHidden[2] = {};                   // game menu stacks we hid while open
        float      g_mx = 640.0f, g_my = 360.0f;           // pointer, in the text space (g_uiW x 720)
        // M3.116 (ultrawide, M3.103 screenshot from a 21:9 screen: text and buttons started left of
        // the panel, both labels sat on the teal "Host" button, the panel's right part was empty):
        // the engine stretches debug-draw RECTANGLES over the whole width as 1280 x 720, but draws
        // TEXT at the height's scale from the left edge, so its space is 720 * aspect wide. The
        // menu is laid out in the text space (g_uiW wide) and ui::Rect squeezes x by 1280 / g_uiW.
        // Narrower than 16:9: left as it was (1280).
        float      g_uiW = 1280.0f;
        void UpdateUiWidth()
        {
            static float s_next = 0.0f;
            if (g_clock < s_next) return;
            s_next = g_clock + 1.0f;
            HWND w = GetForegroundWindow();
            if (!w) return;
            DWORD pid = 0;
            GetWindowThreadProcessId(w, &pid);
            if (pid != GetCurrentProcessId()) return;
            RECT rc{};
            if (!GetClientRect(w, &rc) || rc.right <= 0 || rc.bottom <= 0) return;
            float nw = 720.0f * static_cast<float>(rc.right) / static_cast<float>(rc.bottom);
            if (nw < 1280.0f) nw = 1280.0f;
            if (std::fabs(nw - g_uiW) > 1.0f) {
                TO1_LOG("[menu] game window %ldx%ld -> menu text space %.0f x 720 (boxes squeezed by %.3f)\n", rc.right, rc.bottom, nw, 1280.0f / nw);
                g_uiW = nw;
            }
        }
        bool       g_mDown = false, g_mClick = false;
        std::function<void()> g_menuPending;               // run after drawing (never mid-frame)

        SafetyHookInline g_hkSetCursorPos, g_hkClipCursor;
        RECT g_gameClip{};
        bool g_gameClipSet = false, g_gameClipNull = true;
        BOOL WINAPI hk_SetCursorPos(int x, int y)
        {
            if (g_menuOpen.load(std::memory_order_relaxed)) return TRUE;
            return g_hkSetCursorPos.call<BOOL>(x, y);
        }
        BOOL WINAPI hk_ClipCursor(const RECT* r)
        {
            if (r) { g_gameClip = *r; g_gameClipNull = false; }       // remembered for when the menu closes
            else g_gameClipNull = true;
            g_gameClipSet = true;
            if (g_menuOpen.load(std::memory_order_relaxed)) return TRUE;
            return g_hkClipCursor.call<BOOL>(r);
        }
        // M3.93: while the menu is open the game must not get the mouse (its pause menu is open
        // under ours and would take the clicks). Its window gets no mouse / raw-input messages
        // (window subclass), and its GetCursorPos sees the cursor parked in the window's top-
        // right corner. The menu itself reads the real cursor through the hook's trampoline.
        SafetyHookInline g_hkGetCursorPos;
        HWND    g_menuWnd = nullptr;
        WNDPROC g_menuOrigWndProc = nullptr;
        bool    g_menuWndUnicode = true;
        BOOL WINAPI hk_GetCursorPos(LPPOINT p)
        {
            const BOOL r = g_hkGetCursorPos.call<BOOL>(p);
            if (r && p && g_menuOpen.load(std::memory_order_relaxed) && g_menuWnd) {
                RECT rc{};
                if (GetClientRect(g_menuWnd, &rc)) {
                    POINT c{ rc.right - 2, 2 };
                    ClientToScreen(g_menuWnd, &c);
                    *p = c;
                }
            }
            return r;
        }
        BOOL RealCursorPos(POINT* p) { return g_hkGetCursorPos ? g_hkGetCursorPos.call<BOOL>(p) : GetCursorPos(p); }
        LRESULT CALLBACK MenuWndProc(HWND h, UINT m, WPARAM w, LPARAM l)
        {
            if (g_menuOpen.load(std::memory_order_relaxed)) {
                if (m >= WM_MOUSEFIRST && m <= WM_MOUSELAST) return 0;
                if (m == WM_INPUT) return g_menuWndUnicode ? DefWindowProcW(h, m, w, l) : DefWindowProcA(h, m, w, l);
            }
            return g_menuWndUnicode ? CallWindowProcW(g_menuOrigWndProc, h, m, w, l) : CallWindowProcA(g_menuOrigWndProc, h, m, w, l);
        }
        void SubclassGameWindow(HWND w)
        {
            if (!w || w == g_menuWnd) return;
            if (g_menuWnd && g_menuOrigWndProc) {                // a new window (rare): undo the old one
                if (g_menuWndUnicode) SetWindowLongPtrW(g_menuWnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(g_menuOrigWndProc));
                else SetWindowLongPtrA(g_menuWnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(g_menuOrigWndProc));
            }
            g_menuWndUnicode = IsWindowUnicode(w) != FALSE;
            const LONG_PTR prev = g_menuWndUnicode ? SetWindowLongPtrW(w, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(MenuWndProc))
                                                   : SetWindowLongPtrA(w, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(MenuWndProc));
            g_menuOrigWndProc = reinterpret_cast<WNDPROC>(prev);
            g_menuWnd = prev ? w : nullptr;
            TO1_LOG("[menu] game window input filter: %s\n", prev ? "on" : "FAILED");
        }

        void InstallMenuHooks()
        {
            HMODULE u = GetModuleHandleA("user32.dll");
            if (!u) return;
            if (FARPROC f = GetProcAddress(u, "SetCursorPos"))
                g_hkSetCursorPos = safetyhook::create_inline(reinterpret_cast<void*>(f), reinterpret_cast<void*>(hk_SetCursorPos));
            if (FARPROC f = GetProcAddress(u, "ClipCursor"))
                g_hkClipCursor = safetyhook::create_inline(reinterpret_cast<void*>(f), reinterpret_cast<void*>(hk_ClipCursor));
            TO1_LOG("[menu] cursor hooks: SetCursorPos %s, ClipCursor %s\n", g_hkSetCursorPos ? "ok" : "FAILED", g_hkClipCursor ? "ok" : "FAILED");
            if (FARPROC f = GetProcAddress(u, "GetCursorPos"))
                g_hkGetCursorPos = safetyhook::create_inline(reinterpret_cast<void*>(f), reinterpret_cast<void*>(hk_GetCursorPos));
            TO1_LOG("[menu] GetCursorPos hook: %s\n", g_hkGetCursorPos ? "ok" : "FAILED");
            g_hkCmdActive = safetyhook::create_inline(reinterpret_cast<void*>(g_base + 0x158F370), reinterpret_cast<void*>(hk_CmdActive));
            TO1_LOG("[menu] pause hook (command check exe+158F370): %s\n", g_hkCmdActive ? "ok" : "FAILED");
            g_hkSendEvent = safetyhook::create_inline(reinterpret_cast<void*>(g_base + 0x15734D0), reinterpret_cast<void*>(hk_SendEvent));
            TO1_LOG("[interact] send-event hook (exe+15734D0): %s\n", g_hkSendEvent ? "ok" : "FAILED");
            g_hkSkipMenu = safetyhook::create_mid(reinterpret_cast<void*>(g_base + 0xFE75EB), hk_SkipMenu);
            TO1_LOG("[cutscene] skip hook (pause menu exe+FE75EB): %s\n", g_hkSkipMenu ? "ok" : "FAILED");
        }

        void SaveSetting(const char* key, const char* value)
        {
            const std::string path = GameDir() + "tlou2-coop.ini";
            std::vector<std::string> lines;
            { std::ifstream in(path); std::string l; while (std::getline(in, l)) lines.push_back(l); }
            bool found = false;
            for (std::string& l : lines) {
                const std::string t = Trim(l);
                const size_t eq = t.find('=');
                if (t.empty() || t[0] == ';' || t[0] == '#' || eq == std::string::npos) continue;
                if (Trim(t.substr(0, eq)) == key) { l = std::string(key) + "=" + value; found = true; break; }
            }
            if (!found) lines.push_back(std::string(key) + "=" + value);
            std::ofstream out(path, std::ios::trunc);
            for (const std::string& l : lines) out << l << "\n";
            TO1_LOG("[menu] setting %s=%s saved\n", key, value);
        }

        // ---- drawing helpers (virtual 1280x720)
        namespace ui {
            // M3.84: box colours are given as seen on screen; Rect converts them (the engine
            // brightens rectangle colours like linear values -- M3.83 screenshot: the dark panel
            // came out mid grey, the teal pale mint). Text colours are used as they are.
            // M3.138: like the game's own menus -- off-white on near-black, a grey bar with a
            // bright edge under the pointer, colour only for states (connected, waiting, leaving). The
            // text stays light on the bar: the engine draws a dark outline round it (dark text smears).
            constexpr uint32_t kText     = _rgba(236, 233, 226, 255);
            constexpr uint32_t kSub      = _rgba(178, 175, 168, 255);
            constexpr uint32_t kFaint    = _rgba(128, 126, 121, 255);
            constexpr uint32_t kInk      = _rgba(255, 253, 247, 255);   // text on the bar
            constexpr uint32_t kInkSub   = _rgba(222, 218, 208, 255);
            constexpr uint32_t kBar      = _rgba(88, 84, 76, 255);
            constexpr uint32_t kEdge     = _rgba(232, 227, 214, 255);
            constexpr uint32_t kDangerBar= _rgba(150, 44, 38, 255);
            constexpr uint32_t kLine     = _rgba(255, 255, 255, 38);
            constexpr uint32_t kRow      = _rgba(255, 255, 255, 13);
            constexpr uint32_t kOk       = _rgba(134, 196, 128, 255);
            constexpr uint32_t kWait     = _rgba(222, 176, 92, 255);
            constexpr uint32_t kOff      = _rgba(140, 138, 132, 255);

            uint32_t Mix(uint32_t a, uint32_t b, float t)
            {
                uint32_t r = 0;
                for (int s = 0; s < 32; s += 8) {
                    const float x = static_cast<float>((a >> s) & 0xFF), y = static_cast<float>((b >> s) & 0xFF);
                    r |= static_cast<uint32_t>(x + (y - x) * t + 0.5f) << s;
                }
                return r;
            }
            float g_fade = 1.0f;                               // the whole menu while it opens (0..1)
            float g_dt = 0.016f;                               // real time: the game clock stops while paused
            uint32_t Fade(uint32_t c) { return (c & 0x00FFFFFFu) | (static_cast<uint32_t>(((c >> 24) & 0xFF) * g_fade + 0.5f) << 24); }
            // the light bar eases in and out per row (key = its place on screen)
            float Ease(float x, float y, bool on)
            {
                static std::unordered_map<int, float> s_v;
                float& v = s_v[static_cast<int>(x) * 1000 + static_cast<int>(y)];
                v += ((on ? 1.0f : 0.0f) - v) * (1.0f - std::exp(-(on ? 26.0f : 14.0f) * g_dt));
                return v;
            }

            uint32_t Lin(uint32_t c)
            {
                auto ch = [](uint32_t v) { return static_cast<uint32_t>(std::pow(v / 255.0f, 2.2f) * 255.0f + 0.5f); };
                return (c & 0xFF000000u) | (ch((c >> 16) & 0xFF) << 16) | (ch((c >> 8) & 0xFF) << 8) | ch(c & 0xFF);
            }
            void Rect(float x, float y, float w, float h, uint32_t c)
            {
                const float k = 1280.0f / g_uiW;               // M3.116: text space -> the rectangles' 1280 space
                DebugDrawCommon::DrawRectangle(x * k, y, (x + w) * k, y + h, Lin(Fade(c)));
            }
            void Frame(float x, float y, float w, float h, uint32_t c)
            {
                Rect(x, y, w, 1.0f, c); Rect(x, y + h - 1.0f, w, 1.0f, c);
                Rect(x, y, 1.0f, h, c); Rect(x + w - 1.0f, y, 1.0f, h, c);
            }
            bool Hover(float x, float y, float w, float h) { return g_mx >= x && g_mx < x + w && g_my >= y && g_my < y + h; }
            vec2 Size(const char* s, float sz) { return DebugDrawCommon::GetTextWidthHeight(s, sz); }
            void Text(float x, float y, float sz, uint32_t c, const char* s) { DebugDrawCommon::DrawTextPrintV(x, y, sz, Fade(c), "%s", s); }
            void TextMid(float x, float y, float w, float h, float sz, uint32_t c, const char* s)
            {
                const vec2 t = Size(s, sz);
                Text(x + (w - t.x) * 0.5f, y + (h - t.y) * 0.5f, sz, c, s);
            }
            // one line of a list: label, a smaller line under it, something at the right end.
            // True when clicked. style 1 = leaves / stops something (red bar).
            bool Item(float x, float y, float w, float h, const char* label, const char* desc, const char* right, int style = 0, bool enabled = true)
            {
                const bool hov = enabled && Hover(x, y, w, h);
                const float e = Ease(x, y, hov);
                Rect(x, y, w, h, kRow);
                if (e > 0.01f) Rect(x, y, w, h, Mix(style == 1 ? (kDangerBar & 0x00FFFFFFu) : (kBar & 0x00FFFFFFu), style == 1 ? kDangerBar : kBar, e));
                if (e > 0.01f) Rect(x, y, 3.0f, h, Mix(kEdge & 0x00FFFFFFu, kEdge, e));
                const uint32_t ink = style == 1 ? kText : kInk, ink2 = style == 1 ? kText : kInkSub;
                const float tx = x + 20.0f + 4.0f * e;
                const vec2 tl = Size(label, 0.78f);
                if (desc && desc[0]) {
                    Text(tx, y + h * 0.5f - tl.y - 0.5f, 0.78f, !enabled ? kFaint : Mix(kText, ink, e), label);
                    Text(tx, y + h * 0.5f + 3.0f, 0.6f, !enabled ? kFaint : Mix(kSub, ink2, e), desc);
                }
                else Text(tx, y + (h - tl.y) * 0.5f, 0.78f, !enabled ? kFaint : Mix(kText, ink, e), label);
                if (right && right[0]) {
                    const vec2 tr = Size(right, 0.68f);
                    Text(x + w - 20.0f - tr.x, y + (h - tr.y) * 0.5f, 0.68f, !enabled ? kFaint : Mix(kSub, ink, e), right);
                }
                return hov && g_mClick;
            }
            // a key and what it does; returns the width used
            float Key(float x, float y, const char* key, const char* what)
            {
                const vec2 k = Size(key, 0.56f), t = Size(what, 0.6f);
                const float kw = k.x + 16.0f;
                Rect(x, y, kw, 22.0f, _rgba(255, 255, 255, 34));
                TextMid(x, y, kw, 22.0f, 0.56f, kText, key);
                Text(x + kw + 9.0f, y + (22.0f - t.y) * 0.5f, 0.6f, kSub, what);
                return kw + 9.0f + t.x;
            }
            // our pointer: an arrow from 1-px rows, dark outline under a white body
            void Pointer(float x, float y)
            {
                for (int r = 0; r < 15; ++r) {
                    const float w = r < 11 ? 1.0f + r * 0.72f : 1.0f + (14 - r) * 1.6f;
                    Rect(x - 1.0f, y + r - 1.0f, w + 2.0f, 3.0f, _rgba(0, 0, 0, 220));
                }
                for (int r = 0; r < 14; ++r) {
                    const float w = r < 11 ? 1.0f + r * 0.72f : 1.0f + (13 - r) * 1.6f;
                    Rect(x, y + r, w, 1.0f, _rgba(255, 255, 255, 255));
                }
            }
        }

        // M3.85: short notices (Flash) as a toast at the top centre, fading out at the end; an
        // update that is available is announced once this way (the status line used to say it).
        // M3.140: the friend still builds shaders on their main menu and we are in the game already ->
        // the game's own pause (as above) until they are done. Esc plays on without them.
        void TickShaderHold()
        {
            enum class Hold { None, Requesting, Holding, Releasing };
            static Hold  s_hold = Hold::None;
            static float s_at = 0.0f, s_retryAt = 0.0f, s_heldAt = 0.0f;
            static bool  s_skip = false, s_wasBuilding = false;
            static int   s_presses = 0;
            const bool paused = TIME::IS_GAME_PAUSED();
            const bool inGame = ENTITY::DOES_EXIST(SID("player"));
            const bool building = g_shFriend.Building() && !g_shFriend.inGame;
            const float s = g_clock - s_at;
            if (building != s_wasBuilding) {
                s_wasBuilding = building;
                TO1_LOG("[shaders] the friend's: %d of %d left -> %s\n", g_shFriend.pending, g_shFriend.total, building ? "we wait for them" : "no more waiting");
                if (!building) s_skip = false;
            }
            char m[128];
            if (building) snprintf(m, sizeof(m), s_hold == Hold::Holding ? "Your friend is building shaders: %d%% - waiting for them (Esc plays on)"
                : "Your friend is building shaders: %d%%", g_shFriend.Percent());
            switch (s_hold) {
            case Hold::None:
                if (!building) break;
                ShaderNote(m);
                if (!inGame || paused || s_skip || g_cutHoldActive || g_clock < s_retryAt || g_menuOpen.load() || g_menuPause != MenuPause::None) break;
                s_hold = Hold::Requesting; s_at = g_clock;
                g_injectPauseOnce.store(true);
                break;
            case Hold::Requesting:
                if (paused) { s_hold = Hold::Holding; s_at = s_heldAt = g_clock; TO1_LOG("[shaders] our game is paused until they are done\n"); }
                else if (s > 1.5f) { s_hold = Hold::None; g_injectPauseOnce.store(false); s_retryAt = g_clock + 3.0f; }   // (loading, a cutscene: again soon)
                break;
            case Hold::Holding:
                if (!paused) { s_hold = Hold::None; s_skip = building; TO1_LOG("[shaders] unpaused (by you) -> playing on without waiting\n"); break; }
                if (building) { ShaderNote(m); break; }
                TO1_LOG("[shaders] waited %.0f s -> going on\n", g_clock - s_heldAt);
                Flash("Your friend is ready");
                s_hold = Hold::Releasing; s_at = g_clock; s_presses = 0;
                break;
            case Hold::Releasing:
                if (!paused) { TO1_LOG("[shaders] our game goes on\n"); s_hold = Hold::None; }
                else if ((s_presses == 0 && s > 0.05f) || (s_presses == 1 && s > 1.2f)) { g_injectPause.store(2); ++s_presses; }
                else if (s > 2.5f) { TO1_LOG("[shaders] still paused, Esc resumes\n"); Flash("Your friend is ready - press Esc to go on"); s_hold = Hold::None; }
                break;
            }
            // nr_selftest=4: a made-up friend finishes 1200 shaders in 14 s
            if (g_shTestFriend == 1) {
                static float s_t0 = -1.0f, s_n = 0.0f;
                if (s_t0 < 0.0f) s_t0 = g_clock;
                if (g_clock >= s_n) { s_n = g_clock + 0.5f; g_shFriend.Set((std::max)(0, 1200 - static_cast<int>((g_clock - s_t0) * 86.0f)), 1200, false); }
                if (g_clock - s_t0 > 22.0f) { g_shTestFriend = 2; TO1_LOG("[test] shaders: end, game %s, hold %d\n", paused ? "STILL PAUSED" : "running", static_cast<int>(s_hold)); }
            }
        }

        void DrawToast()
        {
            static bool s_toldUpdate = false;
            if (!s_toldUpdate && coop::update::GetState() == coop::update::State::Available) {
                s_toldUpdate = true;
                char m[128];
                snprintf(m, sizeof(m), "Update %s is available - press Insert to install it", coop::update::LatestName());
                Flash(m);
            }
            if (!g_flash[0] || g_clock >= g_flashUntil) return;
            const float left = g_flashUntil - g_clock;
            const float a = left < 0.6f ? left / 0.6f : 1.0f;              // fade over the last 0.6 s
            const vec2 t = ui::Size(g_flash, 0.62f);
            UpdateUiWidth();
            const float w = t.x + 48.0f, h = 34.0f, x = (g_uiW - w) * 0.5f, y = 26.0f;
            ui::Rect(x, y, w, h, _rgba(12, 12, 12, static_cast<uint32_t>(225 * a)));
            ui::Rect(x, y, 2.0f, h, _rgba(226, 222, 212, static_cast<uint32_t>(255 * a)));
            ui::Text(x + 26.0f, y + (h - t.y) * 0.5f, 0.62f, _rgba(240, 242, 245, static_cast<uint32_t>(255 * a)), g_flash);
        }

        // M3.87: every time the game starts, a small pop-up in the bottom-right corner reminds
        // that Insert opens the co-op menu. It waits for the main menu (or a loaded game: the
        // intro videos come first), stays 10 s, slides / fades, and goes as soon as the menu
        // is opened.
        void DrawStartHint()
        {
            static ULONGLONG s_start = 0;
            static bool s_done = false;
            if (s_done) return;
            if (g_menuOpen.load()) { s_done = true; return; }
            if (!s_start) {
                const bool ready = MENU2::GET_TOP_PAGE_IN_STACK(MenuStack::main) || ENTITY::DOES_EXIST(SID("player"));
                if (!ready) return;
                s_start = GetTickCount64();
                TO1_LOG("[menu] start hint shown (Insert opens the co-op menu)\n");
            }
            const float t = (GetTickCount64() - s_start) / 1000.0f;
            constexpr float kShow = 10.0f, kFade = 0.5f;
            if (t > kShow) { s_done = true; return; }
            const float a = t < kFade ? t / kFade : (t > kShow - kFade ? (kShow - t) / kFade : 1.0f);
            const float slide = (1.0f - a) * 24.0f;                   // slides in from the right
            const auto A = [a](uint32_t c) { return (c & 0x00FFFFFFu) | (static_cast<uint32_t>(((c >> 24) & 0xFF) * a) << 24); };

            const char* pre = "Press";
            const char* key = "Insert";
            const char* post = "to open the co-op menu";
            const float sz = 0.62f;
            const vec2 sp = ui::Size(pre, sz), sk = ui::Size(key, 0.58f), so = ui::Size(post, sz);
            const float kw = sk.x + 20.0f, gap = 10.0f;
            const float w = 22.0f + sp.x + gap + kw + gap + so.x + 22.0f, h = 46.0f;
            UpdateUiWidth();
            const float x = g_uiW - 24.0f - w + slide, y = 720.0f - 24.0f - h;
            ui::Rect(x + 3.0f, y + 4.0f, w, h, A(_rgba(0, 0, 0, 90)));                 // shadow
            ui::Rect(x, y, w, h, A(_rgba(12, 12, 12, 230)));
            ui::Rect(x, y, 2.0f, h, A(_rgba(226, 222, 212, 255)));                      // light edge
            float cx = x + 22.0f;
            const float ty = y + (h - sp.y) * 0.5f;
            ui::Text(cx, ty, sz, A(_rgba(240, 242, 245, 255)), pre);
            cx += sp.x + gap;
            ui::Rect(cx, y + 10.0f, kw, h - 20.0f, A(_rgba(62, 61, 58, 255)));        // key cap
            ui::Rect(cx, y + h - 12.0f, kw, 2.0f, A(_rgba(38, 37, 35, 255)));
            ui::Text(cx + 10.0f, y + (h - sk.y) * 0.5f - 1.0f, 0.58f, A(_rgba(240, 242, 245, 255)), key);
            cx += kw + gap;
            ui::Text(cx, ty, sz, A(_rgba(196, 202, 210, 255)), post);
        }

        const char* MenuStatusText(uint32_t& color)
        {
            if (g_searching && !net::session::IsRunning()) { color = ui::kWait; return "Looking for a hosting friend..."; }
            if (!net::session::IsRunning()) { color = ui::kOff; return "Not connected"; }
            if (net::session::IsConnected()) { color = ui::kOk; return net::session::IsHost() ? "Hosting - friend connected" : "In your friend's game"; }
            color = ui::kWait;
            return net::session::IsHost() ? "Hosting - waiting for your friend" : "Joining...";
        }

        void OpenMenu()
        {
            SubclassGameWindow(GetForegroundWindow());     // M3.93: the game gets no mouse while open
            g_menuOpen.store(true);
            g_menuJustOpened = true;
            // a game menu on screen (main / pause menu) would react to the same clicks: hide it
            int h = 0;
            // M3.93: only the main menu; in game the "ingame" stack is the pause menu, and hiding
            // it ends the pause (it stays open under ours, without mouse input)
            for (const MenuStack st : { MenuStack::main }) {
                const uint64_t shown = DC::Call<"menu2-is-page-stack-shown?">(static_cast<uint64_t>(st));
                if ((shown & 0xFF) && MENU2::GET_TOP_PAGE_IN_STACK(st)) {
                    DC::Call<"menu2-hide-page-stack">(static_cast<uint64_t>(st), 1ull);
                    g_menuHidden[h++] = static_cast<StringId64>(st);
                }
            }
            // free the cursor and start it in the middle of the game window
            if (g_hkClipCursor) g_hkClipCursor.call<BOOL>(static_cast<const RECT*>(nullptr));
            if (HWND w = GetForegroundWindow()) {
                RECT rc{}; GetClientRect(w, &rc);
                POINT c{ (rc.right - rc.left) / 2, (rc.bottom - rc.top) / 2 };
                ClientToScreen(w, &c);
                if (g_hkSetCursorPos) g_hkSetCursorPos.call<BOOL>(static_cast<int>(c.x), static_cast<int>(c.y));
            }
            g_mDown = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;   // a held button is not a click
            TO1_LOG("[menu] CO-OP menu opened (%d game menu stack(s) hidden)\n", h);
            AUDIO::PLAY_SOUND(SID("sfx-change"));
        }

        void CloseMenu()
        {
            if (!g_menuOpen.load()) return;
            g_menuOpen.store(false);
            g_menuJoinList = false;
            g_browsing = false;
            // M3.91: we paused the game -> bring its pause menu back and resume (TickMenuPause)
            if (g_menuPause == MenuPause::Paused || g_menuPause == MenuPause::Requesting) {
                if (g_menuPauseHid) {
                    DC::Call<"menu2-show-page-stack">(static_cast<uint64_t>(MenuStack::ingame));
                    g_menuPauseHid = false;
                }
                g_menuPause = MenuPause::Resuming;
                g_menuPauseAt = GetTickCount64();
            }
            // M3.88 (the game's main menu stayed gone after ours closed): menu2-show-page-stack
            // (exe+1B3D8A0) only flags the stack to come back (stack+0x4E6 = 1), it shows a
            // frame or more later; the old code then saw it still hidden and called
            // menu2-hide-page-stack(st, 0) -- which hides it again (exe+1B3C4B0 ignores its
            // bool). Now: show only, and the log says a second later whether it is back.
            for (StringId64& st : g_menuHidden) {
                if (!st) continue;
                DC::Call<"menu2-show-page-stack">(static_cast<uint64_t>(st));
                g_menuShownCheck = st;
                g_menuShownCheckAt = g_clock + 1.0f;
                st = 0;
            }
            // give the game its cursor clip back
            if (g_hkClipCursor && g_gameClipSet) g_hkClipCursor.call<BOOL>(g_gameClipNull ? static_cast<const RECT*>(nullptr) : &g_gameClip);
            TO1_LOG("[menu] CO-OP menu closed\n");
        }

        // M3.85: "Join a friend" -> the Steam friends who are hosting right now (their 'H' reached
        // us in the last 6 s; the list asks again every 1.5 s while open), each with a Join
        // button, then the friends in this game who are not hosting (greyed out).
        void DrawJoinList(float x, float y, float w)
        {
            using namespace ui;
            if (Item(x, y, w, 40.0f, "Back", nullptr, nullptr)) { g_menuJoinList = false; g_browsing = false; AUDIO::PLAY_SOUND(SID("sfx-change")); return; }
            if (!net::steam::Available()) {
                Text(x + 20.0f, y + 62.0f, 0.68f, kText, "Steam is not available");
                Text(x + 20.0f, y + 86.0f, 0.6f, kSub, "For LAN play, set join_ip in tlou2-coop.ini.");
                return;
            }
            static std::vector<uint64_t> s_inGame;
            static float s_nextFriends = 0.0f;
            if (g_clock >= s_nextFriends) { s_nextFriends = g_clock + 2.0f; s_inGame.clear(); net::steam::FriendsInThisGame(s_inGame); }

            float ry = y + 52.0f;
            const float rh = 60.0f;
            int rows = 0;
            for (const HostSeen& h : g_hostsSeen) {
                if (rows >= 5) break;
                if (Item(x, ry, w, rh - 6.0f, net::steam::FriendName(h.id), "Hosting a game", "Join")) {
                    const uint64_t id = h.id;
                    g_menuPending = [id] { CloseMenu(); g_joinTarget = id; StartSession(Want::Join); };
                }
                ry += rh;
                ++rows;
            }
            // friends in this game who are not hosting
            for (uint64_t f : s_inGame) {
                if (rows >= 5) break;
                bool hosting = false;
                for (const HostSeen& h : g_hostsSeen) if (h.id == f) hosting = true;
                if (hosting) continue;
                Item(x, ry, w, rh - 6.0f, net::steam::FriendName(f), "Playing, not hosting", nullptr, 0, false);
                ry += rh;
                ++rows;
            }
            if (g_hostsSeen.empty()) {
                static const char* dots[4] = { "", ".", "..", "..." };
                char m[96];
                snprintf(m, sizeof(m), "Looking for friends who are hosting%s", dots[static_cast<int>(g_clock * 2.0f) & 3]);
                Text(x + 20.0f, ry + 12.0f, 0.68f, kText, m);
                Text(x + 20.0f, ry + 36.0f, 0.6f, kSub, s_inGame.empty() ? "None of your Steam friends are playing TLOU2 right now."
                                                                    : "Ask your friend to press Insert and pick Host a game.");
            }
        }

        void DrawMenuSession(float x, float y, float w)
        {
            using namespace ui;
            if (g_menuJoinList && !net::session::IsRunning()) { DrawJoinList(x, y, w); return; }
            g_menuJoinList = false;
            uint32_t sc = kOff;
            const char* status = MenuStatusText(sc);
            {
                const vec2 ts = Size(status, 1.0f);
                Rect(x, y + ts.y * 0.5f - 4.0f, 8.0f, 8.0f, sc);
                Text(x + 20.0f, y, 1.0f, kText, status);
            }
            char sub[160] = "";
            if (net::session::IsConnected()) {
                for (NetPlayer& p : NetPlayers::Remotes()) {
                    const int ping = p.PingMs();
                    if (ping >= 0) snprintf(sub, sizeof(sub), "%s  -  ping %d ms%s", p.DisplayName(), ping,
                        g_blockSaves.load(std::memory_order_relaxed) ? "  -  your saving is off while in their game" : "");
                    else snprintf(sub, sizeof(sub), "%s", p.DisplayName());
                    break;
                }
            }
            else if (!net::session::IsRunning() && !g_searching)
                snprintf(sub, sizeof(sub), "Host to let a Steam friend join you, or join a friend who is hosting.");
            else if (net::session::IsHost())
                snprintf(sub, sizeof(sub), "Your friend opens this menu and picks Join, or presses F8.");
            Text(x + 20.0f, y + 32.0f, 0.62f, kSub, sub);

            float by = y + 74.0f;
            const float bh = 62.0f, step = 68.0f;
            if (!net::session::IsRunning() && !g_searching) {
                if (Item(x, by, w, bh, "Host a game", "A Steam friend joins you where you are now.", nullptr)) g_menuPending = [] { CloseMenu(); StartSession(Want::Host); };
                by += step;
                if (Item(x, by, w, bh, "Join a friend", "See which of your friends are hosting.", nullptr)) {
                    if (!g_cfg.joinIp.empty()) g_menuPending = [] { CloseMenu(); StartSession(Want::Join); };   // LAN: join_ip
                    else { g_menuJoinList = true; g_browsing = true; g_nextBrowseQuery = 0.0f; AUDIO::PLAY_SOUND(SID("sfx-change")); }
                }
                Text(x + 20.0f, by + bh + 12.0f, 0.6f, kFaint, "Your own save is never touched while you are in a friend's game.");
                by += 24.0f;
            }
            else {
                const char* label = (g_searching && !net::session::IsRunning()) ? "Stop looking"
                                  : net::session::IsHost() ? "Stop hosting" : "Leave the game";
                // M3.116: "Go to <friend>" -- right behind them. Only in the same story part (another
                // part's map is not loaded here), not during a cutscene, and with a fresh position.
                if (net::session::IsConnected()) {
                    NetPlayer* fr = nullptr;
                    for (NetPlayer& p : NetPlayers::Remotes()) { fr = &p; break; }
                    TaskId id;
                    const char* why = nullptr;
                    if (!fr || fr->SecondsSinceLastPacket(g_clock) > 3.0f) why = "No position from your friend yet";
                    else if (!ENTITY::DOES_EXIST(SID("player")) || ENTITY::GET_HEALTH(SID("player")) <= 0.0f) why = "Not while loading or dead";
                    else if (g_cutscenePlaying.load(std::memory_order_relaxed)) why = "Not during a cutscene";
                    else if (!CurrentTask(id) || (g_partnerPart.known && g_partnerPart.node && g_partnerPart.node != id.node))
                        why = "Your friend is in another part of the story";
                    char go[64];
                    snprintf(go, sizeof(go), "Go to %s", fr ? fr->DisplayName() : "friend");
                    if (Item(x, by, w, bh, go, why ? why : "Puts you right behind your friend.", nullptr, 0, why == nullptr) && !why && fr) {
                        const PlayerNetState st = fr->State();
                        g_menuPending = [st] {
                            CloseMenu();
                            const Quaternion q{ st.rotX, st.rotY, st.rotZ, st.rotW };
                            const float fx = 2.0f * (q.x * q.z + q.w * q.y), fz = 1.0f - 2.0f * (q.x * q.x + q.y * q.y);
                            const float fl = std::sqrt(fx * fx + fz * fz);
                            Vector3 p{ st.posX, st.posY, st.posZ };
                            if (fl > 0.01f) { p.x -= fx / fl * 1.0f; p.z -= fz / fl * 1.0f; }   // 1 m behind them
                            TeleportPlayer(p, q);
                            TO1_LOG("[menu] teleported to the friend: %.1f %.1f %.1f\n", p.x, p.y, p.z);
                            Flash("Moved to your friend");
                        };
                    }
                    by += step;
                }
                if (Item(x, by, w, bh, label, net::session::IsHost() ? "Your friend is sent back; you keep playing on your own." : "You keep playing on your own.", nullptr, 1))
                    g_menuPending = [] { CloseMenu(); StopSession(); };
            }

            // update strip
            by += bh + 26.0f;
            const coop::update::State us = coop::update::GetState();
            Rect(x, by, w, 1.0f, kLine);
            by += 12.0f;
            char upd[128];
            switch (us) {
            case coop::update::State::Available:   snprintf(upd, sizeof(upd), "Update %s is available", coop::update::LatestName()); break;
            case coop::update::State::Downloading: snprintf(upd, sizeof(upd), "Downloading %s...", coop::update::LatestName()); break;
            case coop::update::State::Done:        snprintf(upd, sizeof(upd), "Updated to %s - the game restarts by itself", coop::update::LatestName()); break;
            case coop::update::State::Checking:    snprintf(upd, sizeof(upd), "Checking GitHub for updates..."); break;
            case coop::update::State::Failed:      snprintf(upd, sizeof(upd), "The update check failed (see tlou2-coop.log)"); break;
            case coop::update::State::UpToDate:    snprintf(upd, sizeof(upd), "You have the newest build (%s)", coop::version::kName); break;
            default:                               snprintf(upd, sizeof(upd), "Update check is off"); break;
            }
            if (us != coop::update::State::Available) Text(x + 20.0f, by + 4.0f, 0.6f, kFaint, upd);
            else if (Item(x, by, w, 52.0f, upd, "The game restarts by itself when it is installed.", "Install"))
                g_menuPending = [] {
                    CloseMenu();
                    coop::update::StartDownload();
                    TO1_LOG("[menu] downloading %s\n", coop::update::LatestName());
                    Flash("Downloading the update - the game restarts by itself when it is done");
                };
        }

        void DrawMenuSettings(float x, float y, float w)
        {
            using namespace ui;
            struct Row { const char* label; const char* desc; bool* value; const char* key; };
            static const Row rows[] = {
                { "Friendly fire",       "Your bullets hurt your friend (the host's setting counts).", &g_cfg.friendlyFire, "friendlyfire" },
                { "Friend's name tag",   "Show your friend's name above their character.",                     &g_cfg.nametags,     "nametags" },
                { "Join friend's cutscenes", "Go to your friend when they start a cutscene, so you see it too.", &g_cfg.cutscenePull, "cutscene_pull" },
                { "Share my log",        "Copy your tlou2-coop.log to your friend while connected.",           &g_cfg.shareLog,     "share_log" },
                { "Check for updates",   "Ask GitHub for a newer build when the game starts.",                 &g_cfg.updateCheck,  "update_check" },
                { "God mode (testing)",  "You take no damage. This session only.",                             &g_cfg.godMode,      nullptr },
            };
            const float rh = 54.0f;
            float ry = y;
            for (const Row& r : rows) {
                if (Item(x, ry, w, rh - 4.0f, r.label, r.desc, *r.value ? "On" : "Off")) {
                    *r.value = !*r.value;
                    if (r.key) SaveSetting(r.key, *r.value ? "1" : "0");
                    TO1_LOG("[menu] %s %s\n", r.label, *r.value ? "on" : "off");
                    AUDIO::PLAY_SOUND(SID("sfx-change"));
                }
                ry += rh;
            }
            // enemies: two choices; not while joined to someone (the copies would be stuck)
            const bool locked = net::session::IsRunning() && !net::session::IsHost();
            if (Item(x, ry, w, rh - 4.0f, "Enemies when you join", locked ? "Change it outside a friend's game." : "Copy host is unfinished.",
                    g_cfg.localEnemyAi ? "Own AI" : "Copy host", 0, !locked)) {
                g_cfg.localEnemyAi = !g_cfg.localEnemyAi;
                SaveSetting("enemies", g_cfg.localEnemyAi ? "local" : "host");
                AUDIO::PLAY_SOUND(SID("sfx-change"));
            }
        }

        void DrawMenuAbout(float x, float y, float w)
        {
            using namespace ui;
            (void)w;
            Text(x, y, 1.0f, kText, "TLOU2 Campaign Co-op");
            char v[96]; snprintf(v, sizeof(v), "Version %s  -  test build, expect bugs", coop::version::kName);
            Text(x, y + 34.0f, 0.62f, kSub, v);
            Text(x, y + 56.0f, 0.62f, kSub, "Built on Twelve Weeks by Kellie and contributors (GPL-3.0).");
            Text(x, y + 78.0f, 0.62f, kSub, "github.com/cheese123113/TLOU2-Coop");
            const char* keys[][2] = {
                { "Insert", "this menu" }, { "F7", "host" }, { "F8", "join a hosting friend" },
                { "F6", "leave" }, { "F4", "install an update" }, { "F3", "god mode (testing)" },
            };
            float ky = y + 126.0f;
            Rect(x, ky - 14.0f, w, 1.0f, kLine);
            for (const auto& k : keys) { Key(x, ky + 4.0f, k[0], k[1]); ky += 34.0f; }
        }

        // ---------------------------------------------------------------- cutscene hold (M3.105)
        // A chapter part often starts with a cutscene. The player who gets there first used to
        // watch it alone, and the other one -- loaded in by the where-sync 15-20 s later -- saw it
        // from the start, out of step. Now: a cutscene that starts while the partner is in
        // ANOTHER chapter part (or loading) is paused at its start (the game's own pause, pressed
        // through the "pause" command check like the co-op menu does) until the partner's game
        // reports the same cutscene playing in the same part (NEVT_COOP_PART), then both go on.
        // At most 45 s; never while the co-op menu is open; off with "Join friend's cutscenes".
        void SendPart(bool force)
        {
            static float s_next = 0.0f;
            static StringId64 s_node = 0;
            static uint64_t s_cin = 0;
            if (!net::session::IsRunning() || !net::session::IsConnected()) { s_node = 0; s_cin = 0; return; }
            TaskId id;
            const StringId64 node = (ENTITY::DOES_EXIST(SID("player")) && CurrentTask(id)) ? id.node : 0;
            const uint64_t cin = g_cutscenePlaying.load(std::memory_order_relaxed) ? CurrentCutsceneName() : 0;
            if (!force && g_clock < s_next && node == s_node && cin == s_cin) return;
            s_next = g_clock + 1.0f;
            s_node = node; s_cin = cin;
            CoopPartEvent e{ node, cin };
            net::session::SendEvent(NEVT_COOP_PART, e);
        }

        void TickCutsceneHold()
        {
            enum class Hold { None, Requesting, Holding, Releasing };
            static Hold      s_hold = Hold::None;
            static ULONGLONG s_at = 0;                     // real time: the game clock stops while paused
            static uint64_t  s_cin = 0;
            static int       s_presses = 0;
            static float     s_nextNote = 0.0f;
            static bool      s_wasPlaying = false;
            const bool playing = g_cutscenePlaying.load(std::memory_order_relaxed);
            const bool connected = net::session::IsRunning() && net::session::IsConnected();
            const bool paused = TIME::IS_GAME_PAUSED();
            const ULONGLONG ms = GetTickCount64() - s_at;
            const bool partnerFresh = g_partnerPart.known && g_clock - g_partnerPart.at < 5.0f;
            auto release = [&](const char* why) {
                TO1_LOG("[cutscene] hold: %s -> going on\n", why);
                s_hold = Hold::Releasing;
                s_at = GetTickCount64();
                s_presses = 0;
            };

            // a cutscene just started here
            if (playing && !s_wasPlaying && s_hold == Hold::None && connected && g_cfg.cutscenePull
                && !g_menuOpen.load() && g_menuPause == MenuPause::None && !paused) {
                TaskId id;
                const uint64_t cin = CurrentCutsceneName();
                const bool joining = !net::session::IsHost() && g_where.placedNode == 0;
                const float frame = std::bit_cast<float>(static_cast<uint32_t>(DC::Call<"cinematic-get-current-frame">()));
                if (cin && !joining && frame < 45.0f && CurrentTask(id) && partnerFresh
                    && g_partnerPart.node != id.node && g_partnerPart.cin != cin) {
                    s_hold = Hold::Requesting;
                    s_at = GetTickCount64();
                    s_cin = cin;
                    g_injectPauseOnce.store(true);
                    s_nextNote = 0.0f;
                    TO1_LOG("[cutscene] hold: %016llX started here (frame %.0f) while the friend is %s -> pausing it until theirs starts\n",
                        static_cast<unsigned long long>(cin), frame,
                        g_partnerPart.node ? "in another chapter part" : "loading");
                }
            }
            s_wasPlaying = playing;

            switch (s_hold) {
            case Hold::Requesting:
                if (paused) { s_hold = Hold::Holding; s_at = GetTickCount64(); TO1_LOG("[cutscene] hold: paused\n"); }
                else if (ms > 1500) { s_hold = Hold::None; g_injectPauseOnce.store(false); TO1_LOG("[cutscene] hold: the game did not pause (pause press not taken) -> plays on\n"); }
                break;
            case Hold::Holding:
                if (!paused) { s_hold = Hold::None; TO1_LOG("[cutscene] hold: the game was unpaused (by you) -> plays on\n"); break; }
                if (!connected) { release("the friend left"); break; }
                if (partnerFresh && g_partnerPart.cin == s_cin) { release("the same cutscene started on the friend's screen"); break; }
                if (ms > 45000) { release("45 s passed"); Flash("Your friend did not get here - the cutscene plays on"); break; }
                if (g_clock >= s_nextNote) { s_nextNote = g_clock + 4.0f; Flash("Waiting for your friend to reach this cutscene..."); }
                break;
            case Hold::Releasing:
                if (!paused) {
                    TO1_LOG("[cutscene] hold: resumed (%llu ms)\n", static_cast<unsigned long long>(ms));
                    s_hold = Hold::None;
                }
                else if ((s_presses == 0 && ms > 50) || (s_presses == 1 && ms > 1200)) {
                    g_injectPause.store(2);
                    ++s_presses;
                }
                else if (ms > 2500) {
                    TO1_LOG("[cutscene] hold: the game is still paused -- its pause menu is open, Esc resumes\n");
                    Flash("Press Esc to go on with the cutscene");
                    s_hold = Hold::None;
                }
                break;
            default: break;
            }
            g_cutHoldActive = s_hold != Hold::None;
        }

        void TickMenu(bool focused)
        {
            // M3.88: a second after closing, check the game menu we hid really came back
            if (g_menuShownCheck && g_clock >= g_menuShownCheckAt && !g_menuOpen.load()) {
                const StringId64 st = g_menuShownCheck;
                const bool shown = (DC::Call<"menu2-is-page-stack-shown?">(static_cast<uint64_t>(st)) & 0xFF) != 0;
                static int s_retries = 0;
                if (shown || ++s_retries > 3) {
                    TO1_LOG("[menu] game menu stack %016llX shown again: %s\n", static_cast<unsigned long long>(st), shown ? "yes" : "NO (gave up)");
                    g_menuShownCheck = 0;
                    s_retries = 0;
                }
                else {
                    DC::Call<"menu2-show-page-stack">(static_cast<uint64_t>(st));
                    g_menuShownCheckAt = g_clock + 1.0f;
                    TO1_LOG("[menu] game menu stack %016llX still hidden -> asked again\n", static_cast<unsigned long long>(st));
                }
            }
            // M3.91: the game's own pause (see hk_CmdActive). One frame of the injected press is
            // used up per tick; on those frames the game's commands are not switched off (the
            // pause press has to get through).
            if (g_injectPause.load() > 0) g_injectPause.fetch_sub(1);
            {
                const ULONGLONG ms = GetTickCount64() - g_menuPauseAt;
                const bool paused = TIME::IS_GAME_PAUSED();
                switch (g_menuPause) {
                case MenuPause::Requesting:
                    if (paused) { g_menuPause = MenuPause::Paused; TO1_LOG("[menu] game paused (its own pause, %llu ms)\n", static_cast<unsigned long long>(ms)); }
                    else if (ms > 1500) { g_menuPause = MenuPause::None; TO1_LOG("[menu] the game did not pause (pause press not taken)\n"); }
                    break;
                case MenuPause::Paused:
                    // the game unpaused while our menu is still open: pause it once more
                    if (g_menuOpen.load() && !paused) {
                        static int s_repauses = 0;
                        if (++s_repauses <= 3) {
                            TO1_LOG("[menu] the game unpaused while the menu is open -> pausing again (#%d)\n", s_repauses);
                            g_menuPause = MenuPause::Requesting;
                            g_menuPauseAt = GetTickCount64();
                            g_injectPauseOnce.store(true);
                        }
                        break;
                    }
                    // M3.93: its pause menu stays (hiding it un-paused the game, M3.92 log); our
                    // menu covers it and the game gets no mouse input meanwhile (MenuWndProc)
                    break;
                case MenuPause::Resuming: {
                    // its pause menu was asked to come back; press "pause" again to resume
                    static int s_presses = 0;
                    if (!paused) {
                        TO1_LOG("[menu] game resumed (%llu ms)\n", static_cast<unsigned long long>(ms));
                        g_menuPause = MenuPause::None;
                        s_presses = 0;
                    }
                    else if ((s_presses == 0 && ms > 150) || (s_presses == 1 && ms > 1200)) {
                        g_injectPause.store(2);
                        ++s_presses;
                    }
                    else if (ms > 2500) {
                        TO1_LOG("[menu] the game is still paused after closing the menu -- its pause menu is open, Esc resumes\n");
                        g_menuPause = MenuPause::None;
                        s_presses = 0;
                    }
                    break;
                }
                default: break;
                }
            }
            // nothing reaches the game while the menu is open (no camera, shooting, pause) --
            // also on the frame it closes, so the Esc that closes it does not pause the game
            if (g_menuOpen.load() && g_injectPause.load() == 0 && !g_injectPauseOnce.load())
                DC::Call<"joypad-disable-all-commands-except">(SID("debug-cheat"), 0ull, 0ull);
            // M3.101: Esc in game that did not pause the game (a joined player could not open the
            // pause menu). Esc pressed while the game ran and our menu was shut -> 0.6 s later,
            // still not paused: log the menu stacks; if the main (front-end) stack is still shown,
            // hide it and press "pause" once for the player. Another 0.6 s later: did it work.
            static int       s_escStep = 0;               // 0 idle, 1 waiting for the pause, 2 main hidden, 3 pause pressed
            static ULONGLONG s_escAt = 0;
            if (focused) {
                const bool ins = Pressed(VK_INSERT);
                const bool esc = Pressed(VK_ESCAPE);
                if (ins) { if (g_menuOpen.load()) CloseMenu(); else OpenMenu(); }
                else if (esc && g_menuOpen.load()) CloseMenu();
                else if (esc && s_escStep == 0 && g_menuPause == MenuPause::None && !TIME::IS_GAME_PAUSED()
                         && ENTITY::DOES_EXIST(SID("player"))) {
                    s_escStep = 1;
                    s_escAt = GetTickCount64();
                }
            }
            if (s_escStep && GetTickCount64() - s_escAt >= 600) {
                const bool paused = TIME::IS_GAME_PAUSED();
                if (paused || g_menuOpen.load()) {
                    if (s_escStep >= 2) TO1_LOG("[menu] Esc rescue: the game paused now\n");
                    s_escStep = 0;
                }
                else if (s_escStep == 1) {
                    const bool mainShown = (DC::Call<"menu2-is-page-stack-shown?">(static_cast<uint64_t>(MenuStack::main)) & 0xFF) != 0;
                    const bool igShown = (DC::Call<"menu2-is-page-stack-shown?">(static_cast<uint64_t>(MenuStack::ingame)) & 0xFF) != 0;
                    TO1_LOG("[menu] Esc did not pause the game: main menu stack shown %d (top %016llX), pause menu stack shown %d (top %016llX)%s\n",
                        mainShown ? 1 : 0, static_cast<unsigned long long>(MENU2::GET_TOP_PAGE_IN_STACK(MenuStack::main)),
                        igShown ? 1 : 0, static_cast<unsigned long long>(MENU2::GET_TOP_PAGE_IN_STACK(MenuStack::ingame)),
                        mainShown ? " -> hiding the main menu stack and pressing pause" : "");
                    if (mainShown) {
                        DC::Call<"menu2-hide-page-stack">(static_cast<uint64_t>(MenuStack::main), 1ull);
                        s_escStep = 2;                    // the press goes out 150 ms later (the hide may take a frame)
                        s_escAt = GetTickCount64() - 450;
                    }
                    else s_escStep = 0;
                }
                else if (s_escStep == 2) {
                    g_injectPauseOnce.store(true);
                    s_escStep = 3;
                    s_escAt = GetTickCount64();
                }
                else {
                    TO1_LOG("[menu] Esc rescue: the game still did not pause\n");
                    g_injectPauseOnce.store(false);
                    s_escStep = 0;
                }
            }
            // menu_selftest=1 (testing, M3.138): opened on the main menu, the pointer moved and clicked
            // by the script below, so the look can be checked without anyone's mouse
            static ULONGLONG s_mt = 0;
            if (g_cfg.menuTest && !s_mt && MENU2::GET_TOP_PAGE_IN_STACK(MenuStack::main) && g_clock > 14.0f) { s_mt = GetTickCount64(); OpenMenu(); }
            if (!g_menuOpen.load()) return;

            // M3.91: opened in game, on our own (not in a co-op session: the partner's game keeps
            // running and ours has to keep up) and not paused already -> pause the game itself.
            if (g_menuJustOpened) {
                g_menuJustOpened = false;
                const bool inGame = ENTITY::DOES_EXIST(SID("player"));
                const bool coopOn = net::session::IsRunning();
                if (inGame && !coopOn && !TIME::IS_GAME_PAUSED() && g_menuPause == MenuPause::None) {
                    g_menuPause = MenuPause::Requesting;
                    g_menuPauseAt = GetTickCount64();
                    g_injectPauseOnce.store(true);
                }
                else if (inGame && coopOn) TO1_LOG("[menu] in a co-op session: the game keeps running while the menu is open\n");
            }

            // the pointer: the Windows cursor in the game window, mapped to g_uiW x 720
            UpdateUiWidth();
            if (focused) {
                if (HWND wnd = GetForegroundWindow()) {
                    POINT p{}; RECT rc{};
                    RealCursorPos(&p); ScreenToClient(wnd, &p); GetClientRect(wnd, &rc);
                    if (rc.right > 0 && rc.bottom > 0) {
                        g_mx = std::clamp(p.x * g_uiW / rc.right, 0.0f, g_uiW - 1.0f);
                        g_my = std::clamp(p.y * 720.0f / rc.bottom, 0.0f, 719.0f);
                    }
                }
                const bool down = (GetAsyncKeyState(VK_LBUTTON) & 0x8000) != 0;
                g_mClick = down && !g_mDown;
                g_mDown = down;
            }
            else g_mClick = false;
            if (s_mt) {
                struct S { float at, x, y; bool click; const char* what; };       // x, y: in the text space, on a 16:9 screen
                static const S steps[] = {
                    { 0.0f, 700, 280, false, "session, over Host" }, { 5.0f, 150, 248, true, "Settings" },
                    { 6.0f, 700, 255, true, "name tag off" }, { 11.0f, 700, 255, true, "name tag on" },
                    { 12.0f, 150, 298, true, "About" }, { 17.0f, 150, 198, true, "Session" },
                    { 18.0f, 700, 345, true, "Join a friend" }, { 21.0f, 700, 195, true, "Back" }, { 22.0f, 700, 280, false, "looks like searching" }, { 27.0f, 700, 280, false, "end" },
                };
                static int s_i = -1;
                g_mClick = false;
                const float mt = (GetTickCount64() - s_mt) / 1000.0f;
                if (s_i + 1 < static_cast<int>(std::size(steps)) && mt >= steps[s_i + 1].at) {
                    ++s_i;
                    g_mClick = steps[s_i].click;
                    TO1_LOG("[menu] self-test: %s (screen %.0f wide)\n", steps[s_i].what, g_uiW);
                }
                if (s_i >= 0) { g_mx = steps[s_i].x; g_my = steps[s_i].y; }
            }

            using namespace ui;
            // M3.138: full screen like the game's own menus: dark towards the left, the pages as a
            // list down the left side, the open page next to it, the keys at the bottom.
            {
                static ULONGLONG s_last = 0;
                static float s_open = 0.0f;
                const ULONGLONG now = GetTickCount64();
                if (now - s_last > 250) s_open = 0.0f;             // just opened
                g_dt = (std::min)((now - s_last) / 1000.0f, 0.1f);
                s_last = now;
                s_open = (std::min)(s_open + g_dt / 0.18f, 1.0f);
                g_fade = s_open;
            }
            const bool overPause = TIME::IS_GAME_PAUSED();         // (the game's pause menu is under ours)
            Rect(0.0f, 0.0f, g_uiW, 720.0f, _rgba(0, 0, 0, overPause ? 226 : 120));
            for (int i = 0; i < 128; ++i)                          // (32 steps showed as stripes)
                Rect(g_uiW * i / 128.0f, 0.0f, g_uiW / 128.0f, 720.0f, _rgba(0, 0, 0, static_cast<uint32_t>(190.0f * (1.0f - i / 128.0f))));

            const float X = g_uiW * 0.075f, navW = 210.0f, cx = X + navW + 56.0f, cw = (std::min)(600.0f, g_uiW - cx - X), top = 176.0f;
            Text(X, 74.0f, 1.9f, kText, "CO-OP");
            Text(X + 2.0f, 74.0f + Size("CO-OP", 1.9f).y + 4.0f, 0.6f, kFaint, coop::version::kName);

            const char* tabs[3] = { "Session", "Settings", "About" };
            for (int i = 0; i < 3; ++i) {
                const float ty = top + i * 50.0f;
                const bool sel = i == g_menuTab, hov = Hover(X, ty, navW, 44.0f);
                const float e = Ease(X, ty, sel);
                if (hov && !sel) Rect(X, ty, navW, 44.0f, _rgba(255, 255, 255, 24));
                if (e > 0.01f) { Rect(X, ty, navW, 44.0f, Mix(kBar & 0x00FFFFFFu, kBar, e)); Rect(X, ty, 3.0f, 44.0f, Mix(kEdge & 0x00FFFFFFu, kEdge, e)); }
                const vec2 ts = Size(tabs[i], 0.86f);
                Text(X + 18.0f, ty + (44.0f - ts.y) * 0.5f, 0.86f, Mix(hov ? kText : kSub, kInk, e), tabs[i]);
                if (hov && g_mClick && !sel) { g_menuTab = i; g_menuJoinList = false; g_browsing = false; AUDIO::PLAY_SOUND(SID("sfx-change")); }
            }
            Rect(cx - 28.0f, top, 1.0f, 440.0f, kLine);
            if (g_menuTab == 0) {
                const bool was = g_searching;
                if (s_mt && GetTickCount64() - s_mt > 22000 && GetTickCount64() - s_mt < 27000) g_searching = true;   // (self-test: only how it looks)
                DrawMenuSession(cx, top, cw);
                g_searching = was;
            }
            else if (g_menuTab == 1) DrawMenuSettings(cx, top, cw);
            else DrawMenuAbout(cx, top, cw);

            Rect(X, 652.0f, g_uiW - X * 2.0f, 1.0f, kLine);
            {
                float kx = X;
                kx += Key(kx, 664.0f, "Click", "Select") + 28.0f;
                Key(kx, 664.0f, "Esc", "Close");
                if (g_menuTab == 1) {
                    const char* n = "Saved to tlou2-coop.ini";
                    Text(g_uiW - X - Size(n, 0.6f).x, 664.0f + (22.0f - Size(n, 0.6f).y) * 0.5f, 0.6f, kFaint, n);
                }
            }

            Pointer(g_mx, g_my);
            g_fade = 1.0f;                                         // (toasts and hints draw with the same helpers)

            if (g_menuPending) { auto f = std::move(g_menuPending); g_menuPending = nullptr; f(); }
        }
    }

    namespace { void TickPendingHurts(); void TickPlacedItems(); void TickPoseStream(); }   // below

    // Diagnostics (trap mines going off for players): what the game's trap-bomb data holds.
    // Logs each symbol's value address, its first 16 qwords, and 8 qwords behind the first one.
    static void DumpDcSymbol(const char* name)
    {
        const StringId64 sid = ToStringId64(name);
        const DcValue* v = DcManager::Lookup(sid);
        TO1_LOG("[trap-data] %s (%016llX) -> %p\n", name, static_cast<unsigned long long>(sid), static_cast<const void*>(v));
        if (!v) return;
        uint64_t q[16] = {};
        __try { for (int i = 0; i < 16; ++i) q[i] = v->val[i]; }
        __except (EXCEPTION_EXECUTE_HANDLER) { TO1_LOG("[trap-data]   unreadable\n"); return; }
        for (int i = 0; i < 16; i += 4)
            TO1_LOG("[trap-data]   +%02X: %016llX %016llX %016llX %016llX\n", i * 8,
                static_cast<unsigned long long>(q[i]), static_cast<unsigned long long>(q[i + 1]),
                static_cast<unsigned long long>(q[i + 2]), static_cast<unsigned long long>(q[i + 3]));
        uint64_t r[8] = {};
        bool ok = true;
        __try { for (int i = 0; i < 8; ++i) r[i] = reinterpret_cast<const uint64_t*>(q[0])[i]; }
        __except (EXCEPTION_EXECUTE_HANDLER) { ok = false; }
        if (ok)
            TO1_LOG("[trap-data]   *+00: %016llX %016llX %016llX %016llX %016llX %016llX %016llX %016llX\n",
                static_cast<unsigned long long>(r[0]), static_cast<unsigned long long>(r[1]), static_cast<unsigned long long>(r[2]),
                static_cast<unsigned long long>(r[3]), static_cast<unsigned long long>(r[4]), static_cast<unsigned long long>(r[5]),
                static_cast<unsigned long long>(r[6]), static_cast<unsigned long long>(r[7]));
    }

    void Tick()
    {
        static bool init = false;
        if (!init) {
            init = true;
            LoadConfig();
            InstallLevelMgrCapture();
            InstallSaveBlock();
            InstallRogueSeedHooks();
            net::hooks::InstallMeleeProbe();
            net::hooks::InstallThrowHook();
            coop::audio::InstallVoxHook();
            InstallMenuHooks();
            FixLeftMute();
            for (const char* n : { "*trap-bomb-explosion-factions*", "*trap-bomb-explosion*", "disable-trap-bomb-detonation",
                                   "enable-trap-bomb", "trap-bomb", "arrow-explosive-factions" })
                DumpDcSymbol(n);
            // M3.67 diagnostics: the joined player's leashed dogs keep their leash (the host's
            // handler let go, ours has its AI off), so the rope stretches across the map. Where the
            // game's leash functions live in the exe -- looked up only, nothing is called -- so
            // their arguments can be read offline before the mod ever calls one.
            for (const char* n : { "detach-leash", "force-unleash", "unleash", "releash", "force-leash",
                                   "request-leash-state", "leash-state", "leashed", "leash", "dog-leash",
                                   "spawn-leash", "spawn-attached-leash", "set-npc-leash-killed-when-not-attached",
                                   "restrict-dog-unleash", "restrict-dog-unleash?", "swap-leash-holster-attach",
                                   "swap-leash-pet-attach", "leash-obj", "leash-name", "dog-on-leash",
                                   "ai-enemy-combat-dog-unleash", "allow-with-leash" }) {
                const uintptr_t f = ScriptFunctionSlot(ToStringId64(n));
                if (!f) TO1_LOG("[leash] %s: no such symbol\n", n);
                else if (InExeCode(f)) TO1_LOG("[leash] native %s  exe+%llX\n", n, static_cast<unsigned long long>(f - g_base));
                else TO1_LOG("[leash] symbol %s  (%016llX, not a native)\n", n, static_cast<unsigned long long>(f));
            }
            coop::update::CleanupOld();
            if (g_cfg.updateCheck) coop::update::StartCheck();
            TO1_LOG("[coop] %s ready. F7 host, F8 join, F6 leave, F9 discovery probe%s\n", coop::version::kName,
                g_cfg.updateCheck ? ", checking GitHub for updates" : "");
        }

        const float dt = TIME::GET_DELTA_TIME();
        // Co-op timers (where-I-am broadcasts, joining, status) run on real time when the game's
        // own clock stands still -- pause menu, tabbed out -- so a partner can join a paused host.
        {
            static LARGE_INTEGER s_freq{}, s_last{};
            LARGE_INTEGER now; QueryPerformanceCounter(&now);
            if (!s_freq.QuadPart) { QueryPerformanceFrequency(&s_freq); s_last = now; }
            const float realDt = static_cast<float>(static_cast<double>(now.QuadPart - s_last.QuadPart) / static_cast<double>(s_freq.QuadPart));
            s_last = now;
            if (dt > 0.0f && dt < 1.0f) g_clock += dt;
            else if (realDt > 0.0f && realDt < 1.0f) g_clock += realDt;
        }

        if (GameFocused()) {
            if (Pressed(VK_F7)) {
                if (net::session::IsRunning() && net::session::IsHost())
                    Flash("Already hosting - your Steam friend presses F8 to join (F6 stops)");
                else
                    StartSession(Want::Host);
            }
            if (Pressed(VK_F8)) {
                if (g_nrJoin.offer && net::session::IsRunning() && !net::session::IsHost()) { g_nrJoin.want = true; TO1_LOG("[nr] join: F8 -> the host's run\n"); }   // M3.135
                else StartSession(Want::Join);
            }
            if (Pressed(VK_F2)) SetAiIgnore(!g_aiIgnore);   // testing: enemies ignore you
            if (Pressed(VK_F6)) {
                // Shift+F6 (solo test): the nearest enemy takes a "partner melee hit" from the F10
                // test Ellie, through the path a real partner's melee hit takes.
                if ((GetAsyncKeyState(VK_SHIFT) & 0x8000) && ENTITY::DOES_EXIST(SID("player"))) {
                    if (g_mirrorSrc) StopMirror("Shift+F6");
                    else StartMirror();
                }
                else StopSession();
            }
            if (Pressed(VK_F9) && ENTITY::DOES_EXIST(SID("player"))) {
                if (GetAsyncKeyState(VK_SHIFT) & 0x8000) {
                    // Shift+F9: reload the current task through task-play-debug! -- the exact
                    // call a joining partner makes -- so the load path can be checked solo.
                    TaskId id;
                    if (CurrentTask(id)) {
                        TO1_LOG("[coop] Shift+F9: task-play-debug! %016llX %016llX\n",
                            static_cast<unsigned long long>(id.node), static_cast<unsigned long long>(id.task));
                        Flash("Shift+F9: reloading the current task (join test)");
                        DEBUG::PLAY_TASK(id.node, id.task, 0);
                    }
                    else Flash("Shift+F9: no current task found");
                }
                else ProbeAroundPlayer();
            }
            // Pressed() consumes the key edge: read F11 once, then branch on Shift (calling it twice
            // made the plain-F11 branch never fire).
            const bool f11 = Pressed(VK_F11);
            if (f11 && (GetAsyncKeyState(VK_SHIFT) & 0x8000)) {
                // Shift+F11 (No Return test, works alone): from the hideout, start the next encounter
                // the way a joined player follows the host (the board's own pick event, M3.134).
                TaskId cur;
                if (CurrentWorld() != SID("world-rogue") || !CurrentTask(cur) || cur.node != SID("t2r-hub-proto") || !NrReady())
                    Flash("Shift+F11: only in the No Return hideout");
                else if (DC::Call<"get-script-state">(kNrEnc) != SID("respite")) Flash("Shift+F11: the hideout is not ready yet");
                else {
                    const uint32_t done = static_cast<uint32_t>(NrStat(SID("completed-encounters")));
                    int index = 0;
                    while (index < 31 && ((done >> index) & 1u)) ++index;
                    const bool ok = NrEncounterAt(NrManagerRun(), index) != 0;
                    TO1_LOG("[nr] Shift+F11: encounter %d of our run -> %s\n", index, ok ? "player-next-task" : "there is none");
                    if (ok) DC::Call<"broadcast-event">(SID("player-next-task"), MEMORY::NEW_BOXED_VALUE(BoxedValueType::kI32, static_cast<uint64_t>(index)));
                    Flash(ok ? "Shift+F11: starting the next encounter (test)" : "Shift+F11: no encounter left");
                }
            }
            else if (f11) {
                // F11 (testing): compare -- copies get the OLD clip word (the sender's skeleton id)
                // instead of the engine's real one (M3.39 sends the real one).
                g_animClipD1Zero = g_animClipD1Zero ? 0 : 1;
                TO1_LOG("[coop] F11: old clip word (before M3.39) %s\n", g_animClipD1Zero ? "ON" : "OFF");
                Flash(g_animClipD1Zero ? "F11: OLD animation playback (compare)" : "F11: normal animation playback");
            }
            // Each key is read ONCE: Pressed() reports an edge a single time, so a second Pressed()
            // of the same key in an else-branch never fires (this broke F4 updating in M3.53-M3.55
            // and F3 god mode in M3.44-M3.55).
            const bool f4 = Pressed(VK_F4), f3 = Pressed(VK_F3);
            const bool shiftDown = (GetAsyncKeyState(VK_SHIFT) & 0x8000) != 0;
            if (f4 && shiftDown && ENTITY::DOES_EXIST(SID("player"))) {
                // Shift+F4 (testing): the aim functions on the nearest HUMAN enemy, switched to script
                // control first -- the state the partner's enemy copies are in (their AI is off).
                const Transform me = LOCATOR::GET_TRANSFORM(SID("player"));
                StringId64 best = 0; float bestD = 1.0e9f;
                for (StringId64 npc : FEDRA::GET_ALL_ENEMIES()) {
                    if (!npc || !ENTITY::DOES_EXIST(npc)) continue;
                    const char* nm = NdGameSdk::Sidbase::g_bSidbaseAvailable ? NdGameSdk::Sidbase::StringIdToStringInternal(npc) : nullptr;
                    if (nm && std::strstr(nm, "dog")) continue;               // dogs do not aim
                    const Transform t = LOCATOR::GET_TRANSFORM(npc);
                    const float dx = t.Position.x - me.Position.x, dz = t.Position.z - me.Position.z;
                    const float d = dx * dx + dz * dz;
                    if (d < bestD) { bestD = d; best = npc; }
                }
                if (best) {
                    static StringId64 s_taken = 0;
                    if (s_taken != best) {
                        s_taken = best;
                        DC::Call<"npc-set-script-mode">(best, 0x2, 0x1);           // as coop::enemies::TakeOver
                        TO1_LOG("[aimtest] nearest human enemy %016llX at %.1f m -> script control\n", static_cast<unsigned long long>(best), std::sqrt(bestD));
                    }
                    const uint64_t r1 = DC::Call<"npc-aim-at-object">(best, SID("player"));
                    const uint64_t r2 = DC::Call<"npc-look-aim-at-object">(best, SID("player"));
                    TO1_LOG("[aimtest]   npc-aim-at-object -> %llX, npc-look-aim-at-object -> %llX (no crash)\n",
                        static_cast<unsigned long long>(r1), static_cast<unsigned long long>(r2));
                    Flash("Shift+F4: aim test on the nearest human enemy (see log)");
                }
                else Flash("Shift+F4: no human enemy found");
            }
            else if (f4 && !shiftDown && !(GetAsyncKeyState(VK_MENU) & 0x8000)
                && coop::update::GetState() == coop::update::State::Available) {
                coop::update::StartDownload();
                TO1_LOG("[coop] F4: downloading %s\n", coop::update::LatestName());
                Flash("F4: downloading the update...");
            }
            if (f3 && shiftDown) {
                // Shift+F3 (testing): 3 trap mines ("trap-bomb"), to test mine sync without finding any.
                DC::Call<"give-player-weapon">(SID("trap-bomb"), 3ull, 0ull, 1ull);
                DC::Call<"set-total-ammo">(SID("trap-bomb"), 3ull);
                TO1_LOG("[coop] Shift+F3: gave 3 trap mines\n");
                Flash("Shift+F3: 3 trap mines");
            }
            else if (f3) {
                // F3 (testing): god mode on / off -- the local player takes no damage.
                g_cfg.godMode = !g_cfg.godMode;
                TO1_LOG("[coop] F3: god mode %s\n", g_cfg.godMode ? "ON" : "OFF");
                Flash(g_cfg.godMode ? "F3: god mode ON" : "F3: god mode OFF");
            }
            if (Pressed(VK_F10)) {
                if (GetAsyncKeyState(VK_SHIFT) & 0x8000) {
                    // Shift+F10: force the guest save block on / off, to test it without a partner.
                    g_testBlockSaves = !g_testBlockSaves;
                    TO1_LOG("[coop] Shift+F10: test save block %s\n", g_testBlockSaves ? "ON" : "OFF");
                    Flash(g_testBlockSaves ? "Shift+F10: saving OFF (test) - try a save now" : "Shift+F10: saving back ON");
                }
                else if (ENTITY::DOES_EXIST(SID("player"))) ToggleTestPuppet();
            }
        }

        AutoProbe();
        LogWhereWeAre();
        TickAiIgnore();
        TickMirror();
        TickSelfMirror();
        TickHiddenCopies();
        TickCloseMenuAfterLoad();
        TickBootTask();
        TickMoveSweep();
        LobbyTick();
        coop::world::Tick(TIME::GET_DELTA_TIME());
        TickShaders();          // M3.140
        TickWhereHost();
        TickNrSelfTest();
        TickWhereClient();
        TickGuestLife();
        TickJoinStealth();
        TickCutsceneCollision();
        TickIgcLog();
        SendPart(false);        // M3.105: our chapter part + cutscene -> the partner
        TickCutsceneHold();     // M3.105: a cutscene waits at its start for the partner
        TickShaderHold();       // M3.140: the game waits while the partner builds shaders
        TickGodMode();
        TickPendingHurts();
        TickPlacedItems();
        TickPoseStream();
        coop::audio::Tick();
        TickPartnerAnimDiag();
        // the update is in place: restart the game 3 s later (time to read the status line)
        {
            static float s_doneAt = -1.0f;
            static bool  s_restartFailed = false;
            if (coop::update::GetState() == coop::update::State::Done && !s_restartFailed) {
                if (s_doneAt < 0.0f) s_doneAt = g_clock;
                else if (g_clock - s_doneAt >= 3.0f && !coop::update::RestartGame()) {
                    s_restartFailed = true;
                    Flash("Update installed - restart the game yourself");
                }
            }
        }
        coop::logshare::Tick(g_clock);

        // Guest save block: on while joined to someone else's game (or forced for testing).
        // M3.124 (user: "fix this" -- the joined player's No Return run was not saved): in No
        // Return the joined player plays its OWN run (with the host's seed), and those saves go to
        // the No Return run, never to the campaign -- so saving stays on there. The world is
        // remembered across loading screens (no task for a moment) so a save written during the
        // load into / out of an encounter is not blocked by a blink of "not No Return".
        const bool guest = net::session::IsRunning() && !net::session::IsHost();
        static StringId64 s_saveWorld = 0;
        static float s_saveWorldAt = -100.0f;
        if (g_clock - s_saveWorldAt > 1.0f) {
            s_saveWorldAt = g_clock;
            if (ENTITY::DOES_EXIST(SID("player")))
                if (const StringId64 w = CurrentWorld()) s_saveWorld = w;
            // M3.134 (M3.132 test: the saves of the new run itself, written on the menu before it
            // loads, were blocked): on the main menu there is no campaign game loaded to protect.
            TaskId menu;
            if (CurrentTask(menu) && menu.node == SID("main-menu")) s_saveWorld = 0;
        }
        // (the host must be in No Return too: a guest loading the host's campaign chapter never saves)
        const bool ownNoReturnRun = guest && (s_saveWorld == SID("world-rogue") || !s_saveWorld)
            && g_where.have && (g_where.w.flags & kCoopWhereNoReturn) != 0;
        const bool block = (guest && !ownNoReturnRun) || g_testBlockSaves;
        if (block != g_blockSaves.load(std::memory_order_relaxed)) {
            g_blockSaves.store(block, std::memory_order_relaxed);
            TO1_LOG("[coop] saving %s\n", !block ? (ownNoReturnRun ? "ON (our own No Return run)" : "back ON")
                : guest ? "OFF (guest in the host's game)" : "OFF (test session)");
        }
        static int s_shownBlocked = 0;
        const int blocked = g_savesBlocked.load(std::memory_order_relaxed);
        if (blocked != s_shownBlocked) {
            s_shownBlocked = blocked;
            Flash("Save skipped - you are in the host's game, your own save is safe");
        }

        // F8's Steam search runs before any session exists -- that is not "the session ended".
        if (multiplayer && !net::session::IsRunning() && g_hooksOn && !g_searching) {
            // the session ended on its own (timeout / host left): drop back to plain campaign
            TO1_LOG("[coop] session ended\n");
            StopSession();
        }

        DrawOverlay();
        DrawToast();
        DrawStartHint();
        TickMenu(GameFocused());
    }

    void OnCutscene(uint8_t senderSlot, const uint8_t* data, uint8_t size)
    {
        (void)senderSlot;
        if (size < sizeof(CoopCutsceneEvent)) return;
        memcpy(&g_cutPull.e, data, sizeof(CoopCutsceneEvent));
        g_cutPull.recvAt = g_clock;
        g_cutPull.pending = true;                          // handled on the next tick (TickCutscenePull)
    }

    void OnCutSkip(uint8_t senderSlot, const uint8_t* data, uint8_t size)
    {
        (void)senderSlot;
        if (size < sizeof(NetSid64)) return;
        NetSid64 cin;
        memcpy(&cin, data, sizeof(cin));
        g_skipIn.cin = static_cast<uint64_t>(cin);
        g_skipIn.at = g_clock;                             // applied in TickCutscenePull while that cutscene plays here
        g_skipIn.waitLogged = false;
        TO1_LOG("[cutscene] the friend skipped %016llX\n", static_cast<unsigned long long>(g_skipIn.cin));
    }

    void OnRide(uint8_t senderSlot, const uint8_t* data, uint8_t size)
    {
        if (size < sizeof(CoopRideEvent) || senderSlot >= kMaxNetPlayers) return;
        RideIn& r = g_rideIn[senderSlot];
        CoopRideEvent e;
        memcpy(&e, data, sizeof(e));
        if (r.have && g_clock - r.at > 0.02f && g_clock - r.at < 1.0f)
            for (int i = 0; i < 2; ++i) r.vel[i] = (e.arc[i] - r.e.arc[i]) / (g_clock - r.at);
        else { r.vel[0] = r.vel[1] = 0.0f; }
        r.e = e; r.prevAt = r.at; r.at = g_clock; r.have = true; r.fresh = true;
    }

    bool RidePlacement(int slot, StringId64 npc, Vector3& pos, Quaternion& rot)
    {
        if (slot < 0 || slot >= kMaxNetPlayers || !npc) return false;
        const RideIn& r = g_rideIn[slot];
        if (!r.have || g_clock - r.at > 0.5f || !(r.e.flags & 1) || !r.e.parent || !ENTITY::DOES_EXIST(r.e.parent)) return false;
        const Transform t = LOCATOR::GET_TRANSFORM(r.e.parent);
        if (!std::isfinite(t.Position.x) || !std::isfinite(t.Rotation.w)) return false;
        const Vector3 lp{ r.e.lpos[0], r.e.lpos[1], r.e.lpos[2] };
        const Quaternion lq{ r.e.lrot[0], r.e.lrot[1], r.e.lrot[2], r.e.lrot[3] };
        pos = t.Position + t.Rotation.rotate(lp);
        rot = t.Rotation * lq;
        if (!g_rideColliderOff[slot] || g_rideCopy[slot] != npc) {
            DC::Call<"npc-disable-character-collider">(npc);
            g_rideColliderOff[slot] = true; g_rideCopy[slot] = npc;
            const float seat = g_myParent == r.e.parent ? (lp - g_myLpos).distance(Vector3{}) : -1.0f;
            TO1_LOG("[ride] slot %d rides on %016llX \"%s\" -> its copy sits in ours at %.2f %.2f %.2f (collision off)%s\n", slot,
                static_cast<unsigned long long>(r.e.parent), SidName(r.e.parent) ? SidName(r.e.parent) : "?", lp.x, lp.y, lp.z,
                seat >= 0.0f && seat < 0.5f ? " -- the same seat as our player" : "");
        }
        return true;
    }

    void OnObjMove(uint8_t senderSlot, const uint8_t* data, uint8_t size)
    {
        (void)senderSlot;
        if (size < sizeof(CoopObjMoveEvent)) return;
        CoopObjMoveEvent e;
        memcpy(&e, data, sizeof(e));
        ObjMoveIn* slot = nullptr;                         // the newest position per object wins
        for (ObjMoveIn& in : g_objIn) if (in.pending && in.e.obj == e.obj) { slot = &in; break; }
        if (!slot) for (ObjMoveIn& in : g_objIn) if (!in.pending) { slot = &in; break; }
        if (!slot) slot = &g_objIn[0];
        if (!slot->pending) slot->at = g_clock;            // M3.118: when it first waited (the interactable list may not be current)
        slot->e = e;
        slot->pending = true;                              // applied on the next tick (TickObjSync)
    }

    void OnInteract(uint8_t senderSlot, const uint8_t* data, uint8_t size)
    {
        (void)senderSlot;
        if (size < sizeof(CoopInteractEvent)) return;
        memcpy(&g_intPull.e, data, sizeof(CoopInteractEvent));
        g_intPull.recvAt = g_clock;
        g_intPull.pending = true;                          // handled on the next tick (TickInteractPull)
    }

    void OnPart(uint8_t senderSlot, const uint8_t* data, uint8_t size)
    {
        (void)senderSlot;
        if (size < sizeof(CoopPartEvent)) return;
        CoopPartEvent e;
        memcpy(&e, data, sizeof(e));
        if (g_partnerPart.known && (e.cin != g_partnerPart.cin) && e.cin)
            TO1_LOG("[cutscene] the friend's screen: cutscene %016llX playing (part %016llX)\n",
                static_cast<unsigned long long>(e.cin), static_cast<unsigned long long>(e.node));
        g_partnerPart.known = true;
        g_partnerPart.at = g_clock;
        g_partnerPart.node = static_cast<StringId64>(e.node);
        g_partnerPart.cin = e.cin;
    }

    void OnWhere(uint8_t senderSlot, const uint8_t* data, uint8_t size)
    {
        if (senderSlot != 0 || net::session::IsHost() || size < sizeof(CoopWhereEvent)) return;   // host is slot 0
        CoopWhereEvent e;
        memcpy(&e, data, sizeof(e));
        if (!e.node || !e.task) return;
        const bool noReturn = (e.flags & kCoopWhereNoReturn) != 0;   // M3.123: no task loads, no difficulty change
        if (noReturn != ((g_where.w.flags & kCoopWhereNoReturn) != 0) || !g_where.have)
            TO1_LOG("[nr] the host %s No Return\n", noReturn ? "plays" : "does not play");
        if (!g_where.have || e.node != g_where.w.node) {
            g_where.loadIssued = false;                    // a new chapter part: load it once more
            g_where.placed = false;
        }
        if (!g_where.have && !noReturn) {
            // Joining: always load the host's checkpoint, even when we already stand in the same
            // map / encounter -- our world (enemies, doors, pickups, scripts) has to start from the
            // host's checkpoint, not from wherever our own game was. (In another part a full load
            // follows anyway.)
            g_where.forceReload = true;
            g_where.joinReload = true;
        }
        if (g_where.lifeKnown && e.life != g_where.life) {
            if (!noReturn) g_where.forceReload = true;     // the host died / reloaded a checkpoint
            TO1_LOG("[coop] host life %u -> %u (died or reloaded)\n", g_where.life, e.life);
        }
        g_where.life = e.life;
        g_where.lifeKnown = true;

        // Difficulty sync: play on the host's difficulty; our own is put back when we leave
        // (StopSession). Our saves are blocked while joined, so it cannot overwrite our setting.
        if (!noReturn && e.difficulty != 0xFF && ENTITY::DOES_EXIST(SID("player"))) {
            const uint64_t mine = DC::Call<"get-difficulty">();
            if (mine != e.difficulty && mine <= 0xFE) {
                if (g_guestOwnDifficulty < 0) g_guestOwnDifficulty = static_cast<int>(mine);
                DC::Call<"set-difficulty">(static_cast<uint64_t>(e.difficulty));
                TO1_LOG("[coop] difficulty %llu -> host's %u\n", static_cast<unsigned long long>(mine), e.difficulty);
                Flash("Difficulty set to the host's");
            }
        }
        const bool ff = (e.flags & kCoopWhereFriendlyFire) != 0;
        if (ff != g_hostFriendlyFire.exchange(ff, std::memory_order_relaxed))
            TO1_LOG("[coop] host's friendly fire: %s\n", ff ? "on" : "off");
        g_where.w = e;                                     // the newest host position is used for placing
        g_where.have = true;
    }

    bool IsPlacedWithHost() { return g_where.placed; }

    bool NoReturnCoop()
    {
        return !net::session::IsHost() && net::session::IsRunning() && g_where.have && (g_where.w.flags & kCoopWhereNoReturn) != 0;
    }

    void OnShaders(uint8_t senderSlot, const uint8_t* data, uint8_t size)
    {
        (void)senderSlot;
        if (size < sizeof(CoopShadersEvent)) return;
        CoopShadersEvent e;
        memcpy(&e, data, sizeof(e));
        g_shFriend.Set(e.pending, e.total, e.inGame != 0);
    }

    void OnNrRun(uint8_t senderSlot, const uint8_t* data, uint8_t size)
    {
        if (senderSlot != 0 || net::session::IsHost() || size < sizeof(CoopNrRunEvent)) return;   // host is slot 0
        CoopNrRunEvent e;
        memcpy(&e, data, sizeof(e));
        if (e.seed != g_nrHostSeed.load(std::memory_order_relaxed) || e.character != g_nrHost.e.character)
            TO1_LOG("[nr] the host's run: seed %08X, character %u (look %016llX \"%s\") -> our next new run gets this seed\n", e.seed, e.character,
                static_cast<unsigned long long>(e.look), SidName(e.look) ? SidName(e.look) : "?");
        if ((e.flags & kNrPicked) && !(g_nrHost.have && (g_nrHost.e.flags & kNrPicked)))
            TO1_LOG("[nr] the host picked encounter %u (finished %u): task %016llX / %016llX, layout %llu, faction %llu\n", e.index, e.depth,
                static_cast<unsigned long long>(e.field[0]), static_cast<unsigned long long>(e.field[1]),
                static_cast<unsigned long long>(e.field[5]), static_cast<unsigned long long>(e.field[6]));
        g_nrHostSeed.store(e.seed, std::memory_order_relaxed);
        g_nrHost.e = e; g_nrHost.have = true; g_nrHost.at = g_clock;
    }

    bool SceneWithin(float secs) { return g_sceneNow || g_clock - g_lastSceneEndAt < secs; }

    bool ShareLog() { return g_cfg.shareLog; }

    bool EnemyAnimOn() { return g_cfg.enemyAnim; }

    bool LocalEnemyAi() { return g_cfg.localEnemyAi && !net::session::IsHost(); }

    bool FriendlyFire()
    {
        return net::session::IsHost() ? g_cfg.friendlyFire : g_hostFriendlyFire.load(std::memory_order_relaxed);
    }

    // Pickups = spawners of the same process type as any spawner named "item-pickup-*",
    // "coll-*" or "collectible-*". Reading every spawner's name is the slow part, so each
    // level's (name sid, type) list is kept until that level unloads: a rebuild only reads the
    // levels that streamed in since the last one (Seattle's open world streams often).
    void PickupSpawnerSids(std::vector<StringId64>& out)
    {
        struct LevelCache { uintptr_t arr = 0; int32_t n = 0; std::vector<std::pair<StringId64, StringId64>> sps; };
        static std::unordered_map<uintptr_t, LevelCache> s_levels;   // level -> its spawners
        static std::vector<StringId64> s_pickupTypes;                // grows; process types are fixed

        std::vector<uintptr_t> levels;
        LoadedLevels(levels);
        std::unordered_map<uintptr_t, LevelCache> keep;
        size_t read = 0;
        for (uintptr_t lvl : levels) {
            // The same level is the same pointer with the same spawner array; a freed level's
            // memory reused by another one shows a different array or count.
            uintptr_t arr = 0; int32_t n = 0;
            if (const uintptr_t sd = ReadPtr(lvl + kLvlSpawnData)) { arr = ReadPtr(sd + kSdArray); SafeRead(sd + kSdCount, &n, 4); }
            auto it = s_levels.find(lvl);
            if (it != s_levels.end() && it->second.arr == arr && it->second.n == n) { keep[lvl] = std::move(it->second); continue; }
            LevelCache c; c.arr = arr; c.n = n;
            std::vector<uintptr_t> sps;
            LevelSpawners(lvl, sps);
            for (uintptr_t sp : sps) {
                const StringId64 sid = SpawnerSid(sp), type = SpawnerProcessType(sp);
                if (!sid || !type) continue;
                c.sps.emplace_back(sid, type);
                if (std::find(s_pickupTypes.begin(), s_pickupTypes.end(), type) != s_pickupTypes.end()) continue;
                const std::string name = SpawnerName(sp);
                ++read;
                if (name.rfind("item-pickup-", 0) == 0 || name.rfind("coll-", 0) == 0 || name.rfind("collectible-", 0) == 0)
                    s_pickupTypes.push_back(type);
            }
            keep[lvl] = std::move(c);
        }
        s_levels = std::move(keep);
        for (const auto& [lvl, c] : s_levels)
            for (const auto& [sid, type] : c.sps)
                if (std::find(s_pickupTypes.begin(), s_pickupTypes.end(), type) != s_pickupTypes.end()) out.push_back(sid);
        if (read) TO1_LOG("[coop] pickup scan: read %zu new spawner names, %zu pickup types known\n", read, s_pickupTypes.size());
    }

    uint32_t LoadedLevelCount()
    {
        std::vector<uintptr_t> levels;
        LoadedLevels(levels);
        return static_cast<uint32_t>(levels.size());
    }

    namespace {
        std::atomic<uintptr_t> g_guestHealthComp{ 0 };
        std::atomic<bool>      g_guestDowned{ false };
    }

    uintptr_t GuestHealthComponent() { return g_guestHealthComp.load(std::memory_order_relaxed); }

    namespace { std::atomic<uintptr_t> g_godHealthComp{ 0 }; }
    uintptr_t GodModeHealthComponent() { return g_godHealthComp.load(std::memory_order_relaxed); }

    // Main thread, every frame: while god mode is on, publish the player's health component for
    // the damage hook (which then zeroes every hit on it) and make sure that hook is installed.
    void TickGodMode()
    {
        uintptr_t comp = 0;
        if (g_cfg.godMode) {
            static bool s_hooked = false;
            if (!s_hooked) { net::hooks::InstallHealthHook(); s_hooked = true; }
            const uintptr_t proc = static_cast<uintptr_t>(DcManager::LookupObject(SID("player")));
            comp = proc ? ReadPtr(proc + 0x610) : 0;
        }
        g_godHealthComp.store(comp, std::memory_order_relaxed);
    }

    // Main thread, once a second in a session: how the partner copy's animation replay went --
    // logged only when something was wrong (a clip the copy could not find -> that part of the
    // body falls to the bind / A-pose; a failed replay). Names the missing clips.
    void TickPartnerAnimDiag()
    {
        static float s_next = 0.0f;
        static int   s_lines = 0;
        if (!(net::session::IsRunning() || g_testPuppet) || g_clock < s_next || s_lines >= 600) return;
        // During a melee reaction / finisher stream everything is logged, 4 times a second, so the
        // partner copy's A-pose during executions shows up whatever its cause.
        const bool focus = net::session::IsRunning() && coop::enemies::MeleeStreamActive();
        s_next = g_clock + (focus ? 0.25f : 1.0f);
        // SENDER side: lists with no animation clip at all (their pose comes from a step we do not
        // ship -> blank / A-pose on the partner's copy), and the dropped plugin steps by name.
        // Logged when such lists appear, during a stream, or when a never-seen step shows up.
        for (int chan = 0; chan < 2; ++chan) {
            static uint64_t s_seen[2][16] = {};
            long lists = 0, noClip = 0, empties = 0;
            uint64_t sids[8] = {}; long counts[8] = {};
            NetTakeTxListStats(chan, &lists, &noClip, &empties, sids, counts);
            bool fresh = false;
            for (int k = 0; k < 8; ++k) {
                if (!sids[k] || !counts[k]) continue;
                bool known = false;
                for (uint64_t v : s_seen[chan]) if (v == sids[k]) known = true;
                if (!known) {
                    fresh = true;
                    for (uint64_t& v : s_seen[chan]) if (!v) { v = sids[k]; break; }
                }
            }
            long d1n = 0, d1last = 0;
            NetTakeTxClipD1(chan, &d1n, &d1last);
            static int s_d1Lines = 0;
            const bool d1Show = d1n > 0 && s_d1Lines < 30;
            if (!(noClip > 0 || fresh || (focus && lists > 0) || d1Show)) continue;
            if (d1Show) ++s_d1Lines;
            ++s_lines;
            char drops[512] = "";
            size_t at = 0;
            for (int k = 0; k < 8 && at < sizeof(drops) - 64; ++k) {
                if (!sids[k] || !counts[k]) continue;
                const char* nm = NdGameSdk::Sidbase::g_bSidbaseAvailable ? NdGameSdk::Sidbase::StringIdToStringInternal(static_cast<StringId64>(sids[k])) : nullptr;
                at += snprintf(drops + at, sizeof(drops) - at, " %s x%ld", (nm && nm[0]) ? nm : "?", counts[k]);
                if (!(nm && nm[0])) at += snprintf(drops + at, sizeof(drops) - at, "(%016llX)", static_cast<unsigned long long>(sids[k]));
            }
            TO1_LOG("[capture] %s lists %ld, WITH NO CLIP %ld, blank producers %ld, clips with their spare word set %ld (last %08lX) | steps not sent:%s\n",
                chan ? "enemy" : "you", lists, noClip, empties, d1n, d1last, at ? drops : " none");
        }

        // SENDER side: what our own capture could not carry (each one = a bind pose / A-pose in
        // that slot on the partner's copy of us), and frames dropped whole.
        for (int chan = 0; chan < 2; ++chan) {
            long fr = 0, jp = 0, raw = 0, un = 0, dr = 0, op = -1;
            NetTakeTxSubstStats(chan, &fr, &jp, &raw, &un, &dr, &op);
            if (jp == 0 && raw == 0 && un == 0 && dr == 0 && !(focus && chan == 0)) continue;
            ++s_lines;
            TO1_LOG("[capture] %s last %s: %ld frames | sent as bind pose: joint-pose %ld, raw-pointer %ld, unnamed clip %ld | frames dropped %ld%s\n",
                chan ? "enemy" : "you", focus ? "0.25 s" : "1 s", fr, jp, raw, un, dr, (dr > 0 && op >= 0) ? " (unknown command seen)" : "");
            if (dr > 0 && op >= 0) TO1_LOG("[capture]   unknown command 0x%02lX\n", op);
        }
        // RECEIVER side, the enemy replaying the partner's melee reaction / finisher (slot 3)
        if (focus) {
            constexpr int kEnemySlot = kMaxNetPlayers - 1;
            long ok = 0, fail = 0, torn = 0, hold = 0, native = 0;
            NetTakeReplayStats(kEnemySlot, &ok, &fail, &torn, &hold, &native);
            long cOk = 0, cMiss = 0, fEmpty = 0;
            uint64_t ids[8] = {};
            NetTakeClipStats(kEnemySlot, &cOk, &cMiss, &fEmpty, ids);
            if (ok || fail || native || cMiss) {
                ++s_lines;
                TO1_LOG("[enemy-anim]   replay last 0.25 s: replayed %ld, refused %ld (own animation instead %ld) | clips found %ld, MISSING %ld\n",
                    ok, fail, native, cOk, cMiss);
                if (cMiss > 0)
                    TO1_LOG("[enemy-anim]   missing clip ids: %016llX %016llX %016llX %016llX\n",
                        static_cast<unsigned long long>(ids[0]), static_cast<unsigned long long>(ids[1]),
                        static_cast<unsigned long long>(ids[2]), static_cast<unsigned long long>(ids[3]));
            }
        }
        for (NetPlayer& p : NetPlayers::Remotes()) {
            if (!p.spawned || p.netSlot >= kMaxNetPlayers) continue;
            long ok = 0, fail = 0, torn = 0, hold = 0, native = 0;
            NetTakeReplayStats(p.netSlot, &ok, &fail, &torn, &hold, &native);
            long cOk = 0, cMiss = 0, fEmpty = 0;
            uint64_t ids[8] = {};
            NetTakeClipStats(p.netSlot, &cOk, &cMiss, &fEmpty, ids);
            fEmpty &= 0xFFFFF;
            long rIn = 0, rDec = 0, rRig = 0, rInv = 0;
            NetTakeRejectStats(p.netSlot, &rIn, &rDec, &rRig, &rInv);
            long foreign = 0; uint32_t fIds[4] = {};
            NetTakeClipForeign(p.netSlot, &foreign, fIds);
            if (cMiss == 0 && fail == 0 && native == 0 && foreign == 0 && !focus) continue;
            ++s_lines;
            TO1_LOG("[partner-anim] slot %d lists in %ld (dropped %ld) | last %s: replayed %ld, FAILED %ld, torn %ld, held %ld, native %ld | clips found %ld, MISSING %ld, empty feathers %ld\n",
                p.netSlot, rIn, rDec + rRig + rInv, focus ? "0.25 s" : "1 s", ok, fail, torn, hold, native, cOk, cMiss, fEmpty);
            if (foreign > 0)
                TO1_LOG("[partner-anim]   %ld clips of ANOTHER skeleton (rig ids %08X %08X %08X %08X) - they cannot drive the copy\n",
                    foreign, fIds[0], fIds[1], fIds[2], fIds[3]);
            if (cMiss > 0)
                TO1_LOG("[partner-anim]   missing clip ids: %016llX %016llX %016llX %016llX %016llX %016llX %016llX %016llX\n",
                    static_cast<unsigned long long>(ids[0]), static_cast<unsigned long long>(ids[1]), static_cast<unsigned long long>(ids[2]),
                    static_cast<unsigned long long>(ids[3]), static_cast<unsigned long long>(ids[4]), static_cast<unsigned long long>(ids[5]),
                    static_cast<unsigned long long>(ids[6]), static_cast<unsigned long long>(ids[7]));
        }
    }
    void NoteGuestDowned() { g_guestDowned.store(true, std::memory_order_relaxed); }

    // Main thread, every frame: publish the guest's health component for the damage hook, and
    // turn a "would have died" hit into a respawn beside the host (full health, no reload, so
    // the guest's world -- enemies, doors, pickups -- stays exactly as it was).
    void TickGuestLife()
    {
        const bool guest = net::session::IsRunning() && !net::session::IsHost() && g_where.have;
        const uintptr_t proc = guest ? static_cast<uintptr_t>(DcManager::LookupObject(SID("player"))) : 0;
        g_guestHealthComp.store(proc ? ReadPtr(proc + 0x610) : 0, std::memory_order_relaxed);

        if (!g_guestDowned.exchange(false, std::memory_order_relaxed) || !proc) return;
        const Vector3 p{ g_where.w.pos[0] + 1.2f, g_where.w.pos[1], g_where.w.pos[2] };
        const Quaternion q{ g_where.w.rot[0], g_where.w.rot[1], g_where.w.rot[2], g_where.w.rot[3] };
        TeleportPlayer(p, q);
        PLAYER::SET_HEALTH(PLAYER::GET_MAX_HEALTH());
        TO1_LOG("[coop] guest took a killing hit -> respawned beside the host at full health (no reload)\n");
        Flash("You went down - respawned next to your partner");
    }

    static void DumpDcSymbol(const char* name);
    // ------------------------------------------------------------------ placed items (trap mines)
    // A trap mine is not thrown through the throw hook: the game spawns it as a projectile of the
    // held item. Every projectile our character spawns is logged by item; a trap / mine one is
    // followed until it stops moving, then its spot goes to the partner as a "throw" from just
    // above it, so their game drops the same item there.
    namespace {
        struct Placed { uint64_t item; uintptr_t proc; float born; float lastMove; float pos[3]; bool have; bool sent; };
        std::vector<Placed> g_placed;
        std::mutex g_placedLock;
        std::vector<Placed> g_placedIn;   // from the spawn hook (any thread)

        const char* PlacedName(uint64_t sid)
        {
            const char* n = (sid && NdGameSdk::Sidbase::g_bSidbaseAvailable) ? NdGameSdk::Sidbase::StringIdToStringInternal(static_cast<StringId64>(sid)) : nullptr;
            return (n && n[0]) ? n : "?";
        }
        bool IsTrapItem(uint64_t sid)
        {
            const char* n = PlacedName(sid);
            return std::strstr(n, "trap") || std::strstr(n, "mine") || std::strstr(n, "tripwire");
        }
        bool ReadProcPos(uintptr_t proc, float* out)
        {
            __try {
                const float* f = reinterpret_cast<const float*>(proc + 0x130);   // object locator (as on characters)
                out[0] = f[0]; out[1] = f[1]; out[2] = f[2];
            }
            __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
            return std::isfinite(out[0]) && std::isfinite(out[1]) && std::isfinite(out[2]) &&
                std::fabs(out[0]) < 1.0e5f && std::fabs(out[1]) < 1.0e5f && std::fabs(out[2]) < 1.0e5f;
        }

        // Trap mines are planted through neither the throw nor the projectile-spawn path (M3.44
        // test), so planting is seen from the trap mine count instead: when it drops by one, one
        // was planted at our feet. 0.8 s later (the planting animation) its spot -- our position
        // plus 0.45 m forward -- goes to the partner, whose game drops the same mine there.
        // Trap mines are planted through no path the mod can hook and their count is not where
        // get-total-ammo looks (M3.42-M3.48 tests). What IS seen is the planting animation in our
        // own animation capture: when it starts, a mine goes down in front of us; when it ends
        // (no planting frame for 0.3 s), the spot -- our position plus 0.45 m forward -- goes to
        // the partner, whose game drops the same mine there.
        void TickMineCount()
        {
            static bool  s_planting = false;
            static float s_lastPlantFrame = -10.0f;
            if (NetTakePlantMineFrames() > 0) {
                if (!s_planting) TO1_LOG("[placed] trap mine planting animation started\n");
                s_planting = true;
                s_lastPlantFrame = g_clock;
            }
            if (!s_planting || g_clock - s_lastPlantFrame < 0.3f) return;
            s_planting = false;
            if (!ENTITY::DOES_EXIST(SID("player"))) return;
            const Transform me = LOCATOR::GET_TRANSFORM(SID("player"));
            const Quaternion& q = me.Rotation;
            // forward (+Z) rotated by the player's rotation
            const float fx = 2.0f * (q.x * q.z + q.w * q.y), fz = 1.0f - 2.0f * (q.x * q.x + q.y * q.y);
            const float spot[3] = { me.Position.x + fx * 0.45f, me.Position.y, me.Position.z + fz * 0.45f };
            // NOT sent: re-created on the other side through throw-projectile, a trap mine becomes a
            // thrown bomb that explodes on landing (M3.49 test: it blew up 0.33 s later next to the
            // planter's copy, 150 damage forwarded to the planter). Mines need no copy to work: the
            // planter's own mine goes off on that game's enemies, and damage / kills sync anyway.
            constexpr bool kSendPlantedMines = false;
            TO1_LOG("[placed] you planted a trap mine at about %.2f %.2f %.2f (not sent: it only exists in your game)\n", spot[0], spot[1], spot[2]);
            if (!kSendPlantedMines || !net::session::IsRunning()) return;
            ProjectileThrowEvent evt{};
            evt.fromPos[0] = spot[0]; evt.fromPos[1] = spot[1] + 0.35f; evt.fromPos[2] = spot[2];
            evt.toPos[0] = spot[0];   evt.toPos[1] = spot[1];          evt.toPos[2] = spot[2];
            evt.throwableSID = SID("trap-bomb");
            net::session::SendEvent(NEVT_THROWPROJECTILE, evt);
        }

        void TickPlacedItems()
        {
            TickMineCount();
            {
                std::lock_guard<std::mutex> lk(g_placedLock);
                for (Placed& p : g_placedIn) { p.born = p.lastMove = g_clock; g_placed.push_back(p); }
                g_placedIn.clear();
            }
            for (size_t i = 0; i < g_placed.size();) {
                Placed& p = g_placed[i];
                const bool trap = IsTrapItem(p.item);
                {   // the trap data again once a trap exists (level script modules are loaded by then)
                    static bool s_dumped = false;
                    if (trap && !s_dumped) {
                        s_dumped = true;
                        for (const char* n : { "*trap-bomb-explosion-factions*", "*trap-bomb-explosion*", "disable-trap-bomb-detonation" })
                            DumpDcSymbol(n);
                    }
                }
                float now[3];
                const bool ok = ReadProcPos(p.proc, now);
                if (ok) {
                    if (!p.have) {
                        p.have = true;
                        TO1_LOG("[placed] you spawned %s (%016llX) at %.2f %.2f %.2f%s\n", PlacedName(p.item),
                            static_cast<unsigned long long>(p.item), now[0], now[1], now[2], trap ? " -- trap: following it until it settles" : "");
                    }
                    else {
                        const float dx = now[0] - p.pos[0], dy = now[1] - p.pos[1], dz = now[2] - p.pos[2];
                        if (dx * dx + dy * dy + dz * dz > 0.0004f) p.lastMove = g_clock;
                    }
                    memcpy(p.pos, now, sizeof p.pos);
                }
                const float age = g_clock - p.born;
                const bool settled = p.have && age > 0.4f && g_clock - p.lastMove > 0.5f;
                if (trap && !p.sent && (settled || (p.have && age > 6.0f))) {
                    p.sent = true;
                    TO1_LOG("[placed] %s settled at %.2f %.2f %.2f%s\n", PlacedName(p.item), p.pos[0], p.pos[1], p.pos[2],
                        net::session::IsRunning() ? " -> sent to the partner" : " (no session)");
                    if (net::session::IsRunning()) {
                        ProjectileThrowEvent evt{};
                        evt.fromPos[0] = p.pos[0]; evt.fromPos[1] = p.pos[1] + 0.35f; evt.fromPos[2] = p.pos[2];
                        evt.toPos[0] = p.pos[0];   evt.toPos[1] = p.pos[1];          evt.toPos[2] = p.pos[2];
                        evt.throwableSID = p.item;
                        net::session::SendEvent(NEVT_THROWPROJECTILE, evt);
                    }
                }
                if (p.sent || !trap || age > 8.0f || (!ok && age > 1.0f)) { g_placed.erase(g_placed.begin() + i); continue; }
                ++i;
            }
        }
    }

    // ------------------------------------------------------------------ pose streaming (executions)
    // During an execution / finisher / stealth kill the partner's copy of us stood in an A-pose
    // although every animation counter was clean. For 5 s after such a hit our FINISHED pose (all
    // joint rotations after post-anim) goes to the partner ~30 times a second and is written
    // straight onto our copy there -- whatever the engine does internally, the pose matches.
    namespace {
        constexpr uint64_t kPoseStreamMs = 5000;
        long g_poseRx[kMaxNetPlayers] = {};
        constexpr float    kPoseInterval = 1.0f / 30.0f;

        void TickPoseStream()
        {
            // receiver: once a second, how many frames a partner's streamed pose was written onto
            // its copy (0 while poses arrive = the copy's skeleton has a different joint count)
            {
                static float s_nextNote = 0.0f;
                if (g_clock >= s_nextNote) {
                    s_nextNote = g_clock + 1.0f;
                    for (NetPlayer& p : NetPlayers::Remotes()) {
                        if (p.netSlot < 0 || p.netSlot >= kMaxNetPlayers) continue;
                        const long applied = NetTakePoseApplied(p.netSlot);
                        const long got = g_poseRx[p.netSlot]; g_poseRx[p.netSlot] = 0;
                        if (applied || got)
                            TO1_LOG("[pose] slot %d last 1 s: %ld poses received, written onto the copy %ld frames%s\n", p.netSlot, got, applied,
                                (got && !applied) ? " -- NOT written: the copy's skeleton differs" : "");
                    }
                }
            }
            static float    s_next = 0.0f;
            static uint32_t s_seq = 0;
            static uint64_t s_logged = 0;
            const uint64_t ex = net::hooks::LastLocalExecutionMs();
            // M3.79: also while an enemy has us in a grab (we are the defender of its attack)
            const bool grab = coop::enemies::LocalGrabActive();
            if (!net::session::IsRunning() || g_clock < s_next) return;
            if (!grab && (!ex || GetTickCount64() - ex > kPoseStreamMs)) return;
            static bool s_grabLogged = false;
            if (grab && !s_grabLogged) TO1_LOG("[pose] grabbed by an enemy -> streaming our finished pose to the partner while it lasts\n");
            s_grabLogged = grab;
            s_next = g_clock + kPoseInterval;
            static float q[kCoopPoseJoints][4];
            float t0[3];
            int n = 0;
            if (!NetGetLocalPose(&n, t0, q)) return;
            static CoopPosePayload pkt;
            pkt.skelId = NetPoseSkeleton(static_cast<uintptr_t>(DcManager::LookupObject(SID("player"))));   // M3.137
            pkt.seq = ++s_seq;
            pkt.count = static_cast<uint16_t>(n);
            memcpy(pkt.t0, t0, sizeof t0);
            for (int j = 0; j < n; ++j) pkt.q[j] = PackPoseQuat(q[j]);
            net::session::SendCoopPose(&pkt, offsetof(CoopPosePayload, q) + sizeof(uint32_t) * n);
            if (s_logged != ex) {
                s_logged = ex;
                TO1_LOG("[pose] execution -> streaming our finished pose to the partner for %llu s (%d joints)\n",
                    static_cast<unsigned long long>(kPoseStreamMs / 1000), n);
            }
        }
    }

    void OnPartnerPose(uint8_t senderSlot, const uint8_t* data, size_t size)
    {
        if (senderSlot >= kMaxNetPlayers || size < offsetof(CoopPosePayload, q)) return;
        static CoopPosePayload pkt;
        memcpy(&pkt, data, (std::min)(size, sizeof(pkt)));
        const int n = pkt.count;
        if (n <= 0 || n > kCoopPoseJoints || size < offsetof(CoopPosePayload, q) + sizeof(uint32_t) * n) return;
        if (!std::isfinite(pkt.t0[0]) || !std::isfinite(pkt.t0[1]) || !std::isfinite(pkt.t0[2])) return;
        static float q[kCoopPoseJoints][4];
        for (int j = 0; j < n; ++j) UnpackPoseQuat(pkt.q[j], q[j]);
        // M3.137: by joint name when the copy wears another body (it was not written at all then)
        const NetPoseMap* map = nullptr;
        for (NetPlayer& p : NetPlayers::Remotes())
            if (p.netSlot == senderSlot && p.spawned && p.npcSid && !NetPoseMapFor(pkt.skelId, static_cast<uintptr_t>(DcManager::LookupObject(p.npcSid)), &map)) return;
        NetSetRemotePose(senderSlot, n, pkt.t0, q, map);
        ++g_poseRx[senderSlot];
        static uint32_t s_seenSeq[kMaxNetPlayers] = {};
        if (pkt.seq == 1 || pkt.seq < s_seenSeq[senderSlot]) {
            TO1_LOG("[pose] partner slot %u is streaming its finished pose (%d joints) -> written onto its copy\n", senderSlot, n);
        }
        s_seenSeq[senderSlot] = pkt.seq;
    }

    void NoteLocalProjectileSpawn(uint64_t itemSid, uintptr_t process)
    {
        if (!process) return;
        std::lock_guard<std::mutex> lk(g_placedLock);
        if (g_placedIn.size() < 16) g_placedIn.push_back({ itemSid, process, 0.0f, 0.0f, {}, false, false });
    }

    namespace {
        std::atomic<uint32_t> g_puppetShotBy[kMaxNetPlayers];
        std::atomic<uint64_t> g_puppetShotAt[kMaxNetPlayers];
    }
    void NotePuppetShotBy(int slot, uint32_t enemyProcessId)
    {
        if (slot < 0 || slot >= kMaxNetPlayers) return;
        g_puppetShotBy[slot].store(enemyProcessId, std::memory_order_relaxed);
        g_puppetShotAt[slot].store(GetTickCount64(), std::memory_order_relaxed);
    }

    void OnPuppetDamaged(int ownerSlot, float amount)
    {
        if (ownerSlot < 0 || ownerSlot >= kMaxNetPlayers || !(amount > 0.0f) || amount > 1.0e5f) return;
        // Not passed on: burn ticks (< 1) -- with thrown items synced, the same fire burns the
        // partner in their own game already -- and death-zone / scripted kills (>= 500) on the
        // copy, which only means the copy stood somewhere it should not. (Both used to flood
        // the event channel: 1,435 burn ticks in 25 s in one test.)
        if (amount < 1.0f || amount >= 500.0f) {
            static ULONGLONG s_nextNote = 0;
            static long s_skipped = 0;
            ++s_skipped;
            if (GetTickCount64() >= s_nextNote) {
                s_nextNote = GetTickCount64() + 5000;
                TO1_LOG("[coop] partner slot %d copy damage %.1f not passed on (burn tick / death zone; %ld skipped so far)\n", ownerSlot, amount, s_skipped);
            }
            return;
        }
        // M3.78 enemies=local (guest): the enemies here run their own AI and may shoot the host's
        // copy; the host only takes hits in its own game. Only friendly fire is passed on.
        if (LocalEnemyAi() && (!FriendlyFire() || GetTickCount64() - g_puppetShotAt[ownerSlot].load(std::memory_order_relaxed) < 300))
            return;
        CoopHurtEvent e{ amount, 0 };
        // a bullet from an enemy hit the puppet just now -> name that enemy
        if (GetTickCount64() - g_puppetShotAt[ownerSlot].load(std::memory_order_relaxed) < 300)
            e.attacker = coop::enemies::EnemyByProcessId(g_puppetShotBy[ownerSlot].load(std::memory_order_relaxed));
        net::session::SendEvent(NEVT_COOP_HURT, e, static_cast<uint8_t>(ownerSlot));   // the event ring is thread safe
        TO1_LOG("[coop] partner slot %d hit here for %.1f -> sent to them\n", ownerSlot, amount);
    }

    namespace {
        // Through the engine's own damage path (hit reaction, death when it runs out), like a
        // bullet from the enemy that fired it on the other machine.
        void ApplyHurt(float amount, int senderSlot, const char* why)
        {
            const uintptr_t me = static_cast<uintptr_t>(DcManager::LookupObject(SID("player")));
            if (!me) return;
            // M3.77: god mode (F3 / godmode=1). The SET_HEALTH paths below skip the health damage
            // hook that blocks damage in god mode (M3.76 broke god mode for these hits).
            if (g_cfg.godMode) {
                TO1_LOG("[coop] hit for %.1f in slot %d's game -> ignored: god mode%s\n", amount, senderSlot, why);
                return;
            }
            // M3.76 (the joined player was stunlocked): the host's enemies shoot our copy there,
            // an NPC, which they hit far more often than a player, and every hit played a full
            // hit reaction here -- one every 0.8 s in the test, so no time to move. Now only one
            // hit reaction per kHurtReactMs; hits in between come off the health without the
            // flinch. A hit that would kill still goes through the attack (death as normal).
            constexpr uint64_t kHurtReactMs = 1800;
            static uint64_t s_lastReact = 0;
            const uint64_t now = GetTickCount64();
            const int h = PLAYER::GET_HEALTH();
            const bool lethal = h - static_cast<int>(amount + 0.5f) <= 0;
            if (!lethal && s_lastReact && now - s_lastReact < kHurtReactMs) {
                PLAYER::SET_HEALTH(h - static_cast<int>(amount + 0.5f));
                TO1_LOG("[coop] hit for %.1f in slot %d's game -> applied to health, no flinch (last one %.1f s ago)%s\n",
                    amount, senderSlot, (now - s_lastReact) / 1000.0f, why);
                return;
            }
            const bool ok = net::engine::FireAttack(me, me, SID("pistol-beretta"), 0, amount);
            if (!ok) PLAYER::SET_HEALTH((std::max)(0, h - static_cast<int>(amount + 0.5f)));
            else s_lastReact = now;
            TO1_LOG("[coop] hit for %.1f in slot %d's game -> applied %s%s\n", amount, senderSlot, ok ? "as an attack" : "to health", why);
        }

        // A bullet hit our character in the host's game, where our character trails a little
        // behind. Before taking it, check that the enemy that fired has a clear line to where we
        // really are HERE (a ray from its chest to ours, resolved the next frame): behind cover
        // on our screen means no hit.
        constexpr uint64_t kLosRayMask = 6919;     // the mask barrel-check's aim ray uses
        struct PendingHurt { float amount; StringId64 attacker; uint64_t ray; int frames; int sender; };
        std::vector<PendingHurt> g_pendingHurts;

        uint64_t KickLosRay(StringId64 enemy)
        {
            const uint64_t eLoc = DC::Call<"get-object-locator">(enemy);
            const uint64_t pLoc = DC::Call<"get-object-locator">(SID("player"));
            const uint64_t up1 = MEMORY::ALLOC_VECTOR({ 0.0f, 1.45f, 0.0f });
            const uint64_t up2 = MEMORY::ALLOC_VECTOR({ 0.0f, 1.2f, 0.0f });
            const uint64_t from = (eLoc && up1) ? DC::Call<"offset-locator">(eLoc, up1) : 0;
            const uint64_t to = (pLoc && up2) ? DC::Call<"offset-locator">(pLoc, up2) : 0;
            return (from && to) ? DC::Call<"kick-raycast">(from, to, enemy, kLosRayMask) : 0;
        }

        void TickPendingHurts()
        {
            for (size_t i = 0; i < g_pendingHurts.size();) {
                PendingHurt& h = g_pendingHurts[i];
                if (++h.frames < 2) { ++i; continue; }               // the ray resolves next frame
                bool clear = true;
                const uint64_t raw = DC::Call<"wait-raycast-t">(h.ray);
                const bool pending = raw == static_cast<uint64_t>(-1);
                if (pending && h.frames < 6) { ++i; continue; }
                char why[160] = "";
                if (!pending && std::bit_cast<float>(static_cast<uint32_t>(raw)) >= 0.0f) {
                    // It hit something. Cover only if that is well clear of both ends: at least
                    // 1 m in front of the enemy (its own gun / arm) and at least 1.5 m before us
                    // (our body, things we are standing next to, uneven ground at our feet).
                    if (const uint64_t loc = DC::Call<"wait-raycast">(h.ray)) {
                        const Vector3* hp = DC::Call<"get-locator-position", const Vector3>(loc);
                        const Transform me = LOCATOR::GET_TRANSFORM(SID("player"));
                        const Transform en = LOCATOR::GET_TRANSFORM(h.attacker);
                        if (hp) {
                            auto d3 = [](float ax, float ay, float az, float bx, float by, float bz) {
                                const float x = ax - bx, y = ay - by, z = az - bz; return std::sqrt(x * x + y * y + z * z); };
                            const float fromEnemy = d3(hp->x, hp->y, hp->z, en.Position.x, en.Position.y + 1.45f, en.Position.z);
                            const float toMe = d3(hp->x, hp->y, hp->z, me.Position.x, me.Position.y + 1.2f, me.Position.z);
                            const float line = d3(en.Position.x, en.Position.y + 1.45f, en.Position.z, me.Position.x, me.Position.y + 1.2f, me.Position.z);
                            clear = !(fromEnemy > 1.0f && toMe > 1.5f);
                            const uint64_t obj = DC::Call<"wait-raycast-get-object">(h.ray);
                            snprintf(why, sizeof(why), " | ray hit %.1f m from the enemy, %.1f m before you (line %.1f m) at %.1f %.1f %.1f, object %llX",
                                fromEnemy, toMe, line, hp->x, hp->y, hp->z, static_cast<unsigned long long>(obj));
                        }
                    }
                }
                if (clear) ApplyHurt(h.amount, h.sender, why[0] ? why : " (the enemy had a clear shot here)");
                else TO1_LOG("[coop] hit for %.1f from %016llX in slot %d's game -> IGNORED: behind cover on this screen%s\n",
                    h.amount, static_cast<unsigned long long>(h.attacker), h.sender, why);
                g_pendingHurts.erase(g_pendingHurts.begin() + i);
            }
        }
    }

    void OnHurt(uint8_t senderSlot, const uint8_t* data, uint8_t size)
    {
        if (size < sizeof(CoopHurtEvent)) return;
        CoopHurtEvent e;
        memcpy(&e, data, sizeof(e));
        if (!(e.amount > 0.0f) || e.amount > 1.0e5f) return;
        if (InRestartFence("an enemy hit from the partner's game")) return;
        if (LocalEnemyAi()) {                  // M3.78: the enemies here shoot us themselves
            static int s_logs = 0;
            if (++s_logs <= 5 || s_logs % 50 == 0)
                TO1_LOG("[coop] hit for %.1f in slot %u's game -> not taken (enemies=local: only hits in this game count, #%d)\n", e.amount, senderSlot, s_logs);
            return;
        }
        const StringId64 enemy = static_cast<StringId64>(e.attacker);
        if (enemy && ENTITY::DOES_EXIST(enemy) && g_pendingHurts.size() < 32) {
            if (const uint64_t ray = KickLosRay(enemy)) {
                g_pendingHurts.push_back({ e.amount, enemy, ray, 0, senderSlot });
                return;
            }
        }
        ApplyHurt(e.amount, senderSlot, enemy ? " (no line check possible)" : "");
    }

    const char* LocalCharacterLook()
    {
        TaskId id;
        if (CurrentTask(id) && (id.day == SID("Abby Day 1") || id.day == SID("Abby Day 2") || id.day == SID("Abby Day 3")))
            return "abby";
        return "ellie";
    }

    void Notify(const char* msg)
    {
        if (msg && msg[0]) Flash(msg);
    }

    bool InRestartFence(const char* what)
    {
        if (!net::session::IsHost() || !g_restartFenceUntilMs) return false;
        const uint64_t nowMs = GetTickCount64();
        if (nowMs >= g_restartFenceUntilMs) return false;
        static uint64_t s_loggedAt = 0;
        if (nowMs - s_loggedAt > 500) {
            s_loggedAt = nowMs;
            TO1_LOG("[coop] ignored %s: the host just restarted (%.1f s left)\n", what,
                (g_restartFenceUntilMs - nowMs) / 1000.0);
        }
        return true;
    }

    void OnPartnerPuppetLostWithLevel()
    {
        // M3.103: gone within 2 s of its spawn = the spawner's NPC is removed by the level (not a
        // reload): never use that spawner again for a while, back off the retries, and do not
        // read it as the host restarting (M3.102: that reloaded the joined player mid-cutscene)
        if (g_lastSpawnSpawner && g_clock - g_lastSpawnAt < 2.0f) {
            if (!IsBadSpawner(g_lastSpawnSpawner)) {
                if (g_badSpawners.empty()) g_badSpawnersSince = g_clock;
                g_badSpawners.push_back(g_lastSpawnSpawner);
                TO1_LOG("[coop] the partner's character from \"%s\" vanished %.2f s after it appeared -> that spawner is not used again (%zu skipped)\n",
                    g_lastSpawnName.c_str(), g_clock - g_lastSpawnAt, g_badSpawners.size());
            }
            g_lastSpawnSpawner = 0;
            ++g_spawnFails;
            // next try with another spawner: in about 1 s for the first three, then every 10 s
            // (each try is a ~0.2 s hitch while the spawners are read)
            g_lastSpawnTry = g_clock - (g_badSpawners.size() <= 3 ? 2.0f : -7.0f);
            return;
        }
        g_lastSpawnSpawner = 0;
        if (!net::session::IsHost()) return;
        const uint64_t nowMs = GetTickCount64();
        g_puppetLostAtMs = nowMs;
        TO1_LOG("[coop] our copy of the partner was unloaded with the level\n");
        // the host player's short gap may have been seen first (TrackHostLife checks the other order)
        if (g_hostShortGoneAtMs && nowMs - g_hostShortGoneAtMs < 3000)
            BumpHostLife("restarted / reloaded (player gone + partner copy unloaded)");
    }

    bool CanSpawnPartner()
    {
        if (!ENTITY::DOES_EXIST(SID("player"))) return false;
        if (TIME::IS_GAME_PAUSED()) return false;
        if (g_clock - g_noSpawnerAt < 30.0f) {
            std::vector<uintptr_t> levels;
            LoadedLevels(levels);
            if (levels.size() == g_noSpawnerLevels) return false;
            g_noSpawnerAt = -100.0f;                       // other levels loaded: look again
        }
        const float retry = (g_spawnFails < 5) ? 3.0f : 15.0f;
        return (g_clock - g_lastSpawnTry) >= retry;
    }

    void OnPartnerSpawnAttempt(bool ok)
    {
        g_lastSpawnTry = g_clock;
        if (!ok && g_spawnWaitingForLevel) { g_spawnWaitingForLevel = false; return; }   // M3.116
        if (ok) g_spawnFails = 0;
        else    ++g_spawnFails;
    }

    StringId64 SpawnPartnerNpc(const Vector3& pos, const Quaternion& rot, const char* look)
    {
        // Multi-spawn: the engine's spawn routine (FUN_140d606d0, behind spawn-entity-at-with-look)
        // checks spawner byte +0x81 bit 0x10. Clear = if the spawner's NPC already exists it is
        // REUSED and moved (that is how the partner used to take over a story NPC); set = a new
        // entity is always created. Only that one bit is set for the call and the byte is put
        // back. Spawners with +0x80 bit 0x08 are refused by the engine and skipped here.
        constexpr uintptr_t kSpFlags0 = 0x80, kSpFlags1 = 0x81;
        constexpr uint8_t   kDisabled = 0x08, kMultiSpawn = 0x10;

        if (!g_badSpawners.empty() && g_clock - g_badSpawnersSince > 120.0f) {
            TO1_LOG("[coop] forgetting %zu spawner(s) that lost their copy (2 minutes passed)\n", g_badSpawners.size());
            g_badSpawners.clear();
        }
        const ULONGLONG startMs = GetTickCount64();       // M3.110: logged -- each try reads every spawner
        std::vector<SpawnerInfo> cands;
        PuppetSpawnerCandidates(cands);
        // M3.115: spawners in an active (state C) level first -- state B ones lose their copy at once
        std::stable_partition(cands.begin(), cands.end(), [](const SpawnerInfo& s) { return SpawnerActive(s.sp); });
        StringId64 lookSid = (look && look[0]) ? ToStringId64(look) : 0;
        // M3.131 (M3.130 test: the partner showed up in the hideout as a head and half a torso):
        // the partner's look is the campaign one ("ellie"), whose body parts No Return does not
        // load. In No Return our own run look is used (rogue-get-player-character-look, e.g.
        // "ellie-iconic14-alt"): our player wears it, so all of it is loaded.
        if (CurrentWorld() == SID("world-rogue")) {
            const StringId64 own = static_cast<StringId64>(DC::Call<"rogue-get-player-character-look">());
            if (own && own != lookSid) {
                TO1_LOG("[coop] No Return: the partner is shown with our run look %016llX instead of \"%s\" (only that one is loaded)\n",
                    static_cast<unsigned long long>(own), look ? look : "");
                lookSid = own;
            }
        }

        int tried = 0, inactive = 0;
        for (const SpawnerInfo& s : cands) {
            uint8_t f0 = 0, f1 = 0;
            if (!SafeRead(s.sp + kSpFlags0, &f0, 1) || !SafeRead(s.sp + kSpFlags1, &f1, 1)) continue;
            if (f0 & kDisabled) continue;
            if (IsBadSpawner(s.sid)) continue;             // M3.103: its copies vanish at once
            // M3.116 (M3.115 test: with only state B spawners loaded, 15 copies in a row were
            // removed at once and each spawner was then skipped for 2 minutes, also once its level
            // was active): state B spawners are not tried at all -- wait for the level instead
            if (!SpawnerActive(s.sp)) { ++inactive; continue; }
            if (tried++ >= 8) break;

            const uintptr_t ownLevel = SpawnerLevel(s.sp);
            TO1_LOG("[coop]   spawner \"%s\": level \"%s\" state %X flags %02X\n", s.name.c_str(),
                ownLevel ? LevelLabel(ownLevel).c_str() : "?", ownLevel ? LevelState(ownLevel) : 0,
                ownLevel ? LevelFlags(ownLevel) : 0);

            const bool setBit = !(f1 & kMultiSpawn);
            if (setBit && !SafeWrite8(s.sp + kSpFlags1, static_cast<uint8_t>(f1 | kMultiSpawn))) continue;
            StringId64 npc = lookSid ? ENTITY::SPAWN_ENTITY(s.sid, pos, rot, lookSid) : 0;
            const bool withLook = npc != 0;
            if (!npc) npc = ENTITY::SPAWN_ENTITY(s.sid, pos, rot, 0);
            if (setBit) SafeWrite8(s.sp + kSpFlags1, f1);

            const bool reused = npc != 0 && npc == s.sid;      // the level's own NPC came back, not a copy
            TO1_LOG("[coop] partner spawn try %d: \"%s\" art=\"%s\" look=\"%s\" flags=%02X/%02X -> %016llX%s%s\n", tried,
                s.name.c_str(), s.art.c_str(), look ? look : "", f0, f1, static_cast<unsigned long long>(npc),
                npc ? (withLook ? " (with look)" : " (spawner's own look)") : "",
                reused ? " WARNING: reused the level's own NPC" : (npc ? " (new copy)" : ""));
            if (npc) {
                if (kHideNewCopies) HideNewCopy(npc);
                g_lastSpawnSpawner = s.sid; g_lastSpawnName = s.name; g_lastSpawnAt = g_clock;
                TO1_LOG("[coop]   (spawn took %llu ms)\n", static_cast<unsigned long long>(GetTickCount64() - startMs));
                return npc;
            }
        }
        if (tried == 0 && inactive > 0) {
            static float s_waitLogAt = -100.0f;
            if (g_clock - s_waitLogAt > 10.0f) {
                s_waitLogAt = g_clock;
                TO1_LOG("[coop] partner spawn: %d spawner(s) here, but their part of the level is not active yet (state B) -> waiting for it\n", inactive);
            }
            g_spawnWaitingForLevel = true;                 // OnPartnerSpawnAttempt: not a failure, try again in 3 s
            return 0;
        }
        TO1_LOG("[coop] partner spawn: all %d tries failed (at %.1f %.1f %.1f, took %llu ms)\n", tried, pos.x, pos.y, pos.z,
            static_cast<unsigned long long>(GetTickCount64() - startMs));
        // M3.130 (user: "make him show up in the hideout"): No Return's hideout loads no character
        // spawners at all. The game ships levels that hold only enemy spawners for the waves
        // ("t2r-human-enemies-militia-multispawners", -slaver-, -scar-); the militia one is loaded
        // here with load-level (what Twelve Weeks loads its anim levels with), and the spawn is
        // tried again once it is in. Not unloaded: the next task load replaces the levels.
        if (tried == 0 && CurrentWorld() == SID("world-rogue")) {
            static float s_hubLevelAt = -100.0f;
            TaskId cur;
            const bool inHub = CurrentTask(cur) && cur.node == SID("t2r-hub-proto");
            const bool loaded = (DC::Call<"is-level-loaded?">(SID("t2r-human-enemies-militia-multispawners")) & 0xFF) != 0;
            if (inHub && !loaded && g_clock - s_hubLevelAt > 60.0f) {
                s_hubLevelAt = g_clock;
                TO1_LOG("[coop] No Return hideout: no spawner to show the partner -> loading t2r-human-enemies-militia-multispawners\n");
                MEMORY::LOAD_LEVEL("t2r-human-enemies-militia-multispawners");
                g_spawnWaitingForLevel = true;             // not a failure: try again in 3 s
                return 0;
            }
            if (inHub && !loaded && g_clock - s_hubLevelAt < 30.0f) {
                g_spawnWaitingForLevel = true;             // still loading
                return 0;
            }
            if (inHub && loaded) {
                static int s_loadedLogs = 0;
                if (++s_loadedLogs <= 5) TO1_LOG("[coop] No Return hideout: the militia spawner level is loaded, but no spawner was usable\n");
            }
        }
        if (tried == 0) {
            std::vector<uintptr_t> levels;
            LoadedLevels(levels);
            g_noSpawnerAt = g_clock;
            g_noSpawnerLevels = levels.size();
            TO1_LOG("[coop] no spawner left to try -> next try in 30 s, or sooner when other levels load\n");
            if (levels.size() != g_noSpawnerFlashLevels || g_clock - g_noSpawnerFlashAt > 120.0f) {
                g_noSpawnerFlashAt = g_clock;
                g_noSpawnerFlashLevels = levels.size();
                Flash("No NPC spawner to borrow here - that's why you can't see your partner in this area");
                TO1_LOG("[coop] pop-up: no spawner here, the partner can't be shown\n");
            }
        }
        return 0;
    }

}
