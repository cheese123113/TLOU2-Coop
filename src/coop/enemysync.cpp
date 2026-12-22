#include "coop/enemysync.hpp"

#include "engine/script.hpp"
#include "net-protocol.hpp"
#include "net-session.hpp"
#include "net-player.hpp"
#include "net-engine.hpp"
#include "log.hpp"
#include "engine/structs.hpp"
#include "coop/coop.hpp"
#include "net-hooks.hpp"
#include "anim.hpp"
#include "net-common.hpp"   // g_base
#include "sid/sidbase.hpp"

#include <array>
#include <atomic>
#include <cmath>
#include <cstring>
#include <unordered_map>
#include <vector>
#include <mutex>
#include <algorithm>

namespace coop::enemies {

    namespace {

        // ------------------------------------------------------------------ shared helpers
        bool IsDead(StringId64 npc) { return DC::Call<"character-is-dead?">(npc) != 0; }

        // The partner puppet borrows an NPC spawner, so its name can match a real enemy on the
        // other machine. It is never synced in either direction.
        bool IsPuppet(StringId64 npc)
        {
            for (NetPlayer& p : NetPlayers::Remotes())
                if (p.npcSid == npc) return true;
            return false;
        }

        float g_clock = 0.0f;                              // seconds, advanced by Tick (also followers)
        std::unordered_map<StringId64, float> g_localHitAt;    // when our player last hurt it

        // M3.137: an enemy's place is worked out from its running animations every frame (exe+1D59650,
        // net-hooks' hk_UpdateRootLocator), so set-object-locator alone did not hold: self-test, methods
        // swapped every second on one enemy in a fight, ~700 frames each, distance from where it was put
        // a frame earlier: set-object-locator 1.4 m, with its animations' anchors moved along 0.6-1.3 m,
        // npc-teleport-to 0.008 m. An enemy that shows the host's animation gets the partner copy's
        // body guard instead (that step is skipped) and one teleport when its own AI takes over again.
        void HandBack(StringId64 npc)
        {
            const Transform t = LOCATOR::GET_TRANSFORM(npc);
            DC::Call<"npc-teleport-to">(npc, MEMORY::ALLOC_BOUND_FRAME(t.Position, t.Rotation));
        }

        // ------------------------------------------------------------------ damage / deaths
        // What this machine last knew about each enemy, so only real changes are sent and a
        // change received from the partner is not echoed back as our own.
        struct Known {
            float health = -1.0f;
            bool  dead = false;
        };
        std::unordered_map<StringId64, Known> g_known;
        float g_dmgAccum = 0.0f;
        constexpr float kDamageInterval = 1.0f / 30.0f;    // 30 Hz: a kill reaches the partner at most ~33 ms after it happens here

        // ---- M3.125: No Return enemy pairing (user, on "I don't know yet if the enemy waves match
        // closely enough for the enemy sync"). Every enemy message names the enemy; in the
        // campaign both games give an enemy the same name (its spawner's). No Return's waves are
        // spawned by the wave manager, which may name them differently on each PC. So the joined
        // player pairs each host enemy whose name does not exist here with our nearest unpaired
        // enemy (same seed -> same spawn points), within 5 m, from the host's alive list (every
        // 2 s). Messages from the host are translated to our enemy (MapIn), ours to the host's
        // name (MapOut). Empty outside No Return and on the host: names pass through unchanged.
        std::unordered_map<StringId64, StringId64> g_nrIn;     // the host's name -> our enemy
        std::unordered_map<StringId64, StringId64> g_nrOut;    // our enemy -> the host's name
        StringId64 MapIn(StringId64 hostNpc)
        {
            if (g_nrIn.empty()) return hostNpc;
            const auto it = g_nrIn.find(hostNpc);
            if (it != g_nrIn.end()) return it->second;
            // M3.137: our enemy of that name stands for ANOTHER host enemy: not this one (two host
            // enemies drove one copy, and a kill of the one killed the other's)
            return g_nrOut.count(hostNpc) ? 0 : hostNpc;
        }
        StringId64 MapOut(StringId64 ours)
        {
            if (g_nrOut.empty()) return ours;
            const auto it = g_nrOut.find(ours);
            if (it != g_nrOut.end()) return it->second;
            // M3.137: the host's enemy of this name is another one here: this one has no name there
            return g_nrIn.count(ours) ? 0 : ours;
        }
        // M3.137: a host enemy whose partner just died here is dead there a moment later: it gets no
        // new partner meanwhile (its kill, arriving late, then killed that one too).
        std::unordered_map<StringId64, float> g_nrDone;
        std::unordered_map<StringId64, float> g_hostSeen;      // when each host enemy was last listed alive

        void FlushDamage(std::vector<CoopEnemyEntry>& out)
        {
            for (CoopEnemyEntry& e : out) {
                e.npc = MapOut(e.npc);                             // M3.125
                if (e.dead && e.npc) g_nrDone[e.npc] = g_clock;    // M3.137
            }
            size_t i = 0;
            while (i < out.size()) {
                const size_t n = (std::min)(out.size() - i, static_cast<size_t>(kCoopEnemyPerEvent));
                net::session::SendEventRaw(NEVT_COOP_ENEMY, &out[i],
                    static_cast<uint8_t>(n * sizeof(CoopEnemyEntry)));
                i += n;
            }
            out.clear();
        }

        // A death from the partner: kill our copy through the engine's own damage path (the
        // same call Twelve Weeks uses for its death blow), so it ragdolls and counts as dead
        // for the level scripts. Falls back to zero health if the attack is refused.
        void StopRxEnemyAnim(const char* why);
        StringId64 g_rxAnimNpc = 0;
        StringId64 g_rvNpc = 0;          // partner side: the enemy posed by the partner's execution stream (below)

        void ApplyDeath(StringId64 npc)
        {
            if (npc == g_rxAnimNpc) StopRxEnemyAnim("the enemy is being killed");   // never replay onto a dying NPC
            if (npc == g_rvNpc) { NetClearRemoteVictimPose(); net::hooks::SetGuardedReplayEnemy(0); g_rvNpc = 0; }
            const uintptr_t target = static_cast<uintptr_t>(DcManager::LookupObject(npc));
            const uintptr_t player = static_cast<uintptr_t>(DcManager::LookupObject(SID("player")));
            bool killed = false;
            if (target && player) {
                uint64_t weapon = net::engine::GetPlayerWeaponId(player);
                if (!weapon) weapon = SID("pistol-beretta");
                net::engine::FireAttack(target, player, weapon, 0, 1.0e6f);
                killed = IsDead(npc) || ENTITY::GET_HEALTH(npc) <= 0.0f;   // the return value means nothing
            }
            // The attack is refused for many story NPCs; npc-die is the engine's own death (the
            // call Twelve Weeks' puppet death ladder falls back to), zero health the last resort.
            const char* how = "killed by attack";
            if (!killed) {
                ENTITY::SET_HEALTH(npc, 0.0f);
                DC::Call<"npc-die">(npc, 0ull, 0ull, 0ull, 0ull);
                killed = IsDead(npc);
                how = killed ? "npc-die" : "health set to 0 (npc-die did not take)";
            }
            TO1_LOG("[enemies] partner killed %016llX -> %s\n", static_cast<unsigned long long>(npc), how);
        }

        // ------------------------------------------------------------------ partner hit reactions
        // A partner's hit used to only lower our copy's health, so an enemy being meleed stood
        // still until the killing blow. Gunshots and arrows need nothing more: the partner's
        // puppet replays them here and the replayed bullet / arrow already makes the enemy
        // react (with 0 damage). Everything else -- melee, explosions, thrown items -- is
        // replayed through the engine's own damage path, from the partner's character, so the
        // enemy plays a real hit reaction and turns on them; then the exact health is set.
        std::array<float, kMaxNetPlayers> g_lastPartnerShot{};   // per slot, g_clock
        constexpr float kShotWindow = 0.75f;               // a hit this soon after a shot was the shot

        uintptr_t PuppetOf(uint8_t slot)
        {
            for (NetPlayer& p : NetPlayers::Remotes())
                if (p.netSlot == slot && p.npcSid && ENTITY::DOES_EXIST(p.npcSid))
                    return static_cast<uintptr_t>(DcManager::LookupObject(p.npcSid));
            return 0;
        }

        // `attacker` = who the enemy should react to (0: just a flinch).
        void ApplyHitWithReaction(StringId64 npc, float newHealth, uintptr_t attacker, const char* who)
        {
            const float local = ENTITY::GET_HEALTH(npc);
            const uintptr_t target = static_cast<uintptr_t>(DcManager::LookupObject(npc));
            const uintptr_t player = static_cast<uintptr_t>(DcManager::LookupObject(SID("player")));
            bool reacted = false;
            const char* how = "flinch";
            if (!attacker) attacker = player;              // no puppet: the hit comes from us
            if (target && attacker && player && local > 1.0f) {
                uint64_t weapon = net::engine::GetPlayerWeaponId(player);
                if (!weapon) weapon = SID("pistol-beretta");
                // small damage: enough for the hit reaction, never a kill even if difficulty
                // scales it up; the real health is set right after
                const float dmg = (std::max)((std::min)({ local - newHealth, 10.0f, (local - 1.0f) * 0.5f }), 0.5f);
                // Credited to our player (an attack from the partner's puppet -- an NPC that
                // borrowed an enemy spawner -- counts as friendly and is refused), placed at the
                // partner so the enemy reacts towards them. The dispatch's return value means
                // nothing: an attack landed if the health dropped. Melee first, bullet fallback.
                net::hooks::AllowReplayDamage(true);
                net::engine::FireAttackEx(target, player, attacker, weapon, dmg, 1);
                if (ENTITY::GET_HEALTH(npc) < local - 0.01f) { reacted = true; how = "melee hit reaction"; }
                else {
                    net::engine::FireAttackEx(target, player, attacker, weapon, dmg, 0);
                    if (ENTITY::GET_HEALTH(npc) < local - 0.01f) { reacted = true; how = "bullet hit reaction"; }
                }
                net::hooks::AllowReplayDamage(false);
            }
            if (!reacted) DC::Call<"npc-flinch">(npc);
            if (!IsDead(npc)) ENTITY::SET_HEALTH(npc, newHealth);
            TO1_LOG("[enemies] %s hit %016llX: %.1f -> %.1f, %s\n", who, static_cast<unsigned long long>(npc),
                local, newHealth, how);
        }

        // ------------------------------------------------------------------ melee reaction animations
        // SENDER: the enemy our melee hit landed on is captured on the anim engine's enemy channel
        // and streamed for kStreamSec after the newest hit (each hit extends it).
        constexpr float kStreamSec = 2.0f;
        // A finisher (stealth kill, execution) kills at once but the victim plays its half of the
        // paired animation for seconds. Its death is streamed too, for up to kFinisherSec after
        // the hit, and the kill is only reported to the partner once that stream ends (so the
        // partner's copy plays the same death instead of dropping at the first frame).
        constexpr float kFinisherSec = 5.0f;
        constexpr float kFinisherIdleStop = 0.5f;      // dead and no anim list for this long -> done
        StringId64 g_txAnimNpc = 0;
        float      g_txAnimUntil = 0.0f;
        float      g_txAnimHitAt = 0.0f;
        float      g_txAnimDeadSince = -1.0f;
        float      g_txAnimLastList = 0.0f;
        uint32_t   g_txAnimSeq = 0;
        int        g_txAnimPackets = 0;

        void StopTxEnemyAnim(const char* why)
        {
            if (!g_txAnimNpc) return;
            TO1_LOG("[enemy-anim] stop streaming %016llX (%s, %d packets)%s\n", static_cast<unsigned long long>(g_txAnimNpc), why, g_txAnimPackets,
                g_txAnimDeadSince >= 0.0f ? " -> its kill is reported now" : "");
            NetSetEnemyCaptureSource(0);
            g_txAnimNpc = 0;
            g_txAnimDeadSince = -1.0f;
        }

        // A dead enemy whose body has gone to ragdoll physics: its death animation is over.
        // (Ragdoll composite at obj+0x898 -> controller +0x140 -> "on" byte +0x44, as NetPlayer uses.)
        bool IsRagdolling(StringId64 npc)
        {
            const uintptr_t obj = static_cast<uintptr_t>(DcManager::LookupObject(npc));
            if (!obj) return false;
            __try {
                const uintptr_t comp = *reinterpret_cast<const uintptr_t*>(obj + 0x898);
                const uintptr_t ctrl = comp ? *reinterpret_cast<const uintptr_t*>(comp + 0x140) : 0;
                return ctrl && *reinterpret_cast<const uint8_t*>(ctrl + 0x44) != 0;
            }
            __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
        }

        // TickDamage holds back the kill of the enemy whose finisher death is still streaming.
        // (No longer used: holding the kill until the death animation ended made melee kills reach
        // the partner 0.5-1.8 s late. A kill is now sent the moment it happens, see below.)
        // ---- execution / stealth-grab victim (pose streaming)
        // ATTACKER: the enemy our execution hit killed. Its finished pose and placement go to the
        // partner ~30 times a second while it plays its half of the execution; its kill is held
        // until its body goes limp (or 6 s), so it does not drop dead at the start over there.
        StringId64 g_vpNpc = 0;
        float      g_vpStart = 0.0f, g_vpNext = 0.0f;
        uint32_t   g_vpSeq = 0;
        int        g_vpPackets = 0;
        // PARTNER: the enemy our copy of which is being posed (g_rvNpc is declared above)
        float      g_rvLast = 0.0f;
        float      g_rvPos[3] = {}, g_rvRot[4] = {};
        int        g_rvPackets = 0;
        uint8_t    g_rvSender = 0xFF;
        // M3.79: an enemy grabbing US (we are the defender of its melee attack) is streamed the
        // same way, so the partner sees it holding our copy -- but its kill is never held / sent
        // at the end (it is not our kill).
        bool       g_vpGrab = false;
        float      g_vpGrabOffSince = -1.0f;

        bool KillReportHeld(StringId64 npc) { return npc && npc == g_vpNpc && !g_vpGrab; }

        void TickTxEnemyAnim()
        {
            if (const uintptr_t victim = net::hooks::TakeLocalMeleeVictim()) {
                StringId64 hit = 0;
                for (StringId64 npc : FEDRA::GET_ALL_ENEMIES())
                    if (npc && static_cast<uintptr_t>(DcManager::LookupObject(npc)) == victim) { hit = npc; break; }
                if (hit && !IsPuppet(hit)) {
                    if (hit != g_txAnimNpc) {
                        StopTxEnemyAnim("a new melee target");
                        g_txAnimNpc = hit;
                        g_txAnimPackets = 0;
                        g_txAnimDeadSince = -1.0f;
                        g_txAnimLastList = g_clock;
                        NetSetEnemyCaptureSource(hit);
                        TO1_LOG("[enemy-anim] melee hit %016llX -> streaming its reaction\n", static_cast<unsigned long long>(hit));
                    }
                    g_txAnimUntil = g_clock + kStreamSec;
                    g_txAnimHitAt = g_clock;
                }
            }
            if (!g_txAnimNpc) return;
            if (g_clock > g_txAnimUntil) { StopTxEnemyAnim("reaction window over"); return; }
            if (!ENTITY::DOES_EXIST(g_txAnimNpc)) { StopTxEnemyAnim("gone"); return; }
            if (IsDead(g_txAnimNpc)) {
                const StringId64 npc = g_txAnimNpc;
                // An execution / stealth kill: the victim's pose is streamed (TickVictimPose) and
                // its kill follows when that ends.
                const uint64_t ex = net::hooks::LastLocalExecutionMs();
                if (ex && GetTickCount64() - ex < 1000 && net::session::IsRunning()) {
                    if (const uintptr_t obj = static_cast<uintptr_t>(DcManager::LookupObject(npc))) {
                        g_vpNpc = npc;
                        g_vpGrab = false;
                        g_vpStart = g_clock;
                        g_vpNext = 0.0f;
                        g_vpPackets = 0;
                        NetSetVictimCaptureObj(obj);
                        TO1_LOG("[victim] execution on %016llX -> streaming its pose, kill held until it goes limp\n", static_cast<unsigned long long>(npc));
                        StopTxEnemyAnim("execution: its pose is streamed instead");
                        return;
                    }
                }
                // Killed by our hit: tell the partner NOW (not on the next damage tick, and not
                // after the death animation), so it dies on their screen at the same moment.
                Known& k = g_known[npc];
                if (!k.dead) {
                    std::vector<CoopEnemyEntry> kill{ { npc, 0.0f, 1 } };
                    FlushDamage(kill);
                    k.dead = true;
                    k.health = 0.0f;
                    TO1_LOG("[enemies] local kill %016llX (our melee hit) -> sent at once\n", static_cast<unsigned long long>(npc));
                }
                StopTxEnemyAnim("killed by the hit");
                return;
            }

            static CoopEnemyAnimPayload pkt;
            uint32_t skelId = 0;
            const size_t room = kCoopEnemyAnimMaxWire - kCoopEnemyAnimHeader;
            const uint16_t bits = NetGetEnemyAnimCmdsRaw(pkt.data, static_cast<uint16_t>(room), &skelId);
            if (!bits || !skelId) return;
            g_txAnimLastList = g_clock;
            pkt.npc = MapOut(g_txAnimNpc);
            {
                const Transform t = LOCATOR::GET_TRANSFORM(g_txAnimNpc);
                pkt.pos[0] = t.Position.x; pkt.pos[1] = t.Position.y; pkt.pos[2] = t.Position.z;
                pkt.rot[0] = t.Rotation.x; pkt.rot[1] = t.Rotation.y; pkt.rot[2] = t.Rotation.z; pkt.rot[3] = t.Rotation.w;
            }
            pkt.seq = ++g_txAnimSeq;
            pkt.skelId = skelId;
            pkt.sendMs = NetAnimClockMs();
            NetGetObjectSpine(g_txAnimNpc, pkt.spine);
            pkt.bits = bits;
            net::session::SendCoopEnemyAnim(&pkt, kCoopEnemyAnimHeader + (bits + 7u) / 8u);
            ++g_txAnimPackets;
        }

        // RECEIVER: replay slot kRxAnimSlot (never a real player's slot in a 2-player game) on
        // our copy of the enemy, with that enemy's own rig; released kRxTimeout after the
        // stream stops, or before the enemy is killed here.
        constexpr int   kRxAnimSlot = kMaxNetPlayers - 1;
        constexpr float kRxTimeout = 0.4f;
        float g_rxAnimLast = 0.0f;
        int   g_rxAnimLists = 0;
        bool  g_rxHavePlace = false;
        uint8_t g_rxSender = 0xFF;
        float   g_rxNextPosLog = 0.0f;
        float g_rxPos[3] = {}, g_rxRot[4] = {};

        // M3.79 (finishers / grabs did not line up): a streamed enemy was put at its spot in the
        // attacker's game, but the attacker's copy here stands a little elsewhere. Now it is placed
        // RELATIVE to that copy: its offset from the attacker there (the attacker's latest state
        // packet), turned by the difference in facing, applied to the copy here. False = the
        // enemy is not right next to the attacker (> 4 m): keep the absolute spot.
        bool RelToPartner(uint8_t sender, const float* ePos, const float* eRot, float* outPos, float* outRot)
        {
            auto yawOf = [](float x, float y, float z, float w) { return std::atan2(2.0f * (w * y + x * z), 1.0f - 2.0f * (y * y + x * x)); };
            for (NetPlayer& p : NetPlayers::Remotes()) {
                if (p.netSlot != sender || !p.npcSid || !ENTITY::DOES_EXIST(p.npcSid)) continue;
                const PlayerNetState& st = p.stateNew;
                const float off[3] = { ePos[0] - st.posX, ePos[1] - st.posY, ePos[2] - st.posZ };
                if (!std::isfinite(off[0] + off[1] + off[2]) || off[0] * off[0] + off[2] * off[2] > 16.0f || std::fabs(off[1]) > 3.0f) return false;
                const Transform t = LOCATOR::GET_TRANSFORM(p.npcSid);
                const float d = yawOf(t.Rotation.x, t.Rotation.y, t.Rotation.z, t.Rotation.w) - yawOf(st.rotX, st.rotY, st.rotZ, st.rotW);
                if (!std::isfinite(d)) return false;
                const float c = std::cos(d), s = std::sin(d);
                outPos[0] = t.Position.x + off[0] * c + off[2] * s;
                outPos[1] = t.Position.y + off[1];
                outPos[2] = t.Position.z - off[0] * s + off[2] * c;
                const float hy = std::sin(d * 0.5f), hw = std::cos(d * 0.5f);   // yaw(d) * the enemy's rotation
                outRot[0] = hw * eRot[0] + hy * eRot[2];
                outRot[1] = hw * eRot[1] + hy * eRot[3];
                outRot[2] = hw * eRot[2] - hy * eRot[0];
                outRot[3] = hw * eRot[3] - hy * eRot[1];
                return true;
            }
            return false;
        }

        void LogRelPlace(const char* what, StringId64 npc, const float* absPos, const float* relPos)
        {
            const float dx = relPos[0] - absPos[0], dy = relPos[1] - absPos[1], dz = relPos[2] - absPos[2];
            TO1_LOG("[%s] %016llX placed next to the partner's copy here (%.2f m from its spot in their game)\n",
                what, static_cast<unsigned long long>(npc), std::sqrt(dx * dx + dy * dy + dz * dz));
        }

        void StopRxEnemyAnim(const char* why)
        {
            if (!g_rxAnimNpc) return;
            net::hooks::SetGuardedReplayEnemy(0);
            NetClearRemoteAnim(kRxAnimSlot, true);
            NetClearSlotOwnRig(kRxAnimSlot);
            NetSetSlotStreamAlive(kRxAnimSlot, false);
            TO1_LOG("[enemy-anim] stop replaying %016llX (%s, %d lists)\n", static_cast<unsigned long long>(g_rxAnimNpc), why, g_rxAnimLists);
            g_rxAnimNpc = 0;
        }

        void TickRxEnemyAnim()
        {
            if (!g_rxAnimNpc) return;
            if (!ENTITY::DOES_EXIST(g_rxAnimNpc)) { StopRxEnemyAnim("gone"); return; }
            if (IsDead(g_rxAnimNpc)) { StopRxEnemyAnim("dead"); return; }
            if (g_clock - g_rxAnimLast > kRxTimeout) { StopRxEnemyAnim("stream ended"); return; }
            // Diagnostics (finisher sync): the partner's copy vs the enemy here, twice a second.
            if (g_rxHavePlace && g_clock >= g_rxNextPosLog) {
                g_rxNextPosLog = g_clock + 0.5f;
                StringId64 mate = 0;
                for (NetPlayer& p : NetPlayers::Remotes()) if (p.netSlot == g_rxSender && p.npcSid) mate = p.npcSid;
                const Transform te = LOCATOR::GET_TRANSFORM(g_rxAnimNpc);
                const float ex = te.Position.x - g_rxPos[0], ez = te.Position.z - g_rxPos[2];
                if (mate && ENTITY::DOES_EXIST(mate)) {
                    const Transform tm = LOCATOR::GET_TRANSFORM(mate);
                    const float dx = g_rxPos[0] - tm.Position.x, dz = g_rxPos[2] - tm.Position.z;
                    TO1_LOG("[enemy-anim]   sync: enemy held %.2f m from the partner's copy (copy at %.2f %.2f %.2f) | enemy %.2f m off the sender's spot\n",
                        std::sqrt(dx * dx + dz * dz), tm.Position.x, tm.Position.y, tm.Position.z, std::sqrt(ex * ex + ez * ez));
                }
            }
            // placed where the sender's enemy is (a finisher pulls the victim next to the attacker),
            // with the partner-copy body guards so the engine does not move it back
            if (g_rxHavePlace) net::hooks::SetGuardedReplayEnemy(static_cast<uintptr_t>(DcManager::LookupObject(g_rxAnimNpc)));
            if (g_rxHavePlace) {
                float pp[3], pr[4];
                const bool rel = RelToPartner(g_rxSender, g_rxPos, g_rxRot, pp, pr);
                static StringId64 s_logged = 0;
                if (rel && s_logged != g_rxAnimNpc) { s_logged = g_rxAnimNpc; LogRelPlace("enemy-anim", g_rxAnimNpc, g_rxPos, pp); }
                const float* P = rel ? pp : g_rxPos;
                const float* R = rel ? pr : g_rxRot;
                LOCATOR::SET_OBJECT_LOCATOR(g_rxAnimNpc, MEMORY::ALLOC_BOUND_FRAME(
                    Vector3{ P[0], P[1], P[2] }, Quaternion{ R[0], R[1], R[2], R[3] }));
            }
        }

        void TickDamage(float dt)
        {
            g_dmgAccum += dt;
            if (g_dmgAccum < kDamageInterval) return;
            g_dmgAccum = 0.0f;

            std::vector<CoopEnemyEntry> changes;
            std::vector<StringId64> seen;
            for (StringId64 npc : FEDRA::GET_ALL_ENEMIES()) {
                if (!npc || IsPuppet(npc) || !ENTITY::DOES_EXIST(npc)) continue;
                seen.push_back(npc);
                const float h = ENTITY::GET_HEALTH(npc);
                const bool dead = IsDead(npc);

                auto it = g_known.find(npc);
                if (it == g_known.end()) { g_known[npc] = { h, dead }; continue; }   // first sight
                Known& k = it->second;
                const bool newlyDead = dead && !k.dead;
                if (newlyDead && KillReportHeld(npc)) continue;   // its finisher death is still streaming
                const bool hurt = !dead && k.health >= 0.0f && h < k.health - 0.01f;
                if (newlyDead || hurt) {
                    g_localHitAt[npc] = g_clock;                       // M3.137
                    changes.push_back({ npc, h, static_cast<uint8_t>(dead ? 1 : 0) });
                    TO1_LOG("[enemies] local %s %016llX: %.1f -> %.1f\n", newlyDead ? "kill" : "hit",
                        static_cast<unsigned long long>(npc), k.health, h);
                }
                k.health = h;
                k.dead = dead;
            }

            // A killed enemy leaves all-enemy-npcs right away, so it is usually never seen above
            // in a dead state. Every enemy we knew alive that is no longer listed is checked
            // directly: still there and dead (or at 0 health) -> that is a kill to report.
            for (auto& [npc, k] : g_known) {
                if (k.dead || std::find(seen.begin(), seen.end(), npc) != seen.end()) continue;
                if (KillReportHeld(npc)) continue;                // reported when its finisher stream ends
                if (!ENTITY::DOES_EXIST(npc)) continue;            // despawned by a script: not a kill
                if (IsDead(npc) || ENTITY::GET_HEALTH(npc) <= 0.0f) {
                    changes.push_back({ npc, 0.0f, 1 });
                    TO1_LOG("[enemies] local kill %016llX (left the enemy list dead)\n", static_cast<unsigned long long>(npc));
                    k.dead = true;
                    k.health = 0.0f;
                }
            }
            if (!changes.empty()) FlushDamage(changes);
        }

        // ------------------------------------------------------------------ host: positions out
        float g_posAccum = 0.0f;
        constexpr float kPositionInterval = 1.0f / 15.0f;  // 15 Hz

        float YawOf(const Quaternion& q)
        {
            return std::atan2(2.0f * (q.w * q.y + q.x * q.z), 1.0f - 2.0f * (q.y * q.y + q.x * q.x));
        }

        // M3.76: npc-has-weapon-in-hand?(npc) (exe+63DAC0: reads the npc argument, true when its
        // vtable[0xD40] weapon getter returns one). Cached for 0.5 s per enemy.
        bool WeaponInHand(StringId64 npc)
        {
            struct C { float at; bool armed; };
            static std::unordered_map<StringId64, C> s_cache;
            auto it = s_cache.find(npc);
            if (it != s_cache.end() && g_clock - it->second.at < 0.5f) return it->second.armed;
            if (s_cache.size() > 256) s_cache.clear();
            const bool armed = DC::Call<"npc-has-weapon-in-hand?">(npc) != 0;
            s_cache[npc] = { g_clock, armed };
            return armed;
        }

        // M3.137: who each enemy here is fighting (5 times a second). bit0 in combat, bit1 with our
        // player, bit2 with the partner's copy.
        std::unordered_map<StringId64, uint8_t> g_fight;
        std::unordered_map<StringId64, float> g_firstSeen;     // when each living enemy was first seen here
        StringId64 g_testMate = 0;                         // self-test: this character stands in for the partner's copy
        StringId64 PartnerCopy()
        {
            if (g_testMate) return g_testMate;
            for (NetPlayer& p : NetPlayers::Remotes()) if (p.spawned && p.npcSid && ENTITY::DOES_EXIST(p.npcSid)) return p.npcSid;
            return 0;
        }
        void ScanFights()
        {
            static float s_next = 0.0f;
            if (g_clock < s_next && s_next - g_clock < 1.0f) return;
            s_next = g_clock + 0.2f;
            const StringId64 mate = PartnerCopy();
            g_fight.clear();
            std::unordered_map<StringId64, float> seen;
            for (StringId64 npc : FEDRA::GET_ALL_ENEMIES()) {
                if (!npc || IsPuppet(npc) || !ENTITY::DOES_EXIST(npc) || IsDead(npc)) continue;
                const auto fs = g_firstSeen.find(npc);
                seen[npc] = fs != g_firstSeen.end() ? fs->second : g_clock;
                uint8_t f = 0;
                if (DC::Call<"npc-in-combat?">(npc) & 0xFF) {
                    f = 1;
                    const uint64_t tgt = DC::Call<"npc-get-target-entity-object">(npc);
                    if (tgt == SID("player")) f |= 2;
                    else if (mate && tgt == mate) f |= 4;
                }
                g_fight[npc] = f;
            }
            g_firstSeen.swap(seen);
        }
        uint8_t FightOf(StringId64 npc) { const auto it = g_fight.find(npc); return it != g_fight.end() ? it->second : 0; }

        void TickHostPositions(float dt)
        {
            ScanFights();
            g_posAccum += dt;
            if (g_posAccum < kPositionInterval) return;
            g_posAccum = 0.0f;

            const Vector3 me = LOCATOR::GET_TRANSFORM(SID("player")).Position;
            struct Item { float d2; CoopEnemyState s; };
            std::vector<Item> items;
            for (StringId64 npc : FEDRA::GET_ALL_ENEMIES()) {
                if (!npc || IsPuppet(npc) || !ENTITY::DOES_EXIST(npc)) continue;
                const Transform t = LOCATOR::GET_TRANSFORM(npc);
                if (!std::isfinite(t.Position.x) || !std::isfinite(t.Position.y) || !std::isfinite(t.Position.z)) continue;
                CoopEnemyState s{};
                s.npc = npc;
                s.pos[0] = t.Position.x; s.pos[1] = t.Position.y; s.pos[2] = t.Position.z;
                s.yaw = YawOf(t.Rotation);
                s.flags = IsDead(npc) ? 1 : 0;
                if (!(s.flags & 1) && WeaponInHand(npc)) s.flags |= 2;   // M3.76: bit1 = gun in hand
                if (const uint8_t fight = FightOf(npc)) s.flags |= static_cast<uint8_t>(((fight & 2) ? 4 : 0) | 8);   // M3.137
                const float dx = t.Position.x - me.x, dy = t.Position.y - me.y, dz = t.Position.z - me.z;
                items.push_back({ dx * dx + dy * dy + dz * dz, s });
            }
            if (items.empty()) return;
            std::sort(items.begin(), items.end(), [](const Item& a, const Item& b) { return a.d2 < b.d2; });

            static CoopEnemiesPayload p;
            p.count = static_cast<uint16_t>((std::min)(items.size(), static_cast<size_t>(kMaxCoopEnemyStates)));
            for (uint16_t i = 0; i < p.count; ++i) p.enemies[i] = items[i].s;
            net::session::SendCoopEnemies(&p, offsetof(CoopEnemiesPayload, enemies) + p.count * sizeof(CoopEnemyState));
        }

        // ------------------------------------------------------------------ partner: followers
        struct Follower {
            float targetPos[3] = {};
            float targetYaw = 0.0f;
            bool  haveTarget = false;
            float hostSpeed = 0.0f;                        // m/s of the host's enemy (horizontal)
            bool  aiOff = false;
            float lastSeen = 0.0f;                         // g_clock of the last host update
            float lastCmdGoal[3] = {};                     // last npc-move-to goal / speed mode
            int   lastCmdMode = -1;
            float lastCmdAt = -100.0f;
            float lastTurnAt = -100.0f;
            int   leashTries = 0;                          // leash removal attempts (see DropLeash), -1 = done
            float leashNext = 0.0f;
            uintptr_t proc = 0;                            // the copy's game object (a reload replaces it)
            float lastReplaced = -100.0f;
            bool  hostArmed = false;                       // M3.76: the host's enemy has its gun in hand
            float weaponNext = 0.0f;                       // next gun check (once a second)
            int   weaponUps = 0;                           // npc-weapon-up calls on this copy
            float weaponUpAt = -100.0f;
            float hostVel[2] = {};                         // M3.96: the host enemy's velocity (x, z), smoothed
            float prevPos[3] = {};                         // our copy's position last frame
            bool  havePrev = false;
            float localSpeed = 0.0f;                       // our copy's own speed (horizontal), smoothed
            // M3.137: the host's animation on our copy while it fights the host (TickLed)
            uint8_t hostFight = 0;                         // 0 not fighting, 1 fights the host, 2 fights somebody else (us)
            bool  led = false;
            float ledBlockedAt = -100.0f;                  // the last moment it had to be left to its own AI
            float ledPos[3] = {}, ledYaw = 0.0f;
            const char* ledWhy = "";
            int   ledK = -1;
            bool  catchUp = false;                         // too far off on screen: led until it is back
            StringId64 prefer = 0;                         // the target we asked its AI to prefer
            float preferAt = -100.0f;
        };
        std::unordered_map<StringId64, Follower> g_followers;
        constexpr float kFollowerTimeout = 3.0f;           // not in the host's list for 3 s -> leave it alone

        // Process pointers of the followers. Used by the co-op bullet-impact hook (a follower's
        // copied shots must not hurt anyone here). Followers are no longer pinned by the
        // root-locator guard: they walk with their own locomotion now.
        constexpr int kMaxFollowerPtrs = 64;
        std::atomic<uintptr_t> g_followerPtrs[kMaxFollowerPtrs];

        void PublishFollowerPtrs()
        {
            int i = 0;
            for (auto& [sid, f] : g_followers) {
                if (i >= kMaxFollowerPtrs) break;
                if (!f.aiOff) continue;
                const uintptr_t ptr = static_cast<uintptr_t>(DcManager::LookupObject(sid));
                if (ptr) g_followerPtrs[i++].store(ptr, std::memory_order_relaxed);
            }
            for (; i < kMaxFollowerPtrs; ++i) g_followerPtrs[i].store(0, std::memory_order_relaxed);
        }

        // Dogs (npc-*-dog-*): faster than the walk / run / sprint the copy can be steered with, so
        // an unstreamed dog copy fell 4 m behind and snapped forward over and over. Known by name.
        bool IsDog(StringId64 npc)
        {
            static std::unordered_map<StringId64, bool> s_cache;
            auto it = s_cache.find(npc);
            if (it != s_cache.end()) return it->second;
            const char* n = NdGameSdk::Sidbase::g_bSidbaseAvailable ? NdGameSdk::Sidbase::StringIdToStringInternal(npc) : nullptr;
            // npc-res-dog-on-leash-N is a dog; npc-res-human-with-dog-N is its handler
            const bool dog = n && std::strstr(n, "dog") != nullptr && std::strstr(n, "human") == nullptr;
            s_cache[npc] = dog;
            return dog;
        }

        // ------------------------------------------------------------------ leashes
        // A leashed dog and its handler share a leash rope. On the host the handler lets the dog
        // go when the fight starts; our copies have their AI off, so ours never does, and the rope
        // stretched across the street while the dog (placed where the host's dog is) attacked
        // (M3.66 screenshots). So the joined player's copies drop their leash: exactly what the
        // game's own natives do (read out of tlou-ii.exe, M3.67):
        //   set-npc-leash-killed-when-not-attached (exe+64FF10): character -> class check
        //     (type id at exe+3DB0E28), leash handle at +0x7708 {object*, pid}, object+8 = the leash
        //     process (its pid at +0x94 must match) -> leash+0x32 = 1, leash+0x122B = flag;
        //   detach-leash (exe+62A470): leash -> class check (type id at exe+3D4F8C8) ->
        //     clear bit 2 of leash+0x1228 ("attached").
        // Every read is checked (class bits, pid), so a character without a leash is left alone.
        constexpr uintptr_t kRvaCharacterClassId = 0x3DB0E28;
        constexpr uintptr_t kRvaLeashClassId     = 0x3D4F8C8;
        // M3.71 test: the two flags alone left the rope attached at both ends -- the leash only
        // removes itself on its "not attached" branch. What it calls there is the engine's
        // generic process kill (exe+1341470, 40+ callers: void(Process*)), so the copy's leash is
        // killed directly with it (after the same class / pid checks).
        constexpr uintptr_t kRvaKillProcess      = 0x1341470;
        using KillProcessFn = void(__fastcall*)(uintptr_t);

        bool IsOfClass(uintptr_t obj, uintptr_t classIdRva)
        {
            __try {
                const uint32_t id = *reinterpret_cast<const uint32_t*>(g_base + classIdRva);
                const uintptr_t table = *reinterpret_cast<const uintptr_t*>(obj + 0x40);
                if (!table || id > 4096) return false;
                const uint64_t bits = *reinterpret_cast<const uint64_t*>(table + 0x28 + (id >> 6) * 8);
                return ((bits >> (id & 63)) & 1) != 0;
            }
            __except (EXCEPTION_EXECUTE_HANDLER) { return false; }
        }

        // 1 = leash dropped, 0 = this character has no leash, -1 = could not read it (try later)
        int DropLeashOf(uintptr_t ch)
        {
            if (!ch || !IsOfClass(ch, kRvaCharacterClassId)) return -1;
            uintptr_t leash = 0;
            __try {
                const uintptr_t hobj = *reinterpret_cast<const uintptr_t*>(ch + 0x7708);
                const uint32_t  hpid = *reinterpret_cast<const uint32_t*>(ch + 0x7708 + 8);
                if (!hobj || !hpid) return 0;
                leash = *reinterpret_cast<const uintptr_t*>(hobj + 8);
                if (!leash || *reinterpret_cast<const uint32_t*>(leash + 0x94) != hpid) return 0;
            }
            __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
            if (!IsOfClass(leash, kRvaLeashClassId)) return 0;
            __try {
                *reinterpret_cast<volatile uint8_t*>(leash + 0x32) = 1;        // as set-npc-leash-killed-when-not-attached
                *reinterpret_cast<volatile uint8_t*>(leash + 0x122B) = 1;      // killed when not attached
                *reinterpret_cast<volatile uint8_t*>(leash + 0x1228) &= static_cast<uint8_t>(~0x04u);   // as detach-leash
            }
            __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
            __try { reinterpret_cast<KillProcessFn>(g_base + kRvaKillProcess)(leash); }
            __except (EXCEPTION_EXECUTE_HANDLER) { return -1; }
            return 1;
        }

        // Guest: try a few times (the leash may be spawned a moment after its character).
        void DropLeash(StringId64 npc, int& tries)
        {
            if (tries < 0 || tries >= 5) return;
            const int r = DropLeashOf(static_cast<uintptr_t>(DcManager::LookupObject(npc)));
            if (r == 1) {
                TO1_LOG("[leash] %016llX: leash removed from our copy (leash process killed)\n",
                    static_cast<unsigned long long>(npc));
                tries = -1;                                // done
            }
            else ++tries;
        }

        // Switch the enemy's own brain off: from now on the host's copy decides what it does.
        void TakeOver(StringId64 npc)
        {
            DC::Call<"npc-set-script-mode">(npc, 0x2, 0x1);   // same inert mode the partner puppet uses
            DC::Call<"npc-set-blind">(npc, 1ull);
            DC::Call<"npc-set-deaf">(npc, 1ull);
            TO1_LOG("[enemies] following the host's %016llX\n", static_cast<unsigned long long>(npc));
        }

        float WrapAngle(float a)
        {
            while (a > 3.14159265f) a -= 6.28318531f;
            while (a < -3.14159265f) a += 6.28318531f;
            return a;
        }

        Quaternion YawQuat(float yaw) { return Quaternion{ 0.0f, std::sin(yaw * 0.5f), 0.0f, std::cos(yaw * 0.5f) }; }

        float Dist3(const float* a, const float* b)
        {
            const float dx = a[0] - b[0], dy = a[1] - b[1], dz = a[2] - b[2];
            return std::sqrt(dx * dx + dy * dy + dz * dz);
        }

        // Enemy animation sync. npc-move-to(npc, location, speed, 0, 0, 0, 0, 0) walks a scripted
        // NPC there with its own locomotion -- speed 0 walk, 1 run, 2 sprint (measured with the
        // F11 sweep: 2.2 / 5.3 / 5.9 m in 3 s; 3 is refused). So the copy is told where the host's
        // enemy is going at the host's pace and animates itself; it is only snapped there when it
        // falls more than 4 m behind, and turned on the spot to the host's facing when standing.
        constexpr float kSnapDistance = 4.0f;          // (no longer a snap: see kGlideDistance)
        // M3.73 (enemies teleported a lot on the joined player's screen): a copy more than 4 m
        // behind was teleported, and a lagging copy jumped when its pose stream started. Now
        // a copy more than kGlideDistance off glides there fast (no pop); only past
        // kTeleportDistance (a respawn, a load) does it still jump.
        constexpr float kGlideDistance = 2.5f;
        constexpr float kTeleportDistance = 15.0f;

        // Move `cur` toward `to` by at most `step` metres; true when it arrived.
        bool StepToward(float* cur, const float* to, float step)
        {
            const float d = Dist3(cur, to);
            if (d <= step || d < 1.0e-4f) { memcpy(cur, to, sizeof(float) * 3); return true; }
            for (int i = 0; i < 3; ++i) cur[i] += (to[i] - cur[i]) * (step / d);
            return false;
        }

        bool IsCombatReplayed(StringId64 npc);   // combat animation streaming (below)

        // M3.78 enemies=local (joined player): the enemy keeps its own AI -- it moves, aims, holds
        // its gun and fights like single player. Only kept near the host enemy's spot: when it is
        // more than kPullDistance away and NOT on our screen, it is put there (npc-teleport-to)
        // where nobody sees the jump. Past kPullAlways it goes even when on screen (a load, a
        // respawn). At most once every kPullEvery per enemy.
        // M3.96 (the enemies drifted apart a little): the copy keeps its own AI, but it is kept
        // much closer to the host enemy's spot:
        //  - the goal is where the host's enemy is NOW: its last report moved on by its velocity
        //    for the time since (+ ~0.1 s on the way), at most 0.4 s ahead;
        //  - while the copy walks or runs it is slid toward that goal every frame, at most 35% of
        //    its own pace (1.6 m/s max), so it blends into its own movement -- not while it is in
        //    a melee move (a grab must stay where it is);
        //  - when it is more than kHiddenSnap off and neither end is on our screen it is put there
        //    (once a second at most); past kPullAlways it goes even on screen (a load, a respawn).
        // M3.126 (tighter): slides from 0.3 m off at 60% of its pace (2.5 m/s max), a bigger gap
        // (> 1.5 m) is closed at 0.8x the gap per second (4 m/s max) even on screen, a standing
        // copy is slid too (0.5 m/s, 1.2 m/s off screen), and the off-screen move starts at
        // 1.5 m, every 0.5 s at most.
        constexpr float kNudgeFrom = 0.3f, kHiddenSnap = 1.5f, kPullAlways = 25.0f, kSnapEvery = 0.5f;
        constexpr float kNudgeShare = 0.6f, kNudgeMax = 2.5f;
        constexpr float kGapFrom = 1.5f, kGapRate = 0.8f, kGapMax = 4.0f;
        constexpr float kStandSlide = 0.5f, kStandSlideHidden = 1.2f;
        // drift numbers for the log, every 10 s
        float g_driftSum = 0.0f, g_driftMax = 0.0f;
        int   g_driftN = 0, g_nudgeFrames = 0, g_hiddenMoves = 0, g_farMoves = 0;
        float g_nextDriftLog = 0.0f;

        bool CameraSees(const float* p)
        {
            const uintptr_t camLoc = CAMERA::GET_CAMERA_LOCATOR();
            if (!camLoc) return false;
            const Vector3 cp = LOCATOR::GET_LOCATOR_POSITION(camLoc);
            const Quaternion q = LOCATOR::GET_LOCATOR_ROTATION(camLoc);
            const float fw[3] = { 2.0f * (q.x * q.z + q.w * q.y), 2.0f * (q.y * q.z - q.w * q.x), 1.0f - 2.0f * (q.x * q.x + q.y * q.y) };
            const float v[3] = { p[0] - cp.x, p[1] + 1.0f - cp.y, p[2] - cp.z };
            const float d = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
            return d < 2.0f || (d < 80.0f && (v[0] * fw[0] + v[1] * fw[1] + v[2] * fw[2]) / d > 0.45f);
        }

        std::unordered_map<StringId64, float> g_settled;       // M3.137: the life (first seen at) already put at the host's spot

        // M3.137 (user: "work more on enemy syncing", "also work on animation sync"). With their own AI
        // the copies fight and move by themselves, so an enemy fighting the HOST did something else on
        // the joined player's screen. The host streams the finished pose of the enemies near / on the
        // screen of the joined player anyway (TickCombatStream), so now:
        //  - it does not fight our player (the host's enemy fights the host, or nobody): our copy shows
        //    the host's pose at the host's place. Its own AI goes on underneath;
        //  - it fights our player, stands close to us, is in a melee with us, or we just hit it: its own
        //    AI and animation, at once (faded over 0.18 s), only pulled to the host's spot as before;
        //  - both games' enemies prefer the same target (npc-prefer-target), as decided by the host's.
        constexpr float kLedNear = 2.5f, kLedNearOut = 3.5f, kLedAfterHit = 2.0f, kLedWait = 0.4f;
        int g_ledFrames = 0;
        bool g_testForce = false;                              // self-test only
        std::unordered_map<StringId64, float> g_hostMeleeAt;   // the host's melee is hitting it (OnEnemyAnim)

        int StreamOf(StringId64 npc);              // combat animation streaming (below)
        float StreamAge(int k);

        void TickPrefer(StringId64 npc, Follower& f)
        {
            const StringId64 want = f.hostFight == 1 ? PartnerCopy() : (f.hostFight == 2 ? SID("player") : 0);
            if (want == f.prefer && (!want || g_clock - f.preferAt < 3.0f)) return;
            if (g_clock - f.preferAt < 0.5f) return;
            const bool changed = want != f.prefer;
            f.prefer = want; f.preferAt = g_clock;
            DC::Call<"npc-prefer-target">(npc, want);
            static int s_logs = 0;
            if (changed && (++s_logs <= 30 || s_logs % 100 == 0))
                TO1_LOG("[enemies] %016llX fights %s in the host's game -> prefers %s here (#%d)\n", static_cast<unsigned long long>(npc),
                    f.hostFight == 1 ? "the host" : f.hostFight == 2 ? "us" : "nobody",
                    want == SID("player") ? "us" : want ? "the host's character" : "nobody", s_logs);
        }

        // M3.140: an enemy the partner is in a melee with fights the partner here too. It kept attacking
        // us (M3.138 test, 83C431D1F701BE21: three punches from the friend, target still the host):
        // only the guest's game followed the other one's targets, and the partner's hits are replayed
        // as OUR hits (enemies ignore hits from the copy), which makes us the attacker each time.
        // npc-force-target pins it (prefer is only a hint) and 0 lets go; an open swing at us is
        // stopped. Our own hit frees it at once.
        std::unordered_map<StringId64, float> g_mateMeleeAt;   // the partner's newest melee contact with it
        struct MateFight { float since = 0.0f, nextForce = 0.0f; StringId64 mate = 0; int frames = 0, onUs = 0, onMate = 0, stopped = 0; };
        std::unordered_map<StringId64, MateFight> g_mateFights;
        constexpr float kMateMeleeSec = 3.0f;
        int g_mateMode = 3;                                // self-test: 0 nothing, 1 prefer, 2 force, 3 force + stop the swing

        void MateMelee(StringId64 npc) { if (npc) g_mateMeleeAt[npc] = g_clock; }

        void TickMateFights()
        {
            const StringId64 mate = PartnerCopy();
            for (auto& [npc, at] : g_mateMeleeAt) {
                if (g_clock - at > kMateMeleeSec || g_mateFights.count(npc)) continue;
                MateFight m; m.since = g_clock;
                g_mateFights.emplace(npc, m);
            }
            for (auto it = g_mateFights.begin(); it != g_mateFights.end();) {
                const StringId64 npc = it->first;
                MateFight& m = it->second;
                const auto at = g_mateMeleeAt.find(npc);
                const auto ours = g_localHitAt.find(npc);
                const bool exists = ENTITY::DOES_EXIST(npc) && !IsDead(npc);
                const char* over = !exists ? "gone or dead" : !mate ? "no partner here"
                    : at == g_mateMeleeAt.end() || g_clock - at->second > kMateMeleeSec ? "their melee ended"
                    : ours != g_localHitAt.end() && ours->second > at->second ? "we hit it" : nullptr;
                if (over) {
                    if (exists && g_mateMode >= 2) DC::Call<"npc-force-target">(npc, 0ull);
                    if (exists && g_mateMode == 1) DC::Call<"npc-prefer-target">(npc, 0ull);
                    static int s_logs = 0;
                    if (++s_logs <= 60 || s_logs % 50 == 0)
                        TO1_LOG("[mate-melee] %016llX: over (%s) after %.1f s | its target: the friend %d, us %d of %d frames | %d swings at us stopped\n",
                            static_cast<unsigned long long>(npc), over, g_clock - m.since, m.onMate, m.onUs, m.frames, m.stopped);
                    if (at != g_mateMeleeAt.end()) g_mateMeleeAt.erase(at);
                    it = g_mateFights.erase(it);
                    continue;
                }
                const uint64_t tgt = DC::Call<"npc-get-target-entity-object">(npc);
                ++m.frames;
                if (tgt == SID("player")) ++m.onUs; else if (tgt == mate) ++m.onMate;
                if (m.mate != mate || g_clock >= m.nextForce) {
                    m.mate = mate; m.nextForce = g_clock + 0.5f;
                    if (g_mateMode >= 2) DC::Call<"npc-force-target">(npc, mate);
                    else if (g_mateMode == 1) DC::Call<"npc-prefer-target">(npc, mate);
                    // (never out of a grab or a finisher: those are played by both characters)
                    if (g_mateMode == 3 && (DC::Call<"character-in-unsynced-melee-attack-as-attacker?">(npc) & 0xFF) &&
                        (DC::Call<"character-in-melee-attack-of-other-character?">(npc, SID("player")) & 0xFF)) {
                        DC::Call<"npc-abort-melee-action">(npc);
                        ++m.stopped;
                    }
                }
                ++it;
            }
        }

        // True = posed and placed from the host this frame.
        bool TickLed(StringId64 npc, Follower& f, float dt)
        {
            const int k = StreamOf(npc);
            const Transform t = LOCATOR::GET_TRANSFORM(npc);
            const Vector3 me = LOCATOR::GET_TRANSFORM(SID("player")).Position;
            const float mx = t.Position.x - me.x, my = t.Position.y - me.y, mz = t.Position.z - me.z;
            const float nearR = f.led ? kLedNear : kLedNearOut;
            const auto hit = g_localHitAt.find(npc);
            const uint8_t fight = FightOf(npc);
            const char* why = nullptr;
            // the host is punching it: that reaction is worth seeing whoever it fights
            const float gapX = t.Position.x - f.targetPos[0], gapZ = t.Position.z - f.targetPos[2], gap2 = gapX * gapX + gapZ * gapZ;
            if (gap2 > 2.0f * 2.0f) f.catchUp = true;
            else if (gap2 < 0.4f * 0.4f) f.catchUp = false;
            const auto pm = g_hostMeleeAt.find(npc);
            const bool hostMelee = pm != g_hostMeleeAt.end() && g_clock - pm->second < 0.4f;
            if (!coop::EnemyAnimOn()) why = "off in the settings file";
            else if (k < 0 || StreamAge(k) > 0.5f) why = "no stream";
            else if (npc == g_txAnimNpc || npc == g_vpNpc || (DC::Call<"character-in-melee-attack-of-other-character?">(SID("player"), npc) & 0xFF)) why = "in a melee with us";
            else if (IsRagdolling(npc)) why = "limp";
            else if (hostMelee) why = nullptr;
            else if (f.catchUp && !(mx * mx + mz * mz < nearR * nearR && std::fabs(my) < 2.0f) &&
                     (hit == g_localHitAt.end() || g_clock - hit->second >= kLedAfterHit)) why = nullptr;
            else if (f.hostFight == 2) why = "fights us";
            else if (f.hostFight == 0 && (fight & 2)) why = "only fights us here";
            else if (mx * mx + mz * mz < nearR * nearR && std::fabs(my) < 2.0f) why = "close to us";
            else if (hit != g_localHitAt.end() && g_clock - hit->second < kLedAfterHit) why = "we hit it";
            if (g_testForce && why && k >= 0 && StreamAge(k) <= 0.5f && f.hostFight == 1) why = nullptr;
            if (why) f.ledBlockedAt = g_clock;
            const bool led = !why && (hostMelee || g_clock - f.ledBlockedAt >= kLedWait);
            if (led != f.led) {
                f.led = led;
                if (led) f.ledK = k;
                else {
                    net::hooks::SetGuardedLedEnemy(f.ledK, 0);
                    if (npc != g_txAnimNpc && npc != g_vpNpc && !IsRagdolling(npc) && !(DC::Call<"character-in-melee-attack?">(npc) & 0xFF)) HandBack(npc);
                }
                f.lastCmdAt = g_clock;
                f.havePrev = false;
                f.ledPos[0] = t.Position.x; f.ledPos[1] = t.Position.y; f.ledPos[2] = t.Position.z;
                f.ledYaw = YawOf(t.Rotation);
                static int s_logs = 0;
                if (++s_logs <= 60 || s_logs % 100 == 0)
                    TO1_LOG("[led] %016llX: %s (#%d)\n", static_cast<unsigned long long>(npc),
                        led ? "shows the host's animation" : why ? why : "waiting", s_logs);
            }
            if (k >= 0) NetSetCombatPoseShown(k, led);
            f.ledWhy = why ? why : "";
            if (!led) return false;                        // (fades out from the last place)
            const float fdt = dt > 0.0f ? dt : 1.0f / 60.0f;
            // From where WE last put it, not from where its own AI walked it since: its AI does not
            // show. The same small delay as the pose (one 15 Hz update).
            const float off = Dist3(f.ledPos, f.targetPos);
            const float a = 1.0f - std::exp(-12.0f * fdt);
            g_driftSum += off; ++g_driftN; ++g_ledFrames;
            if (off > g_driftMax) g_driftMax = off;
            if (off > kTeleportDistance) memcpy(f.ledPos, f.targetPos, sizeof f.ledPos);
            else if (off > kGlideDistance) StepToward(f.ledPos, f.targetPos, (std::max)(f.hostSpeed * 1.5f, 8.0f) * fdt);
            else for (int i = 0; i < 3; ++i) f.ledPos[i] += (f.targetPos[i] - f.ledPos[i]) * a;
            f.ledYaw = WrapAngle(f.ledYaw + WrapAngle(f.targetYaw - f.ledYaw) * a);
            net::hooks::SetGuardedLedEnemy(k, static_cast<uintptr_t>(DcManager::LookupObject(npc)));
            LOCATOR::SET_OBJECT_LOCATOR(npc, MEMORY::ALLOC_BOUND_FRAME(Vector3{ f.ledPos[0], f.ledPos[1], f.ledPos[2] }, YawQuat(f.ledYaw)));
            return true;
        }

        void TickLocalPull(StringId64 npc, Follower& f, float dt)
        {
            const float fdt = dt > 0.0f ? dt : 1.0f / 60.0f;
            const Transform t = LOCATOR::GET_TRANSFORM(npc);
            float cur[3] = { t.Position.x, t.Position.y, t.Position.z };
            if (!std::isfinite(cur[0]) || !std::isfinite(cur[2])) return;
            if (f.havePrev) {
                const float dx = cur[0] - f.prevPos[0], dz = cur[2] - f.prevPos[2];
                const float v = std::sqrt(dx * dx + dz * dz) / fdt;
                if (v < 20.0f) f.localSpeed = f.localSpeed * 0.8f + v * 0.2f;
            }
            memcpy(f.prevPos, cur, sizeof(cur));
            f.havePrev = true;

            const float ahead = std::clamp(g_clock - f.lastSeen + 0.1f, 0.0f, 0.4f);
            const float goal[3] = { f.targetPos[0] + f.hostVel[0] * ahead, f.targetPos[1], f.targetPos[2] + f.hostVel[1] * ahead };
            const float err = Dist3(cur, goal);
            const float hx = goal[0] - cur[0], hz = goal[2] - cur[2];
            const float errH = std::sqrt(hx * hx + hz * hz);
            g_driftSum += err; ++g_driftN;
            if (err > g_driftMax) g_driftMax = err;

            // M3.132 (No Return: the waves spawn the same enemies on both machines, same names, but
            // 15-35 m apart -- each game picks spawn spots around its own player): an enemy that just
            // appeared here (a new game object for this name) is put at the host enemy's spot at
            // once, on screen or not -- it only just spawned.
            if (coop::NoReturnCoop()) {
                // M3.137: once per life of the enemy (known by when it was first seen here). It went by
                // the game object, which the lookup swaps now and then: enemies jumped 1.5-3 m on
                // screen in the middle of a fight (M3.134 test, #7 #9 #10 #11 #12).
                const auto fs = g_firstSeen.find(npc);
                const float born = fs != g_firstSeen.end() ? fs->second : -1.0f;   // (-1: seen by the next scan)
                float& settled = g_settled.try_emplace(npc, -1.0f).first->second;
                if (born >= 0.0f && settled != born) {
                    settled = born;
                    const bool fresh = g_clock - born < 3.0f || !CameraSees(cur);
                    if (fresh && err > kHiddenSnap && !(DC::Call<"character-in-melee-attack?">(npc) & 0xFF)) {
                        f.lastCmdAt = g_clock;
                        DC::Call<"npc-teleport-to">(npc, MEMORY::ALLOC_BOUND_FRAME(Vector3{ goal[0], goal[1], goal[2] }, YawQuat(f.targetYaw)));
                        f.havePrev = false;
                        static int s_spawnLogs = 0;
                        if (++s_spawnLogs <= 40 || s_spawnLogs % 50 == 0)
                            TO1_LOG("[nr-enemies] %016llX spawned %.1f m from the host's -> put at its spot (#%d)\n",
                                static_cast<unsigned long long>(npc), err, s_spawnLogs);
                        return;
                    }
                }
            }
            // big gaps: put it there (off screen, or always when very far)
            const bool tooFar = err >= kPullAlways;
            if (tooFar || (err >= kHiddenSnap && g_clock - f.lastCmdAt >= kSnapEvery && !CameraSees(cur) && !CameraSees(goal))) {
                f.lastCmdAt = g_clock;
                DC::Call<"npc-teleport-to">(npc, MEMORY::ALLOC_BOUND_FRAME(Vector3{ goal[0], goal[1], goal[2] }, YawQuat(f.targetYaw)));
                f.havePrev = false;
                if (tooFar) ++g_farMoves; else ++g_hiddenMoves;
                static int s_logs = 0;
                if (++s_logs <= 20 || s_logs % 100 == 0)
                    TO1_LOG("[enemies] %016llX was %.1f m from the host's -> moved there%s (enemies=local, #%d)\n",
                        static_cast<unsigned long long>(npc), err, tooFar ? " (too far, even on screen)" : " off screen", s_logs);
                return;
            }
            // small gaps while it moves: slide it toward the goal, blended into its own pace
            if (errH < kNudgeFrom) return;
            if (DC::Call<"character-in-melee-attack?">(npc) & 0xFF) return;
            const float pace = (std::max)(f.localSpeed, f.hostSpeed);
            float rate = pace >= 0.5f ? (std::min)(kNudgeMax, pace * kNudgeShare)          // walking / running
                                      : (CameraSees(cur) ? kStandSlide : kStandSlideHidden); // standing
            if (errH > kGapFrom) rate = (std::max)(rate, (std::min)(kGapMax, errH * kGapRate)); // a bigger gap
            const float step = (std::min)(errH, rate * fdt);
            cur[0] += hx / errH * step;
            cur[2] += hz / errH * step;
            LOCATOR::SET_OBJECT_LOCATOR(npc, MEMORY::ALLOC_BOUND_FRAME(Vector3{ cur[0], cur[1], cur[2] }, t.Rotation));   // (holds in some animations only: TickLed catches up the rest)
            memcpy(f.prevPos, cur, sizeof(cur));                 // our own slide is not its pace
            ++g_nudgeFrames;
        }

        void LogDrift()
        {
            if (g_clock < g_nextDriftLog) return;
            g_nextDriftLog = g_clock + 10.0f;
            if (!g_driftN) return;
            TO1_LOG("[sync] last 10 s: enemies %.1f m from the host's on average, %.1f m at most | slid %d frames, moved off screen %d, moved far %d | the host's animation %d of %d frames\n",
                g_driftSum / g_driftN, g_driftMax, g_nudgeFrames, g_hiddenMoves, g_farMoves, g_ledFrames, g_driftN);
            g_ledFrames = 0;
            g_driftSum = g_driftMax = 0.0f;
            g_driftN = g_nudgeFrames = g_hiddenMoves = g_farMoves = 0;
        }

        void TickFollowers(float dt)
        {
            ScanFights();
            for (auto it = g_followers.begin(); it != g_followers.end();) {
                const StringId64 npc = it->first;
                Follower& f = it->second;
                if (!ENTITY::DOES_EXIST(npc) || g_clock - f.lastSeen > kFollowerTimeout) { it = g_followers.erase(it); continue; }
                if (IsDead(npc) || !f.haveTarget) { ++it; continue; }    // a corpse ragdolls on its own
                if (npc == g_rxAnimNpc || npc == g_rvNpc) { ++it; continue; }   // playing the partner's melee stream / posed by it
                if (coop::LocalEnemyAi()) {                                    // M3.78: own AI, only pulled
                    TickPrefer(npc, f);                                          // M3.137
                    if (!TickLed(npc, f, dt)) TickLocalPull(npc, f, dt);
                    ++it; continue;
                }

                // A checkpoint load (joining, the host restarting) replaces every enemy with a fresh
                // one of the same name, often after we already took the old one over: M3.69 test,
                // the join reload's fresh handlers kept their own AI and their leash (shooting on
                // their own, dog on the rope). A new game object = take it over again.
                {
                    const uintptr_t p = static_cast<uintptr_t>(DcManager::LookupObject(npc));
                    // (the lookup can also flick between objects for a moment: at most once in 2 s)
                    if (p && f.proc && p != f.proc && f.aiOff && g_clock - f.lastReplaced > 2.0f) {
                        f.lastReplaced = g_clock;
                        f.aiOff = false;
                        f.leashTries = 0;
                        f.leashNext = 0.0f;
                        f.weaponUps = 0;
                        f.weaponNext = 0.0f;
                        static int s_replacedLogs = 0;
                        if (++s_replacedLogs <= 30 || s_replacedLogs % 100 == 0)
                            TO1_LOG("[enemies] %016llX was replaced (new game object) -> taking it over again (#%d)\n",
                                static_cast<unsigned long long>(npc), s_replacedLogs);
                    }
                    if (p) f.proc = p;
                }
                if (!f.aiOff) { TakeOver(npc); f.aiOff = true; }
                if (f.leashTries >= 0 && f.leashTries < 5 && g_clock >= f.leashNext) {
                    f.leashNext = g_clock + 1.0f;              // retry once a second, 5 times at most
                    DropLeash(npc, f.leashTries);
                }
                // M3.76 (pistols missing on the joined player's screen): the copy is blind, deaf
                // and in script mode, so it never draws its gun itself, and the host's aiming pose
                // played with an empty hand. When the host's enemy has its gun in hand and the
                // copy does not: npc-weapon-up(npc) (exe+64EEA0, the npc's weapon controller
                // vtable[0x178]) and npc-set-weapon-visible(npc, 1). Once a second at most.
                if (f.hostArmed && g_clock >= f.weaponNext) {
                    f.weaponNext = g_clock + 1.0f;
                    const bool armed = DC::Call<"npc-has-weapon-in-hand?">(npc) != 0;
                    static int s_upLogs = 0, s_resultLogs = 0;
                    if (f.weaponUps > 0 && g_clock - f.weaponUpAt < 1.5f && ++s_resultLogs <= 20)
                        TO1_LOG("[enemies] %016llX: gun in hand after npc-weapon-up: %s\n",
                            static_cast<unsigned long long>(npc), armed ? "yes" : "NO");
                    if (!armed && f.weaponUps < 6) {
                        DC::Call<"npc-weapon-up">(npc);
                        DC::Call<"npc-set-weapon-visible">(npc, 1ull);
                        ++f.weaponUps;
                        f.weaponUpAt = g_clock;
                        if (++s_upLogs <= 30 || s_upLogs % 100 == 0)
                            TO1_LOG("[enemies] %016llX: the host's enemy has its gun out, ours not -> drawing it (try %d, #%d)\n",
                                static_cast<unsigned long long>(npc), f.weaponUps, s_upLogs);
                    }
                    else if (armed) f.weaponUps = 0;
                }
                if (IsCombatReplayed(npc) || IsDog(npc)) {
                    // its animation comes from the host: place it straight at the host enemy's
                    // position / facing (smoothed between the 15 Hz updates), no path steering
                    const Transform t = LOCATOR::GET_TRANSFORM(npc);
                    const float a = (std::min)(1.0f, (dt > 0.0f ? dt : 1.0f / 60.0f) * 12.0f);
                    float cur[3] = { t.Position.x, t.Position.y, t.Position.z };
                    const float off = Dist3(cur, f.targetPos);
                    if (off > kTeleportDistance) memcpy(cur, f.targetPos, sizeof cur);
                    else if (off > kGlideDistance) {             // catch up fast, no pop
                        const float fdt = dt > 0.0f ? dt : 1.0f / 60.0f;
                        StepToward(cur, f.targetPos, (std::max)(f.hostSpeed * 1.5f, 8.0f) * fdt);
                    }
                    else for (int i = 0; i < 3; ++i) cur[i] += (f.targetPos[i] - cur[i]) * a;
                    const float yaw = YawOf(t.Rotation) + WrapAngle(f.targetYaw - YawOf(t.Rotation)) * a;
                    LOCATOR::SET_OBJECT_LOCATOR(npc, MEMORY::ALLOC_BOUND_FRAME(Vector3{ cur[0], cur[1], cur[2] }, YawQuat(yaw)));
                    f.lastCmdMode = -1;
                    ++it;
                    continue;
                }
                const Transform t = LOCATOR::GET_TRANSFORM(npc);
                const float cur[3] = { t.Position.x, t.Position.y, t.Position.z };
                const float err = Dist3(cur, f.targetPos);
                const Vector3 target{ f.targetPos[0], f.targetPos[1], f.targetPos[2] };

                if (err > kTeleportDistance) {
                    DC::Call<"npc-teleport-to">(npc, MEMORY::ALLOC_BOUND_FRAME(target, YawQuat(f.targetYaw)));
                    f.lastCmdMode = -1;
                }
                else if (err > kGlideDistance) {
                    // fell behind its walk / run: glide to the host enemy's spot instead of
                    // teleporting there, then walk on from there
                    float pos[3] = { cur[0], cur[1], cur[2] };
                    const float fdt = dt > 0.0f ? dt : 1.0f / 60.0f;
                    StepToward(pos, f.targetPos, (std::max)(f.hostSpeed * 1.5f, 8.0f) * fdt);
                    const float yaw = YawOf(t.Rotation) + WrapAngle(f.targetYaw - YawOf(t.Rotation)) * (std::min)(1.0f, fdt * 8.0f);
                    LOCATOR::SET_OBJECT_LOCATOR(npc, MEMORY::ALLOC_BOUND_FRAME(Vector3{ pos[0], pos[1], pos[2] }, YawQuat(yaw)));
                    f.lastCmdMode = -1;                          // re-issue the walk once it is close
                }
                else if (f.hostSpeed > 0.4f || err > 1.0f) {
                    const float speed = (std::max)(f.hostSpeed, err * 0.8f);
                    const int mode = speed < 1.8f ? 0 : (speed < 4.2f ? 1 : 2);
                    if (mode != f.lastCmdMode || Dist3(f.targetPos, f.lastCmdGoal) > 0.75f || g_clock - f.lastCmdAt > 1.5f) {
                        DC::Call<"npc-move-to">(npc, MEMORY::ALLOC_BOUND_FRAME(target, YawQuat(f.targetYaw)),
                            static_cast<uint64_t>(mode), 0ull, 0ull, 0ull, 0ull, 0ull);
                        memcpy(f.lastCmdGoal, f.targetPos, sizeof(f.lastCmdGoal));
                        f.lastCmdMode = mode;
                        f.lastCmdAt = g_clock;
                    }
                }
                else if (std::fabs(WrapAngle(f.targetYaw - YawOf(t.Rotation))) > 0.45f && g_clock - f.lastTurnAt > 0.5f) {
                    // standing: turn to the host's facing (in place, so it aims the same way)
                    LOCATOR::SET_OBJECT_LOCATOR(npc, MEMORY::ALLOC_BOUND_FRAME(t.Position, YawQuat(f.targetYaw)));
                    f.lastTurnAt = g_clock;
                    f.lastCmdMode = -1;
                }
                ++it;
            }
            if (coop::LocalEnemyAi()) LogDrift();         // M3.96: drift numbers every 10 s
            PublishFollowerPtrs();
        }

        // ------------------------------------------------------------------ enemy gunshots
        // Host: hk_Shot sees every weapon fire; one fired by an enemy is turned into an
        // NEVT_COOP_ENEMY_FIRE for the partner, whose copy fires its weapon (npc-fire-weapon).
        // The shot hook runs off our tick, so it only drops the shooter's process id into a
        // small ring; the tick maps ids to enemy names (refreshed with the position packets).
        constexpr int kShotRing = 32;
        std::atomic<uint32_t> g_shotIds[kShotRing];
        std::atomic<uint32_t> g_shotHead{ 0 };
        uint32_t g_shotTail = 0;
        std::vector<std::pair<uint32_t, StringId64>> g_enemyIds;   // host: process id -> enemy name
        std::mutex g_enemyIdsLock;           // RefreshEnemyIds / FlushEnemyShots vs EnemyByProcessId (damage hook)
    }

    // ---------------------------------------------------------------------- late-join reconcile
    // The host's living enemies (CoopAlive, every 2 s). Once the partner stands next to the host
    // (coop::IsPlacedWithHost), its enemy set is made to match: an enemy alive here but not on the
    // host is removed; an enemy alive on the host but missing here is spawned from the spawner of
    // the same name (normal spawn, so the entity gets that same name and syncs like the others).
    namespace {
        struct AliveSnap {
            bool have = false;
            float at = 0.0f;
            std::unordered_map<StringId64, std::array<float, 3>> enemies;
        } g_alive;
        std::unordered_map<StringId64, int> g_spawnTries;  // missing enemies we tried to spawn
        // Enemies alive here but not in the host's snapshot, and since when (g_clock). M3.61 logs:
        // the guest removed enemies the host's list briefly lacked and spawned them back 8-12 s
        // later -- they vanished and popped in elsewhere. Now they must be missing from the
        // host's list for kRemoveAfter (two snapshots at least) before they are removed.
        std::unordered_map<StringId64, float> g_missingSince;
        constexpr float kRemoveAfter = 3.5f;
        float g_nextReconcile = 0.0f;
        constexpr int kMaxSpawnsPerRound = 4;
        constexpr int kMaxSpawnTries = 3;

        // M3.125: No Return -- a host enemy missing here waits this long before it is spawned from
        // its name (our wave manager usually spawns its own counterpart first, to be paired)
        std::unordered_map<StringId64, float> g_hostOnlySince;

        void PairNoReturnEnemies()
        {
            for (auto& [hn, pos] : g_alive.enemies) g_hostSeen[hn] = g_clock;
            for (auto it = g_nrIn.begin(); it != g_nrIn.end();) {     // pairs whose enemy died / went here, or on the host
                const auto hs = g_hostSeen.find(it->first);
                const bool deadHere = !ENTITY::DOES_EXIST(it->second) || IsDead(it->second);
                if (deadHere || hs == g_hostSeen.end() || g_clock - hs->second > 3.0f) {
                    if (deadHere) g_nrDone[it->first] = g_clock;
                    g_nrOut.erase(it->second); it = g_nrIn.erase(it);
                }
                else ++it;
            }
            std::vector<StringId64> locals;                // ours: not named like a host enemy, not paired
            for (StringId64 npc : FEDRA::GET_ALL_ENEMIES()) {
                if (!npc || IsPuppet(npc) || !ENTITY::DOES_EXIST(npc) || IsDead(npc)) continue;
                if ((g_alive.enemies.count(npc) && !g_nrIn.count(npc)) || g_nrOut.count(npc)) continue;
                const auto hs = g_hostSeen.find(npc);
                if (hs != g_hostSeen.end() && g_clock - hs->second < 3.0f) continue;   // the host just killed it: its kill is on the way
                locals.push_back(npc);
            }
            // M3.131 (M3.130 test: the two games' waves spawned at different spots, 5-30 m apart, so
            // nothing paired and ours were removed after 10 s): pairs are made across the whole
            // wave -- every open host enemy against every open one of ours up to kPairMax apart,
            // closest pairs first. Ours is then pulled to the host's spot (TickLocalPull: moved off
            // screen, slid while seen, put there at once past 25 m).
            constexpr float kPairMax = 80.0f;
            int byName = 0, paired = 0;
            struct Cand { float d2; StringId64 hn; size_t li; };
            std::vector<Cand> cands;
            std::vector<StringId64> openHost;
            std::vector<Vector3> localPos(locals.size());
            for (size_t i = 0; i < locals.size(); ++i) localPos[i] = LOCATOR::GET_TRANSFORM(locals[i]).Position;
            for (auto& [hn, pos] : g_alive.enemies) {
                if (g_nrIn.count(hn)) { ++paired; continue; }
                if (ENTITY::DOES_EXIST(hn) && !IsDead(hn) && !g_nrOut.count(hn)) { ++byName; continue; }
                const auto dn = g_nrDone.find(hn);
                if (dn != g_nrDone.end() && g_clock - dn->second < 5.0f) continue;
                openHost.push_back(hn);
                for (size_t i = 0; i < locals.size(); ++i) {
                    const float dx = localPos[i].x - pos[0], dy = localPos[i].y - pos[1], dz = localPos[i].z - pos[2];
                    const float d2 = dx * dx + dy * dy + dz * dz;
                    if (IsDog(hn) != IsDog(locals[i])) continue;      // M3.137: a dog is no person
                    if (d2 <= kPairMax * kPairMax) cands.push_back({ d2, hn, i });
                }
            }
            std::sort(cands.begin(), cands.end(), [](const Cand& a, const Cand& b) { return a.d2 < b.d2; });
            int open = static_cast<int>(openHost.size());
            for (const Cand& c : cands) {
                if (!locals[c.li] || g_nrIn.count(c.hn)) continue;
                const StringId64 ours = locals[c.li];
                locals[c.li] = 0;
                g_nrIn[c.hn] = ours; g_nrOut[ours] = c.hn;
                g_followers.erase(ours);
                ++paired; --open;
                const char* n = NdGameSdk::Sidbase::g_bSidbaseAvailable ? NdGameSdk::Sidbase::StringIdToStringInternal(ours) : nullptr;
                TO1_LOG("[nr-enemies] the host's %016llX is our %016llX \"%s\" (%.1f m apart) -> paired\n", static_cast<unsigned long long>(c.hn),
                    static_cast<unsigned long long>(ours), n ? n : "?", std::sqrt(c.d2));
            }
            size_t oursOpen = 0;
            for (StringId64 l : locals) if (l) ++oursOpen;
            static int s_last[4] = { -1, -1, -1, -1 };
            if (byName != s_last[0] || paired != s_last[1] || open != s_last[2] || static_cast<int>(oursOpen) != s_last[3]) {
                s_last[0] = byName; s_last[1] = paired; s_last[2] = open; s_last[3] = static_cast<int>(oursOpen);
                TO1_LOG("[nr-enemies] host's %zu enemies: %d same name here, %d paired by position, %d with no partner here yet | ours unpaired: %zu\n",
                    g_alive.enemies.size(), byName, paired, open, oursOpen);
            }
        }

        void Reconcile()
        {
            if (!g_alive.have || g_clock - g_alive.at > 5.0f) return;   // stale snapshot
            int removed = 0, spawned = 0;
            const bool noReturn = coop::NoReturnCoop();                // M3.125
            const float removeAfter = noReturn ? 10.0f : kRemoveAfter;

            // 1) alive here, not on the host -> remove (quietly: the host killed it or never had it).
            //    A full snapshot (the cap was hit) may be missing enemies the host does have, so
            //    nothing is removed then.
            const bool complete = g_alive.enemies.size() < static_cast<size_t>(kMaxCoopAlive);
            // M3.122 (M3.121 test: the bow stalker -- our scene woke it up, the host's list lacked it
            // for a moment, it was removed mid-ambush and spawned back 10 s later as a plain enemy):
            // a story scene on our screen brings its own enemies; none is removed during it or for
            // 15 s after.
            const bool sceneHold = coop::SceneWithin(15.0f);
            if (sceneHold) g_missingSince.clear();
            for (StringId64 npc : (complete && !sceneHold) ? FEDRA::GET_ALL_ENEMIES() : std::vector<StringId64>{}) {
                if (!npc || IsPuppet(npc) || !ENTITY::DOES_EXIST(npc) || IsDead(npc)) continue;
                if (const StringId64 hostName = MapOut(npc); hostName && g_alive.enemies.count(hostName)) { g_missingSince.erase(npc); continue; }
                if (npc == g_rxAnimNpc || npc == g_rvNpc) continue;   // mid-execution: the host's kill report follows its stream
                auto ms = g_missingSince.try_emplace(npc, g_alive.at).first;
                if (g_alive.at - ms->second < removeAfter) continue;  // not missing long enough yet
                g_missingSince.erase(ms);
                ENTITY::KILL_ENTITY(npc);
                g_known[npc] = { 0.0f, true };            // not reported back as our own kill
                g_followers.erase(npc);
                ++removed;
                TO1_LOG("[enemies] reconcile: removed %016llX (not alive on the host)\n", static_cast<unsigned long long>(npc));
            }

            // 2) alive on the host, missing here -> spawn from the same-named spawner
            for (auto& [npc, pos] : g_alive.enemies) {
                if (spawned >= kMaxSpawnsPerRound) break;
                if (ENTITY::DOES_EXIST(npc) || g_nrIn.count(npc)) { g_hostOnlySince.erase(npc); continue; }
                if (noReturn) {                                            // M3.125: give our wave time to spawn its own
                    const float since = g_hostOnlySince.try_emplace(npc, g_clock).first->second;
                    if (g_clock - since < 10.0f) continue;
                }
                int& tries = g_spawnTries[npc];
                if (tries >= kMaxSpawnTries) continue;
                ++tries;
                if (!DC::Call<"get-spawner", Spawner>(npc)) continue;   // not in this machine's loaded levels
                const StringId64 got = ENTITY::SPAWN_ENTITY(npc, Vector3{ pos[0], pos[1], pos[2] }, Quaternion{}, 0);
                TO1_LOG("[enemies] reconcile: spawned %016llX at %.1f %.1f %.1f -> %016llX\n", static_cast<unsigned long long>(npc),
                    pos[0], pos[1], pos[2], static_cast<unsigned long long>(got));
                if (got) ++spawned;
            }
            if (removed || spawned)
                TO1_LOG("[enemies] reconcile: %d removed, %d spawned (host has %zu alive)\n", removed, spawned, g_alive.enemies.size());
        }
    }

    void SendAliveSnapshot()
    {
        static CoopAlivePayload p;
        p.count = 0;
        for (StringId64 npc : FEDRA::GET_ALL_ENEMIES()) {
            if (p.count >= kMaxCoopAlive) break;
            if (!npc || IsPuppet(npc) || !ENTITY::DOES_EXIST(npc) || IsDead(npc)) continue;
            const Transform t = LOCATOR::GET_TRANSFORM(npc);
            CoopAliveEntry& e = p.enemies[p.count++];
            e.npc = npc;
            e.pos[0] = t.Position.x; e.pos[1] = t.Position.y; e.pos[2] = t.Position.z;
        }
        net::session::SendCoopAlive(&p, offsetof(CoopAlivePayload, enemies) + p.count * sizeof(CoopAliveEntry));
    }

    void OnHostAlive(const uint8_t* data, size_t size)
    {
        if (size < offsetof(CoopAlivePayload, enemies)) return;
        uint16_t count = 0;
        memcpy(&count, data, sizeof(count));
        if (count > kMaxCoopAlive || size < offsetof(CoopAlivePayload, enemies) + static_cast<size_t>(count) * sizeof(CoopAliveEntry)) return;
        g_alive.enemies.clear();
        for (uint16_t i = 0; i < count; ++i) {
            CoopAliveEntry e;
            memcpy(&e, data + offsetof(CoopAlivePayload, enemies) + i * sizeof(CoopAliveEntry), sizeof(e));
            if (e.npc && std::isfinite(e.pos[0]) && std::isfinite(e.pos[1]) && std::isfinite(e.pos[2]))
                g_alive.enemies[e.npc] = { e.pos[0], e.pos[1], e.pos[2] };
        }
        g_alive.have = true;
        g_alive.at = g_clock;
        if (coop::NoReturnCoop() && coop::IsPlacedWithHost()) PairNoReturnEnemies();   // M3.125
        else if (!g_nrIn.empty() && !coop::NoReturnCoop()) {
            TO1_LOG("[nr-enemies] not in No Return co-op any more -> %zu pairs dropped\n", g_nrIn.size());
            g_nrIn.clear(); g_nrOut.clear(); g_hostOnlySince.clear();
        }
    }

    void NoteShot(uint32_t shooterId)
    {
        if (!shooterId) return;
        const uint32_t h = g_shotHead.fetch_add(1, std::memory_order_relaxed);
        g_shotIds[h % kShotRing].store(shooterId, std::memory_order_release);
    }

    namespace {
        // Host: refresh process id -> enemy name (with the position packets) and send the
        // enemy shots the hook queued since the last tick.
        void RefreshEnemyIds()
        {
            std::lock_guard<std::mutex> lk(g_enemyIdsLock);
            g_enemyIds.clear();
            for (StringId64 npc : FEDRA::GET_ALL_ENEMIES()) {
                const uintptr_t proc = static_cast<uintptr_t>(DcManager::LookupObject(npc));
                uint32_t id = 0;
                if (proc) id = *reinterpret_cast<const uint32_t*>(proc + 0x94);   // live process from the engine's own lookup
                if (id) g_enemyIds.push_back({ id, npc });
            }
        }

        void FlushEnemyShots()
        {
            std::lock_guard<std::mutex> lk(g_enemyIdsLock);
            const uint32_t head = g_shotHead.load(std::memory_order_acquire);
            if (head - g_shotTail > kShotRing) g_shotTail = head - kShotRing;   // overflow: keep the newest
            for (; g_shotTail != head; ++g_shotTail) {
                const uint32_t id = g_shotIds[g_shotTail % kShotRing].load(std::memory_order_acquire);
                for (const auto& [eid, npc] : g_enemyIds)
                    if (eid == id) { net::session::SendEvent(NEVT_COOP_ENEMY_FIRE, npc); break; }
            }
        }
    }

    StringId64 EnemyByProcessId(uint32_t pid)
    {
        if (!pid) return 0;
        std::lock_guard<std::mutex> lk(g_enemyIdsLock);
        for (const auto& [eid, npc] : g_enemyIds) if (eid == pid) return npc;
        return 0;
    }

    void OnEnemyFire(uint8_t senderSlot, const uint8_t* data, uint8_t size)
    {
        (void)senderSlot;
        if (net::session::IsHost() || size < sizeof(NetSid64)) return;
        if (coop::LocalEnemyAi()) return;                  // M3.78: our enemies fire by themselves
        NetSid64 npc = 0;
        memcpy(&npc, data, sizeof(npc));
        npc = MapIn(npc);                                  // M3.125
        if (!npc || IsPuppet(npc) || !ENTITY::DOES_EXIST(npc) || IsDead(npc)) return;
        DC::Call<"npc-fire-weapon">(npc);                  // visual: its bullets do no damage here
    }

    // ---------------------------------------------------------------------- shared alerts (M3.95)
    // With enemies=local each game's enemies notice players on their own, so an enemy could be
    // fighting the joined player on the host's screen while the same enemy on the joined player's
    // screen had not noticed him (M3.94 test). Both games now tell each other which enemies are
    // in combat with which player (npc-in-combat? exe+63DFE0, npc-get-target-entity-object
    // exe+63BBB0 = the target's name), with the enemy's awareness of that player there
    // (npc-get-awareness exe+638FF0). The other game makes its copy of the enemy aware of the
    // same player (npc-make-aware-of exe+641130 with that awareness value), unless it already is.
    namespace {
        struct AlertSent { uint8_t who = 0xFF; int32_t aw = 0; float at = -100.0f; };
        std::unordered_map<StringId64, AlertSent> g_alertSent;
        std::unordered_map<StringId64, float> g_alertApplied;
        float g_nextAlertScan = 0.0f;

        // M3.102 stealth: when an enemy here last fought OUR player, and per partner slot what
        // its status said (see CoopStealthEvent).
        float g_localSeenAt = -100.0f;
        struct PartnerStealth { bool known = false; bool ownAi = false; float seenAt = -100.0f; };
        PartnerStealth g_stealth[kMaxNetPlayers];
        constexpr float kSeenHold = 6.0f;                  // the copy stays visible this long after the partner was last seen
        float g_nextStealthSend = 0.0f;
        bool  g_sentSeen = false;

        bool LocalSeenNow() { return g_clock - g_localSeenAt < 1.5f; }

        void SendStealth()
        {
            CoopStealthEvent e{};
            e.ownAi = (net::session::IsHost() || coop::LocalEnemyAi()) ? 1 : 0;
            e.seen = LocalSeenNow() ? 1 : 0;
            g_sentSeen = e.seen != 0;
            g_nextStealthSend = g_clock + 1.0f;
            net::session::SendEvent(NEVT_COOP_STEALTH, e);
        }

        bool AlertsOn()
        {
            if (!net::session::IsRunning() || !net::session::IsConnected()) return false;
            return net::session::IsHost() || coop::LocalEnemyAi();   // the host's enemies always run their own AI
        }

        void TickAlerts()
        {
            if (!AlertsOn() || g_clock < g_nextAlertScan) return;
            g_nextAlertScan = g_clock + 0.25f;
            StringId64 mate = 0;
            for (NetPlayer& p : NetPlayers::Remotes()) if (p.spawned && p.npcSid && ENTITY::DOES_EXIST(p.npcSid)) { mate = p.npcSid; break; }
            static int s_rawLogs = 0;
            for (StringId64 npc : FEDRA::GET_ALL_ENEMIES()) {
                if (!npc || IsPuppet(npc) || !ENTITY::DOES_EXIST(npc) || IsDead(npc)) continue;
                if (!(DC::Call<"npc-in-combat?">(npc) & 0xFF)) continue;
                const uint64_t tgt = DC::Call<"npc-get-target-entity-object">(npc);
                if (s_rawLogs < 6) {
                    ++s_rawLogs;
                    TO1_LOG("[alert] %016llX in combat, target %016llX (player %016llX, partner's copy %016llX)\n",
                        static_cast<unsigned long long>(npc), static_cast<unsigned long long>(tgt),
                        static_cast<unsigned long long>(SID("player")), static_cast<unsigned long long>(mate));
                }
                // M3.102: only enemies fighting OUR player are reported. One that fights the
                // partner's copy here saw the copy, not the partner: the partner's own game decides
                // whether its enemies see it (the copy is hidden from ours until then).
                if (tgt != SID("player")) continue;
                g_localSeenAt = g_clock;
                if (!mate) continue;
                const uint8_t who = 0;
                const StringId64 whoSid = SID("player");
                const int32_t aw = static_cast<int32_t>(DC::Call<"npc-get-awareness">(npc, whoSid));
                AlertSent& s = g_alertSent[npc];
                if (s.who == who && s.aw == aw && g_clock - s.at < 2.5f) continue;
                s.who = who; s.aw = aw; s.at = g_clock;
                CoopAlertEvent e{ MapOut(npc), who, aw };
                net::session::SendEvent(NEVT_COOP_ALERT, e);
            }
        }
    }

    namespace {
        void TickStealth()
        {
            if (!net::session::IsRunning() || !net::session::IsConnected()) return;
            // once a second, and at once when an enemy here starts fighting our player
            if (g_clock >= g_nextStealthSend || (LocalSeenNow() && !g_sentSeen)) {
                const bool was = g_sentSeen;
                SendStealth();
                if (g_sentSeen != was) {
                    static int s_logs = 0;
                    if (++s_logs <= 30 || s_logs % 50 == 0)
                        TO1_LOG("[stealth] enemies here %s our player -> told the partner (#%d)\n",
                            g_sentSeen ? "are fighting" : "no longer fight", s_logs);
                }
            }
        }
    }

    void OnStealth(uint8_t senderSlot, const uint8_t* data, uint8_t size)
    {
        if (size < sizeof(CoopStealthEvent) || senderSlot >= kMaxNetPlayers) return;
        CoopStealthEvent e;
        memcpy(&e, data, sizeof(e));
        PartnerStealth& p = g_stealth[senderSlot];
        if (!p.known || p.ownAi != (e.ownAi != 0)) {
            TO1_LOG("[stealth] slot %u: %s\n", senderSlot, e.ownAi
                ? "its game detects it by itself -> our enemies only see its character after enemies in its game have"
                : "its game copies our enemies -> our enemies see its character as before");
        }
        p.known = true;
        p.ownAi = e.ownAi != 0;
        if (e.seen) p.seenAt = g_clock;
    }

    bool PartnerHiddenFromEnemies(int slot)
    {
        if (slot < 0 || slot >= kMaxNetPlayers || !net::session::IsRunning() || !net::session::IsConnected()) return false;
        const PartnerStealth& p = g_stealth[slot];
        return p.known && p.ownAi && g_clock - p.seenAt > kSeenHold;
    }

    void OnAlert(uint8_t senderSlot, const uint8_t* data, uint8_t size)
    {
        if (size < sizeof(CoopAlertEvent) || !AlertsOn()) return;
        CoopAlertEvent e;
        memcpy(&e, data, sizeof(e));
        const StringId64 npc = MapIn(static_cast<StringId64>(e.npc));   // M3.125
        if (!npc || IsPuppet(npc) || !ENTITY::DOES_EXIST(npc) || IsDead(npc)) return;
        // who: 0 = the sender's player (its copy here). M3.102: 1 (us, seen as a copy in their
        // game) is no longer sent -- our own game decides whether its enemies see us.
        if (e.who != 0) return;
        StringId64 target = 0;
        for (NetPlayer& p : NetPlayers::Remotes())
            if (p.netSlot == senderSlot && p.spawned && p.npcSid && ENTITY::DOES_EXIST(p.npcSid)) target = p.npcSid;
        if (!target) return;
        // an enemy there fights them: they are seen in their own game -> their copy here may be
        // seen too (coop TickJoinStealth un-hides it; do it now so the awareness below lands)
        if (senderSlot < kMaxNetPlayers) {
            const bool wasHidden = PartnerHiddenFromEnemies(senderSlot);
            g_stealth[senderSlot].seenAt = g_clock;
            if (wasHidden) {
                DC::Call<"set-object-invisible-to-ai">(target, 0ull);
                DC::Call<"set-unsmellable-to-npcs">(target, 0ull);
            }
        }
        float& last = g_alertApplied[npc];
        if (g_clock - last < 1.0f && last > 0.0f) return;
        const bool fighting = (DC::Call<"npc-in-combat?">(npc) & 0xFF) != 0;
        const bool aware = (DC::Call<"npc-is-aware-of?">(npc, target) & 0xFF) != 0;
        if (fighting && aware) return;
        last = g_clock;
        DC::Call<"npc-make-aware-of">(npc, target, static_cast<uint64_t>(static_cast<uint32_t>(e.awareness)), 0ull);
        static int s_logs = 0;
        if (++s_logs <= 40 || s_logs % 100 == 0)
            TO1_LOG("[alert] %016llX fights %s in the partner's game -> made aware of %s here (awareness %d; was %s, %s, #%d)\n",
                static_cast<unsigned long long>(npc), e.who == 1 ? "us" : "them", e.who == 1 ? "us" : "their copy",
                e.awareness, fighting ? "fighting" : "not fighting", aware ? "aware" : "unaware", s_logs);
    }

    bool IsFollowerPtr(uintptr_t npc)
    {
        if (!npc) return false;
        for (int i = 0; i < kMaxFollowerPtrs; ++i)
            if (g_followerPtrs[i].load(std::memory_order_relaxed) == npc) return true;
        return false;
    }

    namespace {
        void SendKillNow(StringId64 npc, const char* why)
        {
            Known& k = g_known[npc];
            if (k.dead) return;
            std::vector<CoopEnemyEntry> kill{ { npc, 0.0f, 1 } };
            FlushDamage(kill);
            k.dead = true;
            k.health = 0.0f;
            TO1_LOG("[enemies] local kill %016llX (%s) -> sent\n", static_cast<unsigned long long>(npc), why);
        }

        // M3.79, DEFENDER side: are we on the receiving end of an enemy's melee attack (a grab, a
        // choke, a struggle)? Checked 10 times a second: character-in-melee-attack-as-defender?
        // (exe+E6B9C0: the character's melee attack (vtable[0xE90]) has it as the defender). Then
        // which enemy: character-in-melee-attack-of-other-character?(player, npc) (exe+E6BA70:
        // the player takes part in npc's attack), for enemies within 5 m. That enemy's pose goes
        // to the partner like an execution victim's (TickVictimPose).
        void TickGrabDetect()
        {
            if (!net::session::IsRunning()) return;
            if (g_vpNpc && !g_vpGrab) return;              // our execution is being streamed
            static float s_next = 0.0f;
            if (g_clock < s_next) return;
            s_next = g_clock + 0.1f;
            const bool def = DC::Call<"character-in-melee-attack-as-defender?">(SID("player")) != 0;
            if (g_vpGrab) {
                if (def) g_vpGrabOffSince = -1.0f;
                else if (g_vpGrabOffSince < 0.0f) g_vpGrabOffSince = g_clock;
                return;
            }
            if (!def) return;
            const Vector3 me = LOCATOR::GET_TRANSFORM(SID("player")).Position;
            StringId64 found = 0;
            for (StringId64 npc : FEDRA::GET_ALL_ENEMIES()) {
                if (!npc || IsPuppet(npc) || !ENTITY::DOES_EXIST(npc) || IsDead(npc)) continue;
                const Vector3 p = LOCATOR::GET_TRANSFORM(npc).Position;
                const float dx = p.x - me.x, dy = p.y - me.y, dz = p.z - me.z;
                if (dx * dx + dy * dy + dz * dz > 25.0f) continue;
                if (DC::Call<"character-in-melee-attack-of-other-character?">(SID("player"), npc) != 0 ||
                    DC::Call<"character-in-melee-attack-of-other-character?">(npc, SID("player")) != 0) { found = npc; break; }
            }
            static int s_logs = 0;
            if (!found) {
                if (++s_logs <= 10) TO1_LOG("[grab] we are the defender of a melee attack, but no enemy within 5 m is in it\n");
                return;
            }
            const uintptr_t obj = static_cast<uintptr_t>(DcManager::LookupObject(found));
            if (!obj) return;
            g_vpNpc = found;
            g_vpGrab = true;
            g_vpGrabOffSince = -1.0f;
            g_vpStart = g_clock;
            g_vpNext = 0.0f;
            g_vpPackets = 0;
            NetSetVictimCaptureObj(obj);
            if (++s_logs <= 40 || s_logs % 50 == 0)
                TO1_LOG("[grab] %016llX has us in a melee attack -> streaming its pose to the partner (next to our copy there)\n",
                    static_cast<unsigned long long>(found));
        }

        // ATTACKER side
        void TickVictimPose()
        {
            if (!g_vpNpc) return;
            const StringId64 npc = g_vpNpc;
            const float age = g_clock - g_vpStart;
            const bool gone = !ENTITY::DOES_EXIST(npc);
            if (g_vpGrab) {
                const bool released = g_vpGrabOffSince >= 0.0f && g_clock - g_vpGrabOffSince > 0.3f;
                if (gone || released || age > 10.0f || !net::session::IsRunning()) {
                    NetSetVictimCaptureObj(0);
                    g_vpNpc = 0;
                    g_vpGrab = false;
                    TO1_LOG("[grab] %016llX pose stream over (%s, %.1f s, %d packets)\n", static_cast<unsigned long long>(npc),
                        gone ? "gone" : (released ? "let go" : "time"), age, g_vpPackets);
                    return;
                }
            }
            const bool limp = !g_vpGrab && !gone && age > 0.6f && IsRagdolling(npc);
            if (!g_vpGrab && (gone || limp || age > 6.0f || !net::session::IsRunning())) {
                NetSetVictimCaptureObj(0);
                g_vpNpc = 0;
                TO1_LOG("[victim] %016llX pose stream over (%s, %.1f s, %d packets)\n", static_cast<unsigned long long>(npc),
                    gone ? "gone" : (limp ? "went limp" : "time"), age, g_vpPackets);
                if (!gone) SendKillNow(npc, "execution over");
                return;
            }
            if (g_clock < g_vpNext) return;
            g_vpNext = g_clock + 1.0f / 30.0f;
            static float q[kCoopPoseJoints][4];
            float t0[3];
            int n = 0;
            if (!NetGetVictimPose(&n, t0, q)) return;
            static CoopVictimPosePayload pkt;
            pkt.npc = MapOut(npc);
            pkt.seq = ++g_vpSeq;
            const Transform t = LOCATOR::GET_TRANSFORM(npc);
            pkt.pos[0] = t.Position.x; pkt.pos[1] = t.Position.y; pkt.pos[2] = t.Position.z;
            pkt.rot[0] = t.Rotation.x; pkt.rot[1] = t.Rotation.y; pkt.rot[2] = t.Rotation.z; pkt.rot[3] = t.Rotation.w;
            pkt.count = static_cast<uint16_t>(n);
            pkt.skelId = NetPoseSkeleton(static_cast<uintptr_t>(DcManager::LookupObject(npc)));   // M3.137
            memcpy(pkt.t0, t0, sizeof t0);
            for (int j = 0; j < n; ++j) pkt.q[j] = PackPoseQuat(q[j]);
            net::session::SendCoopVictimPose(&pkt, offsetof(CoopVictimPosePayload, q) + sizeof(uint32_t) * n);
            ++g_vpPackets;
        }

        // PARTNER side: keep the posed copy where the attacker's game has it; let go when the
        // stream stops (the kill follows from the attacker).
        void TickRxVictimPose()
        {
            if (!g_rvNpc) return;
            if (!ENTITY::DOES_EXIST(g_rvNpc) || g_clock - g_rvLast > 0.5f) {
                TO1_LOG("[victim] partner's execution victim %016llX released (%d poses, %ld frames written)\n",
                    static_cast<unsigned long long>(g_rvNpc), g_rvPackets, NetTakeVictimPoseApplied());
                NetClearRemoteVictimPose();
                net::hooks::SetGuardedReplayEnemy(0);
                g_rvNpc = 0;
                return;
            }
            net::hooks::SetGuardedReplayEnemy(static_cast<uintptr_t>(DcManager::LookupObject(g_rvNpc)));
            float pp[3], pr[4];
            const bool rel = RelToPartner(g_rvSender, g_rvPos, g_rvRot, pp, pr);   // M3.79: next to the partner's copy
            static StringId64 s_logged = 0;
            if (rel && s_logged != g_rvNpc) { s_logged = g_rvNpc; LogRelPlace("victim", g_rvNpc, g_rvPos, pp); }
            const float* P = rel ? pp : g_rvPos;
            const float* R = rel ? pr : g_rvRot;
            LOCATOR::SET_OBJECT_LOCATOR(g_rvNpc, MEMORY::ALLOC_BOUND_FRAME(
                Vector3{ P[0], P[1], P[2] }, Quaternion{ R[0], R[1], R[2], R[3] }));   // (holds: the guard above)
        }
    }

    void OnVictimPose(uint8_t senderSlot, const uint8_t* data, size_t size)
    {
        g_rvSender = senderSlot;
        if (size < offsetof(CoopVictimPosePayload, q)) return;
        static CoopVictimPosePayload pkt;
        memcpy(&pkt, data, (std::min)(size, sizeof(pkt)));
        pkt.npc = MapIn(pkt.npc);                          // M3.125
        const int n = pkt.count;
        if (!pkt.npc || n <= 0 || n > kCoopPoseJoints || size < offsetof(CoopVictimPosePayload, q) + sizeof(uint32_t) * n) return;
        for (float f : pkt.pos) if (!std::isfinite(f)) return;
        if (!ENTITY::DOES_EXIST(pkt.npc) || IsPuppet(pkt.npc) || IsDead(pkt.npc)) return;
        MateMelee(pkt.npc);                                // M3.140: an execution, or it holds the partner
        const uintptr_t obj = static_cast<uintptr_t>(DcManager::LookupObject(pkt.npc));
        uintptr_t ac = 0;
        if (obj) { __try { ac = *reinterpret_cast<const uintptr_t*>(obj + 0x1B8); } __except (EXCEPTION_EXECUTE_HANDLER) { ac = 0; } }
        if (!ac) return;
        if (pkt.npc != g_rvNpc) {
            if (pkt.npc == g_rxAnimNpc) StopRxEnemyAnim("the partner's execution poses it now");
            g_rvNpc = pkt.npc;
            g_rvPackets = 0;
            NetTakeVictimPoseApplied();
            TO1_LOG("[victim] partner's execution on %016llX -> posing our copy with its pose\n", static_cast<unsigned long long>(pkt.npc));
        }
        static float q[kCoopPoseJoints][4];
        for (int j = 0; j < n; ++j) UnpackPoseQuat(pkt.q[j], q[j]);
        const NetPoseMap* map = nullptr;
        if (NetPoseMapFor(pkt.skelId, obj, &map)) NetSetRemoteVictimPose(ac, n, pkt.t0, q, map);   // M3.137
        memcpy(g_rvPos, pkt.pos, sizeof g_rvPos);
        memcpy(g_rvRot, pkt.rot, sizeof g_rvRot);
        g_rvLast = g_clock;
        ++g_rvPackets;
    }

    // ------------------------------------------------------------------ combat animation streaming
    // On the partner's machine our enemies are copies with their AI off: they walk where ours
    // walk but never aim, shoot-animate, reload or take cover. HOST: up to kStreams enemies near
    // the partner's character are captured (one channel each) and their animation sent ~20 times
    // a second. An enemy keeps its channel until it dies or gets far away (no flipping between
    // enemies, which dropped copies back to "just walking"). PARTNER: each is replayed on its
    // copy (replay slots 2..5, own rig) and the copy is placed straight at the host enemy's
    // position and facing (smoothed) -- steering it on top of the replayed turns made it spin.
    namespace {
        constexpr int   kStreams = 8;                 // M3.75: 8, on-screen enemies first (M3.64: 6)
        constexpr int   kFirstStreamSlot = 2;         // replay slots 2..5 (old command streams, unused)
        constexpr float kPickRange = 30.0f, kKeepRange = 38.0f;
        // M3.75: enemies on the partner's screen come first, up to kViewRange away
        constexpr float kViewRange = 60.0f, kViewKeepRange = 70.0f;
        constexpr float kViewCos = 0.6f;               // ~53 deg off the camera's forward
        constexpr float kOffscreenSwap = 1.5f;         // off screen this long -> its channel may go to a seen enemy
        StringId64 g_csNpc[kStreams] = {};            // host: streamed on channel k
        float      g_csNextPick = 0.0f, g_csNextSend = 0.0f;
        uint32_t   g_csSeq[kStreams] = {};
        uintptr_t  g_csObj[kStreams] = {};            // host: the game object captured on channel k
        float      g_csOffSince[kStreams] = {};       // host: off the partner's screen since (g_clock), -1 = on it
        StringId64 g_crNpc[kStreams] = {};            // partner: replayed in slot 2+k
        float      g_crLast[kStreams] = {};
        int        g_crLists[kStreams] = {};

        void SendCombatPose(StringId64 npc, uint32_t seq, int n, const float* t0, const float (*q)[4])
        {
            static CoopVictimPosePayload pkt;
            pkt.npc = MapOut(npc);
            pkt.seq = seq;
            const Transform t = LOCATOR::GET_TRANSFORM(npc);
            pkt.pos[0] = t.Position.x; pkt.pos[1] = t.Position.y; pkt.pos[2] = t.Position.z;
            pkt.rot[0] = t.Rotation.x; pkt.rot[1] = t.Rotation.y; pkt.rot[2] = t.Rotation.z; pkt.rot[3] = t.Rotation.w;
            pkt.count = static_cast<uint16_t>(n);
            // M3.139: the object looked up now. It was the one the channel captures, refreshed twice a
            // second -- the game replaces an enemy's object more often than that (M3.138 crash).
            pkt.skelId = NetPoseSkeleton(static_cast<uintptr_t>(DcManager::LookupObject(npc)));
            memcpy(pkt.t0, t0, sizeof pkt.t0);
            for (int j = 0; j < n; ++j) pkt.q[j] = PackPoseQuat(q[j]);
            net::session::SendCoopCombatPose(&pkt, offsetof(CoopVictimPosePayload, q) + sizeof(uint32_t) * n);
        }

        int StreamOf(StringId64 npc)
        {
            for (int i = 0; i < kStreams; ++i) if (npc && g_crNpc[i] == npc) return i;
            return -1;
        }
        float StreamAge(int k) { return g_clock - g_crLast[k]; }

        // M3.137, joined player: the enemy our melee is hitting is posed on the host's screen from here
        // (its reaction was sent as an animation list, which another body refuses).
        void TickMeleePose()
        {
            if (net::session::IsHost() || !net::session::IsConnected()) return;
            static StringId64 s_npc = 0;
            static uintptr_t s_obj = 0;
            static float s_next = 0.0f;
            static uint32_t s_seq = 0;
            const uintptr_t obj = g_txAnimNpc && !IsDead(g_txAnimNpc) ? static_cast<uintptr_t>(DcManager::LookupObject(g_txAnimNpc)) : 0;
            if (obj != s_obj) { s_obj = obj; s_npc = obj ? g_txAnimNpc : 0; NetSetCombatPoseObj(0, obj); return; }
            if (!obj || g_clock < s_next) return;
            s_next = g_clock + 1.0f / 20.0f;
            static float q[kCoopPoseJoints][4];
            float t0[3];
            int n = 0;
            if (!NetGetCombatPose(0, &n, t0, q)) return;
            SendCombatPose(s_npc, ++s_seq, n, t0, q);
        }

        bool IsCombatReplayed(StringId64 npc)
        {
            if (!npc) return false;
            for (StringId64 n : g_crNpc) if (n == npc) return true;
            return false;
        }

        void TickCombatStream()
        {
            if (!net::session::IsHost()) { TickMeleePose(); return; }
            if (!net::session::IsConnected()) {
                for (int k = 0; k < kStreams; ++k) if (g_csNpc[k]) { NetSetCombatPoseObj(k, 0); g_csNpc[k] = 0; }
                return;
            }
            if (g_clock >= g_csNextPick) {
                g_csNextPick = g_clock + 0.5f;
                StringId64 mate = 0;
                const NetPlayer* mateP = nullptr;
                for (NetPlayer& p : NetPlayers::Remotes()) if (p.spawned && p.npcSid && ENTITY::DOES_EXIST(p.npcSid)) { mate = p.npcSid; mateP = &p; break; }
                Vector3 mp{};
                if (mate) mp = LOCATOR::GET_TRANSFORM(mate).Position;
                auto dist2 = [&](StringId64 npc) {
                    const Transform t = LOCATOR::GET_TRANSFORM(npc);
                    const float dx = t.Position.x - mp.x, dy = t.Position.y - mp.y, dz = t.Position.z - mp.z;
                    return dx * dx + dy * dy + dz * dz;
                };
                // M3.75: which enemies are on the partner's screen. Their camera position and
                // rotation come with every state packet (PlayerNetState.camPos / camRot); an
                // enemy within kViewRange whose chest is inside the view cone counts as seen.
                bool haveCam = false;
                float cp[3] = {}, cf[3] = {};
                if (mateP) {
                    const PlayerNetState& st = mateP->stateNew;
                    const float q[4] = { st.camRotX, st.camRotY, st.camRotZ, st.camRotW };
                    const float ql = q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3];
                    if (std::isfinite(st.camPosX) && std::isfinite(st.camPosY) && std::isfinite(st.camPosZ) && ql > 0.9f && ql < 1.1f) {
                        cp[0] = st.camPosX; cp[1] = st.camPosY; cp[2] = st.camPosZ;
                        cf[0] = 2.0f * (q[0] * q[2] + q[3] * q[1]);           // rotate (0,0,1) by the camera quaternion
                        cf[1] = 2.0f * (q[1] * q[2] - q[3] * q[0]);
                        cf[2] = 1.0f - 2.0f * (q[0] * q[0] + q[1] * q[1]);
                        haveCam = true;
                    }
                }
                auto onScreen = [&](StringId64 npc) {
                    if (!haveCam) return false;
                    const Transform t = LOCATOR::GET_TRANSFORM(npc);
                    const float v[3] = { t.Position.x - cp[0], t.Position.y + 1.0f - cp[1], t.Position.z - cp[2] };
                    const float d = std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]);
                    if (d < 0.5f) return true;
                    if (d > kViewRange) return false;
                    return (v[0] * cf[0] + v[1] * cf[1] + v[2] * cf[2]) / d > kViewCos;
                };
                // pick score: on screen first (any distance up to kViewRange), then dogs, then the
                // nearest others within kPickRange. Lower is better; < 0 = not wanted.
                auto score = [&](StringId64 npc) {
                    const float d2 = dist2(npc);
                    if (onScreen(npc)) return d2 * 0.05f;
                    if (d2 > kPickRange * kPickRange) return -1.0f;
                    return d2 * (IsDog(npc) ? 0.25f : 1.0f);
                };
                // drop the ones that died, left, went far, or a melee / execution stream took over
                for (int k = 0; k < kStreams; ++k) {
                    const StringId64 n = g_csNpc[k];
                    if (!n) continue;
                    // follow the enemy's current game object (the game swaps it now and then;
                    // the capture stopped and the partner saw a frozen pose)
                    {
                        const uintptr_t o = static_cast<uintptr_t>(DcManager::LookupObject(n));
                        if (o && o != g_csObj[k]) {
                            if (g_csObj[k]) TO1_LOG("[combat-anim] channel %d: %016llX has a new game object -> capturing that one\n",
                                k, static_cast<unsigned long long>(n));
                            g_csObj[k] = o;
                            NetSetCombatPoseObj(k, o);
                        }
                    }
                    const bool seen = mate && ENTITY::DOES_EXIST(n) && onScreen(n);
                    if (seen) g_csOffSince[k] = -1.0f;
                    else if (g_csOffSince[k] < 0.0f) g_csOffSince[k] = g_clock;
                    const float keep = seen ? kViewKeepRange : kKeepRange;
                    if (!mate || !ENTITY::DOES_EXIST(n) || IsDead(n) || n == g_vpNpc || dist2(n) > keep * keep) {
                        NetSetCombatPoseObj(k, 0);
                        g_csNpc[k] = 0;
                    }
                }
                if (mate) {
                    // the best candidates not streamed yet
                    std::vector<std::pair<float, StringId64>> cands;
                    for (StringId64 npc : FEDRA::GET_ALL_ENEMIES()) {
                        if (!npc || IsPuppet(npc) || !ENTITY::DOES_EXIST(npc) || IsDead(npc)) continue;
                        if (npc == g_vpNpc) continue;
                        bool taken = false;
                        for (StringId64 n : g_csNpc) if (n == npc) taken = true;
                        if (taken) continue;
                        const float sc = score(npc);
                        if (sc >= 0.0f) cands.push_back({ sc, npc });
                    }
                    std::sort(cands.begin(), cands.end());
                    size_t ci = 0;
                    auto assign = [&](int k, StringId64 npc, const char* why) {
                        g_csNpc[k] = npc;
                        g_csOffSince[k] = onScreen(npc) ? -1.0f : g_clock;
                        g_csObj[k] = static_cast<uintptr_t>(DcManager::LookupObject(npc));
                        NetSetCombatPoseObj(k, g_csObj[k]);
                        TO1_LOG("[combat-anim] channel %d: streaming %016llX's animation to the partner (%.1f m from them%s%s)\n",
                            k, static_cast<unsigned long long>(npc), std::sqrt(dist2(npc)), onScreen(npc) ? ", on their screen" : "", why);
                    };
                    // free channels first
                    for (int k = 0; k < kStreams && ci < cands.size(); ++k)
                        if (!g_csNpc[k]) assign(k, cands[ci++].second, "");
                    // then an on-screen enemy without a stream takes the channel of one that has
                    // been off the partner's screen for a while (not at once: no flip-flopping)
                    while (ci < cands.size() && onScreen(cands[ci].second)) {
                        int worst = -1;
                        for (int k = 0; k < kStreams; ++k)
                            if (g_csNpc[k] && g_csOffSince[k] >= 0.0f && g_clock - g_csOffSince[k] > kOffscreenSwap
                                && (worst < 0 || g_csOffSince[k] < g_csOffSince[worst])) worst = k;
                        if (worst < 0) break;
                        NetSetCombatPoseObj(worst, 0);
                        assign(worst, cands[ci++].second, ", replacing one off their screen");
                    }
                }
            }
            if (g_clock < g_csNextSend) return;
            g_csNextSend = g_clock + 1.0f / 15.0f;   // interpolated on the partner, so 15 Hz is smooth
            for (int k = 0; k < kStreams; ++k) {
                if (!g_csNpc[k]) continue;
                // the finished pose (works whatever animations the partner's copy has loaded --
                // cover / peek / aim sets are only loaded once an enemy's own AI is in combat)
                static float q[kCoopPoseJoints][4];
                float t0[3];
                int n = 0;
                if (!NetGetCombatPose(k, &n, t0, q)) continue;
                SendCombatPose(g_csNpc[k], ++g_csSeq[k], n, t0, q);
            }
        }

        void StopRxCombat(int k, const char* why)
        {
            if (!g_crNpc[k]) return;
            NetClearRemoteCombatPose(k);
            net::hooks::SetGuardedLedEnemy(k, 0);
            long skip[3];
            NetTakeCombatPoseSkips(k, skip);
            TO1_LOG("[combat-pose] stream %d: stop posing %016llX%s (%s, %d poses, %ld frames written, skipped: %ld stale, %ld torn, %ld rig)\n", k,
                static_cast<unsigned long long>(g_crNpc[k]), IsDog(g_crNpc[k]) ? " (dog)" : "", why, g_crLists[k],
                NetTakeCombatPoseApplied(k), skip[0], skip[1], skip[2]);
            g_crNpc[k] = 0;
        }

        void TickRxCombat()
        {
            for (int k = 0; k < kStreams; ++k) {
                const StringId64 n = g_crNpc[k];
                if (!n) continue;
                if (!ENTITY::DOES_EXIST(n)) { StopRxCombat(k, "gone"); continue; }
                if (IsDead(n)) { StopRxCombat(k, "dead"); continue; }
                if (n == g_rvNpc) { StopRxCombat(k, "an execution stream has it"); continue; }
                // the host shows the partner's melee victim only while it is streamed (then its own again)
                if (net::session::IsHost()) {
                    NetSetCombatPoseShown(k, g_clock - g_crLast[k] < 0.25f);
                    if (g_clock - g_crLast[k] > 0.6f) StopRxCombat(k, "melee reaction over");
                    continue;
                }
                if (coop::LocalEnemyAi() && !g_followers.count(n)) {    // M3.137: nobody leads it now
                    NetSetCombatPoseShown(k, false);
                    net::hooks::SetGuardedLedEnemy(k, 0);
                }
                if (g_clock - g_crLast[k] > 1.5f) StopRxCombat(k, "stream ended");   // was 0.6 s: hiccups dropped the pose
            }
        }
    }

    void OnCombatPose(uint8_t senderSlot, const uint8_t* data, size_t size)
    {
        (void)senderSlot;                                  // (enemies=local: shown only while TickLed says so)
        if (size < offsetof(CoopVictimPosePayload, q)) return;
        static CoopVictimPosePayload pkt;
        memcpy(&pkt, data, (std::min)(size, sizeof(pkt)));
        pkt.npc = MapIn(pkt.npc);                          // M3.125
        const int n = pkt.count;
        if (!pkt.npc || n <= 0 || n > kCoopPoseJoints || size < offsetof(CoopVictimPosePayload, q) + sizeof(uint32_t) * n) return;
        if (!ENTITY::DOES_EXIST(pkt.npc) || IsDead(pkt.npc) || IsPuppet(pkt.npc)) return;
        if (pkt.npc == g_rvNpc) return;                    // the execution stream wins
        const uintptr_t body = static_cast<uintptr_t>(DcManager::LookupObject(pkt.npc));
        const NetPoseMap* map = nullptr;
        if (!body || !NetPoseMapFor(pkt.skelId, body, &map)) return;   // M3.137: another body, names not here yet
        int k = -1;
        for (int i = 0; i < kStreams; ++i) if (g_crNpc[i] == pkt.npc) { k = i; break; }
        if (k < 0) {
            for (int i = 0; i < kStreams; ++i) if (!g_crNpc[i]) { k = i; break; }
            if (k < 0) return;
            NetSetCombatPoseShown(k, !coop::LocalEnemyAi());
            g_crNpc[k] = pkt.npc;
            g_crLists[k] = 0;
            NetTakeCombatPoseApplied(k);
            { long skip[3]; NetTakeCombatPoseSkips(k, skip); }
            TO1_LOG("[combat-pose] stream %d: has the partner's pose of %016llX\n", k, static_cast<unsigned long long>(pkt.npc));
        }
        const uintptr_t obj = static_cast<uintptr_t>(DcManager::LookupObject(pkt.npc));
        uintptr_t ac = 0;
        if (obj) { __try { ac = *reinterpret_cast<const uintptr_t*>(obj + 0x1B8); } __except (EXCEPTION_EXECUTE_HANDLER) { ac = 0; } }
        if (!ac) return;
        static float q[kCoopPoseJoints][4];
        for (int j = 0; j < n; ++j) UnpackPoseQuat(pkt.q[j], q[j]);
        NetSetRemoteCombatPose(k, ac, n, pkt.t0, q, map);
        g_crLast[k] = g_clock;
        ++g_crLists[k];
    }

    void OnCombatAnim(uint8_t senderSlot, const uint8_t* data, size_t size)
    {
        (void)senderSlot;
        return;                                                        // replaced by OnCombatPose (M3.58)
        if (size < kCoopEnemyAnimHeader) return;
        static CoopEnemyAnimPayload pkt;
        memcpy(&pkt, data, (std::min)(size, sizeof(pkt)));
        const size_t need = kCoopEnemyAnimHeader + (pkt.bits + 7u) / 8u;
        if (!pkt.npc || !pkt.bits || size < need) return;
        if (!ENTITY::DOES_EXIST(pkt.npc) || IsDead(pkt.npc) || IsPuppet(pkt.npc)) return;
        if (pkt.npc == g_rxAnimNpc || pkt.npc == g_rvNpc) return;      // melee / execution streams win
        int k = -1;
        for (int i = 0; i < kStreams; ++i) if (g_crNpc[i] == pkt.npc) { k = i; break; }
        if (k < 0) {
            for (int i = 0; i < kStreams; ++i) if (!g_crNpc[i]) { k = i; break; }
            if (k < 0) return;                                             // all slots busy
            const int slot = kFirstStreamSlot + k;
            NetAnimClearSlot(slot);
            g_crNpc[k] = pkt.npc;
            g_crLists[k] = 0;
            TO1_LOG("[combat-anim] slot %d: replaying the host's %016llX (fighting us) on our copy\n", slot, static_cast<unsigned long long>(pkt.npc));
        }
        const int slot = kFirstStreamSlot + k;
        g_crLast[k] = g_clock;
        if (!NetSetSlotOwnRig(slot, pkt.npc)) return;                  // rig learned next frame
        if (NetAnimRxIngest(slot, pkt.seq)) {
            NetSetRemoteAnimCmds(slot, pkt.data, pkt.bits, pkt.skelId, 0, pkt.sendMs);
            ++g_crLists[k];
        }
        NetApplyRemoteAnim(slot, pkt.npc, pkt.spine);
        NetSetSlotStreamAlive(slot, true);
    }

    void Reset()
    {
        g_known.clear();
        g_missingSince.clear();
        g_dmgAccum = 0.0f;
        g_posAccum = 0.0f;
        g_followers.clear();
        for (auto& p : g_followerPtrs) p.store(0, std::memory_order_relaxed);
        g_alive = AliveSnap{};
        g_alertSent.clear();
        g_alertApplied.clear();
        g_localSeenAt = -100.0f;
        for (auto& p : g_stealth) p = PartnerStealth{};
        g_nextStealthSend = 0.0f;
        g_sentSeen = false;
        g_spawnTries.clear();
        g_nextReconcile = 0.0f;
        g_nrIn.clear(); g_nrOut.clear(); g_hostOnlySince.clear();   // M3.134: pairs of the last encounter
        g_nrDone.clear(); g_hostSeen.clear(); g_settled.clear(); g_firstSeen.clear(); g_fight.clear(); g_localHitAt.clear();   // M3.137
        g_hostMeleeAt.clear(); g_mateMeleeAt.clear(); g_mateFights.clear(); NetBonesReset();
        for (int k = 0; k < kStreams; ++k) net::hooks::SetGuardedLedEnemy(k, 0);
    }

    int RemoveAll()
    {
        int n = 0;
        for (StringId64 npc : FEDRA::GET_ALL_ENEMIES()) {
            if (!npc || IsPuppet(npc) || !ENTITY::DOES_EXIST(npc) || IsDead(npc)) continue;
            ENTITY::KILL_ENTITY(npc);
            g_known[npc] = { 0.0f, true };                 // not reported as our own kill
            g_followers.erase(npc);
            ++n;
        }
        return n;
    }

    // M3.137 (No Return, joined player): how many more living enemies the host has than we, from its
    // last list. False = not known now.
    bool HostEnemyLead(int* lead)
    {
        if (!g_alive.have || g_clock - g_alive.at > 3.0f) return false;
        int host = 0, ours = 0;
        for (auto& [hn, pos] : g_alive.enemies) {
            const auto dn = g_nrDone.find(hn);
            if (dn == g_nrDone.end() || g_clock - dn->second > 5.0f) ++host;       // (just killed here: gone there too)
        }
        for (StringId64 npc : FEDRA::GET_ALL_ENEMIES())
            if (npc && !IsPuppet(npc) && ENTITY::DOES_EXIST(npc) && !IsDead(npc)) ++ours;
        *lead = host - ours;
        return true;
    }

    // Self-test (nr_selftest=1, alone in an encounter): enemy A plays "the host's enemy", B is our
    // copy of it. A's pose and place (2 m aside) go through the same code as real packets.
    static uint64_t RootJointName(uintptr_t obj)
    {
        if (!obj) return 0;
        __try {
            const uintptr_t skel = *reinterpret_cast<const uintptr_t*>(*reinterpret_cast<const uintptr_t*>(obj + 0x1C0) + 0x28);
            return **reinterpret_cast<const uint64_t* const*>(skel + 0x68);
        } __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
    }

    static float FinishedRootY(uintptr_t obj)
    {
        __try { return *reinterpret_cast<const float*>(*reinterpret_cast<const uintptr_t*>(*reinterpret_cast<const uintptr_t*>(obj + 0x1C0) + 0xE0) + 36); }
        __except (EXCEPTION_EXECUTE_HANDLER) { return -1.0f; }
    }

    // Self-test of the above, alone in an encounter: `mate` = a copy of us standing next to us, hit
    // reports from "the partner" for every enemy near us, the four ways in turn.
    bool SelfTestMateTick(float dt, StringId64 mate)
    {
        if (!(dt > 0.0f) || dt > 1.0f) return false;
        g_clock += dt;
        static float s_start = -1.0f, s_nextHit = 0.0f;
        static int s_mode = -1;
        struct St { int frames, us, mate, none, swing, swings; } static s_st[4] = {};
        static std::unordered_map<StringId64, bool> s_in;
        g_testMate = mate;
        ScanFights();
        std::vector<StringId64> v;
        for (StringId64 n : FEDRA::GET_ALL_ENEMIES())
            if (n && n != mate && !IsPuppet(n) && ENTITY::DOES_EXIST(n) && !IsDead(n) && (DC::Call<"npc-in-combat?">(n) & 0xFF)) v.push_back(n);
        if (s_start < 0.0f) { if (v.empty()) return false; s_start = g_clock; TO1_LOG("[test] mate: %zu enemies in combat, copy %016llX\n", v.size(), static_cast<unsigned long long>(mate)); }
        const float el = g_clock - s_start;
        const int mode = static_cast<int>(el / 5.0f) % 4;
        if (mode != s_mode) {
            for (StringId64 n : v) { DC::Call<"npc-force-target">(n, 0ull); DC::Call<"npc-prefer-target">(n, 0ull); }
            g_mateFights.clear(); g_mateMeleeAt.clear();
            s_mode = g_mateMode = mode; s_nextHit = 0.0f;
        }
        if (g_clock >= s_nextHit) {                       // "the partner" punches them, as OnEvent does it
            s_nextHit = g_clock + 1.5f;
            for (StringId64 n : v) {
                const float h = ENTITY::GET_HEALTH(n);
                if (h > 5.0f) ApplyHitWithReaction(n, h, static_cast<uintptr_t>(DcManager::LookupObject(mate)), "test");
                if (!IsDead(n)) MateMelee(n);
            }
        }
        TickMateFights();
        for (StringId64 n : v) {
            if (std::fmod(el, 5.0f) < 0.5f) break;         // (switching over)
            St& s = s_st[mode];
            const uint64_t tgt = DC::Call<"npc-get-target-entity-object">(n);
            ++s.frames;
            if (tgt == SID("player")) ++s.us; else if (tgt == mate) ++s.mate; else ++s.none;
            const bool in = (DC::Call<"character-in-melee-attack-as-attacker?">(n) & 0xFF) && (DC::Call<"character-in-melee-attack-of-other-character?">(n, SID("player")) & 0xFF);
            if (in) { ++s.swing; if (!s_in[n]) ++s.swings; }
            s_in[n] = in;
        }
        if (el < 80.0f) return false;
        static const char* names[4] = { "nothing (M3.139)", "prefer", "force", "force + stop the swing" };
        for (int i = 0; i < 4; ++i)
            TO1_LOG("[test] mate %s: %d enemy-frames, target us %.0f%%, the friend %.0f%%, other %.0f%% | swinging at us %.1f%%, %d swings begun\n", names[i], s_st[i].frames,
                100.0f * s_st[i].us / (std::max)(1, s_st[i].frames), 100.0f * s_st[i].mate / (std::max)(1, s_st[i].frames), 100.0f * s_st[i].none / (std::max)(1, s_st[i].frames),
                100.0f * s_st[i].swing / (std::max)(1, s_st[i].frames), s_st[i].swings);
        for (StringId64 n : v) DC::Call<"npc-force-target">(n, 0ull);
        g_mateMode = 3; g_testMate = 0;
        return true;
    }

    bool SelfTestTick(float dt)
    {
        if (!(dt > 0.0f) || dt > 1.0f) return false;
        g_clock += dt;
        static StringId64 s_a = 0, s_b = 0;
        static uintptr_t s_obj = 0;
        static float s_start = -1.0f, s_next = 0.0f, s_begin = -1.0f;
        static uint32_t s_seq = 0;
        static int s_phase = -1, s_frames = 0, s_drawN = 0, s_trace = 0;
        static float s_drawSum = 0.0f, s_drawMax = 0.0f, s_want[3] = {};
        static bool s_haveWant = false;
        static float s_ownSum = 0.0f, s_ownLast = 0.0f;
        static int s_ownN = 0;
        static float s_leakSum = 0.0f, s_leakMax = 0.0f, s_stepMax = 0.0f, s_last[3] = {}, s_errSum = 0.0f, s_errMax = 0.0f;
        if (s_begin < 0.0f) { s_begin = g_clock; NetBonesLoopback(true); }
        NetBonesTick(dt);
        ScanFights();
        const auto bad = [](StringId64 n) { return !n || !ENTITY::DOES_EXIST(n) || IsDead(n); };
        if (bad(s_a) || bad(s_b)) {
            if (s_a) { TO1_LOG("[test] mirror: one of the pair is gone\n"); NetSetCombatPoseObj(0, 0); }
            s_a = s_b = 0; s_phase = -1; s_obj = 0;
            std::vector<StringId64> v;
            for (StringId64 n : FEDRA::GET_ALL_ENEMIES()) if (!bad(n) && !IsPuppet(n) && !IsDog(n)) v.push_back(n);
            uint32_t ska = 0;
            for (StringId64 n : v) {                       // two different bodies if there are any
                const uint32_t sk = NetPoseSkeleton(static_cast<uintptr_t>(DcManager::LookupObject(n)));
                if (!s_a) { s_a = n; ska = sk; }
                else if (!s_b || sk != ska) { s_b = n; if (sk != ska) break; }
            }
            if (!s_b) { s_a = 0; return g_clock - s_begin > 240.0f; }
            s_start = g_clock;
            TO1_LOG("[test] mirror: %zu enemies here; %016llX leads %016llX, skeletons %08X / %08X\n", v.size(), static_cast<unsigned long long>(s_a),
                static_cast<unsigned long long>(s_b), ska, NetPoseSkeleton(static_cast<uintptr_t>(DcManager::LookupObject(s_b))));
        }
        const uintptr_t objA = static_cast<uintptr_t>(DcManager::LookupObject(s_a));
        if (objA != s_obj) { s_obj = objA; NetSetCombatPoseObj(0, objA); }
        const float el = g_clock - s_start;
        const int phase = static_cast<int>(el / 7.0f);     // even: fights the host (led), odd: fights us (own AI)
        const Follower* f = nullptr;
        if (const auto it = g_followers.find(s_b); it != g_followers.end()) f = &it->second;
        if (phase != s_phase) {
            if (s_phase >= 0 && s_frames) {
                long skip[3]; int k = StreamOf(s_b);
                if (k >= 0) NetTakeCombatPoseSkips(k, skip); else skip[0] = skip[1] = skip[2] = -1;
                TO1_LOG("[test] mirror phase %d (%s): %d led frames, off the lead %.2f m avg %.2f max, moved by its own AI %.3f avg %.3f max, biggest step %.2f m, pose written %ld, skipped %ld/%ld/%ld, fights %u\n",
                    s_phase, (s_phase & 1) ? "own" : "led", s_frames, s_errSum / s_frames, s_errMax, s_leakSum / s_frames, s_leakMax, s_stepMax,
                    k >= 0 ? NetTakeCombatPoseApplied(k) : -1L, skip[0], skip[1], skip[2], FightOf(s_b));
            }
            else if (s_phase >= 0) TO1_LOG("[test] mirror phase %d (%s): 0 led frames, fights %u\n", s_phase, (s_phase & 1) ? "own" : "led", FightOf(s_b));
            if (const auto it = g_followers.find(s_b); it != g_followers.end())
                TO1_LOG("[test]   drawn %.3f m from its place on average, %.3f at most (%d frames); last reason not led: %s | own AI: %.2f m off avg, %.2f at the end\n", s_drawN ? s_drawSum / s_drawN : -1.0f, s_drawMax, s_drawN, it->second.ledWhy, s_ownN ? s_ownSum / s_ownN : -1.0f, s_ownLast);
            s_ownSum = s_ownLast = 0.0f; s_ownN = 0;
            s_drawSum = s_drawMax = 0.0f; s_drawN = 0; s_trace = 24;
            g_testForce = true;
            s_phase = phase; s_frames = 0; s_leakSum = s_leakMax = s_stepMax = s_errSum = s_errMax = 0.0f;
            if (phase >= 4) {
                g_testForce = false; NetSetCombatPoseObj(0, 0); NetBonesLoopback(false); return true; }
        }
        const Transform tb = LOCATOR::GET_TRANSFORM(s_b);
        const float now[3] = { tb.Position.x, tb.Position.y, tb.Position.z };
        if (f && f->led) {
            const float leak = Dist3(now, f->ledPos), step = Dist3(now, s_last), err = Dist3(now, f->targetPos);
            if (s_frames) { s_leakSum += leak; s_leakMax = (std::max)(s_leakMax, leak); s_stepMax = (std::max)(s_stepMax, step); }
            s_errSum += err; s_errMax = (std::max)(s_errMax, err);
            ++s_frames;
            // where its root joint is drawn against where it should be
            const uintptr_t objB = static_cast<uintptr_t>(DcManager::LookupObject(s_b));
            const float* drawn = nullptr;
            const uint64_t root = RootJointName(objB);
            if (root) drawn = DC::Call<"get-joint-position", float>(s_b, root);
            if (drawn && s_haveWant && s_frames > 60) {
                const float dx = drawn[0] - s_want[0], dz = drawn[2] - s_want[2], d = std::sqrt(dx * dx + dz * dz);
                s_drawSum += d; s_drawMax = (std::max)(s_drawMax, d); ++s_drawN;
            }
            if (s_frames > 120 && s_trace > 0) {
                --s_trace;
                TO1_LOG("[test]     dt %.4f object %.3f %.3f %.3f (%.3f from where we put it, %.3f since last frame) lead %.3f %.3f drawn %.3f %.3f %.3f\n", dt, now[0], now[1], now[2],
                    leak, step, f->ledPos[0], f->ledPos[2], drawn ? drawn[0] : 0.0f, drawn ? drawn[1] : 0.0f, drawn ? drawn[2] : 0.0f);
            }
            memcpy(s_want, f->ledPos, sizeof s_want); s_haveWant = true;
        }
        else {
            s_haveWant = false;
            if (f && f->haveTarget) { s_ownLast = Dist3(now, f->targetPos); s_ownSum += s_ownLast; ++s_ownN; }
        }
        memcpy(s_last, now, sizeof s_last);
        if (g_clock >= s_next) {
            s_next = g_clock + kPositionInterval;
            const Transform ta = LOCATOR::GET_TRANSFORM(s_a);
            static uint8_t raw[sizeof(CoopEnemiesPayload)];
            CoopEnemyState s{};
            s.npc = s_b;
            s.pos[0] = ta.Position.x + 2.0f; s.pos[1] = ta.Position.y; s.pos[2] = ta.Position.z;
            s.yaw = YawOf(ta.Rotation);
            s.flags = (phase & 1) ? 8 : (4 | 8);
            const uint16_t one = 1;
            memset(raw, 0, offsetof(CoopEnemiesPayload, enemies));
            memcpy(raw, &one, sizeof one);
            memcpy(raw + offsetof(CoopEnemiesPayload, enemies), &s, sizeof s);
            OnHostState(raw, offsetof(CoopEnemiesPayload, enemies) + sizeof s);
            static CoopVictimPosePayload p;
            static float q[kCoopPoseJoints][4];
            int n = 0;
            if (NetGetCombatPose(0, &n, p.t0, q)) {
                static int s_h = 0;
                if (f && f->led && ++s_h % 20 == 0) {
                    const uint64_t ra = RootJointName(objA), rb = RootJointName(static_cast<uintptr_t>(DcManager::LookupObject(s_b)));
                    const float* ha = ra ? DC::Call<"get-joint-position", float>(s_a, ra) : nullptr;
                    const float hya = ha ? ha[1] - ta.Position.y : 0.0f;
                    const float* hb = rb ? DC::Call<"get-joint-position", float>(s_b, rb) : nullptr;
                    TO1_LOG("[test]     hips above the ground: lead %.3f, copy %.3f, streamed %.3f\n", hya, hb ? hb[1] - tb.Position.y : 0.0f, p.t0[1]);
                    TO1_LOG("[test]     hips in the finished pose: %.3f\n", FinishedRootY(static_cast<uintptr_t>(DcManager::LookupObject(s_b))));
                }
                p.npc = s_b; p.seq = ++s_seq; p.count = static_cast<uint16_t>(n); p.skelId = NetPoseSkeleton(objA);
                for (int j = 0; j < n; ++j) p.q[j] = PackPoseQuat(q[j]);
                OnCombatPose(0, reinterpret_cast<const uint8_t*>(&p), offsetof(CoopVictimPosePayload, q) + sizeof(uint32_t) * n);
            }
        }
        TickRxCombat();
        TickFollowers(dt);
        return false;
    }

    void Tick(float dt)
    {
        if (!(dt > 0.0f) || dt > 1.0f) return;             // paused / loading
        g_clock += dt;
        NetBonesTick(dt);       // M3.137
        TickTxEnemyAnim();      // first: a melee victim must be known before TickDamage sees it die
        TickGrabDetect();       // M3.79: an enemy grabbing us -> its pose to the partner
        TickVictimPose();
        TickRxVictimPose();
        TickMateFights();                                  // M3.140
        TickCombatStream();
        TickRxCombat();
        TickDamage(dt);
        TickRxEnemyAnim();
        TickAlerts();           // M3.95: shared alerts
        TickStealth();          // M3.102: tell the partner whether enemies here fight our player
        if (net::session::IsHost()) {
            TickHostPositions(dt);
            static float s_nextIds = 0.0f;
            if (g_clock >= s_nextIds) { s_nextIds = g_clock + 0.5f; RefreshEnemyIds(); }
            FlushEnemyShots();
            // M3.137: also twice a second (it came every 2 s): pairs and the spawn timing follow it
            static float s_nextAlive = 0.0f;
            if (g_clock >= s_nextAlive || s_nextAlive - g_clock > 1.0f) { s_nextAlive = g_clock + 0.5f; SendAliveSnapshot(); }
        }
        else {
            TickFollowers(dt);
            if (coop::IsPlacedWithHost() && g_clock >= g_nextReconcile) {
                g_nextReconcile = g_clock + 2.0f;
                Reconcile();
            }
        }
    }

    void OnHostState(const uint8_t* data, size_t size)
    {
        if (size < offsetof(CoopEnemiesPayload, enemies)) return;
        uint16_t count = 0;
        memcpy(&count, data, sizeof(count));
        const size_t need = offsetof(CoopEnemiesPayload, enemies) + static_cast<size_t>(count) * sizeof(CoopEnemyState);
        if (count > kMaxCoopEnemyStates || size < need) return;
        for (uint16_t i = 0; i < count; ++i) {
            CoopEnemyState s;
            memcpy(&s, data + offsetof(CoopEnemiesPayload, enemies) + i * sizeof(CoopEnemyState), sizeof(s));
            const StringId64 hostName = s.npc;
            s.npc = MapIn(s.npc);                          // M3.125
            if (!s.npc || IsPuppet(s.npc) || !std::isfinite(s.pos[0]) || !std::isfinite(s.pos[1]) ||
                !std::isfinite(s.pos[2]) || !std::isfinite(s.yaw)) continue;
            if (!ENTITY::DOES_EXIST(s.npc)) continue;      // not spawned on this machine (yet)
            Follower& f = g_followers[s.npc];
            if (f.haveTarget) {                            // the host enemy's pace, from its last two positions
                const float age = g_clock - f.lastSeen;
                if (age > 0.02f && age < 1.0f) {
                    const float dx = s.pos[0] - f.targetPos[0], dz = s.pos[2] - f.targetPos[2];
                    const float v = std::sqrt(dx * dx + dz * dz) / age;
                    f.hostSpeed = f.hostSpeed * 0.5f + v * 0.5f;
                    // M3.96: its velocity, to aim at where it is NOW (reports are ~0.1-0.2 s old);
                    // a jump (respawn, teleport) is not a velocity
                    if (v < 9.0f) {
                        f.hostVel[0] = f.hostVel[0] * 0.5f + (dx / age) * 0.5f;
                        f.hostVel[1] = f.hostVel[1] * 0.5f + (dz / age) * 0.5f;
                    }
                    else { f.hostVel[0] = f.hostVel[1] = 0.0f; }
                }
            }
            memcpy(f.targetPos, s.pos, sizeof(f.targetPos));
            f.targetYaw = s.yaw;
            f.hostArmed = (s.flags & 2) != 0;
            f.hostFight = (s.flags & 4) ? 1 : ((s.flags & 8) ? 2 : 0);   // M3.137
            if (!(s.flags & 1)) g_hostSeen[hostName] = g_clock;
            f.lastSeen = g_clock;
            f.haveTarget = true;
        }
    }

    bool MeleeStreamActive() { return g_txAnimNpc != 0 || g_rxAnimNpc != 0; }
    bool LocalGrabActive() { return g_vpGrab && g_vpNpc != 0; }

    void NotePartnerShot(uint8_t senderSlot)
    {
        if (senderSlot < kMaxNetPlayers) g_lastPartnerShot[senderSlot] = g_clock;
    }

    void OnEnemyAnim(uint8_t senderSlot, const uint8_t* data, size_t size)
    {
        if (size < kCoopEnemyAnimHeader) return;
        static CoopEnemyAnimPayload pkt;
        memcpy(&pkt, data, (std::min)(size, sizeof(pkt)));
        pkt.npc = MapIn(pkt.npc);                          // M3.125
        const size_t need = kCoopEnemyAnimHeader + (pkt.bits + 7u) / 8u;
        if (!pkt.npc || !pkt.bits || size < need) return;
        if (!ENTITY::DOES_EXIST(pkt.npc) || IsDead(pkt.npc) || IsPuppet(pkt.npc)) return;
        MateMelee(pkt.npc);                                // M3.140
        if (coop::LocalEnemyAi() && coop::EnemyAnimOn() && StreamOf(pkt.npc) >= 0) {   // M3.137: its pose is streamed, on any body
            g_hostMeleeAt[pkt.npc] = g_clock;
            return;
        }
        if (pkt.npc != g_rxAnimNpc) {
            StopRxEnemyAnim("another enemy");
            NetAnimClearSlot(kRxAnimSlot);                 // fresh sequence baseline / banks
            g_rxAnimNpc = pkt.npc;
            g_rxAnimLists = 0;
            g_rxHavePlace = false;
            g_rxSender = senderSlot;
            g_rxNextPosLog = 0.0f;
            TO1_LOG("[enemy-anim] partner's melee reaction on %016llX -> replaying it here\n", static_cast<unsigned long long>(pkt.npc));
        }
        g_rxAnimLast = g_clock;
        if (std::isfinite(pkt.pos[0]) && std::isfinite(pkt.pos[1]) && std::isfinite(pkt.pos[2]) && std::isfinite(pkt.rot[3])) {
            memcpy(g_rxPos, pkt.pos, sizeof g_rxPos);
            memcpy(g_rxRot, pkt.rot, sizeof g_rxRot);
            g_rxHavePlace = true;
        }
        if (!NetSetSlotOwnRig(kRxAnimSlot, pkt.npc)) return;   // rig learned next frame
        if (NetAnimRxIngest(kRxAnimSlot, pkt.seq)) {
            NetSetRemoteAnimCmds(kRxAnimSlot, pkt.data, pkt.bits, pkt.skelId, 0, pkt.sendMs);
            ++g_rxAnimLists;
        }
        NetApplyRemoteAnim(kRxAnimSlot, pkt.npc, pkt.spine);
        NetSetSlotStreamAlive(kRxAnimSlot, true);
    }

    void OnEvent(uint8_t senderSlot, const uint8_t* data, uint8_t size)
    {
        const size_t n = size / sizeof(CoopEnemyEntry);
        if (n && coop::InRestartFence("enemy damage / kills from the partner")) return;
        for (size_t i = 0; i < n; ++i) {
            CoopEnemyEntry e;
            memcpy(&e, data + i * sizeof(CoopEnemyEntry), sizeof(e));
            e.npc = MapIn(e.npc);                          // M3.125
            if (!e.npc || IsPuppet(e.npc) || !ENTITY::DOES_EXIST(e.npc)) continue;

            Known& k = g_known[e.npc];
            if (IsDead(e.npc)) { k.dead = true; continue; }

            if (e.dead) {
                k.dead = true;                             // recorded first: our own Tick must not echo it
                k.health = 0.0f;
                ApplyDeath(e.npc);
                continue;
            }
            const float local = ENTITY::GET_HEALTH(e.npc);
            if (e.health < local - 0.01f) {
                const bool shot = senderSlot < kMaxNetPlayers && g_clock - g_lastPartnerShot[senderSlot] < kShotWindow;
                if (shot) {
                    ENTITY::SET_HEALTH(e.npc, e.health);
                    TO1_LOG("[enemies] partner shot %016llX: %.1f -> %.1f\n", static_cast<unsigned long long>(e.npc), local, e.health);
                }
                else ApplyHitWithReaction(e.npc, e.health, PuppetOf(senderSlot), "partner");
            }
            k.health = (std::min)(local, ENTITY::GET_HEALTH(e.npc));
        }
    }
}
