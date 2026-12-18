#include "playback/platform/windows/runtime/command/Command.h"

#include <optional>
#include <string>

#include "ll/api/command/CommandHandle.h"
#include "ll/api/command/CommandRegistrar.h"
#include "mc/server/commands/CommandOrigin.h"
#include "mc/server/commands/CommandOutput.h"
#include "playback/core/i18n/I18n.h"

namespace playback::platform::windows {
std::optional<std::string> modVersion();
}

namespace playback::runtime::command {

void registerPlaybackCommand() {
    using namespace playback::i18n::literals;

    auto& command = ll::command::CommandRegistrar::getClientInstance().getOrCreateCommand(
        "playback",
        "playback.command.playback.description"_tr()
    );

    command.overload().text("version").execute([](CommandOrigin const&, CommandOutput& output) {
        auto const version = platform::windows::modVersion();
        if (!version.has_value()) {
            output.error("playback.command.playback.versionUnavailable"_tr());
            return;
        }
        output.success("v{}", *version);
    });
}

} // namespace playback::runtime::command
