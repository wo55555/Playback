#include "playback/platform/windows/runtime/command/Command.h"

#include "playback/configuration/Config.h"
#include "playback/platform/windows/recording/WindowsRecordingHost.h"
#include "playback/ports/IPreferencesStore.h"
#include "playback/ports/PlatformHost.h"
#include "playback/screen/RecordControlsHooks.h"

#include "ll/api/command/CommandHandle.h"
#include "ll/api/command/CommandRegistrar.h"
#include "playback/core/i18n/I18n.h"

#include "mc/server/commands/CommandOrigin.h"
#include "mc/server/commands/CommandOutput.h"

namespace playback::runtime::command {

// Command parameters are reflected by name, which needs a type with linkage.
struct RecordRateParam {
    int rate;
};

void registerRecordCommand(configuration::CommandConfigStruct&) {
    using namespace playback::i18n::literals;

    auto const config = ports::platformHost().configSnapshot().command.record;
    if (!config.enabled) {
        return;
    }

    auto& recordCommand = ll::command::CommandRegistrar::getClientInstance().getOrCreateCommand(
        config.command,
        "playback.command.record.description"_tr()
    );

    recordCommand.overload().text("start").execute([](CommandOrigin const&, CommandOutput& output) {
        if (auto* host = platform::windows::recording::tryActiveRecordingHost()) {
            host->startOrResume();
        }

        output.success("playback.command.record.started"_tr());
    });

    recordCommand.overload().text("pause").execute([](CommandOrigin const&, CommandOutput& output) {
        if (auto* host = platform::windows::recording::tryActiveRecordingHost()) {
            host->pause();
        }

        output.success("playback.command.record.paused"_tr());
    });

    recordCommand.overload().text("stop").execute([](CommandOrigin const&, CommandOutput& output) {
        if (auto* host = platform::windows::recording::tryActiveRecordingHost()) {
            host->stopAndSave();
        }

        output.success("playback.command.record.stopped"_tr());
    });

    recordCommand.overload().text("rate").execute([](CommandOrigin const&, CommandOutput& output) {
        int const rate = ports::platformHost().withConfigLock([](auto const& cfg) {
            return cfg.record.localPlayerUpdatesPerSecond;
        });
        output.success("playback.command.record.rate"_tr(rate));
    });

    recordCommand.overload<RecordRateParam>().text("rate").required("rate").execute(
        [](CommandOrigin const&, CommandOutput& output, RecordRateParam const& param) {
            int const rate = configuration::clampLocalPlayerUpdatesPerSecond(param.rate);
            ports::platformHost().withConfigLock([rate](auto& cfg) { cfg.record.localPlayerUpdatesPerSecond = rate; });
            output.success("playback.command.record.rateSet"_tr(rate));
        }
    );

    auto reportIndicator = [](CommandOutput& output) {
        switch (screen::recordingIndicatorPosition()) {
        case configuration::RecordingIndicatorPosition::TopLeft:
            output.success("playback.command.record.indicatorTopLeft"_tr());
            break;
        case configuration::RecordingIndicatorPosition::Hidden:
            output.success("playback.command.record.indicatorHidden"_tr());
            break;
        case configuration::RecordingIndicatorPosition::TopRight:
        default:
            output.success("playback.command.record.indicatorTopRight"_tr());
            break;
        }
    };
    auto applyIndicator = [reportIndicator](configuration::RecordingIndicatorPosition position, CommandOutput& output) {
        screen::setRecordingIndicatorPosition(position);
        if (auto* store = ports::tryPreferencesStore()) store->saveRecordingIndicator(position);
        reportIndicator(output);
    };
    recordCommand.overload().text("indicator").execute([applyIndicator](CommandOrigin const&, CommandOutput& output) {
        using Pos       = configuration::RecordingIndicatorPosition;
        auto const cur  = screen::recordingIndicatorPosition();
        auto const next = cur == Pos::TopRight ? Pos::TopLeft : (cur == Pos::TopLeft ? Pos::Hidden : Pos::TopRight);
        applyIndicator(next, output);
    });
    recordCommand.overload()
        .text("indicator")
        .text("top_right")
        .execute([applyIndicator](CommandOrigin const&, CommandOutput& output) {
            applyIndicator(configuration::RecordingIndicatorPosition::TopRight, output);
        });
    recordCommand.overload()
        .text("indicator")
        .text("top_left")
        .execute([applyIndicator](CommandOrigin const&, CommandOutput& output) {
            applyIndicator(configuration::RecordingIndicatorPosition::TopLeft, output);
        });
    recordCommand.overload()
        .text("indicator")
        .text("hidden")
        .execute([applyIndicator](CommandOrigin const&, CommandOutput& output) {
            applyIndicator(configuration::RecordingIndicatorPosition::Hidden, output);
        });
    recordCommand.overload()
        .text("indicator")
        .text("on")
        .execute([reportIndicator](CommandOrigin const&, CommandOutput& output) {
            screen::setRecordingIndicatorEnabled(true);
            if (auto* store = ports::tryPreferencesStore()) {
                store->saveRecordingIndicator(screen::recordingIndicatorPosition());
            }
            reportIndicator(output);
        });
    recordCommand.overload()
        .text("indicator")
        .text("off")
        .execute([applyIndicator](CommandOrigin const&, CommandOutput& output) {
            applyIndicator(configuration::RecordingIndicatorPosition::Hidden, output);
        });
}

} // namespace playback::runtime::command
