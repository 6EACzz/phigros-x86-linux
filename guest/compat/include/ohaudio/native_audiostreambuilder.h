// HarmonyOS <ohaudio/native_audiostream_base.h> + builder/renderer -> guest compat.
//
// The adapter's two audio backends (fmod_audio_host.cpp, android_sles_audio.cpp)
// build a low-latency S16 stereo renderer at 48 kHz and pull PCM from a
// callback:
//
//     OH_AudioStreamBuilder *b = nullptr;
//     OH_AudioStreamBuilder_Create(&b, AUDIOSTREAM_TYPE_RENDERER);
//     OH_AudioRenderer_Callbacks cb{};
//     cb.OH_AudioRenderer_OnWriteData = Write;              // int32_t(renderer, user, data, bytes)
//     OH_AudioStreamBuilder_SetSamplingRate(b, 48000);
//     OH_AudioStreamBuilder_SetChannelCount(b, 2);
//     OH_AudioStreamBuilder_SetSampleFormat(b, AUDIOSTREAM_SAMPLE_S16LE);
//     OH_AudioStreamBuilder_SetEncodingType(b, AUDIOSTREAM_ENCODING_TYPE_RAW);
//     OH_AudioStreamBuilder_SetLatencyMode(b, AUDIOSTREAM_LATENCY_MODE_FAST);
//     OH_AudioStreamBuilder_SetRendererInfo(b, AUDIOSTREAM_USAGE_GAME);
//     OH_AudioStreamBuilder_SetFrameSizeInCallback(b, 192);
//     OH_AudioStreamBuilder_SetRendererCallback(b, cb, user);
//     OH_AudioStreamBuilder_GenerateRenderer(b, &renderer);
//     OH_AudioStreamBuilder_Destroy(b);
//     OH_AudioRenderer_Start(renderer);   // ... _Stop, _Release
//
// Note that OH_AudioRenderer_Callbacks is filled with designated/struct-member
// assignment on the *callback field name*, and that the user pointer travels
// separately through SetRendererCallback, not through the struct.
#pragma once

#include <stdint.h>

#include "ohaudio/native_audio_common.h"

#ifdef __cplusplus
extern "C" {
#endif

typedef struct OH_AudioStreamBuilder OH_AudioStreamBuilder;
typedef struct OH_AudioRenderer OH_AudioRenderer;
typedef struct OH_AudioCapturer OH_AudioCapturer;
typedef struct OH_AudioStreamManager OH_AudioStreamManager;

// Callback tables.  HarmonyOS declares all four slots; the adapter only uses
// OnWriteData and (in future) the error/interrupt ones, so the others are
// present to keep the aggregate initialisation `OH_AudioRenderer_Callbacks cb{}`
// layout-compatible.
typedef struct OH_AudioRenderer_Callbacks_Struct {
  int32_t (*OH_AudioRenderer_OnWriteData)(OH_AudioRenderer *renderer, void *userData, void *buffer, int32_t length);
  int32_t (*OH_AudioRenderer_OnStreamEvent)(OH_AudioRenderer *renderer, void *userData, int32_t event);
  int32_t (*OH_AudioRenderer_OnInterruptEvent)(OH_AudioRenderer *renderer, void *userData, int32_t hint);
  int32_t (*OH_AudioRenderer_OnError)(OH_AudioRenderer *renderer, void *userData, int32_t error);
} OH_AudioRenderer_Callbacks;

typedef struct OH_AudioCapturer_Callbacks_Struct {
  int32_t (*OH_AudioCapturer_OnReadData)(OH_AudioCapturer *capturer, void *userData, void *buffer, int32_t length);
  int32_t (*OH_AudioCapturer_OnStreamEvent)(OH_AudioCapturer *capturer, void *userData, int32_t event);
  int32_t (*OH_AudioCapturer_OnInterruptEvent)(OH_AudioCapturer *capturer, void *userData, int32_t hint);
  int32_t (*OH_AudioCapturer_OnError)(OH_AudioCapturer *capturer, void *userData, int32_t error);
} OH_AudioCapturer_Callbacks;

typedef struct OH_AudioRenderer_OutputDeviceChangeCallback_Struct {
  void (*OH_AudioRenderer_OnOutputDeviceChange)(OH_AudioRenderer *renderer, void *userData, int32_t reason,
                                                int64_t deviceId);
} OH_AudioRenderer_OutputDeviceChangeCallback;

/* Builder */
OH_AudioStream_Result OH_AudioStreamBuilder_Create(OH_AudioStreamBuilder **builder, OH_AudioStream_Type type);
OH_AudioStream_Result OH_AudioStreamBuilder_Destroy(OH_AudioStreamBuilder *builder);
OH_AudioStream_Result OH_AudioStreamBuilder_SetSamplingRate(OH_AudioStreamBuilder *builder, int32_t rate);
OH_AudioStream_Result OH_AudioStreamBuilder_SetChannelCount(OH_AudioStreamBuilder *builder, int32_t channelCount);
OH_AudioStream_Result OH_AudioStreamBuilder_SetSampleFormat(OH_AudioStreamBuilder *builder,
                                                            OH_AudioStream_SampleFormat format);
OH_AudioStream_Result OH_AudioStreamBuilder_SetEncodingType(OH_AudioStreamBuilder *builder,
                                                           OH_AudioStream_EncodingType encodingType);
OH_AudioStream_Result OH_AudioStreamBuilder_SetLatencyMode(OH_AudioStreamBuilder *builder,
                                                           OH_AudioStream_LatencyMode latencyMode);
OH_AudioStream_Result OH_AudioStreamBuilder_SetRendererInfo(OH_AudioStreamBuilder *builder,
                                                            OH_AudioStream_Usage usage);
OH_AudioStream_Result OH_AudioStreamBuilder_SetCapturerInfo(OH_AudioStreamBuilder *builder,
                                                            OH_AudioStream_SourceType source);
OH_AudioStream_Result OH_AudioStreamBuilder_SetFrameSizeInCallback(OH_AudioStreamBuilder *builder,
                                                                   int32_t frameSize);
OH_AudioStream_Result OH_AudioStreamBuilder_SetRendererCallback(OH_AudioStreamBuilder *builder,
                                                                OH_AudioRenderer_Callbacks callbacks, void *userData);
OH_AudioStream_Result OH_AudioStreamBuilder_SetCapturerCallback(OH_AudioStreamBuilder *builder,
                                                                OH_AudioCapturer_Callbacks callbacks, void *userData);
OH_AudioStream_Result OH_AudioStreamBuilder_SetRendererOutputDeviceChangeCallback(
    OH_AudioStreamBuilder *builder, OH_AudioRenderer_OutputDeviceChangeCallback callback, void *userData);
OH_AudioStream_Result OH_AudioStreamBuilder_GenerateRenderer(OH_AudioStreamBuilder *builder,
                                                             OH_AudioRenderer **renderer);
OH_AudioStream_Result OH_AudioStreamBuilder_GenerateCapturer(OH_AudioStreamBuilder *builder,
                                                             OH_AudioCapturer **capturer);

/* Renderer */
OH_AudioStream_Result OH_AudioRenderer_Start(OH_AudioRenderer *renderer);
OH_AudioStream_Result OH_AudioRenderer_Pause(OH_AudioRenderer *renderer);
OH_AudioStream_Result OH_AudioRenderer_Stop(OH_AudioRenderer *renderer);
OH_AudioStream_Result OH_AudioRenderer_Flush(OH_AudioRenderer *renderer);
OH_AudioStream_Result OH_AudioRenderer_Release(OH_AudioRenderer *renderer);
OH_AudioStream_Result OH_AudioRenderer_GetCurrentState(OH_AudioRenderer *renderer, int32_t *state);
OH_AudioStream_Result OH_AudioRenderer_GetSamplingRate(OH_AudioRenderer *renderer, int32_t *rate);
OH_AudioStream_Result OH_AudioRenderer_GetChannelCount(OH_AudioRenderer *renderer, int32_t *channelCount);
OH_AudioStream_Result OH_AudioRenderer_GetSampleFormat(OH_AudioRenderer *renderer,
                                                        OH_AudioStream_SampleFormat *format);
OH_AudioStream_Result OH_AudioRenderer_GetLatencyMode(OH_AudioRenderer *renderer, OH_AudioStream_LatencyMode *mode);
OH_AudioStream_Result OH_AudioRenderer_GetRendererInfo(OH_AudioRenderer *renderer, OH_AudioStream_Usage *usage);
OH_AudioStream_Result OH_AudioRenderer_GetFrameSizeInCallback(OH_AudioRenderer *renderer, int32_t *frameSize);
OH_AudioStream_Result OH_AudioRenderer_GetTimestamp(OH_AudioRenderer *renderer, int64_t *framePosition,
                                                    int64_t *timestamp);
OH_AudioStream_Result OH_AudioRenderer_GetAudioTimestampInfo(OH_AudioRenderer *renderer, int64_t *framePosition,
                                                             int64_t *timestamp);

#ifdef __cplusplus
}  // extern "C"
#endif
