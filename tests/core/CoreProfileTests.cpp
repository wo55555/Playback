#include "playback/profiles/ActiveProfile.h"
#include "playback/profiles/TargetProfile.h"

#include <cstdlib>
#include <iostream>

static_assert(playback::profiles::kActiveProfile.mcCode >= 2610);
static_assert(!playback::profiles::kActiveProfile.hasSymbol("nonexistent.symbol"));
static_assert(!playback::profiles::kActiveProfile.hasSignature("nonexistent.signature"));
static_assert(!playback::profiles::kActiveProfile.hasField("nonexistent.field"));

#define PROFILE_CHECK(cond)                                                                                           \
    do {                                                                                                              \
        if (!(cond)) {                                                                                                \
            std::cerr << "[FAIL] " << __FILE__ << ":" << __LINE__ << " condition failed: " #cond << "\n";            \
            std::exit(EXIT_FAILURE);                                                                                  \
        }                                                                                                             \
    } while (false)

void runCoreProfileTests() {
    auto const& profile = playback::profiles::activeTargetProfile();
    PROFILE_CHECK(&profile == &playback::profiles::kActiveProfile);
    PROFILE_CHECK(!profile.targetId.empty());
    PROFILE_CHECK(profile.targetId == PLAYBACK_TARGET_ID);
    PROFILE_CHECK(profile.mcVersion == PLAYBACK_MC_VERSION);
    PROFILE_CHECK(profile.mcCode >= 2610);
    PROFILE_CHECK(!profile.osName.empty());
    PROFILE_CHECK(!profile.archName.empty());
    PROFILE_CHECK(!profile.fmodLibraryName.empty());
    PROFILE_CHECK(profile.findSymbol("nonexistent.symbol") == nullptr);
    PROFILE_CHECK(profile.findSignature("nonexistent.signature") == nullptr);
    PROFILE_CHECK(profile.findField("nonexistent.field") == nullptr);
}
