// ALooper -- epoll plus an eventfd, exactly as libutils builds it.
//
// A looper is pure guest-side machinery: no hostcall is involved, because the fds
// it waits on are guest fds and the host already implements epoll/eventfd
// (host/src/sys_ipc.cpp).  What has to match Android is the *semantics*:
//
//   ALooper_prepare() is per-thread and idempotent (a pthread_key),
//   pollOnce returns an ident, ALOOPER_POLL_WAKE, _CALLBACK, _TIMEOUT or _ERROR,
//   a callback returning 0 unregisters its fd,
//   pollAll keeps draining callbacks until the deadline instead of returning after
//     the first one (that is the documented difference between the two calls).
//
// The struct layout is private; the handle is only ever passed back to these
// functions.

#include <errno.h>
#include <pthread.h>
#include <stdint.h>
#include <stdlib.h>
#include <string.h>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <time.h>
#include <unistd.h>

#include <android/looper.h>

#include "phx_proxy_common.h"

struct looper_entry {
  int fd;
  int ident;
  int events;
  ALooper_callbackFunc callback;
  void *data;
};

struct ALooper {
  int epoll_fd;
  int wake_fd;
  int refs;
  int allow_non_callbacks;
  pthread_mutex_t lock;
  struct looper_entry *entries;
  int count;
  int capacity;
};

static pthread_key_t gLooperKey;
static pthread_once_t gLooperOnce = PTHREAD_ONCE_INIT;

static void looper_key_init(void) { pthread_key_create(&gLooperKey, NULL); }

static ALooper *looper_new(int allow_non_callbacks) {
  ALooper *l = (ALooper *)calloc(1, sizeof(*l));
  if (!l) return NULL;
  l->epoll_fd = epoll_create1(EPOLL_CLOEXEC);
  l->wake_fd = eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC);
  if (l->epoll_fd < 0 || l->wake_fd < 0) {
    if (l->epoll_fd >= 0) close(l->epoll_fd);
    if (l->wake_fd >= 0) close(l->wake_fd);
    free(l);
    return NULL;
  }
  l->refs = 1;
  l->allow_non_callbacks = allow_non_callbacks;
  pthread_mutex_init(&l->lock, NULL);
  struct epoll_event ev;
  memset(&ev, 0, sizeof(ev));
  ev.events = EPOLLIN;
  ev.data.fd = l->wake_fd;
  epoll_ctl(l->epoll_fd, EPOLL_CTL_ADD, l->wake_fd, &ev);
  return l;
}

ALooper *ALooper_forThread(void) {
  pthread_once(&gLooperOnce, looper_key_init);
  return (ALooper *)pthread_getspecific(gLooperKey);
}

ALooper *ALooper_prepare(int opts) {
  ALooper *l = ALooper_forThread();
  if (l) {
    // A second prepare must not create a second looper: the caller then polls the
    // one its earlier registrations live on.
    if (opts & ALOOPER_PREPARE_ALLOW_NON_CALLBACKS) l->allow_non_callbacks = 1;
    return l;
  }
  l = looper_new(opts & ALOOPER_PREPARE_ALLOW_NON_CALLBACKS);
  if (l) pthread_setspecific(gLooperKey, l);
  return l;
}

void ALooper_acquire(ALooper *looper) {
  if (!looper) return;
  __atomic_add_fetch(&looper->refs, 1, __ATOMIC_RELAXED);
}

void ALooper_release(ALooper *looper) {
  if (!looper) return;
  // The looper stays reachable through the thread key even at refcount 0: freeing
  // it while the owning thread still polls would be a use-after-free, and the
  // owning thread is the only one that can safely retire it (process exit).
  if (__atomic_sub_fetch(&looper->refs, 1, __ATOMIC_ACQ_REL) == 0) {
    phx_proxy_log("libandroid: looper %p refcount reached 0 (kept alive for its thread)", looper);
  }
}

void ALooper_wake(ALooper *looper) {
  if (!looper || looper->wake_fd < 0) return;
  uint64_t one = 1;
  while (write(looper->wake_fd, &one, sizeof(one)) < 0 && errno == EINTR) {
  }
}

static uint32_t to_epoll(int events) {
  uint32_t e = 0;
  if (events & ALOOPER_EVENT_INPUT) e |= EPOLLIN;
  if (events & ALOOPER_EVENT_OUTPUT) e |= EPOLLOUT;
  // ERROR/HANGUP/INVALID are always reported by epoll; Android ignores the request.
  return e;
}

static int from_epoll(uint32_t e) {
  int events = 0;
  if (e & EPOLLIN) events |= ALOOPER_EVENT_INPUT;
  if (e & EPOLLOUT) events |= ALOOPER_EVENT_OUTPUT;
  if (e & EPOLLERR) events |= ALOOPER_EVENT_ERROR;
  if (e & EPOLLHUP) events |= ALOOPER_EVENT_HANGUP;
  return events;
}

int ALooper_addFd(ALooper *looper, int fd, int ident, int events, ALooper_callbackFunc callback,
                  void *data) {
  if (!looper || fd < 0) return -1;
  // Android's rule: a callback implies ident == ALOOPER_POLL_CALLBACK, and an
  // ident-less registration is only allowed when the looper opted in.
  if (callback) {
    ident = ALOOPER_POLL_CALLBACK;
  } else if (ident < 0 && !looper->allow_non_callbacks) {
    return -1;
  }

  pthread_mutex_lock(&looper->lock);
  struct epoll_event ev;
  memset(&ev, 0, sizeof(ev));
  ev.events = to_epoll(events);
  ev.data.fd = fd;

  int slot = -1;
  for (int i = 0; i < looper->count; ++i) {
    if (looper->entries[i].fd == fd) {
      slot = i;
      break;
    }
  }
  if (slot < 0) {
    if (looper->count == looper->capacity) {
      int capacity = looper->capacity ? looper->capacity * 2 : 8;
      struct looper_entry *grown =
          (struct looper_entry *)realloc(looper->entries, sizeof(*grown) * (size_t)capacity);
      if (!grown) {
        pthread_mutex_unlock(&looper->lock);
        return -1;
      }
      looper->entries = grown;
      looper->capacity = capacity;
    }
    slot = looper->count++;
    if (epoll_ctl(looper->epoll_fd, EPOLL_CTL_ADD, fd, &ev) < 0) {
      looper->count--;
      pthread_mutex_unlock(&looper->lock);
      return -1;
    }
  } else if (epoll_ctl(looper->epoll_fd, EPOLL_CTL_MOD, fd, &ev) < 0) {
    pthread_mutex_unlock(&looper->lock);
    return -1;
  }
  looper->entries[slot].fd = fd;
  looper->entries[slot].ident = ident;
  looper->entries[slot].events = events;
  looper->entries[slot].callback = callback;
  looper->entries[slot].data = data;
  pthread_mutex_unlock(&looper->lock);
  return 1;
}

int ALooper_removeFd(ALooper *looper, int fd) {
  if (!looper) return 0;
  pthread_mutex_lock(&looper->lock);
  int removed = 0;
  for (int i = 0; i < looper->count; ++i) {
    if (looper->entries[i].fd == fd) {
      looper->entries[i] = looper->entries[--looper->count];
      epoll_ctl(looper->epoll_fd, EPOLL_CTL_DEL, fd, NULL);
      removed = 1;
      break;
    }
  }
  pthread_mutex_unlock(&looper->lock);
  return removed;
}

static int find_entry(ALooper *looper, int fd, struct looper_entry *out) {
  pthread_mutex_lock(&looper->lock);
  int found = 0;
  for (int i = 0; i < looper->count; ++i) {
    if (looper->entries[i].fd == fd) {
      *out = looper->entries[i];
      found = 1;
      break;
    }
  }
  pthread_mutex_unlock(&looper->lock);
  return found;
}

static int64_t now_ms(void) {
  struct timespec ts;
  clock_gettime(CLOCK_MONOTONIC, &ts);
  return (int64_t)ts.tv_sec * 1000 + ts.tv_nsec / 1000000;
}

// One epoll wait.  Callbacks are run inline, which is what Android does too.
static int poll_once(ALooper *looper, int timeout_ms, int *out_fd, int *out_events,
                     void **out_data) {
  struct epoll_event events[16];
  int n = epoll_wait(looper->epoll_fd, events, 16, timeout_ms);
  if (n < 0) return errno == EINTR ? ALOOPER_POLL_WAKE : ALOOPER_POLL_ERROR;
  if (n == 0) return ALOOPER_POLL_TIMEOUT;

  int result = ALOOPER_POLL_WAKE;
  int ran_callback = 0;
  for (int i = 0; i < n; ++i) {
    int fd = events[i].data.fd;
    if (fd == looper->wake_fd) {
      uint64_t value;
      // Drain fully: a half-drained eventfd would make the next poll spin.
      while (read(looper->wake_fd, &value, sizeof(value)) > 0) {
      }
      continue;
    }
    struct looper_entry e;
    if (!find_entry(looper, fd, &e)) continue;
    int ev = from_epoll(events[i].events);
    if (e.callback) {
      if (e.callback(fd, ev, e.data) == 0) ALooper_removeFd(looper, fd);
      ran_callback = 1;
    } else if (result == ALOOPER_POLL_WAKE) {
      if (out_fd) *out_fd = fd;
      if (out_events) *out_events = ev;
      if (out_data) *out_data = e.data;
      result = e.ident;
    }
  }
  if (result == ALOOPER_POLL_WAKE && ran_callback) return ALOOPER_POLL_CALLBACK;
  return result;
}

int ALooper_pollOnce(int timeoutMillis, int *outFd, int *outEvents, void **outData) {
  ALooper *looper = ALooper_forThread();
  if (!looper) {
    // Android returns POLL_ERROR from a thread with no looper; callers that did
    // not prepare one (Unity's input thread does) then fall back to their own wait.
    phx_proxy_log("libandroid: ALooper_pollOnce with no looper on this thread");
    return ALOOPER_POLL_ERROR;
  }
  return poll_once(looper, timeoutMillis, outFd, outEvents, outData);
}

int ALooper_pollAll(int timeoutMillis, int *outFd, int *outEvents, void **outData) {
  ALooper *looper = ALooper_forThread();
  if (!looper) return ALOOPER_POLL_ERROR;

  const int infinite = timeoutMillis < 0;
  const int64_t deadline = infinite ? 0 : now_ms() + timeoutMillis;
  for (;;) {
    int left = timeoutMillis;
    if (!infinite) {
      int64_t remaining = deadline - now_ms();
      left = remaining > 0 ? (int)remaining : 0;
    }
    int r = poll_once(looper, left, outFd, outEvents, outData);
    if (r != ALOOPER_POLL_CALLBACK) return r;
    // Callbacks do not end pollAll (that is the whole difference from pollOnce),
    // but a zero timeout must not loop.
    if (timeoutMillis == 0) return ALOOPER_POLL_CALLBACK;
    if (!infinite && now_ms() >= deadline) return ALOOPER_POLL_TIMEOUT;
  }
}
