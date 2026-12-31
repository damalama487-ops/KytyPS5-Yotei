#ifndef LAUNCHER_INCLUDE_FORK_INFO_H_
#define LAUNCHER_INCLUDE_FORK_INFO_H_

// The Yōtei fork's own version and addresses (sidebar footer, About, bug report, update check).
// Authorship chain: Kyty (InoriRus) -> KytyPS5 -> KytyPS5-Erlou (Erlou93) -> KytyPS5-Yotei (damaLama487), GPL-2.0.

constexpr char FORK_VERSION[] = "v0.5.0";
constexpr char FORK_AUTHOR[]  = "damaLama487";

// The fork's GitHub repository (no trailing slash): the About "Source code" button opens it and the bug report opens
// <address>/issues/new after saving the zip.
constexpr char FORK_REPOSITORY_URL[] = "https://github.com/damalama487-ops/KytyPS5-Yotei";

// The GitHub API address of the fork's latest release.
constexpr char FORK_RELEASES_FEED_URL[] = "https://api.github.com/repos/damalama487-ops/KytyPS5-Yotei/releases/latest";

// The game and game versions the fork is tested and tuned on (Play checks: "Game version ... · tested"; any other
// version or game gets a yellow "untested" note, PLAY stays on).
constexpr char        TESTED_TITLE_ID[]       = "PPSA26344";
constexpr char        TESTED_GAME_NAME[]      = "Ghost of Yōtei";
constexpr const char* TESTED_GAME_VERSIONS[] = {"02.002.000"};

#endif // LAUNCHER_INCLUDE_FORK_INFO_H_
