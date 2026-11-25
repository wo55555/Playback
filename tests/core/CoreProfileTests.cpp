#include "playback/profiles/TargetProfile.h"

#include <cstdlib>
#include <iostream>

#define PROFILE_CHECK(cond)                                                                                           \
    do {                                                                                                              \
        if (!(cond)) {                                                                                                \
            std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " condition failed: " #cond << "\n";            \
            std::exit(EXIT_FAILURE);                                                                                  \
        }                                                                                                             \
    } while (false)

void runCoreProfileTests() {
    auto const& profile = playback::profiles::activeTargetProfile();
    PROFILE_CHECK(!profile.targetId.empty());
    PROFILE_CHECK(profile.targetId == PLAYBACK_TARGET_ID);
    PROFILE_CHECK(profile.mcVersion == PLAYBACK_MC_VERSION);
    PROFILE_CHECK(profile.mcCode == PLAYBACK_MC_CODE);
    PROFILE_CHECK(!profile.osName.empty());
    PROFILE_CHECK(!profile.archName.empty());
    PROFILE_CHECK(!profile.fmodLibraryName.empty());
    PROFILE_CHECK(profile.findSymbol("nonexistent.symbol") == nullptr);
    PROFILE_CHECK(profile.findField("nonexistent.field") == nullptr);
}
