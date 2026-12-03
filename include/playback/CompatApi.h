#ifndef PLAYBACK_ABI_H
#define PLAYBACK_ABI_H

#ifdef __cplusplus
#include <cstdint>
#else
#include <stdbool.h>
#include <stdint.h>
#endif

#if defined(_WIN32)
#ifdef PLAYBACK_API_EXPORTS
#define PLAYBACK_API __declspec(dllexport)
#else
#define PLAYBACK_API
#endif
#else
#ifdef PLAYBACK_API_EXPORTS
#define PLAYBACK_API __attribute__((visibility("default")))
#else
#define PLAYBACK_API
#endif
#endif

/*
 * Current Playback C ABI version passed to playback_acquire_api().
 * Binary layout of structs and function tables is frozen for a given version.
 */
#define PLAYBACK_API_VERSION 1u

/* Maximum UTF-8 byte length (excluding the NUL terminator) of a registered channel name. */
#define PLAYBACK_MOD_DATA_MAX_NAME_LENGTH 64u

/* Maximum payload byte length accepted by PlaybackApiV1::writeRecord(). */
#define PLAYBACK_MOD_DATA_MAX_RECORD_SIZE 16384u

#ifdef __cplusplus
extern "C" {
#endif

/* Bitmask flags reported in PlaybackState::flags. */
typedef enum PlaybackStateFlags {
    /* No state flags active. */
    PLAYBACK_STATE_NONE = 0u,
    /*
     * A recording session is active.
     * Remains set while recording is paused; check PLAYBACK_STATE_RECORDING_PAUSED as well.
     */
    PLAYBACK_STATE_RECORDING = 1u << 0,
    /* The active recording session is currently paused; writeRecord() rejects writes while set. */
    PLAYBACK_STATE_RECORDING_PAUSED = 1u << 1,
    /* A replay session is loaded and active (editor playback or video export). */
    PLAYBACK_STATE_REPLAY_ACTIVE = 1u << 2,
    /* Replay simulation playback is currently paused. */
    PLAYBACK_STATE_REPLAY_PAUSED = 1u << 3,
    /* A replay video/frame export is currently in progress. */
    PLAYBACK_STATE_EXPORTING = 1u << 4,
    /* Replay editor camera/timeline preview is active (distinct from normal free-edit replay). */
    PLAYBACK_STATE_PREVIEWING = 1u << 5,
    /*
     * Third-party mod HUD overlays should be rendered.
     * Set outside replay/export; during replay, set only when mod HUD display is permitted
     * (for example, first-person camera with mod HUD enabled).
     */
    PLAYBACK_STATE_SHOW_MOD_HUD = 1u << 6,
    /* The replay editor "Hide HUD" toggle is active. */
    PLAYBACK_STATE_HIDE_HUD_ACTIVE = 1u << 7,
    /* PlaybackState::tickAlpha holds a valid sub-tick interpolation fraction for the current frame. */
    PLAYBACK_STATE_HAS_TICK_ALPHA = 1u << 8,
    /*
     * Playback is fast-forwarding to a seek target OR delivering late-join state catch-up.
     * Consumers should skip one-shot effects (such as sounds, particles, and camera flashes).
     */
    PLAYBACK_STATE_CATCHING_UP = 1u << 9,
} PlaybackStateFlags;

/* Active camera mode reported in PlaybackState::cameraMode. */
typedef enum PlaybackCameraMode {
    /* Not in a replay camera mode (outside replay or uninitialized). */
    PLAYBACK_CAMERA_NONE = 0u,
    /* Free-flying replay editor camera. */
    PLAYBACK_CAMERA_FREECAM = 1u,
    /* First-person camera attached to the followed actor. */
    PLAYBACK_CAMERA_FIRST_PERSON = 2u,
    /* Third-person camera attached to the followed actor. */
    PLAYBACK_CAMERA_THIRD_PERSON = 3u,
} PlaybackCameraMode;

/*
 * Snapshot of Playback's current recording, replay, camera, and timeline state.
 * Exact binary layout (72 bytes, zero padding) for PLAYBACK_API_VERSION == 1u.
 */
typedef struct PlaybackState {
    /*
     * On input to getState(): caller buffer size in bytes (0 is treated as sizeof(PlaybackState)).
     * On output from getState(): actual number of bytes copied by Playback.
     */
    uint32_t structSize;
    /* API version populated by Playback (PLAYBACK_API_VERSION). */
    uint32_t apiVersion;
    /* Bitmask of PlaybackStateFlags. */
    uint32_t flags;
    /* Active replay camera mode (PlaybackCameraMode); PLAYBACK_CAMERA_NONE outside replay. */
    uint32_t cameraMode;
    /* 0-based editor timeline playhead tick (0 outside replay). */
    int32_t playheadTick;
    /* Total ticks in the loaded replay (0 outside replay). */
    int32_t totalTicks;
    /* Effective replay speed multiplier (0.0f outside replay). */
    float replaySpeed;
    /* Sub-tick fraction in [0, 1) paired with currentTick; valid when PLAYBACK_STATE_HAS_TICK_ALPHA is set. */
    float tickAlpha;
    /* Playhead position in seconds (0.0 outside replay). */
    double replayTimeSeconds;
    /*
     * 0-based Playback timeline tick (NOT Minecraft Level::getTime()).
     * Recorded tick count while recording, replay simulation tick paired with tickAlpha during replay
     * (same coordinate space as PlaybackRecord::tick), and 0 when idle.
     */
    int64_t currentTick;
    /* Replay-level runtime ID of the actor followed by the replay camera (0 outside replay or when none). */
    int64_t followedActorRuntimeId;
    /* Replay-level runtime ID of the recorded local player (0 outside replay or when none). */
    int64_t recordedPlayerRuntimeId;
    /* Monotonically incremented on seek, replay restart, or replay exit; unchanged during normal forward playback. */
    uint64_t seekGeneration;
} PlaybackState;

/* Semantic channel kind specified in PlaybackChannelDesc::kind. */
typedef enum PlaybackChannelKind {
    /*
     * Continuous/retained state channel.
     * Playback snapshots the latest payload per (channel, actor) at every replay chunk boundary
     * and synchronously replays active state when a channel registers mid-replay (late join).
     */
    PLAYBACK_CHANNEL_STATE = 0u,
    /*
     * Edge-triggered one-shot event channel (e.g., sounds, particles, impulses).
     * Never snapshotted at chunk boundaries and not replayed on late join.
     */
    PLAYBACK_CHANNEL_EVENT = 1u,
} PlaybackChannelKind;

/* Bitmask flags reported in PlaybackRecord::flags. */
typedef enum PlaybackRecordFlags {
    /* Normal forward replay delivery. */
    PLAYBACK_RECORD_NONE = 0u,
    /*
     * Replayed while fast-forwarding to a seek target or during late-join state catch-up.
     * Skip one-shot effects such as sounds and particles.
     */
    PLAYBACK_RECORD_CATCH_UP = 1u << 0,
    /* Delivered from a chunk boundary state baseline snapshot or late-join state catch-up. */
    PLAYBACK_RECORD_BASELINE = 1u << 1,
} PlaybackRecordFlags;

/*
 * Single mod-data record delivered to PlaybackRecordFn during replay.
 * The struct and its data buffer are borrowed and valid only for the duration of the callback;
 * copy the payload bytes if they must outlive the callback.
 */
typedef struct PlaybackRecord {
    /* Size of this struct in bytes (>= sizeof(PlaybackRecord)). */
    uint32_t structSize;
    /* Bitmask of PlaybackRecordFlags. */
    uint32_t flags;
    /*
     * 0-based Playback timeline tick (same coordinate space as PlaybackState::currentTick):
     * recorded tick for normal records, chunk start tick for chunk baselines,
     * or last written tick for late-join state catch-up.
     */
    int64_t tick;
    /* Replay-level actor runtime ID, or 0 for world-global records. */
    int64_t actorRuntimeId;
    /* Producer schema version supplied when the channel recorded this payload. */
    uint32_t channelVersion;
    /* Payload byte length in bytes (0..PLAYBACK_MOD_DATA_MAX_RECORD_SIZE). */
    uint32_t size;
    /* Borrowed pointer to payload bytes; may be NULL when size == 0. Valid only during onRecord(). */
    uint8_t const* data;
} PlaybackRecord;

/*
 * Callback invoked by Playback on the client thread to deliver a replayed record.
 * - userData: opaque pointer supplied in PlaybackChannelDesc::userData.
 * - record: borrowed pointer valid only until the callback returns; copy bytes if needed later.
 * - No-unwinding rule: C++ exceptions MUST NOT unwind out of this callback across the C ABI boundary.
 */
typedef void (*PlaybackRecordFn)(void* userData, PlaybackRecord const* record);

/*
 * Callback invoked by Playback on the client thread when previously delivered records no longer apply
 * (replay started, stopped, restarted, or jumped to a new chunk snapshot).
 * - userData: opaque pointer supplied in PlaybackChannelDesc::userData.
 * - No-unwinding rule: C++ exceptions MUST NOT unwind out of this callback across the C ABI boundary.
 */
typedef void (*PlaybackResetFn)(void* userData);

/* Channel registration descriptor passed to PlaybackApiV1::registerChannel(). */
typedef struct PlaybackChannelDesc {
    /* Must be set to sizeof(PlaybackChannelDesc). */
    uint32_t structSize;
    /* Channel kind (PlaybackChannelKind). */
    uint32_t kind;
    /* Producer schema version stamped onto records written through this channel. */
    uint32_t version;
    /* Reserved for future use; must be 0. */
    uint32_t reserved0;
    /*
     * NUL-terminated UTF-8 channel name, 1..PLAYBACK_MOD_DATA_MAX_NAME_LENGTH bytes, unique across active channels.
     * Borrowed for the duration of registerChannel(); Playback copies the name internally.
     */
    char const* name;
    /* Opaque caller pointer passed verbatim to onRecord and onReset. */
    void* userData;
    /* Optional replay record callback (may be NULL for write-only channels). */
    PlaybackRecordFn onRecord;
    /* Optional replay reset callback (may be NULL). */
    PlaybackResetFn onReset;
} PlaybackChannelDesc;

/*
 * Version 1 function table returned by playback_acquire_api(PLAYBACK_API_VERSION).
 * The returned table is owned by Playback and remains valid until Playback unloads.
 */
typedef struct PlaybackApiV1 {
    /* Size of this function table in bytes (>= sizeof(PlaybackApiV1)). */
    uint32_t structSize;
    /* API version implemented by this table (PLAYBACK_API_VERSION). */
    uint32_t apiVersion;

    /*
     * Copies a consistent snapshot of Playback state into outState.
     * - Thread-safe (lock-free seqlock); safe to call from any thread.
     * - If outState->structSize == 0, it is treated as sizeof(PlaybackState).
     * - Copies min(callerSize, sizeof(PlaybackState), playbackSupportedSize) bytes and writes the
     *   actual byte count back into outState->structSize.
     * - Returns false if outState is NULL or outState->structSize is too small to hold the header.
     */
    bool (*getState)(PlaybackState* outState);

    /*
     * Registers a mod data channel. Client thread only.
     * - Validates desc != NULL, desc->structSize >= sizeof(PlaybackChannelDesc), desc->reserved0 == 0,
     *   valid desc->kind, valid UTF-8 desc->name of 1..PLAYBACK_MOD_DATA_MAX_NAME_LENGTH bytes, and
     *   name uniqueness across active channels.
     * - Returns a non-zero channel handle on success, or 0 on invalid/duplicate input.
     * - Late-join behavior: if a PLAYBACK_CHANNEL_STATE channel registers while a replay is active,
     *   Playback synchronously delivers active state entries to desc->onRecord with
     *   PLAYBACK_RECORD_BASELINE | PLAYBACK_RECORD_CATCH_UP while PLAYBACK_STATE_CATCHING_UP is set
     *   before returning the handle.
     * - Ownership: Playback copies desc->name; caller keeps userData alive until unregisterChannel().
     * - Callbacks must not unwind exceptions across the C ABI boundary.
     */
    uint32_t (*registerChannel)(PlaybackChannelDesc const* desc);

    /*
     * Unregisters a previously registered channel handle. Client thread only.
     * - Passing 0 or an unknown handle is a no-op.
     * - After returning, Playback will no longer invoke the channel's callbacks.
     * - Must not be called during process shutdown or after Playback has unloaded.
     */
    void (*unregisterChannel)(uint32_t channelHandle);

    /*
     * Appends a record to the current recorded tick. Client thread only.
     * - actorRuntimeId: live actor runtime ID (Playback remaps the local player to its replay runtime ID),
     *   or 0 for world-global records.
     * - data/size: payload bytes (size <= PLAYBACK_MOD_DATA_MAX_RECORD_SIZE; data may be NULL only when size == 0).
     *   Ownership: Playback copies the buffer before returning.
     * - Multiple writes to the same (channel, actor) within a single tick are all preserved in write order,
     *   while chunk boundary baselines for PLAYBACK_CHANNEL_STATE channels keep the latest payload.
     * - Returns false if not actively recording, recording is paused, handle is invalid, or inputs are invalid.
     */
    bool (*writeRecord)(uint32_t channelHandle, int64_t actorRuntimeId, void const* data, uint32_t size);
} PlaybackApiV1;

/*
 * Single exported C entry point from playback.dll (Windows) / libplayback.so (Android).
 * Thread-safe. Returns a Playback-owned PlaybackApiV1 pointer when requestedVersion == PLAYBACK_API_VERSION,
 * or NULL if the requested version is not supported.
 */
PLAYBACK_API PlaybackApiV1 const* playback_acquire_api(uint32_t requestedVersion);

#ifdef __cplusplus
}
#endif

#endif /* PLAYBACK_ABI_H */
