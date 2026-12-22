// ============================================================================
//  anim-hooks.cpp -- the two engine anim hooks (hk_CreateAnimCmds and
//  hk_PostAnim), NetPuppetAnimInstall, NetAnimTickEarly, and the frame clock
//  the anim thread reads.
//
//  Both hook bodies run OFF the game thread (the async anim job and the
//  post-anim job). The hooks are installed once and NEVER removed: an inline
//  hook cannot be torn down while a job may still be inside it.
// ============================================================================
#include "anim.hpp"
#include "anim-internal.hpp"
#include "net-debug.hpp"
#include <safetyhook.hpp>
#include <intrin.h>            // _InterlockedExchange / _ReadWriteBarrier

// ============================================================================
//  Shared CreateAnimCmds hook. One machine is BOTH a sender (its own local
//  player -> capture the list to ship) and a receiver (the remote's NPC puppet
//  -> replay the received list). The two AnimControls are distinct objects, so
//  a pointer compare on `this` decides which role this call plays. Every other
//  character's CreateAnimCmds runs untouched.
// ============================================================================
// >>> KILL SWITCH: false = the whole AnimCmdList pipeline is inert (no hooks
// installed, nothing captured, sent, replayed, or written). Set false to take the
// whole feature out of the picture (e.g. to attribute a crash to it or rule it out).
bool g_animSyncEnabled = true;

static SafetyHookInline g_hkCreateAnimCmds;

// Diagnostics (copy flicker): per replay slot, how its frames went since the last read.
static volatile long g_rsOk[kMaxNetPlayers], g_rsFail[kMaxNetPlayers], g_rsTorn[kMaxNetPlayers],
                     g_rsHold[kMaxNetPlayers], g_rsNative[kMaxNetPlayers];
void NetTakeReplayStats(int slot, long* ok, long* fail, long* torn, long* hold, long* native)
{
    if (slot < 0 || slot >= kMaxNetPlayers) return;
    *ok = _InterlockedExchange(&g_rsOk[slot], 0);     *fail = _InterlockedExchange(&g_rsFail[slot], 0);
    *torn = _InterlockedExchange(&g_rsTorn[slot], 0); *hold = _InterlockedExchange(&g_rsHold[slot], 0);
    *native = _InterlockedExchange(&g_rsNative[slot], 0);
}

// Frame clock for the anim thread's staleness ladder, published once per frame
// by NetAnimTickEarly below. A plain monotonic MILLISECOND counter, NOT
// GetTickCount64 called from the anim job -- the anim path must stay
// syscall-free; it only ever reads this long. Truncated to 31 bits so the
// subtraction in the hook stays well-defined for ~24 days of uptime.
volatile long g_nowMs = 0;

// Capture timestamps for the pose interpolator (AnimCmdPayload::sendMs, enemy-anim packets).
// Twelve Weeks used GetTickCount64, which only ticks every ~15.6 ms: at high frame rates several
// consecutive lists got the same stamp, the ring kept the first one's time but the bank the
// last one's pose, and the replayed puppet flickered. Its value (ms since boot) is also too
// big for the receiver's float play clock after a few days of uptime. This is a 1 ms
// QueryPerformanceCounter clock counted from the first call (game start).
uint32_t NetAnimClockMs()
{
    static LARGE_INTEGER freq{}, start{};
    if (!freq.QuadPart) { QueryPerformanceFrequency(&freq); QueryPerformanceCounter(&start); }
    LARGE_INTEGER now; QueryPerformanceCounter(&now);
    return static_cast<uint32_t>((now.QuadPart - start.QuadPart) * 1000 / freq.QuadPart);
}

// The game thread's id, stamped by NetAnimTickEarly -- backs the thread assert
// on AnimReplay::Detach (drive-pointer clears must be synchronous game-thread
// writes that precede the puppet kill).
DWORD g_gameThreadId = 0;

// How long a puppet may hold its last pose before we stop pretending the stream is alive.
// Holding covers ordinary loss (several dropped packets) and is invisible. Past kStaleMs the
// stream is gone: we RELEASE the puppet to the engine's own CreateAnimCmds so it plays its
// native idle. A breathing idle at a replicated position is not "masking a failure" -- it is the
// only non-broken thing to show, and the RELEASED log line makes it far louder than a silent
// statue would be. Hold-vs-stale is this single threshold; there is no intermediate tier.
static constexpr long kAnimStaleMs = 1500;

// See NetSetSlotStreamAlive in anim.hpp. Plain volatile long: one game-thread writer, one
// anim-thread reader, single machine word -- no barrier or interlock is required for a
// value that is only ever a hint about whether to release.
static volatile long g_slotStreamAlive[kMaxNetPlayers] = {};

void NetSetSlotStreamAlive(int slot, bool alive)
{
    if (slot < 0 || slot >= kMaxNetPlayers) return;
    g_slotStreamAlive[slot] = alive ? 1 : 0;
}

static bool SlotStreamAlive(int slot)
{
    return slot >= 0 && slot < kMaxNetPlayers && g_slotStreamAlive[slot] != 0;
}
// Consecutive accepted frames required before a released puppet is re-latched, so a stream
// hovering at the boundary cannot flip between replay and native every frame.
static constexpr long kAnimReacquireFrames = 3;

// The ONLY thing the puppet ever gets besides a replayed list: a minimal, valid
// bind-pose list ({header count=1} + {empty-pose -> slot 0} + {terminator}).
// This is deliberately NOT a second anim-sync method -- it is the "nothing" case.
// Letting the original run instead would hand the puppet its own native NPC anims,
// which is a silent fallback that both masks failures and (because the NPC then
// animates itself) drags it around on root motion.
static uintptr_t EmitBindPoseList(uintptr_t a3) {
    uintptr_t buf = Rd<uintptr_t>(a3);
    uint32_t  cursorIn = Rd<uint32_t>(a3 + 12);
    if (!San(buf)) return 0;

    uint32_t out[6];
    out[0] = MakeCmd(OP_HEADER, 2); out[1] = 1;   // exactly one pose slot
    out[2] = MakeCmd(OP_EMPTY,  2); out[3] = 0;   // real producer -> slot 0, always finite
    out[4] = MakeCmd(OP_TERM,   2); out[5] = 0;   // terminator last; publishes slot 0
    if (!SafeRW(buf + 4ull * cursorIn, out, sizeof(out), true)) return 0;

    Wr<uint32_t>(a3 + 12, cursorIn + 6);
    Wr<uintptr_t>(a3 + 16, 0);
    Wr<uint32_t>(a3 + 24, 0);
    return buf + 4ull * (cursorIn + 1);
}

static uintptr_t __fastcall hk_CreateAnimCmds(uintptr_t a1, uintptr_t a2, uintptr_t a3) {
    if (!g_animSyncEnabled)                                      // kill switch: pure pass-through
        return g_hkCreateAnimCmds.call<uintptr_t>(a1, a2, a3);

    // Co-op enemy copies: learn each own-rig slot's skeleton from its NPC's own call.
    if (a1) for (int s = 0; s < kMaxNetPlayers; ++s)
        if (s_replay[s].probeAC == a1) s_replay[s].ownSkel = Rd<uintptr_t>(a2);

    // RECEIVER: replay the remote list onto the NPC puppet. THIS OR NOTHING --
    // there is no fallback to any other anim-sync method. Find WHICH remote slot's puppet this
    // AnimControl is (a 4-element search on the anim thread is negligible); each has its own list.
    int rxSlot = -1;
    if (a1) for (int s = 0; s < kMaxNetPlayers; ++s) if (a1 == s_replay[s].npcAC) { rxSlot = s; break; }
    if (rxSlot >= 0) {
        AnimReplay& rep = s_replay[rxSlot];
        // Apply any clears the game thread deferred to us -- HERE, before any read of the
        // anim-owned fields (last-good, interp stores, reacquire), so a cleared slot can never
        // replay stale state and the game thread never writes these fields at all.
        rep.ConsumePendingClear();
        // Open the off-hand grip gate. HERE, not in a post-anim hook: the opcode-26 command that
        // consumes it is emitted immediately after this returns, so there is no frame lag, and this
        // lands LATER in the frame than the modifier Update that zeroes the weight.
        OpenPuppetGripGate(a2, rxSlot);
        // Copy the latched bank into a reader-private buffer, then confirm no writer lapped us
        // mid-copy (seqlock: rxGen unchanged across the copy). Only a whole, untorn snapshot reaches
        // ReplayOntoNpc -- a spliced list would int3 the executor. This closes the 2-bank double-flip
        // race (the receive pump can drain 2+ anim packets for one sender in a single frame).
        const long gen0 = rep.rxGen;
        const long bank = rep.rxBank;
        long len = (bank == 0 || bank == 1) ? rep.rxLenB[bank] : 0;
        if (len > 0 && len <= (long)kMaxAnimCmdDwords) {
            memcpy(rep.rxScratch, rep.rxCmd[bank], (size_t)len * 4);
            _ReadWriteBarrier();                                   // finish the copy before re-reading gen
            if (rep.rxGen == gen0) {                               // no writer lapped us -> copy is untorn
                uintptr_t hdr = ReplayOntoNpc(a1, a2, a3, rep.rxScratch, (int)len, rxSlot);
                _InterlockedIncrement(hdr ? &g_rsOk[rxSlot] : &g_rsFail[rxSlot]);
                if (!hdr && rep.ownRig) {
                    static volatile long s_ownReplayFails = 0;
                    if (_InterlockedIncrement(&s_ownReplayFails) <= 6)
                        TO1_LOG("[enemy-anim] slot %d replay failed (%ld dwords) -- holding last good / bind pose\n", rxSlot, len);
                }
                if (hdr) {
                    memcpy(rep.rxLast, rep.rxScratch, (size_t)len * 4);   // promote: last-good
                    rep.rxLastLen = len;
                    // Re-acquire hysteresis: a released puppet needs several consecutive good
                    // frames before we take it back, so a stream sitting on the staleness
                    // boundary cannot pop between replay and native every frame. While we are
                    // still counting, fall through to the ENGINE's own CreateAnimCmds (see the
                    // bottom of this function) -- we must never return 0 here, the caller
                    // dereferences the returned header-count pointer.
                    if (rep.rxReleased) {
                        if (++rep.rxReacquire < kAnimReacquireFrames)
                            return g_hkCreateAnimCmds.call<uintptr_t>(a1, a2, a3);
                        _InterlockedExchange(&rep.rxReleased, 0);
                        rep.rxReacquire = 0;
                    }
                    return hdr;                                    // replayed; skip original
                }
            }
            // else: writer lapped mid-copy -> the copy may be torn -> fall through to HOLD LAST-GOOD.
            else _InterlockedIncrement(&g_rsTorn[rxSlot]);
        }
        // Co-op enemy copy with no usable list this frame: its OWN animation, never a held or
        // bind pose (an enemy is a real NPC here, its native animation is always valid).
        if (rep.ownRig) {
            _InterlockedIncrement(&g_rsNative[rxSlot]);
            return g_hkCreateAnimCmds.call<uintptr_t>(a1, a2, a3);
        }
        // HOLD LAST-GOOD (ND's underrun rule): re-emit the last cleanly-replayed list rather than a
        // bind pose. Holding the previous pose for one frame is invisible; the bind-pose snap was the
        // flicker. Only BEFORE the very first packet (no last-good yet) do we fall to the bind pose.
        //
        // BUT BOUNDED. Holding is correct for lost packets and catastrophic for a dead stream: with
        // no age check this branch rendered the same pose for the rest of the match. The ladder:
        //   age <  kAnimStaleMs -> hold (invisible for ordinary loss, degraded past ~250 ms but
        //                          still better than a snap)
        //   age >= kAnimStaleMs -> RELEASE: fall through to the engine's own CreateAnimCmds so the
        //                          NPC plays its native idle. Position is still replicated by
        //                          ApplyRemote, so it stays put rather than wandering off.
        //   ...AND the slot itself is gone. While the owner is still sending STATE packets the
        //   anim stream is merely stuttering, and releasing would hand the puppet to its native
        //   anim-state machine (which npc-set-script-mode does NOT stop) -- it would start
        //   idling and looking around mid-match. Hold last-good however long that takes; only a
        //   really dead slot gets released.
        const long ageMs = g_nowMs - rep.rxStampMs;
        if (rep.rxStampMs != 0 && ageMs >= kAnimStaleMs && !SlotStreamAlive(rxSlot)) {
            if (!rep.rxReleased) {
                _InterlockedExchange(&rep.rxReleased, 1);
                rep.rxReacquire = 0;
                TO1_LOG("[anim] slot%d RELEASED to native anims (no accepted list for %ldms)\n",
                        rxSlot, ageMs);
            }
            _InterlockedIncrement(&g_rsNative[rxSlot]);
            // Run the ENGINE's own CreateAnimCmds. NOT `return 0` -- the caller dereferences the
            // returned header-count pointer. A puppet is never the local player, so the sender
            // capture at the tail of this function would be a no-op for it anyway.
            return g_hkCreateAnimCmds.call<uintptr_t>(a1, a2, a3);
        }
        if (rep.rxLastLen > 0) {
            _InterlockedIncrement(&g_rsHold[rxSlot]);
            uintptr_t hdr = ReplayOntoNpc(a1, a2, a3, rep.rxLast, (int)rep.rxLastLen, rxSlot);
            if (hdr) return hdr;
        }
        // No usable list AND no last-good yet (pre-first-packet): bind pose. Visibly nothing rather
        // than quietly doing something else.
        if (uintptr_t hdr = EmitBindPoseList(a3)) return hdr;
        // Only if we cannot even write the command buffer do we defer to the engine.
    }

    // SENDER: run the original, then snapshot the local player's inner list.
    bool isLocal = (a1 && a1 == g_localAC);
    const bool isEnemySrc = (a1 && a1 == g_enemyCapAC);    // co-op: the enemy being streamed
    int combatChan = -1;                                    // co-op: an enemy fighting the partner
    if (a1) for (int k = 0; k < kCombatChans; ++k) if (a1 == g_combatCapAC[k]) { combatChan = k; break; }
    const bool isCombatSrc = combatChan >= 0;
    if (isLocal) {
        // the player's own ArtItemSkeleton, for skeleton-matched feather masks on replay
        g_localSkel = Rd<uintptr_t>(a2);
    }
    if (isEnemySrc) g_enemyCapSkel = Rd<uintptr_t>(a2);
    if (isCombatSrc) g_combatCapSkel[combatChan] = Rd<uintptr_t>(a2);
    uint32_t cursorIn = (isLocal || isEnemySrc || isCombatSrc) ? Rd<uint32_t>(a3 + 12) : 0;
    uintptr_t r = g_hkCreateAnimCmds.call<uintptr_t>(a1, a2, a3);
    if (isLocal)
        CaptureLocalList(a3, cursorIn, Rd<uint32_t>(a3 + 12));
    else if (isEnemySrc)
        CaptureLocalList(a3, cursorIn, Rd<uint32_t>(a3 + 12), &g_txEnemy);
    if (isCombatSrc && !isLocal && !isEnemySrc)
        CaptureLocalList(a3, cursorIn, Rd<uint32_t>(a3 + 12), CombatChan(combatChan));
    return r;
}

static SafetyHookInline g_hkPostAnim;
// Live toggle (F11, testing): the post-anim aim-spine overlay onto partner copies. It writes the
// sender's joints 1..5 (spinea..neck) into the copy's joints 1..5 -- right on Twelve Weeks' own
// player-skeleton puppets, unverified on the NPC skeletons co-op copies are built from.
volatile long g_animSpineOverlay = 1;

// Diagnostics (copy pelvis flicker): for each replay puppet, the pelvis (joint 0) rotation as the
// replayed animation left it (before the engine's post-anim) and after post-anim. Tells whether a
// one-frame pelvis snap comes from the animation itself or from an engine post-anim modifier.
static volatile long g_paFrames[kMaxNetPlayers], g_paBigPost[kMaxNetPlayers], g_paBigPre[kMaxNetPlayers];
static volatile long g_paMaxPostCdeg[kMaxNetPlayers], g_paMaxPreCdeg[kMaxNetPlayers];   // centi-degrees
static float g_paPrevPre[kMaxNetPlayers][4];
// Whole pose after post-anim (what gets drawn): per-frame rotation change of every joint, and
// one-frame spikes (a joint turns > 15 deg and turns back the next frame).
static constexpr int kPaJoints = 160;
static float g_paPose[kMaxNetPlayers][2][kPaJoints][4];       // last two post-anim frames
static int   g_paPoseN[kMaxNetPlayers];                        // valid frames in history (0..2)
static int   g_paJointCount[kMaxNetPlayers];
static volatile long g_paSpikes[kMaxNetPlayers], g_paMaxJointCdeg[kMaxNetPlayers], g_paMaxJoint[kMaxNetPlayers];
static volatile long g_paSpikeLogged = 0;
void NetTakePoseStats(int slot, long* joints, long* spikes, float* maxDeg, long* maxJoint)
{
    if (slot < 0 || slot >= kMaxNetPlayers) return;
    *joints = g_paJointCount[slot];
    *spikes = _InterlockedExchange(&g_paSpikes[slot], 0);
    *maxDeg = _InterlockedExchange(&g_paMaxJointCdeg[slot], 0) / 100.0f;
    *maxJoint = _InterlockedExchange(&g_paMaxJoint[slot], -1);
}
static bool  g_paHavePrev[kMaxNetPlayers];
static volatile long g_paLogged = 0;
void NetTakePostAnimStats(int slot, long* frames, long* bigPost, float* maxPostDeg, long* bigPre, float* maxPreDeg)
{
    if (slot < 0 || slot >= kMaxNetPlayers) return;
    *frames = _InterlockedExchange(&g_paFrames[slot], 0);
    *bigPost = _InterlockedExchange(&g_paBigPost[slot], 0);
    *bigPre = _InterlockedExchange(&g_paBigPre[slot], 0);
    *maxPostDeg = _InterlockedExchange(&g_paMaxPostCdeg[slot], 0) / 100.0f;
    *maxPreDeg = _InterlockedExchange(&g_paMaxPreCdeg[slot], 0) / 100.0f;
}
// Whole-body placement at post-anim: the object's two root locators (+0x130, and +0x1E20 which the
// partner guard keeps equal to it) as the anim pipeline sees them, frame to frame.
static float g_prPrev[kMaxNetPlayers][16];
static bool  g_prHave[kMaxNetPlayers];
static volatile long g_prJumps[kMaxNetPlayers], g_prMaxMoveMm[kMaxNetPlayers], g_prMaxTurnCdeg[kMaxNetPlayers];
static volatile long g_prLogged = 0;
void NetTakeRootStats(int slot, long* jumps, float* maxMoveM, float* maxTurnDeg)
{
    if (slot < 0 || slot >= kMaxNetPlayers) return;
    *jumps = _InterlockedExchange(&g_prJumps[slot], 0);
    *maxMoveM = _InterlockedExchange(&g_prMaxMoveMm[slot], 0) / 1000.0f;
    *maxTurnDeg = _InterlockedExchange(&g_prMaxTurnCdeg[slot], 0) / 100.0f;
}
void NetResetPostAnimLog() { _InterlockedExchange(&g_prLogged, 0); for (int i = 0; i < kMaxNetPlayers; ++i) g_prHave[i] = false; _InterlockedExchange(&g_paLogged, 0); _InterlockedExchange(&g_paSpikeLogged, 0); }
static float QuatAngleDeg(const float* a, const float* b)
{
    float d = std::fabs(a[0] * b[0] + a[1] * b[1] + a[2] * b[2] + a[3] * b[3]);
    if (d > 1.0f) d = 1.0f;
    return 2.0f * std::acos(d) * 57.29578f;
}
static void PaMax(volatile long* v, float deg)
{
    const long c = static_cast<long>(deg * 100.0f);
    long cur = *v;
    while (c > cur) { const long was = _InterlockedCompareExchange(v, c, cur); if (was == cur) break; cur = was; }
}

// ---- Pose streaming (executions / grabs): the local player's finished pose is kept here every
// frame (anim thread) for the game thread to send while an execution runs; a partner's received
// pose is written onto their copy after post-anim while it is fresh. Seqlocked both ways.
struct PoseBuf {
    std::atomic<uint32_t> gen{ 0 };
    int   count = 0;
    float t0[3] = {};
    float q[kCoopPoseJoints][4] = {};
    long  stampMs = 0;
};
static PoseBuf g_localPose;
static PoseBuf g_rxPose[kMaxNetPlayers];
static std::atomic<const NetPoseMap*> g_rxPoseMap[kMaxNetPlayers];
static std::atomic<const NetPoseMap*> g_rxVictimMap{ nullptr };
static volatile long g_poseApplied[kMaxNetPlayers];

static int ReadPose(uintptr_t arr, float (*q)[4], float* t0)
{
    int n = 0;
    for (; n < kCoopPoseJoints; ++n) {
        float v[4]; for (int k = 0; k < 4; ++k) v[k] = Rd<float>(arr + 48ull * n + 16 + 4 * k);
        const float len2 = v[0] * v[0] + v[1] * v[1] + v[2] * v[2] + v[3] * v[3];
        if (!(len2 > 0.9f && len2 < 1.1f)) break;
        memcpy(q[n], v, sizeof v);
    }
    for (int k = 0; k < 3; ++k) t0[k] = Rd<float>(arr + 32 + 4 * k);
    return n;
}

// Write a streamed pose onto a body with other joints, by name (M3.137), or blended (weight < 1)
// over what the copy's own animation just produced. Joints the sender does not have keep the
// copy's own rotation.
static bool WritePose(uintptr_t arr, const float (*q)[4], int n, const float* t0, const NetPoseMap* map, float weight)
{
    const int joints = map ? map->n : n;
    if (joints <= 0 || joints > 256) return false;
    static thread_local float all[256][12];
    if (!SafeRW(arr, all, 48u * static_cast<size_t>(joints), false)) return false;
    bool any = false;
    for (int j = 0; j < joints; ++j) {
        const int s = map ? map->from[j] : j;
        if (s < 0 || s >= n) continue;
        float* m = all[j] + 4;
        const float len2 = m[0] * m[0] + m[1] * m[1] + m[2] * m[2] + m[3] * m[3];
        if (!(len2 > 0.9f && len2 < 1.1f)) break;            // past this body's joints
        if (weight >= 0.999f) memcpy(m, q[s], 16);
        else {
            const float dot = m[0] * q[s][0] + m[1] * q[s][1] + m[2] * q[s][2] + m[3] * q[s][3];
            const float sg = dot < 0.0f ? -weight : weight;
            float r[4], l2 = 0.0f;
            for (int k = 0; k < 4; ++k) { r[k] = m[k] * (1.0f - weight) + q[s][k] * sg; l2 += r[k] * r[k]; }
            if (!(l2 > 1.0e-6f)) continue;
            const float inv = 1.0f / std::sqrt(l2);
            for (int k = 0; k < 4; ++k) m[k] = r[k] * inv;
        }
        any = true;
        SafeRW(arr + 48ull * j + 16, m, 16, true);
    }
    if (any && (!map || map->from[0] == 0)) {
        float r[3];
        for (int k = 0; k < 3; ++k) r[k] = all[0][8 + k] * (1.0f - weight) + t0[k] * weight;
        SafeRW(arr + 32, r, 12, true);
    }
    return any;
}

bool NetGetLocalPose(int* count, float* t0, float (*q)[4])
{
    for (int t = 0; t < 3; ++t) {
        const uint32_t g0 = g_localPose.gen.load(std::memory_order_acquire);
        if (g0 & 1u) continue;
        const int n = g_localPose.count;
        if (n <= 0 || n > kCoopPoseJoints) return false;
        memcpy(q, g_localPose.q, sizeof(float) * 4 * n);
        memcpy(t0, g_localPose.t0, sizeof g_localPose.t0);
        std::atomic_thread_fence(std::memory_order_acquire);
        if (g_localPose.gen.load(std::memory_order_relaxed) == g0) { *count = n; return true; }
    }
    return false;
}

void NetSetRemotePose(int slot, int count, const float* t0, const float (*q)[4], const NetPoseMap* map)
{
    if (slot < 0 || slot >= kMaxNetPlayers || count <= 0 || count > kCoopPoseJoints) return;
    g_rxPoseMap[slot].store(map, std::memory_order_release);
    PoseBuf& b = g_rxPose[slot];
    b.gen.fetch_add(1, std::memory_order_acq_rel);           // odd: writing
    b.count = count;
    memcpy(b.t0, t0, sizeof b.t0);
    memcpy(b.q, q, sizeof(float) * 4 * count);
    b.stampMs = g_nowMs;
    b.gen.fetch_add(1, std::memory_order_release);           // even: done
}

// the execution victim: captured on the attacker's machine, applied on the partner's
static std::atomic<uintptr_t> g_victimCapObj{ 0 };
static PoseBuf g_victimPose;
static std::atomic<uintptr_t> g_rxVictimAC{ 0 };
static PoseBuf g_rxVictimPose;
static volatile long g_victimApplied = 0;
void NetSetVictimCaptureObj(uintptr_t obj) { g_victimCapObj.store(obj, std::memory_order_relaxed); g_victimPose.count = 0; }
bool NetGetVictimPose(int* count, float* t0, float (*q)[4])
{
    for (int t = 0; t < 3; ++t) {
        const uint32_t g0 = g_victimPose.gen.load(std::memory_order_acquire);
        if (g0 & 1u) continue;
        const int n = g_victimPose.count;
        if (n <= 0 || n > kCoopPoseJoints) return false;
        memcpy(q, g_victimPose.q, sizeof(float) * 4 * n);
        memcpy(t0, g_victimPose.t0, sizeof g_victimPose.t0);
        std::atomic_thread_fence(std::memory_order_acquire);
        if (g_victimPose.gen.load(std::memory_order_relaxed) == g0) { *count = n; return true; }
    }
    return false;
}
void NetSetRemoteVictimPose(uintptr_t targetAC, int count, const float* t0, const float (*q)[4], const NetPoseMap* map)
{
    if (!targetAC || count <= 0 || count > kCoopPoseJoints) return;
    if (g_rxVictimAC.load(std::memory_order_relaxed) != targetAC) g_rxVictimAC.store(0, std::memory_order_release);
    g_rxVictimMap.store(map, std::memory_order_release);
    g_rxVictimPose.gen.fetch_add(1, std::memory_order_acq_rel);
    g_rxVictimPose.count = count;
    memcpy(g_rxVictimPose.t0, t0, sizeof g_rxVictimPose.t0);
    memcpy(g_rxVictimPose.q, q, sizeof(float) * 4 * count);
    g_rxVictimPose.stampMs = g_nowMs;
    g_rxVictimPose.gen.fetch_add(1, std::memory_order_release);
    g_rxVictimAC.store(targetAC, std::memory_order_release);
}
void NetClearRemoteVictimPose() { g_rxVictimAC.store(0, std::memory_order_release); }
long NetTakeVictimPoseApplied() { return _InterlockedExchange(&g_victimApplied, 0); }

// ---- combat enemies (host captures up to 4, partner applies them interpolated)
static constexpr int kCombatPoses = 8;   // = enemysync kStreams
static std::atomic<uintptr_t> g_combatPoseObj[kCombatPoses];
static PoseBuf g_combatPose[kCombatPoses];
struct RxPose2 {                       // the two newest poses, for interpolation between updates
    std::atomic<uint32_t> gen{ 0 };
    int   count = 0;
    float t0[2][3] = {};
    float q[2][kCoopPoseJoints][4] = {};
    long  stamp[2] = {};               // [0] older, [1] newer (g_nowMs)
    bool  havePrev = false;
    int   countPrev = 0;               // joints in [0] (the count can change between updates)
    std::atomic<const NetPoseMap*> map{ nullptr };   // M3.137: joints by name, null = by index
    std::atomic<bool> shown{ true };   // M3.137: false = fade back to the copy's own animation
    float weight = 0.0f;               // (anim thread)
    long  weightAt = 0;
};
static constexpr float kCombatFadeMs = 180.0f;
static std::atomic<uintptr_t> g_rxCombatAC[kCombatPoses];
static RxPose2 g_rxCombat[kCombatPoses];
static volatile long g_combatApplied[kCombatPoses];
// M3.69 (enemy animations flickered on the joined player's screen): a frame whose pose was NOT
// written shows the copy's own animation for that frame. Why frames were skipped, per stream:
// [0] stale (no update for a while), [1] torn read (update arriving mid-apply), [2] rig check.
static volatile long g_combatSkip[kCombatPoses][3];
// The longest joint run seen on the current target. ReadPose stops at the first joint whose
// rotation is not unit length, which can flick on single frames on either side; the old exact
// "counts must match" check then skipped that frame. Writing n joints is safe once the
// target has shown at least n valid joints (same rig); the count itself may wobble.
static volatile long g_combatRig[kCombatPoses];

void NetSetCombatPoseObj(int k, uintptr_t obj)
{
    if (k < 0 || k >= kCombatPoses) return;
    g_combatPoseObj[k].store(obj, std::memory_order_relaxed);
    g_combatPose[k].count = 0;
}
bool NetGetCombatPose(int k, int* count, float* t0, float (*q)[4])
{
    if (k < 0 || k >= kCombatPoses) return false;
    PoseBuf& b = g_combatPose[k];
    // M3.74: a capture that stopped updating (the enemy's game object changed, so hk_PostAnim
    // no longer matches it) must not be sent again and again -- the partner's copy slid along
    // in one frozen pose
    if (g_nowMs - b.stampMs > 300) return false;
    for (int t = 0; t < 3; ++t) {
        const uint32_t g0 = b.gen.load(std::memory_order_acquire);
        if (g0 & 1u) continue;
        const int n = b.count;
        if (n <= 0 || n > kCoopPoseJoints) return false;
        memcpy(q, b.q, sizeof(float) * 4 * n);
        memcpy(t0, b.t0, sizeof b.t0);
        std::atomic_thread_fence(std::memory_order_acquire);
        if (b.gen.load(std::memory_order_relaxed) == g0) { *count = n; return true; }
    }
    return false;
}
void NetSetCombatPoseShown(int k, bool shown) { if (k >= 0 && k < kCombatPoses) g_rxCombat[k].shown.store(shown, std::memory_order_relaxed); }
void NetSetRemoteCombatPose(int k, uintptr_t targetAC, int count, const float* t0, const float (*q)[4], const NetPoseMap* map)
{
    if (k < 0 || k >= kCombatPoses || !targetAC || count <= 0 || count > kCoopPoseJoints) return;
    RxPose2& b = g_rxCombat[k];
    const bool sameTarget = g_rxCombatAC[k].load(std::memory_order_relaxed) == targetAC;
    if (!sameTarget) { g_rxCombatAC[k].store(0, std::memory_order_release); _InterlockedExchange(&g_combatRig[k], 0); }
    b.gen.fetch_add(1, std::memory_order_acq_rel);
    if (!sameTarget) b.weight = 0.0f;
    b.map.store(map, std::memory_order_relaxed);
    b.havePrev = sameTarget && b.count > 0;
    if (b.havePrev) {                                        // newer -> older
        memcpy(b.q[0], b.q[1], sizeof(float) * 4 * b.count);
        memcpy(b.t0[0], b.t0[1], sizeof b.t0[0]);
        b.stamp[0] = b.stamp[1];
        b.countPrev = b.count;
    }
    b.count = count;
    memcpy(b.q[1], q, sizeof(float) * 4 * count);
    memcpy(b.t0[1], t0, sizeof b.t0[1]);
    b.stamp[1] = g_nowMs;
    b.gen.fetch_add(1, std::memory_order_release);
    g_rxCombatAC[k].store(targetAC, std::memory_order_release);
}
void NetClearRemoteCombatPose(int k) { if (k >= 0 && k < kCombatPoses) g_rxCombatAC[k].store(0, std::memory_order_release); }
long NetTakeCombatPoseApplied(int k) { return (k >= 0 && k < kCombatPoses) ? _InterlockedExchange(&g_combatApplied[k], 0) : 0; }
void NetTakeCombatPoseSkips(int k, long* out3)
{
    for (int i = 0; i < 3; ++i) out3[i] = (k >= 0 && k < kCombatPoses) ? _InterlockedExchange(&g_combatSkip[k][i], 0) : 0;
}

// Interpolated: shows the older pose blending into the newer over one update interval (one
// interval of delay, no stepping at the 20 Hz update rate).
static bool ApplyCombatPose(int k, RxPose2& b, uintptr_t arr)
{
    const uint32_t g0 = b.gen.load(std::memory_order_acquire);
    if (b.count <= 0) return false;
    // M3.137: fade in / out, so an enemy that turns to our player goes back to its own animation smoothly
    {
        const long dt = g_nowMs - b.weightAt;
        b.weightAt = g_nowMs;
        const float step = static_cast<float>(dt < 0 ? 0 : (dt > 60 ? 60 : dt)) / kCombatFadeMs;
        b.weight = b.shown.load(std::memory_order_relaxed) ? (std::min)(1.0f, b.weight + step) : (std::max)(0.0f, b.weight - step);
        if (b.weight <= 0.001f) return false;
    }
    const NetPoseMap* map = b.map.load(std::memory_order_relaxed);
    // hold the last pose through network gaps up to 1.5 s (was 0.4 s: the copy dropped back to
    // its own animation for a moment on every hiccup)
    if (g_nowMs - b.stamp[1] >= 1500) { _InterlockedIncrement(&g_combatSkip[k][0]); return false; }
    if (g0 & 1u) { _InterlockedIncrement(&g_combatSkip[k][1]); return false; }
    const int n = b.count;
    const int nBlend = b.havePrev ? (std::min)(n, b.countPrev) : 0;
    static thread_local float q[kCoopPoseJoints][4];
    float t0[3];
    float alpha = 1.0f;
    if (b.havePrev) {
        const long span = (std::max)(16L, b.stamp[1] - b.stamp[0]);
        alpha = (std::min)(1.0f, static_cast<float>(g_nowMs - b.stamp[1]) / static_cast<float>(span));
    }
    for (int j = 0; j < n; ++j) {
        const float* a = j < nBlend ? b.q[0][j] : b.q[1][j];
        const float* c = b.q[1][j];
        float dot = a[0] * c[0] + a[1] * c[1] + a[2] * c[2] + a[3] * c[3];
        const float sgn = dot < 0.0f ? -1.0f : 1.0f;              // same hemisphere
        float len2 = 0.0f;
        for (int k = 0; k < 4; ++k) { q[j][k] = a[k] * (1.0f - alpha) + c[k] * sgn * alpha; len2 += q[j][k] * q[j][k]; }
        const float inv = len2 > 1.0e-8f ? 1.0f / std::sqrt(len2) : 0.0f;
        for (int k = 0; k < 4; ++k) q[j][k] *= inv;
    }
    for (int i = 0; i < 3; ++i) t0[i] = (b.havePrev ? b.t0[0][i] : b.t0[1][i]) * (1.0f - alpha) + b.t0[1][i] * alpha;
    std::atomic_thread_fence(std::memory_order_acquire);
    if (b.gen.load(std::memory_order_relaxed) != g0) { _InterlockedIncrement(&g_combatSkip[k][1]); return false; }
    if (!map) {
        static thread_local float mine[kCoopPoseJoints][4];
        float mt0[3];
        const long m = ReadPose(arr, mine, mt0);
        if (m > g_combatRig[k]) _InterlockedExchange(&g_combatRig[k], m);
        if (n > g_combatRig[k]) { _InterlockedIncrement(&g_combatSkip[k][2]); return false; }   // not this rig (yet)
    }
    if (!WritePose(arr, q, n, t0, map, b.weight)) { _InterlockedIncrement(&g_combatSkip[k][2]); return false; }
    return true;
}

static void CapturePoseInto(PoseBuf& b, uintptr_t arr)
{
    static thread_local float q[kCoopPoseJoints][4];
    float t0[3];
    const int n = ReadPose(arr, q, t0);
    b.gen.fetch_add(1, std::memory_order_acq_rel);
    b.count = n;
    memcpy(b.t0, t0, sizeof t0);
    memcpy(b.q, q, sizeof(float) * 4 * n);
    b.stampMs = g_nowMs;
    b.gen.fetch_add(1, std::memory_order_release);
}
static bool ApplyPoseFrom(PoseBuf& b, uintptr_t arr, const NetPoseMap* map)
{
    const uint32_t g0 = b.gen.load(std::memory_order_acquire);
    if ((g0 & 1u) || b.count <= 0 || g_nowMs - b.stampMs >= 250) return false;
    static thread_local float q[kCoopPoseJoints][4];
    float t0[3];
    const int n = b.count;
    memcpy(q, b.q, sizeof(float) * 4 * n);
    memcpy(t0, b.t0, sizeof t0);
    std::atomic_thread_fence(std::memory_order_acquire);
    if (b.gen.load(std::memory_order_relaxed) != g0) return false;
    if (map) return WritePose(arr, q, n, t0, map, 1.0f);      // M3.137: another body, by joint name
    static thread_local float mine[kCoopPoseJoints][4];
    float mt0[3];
    if (ReadPose(arr, mine, mt0) != n) return false;          // different rig: leave it alone
    for (int j = 0; j < n; ++j) SafeRW(arr + 48ull * j + 16, q[j], 16, true);
    SafeRW(arr + 32, t0, 12, true);
    return true;
}

long NetTakePoseApplied(int slot)
{
    return (slot >= 0 && slot < kMaxNetPlayers) ? _InterlockedExchange(&g_poseApplied[slot], 0) : 0;
}

static uintptr_t __fastcall hk_PostAnim(uintptr_t obj) {
    int paSlot = -1; uintptr_t paArr = 0; float paPre[4] = {};
    if (obj && g_animSyncEnabled) {
        const uintptr_t ac = Rd<uintptr_t>(obj + GO_ANIMCONTROL);
        if (ac) for (int s = 0; s < kMaxNetPlayers; ++s) if (ac == s_replay[s].npcAC) { paSlot = s; break; }
        if (paSlot >= 0) {
            const uintptr_t ad = Rd<uintptr_t>(obj + 0x1C0);
            paArr = San(ad) ? Rd<uintptr_t>(ad + 0xE0) : 0;
            if (San(paArr)) for (int k = 0; k < 4; ++k) paPre[k] = Rd<float>(paArr + 16 + 4 * k);
            else paArr = 0;
        }
    }
    uintptr_t r = g_hkPostAnim.call<uintptr_t>(obj);          // engine post-anim runs first
    if (paArr) {
        float post[4]; for (int k = 0; k < 4; ++k) post[k] = Rd<float>(paArr + 16 + 4 * k);
        const float dPost = QuatAngleDeg(paPre, post);
        const float dPre = g_paHavePrev[paSlot] ? QuatAngleDeg(paPre, g_paPrevPre[paSlot]) : 0.0f;
        memcpy(g_paPrevPre[paSlot], paPre, sizeof paPre); g_paHavePrev[paSlot] = true;
        _InterlockedIncrement(&g_paFrames[paSlot]);
        PaMax(&g_paMaxPostCdeg[paSlot], dPost); PaMax(&g_paMaxPreCdeg[paSlot], dPre);
        if (dPost > 8.0f) _InterlockedIncrement(&g_paBigPost[paSlot]);
        if (dPre > 8.0f) _InterlockedIncrement(&g_paBigPre[paSlot]);
        // whole pose: read up to kPaJoints joints (stop at the first non-unit quaternion)
        float cur[kPaJoints][4]; int n = 0;
        for (; n < kPaJoints; ++n) {
            float q[4]; for (int k = 0; k < 4; ++k) q[k] = Rd<float>(paArr + 48ull * n + 16 + 4 * k);
            const float len2 = q[0] * q[0] + q[1] * q[1] + q[2] * q[2] + q[3] * q[3];
            if (!(len2 > 0.9f && len2 < 1.1f)) break;
            memcpy(cur[n], q, sizeof q);
        }
        g_paJointCount[paSlot] = n;
        if (g_paPoseN[paSlot] >= 1) {
            float (*prev)[4] = g_paPose[paSlot][0];     // last frame
            float (*prev2)[4] = g_paPose[paSlot][1];    // the frame before
            for (int j = 0; j < n; ++j) {
                const float d = QuatAngleDeg(cur[j], prev[j]);
                if (d > 30.0f && _InterlockedIncrement(&g_paSpikeLogged) <= 120)
                    TO1_LOG("[turn] slot %d @%ld ms: joint %d turned %.1f deg in one frame\n", paSlot, g_nowMs, j, d);
                if (static_cast<long>(d * 100.0f) > g_paMaxJointCdeg[paSlot]) {
                    PaMax(&g_paMaxJointCdeg[paSlot], d);
                    _InterlockedExchange(&g_paMaxJoint[paSlot], j);
                }
                // spike: last frame was far from both the frame before and this one, while
                // those two agree -- a pose that existed for exactly one frame
                if (g_paPoseN[paSlot] >= 2) {
                    const float a = QuatAngleDeg(prev[j], prev2[j]), b = QuatAngleDeg(prev[j], cur[j]), c = QuatAngleDeg(cur[j], prev2[j]);
                    if (a > 15.0f && b > 15.0f && c < a * 0.5f) {
                        _InterlockedIncrement(&g_paSpikes[paSlot]);
                        if (_InterlockedIncrement(&g_paSpikeLogged) <= 40)
                            TO1_LOG("[spike] slot %d @%ld ms: joint %d held a %.1f deg off pose for one frame\n", paSlot, g_nowMs, j, a);
                    }
                }
            }
        }
        memcpy(g_paPose[paSlot][1], g_paPose[paSlot][0], sizeof g_paPose[paSlot][0]);
        memcpy(g_paPose[paSlot][0], cur, sizeof cur[0] * n);
        if (g_paPoseN[paSlot] < 2) ++g_paPoseN[paSlot];
        {   // whole-body placement
            float L[16];
            for (int k = 0; k < 8; ++k) { L[k] = Rd<float>(obj + 0x130 + 4 * k); L[8 + k] = Rd<float>(obj + 0x1E20 + 4 * k); }
            if (!g_prHave[paSlot] && _InterlockedIncrement(&g_prLogged) <= 60)
                TO1_LOG("[root] slot %d first frame: +130 (%.2f %.2f %.2f %.2f | %.2f %.2f %.2f %.2f) +1E20 (%.2f %.2f %.2f %.2f | %.2f %.2f %.2f %.2f)\n",
                    paSlot, L[0], L[1], L[2], L[3], L[4], L[5], L[6], L[7], L[8], L[9], L[10], L[11], L[12], L[13], L[14], L[15]);
            if (g_prHave[paSlot]) {
                const float* P = g_prPrev[paSlot];
                for (int w = 0; w < 2; ++w) {
                    const float* a = L + 8 * w; const float* b = P + 8 * w;
                    const float dx = a[0] - b[0], dy = a[1] - b[1], dz = a[2] - b[2];
                    const float mv = std::sqrt(dx * dx + dy * dy + dz * dz);
                    const float tn = QuatAngleDeg(a + 4, b + 4);
                    const long mm = static_cast<long>(mv * 1000.0f);
                    long cur = g_prMaxMoveMm[paSlot];
                    while (mm > cur) { const long was = _InterlockedCompareExchange(&g_prMaxMoveMm[paSlot], mm, cur); if (was == cur) break; cur = was; }
                    PaMax(&g_prMaxTurnCdeg[paSlot], tn);
                    if (mv > 0.03f || tn > 3.0f) {
                        _InterlockedIncrement(&g_prJumps[paSlot]);
                        if (_InterlockedIncrement(&g_prLogged) <= 60)
                            TO1_LOG("[root] slot %d @%ld ms: %s moved %.3f m / turned %.1f deg in one frame -> (%.2f %.2f %.2f)\n",
                                paSlot, g_nowMs, w ? "+1E20" : "+130", mv, tn, a[0], a[1], a[2]);
                    }
                }
            }
            memcpy(g_prPrev[paSlot], L, sizeof L); g_prHave[paSlot] = true;
        }
        if ((dPost > 8.0f || dPre > 8.0f) && _InterlockedIncrement(&g_paLogged) <= 40)
            TO1_LOG("[pelvis] slot %d @%ld ms: post-anim turned the pelvis %.1f deg | the animation itself moved it %.1f deg since last frame\n",
                paSlot, g_nowMs, dPost, dPre);
    }
    if (obj && g_animSyncEnabled && g_animSpineOverlay) {
        uintptr_t ac = Rd<uintptr_t>(obj + GO_ANIMCONTROL);
        int slot = -1;                                        // which remote puppet is this?
        if (ac) for (int s = 0; s < kMaxNetPlayers; ++s)      // npcAC = the ONE match key
            if (s_replay[s].rxSpineValid && ac == s_replay[s].npcAC) { slot = s; break; }
        if (slot >= 0) {
            AnimReplay& rep = s_replay[slot];
            // Take an untorn copy of the spine under its seqlock. On a torn read (the game
            // thread is mid-update), retry once, then SKIP this frame's spine write -- the
            // engine's own pose stands for one frame, which is invisible. An unguarded read
            // would hand the puppet a half-updated quat set.
            float q20[20];
            bool  got = false;
            for (int t = 0; t < 2 && !got; ++t) {
                const uint32_t g0 = rep.spineGen.load(std::memory_order_acquire);
                if (g0 & 1u) continue;                        // write in flight
                memcpy(q20, (const void*)rep.rxSpine, sizeof(q20));
                std::atomic_thread_fence(std::memory_order_acquire);
                got = (rep.spineGen.load(std::memory_order_relaxed) == g0);
            }
            if (got) {
                uintptr_t ad  = Rd<uintptr_t>(obj + 0x1C0);
                uintptr_t arr = San(ad) ? Rd<uintptr_t>(ad + 0xE0) : 0;
                if (San(arr))
                    for (int idx = 1; idx <= 5; ++idx) {      // write spinea..neck local quats
                        float q[4]; for (int k = 0; k < 4; ++k) q[k] = q20[(idx - 1) * 4 + k];
                        SafeRW(arr + 48ull * idx + 16, q, 16, true);
                    }
            }
        }
    }
    // ---- pose streaming
    if (obj && g_animSyncEnabled) {
        const uintptr_t ac = Rd<uintptr_t>(obj + GO_ANIMCONTROL);
        const uintptr_t ad = Rd<uintptr_t>(obj + 0x1C0);
        const uintptr_t arr = San(ad) ? Rd<uintptr_t>(ad + 0xE0) : 0;
        if (ac && San(arr)) {
            // the execution victim (attacker side) / the posed victim copy (partner side)
            if (obj == g_victimCapObj.load(std::memory_order_relaxed)) CapturePoseInto(g_victimPose, arr);
            for (int k = 0; k < kCombatPoses; ++k) {
                if (obj == g_combatPoseObj[k].load(std::memory_order_relaxed)) CapturePoseInto(g_combatPose[k], arr);
                if (ac == g_rxCombatAC[k].load(std::memory_order_acquire) && ApplyCombatPose(k, g_rxCombat[k], arr))
                    _InterlockedIncrement(&g_combatApplied[k]);
            }
            if (ac == g_rxVictimAC.load(std::memory_order_acquire) && ApplyPoseFrom(g_rxVictimPose, arr, g_rxVictimMap.load(std::memory_order_acquire)))
                _InterlockedIncrement(&g_victimApplied);
            // the local player: keep its finished pose for the game thread
            if (ac == g_localAC) {
                static float q[kCoopPoseJoints][4];
                float t0[3];
                const int n = ReadPose(arr, q, t0);
                g_localPose.gen.fetch_add(1, std::memory_order_acq_rel);
                g_localPose.count = n;
                memcpy(g_localPose.t0, t0, sizeof t0);
                memcpy(g_localPose.q, q, sizeof(float) * 4 * n);
                g_localPose.stampMs = g_nowMs;
                g_localPose.gen.fetch_add(1, std::memory_order_release);
            }
            // a partner's copy with a fresh streamed pose: write it (same skeleton only)
            int slot = -1;
            for (int s = 0; s < kMaxNetPlayers; ++s) if (ac == s_replay[s].npcAC) { slot = s; break; }
            if (slot >= 0 && slot < kMaxNetPlayers) {
                PoseBuf& b = g_rxPose[slot];
                const uint32_t g0 = b.gen.load(std::memory_order_acquire);
                if (!(g0 & 1u) && b.count > 0 && g_nowMs - b.stampMs < 250) {
                    static float q[kCoopPoseJoints][4];
                    float t0[3];
                    const int n = b.count;
                    memcpy(q, b.q, sizeof(float) * 4 * n);
                    memcpy(t0, b.t0, sizeof t0);
                    std::atomic_thread_fence(std::memory_order_acquire);
                    if (b.gen.load(std::memory_order_relaxed) == g0) {
                        // the copy's own joint count must match (same rig), else leave it alone
                        float mine[kCoopPoseJoints][4]; float mt0[3];
                        const NetPoseMap* map = g_rxPoseMap[slot].load(std::memory_order_acquire);
                        const int have = map ? 0 : ReadPose(arr, mine, mt0);
                        if (map) { if (WritePose(arr, q, n, t0, map, 1.0f)) _InterlockedIncrement(&g_poseApplied[slot]); }   // M3.137
                        else if (have == n) {
                            for (int j = 0; j < n; ++j) SafeRW(arr + 48ull * j + 16, q[j], 16, true);
                            SafeRW(arr + 32, t0, 12, true);
                            _InterlockedIncrement(&g_poseApplied[slot]);
                        }
                    }
                }
            }
        }
    }
    return r;
}

// Install both receiver/sender anim hooks once (idempotent). Call from NetTick.
void NetPuppetAnimInstall() {
    static bool s_installed = false;
    if (!g_animSyncEnabled) return;   // kill switch: don't install the hooks at all
    if (s_installed) return;
    g_hkPostAnim = safetyhook::create_inline(
        reinterpret_cast<void*>(g_base + RVA_POSTANIM), reinterpret_cast<void*>(hk_PostAnim));
    g_hkCreateAnimCmds = safetyhook::create_inline(
        reinterpret_cast<void*>(g_base + RVA_CREATEANIMCMDS), reinterpret_cast<void*>(hk_CreateAnimCmds));
    s_installed = true;
    TO1_LOG("[npc-anim] CreateAnimCmds + post-anim hooks installed\n");
}

// The anim engine's early frame steps, in order. Called FIRST by the driver
// (NetTick, match/match.cpp), before menu/matchmaking/session work.
void NetAnimTickEarly()
{
    // Publish the frame clock the anim thread uses for its staleness ladder (see the
    // definition of g_nowMs above: the anim job must never make the syscall itself).
    _InterlockedExchange(&g_nowMs, (long)(GetTickCount64() & 0x7FFFFFFFull));
    if (!g_gameThreadId) g_gameThreadId = GetCurrentThreadId();   // Detach thread-assert baseline

    NetSnapNodeService();        // build any pose-snapshot node the anim thread asked for

    // NPC puppet anim sync -- install the hooks once. The actual capture/apply is
    // driven from net::replication (sender -> NetCaptureLocalAnim, receiver ->
    // NetApplyRemoteAnim).
    NetPuppetAnimInstall();
}
