#pragma once

// In-game updater. Nothing is downloaded without the player asking:
//  1. StartCheck (once, at startup): a background thread asks GitHub for the latest release of
//     cheese123113/TLOU2-Coop and compares its tag with coop::version.
//  2. If it is newer, the status line offers it; F4 calls StartDownload.
//  3. StartDownload fetches that release's winmm.dll asset (HTTPS), checks it is a co-op build,
//     and swaps it in: the running winmm.dll is renamed to winmm.dll.old (Windows allows renaming
//     a loaded DLL) and the new one takes its place. It takes effect on the next game start;
//     CleanupOld removes winmm.dll.old then.
//  4. RestartGame (3 s after the swap, from the main thread): starts a small waiter that relaunches
//     the game through Steam once this process has exited, then ends this process.
namespace coop::update {

    enum class State { Idle, Checking, UpToDate, Available, Downloading, Done, Failed };

    void        CleanupOld();      // startup: delete a winmm.dll.old left by the last update
    void        StartCheck();      // startup, background thread
    void        StartDownload();   // F4, background thread (only when State::Available)
    State       GetState();
    const char* LatestName();      // e.g. "M3.30" once the check has run
    const char* LastError();       // short reason when State::Failed
    bool        RestartGame();     // main thread: relaunch through Steam and quit (false = could not start the waiter)
}
