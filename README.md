# TLOU2 Campaign Co-op (work in progress)

A two-player campaign co-op mod for **The Last of Us Part II Remastered** (PC), built on the client
source of [Twelve Weeks](https://github.com/kelliex3/Twelve-Weeks) by Kellie and contributors
(GPL-3.0). The networking, remote-player puppets and animation replication are theirs; this fork
strips the multiplayer mode out and points that machinery at the single-player campaign.

Unofficial fan project, not affiliated with Sony Interactive Entertainment or Naughty Dog. You need
your own copy of the game on Steam.

**Test builds only.** Expect bugs. Back up your saves before playing.

## Download and install

1. Download the zip from the newest entry on the [Releases](../../releases/latest) page. Both
   players need the same build.
2. Close the game. Open the game folder: Steam > Library > right-click The Last of Us Part II >
   Manage > Browse local files.
3. If a `winmm.dll` is already there (for example from Twelve Weeks), rename it to `winmm.dll.bak`.
4. Copy `winmm.dll` and `tlou2-coop.ini` from the zip into that folder.
5. Start the game from Steam (not from the Twelve Weeks launcher, which puts its own `winmm.dll` back).

**Updates (M3.29 and later):** when the game starts, the mod asks GitHub whether a newer build
exists. If there is one, a notice says so; **Install** in the CO-OP menu (or F4) downloads it and a
few seconds later the game restarts through Steam with the new version (unsaved progress is lost,
like quitting). Nothing is downloaded unless you ask for it, and `update_check=0` in
`tlou2-coop.ini` turns the check off.

**Logs:** while connected, each game sends its `tlou2-coop.log` to the other player, whose game
saves it as `tlou2-coop-partner.log` in the game folder, so one PC has both logs of a test.
`share_log=0` in `tlou2-coop.ini` stops sending yours.

To uninstall, delete `winmm.dll` and `tlou2-coop.ini` (and `winmm.dll.old` if there is one; rename
`winmm.dll.bak` back if you had one).

## How to play

- Both players are **Steam friends**.
- Press **Insert** for the CO-OP menu. A reminder pops up in the bottom-right corner every time
  the game starts.
- **Host:** load into the campaign, open the menu and click **Host a game** (or press **F7**).
- **Friend:** open the menu, click **Join a friend** and pick the host from the list of Steam
  friends who are hosting (or press **F8** to join the first one found). This works from the main
  menu too: the game loads the host's chapter and puts you next to the host.
- **Leave** in the menu (or **F6**) ends the session.
- **Go to (friend)** in the menu puts you right behind your friend, if you are in the same part of
  the story (since M3.116). The menu now also lines up on ultrawide screens (since M3.116).

### The CO-OP menu (Insert)

- Works with the mouse. Insert or Esc closes it. While it is open the game doesn't react to your
  mouse or keys.
- **Session:** connection status, your friend's name and ping, Host / Join / Leave, the list of
  friends who are hosting, and **Install** when a newer build is out.
- **Settings:** friendly fire, name tag, log sharing, update check, god mode (testing) and the
  enemies mode. Changes are saved to `tlou2-coop.ini` straight away.
- **About:** version, credits and keys.
- In game, on your own, opening the menu **pauses the game** (the game's own pause, so scripted
  events and sound stop too) and closing it resumes. During a co-op session the game keeps running,
  because your friend's game doesn't stop.
- Short notices (joining, hosting, an update being available) appear as a small toast at the top
  of the screen.

No port forwarding, IP addresses or extra programs: it uses Steam's own peer-to-peer networking
(direct connection or a Valve relay) through the game's own Steam library. For LAN play without
Steam, set `join_ip` in `tlou2-coop.ini` to the host's IP; F8 then joins that IP on UDP 7777.

Everything the mod does is logged to `tlou2-coop.log` next to `tlou-ii.exe`. Send that file
along with any bug report.

### tlou2-coop.ini

```ini
name=Player     ; shown to your partner; Player = your Steam name
look=auto       ; how your partner sees you; auto = your current campaign character
join_ip=        ; empty = F8 joins a Steam friend; an IP = LAN join on UDP 7777
spawner=        ; optional: NPC spawner names to borrow for the partner character
overlay=1       ; no longer used (the status line was removed in M3.85; see the CO-OP menu)
nametags=1      ; your partner's name above their character
friendlyfire=0  ; 1 = your bullets hurt your partner (the host's setting counts for both)
update_check=1  ; check GitHub for a newer build at startup (F4 installs it); 0 = never check
share_log=1     ; send your tlou2-coop.log to your partner while connected; 0 = never
enemies=local   ; how enemies act for the player who joins (see below); host = unfinished
enemy_anim=1    ; show the host's own enemy animations to the joined player (see below); 0 = never
cutscene_pull=1 ; move to where your friend started a cutscene, so it plays for you too; 0 = never
```

**`enemies`** only matters for the player who joins. The host's own enemies always run normally.

- `local` (default, recommended): the enemies on your screen run their own AI. They move, take
  cover, aim, hold their guns and shoot like in single player. Deaths and health are shared: an
  enemy killed on either screen dies on both. The catch is that the two screens don't match
  exactly, but each enemy is kept close to its spot on the host's screen: it is slid back
  whenever it is more than 0.3 m off (gently while you watch it), and one more than 1.5 m
  away is moved back to the host's spot while it is off your screen.
  Since M3.137 (testing) an enemy that is busy with the host shows the host's own animation at the
  host's exact spot. As soon as it turns to you, comes close or you hit it, it runs on its own AI
  again. Both games' enemies also go for the same player. One that is more than 2 m off on your
  screen, and not close to you, shows the host's animation until it is back in place. Turn this off
  with `enemy_anim=0` (joined player's file).
- `host` (**unfinished, not recommended**): the enemies on your screen copy the host's enemies,
  so they stand in the same spots on both screens. They jitter, aim at the wrong place, hold no
  guns, and hits from the host's game can stunlock you.

A missing `enemies` line counts as `local`.

## What works

- **See each other:** your partner is a character in your world that copies their movement,
  animation, held weapon and gunshots (muzzle flash, sound, arrows), with a name tag. This
  includes Seattle's open-world area.
- **Shared enemies:** both players fight the same enemies. Damage and kills from either player
  apply to both. By default each game runs the enemies' AI itself (`enemies=local`, see above).
  The other mode, where the joined player's enemies copy the host's, is still there but unfinished.
  An enemy your partner hits with melee plays the same reaction on your screen: its animation
  is copied from your partner's game for 2 seconds after each hit, whatever the weapon or move.
- **Finishers and grabs:** stealth kills, executions and finishers play on both screens. The enemy
  is placed next to the attacking player's character on the other screen, so the two halves of
  the animation line up. When an enemy grabs or chokes a player, the other player sees that enemy
  holding the grabbed player's character (since M3.79). Until M3.137 these poses were thrown away
  when the enemy or the partner had another body on the other PC, which is common in No Return; now
  they are matched bone by bone (testing).
- **Checkpoint restarts:** when the host restarts the encounter or reloads a checkpoint, the
  joined player's game does the same. Joining always reloads the host's checkpoint, so both
  worlds start from the same point.
- **Joining safely:** enemies can't see the player who joins until 3 seconds after they are
  placed next to the host, on both screens, so you get your bearings first.
- **Cutscenes (testing):** when either player starts a cutscene, the other player is moved to
  where it started, so their own game plays the same cutscene (since M3.99, untested). For a
  cutscene that starts from an interaction, like opening a door, the other player's game uses
  the same door for them (since M3.111; fixed in M3.118, the door was not really used before). When a player goes on through a scripted door or
  button that plays no cutscene (the story moves to its next part), the other player is moved
  there and uses it too, if they are still in that part (since M3.112). The same goes for a door
  that plays a scripted scene of 4 s or more, like Hillcrest's store exit (since M3.115). When
  one player skips a cutscene, it is skipped for the other player too (since M3.117; M3.118 makes the
  skip actually end it). You can turn
  this off in the menu (Join friend's cutscenes). While a cutscene plays, your partner's
  character and name tag are hidden on your screen (since M3.98), also in short scripted scenes
  where the camera moves by itself, if they start outside combat (since M3.113). A cutscene that starts when
  you reach a new area before your partner (or while they are still loading) is paused at its
  start until it starts on their screen too, so you watch it together (since M3.105, at most
  45 s; Esc plays it on right away).
- **After cutscenes:** each game puts its player on the same spot after a cutscene. The other
  player's character has no collision until you have moved apart, so you don't get stuck inside
  each other.
- **Dogs:** enemy dogs and their handlers work on both screens, with no leash left hanging between them.
- **Music:** the joined player's game plays the host's music track, for example the combat music
  when a fight starts (testing).
- **Doors and pickups:** a door one player opens opens for both. An item one player picks up
  disappears for the other. If the host dies or reloads, items picked up since the checkpoint
  come back for both. A dumpster or cart one player pushes moves on the other's screen too (since
  M3.116; since M3.118 also the dumpsters after the first one, carried items are left out, and if
  you both push the same one, the host's push wins).
- **Doors the joined player can't follow through:** if the mod can't take the joined player through
  a door the host opened (like the store exit in Hillcrest), they are loaded to the host's
  checkpoint once the host is through (since M3.121, testing).
- **Thrown molotovs and bombs:** not thrown again on the other player's screen (a replayed molotov
  froze the game in M3.121); the damage they do still syncs. Bricks and bottles are still shown.
- **Melee targets:** an enemy that one player is punching, finishing or being held by fights that
  player in both games, and stops swinging at the other one. Your own hit on it frees it again
  (since M3.140, testing).
- **Shader building:** a joined player whose game is still building shaders on the main menu joins
  when it is done. If one player is already in the game while the other's builds shaders on the main
  menu or a loading screen, their game pauses with a progress message until those are done; Esc plays
  on without waiting (since M3.140, testing).
- **No Return (early, testing since M3.123):** when the host plays No Return, the joined player gets
  the host's run (same seed). Press join on the main menu and you are loaded into the host's hideout,
  with the host's character (since M3.136). A joined player already in the hideout with a run where
  nothing is done yet gets the host's run on the spot. A run with progress is never replaced by
  itself: F8 does it, and F8 on the main menu also brings you back after dying or quitting.
  The host picks the encounters: when
  they pick one on the board, the joined player waiting in the hideout is taken into the same one at
  the same moment, with the host's enemy faction, layout, modifiers and wave strength, even when the
  two boards differ (since M3.134, testing; if that fails, pick the same encounter on your board).
  The countdowns to the waves follow the host's, and when the host finishes the encounter the joined
  player's ends too. When you are both in the hideout or the same encounter you are put next to each
  other and the enemies sync. If a player dies, that player's run is over, as in the normal game; a
  joined player gets back in with F8 on the main menu (a new run, since M3.135, testing).
  The joined player's run saves normally (since M3.124); campaign saves stay off while joined.
  Enemies that have different names in the two games are paired across the whole wave, closest
  first, and the joined player's enemies are moved to the host's spots (since M3.131). A wave enemy
  that spawns in the joined player's game is put at the host's spot right away (since M3.132).
  In Hunted the joined player's next enemy comes when the host's does (since M3.137, testing).
  Each player sees the other in encounters (since M3.129) and in the hideout, where the mod loads
  one of the game's enemy spawner levels to draw the partner (since M3.130, testing). In No Return
  the partner wears your own run's look, the only one fully loaded (since M3.131).
- **Vehicle rides:** when one player rides a vehicle, like the truck at the end of Hillcrest, the
  other sees them sitting in their own copy of it, and the joined player's chase follows the
  host's, so both trucks are at the same point (since M3.120, testing).
- **Joining late:** a player who joins mid-chapter gets the host's enemies (killed ones removed,
  new ones added), opened doors and taken items.
- **Chapters:** when the host moves to a new part of the story, the joined player follows. A joined
  player who gets to the next chapter first waits there up to 25 seconds for the host, then is taken
  back to the host if the host doesn't come.
- **Deaths and checkpoints:** if the host dies or reloads a checkpoint, the joined player reloads
  with them. The joined player doesn't die from damage: a killing hit puts them back next to the
  host instead, so both games stay in step.
- **Difficulty:** the joined player plays on the host's difficulty; their own setting comes back
  when they leave.
- **Saves:** while joined to someone else's game, your game doesn't save, so your own progress is safe.

## Known issues

- Both players can grab the same item if they take it at the same moment.
- With `enemies=local`, detection starts in each player's own game (testing): the enemies on
  your screen can't see your partner until enemies in your partner's own game have spotted
  them, and lose them again a few seconds after those stop fighting them. Spotting someone's
  copy never alerts that player's game. Each player only takes hits from the enemies on their
  own screen.
- Enemy voice lines (callouts, barks) are not copied to the other screen.
- Infected and dog special moves are not copied yet.
- Thrown items (bottles, bricks, molotovs, bombs) are shown since M3.40 (untested). A partner's
  molotov or bomb can hurt you even with friendly fire off.
- Turning friendly fire off (the default) only stops bullets. Your arrows, explosions and melee
  can still hurt your partner.
- Cutscenes play on each game separately and aren't kept in step yet.
- Boss fights have not been tested in co-op yet.
- Your partner's character can flicker for a few seconds after it appears, then it settles.
- Two players only.

## Roadmap

| Milestone | What | State |
|---|---|---|
| M1 | See each other: same chapter, partner character with movement, animation, weapon, name tag | done |
| M2 | Shared combat: shared enemies (own AI per game, or copied from the host), shared damage and kills, finishers and grabs, death / reload / restart sync, difficulty sync | done |
| M3 | **Ellie's part of the campaign** playable in co-op from start to end: doors, pickups, chapter changes, cutscenes and story moments shared, nothing that blocks the story | in progress |
| M4 | **Abby's part of the campaign** playable in co-op from start to end, the same way | planned |
| Polish | Downed / revive, thrown items, shared enemy alerts and voice lines, infected / dog specials, boss fights, "ghost" companions in co-op (hidden and out of fights during play, shown for cutscenes / story moments) | planned |
| Maybe | Theater versus mode: the Abby vs Ellie fight played by the two players against each other (host as Abby, partner as Ellie, the AI Ellie removed, player-vs-player damage on) | idea |

Test keys still in the builds (will be removed): **F10** spawns a test copy of yourself that copies your animation (what your partner sees)
(Shift+F10: save-block test), **Shift+F6** an animation mirror test (the 2nd nearest enemy copies the nearest one's animation), **F2** makes enemies ignore you (blind and deaf; F2 again undoes it). **F3** god mode: you take no damage (**Shift+F3** gives 3 trap mines, **Shift+F4** tries the enemy aim functions on the nearest enemy) (F3 again undoes it; `godmode=1` in tlou2-coop.ini starts with it on). `boot_task=<node>/<task>` in tlou2-coop.ini loads that story part straight from the main menu, with saving off, **F9** writes a spawner dump to the log (Shift+F9: chapter reload
test), **F11** switches the partner copy to the old (pre-M3.39) animation playback, for comparing (testing).

## Building

Needs CMake 3.25+, Ninja, LLVM (clang-cl, lld-link, llvm-ml64) and an installed MSVC + Windows SDK.

```powershell
cmake --preset ninja-release
cmake --build --preset ninja-release
.\install.ps1 -Config TO1Release
```

`local-config.cmake` (gitignored, see `local-config.cmake.example`) must set `TO1_GAME_INSTALLS`;
the post-build copy goes there. `install.ps1` moves an existing `winmm.dll` (for example Twelve
Weeks') into `tlou2-coop-backup\` first; `uninstall.ps1` puts it back. Unlike Twelve Weeks, no
`psarc/`, `widgets/`, `gui2.exe` or `ndarc.exe` is needed: the co-op build embeds no game data.

## What changed from the Twelve Weeks client

- No embedded archive, mod-menu level, matchmaking server, relay, tamper reports or hardware id.
  Since M3.7 that code is out of the build entirely: the anti-debugging checks, hardware-id
  collection, tamper reporting, relay ping, server connection/config fetch, account token and
  the multiplayer menu (with its "open the website" shell command) are deleted, and the few
  interfaces the remaining code still calls are inert stubs. A failed startup check now exits
  cleanly instead of hanging the game unless a debugger is attached. (Windows Defender's
  machine-learning scan flagged earlier builds as `Trojan:Script/Wacatac.H!ml`, a false
  positive caused by these patterns.)
- Saves, profile and player stats load normally (Twelve Weeks swaps them for its MP mode).
- Steam peer-to-peer transport (`src/net/online/net-steam.cpp`) through the game's own
  `steam_api64.dll`, with a friends-only "who is hosting" lookup.
- `src/coop/`: host/join, config, status overlay and name tags (`coop.cpp`), borrowing an NPC
  spawner from the loaded campaign level for the partner character, "join where the host is"
  chapter / checkpoint / death sync, guest save block, difficulty sync; shared enemies
  (`enemysync.cpp`); doors and pickups (`worldsync.cpp`).
- `NetTick` runs only the session plus `net::replication::CoopTick` (puppet replication, no PvP rules).
- `net::hooks::InstallCoopHooks`: puppet guards, damage routing, gunshot / projectile hooks and
  the door hook.

## License

GPL-3.0, same as Twelve Weeks. See [LICENSE](LICENSE).
