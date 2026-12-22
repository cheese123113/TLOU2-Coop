#pragma once

#include <cstddef>
#include <cstdint>

#include "sid/sid.hpp"

// M2: shared enemies.
//  - Damage / deaths both ways (NEVT_COOP_ENEMY, see net-protocol.hpp).
//  - Positions from the host (NetPacketType::CoopEnemies): on the partner every enemy the host
//    lists becomes a "follower" -- its own AI is switched off and it moves where the host's is.
namespace coop::enemies {

    void Tick(float dt);                                   // while connected, from CoopTick
    void OnEvent(uint8_t senderSlot, const uint8_t* data, uint8_t size);
    void OnHostState(const uint8_t* data, size_t size);    // partner: CoopEnemies packet from the host
    void OnHostAlive(const uint8_t* data, size_t size);    // partner: CoopAlive snapshot from the host
    int  RemoveAll();                                      // M3.134: every enemy here goes, not told as kills (No Return: the host finished)
    void SendAliveSnapshot();                              // host: every enemy alive here -> partners
    void NoteShot(uint32_t shooterId);                     // host, from the shot hook (any thread): an enemy fired
    void OnEnemyFire(uint8_t senderSlot, const uint8_t* data, uint8_t size);   // partner: copy fires
    void OnAlert(uint8_t senderSlot, const uint8_t* data, uint8_t size);       // M3.95: shared alerts
    // M3.102: the partner's stealth status (CoopStealthEvent), and whether our copy of that
    // partner must stay hidden from our enemies: its own game detects it (ownAi) and no enemy
    // there has fought it for a few seconds. False when unknown (old behaviour).
    void OnStealth(uint8_t senderSlot, const uint8_t* data, uint8_t size);
    bool PartnerHiddenFromEnemies(int slot);

    // Partner hit reactions: a partner's gunshot / arrow arrived (its replay already makes the
    // enemy react); any other partner hit is replayed with a (gunshot-style) hit reaction.
    void NotePartnerShot(uint8_t senderSlot);

    // Melee reactions: for ~2 s after we land a melee hit on an enemy its animation is streamed
    // to the partner (CoopEnemyAnim); the partner's copy replays it, whatever weapon or move
    // caused it, then goes back to its own animation.
    void OnEnemyAnim(uint8_t senderSlot, const uint8_t* data, size_t size);
    void OnVictimPose(uint8_t senderSlot, const uint8_t* data, size_t size);
    void OnCombatAnim(uint8_t senderSlot, const uint8_t* data, size_t size);   // partner: the host's enemy-in-combat animation (unused since M3.58)
    void OnCombatPose(uint8_t senderSlot, const uint8_t* data, size_t size);   // partner: the host's enemy-in-combat pose   // CoopVictimPose: partner's execution victim
    bool MeleeStreamActive();
    bool LocalGrabActive();                                // M3.79: an enemy has us in a grab (its pose is being streamed)
    StringId64 EnemyByProcessId(uint32_t pid);             // host: the enemy with this process id (0 = not known)                              // a melee reaction / finisher is being sent or replayed right now
    bool HostEnemyLead(int* lead);                         // M3.137, joined player: living enemies on the host minus ours
    bool SelfTestMateTick(float dt, StringId64 mate);      // nr_selftest=3: who enemies fight while the partner punches them
    bool SelfTestTick(float dt);                           // nr_selftest=1: true = finished
    void Reset();                                          // session start / end

    // Engine-thread safe: is this process one of our followers? (root-locator guard)
    bool IsFollowerPtr(uintptr_t npc);
}
