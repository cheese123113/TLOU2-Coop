#pragma once

#include <cstdint>

// Music and enemy voice lines for the joined player.
//  - Music: the joined player's own music director never sees combat (their enemies are copies
//    with the AI off), so they only heard ambience. The host sends its current music playlist
//    (get-current-music-playlist) and the joined player's game plays it (play-music-stinger).
//  - Voice lines: every NPC line goes through the "request-vox" handler of its voice controller
//    (tlou-ii.exe+334DA0, read out of the exe: param 0 of the event = the line). The host hooks it,
//    maps the controller to the enemy and sends (enemy, line); the joined player's copy says it.
namespace coop::audio {

    void InstallVoxHook();                                 // once at startup (cheap when not hosting)
    void Tick();                                           // main thread, from Tick
    void OnMusic(uint8_t senderSlot, const uint8_t* data, uint8_t size);   // joined player
    void OnVox(uint8_t senderSlot, const uint8_t* data, uint8_t size);     // joined player
    void Reset();                                          // session ended
}
