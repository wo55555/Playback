#include "playback/platform/windows/mc/Context.h"
#include "playback/platform/windows/runtime/command/Command.h"

#include "playback/configuration/Config.h"
#include "playback/configuration/ConfigStore.h"
#include "playback/configuration/PreferencesStore.h"
#include "playback/game/System.h"
#include "playback/core/recording/Recorder.h"
#include "playback/screen/RecordControlsHooks.h"
#include "playback/utils/Log.h"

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

static std::optional<configuration::Config> readRecordingConfig(game::Context& ctx) {
    auto const result = game::system::readPreference(ctx, game::PreferenceFile::Config);
    auto const* text = std::get_if<0>(&result);
    configuration::Config config;
    if (!text || (*text && !configuration::parseConfigJson(**text, config))) {
        log::error(ctx, "Unable to read recording configuration");
        return std::nullopt;
    }
    return config;
}

void registerRecordCommand(configuration::CommandConfigStruct& config) {
    using namespace playback::i18n::literals;

    if (!config.enabled) {
        return;
    }

    auto& recordCommand = ll::command::CommandRegistrar::getClientInstance().getOrCreateCommand(
        config.command,
        "playback.command.record.description"_tr()
    );

    recordCommand.overload().text("start").execute([](CommandOrigin const&, CommandOutput& output) {
        auto* recorder = platform::windows::mc::activeRecorder();
        if (!recorder || !(recorder->isPaused() ? recorder->resume() : recorder->startRecording())) {
            output.error("Unable to start or resume recording");
            return;
        }

        output.success("playback.command.record.started"_tr());
    });

    recordCommand.overload().text("pause").execute([](CommandOrigin const&, CommandOutput& output) {
        auto* recorder = platform::windows::mc::activeRecorder();
        if (!recorder || !recorder->pause()) {
            output.error("Unable to pause recording");
            return;
        }

        output.success("playback.command.record.paused"_tr());
    });

    recordCommand.overload().text("stop").execute([](CommandOrigin const&, CommandOutput& output) {
        auto* recorder = platform::windows::mc::activeRecorder();
        if (!recorder || !recorder->stopAndSave()) {
            output.error("Unable to stop and save recording");
            return;
        }

        output.success("playback.command.record.stopped"_tr());
    });

    recordCommand.overload().text("rate").execute([](CommandOrigin const&, CommandOutput& output) {
        auto const cfg = readRecordingConfig(game::activeContext());
        if (!cfg) {
            output.error("Unable to read recording configuration");
            return;
        }
        output.success("playback.command.record.rate"_tr(cfg->record.localPlayerUpdatesPerSecond));
    });

    recordCommand.overload<RecordRateParam>().text("rate").required("rate").execute(
        [](CommandOrigin const&, CommandOutput& output, RecordRateParam const& param) {
            auto& ctx = game::activeContext();
            auto cfg = readRecordingConfig(ctx);
            if (!cfg) {
                output.error("Unable to read recording configuration");
                return;
            }
            int const rate = configuration::clampLocalPlayerUpdatesPerSecond(param.rate);
            cfg->record.localPlayerUpdatesPerSecond = rate;
            auto const status = game::system::writePreference(
                ctx, game::PreferenceFile::Config, configuration::serializeConfigJson(*cfg)
            );
            if (!game::isOk(status)) {
                log::error(ctx, "Unable to save recording configuration");
                output.error("Unable to save recording configuration");
                return;
            }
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
        configuration::PreferencesStore(game::activeContext()).saveRecordingIndicator(position);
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
            configuration::PreferencesStore(game::activeContext()).saveRecordingIndicator(
                screen::recordingIndicatorPosition()
            );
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
