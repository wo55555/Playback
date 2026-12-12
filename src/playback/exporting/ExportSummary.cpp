#include "playback/exporting/ExportSummary.h"

#include "playback/exporting/EncoderCatalog.h"

#include <cstdio>

namespace playback::exporting {

namespace {

[[nodiscard]] char const* hardwareTag(ExportEncoderBackend backend) {
    switch (backend) {
    case ExportEncoderBackend::Nvenc:
        return "NVENC";
    case ExportEncoderBackend::Amf:
        return "AMF";
    case ExportEncoderBackend::Qsv:
        return "QSV";
    case ExportEncoderBackend::MediaFoundation:
        return "Media Foundation";
    case ExportEncoderBackend::MediaCodec:
        return "MediaCodec";
    default:
        return "";
    }
}

[[nodiscard]] std::string frameRateLabel(FrameRate rate) {
    if (rate.denominator <= 0 || rate.numerator <= 0) return "?";
    if (rate.numerator % rate.denominator == 0) return std::to_string(rate.numerator / rate.denominator);
    char buffer[32]{};
    std::snprintf(buffer, sizeof(buffer), "%.2f", static_cast<double>(rate.numerator) / rate.denominator);
    std::string text = buffer;
    while (text.back() == '0') text.pop_back();
    if (text.back() == '.') text.pop_back();
    return text;
}

} // namespace

std::string resolutionLabel(uint32_t width, uint32_t height) {
    if (width == 0 && height == 0) return "native";
    switch (height) {
    case 2160:
        return "4K";
    case 1440:
        return "1440p";
    case 1080:
        return "1080p";
    case 720:
        return "720p";
    default:
        return std::to_string(width) + "\u00d7" + std::to_string(height);
    }
}

char const* codecDisplayName(ExportVideoCodec codec) {
    switch (codec) {
    case ExportVideoCodec::H264:
        return "H.264";
    case ExportVideoCodec::H265:
        return "H.265";
    case ExportVideoCodec::Av1:
        return "AV1";
    case ExportVideoCodec::Vp9:
        return "VP9";
    case ExportVideoCodec::ProRes:
        return "ProRes";
    case ExportVideoCodec::Gif:
        return "GIF";
    case ExportVideoCodec::Png:
        return "PNG";
    default:
        return "?";
    }
}

char const* summarySoftwareLangKey() { return "summarySoftware"; }

std::string exportSummary(
    ExportSettings const& settings,
    std::string_view      resolvedEncoderName,
    std::string_view      softwareLabel,
    uint32_t              nativeWidth,
    uint32_t              nativeHeight
) {
    constexpr std::string_view Separator  = " \u00b7 ";
    bool const                 native     = settings.resolutionX == 0 && settings.resolutionY == 0;
    std::string                text       = native && nativeWidth != 0 && nativeHeight != 0
                                              ? resolutionLabel(nativeWidth, nativeHeight)
                                              : resolutionLabel(settings.resolutionX, settings.resolutionY);
    text                                 += ' ';
    text                                 += frameRateLabel(settings.frameRate);
    text                                 += " FPS";
    text                                 += Separator;
    text                                 += codecDisplayName(settings.videoCodec);
    if (resolvedEncoderName.empty()) return text;
    std::string_view const tag = hardwareTag(backendOfEncoder(resolvedEncoderName));
    if (!tag.empty()) {
        text += Separator;
        text += tag;
    } else if (!softwareLabel.empty()) {
        text += Separator;
        text += softwareLabel;
    }
    return text;
}

} // namespace playback::exporting
