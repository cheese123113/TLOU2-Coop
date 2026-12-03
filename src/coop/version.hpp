#pragma once

// The mod's own version. Bump it for every release: the GitHub tag is m<major>.<minor>-test and
// the release zip is TLOU2-Coop-M<major>.<minor>-test.zip (package.ps1 checks they match).
// The in-game updater compares the latest GitHub release's tag with this.
namespace coop::version {
    inline constexpr int kMajor = 3;
    inline constexpr int kMinor = 103;
    inline constexpr const char* kName = "M3.103";
}
