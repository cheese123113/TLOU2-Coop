// ============================================================================
//  anim-tx.cpp -- TX capture side: local-player capture state, the portable
//  template build, the tx clip dictionary/epoch, and NetCaptureLocalAnim /
//  NetGetLocalAnimCmds / NetAnimTxReset.
//
//  CaptureLocalList and TxPublish run on the ANIM THREAD; the packet path
//  (NetGetLocalAnimCmds, the tx dictionary) runs on the GAME thread. The two
//  meet only through the g_txGen seqlock.
// ============================================================================
#include "anim.hpp"
#include "anim-internal.hpp"
#include "net-debug.hpp"
#include <algorithm>

static const uint64_t SID_base = 0x9A7CE19BAA54C278ull; // SID("base")
static uint64_t GetLayer(uint64_t obj, uint64_t nameSID) {
    uintptr_t go = (uintptr_t)obj; if (!San(go)) return 0;
    uintptr_t ac = Rd<uintptr_t>(go + GO_ANIMCONTROL); if (!San(ac)) return 0;
    uint32_t n = Rd<uint32_t>(ac + AC_NUMLAYERS); uintptr_t ent = Rd<uintptr_t>(ac + AC_LAYERARR);
    if (n > 64 || !San(ent)) return 0;
    for (uint32_t i = 0; i < n; i++) {
        uintptr_t e = ent + (uintptr_t)i * LE_STRIDE;
        if (!Rd<uint8_t>(e + LE_VALID)) continue;
        if (Rd<uint64_t>(e + LE_NAME) != nameSID) continue;
        uintptr_t L = Rd<uintptr_t>(e + LE_PTR); return San(L) ? L : 0;
    }
    return 0;
}

volatile uintptr_t g_localAC = 0; // local player's AnimControl (capture source)
volatile uintptr_t g_localAnimTable = 0; // local player's base-layer AnimTable* (skeleton-matched resolve)
volatile uintptr_t g_localSkel = 0; // local player's ArtItemSkeleton* (skeleton-matched feather masks)
volatile uintptr_t g_localFgAnimData = 0; // local player's FgAnimData* (LoginFeatherBlend needs it)

// Captured local-player inner list (written anim thread, read game thread) -- SENDER, single
// instance, so it is a file global rather than a per-slot AnimReplay row.
//
// SEQLOCK, not an ABA-prone length compare: a "g_txLen still == n after the memcpy" tear check
// misses two consecutive captures of the SAME length lapping the copy, so a torn (half-old/
// half-new) list gets encoded and sent -- and a plausible splice can pass the receiver's
// AnimListValid, i.e. a WRONG pose, not a dropped frame. The writer brackets every publish
// with g_txGen++ (odd = in progress); the reader retries whenever the gen was odd or changed
// across its copy. fetch_add is a full barrier on x64 (lock xadd), so the data stores cannot
// cross the brackets.
static uint32_t g_txCmd[kMaxAnimCmdDwords];
static volatile long g_txLen = 0;               // dwords; 0 = unavailable this frame
static std::atomic<uint32_t> g_txGen{ 0 };        // seqlock generation (even = stable)

// ANIM THREAD: the single publish point for {g_txCmd, g_txLen}. Every path through
// CaptureLocalList funnels here (including the failure paths that publish len 0) so the
// seqlock bracket can never be forgotten at one site.
static void TxPublish(const uint32_t* list, long n)
{
    g_txGen.fetch_add(1, std::memory_order_acq_rel);        // odd: publish in progress
    if (n > 0) memcpy(g_txCmd, list, (size_t)n * 4);
    g_txLen = n;
    g_txGen.fetch_add(1, std::memory_order_release);        // even: publish complete
}

// Co-op: a second capture channel for one ENEMY (its hit reaction is streamed to the partner,
// or mirrored onto another enemy in the solo test). Same seqlock scheme as the player's.
struct TxChan {
    uint32_t cmd[kMaxAnimCmdDwords];
    volatile long len = 0;
    std::atomic<uint32_t> gen{ 0 };
};
TxChan g_txEnemy;
volatile uintptr_t g_enemyCapAC = 0, g_enemyCapSkel = 0;
// and one more for the enemy fighting the partner (combat animation streaming, host -> partner)
TxChan g_txCombat[kCombatChans];
volatile uintptr_t g_combatCapAC[kCombatChans] = {}, g_combatCapSkel[kCombatChans] = {};
TxChan* CombatChan(int k) { return (k >= 0 && k < kCombatChans) ? &g_txCombat[k] : nullptr; }

// Diagnostics (copy jumps): player captures, and how often a capture's length differs from
// the previous one by more than a quarter (two different lists alternating would show here).
static volatile long g_capPlayer = 0, g_capJumps = 0, g_capEmpty = 0, g_capLastN = 0;
void NetTakeCaptureStats(long* caps, long* jumps, long* empties)
{
    *caps = _InterlockedExchange(&g_capPlayer, 0);
    *jumps = _InterlockedExchange(&g_capJumps, 0);
    *empties = _InterlockedExchange(&g_capEmpty, 0);
}

static void TxPublishTo(TxChan* ch, const uint32_t* list, long n)
{
    if (!ch) {
        _InterlockedIncrement(&g_capPlayer);
        if (n <= 0) _InterlockedIncrement(&g_capEmpty);
        else {
            const long prev = g_capLastN;
            if (prev > 0 && (n * 4 > prev * 5 || n * 5 < prev * 4)) _InterlockedIncrement(&g_capJumps);
            g_capLastN = n;
        }
        TxPublish(list, n);
        return;
    }
    ch->gen.fetch_add(1, std::memory_order_acq_rel);
    if (n > 0) memcpy(ch->cmd, list, (size_t)n * 4);
    ch->len = n;
    ch->gen.fetch_add(1, std::memory_order_release);
}

// ArtItemAnim layout (confirmed in the anim-group login path, sub_142910FE0):
//   +0x18  u64 nameId (StringId64)   +0x50  u32 skelId
// The AnimTable is a hash keyed by (0x100000001B3 * nameId) ^ skelId, built from
// exactly those two fields -- so the nameId is PRECOMPUTED on the anim and is the
// literal lookup key. Never re-derive it by hashing the anim's name string.
enum : uintptr_t { ANIM_NAMEID = 0x18, ANIM_SKELID = 0x50 };

// SENDER: local feather-blend slot index -> portable StringId64 name. 0 = the index
// is not a valid local entry (then we must not ship it).
static uint64_t FeatherIdxToSid(uint32_t idx) {
    if (idx == FB_INVALID) return 0;
    using Fn = void(__fastcall*)(uintptr_t tbl, uint64_t* outSid, uint32_t idx);
    Fn fn = reinterpret_cast<Fn>(g_base + RVA_FB_GETID);
    uint64_t sid = 0;
    __try { fn(g_base + OFF_FEATHERTABLE, &sid, idx); }
    __except (EXCEPTION_EXECUTE_HANDLER) { return 0; }
    return sid;
}

// AnimOverlay resolve: given an ArtItemAnim*, return the anim that should actually play once the
// character's overlay set is applied, or 0 if there is no override. ND calls this on the capture
// side before reading the anim's identity (0x1409E27E1).
//
// SEH-guarded and behind a live toggle because it walks a system list (GetSystem(21) ->
// sub_1414C2550 -> sub_14185B230) from the ANIM THREAD, where ND calls it from the game thread --
// so "ND does it here" is not a thread-safety argument for us. Default OFF; flip and measure.
using OverlayRemap_t = uintptr_t(__fastcall*)(uintptr_t);

static uintptr_t OverlayRemap(uintptr_t anim) {
    uintptr_t r = 0;
    __try { r = reinterpret_cast<OverlayRemap_t>(g_base + 0x15BA320)(anim); }
    __except (EXCEPTION_EXECUTE_HANDLER) { r = 0; }
    return r;
}

// Live toggle for the overlay remap above, so it can be A/B'd in one session
// without a rebuild.
// ON (co-op, 2026-11-29): with it off ~1 clip per frame could not be resolved on the receiver
// (overlay variants carry names the receiver cannot look up) and was replayed as the bind pose:
// the partner copy's whole-body jumps. The F10 self-mirror test showed 0 missing clips with it on.
volatile long g_txOverlayRemap = 1;

// SENDER, ANIM THREAD: copy the just-emitted inner list [cursorIn,cursorOut) and
// translate it into a portable template: clip ptr -> clip SID, feather ptrs -> 0
// (the receiver re-derives them). Any unknown opcode -- which may hide a pointer --
// voids the whole frame.
// Diagnostics (partner A-pose): per channel (0 player, 1 enemy), commands the capture could not
// carry and replaced with a bind pose in their slot, and whole frames it dropped.
static volatile long g_tsFrames[2], g_tsJoint[2], g_tsRaw[2], g_tsUnnamed[2], g_tsDropped[2], g_tsLastOp[2];
void NetTakeTxSubstStats(int chan, long* frames, long* jointPose, long* rawPtr, long* unnamed, long* dropped, long* lastUnknownOp)
{
    if (chan < 0 || chan > 1) return;
    *frames = _InterlockedExchange(&g_tsFrames[chan], 0);
    *jointPose = _InterlockedExchange(&g_tsJoint[chan], 0);
    *rawPtr = _InterlockedExchange(&g_tsRaw[chan], 0);
    *unnamed = _InterlockedExchange(&g_tsUnnamed[chan], 0);
    *dropped = _InterlockedExchange(&g_tsDropped[chan], 0);
    *lastUnknownOp = _InterlockedExchange(&g_tsLastOp[chan], -1);
}

// Diagnostics (grab A-pose): per channel, lists published, how many of them had NO clip at all
// (only blank / bind-pose producers -- the pose then comes from something we do not ship), and
// which plugin steps were dropped (by SID, with counts).
static volatile long g_tlLists[2], g_tlNoClip[2], g_tlEmpties[2];
// Trap mine planting: the planting animations (Ellie / Abby, standing / crouched / prone). Planting
// goes through no throw / spawn path the mod can hook, but its animation is in our capture.
static const uint64_t kPlantMineAnims[] = {
    SID("ellie-plant-trap-mine-ref"), SID("ellie-plant-trap-mine-part"), SID("ellie-plant-trap-mine-add"), SID("ellie-plant-trap-mine-gesture"),
    SID("ellie-crouch-plant-trap-mine-ref"), SID("ellie-crouch-plant-trap-mine-part"), SID("ellie-crouch-plant-trap-mine-add"), SID("ellie-crouch-plant-trap-mine-gesture"),
    SID("ellie-prone-plant-trap-mine-ref"), SID("ellie-prone-plant-trap-mine-part"), SID("ellie-prone-plant-trap-mine-add"), SID("ellie-prone-plant-trap-mine-gesture"),
    SID("abby-plant-trap-mine-ref"), SID("abby-plant-trap-mine-part"), SID("abby-plant-trap-mine-add"), SID("abby-plant-trap-mine-gesture"),
    SID("abby-crouch-plant-trap-mine-ref"), SID("abby-crouch-plant-trap-mine-part"), SID("abby-crouch-plant-trap-mine-add"), SID("abby-crouch-plant-trap-mine-gesture"),
    SID("abby-prone-plant-trap-mine-ref"), SID("abby-prone-plant-trap-mine-part"), SID("abby-prone-plant-trap-mine-add"), SID("abby-prone-plant-trap-mine-gesture"),
};
static volatile long g_plantMineFrames = 0;     // captured player frames that contained a planting clip
long NetTakePlantMineFrames() { return _InterlockedExchange(&g_plantMineFrames, 0); }
static volatile long g_tlD1Set[2], g_tlD1Last[2];
void NetTakeTxClipD1(int chan, long* count, long* last)
{
    if (chan < 0 || chan > 1) return;
    *count = _InterlockedExchange(&g_tlD1Set[chan], 0);
    *last = _InterlockedExchange(&g_tlD1Last[chan], 0);
}
static volatile long long g_tlPlugSid[2][8];
static volatile long g_tlPlugN[2][8];
void NetTakeTxListStats(int chan, long* lists, long* noClip, long* empties, uint64_t* sids8, long* counts8)
{
    if (chan < 0 || chan > 1) return;
    *lists = _InterlockedExchange(&g_tlLists[chan], 0);
    *noClip = _InterlockedExchange(&g_tlNoClip[chan], 0);
    *empties = _InterlockedExchange(&g_tlEmpties[chan], 0);
    for (int k = 0; k < 8; ++k) {
        sids8[k] = static_cast<uint64_t>(g_tlPlugSid[chan][k]);
        counts8[k] = _InterlockedExchange(&g_tlPlugN[chan][k], 0);
    }
}
static void NotePluginDropped(int chan, uint64_t sid)
{
    for (int k = 0; k < 8; ++k) {
        if (static_cast<uint64_t>(g_tlPlugSid[chan][k]) == sid) { _InterlockedIncrement(&g_tlPlugN[chan][k]); return; }
        if (g_tlPlugSid[chan][k] == 0) {
            if (_InterlockedCompareExchange64(&g_tlPlugSid[chan][k], static_cast<long long>(sid), 0) == 0) {
                _InterlockedIncrement(&g_tlPlugN[chan][k]);
                return;
            }
            if (static_cast<uint64_t>(g_tlPlugSid[chan][k]) == sid) { _InterlockedIncrement(&g_tlPlugN[chan][k]); return; }
        }
    }
}

// M3.100 scripted-scene log: the game's scripted scenes with button prompts ("IGCs", names
// igc-...) play as animation clips on the player, not through the cutscene system. Any clip of
// the local player's captured list whose name id is in this table is published with the time
// it was seen; coop.cpp (TickIgcLog, game thread) logs when one starts / changes / ends.
struct IgcName { uint64_t id; const char* name; };
static const IgcName kIgcNames[] = {
#include "igc-names.inc"
};
static volatile long long g_igcSeenId = 0;
static volatile long g_igcSeenMs = 0;
static const IgcName* FindIgc(uint64_t id)
{
    size_t lo = 0, hi = sizeof(kIgcNames) / sizeof(kIgcNames[0]);
    while (lo < hi) {
        const size_t mid = (lo + hi) / 2;
        if (kIgcNames[mid].id < id) lo = mid + 1; else hi = mid;
    }
    return (lo < sizeof(kIgcNames) / sizeof(kIgcNames[0]) && kIgcNames[lo].id == id) ? &kIgcNames[lo] : nullptr;
}
uint64_t NetTakeLocalIgc(long* ageMs, const char** name)
{
    const uint64_t id = static_cast<uint64_t>(g_igcSeenId);
    *ageMs = id ? g_nowMs - g_igcSeenMs : 1 << 30;
    const IgcName* e = id ? FindIgc(id) : nullptr;
    *name = e ? e->name : "?";
    return id;
}
static inline void NoteIgcClip(uint64_t id)
{
    if (!id || !FindIgc(id)) return;
    _InterlockedExchange64(&g_igcSeenId, static_cast<long long>(id));
    _InterlockedExchange(&g_igcSeenMs, g_nowMs);
}

void CaptureLocalList(uintptr_t a3, uint32_t cursorIn, uint32_t cursorOut, TxChan* ch) {
    const int tsChan = (ch == nullptr) ? 0 : 1;           // 0 = the player, 1 = an enemy channel
    uint32_t tlClips = 0, tlEmpties = 0;
    bool tlPlant = false;
    _InterlockedIncrement(&g_tsFrames[tsChan]);
    if (cursorOut <= cursorIn) { TxPublishTo(ch, nullptr, 0); return; }
    uint32_t n = cursorOut - cursorIn;
    uintptr_t buf = Rd<uintptr_t>(a3);
    if (n > (uint32_t)kMaxAnimCmdDwords) { TxPublishTo(ch, nullptr, 0); return; }
    if (!San(buf)) { TxPublishTo(ch, nullptr, 0); return; }

    uint32_t t[kMaxAnimCmdDwords];
    if (!SafeRW(buf + 4ull * cursorIn, t, (size_t)n * 4, false)) { TxPublishTo(ch, nullptr, 0); return; }

    // RE-ENCODE (never filter). Build the portable list into `out`, substituting
    // in place where a command isn't portable. Any command we can neither carry nor
    // substitute aborts the WHOLE frame -- a hole would corrupt the slot graph.
    uint32_t out[kMaxAnimCmdDwords];
    uint32_t o = 0;
    uint32_t headers = 0, terms = 0;

#define TX_SKIP() do { _InterlockedIncrement(&g_tsDropped[tsChan]); TxPublishTo(ch, nullptr, 0); return; } while (0)

    for (uint32_t i = 0; i < n; ) {
        uint32_t sz = CmdSize(t[i]);
        uint32_t op = CmdOp(t[i]);
        if (sz == 0 || i + sz > n) TX_SKIP();              // malformed capture
        if (o + sz + 6 > (uint32_t)kMaxAnimCmdDwords) TX_SKIP();

        switch (op) {
        case OP_HEADER:
            if (++headers != 1 || o != 0) TX_SKIP();       // exactly one, first
            memcpy(&out[o], &t[i], (size_t)sz * 4); o += sz;   // count copied verbatim
            break;

        case OP_CLIP: {                                        // ptr d2:d3 -> precomputed nameId
            ++tlClips;
            if (t[i + 1] != 0) { _InterlockedIncrement(&g_tlD1Set[tsChan]); _InterlockedExchange(&g_tlD1Last[tsChan], static_cast<long>(t[i + 1])); }
            uintptr_t p = (uintptr_t)(*reinterpret_cast<uint64_t*>(&t[i + 2]));
            // the planting check also looks at the clip BEFORE the overlay remap
            if (tsChan == 0 && San(p)) {
                const uint64_t raw0 = Rd<uint64_t>(p + ANIM_NAMEID);
                for (uint64_t pm : kPlantMineAnims) if (pm == raw0) { tlPlant = true; break; }
                NoteIgcClip(raw0);                             // M3.100 scripted-scene log
            }
            // ND resolves the ANIM OVERLAY before reading the identity (0x1409E27E1), so their
            // wire carries the post-overlay anim. Shipping the raw pointer's fields instead is
            // the leading suspect for the residual clip-resolve failures: an overlaid clip is
            // registered under the OVERLAY's nameId, so the receiver looks up a key that does not
            // exist and stamps a bind pose into that limb.
            // Keep the original pointer when the remap returns 0 -- exactly ND's rule at 0x1409E27EF.
            if (g_txOverlayRemap && San(p)) {
                uintptr_t r = OverlayRemap(p);
                if (San(r)) p = r;
            }
            uint64_t  nameId = San(p) ? Rd<uint64_t>(p + ANIM_NAMEID) : 0;
            if (tsChan == 0 && nameId) {
                for (uint64_t pm : kPlantMineAnims) if (pm == nameId) { tlPlant = true; break; }
                NoteIgcClip(nameId);
            }
            memcpy(&out[o], &t[i], (size_t)sz * 4);
            if (nameId && sz == 6) {
                // wire form: 7 dwords, the engine's own d1 kept in d6 (d1 then carries the skelId)
                out[o] = MakeCmd(OP_CLIP, 7);
                out[o + 6] = t[i + 1];
                *reinterpret_cast<uint64_t*>(&out[o + 2]) = nameId;
                out[o + 1] = San(p) ? Rd<uint32_t>(p + ANIM_SKELID) : 0;
                o += 7;
            }
            else if (nameId) {
                *reinterpret_cast<uint64_t*>(&out[o + 2]) = nameId;
                // d1 is unused padding in the engine's clip command, so we reuse it to
                // carry the anim's OWN SkeletonId. Anims are registered under
                // (nameId, skelId), and a clip may belong to a different rig than the
                // receiver's base layer (retargeted/gesture sets) -- without this the
                // receiver literally cannot form the lookup key and the clip is lost.
                out[o + 1] = San(p) ? Rd<uint32_t>(p + ANIM_SKELID) : 0;
                o += sz;
            }
            else {
                // unnameable clip -> bind pose IN PLACE, same dest slot (d4).
                _InterlockedIncrement(&g_tsUnnamed[tsChan]);
                out[o] = MakeCmd(OP_EMPTY, 2); out[o + 1] = t[i + 4]; o += 2;
            }
            break;
        }

        case OP_FEATHER: {
            // d10 is a LOCAL heap slot index -- as non-portable as a pointer. Translate
            // it to the feather blend's StringId64 and ship that in d10:d11 (d11 is
            // engine padding, so this costs nothing). If the index isn't a valid local
            // entry we cannot name it: downgrade to a plain blend rather than ship an
            // index the receiver would resolve to some unrelated mask.
            uint64_t fbSid = FeatherIdxToSid(t[i + 10]);
            if (!fbSid) {
                // Downgrade to a plain blend. 0x08 and 0x09 share the engine's handler
                // and agree on d1=srcA, d2=srcB, d3=dst, d5=weight -- but NOT on d4:
                // for a blend that dword must be the literal 1, whereas the feather
                // holds its MODE there. Copying 6 dwords verbatim silently produced a
                // blend with a garbage 'one' field, so write it explicitly.
                memcpy(&out[o], &t[i], 6 * 4);
                out[o] = MakeCmd(OP_BLEND, 6);
                out[o + 4] = 1u;
                o += 6;
                break;
            }
            memcpy(&out[o], &t[i], (size_t)sz * 4);
            *reinterpret_cast<uint64_t*>(&out[o + 6]) = 0;     // counts  d6:d7 (receiver re-derives)
            *reinterpret_cast<uint64_t*>(&out[o + 8]) = 0;     // factors d8:d9 (receiver re-derives)
            *reinterpret_cast<uint64_t*>(&out[o + 10]) = fbSid;// d10:d11 = portable identity
            o += sz;
            break;
        }

        case OP_JOINTPOSE: {                                   // 3 raw joint-pose ptrs
            // ND's own translation: a bind-pose clip at phase 0 into the same slot.
            _InterlockedIncrement(&g_tsJoint[tsChan]);
            out[o] = MakeCmd(OP_CLIP, 6);
            out[o + 1] = 0;
            *reinterpret_cast<uint64_t*>(&out[o + 2]) = SID_FALLBACK_CLIP;
            out[o + 4] = t[i + 1];                             // dest slot
            *reinterpret_cast<float*>(&out[o + 5]) = 0.0f;     // phase 0
            o += 6;
            break;
        }

        case OP_20: case OP_21: case OP_22:                    // raw ptrs, dest slot at d1
            _InterlockedIncrement(&g_tsRaw[tsChan]);
            out[o] = MakeCmd(OP_EMPTY, 2); out[o + 1] = t[i + 1]; o += 2;
            break;

        case OP_PLUGIN: {                                      // IK / gesture plugins
            // WHITELIST, mirroring ND's own netcode: they ship leg-fix-ik and ONLY leg-fix-ik,
            // asserting on every other plugin SID at both ends. Plugins are pure IN-PLACE
            // modifiers (their producer already wrote the slot), so dropping one leaves no hole
            // in the dataflow graph -- we only lose that effect. The default is therefore DROP.
            // (The per-SID findings behind this whitelist are recorded on the SID constants in
            // anim-internal.hpp.)
            uint64_t sid = *reinterpret_cast<const uint64_t*>(&t[i + 2]);

            const bool carry = (sid == SID_LEGFIXIK) ||
                (kCarryAnkleBlendIk && sid == SID_ANKLEBLENDIK);
            // Everything else is dropped, and two of them MUST be: joint-spring packs its
            // AnimSnapshotNode `this` into d6:d7, and subsystem-ik-node's d8:d9 is a pointer the
            // handler walks to a FUNCTION POINTER and calls -- shipping either is a remote
            // arbitrary-jump primitive, not merely a bad pose.
            // NOT a whitelisted plugin -> dropped. weapon-ik-feather lands here every
            // frame on an NPC, but never on the player (the player route emits no
            // command at all), so this is not the reason puppets lacked grip IK -- the
            // receiver synthesises that instead. See SID_WEAPONIKFTHR in anim-internal.hpp.
            if (!carry) { NotePluginDropped(tsChan, sid); break; }

            // Size is authoritative from d0's high half and is NOT always 10 (subsystem-ik-node
            // is 16). Refuse anything off-spec rather than desync the stream.
            // 10 is the size of the two plugins we DO carry, not of plugins in general
            // (weapon-ik-feather is 16). Both whitelisted SIDs are fixed-size, so a
            // mismatch here means a list we do not understand: drop it.
            if (sz != 10) break;

            memcpy(&out[o], &t[i], 10u * 4);
            out[o + 1] = 0;                                    // never written by any emitter
            out[o + 4] = 0;                                    // always 0 in every emit path
            out[o + 5] = 0;
            if (sid == SID_LEGFIXIK) {
                // d8:d9 is an OPTIONAL raw float* to a per-leg weight array. Null is an
                // explicitly supported in-band value meaning "use the default weight" -- it is
                // null-tested then dereferenced (0x14169009D), and ND's own net path plus most
                // of the game's own emitters already pass 0 here. So this is not a degraded
                // mode, it is the common case.
                *reinterpret_cast<uint64_t*>(&out[o + 8]) = 0;
            }
            // d6/d7 (and d9 on ankle-blend-ik) are output-pose SLOT indices in the same index
            // space as OP_BLEND's src/dst. We never renumber slots -- every command is carried
            // verbatim or replaced IN PLACE writing the SAME slot, and the dropped commands
            // (plugins, 0x1B/0x1C/0x1D metadata) allocate none -- so they stay self-consistent
            // and need no rebasing. The receiver still bounds-checks them in AnimListValid.
            o += 10;
            break;
        }

        case OP_MARK_LYR: case OP_MARK_SUB: case OP_MARK_ST:
            break;                                             // STRIP: metadata, never executed

        case OP_TERM:
            if (++terms != 1) TX_SKIP();
            memcpy(&out[o], &t[i], (size_t)sz * 4); o += sz;
            break;

        case OP_BLEND: case OP_FLIP: case OP_MIRROR: case OP_EMPTY: case OP_0F:
            if (op == OP_EMPTY) ++tlEmpties;
            memcpy(&out[o], &t[i], (size_t)sz * 4); o += sz;   // pointer-free
            break;

        default:
            _InterlockedExchange(&g_tsLastOp[tsChan], static_cast<long>(op));
            TX_SKIP();                                         // unknown -> never guess
        }
        i += sz;
    }
#undef TX_SKIP

    if (headers != 1 || terms != 1) { TxPublishTo(ch, nullptr, 0); return; }
    if (CmdOp(out[o - 2]) != OP_TERM) { TxPublishTo(ch, nullptr, 0); return; }  // 0x04 must be last

    _InterlockedIncrement(&g_tlLists[tsChan]);
    if (tlPlant) _InterlockedIncrement(&g_plantMineFrames);
    if (tlClips == 0) _InterlockedIncrement(&g_tlNoClip[tsChan]);
    if (tlEmpties) _InterlockedExchangeAdd(&g_tlEmpties[tsChan], static_cast<long>(tlEmpties));

    TxPublishTo(ch, out, (long)o);
}

// ============================================================================
//  SENDER: capture the local player's inner AnimCmdList (via the hook, published
//  in g_txCmd) plus the aim spine. Also publishes the local player's AnimControl
//  and skeleton-matched AnimTable, which BOTH roles need. Called from replication.
// ============================================================================
static uint64_t g_captureSource = 0;   // 0 = the local player
void NetSetCaptureSource(uint64_t objSid) { g_captureSource = objSid; }

void NetCaptureLocalAnim(float* spine20)
{
    for (int i = 0; i < 20; ++i) spine20[i] = 0.0f;

    uint64_t pl = DcManager::LookupObject(g_captureSource ? g_captureSource : SID("player"));
    if (!pl) { g_localAC = 0; g_localAnimTable = 0; return; }

    // publish the local player's AnimControl so the hook knows which call to capture,
    // and its base-layer AnimTable, which is the skeleton-matched table the RECEIVER
    // side uses to resolve a remote's clip nameIds (see ReplayOntoNpc).
    g_localAC = Rd<uintptr_t>((uintptr_t)pl + GO_ANIMCONTROL);
    uint64_t plBase = GetLayer(pl, SID_base);
    g_localAnimTable = San((uintptr_t)plBase) ? Rd<uintptr_t>((uintptr_t)plBase + 0x10) : 0;

    uintptr_t ad = Rd<uintptr_t>((uintptr_t)pl + 0x1C0);          // FgAnimData
    // LoginFeatherBlend resolves a feather SID against a rig via FgAnimData; the
    // receiver needs OUR player's (same rig as the sender's) to build local entries.
    g_localFgAnimData = San(ad) ? ad : 0;
    uintptr_t arr = San(ad) ? Rd<uintptr_t>(ad + 0xE0) : 0;        // local-xform array
    if (San(arr))
        for (int idx = 1; idx <= 5; ++idx)                        // spinea..neck local quats
            for (int k = 0; k < 4; ++k)
                spine20[(idx - 1) * 4 + k] = Rd<float>(arr + 48ull * idx + 16 + 4 * k);

}

// ---- co-op enemy channel (game thread) ---------------------------------------------------
void NetSetEnemyCaptureSource(uint64_t objSid)
{
    uintptr_t ac = 0;
    if (objSid) {
        const uint64_t obj = DcManager::LookupObject(objSid);
        if (obj) ac = Rd<uintptr_t>((uintptr_t)obj + GO_ANIMCONTROL);
    }
    if (!San(ac)) ac = 0;
    if (ac != g_enemyCapAC) {
        g_enemyCapAC = ac;
        TxPublishTo(&g_txEnemy, nullptr, 0);        // never ship the previous enemy's list
    }
}

void NetSetCombatCaptureSource(int chan, uint64_t objSid)
{
    if (chan < 0 || chan >= kCombatChans) return;
    uintptr_t ac = 0;
    if (objSid) {
        const uint64_t obj = DcManager::LookupObject(objSid);
        if (obj) ac = Rd<uintptr_t>((uintptr_t)obj + GO_ANIMCONTROL);
    }
    if (!San(ac)) ac = 0;
    if (ac != g_combatCapAC[chan]) {
        g_combatCapAC[chan] = ac;
        TxPublishTo(&g_txCombat[chan], nullptr, 0);
    }
}

// An enemy channel's newest list as a RAW packet (the codec's raw-dword format: no shared
// dictionary, so it can go to any receiver slot without definitions). 0 = nothing this frame.
static uint16_t ChanAnimCmdsRaw(TxChan& ch, uintptr_t capAC, uintptr_t capSkel, uint8_t* out, uint16_t maxBytes, uint32_t* outSkelId)
{
    if (outSkelId) *outSkelId = 0;
    if (!g_animSyncEnabled || !capAC) return 0;
    static uint32_t snap[kMaxAnimCmdDwords];
    long n = 0;
    for (int tries = 0; ; ++tries) {
        const uint32_t gen0 = ch.gen.load(std::memory_order_acquire);
        if (!(gen0 & 1u)) {
            n = ch.len;
            if (n <= 0 || n > (long)kMaxAnimCmdDwords) return 0;
            memcpy(snap, ch.cmd, (size_t)n * 4);
            std::atomic_thread_fence(std::memory_order_acquire);
            if (ch.gen.load(std::memory_order_relaxed) == gen0) break;
        }
        if (tries >= 7) return 0;
    }
    const uintptr_t skel = capSkel;
    if (!San(skel)) return 0;
    if (outSkelId) *outSkelId = Rd<uint32_t>(skel + 52);
    animcodec::BitW w(out, maxBytes);                // the codec's own writer (MSB-first), raw format
    w.put(0, 1); w.put((uint64_t)n, 16);
    for (long k = 0; k < n; ++k) w.put(snap[k], 32);
    if (!w.ok) return 0;
    return (uint16_t)w.pos;
}
uint16_t NetGetEnemyAnimCmdsRaw(uint8_t* out, uint16_t maxBytes, uint32_t* outSkelId)
{
    return ChanAnimCmdsRaw(g_txEnemy, g_enemyCapAC, g_enemyCapSkel, out, maxBytes, outSkelId);
}
uint16_t NetGetCombatAnimCmdsRaw(int chan, uint8_t* out, uint16_t maxBytes, uint32_t* outSkelId)
{
    if (chan < 0 || chan >= kCombatChans) return 0;
    return ChanAnimCmdsRaw(g_txCombat[chan], g_combatCapAC[chan], g_combatCapSkel[chan], out, maxBytes, outSkelId);
}

// spinea..neck local quats of any character (what NetCaptureLocalAnim reads for the player)
bool NetGetObjectSpine(uint64_t objSid, float* spine20)
{
    for (int i = 0; i < 20; ++i) spine20[i] = 0.0f;
    const uint64_t obj = objSid ? DcManager::LookupObject(objSid) : 0;
    if (!obj) return false;
    const uintptr_t ad = Rd<uintptr_t>((uintptr_t)obj + 0x1C0);
    const uintptr_t arr = San(ad) ? Rd<uintptr_t>(ad + 0xE0) : 0;
    if (!San(arr)) return false;
    for (int idx = 1; idx <= 5; ++idx)
        for (int k = 0; k < 4; ++k)
            spine20[(idx - 1) * 4 + k] = Rd<float>(arr + 48ull * idx + 16 + 4 * k);
    return true;
}

// Diagnostics: the first `count` joints of a character's animated pose (the same array the
// spine read uses: 48-byte joints, rotation quat at +16, translation at +32). out[j*8+0..3] =
// quat, out[j*8+4..6] = translation. False when the object or array is missing / all zero.
bool NetGetObjectJoints(uint64_t objSid, int count, float* out)
{
    for (int i = 0; i < count * 8; ++i) out[i] = 0.0f;
    const uint64_t obj = objSid ? DcManager::LookupObject(objSid) : 0;
    if (!obj) return false;
    const uintptr_t ad = Rd<uintptr_t>((uintptr_t)obj + 0x1C0);
    const uintptr_t arr = San(ad) ? Rd<uintptr_t>(ad + 0xE0) : 0;
    if (!San(arr)) return false;
    bool any = false;
    for (int j = 0; j < count; ++j)
        for (int k = 0; k < 7; ++k) {
            const float v = Rd<float>(arr + 48ull * j + 16 + 4 * k);
            out[j * 8 + k] = v;
            if (v != 0.0f) any = true;
        }
    return any;
}

namespace animcodec {

    // How often every reference re-carries its 64-bit definition. Bounds how long a receiver
    // can stay poisoned after losing a definition burst: worst case one interval of held pose,
    // then it self-heals. Cost is ~64 bits x distinct clips (typically 6-12) twice a second
    // = ~0.2 KB/s per link, and only on those packets -- steady state is unchanged.
    static constexpr uint64_t kAnimKeyframeIntervalMs = 500;

    // ---- sender dictionary -----------------------------------------------------
    static uint64_t g_txKey[DICT_CAP];
    static uint8_t  g_txSends[DICT_CAP];
    static uint32_t g_txCount = 0;
    EncStats g_encStats{};
    uint32_t g_txDictCount = 0;
    // Seeded per-process, NOT zero: two peers must not both start at epoch 0, or a
    // restarted sender's indices would be resolved against the receiver's stale table.
    uint8_t  g_txEpoch = (uint8_t)(GetTickCount64() & 0xFF);

    // Keys whose definition rides in the packet currently being built. The budget is
    // charged ONCE PER PACKET and only when that packet is actually transmitted:
    //  - charging per REFERENCE burned all 8 packets of loss-redundancy inside a single
    //    frame (a mask used by 3 feather commands spent 3 of its 8 immediately);
    //  - charging SPECULATIVELY spent budget on frames that were then shipped as raw
    //    dwords, which carry no definitions at all.
    // Either way the receiver could end up permanently unable to resolve an index, which
    // rejects every later packet and freezes the puppet for the rest of the match.
    enum : uint32_t { TXPEND_MAX = 128 };
    static uint32_t g_txPend[TXPEND_MAX];
    static uint32_t g_txPendN = 0;

    // ---- KEYFRAMES: the dictionary repair path ---------------------------------
    // DICT_REPEAT gives each key 8 definitions, but they ride in 8 CONSECUTIVE packets
    // (~133 ms at 60 Hz, ~55 ms at 144 Hz -- the better your frame rate, the thinner the
    // window). One burst loss over that window and the receiver can never resolve that
    // index again: GetRef fails -> the whole packet is rejected -> the rx gen never advances
    // -> the puppet holds its last pose FOR THE REST OF THE MATCH. The only other re-arm is
    // TxDictReset, whose callers are all lifecycle events (the session layer drives
    // NetAnimDictReset on every teardown), so keyframes are the in-stream repair path.
    //
    // ND avoid this by making their dictionary per-PACKET (stateless), which costs them up
    // to 64 bits x 64 refs on EVERY packet. We keep our per-session indices and instead
    // force every reference in one packet to carry its definition, twice a second. Same
    // recovery guarantee, ~3% of the steady-state cost.
    //
    // This is wire-COMPATIBLE with the existing decoder: PutRef already writes a per-
    // reference needDef bit, and GetRef stores on definition and is idempotent on repeats.
    // So a keyframe is just a packet where every bit happens to be 1. No protocol bump.
    static uint64_t g_txKeyframeMs = 0;
    static bool     g_txForceDefs = false;   // set for one packet by NetGetLocalAnimCmds
    // M3.61: a full keyframe (64 bits on EVERY reference at once) pushed player packets over
    // the MTU. Each keyframe now re-defines a QUARTER of the indices (idx & 3 == phase), one
    // every interval/4 -- the same full repair cycle and bandwidth, a quarter of the spike.
    static uint32_t g_txKfPhase = 0;
    // Bitstream bytes that fit one 1472 B datagram: minus the 12 B packet header, the 11 B
    // AnimCmdPayload fixed part, and 16 B headroom for a relay header.
    static constexpr uint16_t kAnimMtuBudgetBytes = 1472 - 12 - 11 - 16;

    void TxDictReset() {
        g_txCount = 0;
        ++g_txEpoch;
        memset(g_txSends, 0, sizeof(g_txSends));
        g_txPendN = 0;
        g_txKeyframeMs = 0;                   // next packet is a keyframe
    }
    void TxPendBegin() { g_txPendN = 0; }
    static void TxPendCommit() {
        for (uint32_t k = 0; k < g_txPendN; ++k) {
            const uint32_t i = g_txPend[k];
            if (i < DICT_CAP && g_txSends[i] < DICT_REPEAT) ++g_txSends[i];
        }
        g_txPendN = 0;
    }

    // Returns index, and whether the definition must ride along this packet.
    static uint32_t TxDictRef(uint64_t key, bool& needDef) {
        uint32_t idx = DICT_LITERAL;
        for (uint32_t i = 0; i < g_txCount; ++i)
            if (g_txKey[i] == key) { idx = i; break; }

        if (idx == DICT_LITERAL) {
            if (g_txCount >= DICT_CAP) { needDef = true; return DICT_LITERAL; }  // full -> literal
            idx = g_txCount++;
            g_txKey[idx] = key;
            g_txSends[idx] = 0;                       // charged by TxPendCommit, not here
        }
        // Already defined earlier in THIS packet -> index-only (the decoder stores on the
        // first definition and is idempotent on repeats).
        for (uint32_t k = 0; k < g_txPendN; ++k)
            if (g_txPend[k] == idx) { needDef = false; return idx; }

        // Keyframe: define EVERY reference regardless of how many times it has been sent.
        // This is what makes a receiver that missed all 8 original copies recoverable.
        if (g_txForceDefs && (idx & 3u) == g_txKfPhase) {
            needDef = true;
            if (g_txPendN < TXPEND_MAX) g_txPend[g_txPendN++] = idx;
            return idx;
        }

        needDef = (g_txSends[idx] < DICT_REPEAT);
        if (needDef && g_txPendN < TXPEND_MAX) g_txPend[g_txPendN++] = idx;
        return idx;
    }

    void PutRef(BitW& w, uint64_t key) {
        bool needDef = false;
        const uint32_t idx = TxDictRef(key, needDef);
        w.put(needDef ? 1u : 0u, 1);
        w.put(idx, 10);
        if (needDef) { w.put(key, 64); ++g_encStats.defs; }
        if (idx == DICT_LITERAL) ++g_encStats.literals;
        g_txDictCount = g_txCount;
    }

} // namespace animcodec

// SENDER: bit-pack the latest captured list into the outgoing packet. Returns BITS
// written (0 = send nothing). Falls back to a raw dword dump if the packer refuses
// the list, so a frame is never lost to the codec -- only made bigger.
uint16_t NetGetLocalAnimCmds(uint8_t* out, uint16_t maxBytes,
    uint32_t* outSkelId, uint8_t* outEpoch)
{
    using namespace animcodec;
    if (outSkelId) *outSkelId = 0;
    if (outEpoch)  *outEpoch = 0;
    if (!g_animSyncEnabled) return 0;                    // kill switch: send no AnimCmd packet

    const uint64_t nowMs = GetTickCount64();

    // Is this packet a keyframe? Decided BEFORE encoding because TxDictRef reads it.
    // If this frame then bails before the encode it stays armed, which is what we want --
    // we still owe a keyframe. It cannot stick on, because the timer is only stamped once
    // a keyframe has actually been encoded and returned.
    g_txForceDefs = (nowMs - g_txKeyframeMs) >= kAnimKeyframeIntervalMs / 4;   // a quarter each time

    // Snapshot the anim-thread capture buffer into a game-thread-private copy BEFORE encoding.
    // Encoding g_txCmd LIVE and bailing at the tail (return 0 -> send NOTHING) whenever the anim
    // thread re-captures mid-encode loses a large fraction of frames: the encode is slow, so that
    // race fires often and the puppet HOLDS its pose instead of getting a fresh list -- the "anim
    // skips a frame" symptom. (Anim-job load shifts the capture's phase against the encode window,
    // which is why simple/idle anims stall worst.) Snapshotting first shrinks the race window to a
    // fast memcpy and, on a race, RE-snapshots instead of dropping the frame. Capture is once per
    // frame, so this converges in 1-2 tries. The tear check is the g_txGen seqlock, not a length
    // compare: two same-length captures lapping the copy would otherwise ship a spliced list.
    static uint32_t txSnap[kMaxAnimCmdDwords];           // game-thread only; the stable list we encode
    long n;
    for (int tries = 0; ; ++tries) {
        const uint32_t gen0 = g_txGen.load(std::memory_order_acquire);
        if (!(gen0 & 1u)) {                                   // even = no publish in flight
            n = g_txLen;
            if (n <= 0 || n > (long)kMaxAnimCmdDwords) return 0;   // no list this frame / too big
            memcpy(txSnap, g_txCmd, (size_t)n * 4);
            std::atomic_thread_fence(std::memory_order_acquire);   // finish the copy before re-reading gen
            if (g_txGen.load(std::memory_order_relaxed) == gen0)   // untorn, whole snapshot
                break;
        }
        if (tries >= 7) return 0;                             // capture churning absurdly fast this frame (very rare)
    }

    uintptr_t skel = (uintptr_t)g_localSkel;
    if (!San(skel)) return 0;                            // no rig id -> receiver can't gate
    if (outSkelId) *outSkelId = Rd<uint32_t>(skel + 52); // ArtItemSkeleton id

    uint8_t epoch = 0;
    // MTU first (M3.61): a packet over ~1472 B is split by IP, and losing either half loses the
    // frame. Try the frame within one datagram; if a keyframe quarter does not fit, send the
    // frame without it (the keyframe stays owed, next frame); only a frame that cannot fit at
    // all goes out at full size as before.
    static uint32_t s_fit = 0, s_kfLate = 0, s_big = 0, s_raw = 0, s_maxBytes = 0;
    const uint16_t budget = (std::min)(maxBytes, kAnimMtuBudgetBytes);
    uint32_t bits = NetAnimEncode(txSnap, (uint32_t)n, out, budget, &epoch);
    if (bits == 0 && g_txForceDefs) {
        g_txForceDefs = false;
        ++s_kfLate;
        bits = NetAnimEncode(txSnap, (uint32_t)n, out, budget, &epoch);
    }
    if (bits) ++s_fit;
    else if (maxBytes > budget) {
        bits = NetAnimEncode(txSnap, (uint32_t)n, out, maxBytes, &epoch);
        if (bits) ++s_big;
    }
    // txSnap is a stable private copy, so there is no mid-encode race to abort on.

    if (bits == 0) {
        ++s_raw;
        // Packer refused (or ran out of room): ship the raw dwords instead. Same data,
        // old size. Correctness first -- the codec must never cost us a frame. NOTE the
        // raw dump carries NO dictionary definitions, so the pending budget must be
        // discarded, not committed, or the receiver would be charged for definitions
        // it never received and could never resolve those indices again.
        TxPendBegin();
        BitW w(out, maxBytes);
        w.put(0, 1); w.put((uint64_t)n, 16);
        for (long k = 0; k < n; ++k) w.put(txSnap[k], 32);
        if (!w.ok) return 0;
        bits = w.pos;
    }
    if (bits > 0xFFFFu) { TxPendBegin(); return 0; }
    if (outEpoch) *outEpoch = epoch;

    // The packet is going out: NOW charge one definition per key that rode in it.
    TxPendCommit();

    // A keyframe only counts once it has actually been encoded and is being returned for
    // transmission. Stamping it earlier would let a frame that bailed (packer refused,
    // no rig, oversized list) reset the timer without any definitions reaching the wire.
    if (g_txForceDefs) { g_txKeyframeMs = nowMs; g_txKfPhase = (g_txKfPhase + 1u) & 3u; }
    g_txForceDefs = false;

    // Breakdown of the biggest frame in the window (M3.62: what fills an oversized packet).
    static EncStats s_bigStats{};
    static long     s_bigDwords = 0;
    if ((bits + 7u) / 8u > s_maxBytes) {
        s_maxBytes = (bits + 7u) / 8u;
        s_bigStats = g_encStats;                       // the encode that is being sent
        s_bigDwords = n;
    }
    static uint64_t s_statAt = 0;
    if (nowMs - s_statAt >= 10000) {
        if (s_statAt && (s_fit || s_big || s_raw)) {
            TO1_LOG("[anim-tx] player frames last 10 s: %u fit one packet, %u too big (sent split), %u raw, %u keyframes postponed; biggest %u B\n",
                s_fit, s_big, s_raw, s_kfLate, s_maxBytes);
            const EncStats& e = s_bigStats;
            TO1_LOG("[anim-tx]   biggest = %ld dwords in: clips %u = %u B (phase %u B, d1 %u B) | blends %u = %u B | feathers %u = %u B | raw %u = %u B | other %u = %u B | %u definitions (%u B), %u literal refs | dictionary %u/%u\n",
                s_bigDwords,
                e.n[EncStats::CLIP], e.bits[EncStats::CLIP] / 8, e.phaseBits / 8, e.d1Bits / 8,
                e.n[EncStats::BLEND], e.bits[EncStats::BLEND] / 8,
                e.n[EncStats::FEATHER], e.bits[EncStats::FEATHER] / 8,
                e.n[EncStats::RAW], e.bits[EncStats::RAW] / 8,
                e.n[EncStats::OTHER], e.bits[EncStats::OTHER] / 8,
                e.defs, e.defs * 8, e.literals, g_txDictCount, (unsigned)DICT_CAP);
            char rawOps[200]; int len = 0; rawOps[0] = 0;
            for (int o = 0; o < 64 && len < 180; ++o)
                if (e.rawN[o]) len += snprintf(rawOps + len, sizeof(rawOps) - len, " op%02X x%u (%u dw)", o, e.rawN[o], e.rawDw[o]);
            if (len) TO1_LOG("[anim-tx]   raw escapes:%s\n", rawOps);
        }
        s_statAt = nowMs;
        s_fit = s_kfLate = s_big = s_raw = s_maxBytes = 0;
    }
    return (uint16_t)bits;
}

// TX-ONLY re-definition. Bumps our transmit epoch + re-arms every clip to be defined
// again, so ALL receivers re-learn our clips (the epoch change drives RxDictEpoch on
// their side). Use this for INCREMENTAL lifecycle events (a peer joins, a roster grows,
// a keepalive re-Hello) instead of NetAnimDictReset: it must NOT wipe other senders'
// learned rx dictionaries -- a converged co-present sender never re-emits its definitions,
// so a wholesale rx clear would freeze that sender's puppet permanently. A genuinely
// restarted relay peer comes back with a fresh random tx epoch, which RxDictEpoch handles
// per-sender on its first post-restart packet, so no rx clear is needed here.
void NetAnimTxReset()
{
    animcodec::TxDictReset();
}