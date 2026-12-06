// HarmonyOS <ace/xcomponent/native_interface_xcomponent.h> -> guest compat.
//
// Only the entry points the adapter calls are declared, and their shapes are
// taken from the call sites so the port compiles unchanged:
//
//   native_touch.cpp:143  static OH_NativeXComponent_Callback g_callbacks{SurfaceCreated, SurfaceChanged,
//                                                                        SurfaceDestroyed, DispatchTouch};
//   native_touch.cpp:153  OH_NativeXComponent_RegisterCallback(component, &g_callbacks);
//   native_touch.cpp:29   OH_NativeXComponent_ExpectedRateRange range{30, hz, hz};   // min, max, expected
//   native_touch.cpp:30   OH_NativeXComponent_SetExpectedFrameRateRange(component, &range);
//   native_touch.cpp:31   OH_NativeXComponent_RegisterOnFrameCallback(component, DisplayFrame);
//   native_touch.cpp:69   OH_NativeXComponent_GetTouchEvent(component, window, &event)
//   native_touch.cpp:111  OH_NativeXComponent_GetHistoricalPoints(component, window, &count, &history)
//
// The frame callback is `void(OH_NativeXComponent*, uint64_t timestamp, uint64_t targetTimestamp)`.
#pragma once

#include <stdbool.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ArkTS puts the XComponent on the exports object under this name; the adapter
 * looks it up with napi_get_named_property and napi_unwrap. */
#define OH_NATIVE_XCOMPONENT_OBJ "__NATIVE_XCOMPONENT_OBJ__"
#define OH_NATIVE_XCOMPONENT_MAX_TOUCH_POINTS_NUMBER 10

typedef struct OH_NativeXComponent OH_NativeXComponent;

typedef enum {
  OH_NATIVEXCOMPONENT_RESULT_SUCCESS = 0,
  OH_NATIVEXCOMPONENT_RESULT_FAILED = -1,
  OH_NATIVEXCOMPONENT_RESULT_BAD_PARAMETER = -2,
} OH_NativeXComponent_Result;

typedef enum {
  OH_NATIVEXCOMPONENT_DOWN = 0,
  OH_NATIVEXCOMPONENT_UP = 1,
  OH_NATIVEXCOMPONENT_MOVE = 2,
  OH_NATIVEXCOMPONENT_CANCEL = 3,
  OH_NATIVEXCOMPONENT_UNKNOWN = 4,
} OH_NativeXComponent_TouchEventType;

typedef enum {
  OH_NATIVEXCOMPONENT_TOOL_TYPE_UNKNOWN = 0,
  OH_NATIVEXCOMPONENT_TOOL_TYPE_FINGER = 1,
  OH_NATIVEXCOMPONENT_TOOL_TYPE_PEN = 2,
} OH_NativeXComponent_TouchPointToolType;

typedef enum {
  OH_NATIVEXCOMPONENT_SOURCE_TYPE_UNKNOWN = 0,
  OH_NATIVEXCOMPONENT_SOURCE_TYPE_MOUSE = 1,
  OH_NATIVEXCOMPONENT_SOURCE_TYPE_TOUCHSCREEN = 2,
  OH_NATIVEXCOMPONENT_SOURCE_TYPE_TOUCHPAD = 3,
} OH_NativeXComponent_EventSourceType;

typedef enum {
  OH_NATIVEXCOMPONENT_MOUSE_LEFT_BUTTON = 1,
  OH_NATIVEXCOMPONENT_MOUSE_RIGHT_BUTTON = 2,
  OH_NATIVEXCOMPONENT_MOUSE_MIDDLE_BUTTON = 4,
} OH_NativeXComponent_MouseEventButton;

typedef struct {
  int32_t id;
  float screenX, screenY;
  float x, y;
  OH_NativeXComponent_TouchEventType type;
  double size;
  float force;
  int64_t deviceId;
  int64_t timeStamp;
  bool isPressed;
} OH_NativeXComponent_TouchPoint;

typedef struct {
  int32_t id;
  float screenX, screenY;
  float x, y;
  OH_NativeXComponent_TouchEventType type;
  double size;
  float force;
  int64_t deviceId;
  int64_t timeStamp;
  OH_NativeXComponent_TouchPoint touchPoints[OH_NATIVE_XCOMPONENT_MAX_TOUCH_POINTS_NUMBER];
  uint32_t numPoints;
} OH_NativeXComponent_TouchEvent;

#define OH_MAX_TOUCH_POINTS_NUMBER 10U

/* Historical points reuse the touch-point layout; separate type so the adapter's
 * `OH_NativeXComponent_HistoricalPoint *history` stays readable. */
typedef struct {
  int32_t id;
  float screenX, screenY;
  float x, y;
  OH_NativeXComponent_TouchEventType type;
  double size;
  float force;
  int64_t deviceId;
  int64_t timeStamp;
} OH_NativeXComponent_HistoricalPoint;

typedef struct {
  int32_t action;
  int32_t button;
  float x, y;
  float screenX, screenY;
  int64_t timeStamp;
} OH_NativeXComponent_MouseEvent;

/* The four callbacks the adapter aggregates in native_touch.cpp:143, in source order. */
typedef struct OH_NativeXComponent_Callback_Struct {
  void (*OnSurfaceCreated)(OH_NativeXComponent *component, void *window);
  void (*OnSurfaceChanged)(OH_NativeXComponent *component, void *window);
  void (*OnSurfaceDestroyed)(OH_NativeXComponent *component, void *window);
  void (*DispatchTouchEvent)(OH_NativeXComponent *component, void *window);
} OH_NativeXComponent_Callback;

typedef struct {
  int32_t min;
  int32_t max;
  int32_t expected;
} OH_NativeXComponent_ExpectedRateRange;

int32_t OH_NativeXComponent_RegisterCallback(OH_NativeXComponent *component, OH_NativeXComponent_Callback *callback);
int32_t OH_NativeXComponent_UnregisterCallback(OH_NativeXComponent *component, OH_NativeXComponent_Callback *callback);
int32_t OH_NativeXComponent_RegisterOnFrameCallback(OH_NativeXComponent *component,
                                                   void (*callback)(OH_NativeXComponent *component,
                                                                    uint64_t timestamp, uint64_t targetTimestamp));
int32_t OH_NativeXComponent_UnregisterOnFrameCallback(OH_NativeXComponent *component);
int32_t OH_NativeXComponent_SetExpectedFrameRateRange(OH_NativeXComponent *component,
                                                      OH_NativeXComponent_ExpectedRateRange *range);
int32_t OH_NativeXComponent_GetXComponentId(OH_NativeXComponent *component, char *id, uint64_t *size);
int32_t OH_NativeXComponent_GetXComponentSize(OH_NativeXComponent *component, const void *window, uint64_t *width,
                                              uint64_t *height);
int32_t OH_NativeXComponent_GetXComponentOffset(OH_NativeXComponent *component, const void *window, double *x,
                                                double *y);
int32_t OH_NativeXComponent_GetTouchEvent(OH_NativeXComponent *component, const void *window,
                                          OH_NativeXComponent_TouchEvent *touchEvent);
int32_t OH_NativeXComponent_GetTouchPointToolType(OH_NativeXComponent *component, uint32_t pointIndex,
                                                  OH_NativeXComponent_TouchPointToolType *toolType);
int32_t OH_NativeXComponent_GetTouchPointTiltX(OH_NativeXComponent *component, uint32_t pointIndex, float *tiltX);
int32_t OH_NativeXComponent_GetTouchPointTiltY(OH_NativeXComponent *component, uint32_t pointIndex, float *tiltY);
int32_t OH_NativeXComponent_GetHistoricalPoints(OH_NativeXComponent *component, const void *window,
                                                int32_t *size, OH_NativeXComponent_HistoricalPoint **historicalPoints);
int32_t OH_NativeXComponent_GetMouseEvent(OH_NativeXComponent *component, const void *window,
                                          OH_NativeXComponent_MouseEvent *mouseEvent);
int32_t OH_NativeXComponent_RegisterMouseEventCallback(OH_NativeXComponent *component,
                                                       void (*callback)(OH_NativeXComponent *component, void *window));
int32_t OH_NativeXComponent_RegisterFocusEventCallback(OH_NativeXComponent *component,
                                                       void (*callback)(OH_NativeXComponent *component, void *window));
int32_t OH_NativeXComponent_RegisterKeyEventCallback(OH_NativeXComponent *component,
                                                     void (*callback)(OH_NativeXComponent *component, void *window));

#ifdef __cplusplus
}  // extern "C"
#endif
