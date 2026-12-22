#pragma once

#include "sid/sid.hpp"

#include <cstdint>
#include <vector>

// Campaign co-op layer on top of the Twelve Weeks net code.
//
// Two players run the same campaign chapter on their own machines; each sees the other as an
// NPC puppet that replays their position, animation, held weapon and shots. The host's game is
// the authority: the partner is loaded into the host's chapter part and placed beside it,
// follows its deaths / reloads / chapter changes and difficulty, never saves, and never dies
// (a killing hit respawns it beside the host). Enemies: coop/enemysync. Doors and pickups:
// coop/worldsync.
//
// Controls (game window focused):  F7 host  |  F8 join (Steam friend, or join_ip)  |  F6 leave
// Test keys (to be removed):  F9 spawner dump (Shift: task reload)  |  F10 test puppet
//                             (Shift: save-block test)  |  F11 npc-move-to sweep
namespace coop {

    void Tick();                       // every frame, from NetTick
    void Notify(const char* msg);      // short message on the co-op status line (HUD::SHOW_NOTIFICATION)

    // NEVT_COOP_WHERE from the host: load its story task if needed, then teleport next to it.
    void OnWhere(uint8_t senderSlot, const uint8_t* data, uint8_t size);

    // M3.99 NEVT_COOP_CUTSCENE: the partner's game started a cutscene -> move there so ours does too.
    void OnCutscene(uint8_t senderSlot, const uint8_t* data, uint8_t size);
    // M3.105 NEVT_COOP_PART: the partner's chapter part and cutscene (for the cutscene hold).
    void OnPart(uint8_t senderSlot, const uint8_t* data, uint8_t size);
    // M3.112 NEVT_COOP_INTERACT: the partner used an object and its story went on.
    void OnInteract(uint8_t senderSlot, const uint8_t* data, uint8_t size);
    // M3.116 NEVT_COOP_OBJMOVE: an object the partner pushes (a dumpster) is here now.
    void OnObjMove(uint8_t senderSlot, const uint8_t* data, uint8_t size);
    // M3.117 NEVT_COOP_CUTSKIP: the partner skipped this cutscene -> skip ours too.
    void OnCutSkip(uint8_t senderSlot, const uint8_t* data, uint8_t size);
    // M3.120 NEVT_COOP_RIDE: the partner rides a vehicle / its rail movers' distances.
    void OnRide(uint8_t senderSlot, const uint8_t* data, uint8_t size);
    // M3.123 NEVT_COOP_NRRUN: the host's No Return run (seed, character).
    void OnNrRun(uint8_t senderSlot, const uint8_t* data, uint8_t size);
    // M3.140 NEVT_COOP_SHADERS: how many shaders the partner's game still has to build.
    void OnShaders(uint8_t senderSlot, const uint8_t* data, uint8_t size);
    // M3.120: called where the partner's copy is placed each frame. While the partner rides a
    // vehicle that exists here too, pos / rot become its spot in our vehicle (returns true).
    bool RidePlacement(int slot, StringId64 npc, Vector3& pos, Quaternion& rot);

    // The playable character of the current story day ("abby" on Abby's days, else "ellie").
    const char* LocalCharacterLook();

    // Partner: loaded into the host's chapter part and placed next to the host.
    bool IsPlacedWithHost();
    // M3.122: a cutscene / scripted scene plays on our screen now, or ended less than `secs` ago.
    bool SceneWithin(float secs);

    // Players' bullets hurt each other: the host's friendlyfire setting (sent to the partner
    // with NEVT_COOP_WHERE), off by default. Read by the bullet hook.
    bool FriendlyFire();
    bool ShareLog();                   // share_log (default on): stream our log to the partner
    // enemies=local (M3.78), and we are the joined player: our enemies keep their own AI (only
    // deaths / health shared, a hidden pull toward the host enemy's spot), no hits from the host's game.
    bool EnemyAnimOn();   // M3.137: enemy_anim=1
    bool LocalEnemyAi();
    // M3.125: we are the joined player and the host plays No Return (enemy pairing by position).
    bool NoReturnCoop();

    // World sync helpers: every pickup item of the loaded levels (spawners of the same process
    // type as "item-pickup-*" / "coll-*" / "collectible-*"), and how many levels are loaded.
    void PickupSpawnerSids(std::vector<StringId64>& out);
    uint32_t LoadedLevelCount();

    // Damage routing: the puppet of `ownerSlot` was hit here (called from the damage hook, may
    // run off the game thread) -> NEVT_COOP_HURT to that player; OnHurt applies a received hit
    // to the local player.
    void OnPuppetDamaged(int ownerSlot, float amount);
    void OnHurt(uint8_t senderSlot, const uint8_t* data, uint8_t size);

    // Guest "never dies": the local player's health component while joined as a guest (0
    // otherwise; read by the damage hook on any thread), and the hook's "that hit would have
    // killed us" flag -> respawn beside the host on the next frame.
    uintptr_t GuestHealthComponent();
    void NoteGuestDowned();
    void OnPartnerPose(uint8_t senderSlot, const uint8_t* data, size_t size);   // CoopPose packet
    void NoteLocalProjectileSpawn(uint64_t itemSid, uintptr_t process);   // spawn hook: our character spawned a projectile
    void NotePuppetShotBy(int slot, uint32_t enemyProcessId);   // bullet hook: an enemy's bullet hit this slot's puppet
    void TickGuestLife();              // main thread, from Tick
    void TickGodMode();                // main thread, from Tick
    void TickPartnerAnimDiag();        // main thread, from Tick: partner copy clip / replay problems to the log
    uintptr_t GodModeHealthComponent();  // the local player's health component while god mode is on, else 0

    // Partner puppet spawn gate: false while the level is not ready or a recent attempt
    // failed (retries every few seconds instead of every frame).
    bool CanSpawnPartner();
    void OnPartnerSpawnAttempt(bool ok);
    // Our copy of the partner vanished with the level (a reload / restart unloads it).
    void OnPartnerPuppetLostWithLevel();
    // Host, for a few seconds after its world went back to a checkpoint: true = drop this event
    // from the partner (it still comes from the old fight). `what` goes to the log.
    bool InRestartFence(const char* what);

    // Spawn the partner puppet with `look` at the given frame from an NPC spawner borrowed
    // from the loaded campaign level. 0 on failure (the log says why).
    StringId64 SpawnPartnerNpc(const Vector3& pos, const Quaternion& rot, const char* look);
}
