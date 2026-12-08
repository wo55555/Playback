#include "playback/audio/ExternalAudioCache.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <cstdint>

namespace playback::audio::external {

uint8_t DecodedAudioAsset::samplePeakRange(double startSec, double endSec) const noexcept {
    if (peakEnvelope.empty() || !std::isfinite(startSec) || !std::isfinite(endSec)) return 0;
    if (endSec < startSec) return 0;

    double const maxSec = static_cast<double>(peakEnvelope.size()) / static_cast<double>(PeaksPerSecond);
    double const s      = std::clamp(startSec, 0.0, maxSec);
    double const e      = std::clamp(endSec, s, maxSec);

    size_t const maxIdx = peakEnvelope.size() - 1;
    size_t const first  = std::min(static_cast<size_t>(std::floor(s * static_cast<double>(PeaksPerSecond))), maxIdx);
    size_t       lastEx = static_cast<size_t>(std::ceil(e * static_cast<double>(PeaksPerSecond)));
    if (lastEx <= first) lastEx = first + 1;
    lastEx = std::min(lastEx, peakEnvelope.size());

    uint8_t peak = 0;
    for (size_t i = first; i < lastEx; ++i) {
        peak = std::max(peak, peakEnvelope[i]);
    }
    return peak;
}

} // namespace playback::audio::external
