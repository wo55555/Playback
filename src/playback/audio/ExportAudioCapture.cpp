#include "ExportAudioCapture.h"

#include "playback/game/Client.h"

#include <atomic>
#include <utility>

namespace playback::audio::exportcap {
namespace {
std::atomic_uint pendingReceipts{};
}

// The game backend installs its own mixer hooks.
bool install() noexcept { return true; }
bool uninstall() noexcept { return !hasRetainedState(); }
bool hasRetainedState() noexcept { return pendingReceipts.load() != 0; }

bool isAvailable(game::Context& context) { return game::client::capabilities(context).fmodCapture.available; }

game::Result<game::Ticket> startCapture(
    game::Context& context,
    std::function<void(game::AudioChunk)> onChunk,
    std::function<void(game::AudioReceipt)> completion
) {
    // The owner thread delivers the receipt during drain, after the mixer has detached.
    auto result = game::audio::startCapture(
        context,
        std::move(onChunk),
        [done = std::move(completion)](game::AudioReceipt receipt) {
            --pendingReceipts;
            done(std::move(receipt));
        }
    );
    if (game::isOk(result)) ++pendingReceipts;
    return result;
}

} // namespace playback::audio::exportcap
