#include "coop/audiosync.hpp"

#include "engine/script.hpp"
#include "net-protocol.hpp"
#include "net-session.hpp"
#include "net-player.hpp"
#include "net-common.hpp"   // g_base
#include "log.hpp"
#include "sid/sidbase.hpp"
#include <vector>
#include <safetyhook.hpp>
#include <Windows.h>
#include <atomic>
#include <unordered_map>

namespace coop::audio {

    namespace {
        // ------------------------------------------------------------------ voice lines (host)
        // VoxController request-vox handler: (controller, event). Event layout (from the handler):
        // +0x128 = parameter count (u16), parameters are 16 bytes each from +0x28, param 0 = line.
        constexpr uintptr_t kRvaVoxRequest = 0x334DA0;
        constexpr uintptr_t kNpcVoxController = 0xA440;     // NPC -> its voice controller (NPC event handler)

        SafetyHookInline g_hkVox;
        std::atomic<bool> g_capture{ false };                // host with a partner connected
        std::atomic<uint32_t> g_hookCalls{ 0 };              // M3.72 diagnostics (M3.71 test: no line was sent)

        struct VoxReq { std::atomic<uintptr_t> ctrl{ 0 }; std::atomic<uint64_t> line{ 0 }; };
        constexpr int kRing = 64;
        VoxReq g_ring[kRing];
        std::atomic<uint32_t> g_head{ 0 };
        uint32_t g_tail = 0;

        bool ReadVoxEvent(uintptr_t ev, uint64_t& line)
        {
            __try {
                const uint16_t n = *reinterpret_cast<const uint16_t*>(ev + 0x128);
                if (n < 1 || n > 32) return false;
                line = *reinterpret_cast<const uint64_t*>(ev + 0x28);
                return line != 0;
            }
            __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
        }

        uintptr_t __fastcall hk_VoxRequest(uintptr_t ctrl, uintptr_t ev)
        {
            if (g_capture.load(std::memory_order_relaxed)) g_hookCalls.fetch_add(1, std::memory_order_relaxed);
            if (g_capture.load(std::memory_order_relaxed) && ctrl && ev) {
                uint64_t line = 0;
                if (ReadVoxEvent(ev, line)) {
                    const uint32_t h = g_head.fetch_add(1, std::memory_order_relaxed);
                    VoxReq& r = g_ring[h % kRing];
                    r.line.store(line, std::memory_order_relaxed);
                    r.ctrl.store(ctrl, std::memory_order_release);
                }
            }
            return g_hkVox.call<uintptr_t>(ctrl, ev);
        }

        uintptr_t ReadPtr(uintptr_t p)
        {
            __try { return *reinterpret_cast<const uintptr_t*>(p); }
            __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
        }

        // controller -> enemy, refreshed twice a second
        std::unordered_map<uintptr_t, StringId64> g_ctrlToNpc;
        std::vector<std::pair<uintptr_t, StringId64>> g_enemyProcs;   // for "controller inside the enemy object"
        float g_nextMap = 0.0f;
        float g_clock = 0.0f;
        int   g_voxSent = 0, g_voxPlayed = 0;
        std::unordered_map<StringId64, std::pair<uint64_t, float>> g_lastLine;   // de-duplicate

        void RefreshControllers()
        {
            g_ctrlToNpc.clear();
            g_enemyProcs.clear();
            for (StringId64 npc : FEDRA::GET_ALL_ENEMIES()) {
                bool puppet = false;                        // the partner's character is an NPC here too
                for (NetPlayer& p : NetPlayers::Remotes()) if (p.npcSid == npc) puppet = true;
                if (puppet) continue;
                const uintptr_t proc = static_cast<uintptr_t>(DcManager::LookupObject(npc));
                if (!proc) continue;
                g_enemyProcs.push_back({ proc, npc });
                // the four ways the game's request-vox handlers find the controller (exe):
                // +0xA440, +0x1548, (+0x2EB0)+0x130 -- and a virtual getter (an inline member,
                // matched by address range below)
                if (const uintptr_t c = ReadPtr(proc + kNpcVoxController)) g_ctrlToNpc[c] = npc;
                if (const uintptr_t c = ReadPtr(proc + 0x1548)) g_ctrlToNpc[c] = npc;
                if (const uintptr_t c = ReadPtr(proc + 0x2EB0)) g_ctrlToNpc[c + 0x130] = npc;
            }
        }

        // Diagnostics: a controller that matches no enemy at NPC+0xA440 -- find where the enemies
        // keep it (scan each enemy object for that pointer, once) and log the offset.
        int g_matched = 0, g_unmatched = 0;
        bool g_scanned = false;
        bool FindPtrIn(uintptr_t obj, uintptr_t value, uintptr_t& off)
        {
            __try {
                for (uintptr_t o = 0; o < 0x10000; o += 8)
                    if (*reinterpret_cast<const uintptr_t*>(obj + o) == value) { off = o; return true; }
            }
            __except (EXCEPTION_EXECUTE_HANDLER) {}
            return false;
        }
        void ScanForController(uintptr_t ctrl, uint64_t line)
        {
            g_scanned = true;
            int found = 0;
            for (StringId64 npc : FEDRA::GET_ALL_ENEMIES()) {
                const uintptr_t proc = static_cast<uintptr_t>(DcManager::LookupObject(npc));
                uintptr_t off = 0;
                if (proc && FindPtrIn(proc, ctrl, off)) {
                    TO1_LOG("[vox] diag: controller %016llX (line %016llX) is at +%llX in enemy %016llX\n",
                        static_cast<unsigned long long>(ctrl), static_cast<unsigned long long>(line),
                        static_cast<unsigned long long>(off), static_cast<unsigned long long>(npc));
                    ++found;
                }
            }
            if (!found) TO1_LOG("[vox] diag: controller %016llX (line %016llX) is in no enemy object (player / buddy / other)\n",
                static_cast<unsigned long long>(ctrl), static_cast<unsigned long long>(line));
        }

        void TickVoxHost()
        {
            static float s_nextStat = 10.0f;
            if (g_clock >= s_nextStat) {
                s_nextStat = g_clock + 10.0f;
                const uint32_t calls = g_hookCalls.exchange(0, std::memory_order_relaxed);
                if (calls || g_matched || g_unmatched)
                    TO1_LOG("[vox] last 10 s: %u voice requests, %d from enemies (sent), %d from others; %zu enemy controllers known\n",
                        calls, g_matched, g_unmatched, g_ctrlToNpc.size());
                g_matched = g_unmatched = 0;
            }
            if (g_clock >= g_nextMap) { g_nextMap = g_clock + 0.5f; RefreshControllers(); }
            const uint32_t head = g_head.load(std::memory_order_acquire);
            if (head - g_tail > kRing) g_tail = head - kRing;
            for (; g_tail != head; ++g_tail) {
                VoxReq& r = g_ring[g_tail % kRing];
                const uintptr_t ctrl = r.ctrl.exchange(0, std::memory_order_acquire);
                const uint64_t line = r.line.load(std::memory_order_relaxed);
                if (!ctrl || !line) continue;
                auto it = g_ctrlToNpc.find(ctrl);
                if (it == g_ctrlToNpc.end()) {                      // an inline controller: inside which enemy?
                    uintptr_t bestDelta = 0x40000; StringId64 best = 0;
                    for (const auto& [proc, npc] : g_enemyProcs)
                        if (ctrl > proc && ctrl - proc < bestDelta) { bestDelta = ctrl - proc; best = npc; }
                    // the closest owner must be that enemy -- not the player or the partner's character
                    // that happens to sit right after it in memory
                    uintptr_t others[1 + kMaxNetPlayers] = { static_cast<uintptr_t>(DcManager::LookupObject(SID("player"))) };
                    int no = 1;
                    for (NetPlayer& p : NetPlayers::Remotes())
                        if (p.npcSid && no < 1 + kMaxNetPlayers) others[no++] = static_cast<uintptr_t>(DcManager::LookupObject(p.npcSid));
                    for (int i = 0; i < no; ++i)
                        if (others[i] && ctrl > others[i] && ctrl - others[i] <= bestDelta) best = 0;
                    if (best) {
                        it = g_ctrlToNpc.emplace(ctrl, best).first;
                        static int s_inline = 0;
                        if (++s_inline <= 5) TO1_LOG("[vox] controller %016llX is inside enemy %016llX at +%llX\n",
                            static_cast<unsigned long long>(ctrl), static_cast<unsigned long long>(best), static_cast<unsigned long long>(bestDelta));
                    }
                }
                {
                    static int s_seen = 0;                          // diagnostics: which lines go by
                    if (++s_seen <= 25) {
                        const char* nm = NdGameSdk::Sidbase::g_bSidbaseAvailable ? NdGameSdk::Sidbase::StringIdToStringInternal(line) : nullptr;
                        TO1_LOG("[vox] line %s (%016llX) from controller %016llX -> %s\n", nm ? nm : "?",
                            static_cast<unsigned long long>(line), static_cast<unsigned long long>(ctrl),
                            it != g_ctrlToNpc.end() ? "an enemy" : "not an enemy");
                    }
                }
                if (it == g_ctrlToNpc.end()) {                      // not an enemy (player, buddy)
                    ++g_unmatched;
                    if (!g_scanned) ScanForController(ctrl, line);
                    continue;
                }
                ++g_matched;
                auto& last = g_lastLine[it->second];
                if (last.first == line && g_clock - last.second < 1.0f) continue;   // same request twice
                last = { line, g_clock };
                CoopVoxEvent e{ it->second, line };
                net::session::SendEvent(NEVT_COOP_VOX, e);
                if (++g_voxSent <= 20 || g_voxSent % 50 == 0)
                    TO1_LOG("[vox] enemy %016llX says %016llX -> sent to the partner (#%d)\n",
                        static_cast<unsigned long long>(it->second), static_cast<unsigned long long>(line), g_voxSent);
            }
        }

        // ------------------------------------------------------------------ music
        uint64_t g_hostPlaylist = 0;       // host: last sent; joined player: the host's
        float    g_nextMusic = 0.0f, g_nextResend = 0.0f;
        int      g_applyTries = 0;
        float    g_applyBackoffUntil = 0.0f;

        uint64_t CurrentPlaylist()
        {
            // only in game: the music manager may not exist on the main menu
            if (!ENTITY::DOES_EXIST(SID("player"))) return 0;
            return DC::Call<"get-current-music-playlist">();
        }

        void TickMusicHost()
        {
            if (g_clock < g_nextMusic) return;
            g_nextMusic = g_clock + 0.5f;
            const uint64_t pl = CurrentPlaylist();
            if (!pl) return;
            if (pl != g_hostPlaylist || g_clock >= g_nextResend) {
                if (pl != g_hostPlaylist)
                    TO1_LOG("[music] host playlist %016llX -> sent to the partner\n", static_cast<unsigned long long>(pl));
                g_hostPlaylist = pl;
                g_nextResend = g_clock + 5.0f;                   // again now and then (late join, a lost event)
                CoopMusicEvent e{ pl };
                net::session::SendEvent(NEVT_COOP_MUSIC, e);
            }
        }

        void TickMusicGuest()
        {
            if (!g_hostPlaylist || g_clock < g_nextMusic) return;
            g_nextMusic = g_clock + 1.0f;
            const uint64_t cur = CurrentPlaylist();
            if (!ENTITY::DOES_EXIST(SID("player")) || cur == g_hostPlaylist) { g_applyTries = 0; return; }
            if (g_clock < g_applyBackoffUntil) return;
            // our own music director may switch back: play the host's again, but do not keep
            // restarting it if it does not take (3 tries, then wait 15 s)
            if (++g_applyTries > 3) { g_applyTries = 0; g_applyBackoffUntil = g_clock + 15.0f; return; }
            AUDIO::PLAY_MUSIC_PLAYLIST(g_hostPlaylist);
            TO1_LOG("[music] playing the host's playlist %016llX (ours was %016llX, try %d)\n",
                static_cast<unsigned long long>(g_hostPlaylist), static_cast<unsigned long long>(cur), g_applyTries);
        }
    }

    void InstallVoxHook()
    {
        if (g_hkVox) return;
        g_hkVox = safetyhook::create_inline(reinterpret_cast<void*>(g_base + kRvaVoxRequest), reinterpret_cast<void*>(hk_VoxRequest));
        TO1_LOG("[HOOKS] voice line hook %s\n", g_hkVox ? "installed" : "FAILED");
    }

    void Tick()
    {
        // co-op clock: real time (works paused / tabbed out like the rest)
        static uint64_t s_last = GetTickCount64();
        const uint64_t now = GetTickCount64();
        g_clock += static_cast<float>(now - s_last) / 1000.0f;
        s_last = now;

        const bool connected = net::session::IsRunning() && net::session::IsConnected();
        const bool host = connected && net::session::IsHost();
        g_capture.store(host, std::memory_order_relaxed);
        if (!connected) return;
        if (host) { TickVoxHost(); TickMusicHost(); }
        else TickMusicGuest();
    }

    void OnMusic(uint8_t senderSlot, const uint8_t* data, uint8_t size)
    {
        if (senderSlot != 0 || net::session::IsHost() || size < sizeof(CoopMusicEvent)) return;
        CoopMusicEvent e;
        memcpy(&e, data, sizeof(e));
        if (e.playlist != g_hostPlaylist) {
            TO1_LOG("[music] the host plays %016llX\n", static_cast<unsigned long long>(e.playlist));
            g_hostPlaylist = e.playlist;
            g_applyTries = 0;
            g_applyBackoffUntil = 0.0f;
            g_nextMusic = 0.0f;                                 // check right away
        }
    }

    void OnVox(uint8_t senderSlot, const uint8_t* data, uint8_t size)
    {
        if (senderSlot != 0 || net::session::IsHost() || size < sizeof(CoopVoxEvent)) return;
        CoopVoxEvent e;
        memcpy(&e, data, sizeof(e));
        if (!e.npc || !e.line || !ENTITY::DOES_EXIST(e.npc)) return;
        if (DC::Call<"character-is-dead?">(e.npc) != 0) return;
        AUDIO::PLAY_VOICE_LINE(e.npc, e.line);
        if (++g_voxPlayed <= 20 || g_voxPlayed % 50 == 0)
            TO1_LOG("[vox] our copy of %016llX says %016llX (#%d)\n",
                static_cast<unsigned long long>(e.npc), static_cast<unsigned long long>(e.line), g_voxPlayed);
    }

    void Reset()
    {
        g_hostPlaylist = 0;
        g_applyTries = 0;
        g_applyBackoffUntil = 0.0f;
        g_lastLine.clear();
    }
}
