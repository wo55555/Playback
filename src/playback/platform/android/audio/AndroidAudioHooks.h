#pragma once

namespace playback::audio::hooks {

// Android FMOD setOutput/setDriver need a JNI attach. The host injects the VM from ModContext so lookup does not
// depend on JNI_GetCreatedJavaVMs being visible. uninstall() does not clear it.
void setJavaVm(void* javaVm) noexcept;

// A failed drain leaves the hooks in pass-through mode; the host must retain the module and retry.
[[nodiscard]] bool tryUninstall();
// Includes partial installs and detached hooks whose last calls have not drained yet.
[[nodiscard]] bool hasRetainedState() noexcept;

// Pin the FMOD entry points for a detour or a runtime operation, without holding a lock across native calls.
class FmodCallScope {
public:
    FmodCallScope() noexcept;
    ~FmodCallScope();
    FmodCallScope(FmodCallScope const&)            = delete;
    FmodCallScope& operator=(FmodCallScope const&) = delete;
    explicit       operator bool() const noexcept { return mActive; }

private:
    bool mActive{};
};

} // namespace playback::audio::hooks
