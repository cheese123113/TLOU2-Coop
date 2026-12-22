#pragma once

#include "net-common.hpp"

namespace net::hooks {

	void InstallMultiplayerHooks();
	void AllowReplayDamage(bool on);
	void InstallMeleeProbe();
	// The victim (process) of the newest melee attack the local player landed, then 0 (consumed).
	uintptr_t TakeLocalMeleeVictim();
	uint64_t  LastLocalExecutionMs();   // GetTickCount64 of our last execution / finisher hit (0 = none)
	// The weapon / melee class / move of the last real melee attack the local player landed (0s: none yet).
	void LastLocalMelee(uint64_t& weapon, uint32_t& meleeClass, uint64_t& move);       // co-op: log the first real melee attacks the local player lands (layout discovery)  // co-op: let our own replayed hit through the puppet-attacker zeroing
	void SetGuardedReplayEnemy(uintptr_t npc);  // co-op: the enemy replaying the partner's melee / finisher stream gets the body guards (0 = none)
	void SetGuardedLedEnemy(int k, uintptr_t npc);   // M3.137 co-op: an enemy shown with the host's animation at the host's place (channel 0..7, 0 = none); set every frame, runs out by itself after 0.3 s
	void SetGuardedTestPuppet(uintptr_t npc);   // co-op test: the F10 copy gets the partner-copy body guards (0 = none)
	void InstallCoopHooks();
	void InstallHealthHook();
	void InstallThrowHook();        // the projectile-throw hook only (startup; part of InstallCoopHooks)       // the health damage hook only (god mode in solo play; part of InstallCoopHooks)        // co-op: puppet guards only (removed by RemoveMultiplayerHooks)
	void RemoveMultiplayerHooks();

	void ReportWithheldMeleeKill(int netSlot, uint64_t weapon, float damage);
	void ForceLocalDeath(const char* why);
	void SetDeathBlowVictim(uintptr_t victim);

	struct PuppetTeleportScope {
		PuppetTeleportScope();
		~PuppetTeleportScope();
	};
	void EnsureStealthDenyHook();
}