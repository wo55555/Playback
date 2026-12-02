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

#define PLAYBACK_API_VERSION              1u
#define PLAYBACK_MOD_DATA_MAX_NAME_LENGTH 64u
#define PLAYBACK_MOD_DATA_MAX_RECORD_SIZE 16384u

#ifdef __cplusplus
extern "C" {
#endif

typedef enum PlaybackStateFlags {
    PLAYBACK_STATE_NONE             = 0u,
    PLAYBACK_STATE_RECORDING        = 1u << 0,
    PLAYBACK_STATE_RECORDING_PAUSED = 1u << 1,
    PLAYBACK_STATE_REPLAY_ACTIVE    = 1u << 2,
    PLAYBACK_STATE_REPLAY_PAUSED    = 1u << 3,
    PLAYBACK_STATE_EXPORTING        = 1u << 4,
    PLAYBACK_STATE_PREVIEWING       = 1u << 5,
    PLAYBACK_STATE_SHOW_MOD_HUD     = 1u << 6,
    PLAYBACK_STATE_HIDE_HUD_ACTIVE  = 1u << 7,
    PLAYBACK_STATE_HAS_TICK_ALPHA   = 1u << 8,
    PLAYBACK_STATE_CATCHING_UP      = 1u << 9,
} PlaybackStateFlags;

typedef enum PlaybackCameraMode {
    PLAYBACK_CAMERA_NONE         = 0u,
    PLAYBACK_CAMERA_FREECAM      = 1u,
    PLAYBACK_CAMERA_FIRST_PERSON = 2u,
    PLAYBACK_CAMERA_THIRD_PERSON = 3u,
} PlaybackCameraMode;

typedef struct PlaybackState {
    uint32_t structSize;
    uint32_t apiVersion;
    uint32_t flags;             /* Bitmask of PlaybackStateFlags */
    uint32_t cameraMode;        /* PlaybackCameraMode */
    int32_t  playheadTick;      /* Editor playhead tick (0 when not in replay) */
    int32_t  totalTicks;        /* Total recorded ticks (0 when not in replay) */
    float    replaySpeed;       /* Effective replay speed multiplier */
    float    tickAlpha;         /* Sub-tick interpolation fraction in [0, 1); valid when HAS_TICK_ALPHA */
    double   replayTimeSeconds; /* Playhead time in seconds */
    int64_t  worldTick;         /* World simulation tick paired with tickAlpha */
    int64_t  followedActorRuntimeId;
    int64_t  recordedPlayerRuntimeId;
    uint64_t seekGeneration;    /* Monotonically incremented on seek, restart, or replay exit */
} PlaybackState;

typedef enum PlaybackChannelKind {
    /* Latest payload per (channel, actor) is snapshotted at every replay chunk boundary and replayed on late join. */
    PLAYBACK_CHANNEL_STATE = 0u,
    /* Edge-triggered one-shot events; never snapshotted at chunk boundaries. */
    PLAYBACK_CHANNEL_EVENT = 1u,
} PlaybackChannelKind;

typedef enum PlaybackRecordFlags {
    PLAYBACK_RECORD_NONE     = 0u,
    /* Replayed while fast-forwarding to a seek target; skip one-shot effects such as sounds and particles. */
    PLAYBACK_RECORD_CATCH_UP = 1u << 0,
    /* Delivered from a chunk boundary state baseline snapshot (or late-join state catch-up). */
    PLAYBACK_RECORD_BASELINE = 1u << 1,
} PlaybackRecordFlags;

typedef struct PlaybackRecord {
    uint32_t       structSize;
    uint32_t       flags;          /* Bitmask of PlaybackRecordFlags */
    int64_t        tick;           /* Recorded world tick (or chunk start tick for baselines) */
    int64_t        actorRuntimeId; /* Replay-level runtime id; 0 for world-global records */
    uint32_t       channelVersion; /* Producer schema version */
    uint32_t       size;           /* Payload byte length */
    uint8_t const* data;           /* Payload pointer (may be NULL when size == 0) */
} PlaybackRecord;

typedef void (*PlaybackRecordFn)(void* userData, PlaybackRecord const* record);
/* Previously delivered records no longer apply: replay started, stopped, or jumped to a new chunk snapshot. */
typedef void (*PlaybackResetFn)(void* userData);

typedef struct PlaybackChannelDesc {
    uint32_t         structSize;
    uint32_t         kind;      /* PlaybackChannelKind */
    uint32_t         version;   /* Producer schema version */
    uint32_t         reserved0; /* Must be 0 */
    char const*      name;      /* UTF-8, 1..PLAYBACK_MOD_DATA_MAX_NAME_LENGTH bytes */
    void*            userData;
    PlaybackRecordFn onRecord;
    PlaybackResetFn  onReset;
} PlaybackChannelDesc;

/* Single-entry function table returned by playback_acquire_api(PLAYBACK_API_VERSION). */
typedef struct PlaybackApiV1 {
    uint32_t structSize;
    uint32_t apiVersion;
    /* Copies up to outState->structSize bytes of current Playback state. Thread-safe (lock-free seqlock). */
    bool (*getState)(PlaybackState* outState);
    /* Registers a mod data channel (client thread). Returns a non-zero handle, or 0 on invalid/duplicate input. */
    uint32_t (*registerChannel)(PlaybackChannelDesc const* desc);
    /* Unregisters a previously registered channel handle (client thread). */
    void (*unregisterChannel)(uint32_t channelHandle);
    /* Appends a record to the current recorded tick (client thread). Pass live actor runtime id, or 0. */
    bool (*writeRecord)(uint32_t channelHandle, int64_t actorRuntimeId, void const* data, uint32_t size);
} PlaybackApiV1;

/* Single exported entry point from playback.dll (Windows) / libplayback.so (Android). */
PLAYBACK_API PlaybackApiV1 const* playback_acquire_api(uint32_t requestedVersion);

#ifdef __cplusplus
}
#endif

#endif /* PLAYBACK_ABI_H */
