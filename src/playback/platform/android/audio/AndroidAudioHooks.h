#pragma once

namespace playback::audio::hooks {

// Android FMOD setOutput/setDriver need a JNI attach. The host injects the VM from ModContext so lookup does not
// depend on JNI_GetCreatedJavaVMs being visible. uninstall() does not clear it.
void setJavaVm(void* javaVm) noexcept;

} // namespace playback::audio::hooks
