#include "playback/exporting/ExportNormalize.h"

#include <algorithm>
#include <string>

namespace playback::exporting {

std::vector<NormalizeChange>
normalizeSettings(ExportSettings& settings, EncoderCapabilities const* caps, CodecChoice const* choice) {
    std::vector<NormalizeChange> changes;
    settings.format = exportFormatForContainer(settings.container);

    if (choice && choice->video && settings.videoCodec != *choice->video
        && containerSupportsCodec(settings.container, *choice->video)) {
        settings.videoCodec = *choice->video;
        changes.push_back(NormalizeChange::VideoCodec);
    } else if (!containerSupportsCodec(settings.container, settings.videoCodec)) {
        settings.videoCodec = defaultCodecForContainer(settings.container);
        changes.push_back(NormalizeChange::VideoCodec);
    }

    // A hardware backend that has no encoder for this codec at all (ProRes on NVENC) falls back to Auto.
    auto const backendFits = [&](ExportEncoderBackend backend) {
        if (backend == ExportEncoderBackend::Auto || backend == ExportEncoderBackend::Software) return true;
        std::string_view const name = encoderNameFor(settings.videoCodec, backend);
        return !name.empty() && (!caps || caps->has(name));
    };
    if (choice && choice->encoder && settings.encoder != *choice->encoder && backendFits(*choice->encoder)) {
        settings.encoder = *choice->encoder;
        changes.push_back(NormalizeChange::Backend);
    } else if (settings.encoder != ExportEncoderBackend::Auto && settings.encoder != ExportEncoderBackend::Software
               && std::string_view(encoderNameFor(settings.videoCodec, settings.encoder)).empty()) {
        settings.encoder = ExportEncoderBackend::Auto;
        changes.push_back(NormalizeChange::Backend);
    }

    auto const audioCodecs = audioCodecsForContainer(settings.container);
    if (!audioCodecs.empty()) {
        AudioCodec next = settings.audioCodec;
        if (choice && supportsAudio(settings.container, choice->audio.value_or(audioCodecs.front()))) {
            next = choice->audio.value_or(audioCodecs.front());
        } else if (!supportsAudio(settings.container, next)) {
            next = audioCodecs.front();
        }
        if (next != settings.audioCodec) {
            settings.audioCodec = next;
            changes.push_back(NormalizeChange::AudioCodec);
        }
    }

    if (settings.transparentBackground && !supportsAlpha(settings.container, settings.videoCodec)) {
        settings.transparentBackground = false;
        changes.push_back(NormalizeChange::TransparentBackground);
    }

    std::string encoder;
    if (caps) {
        encoder = resolveEncoder(settings.videoCodec, settings.encoder, *caps, settings.transparentBackground);
    }
    if (encoder.empty()) {
        auto const backend =
            settings.encoder == ExportEncoderBackend::Auto ? ExportEncoderBackend::Software : settings.encoder;
        encoder = encoderNameFor(settings.videoCodec, backend);
    }
    auto const qualities = supportedQualities(settings.videoCodec, encoder);
    if (!qualities.empty() && std::find(qualities.begin(), qualities.end(), settings.quality) == qualities.end()) {
        auto const below = std::find_if(qualities.rbegin(), qualities.rend(), [&](ExportQuality q) {
            return static_cast<uint8_t>(q) < static_cast<uint8_t>(settings.quality);
        });
        settings.quality = below != qualities.rend() ? *below : qualities.front();
        changes.push_back(NormalizeChange::Quality);
    }
    return changes;
}

char const* normalizeChangeLangKey(NormalizeChange change) {
    switch (change) {
    case NormalizeChange::VideoCodec:
        return "normalizeVideoCodec";
    case NormalizeChange::Backend:
        return "normalizeBackend";
    case NormalizeChange::AudioCodec:
        return "normalizeAudioCodec";
    case NormalizeChange::Quality:
        return "normalizeQuality";
    case NormalizeChange::TransparentBackground:
    default:
        return "normalizeTransparent";
    }
}

} // namespace playback::exporting
