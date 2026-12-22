// Bones by name (M3.137, protocol 79). Streamed poses are joint rotations by index, and were only
// written onto a copy with the same number of joints. In No Return the same enemy gets a random
// body on each PC, and the partner's copy wears our own run's look, so whole finishers were
// received and never shown (M3.134 test: "148 poses, 0 frames written"). Now each side sends the
// joint names of the skeletons it streams (once each, repeated now and then: unreliable packets),
// and the receiver writes every joint it has under the same name.
//
// Where the names are (exe, has-joint? -> 1573820 -> 1610FB0): object +0x1C0 = its anim data,
// +0x28 = its ArtItemSkeleton; +0x34 skeleton id, +0x48 joint count, +0x68 -> { name, ? } x 16 B.
#include "anim.hpp"
#include "anim-internal.hpp"
#include "net-protocol.hpp"
#include "net-session.hpp"
#include "log.hpp"

#include <algorithm>
#include <cstring>
#include <iterator>
#include <unordered_map>
#include <vector>

namespace {
    struct Sent { int times = 0; float at = -100.0f; float used = 0.0f; };
    std::unordered_map<uint32_t, std::vector<uint32_t>> g_ours;     // skeleton id -> joint name hashes (this game)
    std::unordered_map<uint32_t, std::vector<uint32_t>> g_theirs;   // ... of the partner's game
    std::unordered_map<uint32_t, Sent> g_sent;
    std::unordered_map<uint64_t, NetPoseMap*> g_maps;               // (theirs, ours) -> never freed: the anim thread reads them
    float g_bonesClock = 0.0f, g_nextSend = 0.0f;
    bool g_loopback = false;                               // self-test: what we send comes back as the partner's

    uint32_t Hash32(uint64_t sid) { return static_cast<uint32_t>(sid) ^ static_cast<uint32_t>(sid >> 32); }

    uintptr_t SkeletonOf(uintptr_t obj)
    {
        const uintptr_t ad = San(obj) ? Rd<uintptr_t>(obj + 0x1C0) : 0;
        const uintptr_t skel = San(ad) && !(ad & 7) ? Rd<uintptr_t>(ad + 0x28) : 0;
        return San(skel) && !(skel & 7) ? skel : 0;       // (an odd address = the object was moved or freed meanwhile)
    }

    const std::vector<uint32_t>* Names(uintptr_t obj, uint32_t* id)
    {
        *id = 0;
        const uintptr_t skel = SkeletonOf(obj);
        if (!skel) return nullptr;
        const uint32_t sid = Rd<uint32_t>(skel + 0x34);
        if (!sid) return nullptr;
        auto it = g_ours.find(sid);
        if (it == g_ours.end()) {
            const uint32_t n = Rd<uint32_t>(skel + 0x48);
            const uintptr_t table = Rd<uintptr_t>(skel + 0x68);
            if (n < 8 || n > 2048 || !San(table)) return nullptr;
            const uint32_t take = (std::min)(n, static_cast<uint32_t>(kCoopBoneNames));
            static uint64_t raw[kCoopBoneNames * 2];
            if (!SafeRW(table, raw, take * 16, false)) return nullptr;
            std::vector<uint32_t> v(take);
            int named = 0;
            for (uint32_t i = 0; i < take; ++i) { v[i] = Hash32(raw[i * 2]); if (raw[i * 2] >> 32) ++named; }
            if (named < static_cast<int>(take) - 2) return nullptr;     // not a name table
            TO1_LOG("[bones] skeleton %08X here: %u joints\n", sid, n);
            it = g_ours.emplace(sid, std::move(v)).first;
        }
        *id = sid;
        return &it->second;
    }
}

uint32_t NetPoseSkeleton(uintptr_t obj)
{
    uint32_t id = 0;
    if (!Names(obj, &id)) return 0;
    g_sent[id].used = g_bonesClock;
    return id;
}

bool NetPoseMapFor(uint32_t theirSkel, uintptr_t obj, const NetPoseMap** out)
{
    *out = nullptr;
    uint32_t id = 0;
    const std::vector<uint32_t>* ours = Names(obj, &id);
    if (!theirSkel || !ours) return true;                  // unknown: the joint count decides, as before
    if (theirSkel == id) return true;                      // the same skeleton
    const auto t = g_theirs.find(theirSkel);
    if (t == g_theirs.end()) return false;                 // its names are still on the way
    const uint64_t key = (static_cast<uint64_t>(theirSkel) << 32) | id;
    auto it = g_maps.find(key);
    if (it == g_maps.end()) {
        auto* m = new NetPoseMap{};
        m->n = static_cast<int>((std::min)(ours->size(), std::size(m->from)));
        std::unordered_map<uint32_t, int16_t> at;
        for (size_t i = t->second.size(); i-- > 0;) at[t->second[i]] = static_cast<int16_t>(i);
        int same = 0;
        for (int j = 0; j < m->n; ++j) {
            const auto a = at.find((*ours)[j]);
            m->from[j] = a == at.end() || !(*ours)[j] ? static_cast<int16_t>(-1) : a->second;
            if (m->from[j] >= 0) ++same;
        }
        m->same = same;
        TO1_LOG("[bones] their skeleton %08X (%zu joints) on ours %08X (%zu): %d joints have the same name%s\n", theirSkel, t->second.size(),
            id, ours->size(), same, same < 20 ? " -> not posed" : "");
        it = g_maps.emplace(key, m).first;
    }
    if (it->second->same < 20) return false;               // another kind of body (a dog, ...)
    *out = it->second;
    return true;
}

void NetOnBones(const uint8_t* data, size_t size)
{
    CoopBonesPayload p;
    if (size < offsetof(CoopBonesPayload, name)) return;
    memcpy(&p, data, (std::min)(size, sizeof(p)));
    if (!p.skelId || p.count < 8 || p.count > kCoopBoneNames || size < offsetof(CoopBonesPayload, name) + 4u * p.count) return;
    if (g_theirs.count(p.skelId)) return;
    if (g_theirs.size() > 512) return;
    g_theirs[p.skelId].assign(p.name, p.name + p.count);
}

void NetBonesTick(float dt)
{
    g_bonesClock += dt;
    if (g_bonesClock < g_nextSend) return;
    g_nextSend = g_bonesClock + 0.05f;
    static constexpr float kEvery[] = { 0.0f, 0.5f, 1.0f, 3.0f, 8.0f };
    for (auto& [id, s] : g_sent) {
        if (g_bonesClock - s.used > 5.0f) continue;        // not streamed now
        if (g_bonesClock - s.at < (s.times < 5 ? kEvery[s.times] : 6.0f)) continue;
        const auto it = g_ours.find(id);
        if (it == g_ours.end()) continue;
        static CoopBonesPayload p;
        p.skelId = id;
        p.count = static_cast<uint16_t>(it->second.size());
        p.pad = 0;
        memcpy(p.name, it->second.data(), 4u * p.count);
        net::session::SendCoopBones(&p, offsetof(CoopBonesPayload, name) + 4u * p.count);
        if (g_loopback) NetOnBones(reinterpret_cast<const uint8_t*>(&p), sizeof(p));
        s.at = g_bonesClock; ++s.times;
        return;                                            // one a time
    }
}

void NetBonesLoopback(bool on) { g_loopback = on; }

// Self-test: the pointers of the M3.138 crash (an enemy's object replaced under us), and one that
// looks fine but is not mapped. Returning at all is the pass.
bool NetBonesBadPointerTest()
{
    alignas(16) static uint8_t obj[0x200] = {}, ad[0x40] = {};
    *reinterpret_cast<uintptr_t*>(obj + 0x1C0) = reinterpret_cast<uintptr_t>(ad);
    bool ok = true;
    for (const uintptr_t bad : { uintptr_t(0x296469), uintptr_t(0x296468), uintptr_t(0x7FFFFFFF0000) }) {
        *reinterpret_cast<uintptr_t*>(ad + 0x28) = bad;
        if (NetPoseSkeleton(reinterpret_cast<uintptr_t>(obj))) ok = false;
        uint32_t v = 0;
        if (SafeRW(bad, &v, sizeof v, false)) ok = false;
    }
    return ok;
}

// A new session: the names must go out again. What we know of the partner's skeletons stays (the
// ids and joints are the game's own, the same on every PC).
void NetBonesReset() { g_sent.clear(); }
