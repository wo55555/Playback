#pragma once

#include <nlohmann/json.hpp>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

namespace playback::state {

struct UiRect {
    float x = 0.0f;
    float y = 0.0f;
    float w = 0.0f;
    float h = 0.0f;
};

struct UiWidgetNode {
    std::string path;
    std::string id;
    std::string label;
    std::string kind;
    bool        visible = true;
    bool        enabled = true;
    bool        modal   = false;
    std::string value;
    UiRect      rect{};
};

// Optional, default-OFF semantic widget tree registry for control/test inspection.
// Pure C++20 with zero ImGui or platform headers; disabled calls execute a single
// relaxed atomic load with zero allocation and zero locking.
class UiSemanticTree {
public:
    static constexpr std::size_t kMaxPendingNodes = 4096;

    struct Snapshot {
        std::uint64_t             frameIndex = 0;
        std::vector<UiWidgetNode> nodes;
    };

    UiSemanticTree() = default;

    UiSemanticTree(UiSemanticTree const&)            = delete;
    UiSemanticTree& operator=(UiSemanticTree const&) = delete;
    UiSemanticTree(UiSemanticTree&&)                 = delete;
    UiSemanticTree& operator=(UiSemanticTree&&)      = delete;

    [[nodiscard]] bool isEnabled() const noexcept { return mEnabled.load(std::memory_order_relaxed); }

    void setEnabled(bool enabled) noexcept {
        mGeneration.fetch_add(1, std::memory_order_acq_rel);
        mEnabled.store(enabled, std::memory_order_release);
        if (!enabled) {
            mCaptureRequested.store(false, std::memory_order_release);
            {
                std::lock_guard<std::mutex> lock(mBuildMutex);
                mPendingNodes.clear();
                mPendingFrame      = 0;
                mPendingGeneration = 0;
                mBuildingFrame     = false;
            }
            {
                std::lock_guard<std::mutex> lock(mSnapshotMutex);
                mSnapshot.reset();
            }
        }
    }

    void requestCaptureNextFrame() noexcept { mCaptureRequested.store(true, std::memory_order_release); }

    [[nodiscard]] bool takeCaptureRequested() noexcept {
        return mCaptureRequested.exchange(false, std::memory_order_acq_rel);
    }

    void beginFrame(std::uint64_t frameIndex) {
        if (!mEnabled.load(std::memory_order_relaxed)) return;
        std::lock_guard<std::mutex> lock(mBuildMutex);
        if (!mEnabled.load(std::memory_order_acquire)) return;
        mPendingGeneration = mGeneration.load(std::memory_order_acquire);
        mPendingFrame      = frameIndex;
        mPendingNodes.clear();
        mBuildingFrame = true;
    }

    void record(UiWidgetNode node) {
        if (!mEnabled.load(std::memory_order_relaxed)) return;
        std::lock_guard<std::mutex> lock(mBuildMutex);
        if (!mEnabled.load(std::memory_order_acquire) || !mBuildingFrame) return;
        if (mPendingNodes.size() >= kMaxPendingNodes) return;
        mPendingNodes.push_back(std::move(node));
    }

    void endFrame() {
        if (!mEnabled.load(std::memory_order_relaxed)) return;
        std::uint64_t             frameIndex = 0;
        std::uint64_t             pendingGen = 0;
        std::vector<UiWidgetNode> nodes;
        {
            std::lock_guard<std::mutex> lock(mBuildMutex);
            if (!mEnabled.load(std::memory_order_acquire) || !mBuildingFrame) return;
            frameIndex     = mPendingFrame;
            pendingGen     = mPendingGeneration;
            mBuildingFrame = false;
            nodes.swap(mPendingNodes);
        }

        auto next        = std::make_shared<Snapshot>();
        next->frameIndex = frameIndex;
        next->nodes      = std::move(nodes);

        std::lock_guard<std::mutex> lock(mSnapshotMutex);
        if (!mEnabled.load(std::memory_order_acquire) || mGeneration.load(std::memory_order_acquire) != pendingGen) {
            return;
        }
        mSnapshot = std::move(next);
    }

    [[nodiscard]] std::shared_ptr<Snapshot const> snapshot() const {
        std::lock_guard<std::mutex> lock(mSnapshotMutex);
        return mSnapshot;
    }

    [[nodiscard]] std::string toJson(std::size_t maxNodes = 512) const {
        using json = nlohmann::json;

        std::uint64_t const             gen     = mGeneration.load(std::memory_order_acquire);
        bool                            enabled = mEnabled.load(std::memory_order_acquire);
        std::shared_ptr<Snapshot const> snap;
        if (enabled) {
            snap = snapshot();
            if (mGeneration.load(std::memory_order_acquire) != gen || !mEnabled.load(std::memory_order_acquire)) {
                snap.reset();
                enabled = mEnabled.load(std::memory_order_acquire);
            }
        }

        std::uint64_t frameIndex = 0;
        std::size_t   totalCount = 0;
        std::size_t   emitCount  = 0;
        bool          truncated  = false;
        json          nodesJson  = json::array();

        if (enabled && snap) {
            frameIndex = snap->frameIndex;
            totalCount = snap->nodes.size();
            emitCount  = (std::min)(totalCount, maxNodes);
            truncated  = totalCount > maxNodes;
            for (std::size_t i = 0; i < emitCount; ++i) {
                auto const& node = snap->nodes[i];
                nodesJson.push_back(
                    json{
                        {"path", sanitizeText(node.path)},
                        {"id", sanitizeText(node.id)},
                        {"label", sanitizeText(node.label)},
                        {"kind", sanitizeText(node.kind)},
                        {"visible", node.visible},
                        {"enabled", node.enabled},
                        {"modal", node.modal},
                        {"value", sanitizeText(node.value)},
                        {"rect",
                         json{
                             {"x", finiteOrZero(node.rect.x)},
                             {"y", finiteOrZero(node.rect.y)},
                             {"w", finiteOrZero(node.rect.w)},
                             {"h", finiteOrZero(node.rect.h)},
                         }},
                    }
                );
            }
        }

        json payload{
            {"enabled", enabled},
            {"frame", frameIndex},
            {"count", emitCount},
            {"truncated", truncated},
            {"nodes", std::move(nodesJson)},
        };
        return payload.dump(-1, ' ', false, json::error_handler_t::replace);
    }

private:
    [[nodiscard]] static float finiteOrZero(float value) noexcept { return std::isfinite(value) ? value : 0.0f; }

    [[nodiscard]] static std::string sanitizeText(std::string_view input) {
        std::string out;
        out.reserve(input.size());
        for (char const ch : input) {
            auto const byte = static_cast<unsigned char>(ch);
            if (byte < 0x20u || byte == 0x7Fu) {
                out.push_back(' ');
            } else {
                out.push_back(ch);
            }
        }
        return out;
    }

    std::atomic<bool>          mEnabled{false};
    std::atomic<bool>          mCaptureRequested{false};
    std::atomic<std::uint64_t> mGeneration{0};

    // Strict leaf mutexes (never acquired while holding the other).
    std::mutex                mBuildMutex;
    std::uint64_t             mPendingFrame      = 0;
    std::uint64_t             mPendingGeneration = 0;
    bool                      mBuildingFrame     = false;
    std::vector<UiWidgetNode> mPendingNodes;

    mutable std::mutex                mSnapshotMutex;
    std::shared_ptr<Snapshot const>   mSnapshot;
};

} // namespace playback::state
