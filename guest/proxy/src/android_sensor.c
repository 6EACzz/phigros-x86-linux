// ASensorManager & friends -- a device with no motion sensors.
//
// The port has a keyboard, a mouse (through phx.input.*) and a Wayland surface;
// there is no accelerometer, gyroscope, magnetometer or light sensor, and pretending
// otherwise would put Unity's sensor-driven code paths (gyro aiming, tilt steering)
// into a state where they believe they are reading a device that never reports.
// So the sensor list is empty, getDefaultSensor returns NULL for every type, and
// enabling a sensor fails with -EINVAL -- exactly what a phone without that sensor
// does.
//
// The manager and the event queue are still real objects: Unity creates an event
// queue and registers it with a looper before asking whether there are sensors, and
// a NULL there would crash.  The queue holds no events, so hasEvents answers 0 and
// getEvents returns 0 -- the looper simply never fires for it.

#include <errno.h>
#include <stdbool.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>

#include <android/looper.h>
#include <android/hardware_buffer.h>
#include <android/sensor.h>

#include "phx_proxy_common.h"

// Opaque handles.  ASensorManager is a singleton with no state; the event queue only
// needs to exist so that destroyEventQueue() has something to free.
struct ASensorManager {
  int reserved;
};

struct ASensorEventQueue {
  int reserved;
};

// An empty sensor list.  Android's contract is a NULL-terminated array of
// ASensorRef, so a one-element array holding NULL is both valid and empty.
static struct ASensorManager gSensorManager;
static ASensorRef const gNoSensors[1] = {NULL};

ASensorManager *ASensorManager_getInstance(void) { return &gSensorManager; }

ASensorManager *ASensorManager_getInstanceForPackage(const char *packageName) {
  (void)packageName;
  return &gSensorManager;
}

int ASensorManager_getSensorList(ASensorManager *manager, ASensorList *list) {
  (void)manager;
  if (list) *list = gNoSensors;
  return 0;  // the number of sensors
}

ASensorRef ASensorManager_getDefaultSensor(ASensorManager *manager, int type) {
  (void)manager;
  (void)type;
  return NULL;
}

ASensorRef ASensorManager_getDefaultSensorEx(ASensorManager *manager, int type, bool wakeUp) {
  (void)manager;
  (void)type;
  (void)wakeUp;
  return NULL;
}

ssize_t ASensorManager_getDynamicSensorList(ASensorManager *manager, ASensorList *list) {
  (void)manager;
  if (list) *list = gNoSensors;
  return 0;
}

ASensorEventQueue *ASensorManager_createEventQueue(ASensorManager *manager, ALooper *looper,
                                                   int ident, ALooper_callbackFunc callback,
                                                   void *data) {
  (void)manager;
  (void)looper;
  (void)ident;
  (void)callback;
  (void)data;
  // The queue is never enqueued on the looper: it has no fd to wait on and no
  // events to deliver.  Returning a live object keeps the create/destroy pairing
  // in the caller balanced.
  ASensorEventQueue *queue = (ASensorEventQueue *)calloc(1, sizeof(*queue));
  if (!queue) phx_proxy_log("libandroid: out of memory creating an ASensorEventQueue");
  return queue;
}

int ASensorManager_destroyEventQueue(ASensorManager *manager, ASensorEventQueue *queue) {
  (void)manager;
  free(queue);
  return 0;
}

// Direct channels (API 26+) are the hardware-buffer transport for high-rate
// sensors; with no sensors there is nothing to connect, so every one fails.
int ASensorManager_createSharedMemoryDirectChannel(ASensorManager *manager, int fd, size_t size) {
  (void)manager;
  (void)fd;
  (void)size;
  return -EINVAL;
}

int ASensorManager_createHardwareBufferDirectChannel(ASensorManager *manager,
                                                     const AHardwareBuffer *buffer, size_t size) {
  (void)manager;
  (void)buffer;
  (void)size;
  return -EINVAL;
}

void ASensorManager_destroyDirectChannel(ASensorManager *manager, int channelId) {
  (void)manager;
  (void)channelId;
}

int ASensorManager_configureDirectReport(ASensorManager *manager, ASensor const *sensor,
                                         int channelId, int rate) {
  (void)manager;
  (void)sensor;
  (void)channelId;
  (void)rate;
  return -EINVAL;
}

int ASensorEventQueue_enableSensor(ASensorEventQueue *queue, ASensor const *sensor) {
  (void)queue;
  (void)sensor;
  return -EINVAL;
}

int ASensorEventQueue_disableSensor(ASensorEventQueue *queue, ASensor const *sensor) {
  (void)queue;
  (void)sensor;
  // Disabling a sensor that was never enabled is a no-op on Android, not an error.
  return 0;
}

int ASensorEventQueue_setEventRate(ASensorEventQueue *queue, ASensor const *sensor,
                                   int32_t samplingPeriodUs) {
  (void)queue;
  (void)sensor;
  (void)samplingPeriodUs;
  return -EINVAL;
}

int ASensorEventQueue_registerSensor(ASensorEventQueue *queue, ASensor const *sensor,
                                     int32_t samplingPeriodUs, int64_t maxBatchReportLatencyUs) {
  (void)queue;
  (void)sensor;
  (void)samplingPeriodUs;
  (void)maxBatchReportLatencyUs;
  return -EINVAL;
}

int ASensorEventQueue_requestAdditionalInfoEvents(ASensorEventQueue *queue, bool enable) {
  (void)queue;
  (void)enable;
  return -EINVAL;
}

int ASensorEventQueue_hasEvents(ASensorEventQueue *queue) {
  (void)queue;
  return 0;
}

ssize_t ASensorEventQueue_getEvents(ASensorEventQueue *queue, ASensorEvent *events, size_t count) {
  (void)queue;
  (void)events;
  (void)count;
  return 0;
}

// --- ASensor accessors -------------------------------------------------------
// These are reached through a sensor handle the manager never hands out, so they
// only have to be safe and return the "unknown sensor" values.

const char *ASensor_getName(ASensor const *sensor) {
  (void)sensor;
  return "";
}

const char *ASensor_getStringType(ASensor const *sensor) {
  (void)sensor;
  return "";
}

const char *ASensor_getVendor(ASensor const *sensor) {
  (void)sensor;
  return "";
}

int ASensor_getType(ASensor const *sensor) {
  (void)sensor;
  return -1;
}

float ASensor_getResolution(ASensor const *sensor) {
  (void)sensor;
  return 0.0f;
}

int ASensor_getMinDelay(ASensor const *sensor) {
  (void)sensor;
  return 0;
}

int ASensor_getFifoMaxEventCount(ASensor const *sensor) {
  (void)sensor;
  return 0;
}

int ASensor_getFifoReservedEventCount(ASensor const *sensor) {
  (void)sensor;
  return 0;
}

int ASensor_getHandle(ASensor const *sensor) {
  (void)sensor;
  return -1;
}

int ASensor_getReportingMode(ASensor const *sensor) {
  (void)sensor;
  // AREPORT_POLLING == 0 is the honest answer for "there is no sensor".
  return 0;
}

int ASensor_getHighestDirectReportRateLevel(ASensor const *sensor) {
  (void)sensor;
  return 0;
}

bool ASensor_isDirectChannelTypeSupported(ASensor const *sensor, int channelType) {
  (void)sensor;
  (void)channelType;
  return false;
}

bool ASensor_isWakeUpSensor(ASensor const *sensor) {
  (void)sensor;
  return false;
}
