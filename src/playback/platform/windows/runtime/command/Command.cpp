#include "playback/platform/windows/mc/Context.h"
#include "playback/platform/windows/runtime/command/Command.h"

#include <optional>
#include <string>
#include <string_view>
#include <unordered_set>
#include <utility>
#include <vector>

#include "ll/api/command/CommandHandle.h"
#include "ll/api/command/CommandRegistrar.h"
#include "mc/server/commands/CommandOrigin.h"
#include "mc/server/commands/CommandOutput.h"
#include "mc/server/commands/CommandRawText.h"
#include "playback/core/i18n/I18n.h"
#include "playback/core/model/SceneVisibility.h"
#include "playback/core/replay/ReplayCommandDispatcher.h"
#include "playback/state/EditorAction.h"
#include "playback/state/EditorContext.h"
#include "playback/state/EditorState.h"

namespace playback::platform::windows {
std::optional<std::string> modVersion();
}

namespace playback::runtime::command {

// Command parameters are reflected by name, which needs a type with linkage.
struct ReplayTargetParam {
    CommandRawText targets;
};

namespace {

[[nodiscard]] std::vector<core::replay::ReplayCommandTarget> buildReplayCommandTargets(state::EditorState const& state) {
    core::model::SceneVisibility const* visibility = state.project ? &state.project->visibility : nullptr;
    std::vector<core::replay::ReplayCommandTarget> targets;
    targets.reserve(
        state.replayPlayers.size() + state.replayEntities.size() + (visibility ? visibility->hiddenEntities.size() : 0)
    );
    std::unordered_set<std::string> seen;

    for (auto const& player : state.replayPlayers) {
        std::string key = player.recorder ? std::string{} : player.uuid;
        if (!seen.insert(key).second) continue;
        bool const hidden = visibility && visibility->isHidden(key);
        std::string name = !player.name.empty() ? player.name : (player.recorder ? "Recorder" : player.uuid);
        targets.push_back({std::move(key), std::move(name), "player", true, hidden});
    }

    for (auto const& entity : state.replayEntities) {
        if (!seen.insert(entity.choice).second) continue;
        bool const hidden = visibility && visibility->isHidden(entity.choice);
        targets.push_back({entity.choice, entity.label, entity.label, false, hidden});
    }

    if (visibility) {
        for (auto const& hiddenKey : visibility->hiddenEntities) {
            if (!seen.insert(hiddenKey).second) continue;
            bool const  isRecorder = hiddenKey.empty();
            std::string name       = isRecorder ? "Recorder" : hiddenKey;
            targets.push_back({hiddenKey, std::move(name), isRecorder ? "player" : "", isRecorder, true});
        }
    }

    return targets;
}

void executeReplayVisibilityCommand(std::string_view verb, std::string_view targetsText, CommandOutput& output) {
    auto& ctx = game::activeContext();
    if (!ctx.onOwner() || !ctx.editorContext) {
        output.error("This command is only available during replay.");
        return;
    }

    auto const state = ctx.editorContext->snapshot();
    if (!state.replayVisible) {
        output.error("This command is only available during replay.");
        return;
    }

    std::string rawCommand;
    rawCommand.reserve(verb.size() + 1 + targetsText.size());
    rawCommand.append(verb);
    rawCommand.push_back(' ');
    rawCommand.append(targetsText);

    auto const result = core::replay::dispatchReplayCommand(rawCommand, buildReplayCommandTargets(state));
    if (!result.handled) {
        std::string const message = result.message.empty() ? "Unsupported replay command." : result.message;
        output.error("{}", message);
        return;
    }
    if (!result.ok) {
        output.error("{}", result.message);
        return;
    }

    if (result.showAll) {
        ctx.editorContext->submit({state::EditorActionType::ShowAllEntities});
    } else {
        state::EditorAction action{state::EditorActionType::SetEntityHidden};
        action.entityKeys = result.targetKeys;
        action.value      = result.setHidden;
        ctx.editorContext->submit(std::move(action));
    }

    output.success("{}", result.message);
}

} // namespace

void registerPlaybackCommand() {
    using namespace playback::i18n::literals;

    auto& registrar = ll::command::CommandRegistrar::getClientInstance();
    auto& command   = registrar.getOrCreateCommand(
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

    command.overload<ReplayTargetParam>().text("hide").required("targets").execute(
        [](CommandOrigin const&, CommandOutput& output, ReplayTargetParam const& param) {
            executeReplayVisibilityCommand("hide", param.targets.mText, output);
        }
    );

    command.overload<ReplayTargetParam>().text("show").required("targets").execute(
        [](CommandOrigin const&, CommandOutput& output, ReplayTargetParam const& param) {
            executeReplayVisibilityCommand("show", param.targets.mText, output);
        }
    );

    auto& hideCommand = registrar.getOrCreateCommand("hide", "Hide replay entities");
    hideCommand.overload<ReplayTargetParam>().required("targets").execute(
        [](CommandOrigin const&, CommandOutput& output, ReplayTargetParam const& param) {
            executeReplayVisibilityCommand("hide", param.targets.mText, output);
        }
    );

    auto& showCommand = registrar.getOrCreateCommand("show", "Show replay entities");
    showCommand.overload<ReplayTargetParam>().required("targets").execute(
        [](CommandOrigin const&, CommandOutput& output, ReplayTargetParam const& param) {
            executeReplayVisibilityCommand("show", param.targets.mText, output);
        }
    );
}

} // namespace playback::runtime::command
