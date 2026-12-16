#include "playback/app/EditorRuntimeHost.h"

#include "playback/ports/IPreferencesStore.h"
#include "playback/ports/IRecordingSession.h"
#include "playback/ports/IReplaySession.h"
#include "playback/state/EditorContext.h"
#include "playback/state/EditorController.h"
#include "playback/state/EditorLayoutStore.h"
#include "playback/state/browser/ReplayBrowserViewModel.h"
#include "playback/state/recording/RecordingViewModel.h"

#include <utility>

namespace playback::app {

EditorRuntimeHost::EditorRuntimeHost() = default;

EditorRuntimeHost::~EditorRuntimeHost() { detach(false); }

void EditorRuntimeHost::attach(
    ports::IReplaySession&                           replaySession,
    ports::IRecordingSession*                        recordingSession,
    state::editor::EditorViewModel::RuntimeCallbacks runtimeCallbacks,
    bool                                             initializeEditorVm,
    ports::IPreferencesStore*                        preferencesStore
) {
    if (!mContext) {
        mContext = std::make_unique<state::EditorContext>();
    }
    if (!mController) {
        mController = std::make_unique<state::EditorController>(*mContext, replaySession);
    }
    if (!mRecordingVm) {
        mRecordingVm = std::make_unique<state::recording::RecordingViewModel>(recordingSession);
    } else {
        mRecordingVm->setSession(recordingSession);
    }
    if (!mBrowserVm) {
        mBrowserVm = std::make_unique<state::browser::ReplayBrowserViewModel>();
    }
    mBrowserVm->setDomainSubmitter([ctx = mContext.get()](state::EditorAction action) {
        if (ctx) ctx->submit(std::move(action));
    });
    ports::IPreferencesStore* effectivePreferencesStore =
        preferencesStore ? preferencesStore : ports::tryPreferencesStore();
    if (!effectivePreferencesStore) {
        if (!mPreferencesStore) {
            mPreferencesStore = std::make_unique<state::FilePreferencesStore>();
        }
        effectivePreferencesStore = mPreferencesStore.get();
    } else {
        mPreferencesStore.reset();
    }
    if (!mEditorVm) {
        mEditorVm = std::make_unique<state::editor::EditorViewModel>(effectivePreferencesStore);
    } else {
        mEditorVm->setPreferencesStore(effectivePreferencesStore);
    }
    mEditorVm->setRuntimeCallbacks(std::move(runtimeCallbacks));
    mEditorVm->setDomainSubmitter([ctx = mContext.get()](state::EditorAction action) {
        if (ctx) ctx->submit(std::move(action));
    });
    if (initializeEditorVm) {
        mEditorVm->initialize();
    }
}

void EditorRuntimeHost::detach(bool resetState) {
    if (mEditorVm) {
        mEditorVm->setDomainSubmitter({});
        mEditorVm->setRuntimeCallbacks({});
        if (resetState) {
            mEditorVm->resetSession();
        }
    }
    if (mBrowserVm) {
        mBrowserVm->setDomainSubmitter({});
    }
    if (mRecordingVm) {
        mRecordingVm->setSession(nullptr);
    }
    mEditorVm.reset();
    mPreferencesStore.reset();
    mBrowserVm.reset();
    mRecordingVm.reset();
    if (resetState && mController) {
        mController->reset();
    }
    // Destroy controller before context because EditorController holds a reference to EditorContext.
    mController.reset();
    if (resetState && mContext) {
        mContext->reset();
    }
    mContext.reset();
}

void EditorRuntimeHost::releaseForAbruptExit() noexcept {
    if (mEditorVm) {
        mEditorVm->setDomainSubmitter({});
    }
    (void)mEditorVm.release();
    (void)mPreferencesStore.release();
    (void)mBrowserVm.release();
    (void)mRecordingVm.release();
    (void)mController.release();
    (void)mContext.release();
}

state::EditorContext* EditorRuntimeHost::context() noexcept { return mContext.get(); }

state::EditorController* EditorRuntimeHost::controller() noexcept { return mController.get(); }

state::recording::RecordingViewModel* EditorRuntimeHost::recordingViewModel() noexcept { return mRecordingVm.get(); }

state::browser::ReplayBrowserViewModel* EditorRuntimeHost::browserViewModel() noexcept { return mBrowserVm.get(); }

state::editor::EditorViewModel* EditorRuntimeHost::editorViewModel() noexcept { return mEditorVm.get(); }

} // namespace playback::app
