#include "CommandFactory.h"

#include "playback/state/editing/commands/AudioCommands.h"
#include "playback/state/editing/commands/CameraCommands.h"
#include "playback/state/editing/commands/ClipCommands.h"
#include "playback/state/editing/commands/FreezeCommands.h"
#include "playback/state/editing/commands/MarkerCommands.h"
#include "playback/state/editing/commands/SpeedCommands.h"
#include "playback/state/editing/commands/TimeOfDayCommands.h"
#include "playback/state/editing/commands/TimelapseCommands.h"
#include "playback/state/editing/commands/VisibilityCommands.h"
#include "playback/state/editing/commands/WeatherCommands.h"

namespace playback::state::editing::command {

std::unique_ptr<model::IEditCommand> CommandFactory::createAddFreeCamera(const std::string& name) {
    return std::make_unique<AddFreeCamera>(name);
}
std::unique_ptr<model::IEditCommand> CommandFactory::createDeleteCamera(const std::string& id) {
    return std::make_unique<DeleteCamera>(id);
}
std::unique_ptr<model::IEditCommand> CommandFactory::createAddCameraKeyframe(const std::string& id, int tick) {
    return std::make_unique<AddKeyframe>(id, tick);
}
std::unique_ptr<model::IEditCommand> CommandFactory::createAddCameraKeyframe(
    const std::string&                   id,
    int                                  tick,
    std::optional<model::CameraKeyframe> captured
) {
    return std::make_unique<AddKeyframe>(id, tick, captured);
}
std::unique_ptr<model::IEditCommand>
CommandFactory::createMoveCameraKeyframe(const std::string& id, int fromTick, int toTick) {
    return std::make_unique<MoveKeyframe>(id, fromTick, toTick);
}
std::unique_ptr<model::IEditCommand> CommandFactory::createDeleteCameraKeyframe(const std::string& id, int tick) {
    return std::make_unique<DeleteKeyframe>(id, tick);
}
std::unique_ptr<model::IEditCommand> CommandFactory::createSetKeyframeInterpolation(
    const std::string&             id,
    int                            tick,
    model::CameraInterpolationType interpolation
) {
    return std::make_unique<SetKeyframeInterpolation>(id, tick, interpolation);
}
std::unique_ptr<model::IEditCommand> CommandFactory::createSetCameraKeyframeBezierControls(
    const std::string& id,
    int                tick,
    model::Vec2        ctrl1,
    model::Vec2        ctrl2
) {
    return std::make_unique<SetCameraKeyframeBezierControls>(id, tick, ctrl1, ctrl2);
}
std::unique_ptr<model::IEditCommand>
CommandFactory::createSetCameraKeyframePosition(const std::string& id, int tick, model::Vec3 position) {
    return std::make_unique<SetCameraKeyframePosition>(id, tick, position);
}
std::unique_ptr<model::IEditCommand>
CommandFactory::createSetCameraKeyframeRotation(const std::string& id, int tick, model::Vec3 rotation) {
    return std::make_unique<SetCameraKeyframeRotation>(id, tick, rotation);
}
std::unique_ptr<model::IEditCommand>
CommandFactory::createSetCameraKeyframeFov(const std::string& id, int tick, float fov) {
    return std::make_unique<SetCameraKeyframeFov>(id, tick, fov);
}
std::unique_ptr<model::IEditCommand>
CommandFactory::createSetCameraKeyframeSubject(const std::string& id, int tick, const std::string& subject) {
    return std::make_unique<SetCameraKeyframeSubject>(id, tick, subject);
}
std::unique_ptr<model::IEditCommand> CommandFactory::createSetCameraKeyframeMode(
    const std::string&        id,
    int                       tick,
    model::CameraKeyframeMode mode,
    const std::string&        defaultSubject
) {
    return std::make_unique<SetCameraKeyframeMode>(id, tick, mode, defaultSubject);
}
std::unique_ptr<model::IEditCommand> CommandFactory::createSetCameraEnabled(const std::string& id, bool enabled) {
    return std::make_unique<SetCameraTrackState>(id, SetCameraTrackState::Property::Enabled, enabled);
}
std::unique_ptr<model::IEditCommand> CommandFactory::createSetCameraLocked(const std::string& id, bool locked) {
    return std::make_unique<SetCameraTrackState>(id, SetCameraTrackState::Property::Locked, locked);
}
std::unique_ptr<model::IEditCommand>
CommandFactory::createSetCameraShake(const std::string& id, std::optional<model::CameraShake> shake) {
    return std::make_unique<SetCameraShake>(id, shake);
}
std::unique_ptr<model::IEditCommand>
CommandFactory::createRenameCamera(const std::string& id, const std::string& name) {
    return std::make_unique<RenameCamera>(id, name);
}
std::unique_ptr<model::IEditCommand> CommandFactory::createClearCameraKeyframes(const std::string& id) {
    return std::make_unique<ClearCameraKeyframes>(id);
}
std::unique_ptr<model::IEditCommand> CommandFactory::createMoveCamera(const std::string& id, int targetIndex) {
    return std::make_unique<MoveCamera>(id, targetIndex);
}
std::unique_ptr<model::IEditCommand>
CommandFactory::createMoveCameraKeyframes(std::vector<model::KeyframeRef> refs, int delta) {
    return std::make_unique<MoveKeyframes>(std::move(refs), delta);
}
std::unique_ptr<model::IEditCommand> CommandFactory::createDeleteCameraKeyframes(std::vector<model::KeyframeRef> refs) {
    return std::make_unique<DeleteKeyframes>(std::move(refs));
}
std::unique_ptr<model::IEditCommand> CommandFactory::createSetKeyframesInterpolation(
    std::vector<model::KeyframeRef> refs,
    model::CameraInterpolationType  interpolation
) {
    return std::make_unique<SetKeyframesInterpolation>(std::move(refs), interpolation);
}
std::unique_ptr<model::IEditCommand> CommandFactory::createSetKeyframesMode(
    std::vector<model::KeyframeRef> refs,
    model::CameraKeyframeMode       mode,
    const std::string&              defaultSubject
) {
    return std::make_unique<SetKeyframesMode>(std::move(refs), mode, defaultSubject);
}
std::unique_ptr<model::IEditCommand>
CommandFactory::createSetKeyframesSubject(std::vector<model::KeyframeRef> refs, const std::string& subject) {
    return std::make_unique<SetKeyframesSubject>(std::move(refs), subject);
}
std::unique_ptr<model::IEditCommand> CommandFactory::createAddCameraKeyframes(std::vector<model::KeyframeRef> refs) {
    return std::make_unique<AddKeyframes>(std::move(refs));
}
std::unique_ptr<model::IEditCommand>
CommandFactory::createSetCameraKeyframeIgnoreClipSpeed(const std::string& id, int tick, bool ignoreClipSpeed) {
    return std::make_unique<SetCameraKeyframeIgnoreClipSpeed>(id, tick, ignoreClipSpeed);
}
std::unique_ptr<model::IEditCommand>
CommandFactory::createSetKeyframesIgnoreClipSpeed(std::vector<model::KeyframeRef> refs, bool ignoreClipSpeed) {
    return std::make_unique<SetKeyframesIgnoreClipSpeed>(std::move(refs), ignoreClipSpeed);
}
std::unique_ptr<model::IEditCommand> CommandFactory::createSetCameraKeyframeThirdPersonSettings(
    const std::string&    id,
    int                   tick,
    model::CameraKeyframe settings
) {
    return std::make_unique<SetCameraKeyframeThirdPersonSettings>(id, tick, std::move(settings));
}
std::unique_ptr<model::IEditCommand>
CommandFactory::createSetKeyframesThirdPersonCustom(std::vector<model::KeyframeRef> refs, bool custom) {
    return std::make_unique<SetKeyframesThirdPersonCustom>(std::move(refs), custom);
}
std::unique_ptr<model::IEditCommand> CommandFactory::createSetCameraKeyframeLookAt(
    const std::string& id,
    int                tick,
    bool               enabled,
    const std::string& target,
    float              offsetY
) {
    return std::make_unique<SetCameraKeyframeLookAt>(id, tick, enabled, target, offsetY);
}
std::unique_ptr<model::IEditCommand> CommandFactory::createSetKeyframesLookAt(
    std::vector<model::KeyframeRef> refs,
    bool                            enabled,
    const std::string&              target,
    std::optional<float>            offsetY
) {
    return std::make_unique<SetKeyframesLookAt>(std::move(refs), enabled, target, offsetY);
}
std::unique_ptr<model::IEditCommand>
CommandFactory::createUpdateCameraKeyframePose(const std::string& id, int tick, model::CameraKeyframe pose) {
    return std::make_unique<UpdateCameraKeyframePose>(id, tick, std::move(pose));
}
std::unique_ptr<model::IEditCommand>
CommandFactory::createAddMarker(const std::string& id, int tick, const std::string& label) {
    return std::make_unique<AddMarker>(id, tick, label);
}
std::unique_ptr<model::IEditCommand> CommandFactory::createDeleteMarker(const std::string& id) {
    return std::make_unique<DeleteMarker>(id);
}
std::unique_ptr<model::IEditCommand> CommandFactory::createMoveMarker(const std::string& id, int tick) {
    return std::make_unique<MoveMarker>(id, tick);
}
std::unique_ptr<model::IEditCommand>
CommandFactory::createRenameMarker(const std::string& id, const std::string& label) {
    return std::make_unique<RenameMarker>(id, label);
}
std::unique_ptr<model::IEditCommand>
CommandFactory::createAddClip(const std::string& cameraId, int inTick, int outTick, const std::string& name) {
    return std::make_unique<AddClip>(cameraId, inTick, outTick, name);
}
std::unique_ptr<model::IEditCommand>
CommandFactory::createSplitClip(const std::string& clipId, int splitTick, const std::string& newClipName) {
    return std::make_unique<SplitClip>(clipId, splitTick, newClipName);
}
std::unique_ptr<model::IEditCommand>
CommandFactory::createMoveAndTrimClip(const std::string& clipId, int newInTick, int newOutTick) {
    return std::make_unique<MoveAndTrimClip>(clipId, newInTick, newOutTick);
}
std::unique_ptr<model::IEditCommand>
CommandFactory::createRenameClip(const std::string& clipId, const std::string& name) {
    return std::make_unique<RenameClip>(clipId, name);
}
std::unique_ptr<model::IEditCommand> CommandFactory::createSetClipLocked(const std::string& clipId, bool locked) {
    return std::make_unique<SetClipLocked>(clipId, locked);
}
std::unique_ptr<model::IEditCommand>
CommandFactory::createSetClipExportEnabled(const std::string& clipId, bool exportEnabled) {
    return std::make_unique<SetClipExportEnabled>(clipId, exportEnabled);
}
std::unique_ptr<model::IEditCommand>
CommandFactory::createSetAllClipsExportEnabled(bool exportEnabled, const std::string& cameraId) {
    return std::make_unique<SetAllClipsExportEnabled>(exportEnabled, cameraId);
}
std::unique_ptr<model::IEditCommand>
CommandFactory::createResetClipsToFullRange(const std::string& cameraId, const std::string& defaultClipName) {
    return std::make_unique<ResetClipsToFullRange>(cameraId, defaultClipName);
}
std::unique_ptr<model::IEditCommand> CommandFactory::createDeleteClip(const std::string& clipId) {
    return std::make_unique<DeleteClip>(clipId);
}
std::unique_ptr<model::IEditCommand> CommandFactory::createHealClipCuts(
    std::vector<model::SelectedClipCut> cuts,
    std::vector<model::KeyframeRef>     keyframesToDelete
) {
    return std::make_unique<HealClipCuts>(std::move(cuts), std::move(keyframesToDelete));
}
std::unique_ptr<model::IEditCommand> CommandFactory::createAddScene(const std::string& name) {
    return std::make_unique<AddScene>(name);
}
std::unique_ptr<model::IEditCommand>
CommandFactory::createDuplicateScene(const std::string& sceneId, const std::string& copyName) {
    return std::make_unique<DuplicateScene>(sceneId, copyName);
}
std::unique_ptr<model::IEditCommand>
CommandFactory::createRenameScene(const std::string& sceneId, const std::string& name) {
    return std::make_unique<RenameScene>(sceneId, name);
}
std::unique_ptr<model::IEditCommand> CommandFactory::createMoveScene(const std::string& sceneId, int targetIndex) {
    return std::make_unique<MoveScene>(sceneId, targetIndex);
}
std::unique_ptr<model::IEditCommand> CommandFactory::createDeleteScene(const std::string& sceneId) {
    return std::make_unique<DeleteScene>(sceneId);
}
std::unique_ptr<model::IEditCommand> CommandFactory::createSwitchScene(const std::string& sceneId) {
    return std::make_unique<SwitchScene>(sceneId);
}
std::unique_ptr<model::IEditCommand> CommandFactory::createSetSceneExportRange(int inTick, int outTick) {
    return std::make_unique<SetSceneExportRange>(inTick, outTick);
}
std::unique_ptr<model::IEditCommand> CommandFactory::createAddSpeedTrack() { return std::make_unique<AddSpeedTrack>(); }
std::unique_ptr<model::IEditCommand> CommandFactory::createRemoveSpeedTrack() {
    return std::make_unique<RemoveSpeedTrack>();
}
std::unique_ptr<model::IEditCommand> CommandFactory::createAddSpeedKeyframe(int tick, float speed) {
    return std::make_unique<AddSpeedKeyframe>(tick, speed);
}
std::unique_ptr<model::IEditCommand> CommandFactory::createMoveSpeedKeyframe(int fromTick, int toTick) {
    return std::make_unique<MoveSpeedKeyframe>(fromTick, toTick);
}
std::unique_ptr<model::IEditCommand> CommandFactory::createDeleteSpeedKeyframe(int tick) {
    return std::make_unique<DeleteSpeedKeyframe>(tick);
}
std::unique_ptr<model::IEditCommand> CommandFactory::createSetSpeedKeyframeValue(int tick, float speed) {
    return std::make_unique<SetSpeedKeyframeValue>(tick, speed);
}
std::unique_ptr<model::IEditCommand>
CommandFactory::createSetSpeedKeyframeInterpolation(int tick, model::CameraInterpolationType interpolation) {
    return std::make_unique<SetSpeedKeyframeInterpolation>(tick, interpolation);
}
std::unique_ptr<model::IEditCommand>
CommandFactory::createSetSpeedKeyframeBezierControls(int tick, model::Vec2 ctrl1, model::Vec2 ctrl2) {
    return std::make_unique<SetSpeedKeyframeBezierControls>(tick, ctrl1, ctrl2);
}
std::unique_ptr<model::IEditCommand> CommandFactory::createSetSpeedTrackEnabled(bool enabled) {
    return std::make_unique<SetSpeedTrackState>(SetSpeedTrackState::Property::Enabled, enabled);
}
std::unique_ptr<model::IEditCommand> CommandFactory::createSetSpeedTrackLocked(bool locked) {
    return std::make_unique<SetSpeedTrackState>(SetSpeedTrackState::Property::Locked, locked);
}
std::unique_ptr<model::IEditCommand> CommandFactory::createClearSpeedKeyframes() {
    return std::make_unique<ClearSpeedKeyframes>();
}
std::unique_ptr<model::IEditCommand> CommandFactory::createAddFreezeTrack() {
    return std::make_unique<AddFreezeTrack>();
}
std::unique_ptr<model::IEditCommand> CommandFactory::createRemoveFreezeTrack() {
    return std::make_unique<RemoveFreezeTrack>();
}
std::unique_ptr<model::IEditCommand> CommandFactory::createAddFreezeKeyframe(int tick, bool frozen, int frozenDelay) {
    return std::make_unique<AddFreezeKeyframe>(tick, frozen, frozenDelay);
}
std::unique_ptr<model::IEditCommand> CommandFactory::createMoveFreezeKeyframe(int fromTick, int toTick) {
    return std::make_unique<MoveFreezeKeyframe>(fromTick, toTick);
}
std::unique_ptr<model::IEditCommand> CommandFactory::createDeleteFreezeKeyframe(int tick) {
    return std::make_unique<DeleteFreezeKeyframe>(tick);
}
std::unique_ptr<model::IEditCommand> CommandFactory::createSetFreezeKeyframe(int tick, bool frozen, int frozenDelay) {
    return std::make_unique<SetFreezeKeyframe>(tick, frozen, frozenDelay);
}
std::unique_ptr<model::IEditCommand> CommandFactory::createSetFreezeTrackEnabled(bool enabled) {
    return std::make_unique<SetFreezeTrackState>(SetFreezeTrackState::Property::Enabled, enabled);
}
std::unique_ptr<model::IEditCommand> CommandFactory::createSetFreezeTrackLocked(bool locked) {
    return std::make_unique<SetFreezeTrackState>(SetFreezeTrackState::Property::Locked, locked);
}
std::unique_ptr<model::IEditCommand> CommandFactory::createClearFreezeKeyframes() {
    return std::make_unique<ClearFreezeKeyframes>();
}
std::unique_ptr<model::IEditCommand> CommandFactory::createAddTimelapseTrack() {
    return std::make_unique<AddTimelapseTrack>();
}
std::unique_ptr<model::IEditCommand> CommandFactory::createRemoveTimelapseTrack() {
    return std::make_unique<RemoveTimelapseTrack>();
}
std::unique_ptr<model::IEditCommand> CommandFactory::createAddTimelapseKeyframe(int tick, int outputTicks) {
    return std::make_unique<AddTimelapseKeyframe>(tick, outputTicks);
}
std::unique_ptr<model::IEditCommand> CommandFactory::createMoveTimelapseKeyframe(int fromTick, int toTick) {
    return std::make_unique<MoveTimelapseKeyframe>(fromTick, toTick);
}
std::unique_ptr<model::IEditCommand> CommandFactory::createDeleteTimelapseKeyframe(int tick) {
    return std::make_unique<DeleteTimelapseKeyframe>(tick);
}
std::unique_ptr<model::IEditCommand> CommandFactory::createSetTimelapseKeyframeOutputTicks(int tick, int outputTicks) {
    return std::make_unique<SetTimelapseKeyframeOutputTicks>(tick, outputTicks);
}
std::unique_ptr<model::IEditCommand> CommandFactory::createSetTimelapseTrackEnabled(bool enabled) {
    return std::make_unique<SetTimelapseTrackState>(SetTimelapseTrackState::Property::Enabled, enabled);
}
std::unique_ptr<model::IEditCommand> CommandFactory::createSetTimelapseTrackLocked(bool locked) {
    return std::make_unique<SetTimelapseTrackState>(SetTimelapseTrackState::Property::Locked, locked);
}
std::unique_ptr<model::IEditCommand> CommandFactory::createClearTimelapseKeyframes() {
    return std::make_unique<ClearTimelapseKeyframes>();
}
std::unique_ptr<model::IEditCommand> CommandFactory::createAddTimeOfDayTrack() {
    return std::make_unique<AddTimeOfDayTrack>();
}
std::unique_ptr<model::IEditCommand> CommandFactory::createRemoveTimeOfDayTrack() {
    return std::make_unique<RemoveTimeOfDayTrack>();
}
std::unique_ptr<model::IEditCommand> CommandFactory::createSetTimeOfDayTrackEnabled(bool enabled) {
    return std::make_unique<SetTimeOfDayTrackEnabled>(enabled);
}
std::unique_ptr<model::IEditCommand> CommandFactory::createSetTimeOfDayTrackLocked(bool locked) {
    return std::make_unique<SetTimeOfDayTrackLocked>(locked);
}
std::unique_ptr<model::IEditCommand> CommandFactory::createAddTimeOfDayKeyframe(
    int                                           tick,
    int                                           timeOfDay,
    std::optional<model::CameraInterpolationType> interpolationType
) {
    return std::make_unique<AddTimeOfDayKeyframe>(tick, timeOfDay, interpolationType);
}
std::unique_ptr<model::IEditCommand> CommandFactory::createRemoveTimeOfDayKeyframe(int tick) {
    return std::make_unique<RemoveTimeOfDayKeyframe>(tick);
}
std::unique_ptr<model::IEditCommand> CommandFactory::createRemoveTimeOfDayKeyframes(std::vector<int> ticks) {
    return std::make_unique<RemoveTimeOfDayKeyframes>(std::move(ticks));
}
std::unique_ptr<model::IEditCommand> CommandFactory::createMoveTimeOfDayKeyframe(int fromTick, int toTick) {
    return std::make_unique<MoveTimeOfDayKeyframe>(fromTick, toTick);
}
std::unique_ptr<model::IEditCommand>
CommandFactory::createMoveTimeOfDayKeyframes(std::vector<int> ticks, int tickDelta) {
    return std::make_unique<MoveTimeOfDayKeyframes>(std::move(ticks), tickDelta);
}
std::unique_ptr<model::IEditCommand> CommandFactory::createSetTimeOfDayKeyframeValue(int tick, int timeOfDay) {
    return std::make_unique<SetTimeOfDayKeyframeValue>(tick, timeOfDay);
}
std::unique_ptr<model::IEditCommand>
CommandFactory::createSetTimeOfDayKeyframeInterpolation(int tick, model::CameraInterpolationType interpolation) {
    return std::make_unique<SetTimeOfDayKeyframeInterpolation>(tick, interpolation);
}
std::unique_ptr<model::IEditCommand>
CommandFactory::createSetTimeOfDayKeyframeBezier(int tick, model::Vec2 ctrl1, model::Vec2 ctrl2) {
    return std::make_unique<SetTimeOfDayKeyframeBezier>(tick, ctrl1, ctrl2);
}
std::unique_ptr<model::IEditCommand> CommandFactory::createSetTimeOfDayKeyframesInterpolation(
    std::vector<int>               ticks,
    model::CameraInterpolationType interpolation
) {
    return std::make_unique<SetTimeOfDayKeyframesInterpolation>(std::move(ticks), interpolation);
}
std::unique_ptr<model::IEditCommand> CommandFactory::createClearTimeOfDayKeyframes() {
    return std::make_unique<ClearTimeOfDayKeyframes>();
}
std::unique_ptr<model::IEditCommand> CommandFactory::createSetSceneDaytimeOverride(bool enabled, int ticks) {
    return std::make_unique<SetSceneDaytimeOverride>(enabled, ticks);
}
std::unique_ptr<model::IEditCommand> CommandFactory::createSetSceneWeatherOverride(model::WeatherOverride weather) {
    return std::make_unique<SetSceneWeatherOverride>(weather);
}

std::unique_ptr<model::IEditCommand> CommandFactory::createSetSceneSky(model::SkyMode mode, int color) {
    return std::make_unique<SetSceneSky>(mode, color);
}
std::unique_ptr<model::IEditCommand> CommandFactory::createAddWeatherTrack() {
    return std::make_unique<AddWeatherTrack>();
}
std::unique_ptr<model::IEditCommand> CommandFactory::createRemoveWeatherTrack() {
    return std::make_unique<RemoveWeatherTrack>();
}
std::unique_ptr<model::IEditCommand> CommandFactory::createSetWeatherTrackEnabled(bool enabled) {
    return std::make_unique<SetWeatherTrackEnabled>(enabled);
}
std::unique_ptr<model::IEditCommand> CommandFactory::createSetWeatherTrackLocked(bool locked) {
    return std::make_unique<SetWeatherTrackLocked>(locked);
}
std::unique_ptr<model::IEditCommand>
CommandFactory::createAddWeatherKeyframe(int tick, model::WeatherOverride weather) {
    return std::make_unique<AddWeatherKeyframe>(tick, weather);
}
std::unique_ptr<model::IEditCommand> CommandFactory::createRemoveWeatherKeyframe(int tick) {
    return std::make_unique<RemoveWeatherKeyframe>(tick);
}
std::unique_ptr<model::IEditCommand> CommandFactory::createRemoveWeatherKeyframes(std::vector<int> ticks) {
    return std::make_unique<RemoveWeatherKeyframes>(std::move(ticks));
}
std::unique_ptr<model::IEditCommand> CommandFactory::createMoveWeatherKeyframe(int fromTick, int toTick) {
    return std::make_unique<MoveWeatherKeyframe>(fromTick, toTick);
}
std::unique_ptr<model::IEditCommand> CommandFactory::createMoveWeatherKeyframes(std::vector<int> ticks, int tickDelta) {
    return std::make_unique<MoveWeatherKeyframes>(std::move(ticks), tickDelta);
}
std::unique_ptr<model::IEditCommand>
CommandFactory::createSetWeatherKeyframeValue(int tick, model::WeatherOverride weather) {
    return std::make_unique<SetWeatherKeyframeValue>(tick, weather);
}
std::unique_ptr<model::IEditCommand>
CommandFactory::createSetWeatherKeyframesValue(std::vector<int> ticks, model::WeatherOverride weather) {
    return std::make_unique<SetWeatherKeyframesValue>(std::move(ticks), weather);
}
std::unique_ptr<model::IEditCommand> CommandFactory::createSetEntityHidden(std::vector<std::string> keys, bool hidden) {
    return std::make_unique<SetEntityHidden>(std::move(keys), hidden);
}
std::unique_ptr<model::IEditCommand> CommandFactory::createSetVisibilityFilter(model::SceneVisibility visibility) {
    return std::make_unique<SetVisibilityFilter>(std::move(visibility));
}
std::unique_ptr<model::IEditCommand> CommandFactory::createShowAllEntities() {
    return std::make_unique<ShowAllEntities>();
}
std::unique_ptr<model::IEditCommand> CommandFactory::createAddAudioTrack(const std::string& name) {
    return std::make_unique<AddAudioTrack>(name);
}
std::unique_ptr<model::IEditCommand> CommandFactory::createRemoveAudioTrack(const std::string& trackId) {
    return std::make_unique<RemoveAudioTrack>(trackId);
}
std::unique_ptr<model::IEditCommand>
CommandFactory::createRenameAudioTrack(const std::string& trackId, const std::string& name) {
    return std::make_unique<RenameAudioTrack>(trackId, name);
}
std::unique_ptr<model::IEditCommand>
CommandFactory::createSetAudioTrackEnabled(const std::string& trackId, bool enabled) {
    return std::make_unique<SetAudioTrackState>(trackId, SetAudioTrackState::Property::Enabled, enabled);
}
std::unique_ptr<model::IEditCommand> CommandFactory::createSetAudioTrackMuted(const std::string& trackId, bool muted) {
    return std::make_unique<SetAudioTrackState>(trackId, SetAudioTrackState::Property::Muted, muted);
}
std::unique_ptr<model::IEditCommand>
CommandFactory::createSetAudioTrackLocked(const std::string& trackId, bool locked) {
    return std::make_unique<SetAudioTrackState>(trackId, SetAudioTrackState::Property::Locked, locked);
}
std::unique_ptr<model::IEditCommand>
CommandFactory::createSetAudioTrackVolume(const std::string& trackId, float volume) {
    return std::make_unique<SetAudioTrackState>(trackId, volume);
}
std::unique_ptr<model::IEditCommand> CommandFactory::createAddAudioClip(
    const std::string& trackId,
    const std::string& filePath,
    int                startTick,
    const std::string& name
) {
    return std::make_unique<AddAudioClip>(trackId, filePath, startTick, name);
}
std::unique_ptr<model::IEditCommand>
CommandFactory::createRemoveAudioClip(const std::string& trackId, const std::string& clipId) {
    return std::make_unique<RemoveAudioClip>(trackId, clipId);
}
std::unique_ptr<model::IEditCommand>
CommandFactory::createMoveAudioClip(const std::string& trackId, const std::string& clipId, int startTick) {
    return std::make_unique<MoveAudioClip>(trackId, clipId, startTick);
}
std::unique_ptr<model::IEditCommand> CommandFactory::createSetAudioClipProps(
    const std::string& trackId,
    const std::string& clipId,
    const std::string& filePath,
    double             trimStartSeconds,
    double             durationSeconds,
    float              volume,
    bool               muted
) {
    return std::make_unique<
        SetAudioClipProps>(trackId, clipId, filePath, trimStartSeconds, durationSeconds, volume, muted);
}

} // namespace playback::state::editing::command
