#pragma once

#include "playback/game/System.h"

namespace playback {
enum class FeatureStatus : std::uint8_t { Enabled, Skipped, Failed };

struct FeatureReport {
    std::string id;
    FeatureStatus status;
    std::string reason;
    std::string detail;
    bool operator==(FeatureReport const&) const = default;
};

class FeatureHost {
public:
    [[nodiscard]] static std::vector<FeatureReport> evaluate(game::CapabilitySnapshot const& caps);
    [[nodiscard]] static std::string formatLine(FeatureReport const& report);
    std::vector<FeatureReport> reconcile(game::Context& ctx, game::CapabilitySnapshot const& caps);
    [[nodiscard]] std::vector<FeatureReport> const& reports() const noexcept { return mReports; }
    [[nodiscard]] std::optional<FeatureReport> find(std::string_view id) const;
    [[nodiscard]] bool isEnabled(std::string_view id) const noexcept;
    void reset() noexcept { mReports.clear(); }

private:
    std::vector<FeatureReport> mReports;
};
} // namespace playback
