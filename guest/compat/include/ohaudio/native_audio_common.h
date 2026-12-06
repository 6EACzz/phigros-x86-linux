// HarmonyOS <ohaudio/native_audio_common.h> -> Linux/x86_64 guest compat.
//
// The enums the adapter's audio backends pass around.  Values follow the
// HarmonyOS NDK ordering, which fmod_audio_host.cpp / android_sles_audio.cpp
// depend on only for round-tripping through this shim.
#pragma once

#ifdef __cplusplus
extern "C" {
#endif

typedef enum {
  AUDIOSTREAM_TYPE_INVALID = 0,
  AUDIOSTREAM_TYPE_RENDERER = 1,
  AUDIOSTREAM_TYPE_CAPTURER = 2,
} OH_AudioStream_Type;

typedef enum {
  AUDIOSTREAM_SAMPLE_U8 = 0,
  AUDIOSTREAM_SAMPLE_S16LE = 1,
  AUDIOSTREAM_SAMPLE_S24LE = 2,
  AUDIOSTREAM_SAMPLE_S32LE = 3,
  AUDIOSTREAM_SAMPLE_F32LE = 4,
} OH_AudioStream_SampleFormat;

typedef enum {
  AUDIOSTREAM_ENCODING_TYPE_RAW = 0,
  AUDIOSTREAM_ENCODING_TYPE_AUDIOVIVID = 1,
} OH_AudioStream_EncodingType;

typedef enum {
  AUDIOSTREAM_LATENCY_MODE_NORMAL = 0,
  AUDIOSTREAM_LATENCY_MODE_FAST = 1,
} OH_AudioStream_LatencyMode;

typedef enum {
  AUDIOSTREAM_USAGE_UNKNOWN = 0,
  AUDIOSTREAM_USAGE_MUSIC = 1,
  AUDIOSTREAM_USAGE_VOICE_COMMUNICATION = 2,
  AUDIOSTREAM_USAGE_VOICE_ASSISTANT = 3,
  AUDIOSTREAM_USAGE_ALARM = 4,
  AUDIOSTREAM_USAGE_VOICE_MESSAGE = 5,
  AUDIOSTREAM_USAGE_RINGTONE = 6,
  AUDIOSTREAM_USAGE_NOTIFICATION = 7,
  AUDIOSTREAM_USAGE_ACCESSIBILITY = 8,
  AUDIOSTREAM_USAGE_MOVIE = 9,
  AUDIOSTREAM_USAGE_GAME = 10,
  AUDIOSTREAM_USAGE_AUDIOBOOK = 11,
  AUDIOSTREAM_USAGE_NAVIGATION = 12,
} OH_AudioStream_Usage;

typedef enum {
  AUDIOSTREAM_SOURCE_TYPE_INVALID = -1,
  AUDIOSTREAM_SOURCE_TYPE_MIC = 0,
  AUDIOSTREAM_SOURCE_TYPE_VOICE_RECOGNITION = 1,
  AUDIOSTREAM_SOURCE_TYPE_VOICE_COMMUNICATION = 7,
} OH_AudioStream_SourceType;

typedef enum {
  AUDIOSTREAM_SUCCESS = 0,
  AUDIOSTREAM_ERROR_INVALID_PARAM = 1,
  AUDIOSTREAM_ERROR_ILLEGAL_STATE = 2,
  AUDIOSTREAM_ERROR_SYSTEM = 3,
} OH_AudioStream_Result;

#ifdef __cplusplus
}  // extern "C"
#endif
