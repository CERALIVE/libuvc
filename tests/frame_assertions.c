#include "libuvc/libuvc.h"
#include "libuvc/libuvc_internal.h"
#include <errno.h>
#include <stdarg.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

static const char *case_name = "setup";
#define CHECK(expr) do { \
  if (!(expr)) { \
    fprintf(stderr, "%s: CHECK failed at %s:%d: %s\n", case_name, __FILE__, __LINE__, #expr); \
    exit(EXIT_FAILURE); \
  } \
} while (0)

void _uvc_swap_buffers(uvc_stream_handle_t *);
void _uvc_process_payload(uvc_stream_handle_t *, uint8_t *, size_t);
void *_uvc_user_caller(void *);
void *__real_malloc(size_t);
void *__real_calloc(size_t, size_t);
void *__real_realloc(void *, size_t);
void __real_free(void *);
struct libusb_transfer *__real_libusb_alloc_transfer(int);
void __real_libusb_free_transfer(struct libusb_transfer *);
int __real_pthread_create(pthread_t *, const pthread_attr_t *, void *(*)(void *), void *);
int __real_pthread_join(pthread_t, void **);
int __real_pthread_cond_wait(pthread_cond_t *, pthread_mutex_t *);
int __real_pthread_cond_init(pthread_cond_t *, const pthread_condattr_t *);
int __real_pthread_mutex_init(pthread_mutex_t *, const pthread_mutexattr_t *);
int __real_pthread_mutex_lock(pthread_mutex_t *);
int __real_pthread_mutex_unlock(pthread_mutex_t *);
int __real_pthread_cond_broadcast(pthread_cond_t *);

/* The sweeps open thousands of streams; don't log each one's first bad
 * header. header_warning checks the log itself. */
static int mute_library, library_logs;
static FILE *debug_stream;
static FILE *log_destination(FILE *f, const char *format) {
#ifdef LIBUVC_TEST_DEBUG_TRACES
  /* Keep debug traces on the original stderr while capturing warnings. */
  if (debug_stream && f == stderr && !strncmp(format, "[%s:%d", 6))
    f = debug_stream;
#endif
  if (!strncmp(format, "libuvc: ", 8)) {
    ++library_logs;
    if (mute_library)
      return NULL;
  }
  return f;
}

/* Optimized glibc builds can lower fprintf to either checked entry point.
 * Forward the original flag and bypass the wrapper after counting once. */
#if defined(__GLIBC__) && __USE_FORTIFY_LEVEL > 1
int __real___vfprintf_chk(FILE *, int, const char *, va_list);

int __wrap___vfprintf_chk(FILE *f, int flag, const char *format, va_list args) {
  f = log_destination(f, format);
  return f ? __real___vfprintf_chk(f, flag, format, args) : 0;
}

int __wrap___fprintf_chk(FILE *f, int flag, const char *format, ...) {
  va_list args;
  va_start(args, format);
  int n = __wrap___vfprintf_chk(f, flag, format, args);
  va_end(args);
  return n;
}
#endif

int __wrap_fprintf(FILE *f, const char *format, ...) {
  va_list args;
  va_start(args, format);
#if defined(__GLIBC__) && __USE_FORTIFY_LEVEL > 1
  int n = __wrap___vfprintf_chk(f, 0, format, args);
#else
  f = log_destination(f, format);
  int n = f ? vfprintf(f, format, args) : 0;
#endif
  va_end(args);
  return n;
}

static uvc_device_handle_t dev;
static uvc_stream_ctrl_t ctrl = {
  .bFormatIndex = 1, .bFrameIndex = 1,
  .dwMaxVideoFrameSize = 32, .dwMaxPayloadTransferSize = 16
};
static struct libusb_interface interface;
static int fail_alloc, fail_calloc, fail_transfer, fail_submit, fail_thread, fail_sync;
static int fail_companion;
static int submit_refusal = LIBUSB_ERROR_IO; /* what a refused first request returns */
static void *expected_refusal;
static int buffers, transfers, submits, submit_attempts, callbacks, alt, threads;
static int detaches, claims, releases, attaches;
static struct libusb_transfer *pending[2];
static int restarting, cancellations, timeouts, completing;
static int retired; /* slots a terminal completion retired */
static time_t tick;
static unsigned last_signalled; /* picture in the last signal; a start clears it */
static int kept_position; /* the restart under test interrupted a cut payload */

/* uvc_stream_stop() owns cb_mutex when the event thread next asks for it,
 * so its write to running is visible once the lock is granted. */
static uvc_stream_handle_t *stopping;
/* How a slot ends, see gone_rows. */
static void unplug(void);
static void drain_transfers(void);
static uvc_stream_handle_t *stop_at_end; /* A stop takes cb_mutex just before the slot goes. */
static int unplug_after_start; /* at the start's first unlock with a request in flight */
static int stop_completes; /* Cancelled requests complete while a stop waits for them. */
static pthread_barrier_t gate;
static pthread_t contender;
static _Thread_local int pause_before_lock, pause_in_submit;
static int completing_at_stop;

static void rendezvous(void) {
  int rc = pthread_barrier_wait(&gate);
  CHECK(!rc || rc == PTHREAD_BARRIER_SERIAL_THREAD);
}

static void pause_once(int *point) {
  if (*point) {
    *point = 0;
    rendezvous();
    rendezvous();
  }
}

/* Set for a poll that is scheduled late: it was woken, but does not get
 * cb_mutex back before the test's next rendezvous. */
static _Thread_local int wakes_late;
/* uvc_stream_ctrl() meets such a poll. 1: when the camera has the new control,
 * let the poll go on until it is about to copy. 2: let it copy once the old
 * buffer is freed or the resize asks for cb_mutex, whichever comes first.
 * 3, only with wakes_at_lock: the camera has the new control, but let the poll
 * go on only when uvc_stream_ctrl() asks for cb_mutex. */
static int resizing, wakes_at_lock, freed_in_copy;
static void meet_poll(void) {
  resizing = 1;
  rendezvous(); /* The poll gets cb_mutex back. */
  rendezvous(); /* It is about to copy. */
  resizing = 2;
}
static void meet_copy(int freed) {
  resizing = 0;
  freed_in_copy = freed;
  rendezvous();
  if (freed) { /* The poll copies before the new buffer takes the old one's place. */
    CHECK(!__real_pthread_mutex_lock(&dev.streams->cb_mutex));
    CHECK(!__real_pthread_mutex_unlock(&dev.streams->cb_mutex));
  }
}
/* A restart resets the held frame only under cb_mutex: whoever takes the
 * lock must find it as the last unlock left it. */
struct held_view { size_t v[7]; };
static struct held_view held_view(const uvc_stream_handle_t *s) {
  return (struct held_view){{s->hold_seq, s->last_polled_seq, s->hold_bytes,
                             s->meta_hold_bytes, s->hold_pts, s->hold_last_scr,
                             s->lost}};
}
static struct held_view last_unlock;
static int held_written_unlocked;
static int restart_lock(const pthread_mutex_t *m) {
  return restarting && dev.streams && m == &dev.streams->cb_mutex;
}
static void watch_restart(const uvc_stream_handle_t *s) {
  last_unlock = held_view(s);
  restarting = 1;
}
int __wrap_pthread_mutex_unlock(pthread_mutex_t *m) {
  if (restart_lock(m))
    last_unlock = held_view(dev.streams);
  int rc = __real_pthread_mutex_unlock(m);
  if (unplug_after_start && submits && m == &dev.streams->cb_mutex) {
    unplug_after_start = 0;
    unplug();
  }
  return rc;
}
int __wrap_pthread_mutex_lock(pthread_mutex_t *m) {
  pause_once(&pause_before_lock);
  if (restart_lock(m)) {
    struct held_view now = held_view(dev.streams);
    held_written_unlocked |= memcmp(&now, &last_unlock, sizeof(now)) != 0;
  }
  if (stopping && m == &stopping->cb_mutex) {
    stopping->running = 0;
    stopping = NULL;
  }
  if (resizing == 3 && m == &dev.streams->cb_mutex)
    meet_poll();
  if (resizing == 2 && m == &dev.streams->cb_mutex)
    meet_copy(0);
  return __real_pthread_mutex_lock(m);
}

int __wrap_clock_gettime(clockid_t id, struct timespec *ts) {
  *ts = (struct timespec){id == CLOCK_MONOTONIC ? ++tick : 0, 123};
  return 0;
}

/* Cameras opened whole, by uvc_open() on a context with its own event thread.
 * A handle points at its camera. An interrupt or a cancelled status request
 * wakes the thread, also if it is not waiting yet, as in libusb. */
static struct whole_camera {
  uvc_device_t dev;
  int opened, detached, claimed, submitted;
} whole[2];
static uvc_context_t context = {.own_usb_ctx = 1};
static struct libusb_interface_descriptor control = {.bInterfaceClass = 14, .bInterfaceSubClass = 1,
  .endpoint = &(struct libusb_endpoint_descriptor){.bEndpointAddress = 0x83,
                                                   .bmAttributes = LIBUSB_TRANSFER_TYPE_INTERRUPT}};
static pthread_mutex_t event_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t event_cond = PTHREAD_COND_INITIALIZER;
static struct libusb_transfer *cancelled_status;
static int interrupted;

static int usb_contexts; /* started and not yet ended; also stands for one */
int __wrap_libusb_init(libusb_context **usb_ctx) {
  CHECK(usb_ctx);
  *usb_ctx = (libusb_context *)&usb_contexts;
  ++usb_contexts;
  return LIBUSB_SUCCESS;
}
void __wrap_libusb_exit(libusb_context *usb_ctx) {
  CHECK(usb_ctx == (libusb_context *)&usb_contexts && usb_contexts == 1);
  --usb_contexts;
}

static struct whole_camera *whole_camera(void *h) {
  return h == &whole[0] || h == &whole[1] ? h : NULL;
}

static void wake_events(struct libusb_transfer *cancelled) {
  CHECK(!pthread_mutex_lock(&event_mutex) && !cancelled_status);
  cancelled_status = cancelled;
  interrupted |= !cancelled;
  CHECK(!pthread_cond_signal(&event_cond) && !pthread_mutex_unlock(&event_mutex));
}

void __wrap_libusb_interrupt_event_handler(libusb_context *usb_ctx) {
  CHECK(usb_ctx == context.usb_ctx);
  wake_events(NULL);
}

int __wrap_libusb_handle_events_timeout_completed(libusb_context *usb_ctx, struct timeval *limit,
                                                  int *completed) {
  CHECK(usb_ctx == context.usb_ctx && limit && !completed);
  CHECK(!pthread_mutex_lock(&event_mutex));
  while (!cancelled_status && !interrupted)
    CHECK(!__real_pthread_cond_wait(&event_cond, &event_mutex));
  struct libusb_transfer *t = cancelled_status;
  cancelled_status = NULL;
  interrupted = 0;
  CHECK(!pthread_mutex_unlock(&event_mutex));
  if (t) {
    whole_camera(t->dev_handle)->submitted = 0;
    t->status = LIBUSB_TRANSFER_CANCELLED;
    t->callback(t);
  }
  return LIBUSB_SUCCESS;
}

int __wrap_libusb_open(libusb_device *d, libusb_device_handle **h) {
  struct whole_camera *c = whole_camera(d);
  CHECK(c && !c->opened);
  c->opened = 1;
  *h = (libusb_device_handle *)c;
  return LIBUSB_SUCCESS;
}

void __wrap_libusb_close(libusb_device_handle *h) {
  struct whole_camera *c = whole_camera(h);
  CHECK(c && c->opened && !c->claimed && !c->submitted);
  c->opened = 0;
}

int __wrap_libusb_get_config_descriptor(libusb_device *d, uint8_t index,
                                        struct libusb_config_descriptor **config) {
  static const struct libusb_interface interfaces[] = {{.altsetting = &control, .num_altsetting = 1}};
  static struct libusb_config_descriptor whole_config = {.bNumInterfaces = 1, .interface = interfaces};
  CHECK(whole_camera(d) && !index);
  *config = &whole_config;
  return LIBUSB_SUCCESS;
}
void __wrap_libusb_free_config_descriptor(struct libusb_config_descriptor *config) {
  (void)config;
}
int __wrap_libusb_get_device_descriptor(libusb_device *d, struct libusb_device_descriptor *desc) {
  CHECK(whole_camera(d));
  memset(desc, 0, sizeof(*desc));
  return LIBUSB_SUCCESS;
}
/* No device has these, so a guard left armed by a failed test finds nothing. */
uint8_t __wrap_libusb_get_bus_number(libusb_device *d) { (void)d; return 0; }
uint8_t __wrap_libusb_get_device_address(libusb_device *d) { (void)d; return 0; }
libusb_device *__wrap_libusb_ref_device(libusb_device *d) { return d; }
void __wrap_libusb_unref_device(libusb_device *d) { (void)d; }

void __real_uvc_reattach_guard_destroy(uvc_reattach_guard_t *);
void __wrap_uvc_reattach_guard_destroy(uvc_reattach_guard_t *guard) {
  CHECK(!uvc_reattach_guard_armed_mask(guard));
  __real_uvc_reattach_guard_destroy(guard);
}

int __wrap_libusb_cancel_transfer(struct libusb_transfer *t) {
  if (whole_camera(t->dev_handle)) {
    CHECK(whole_camera(t->dev_handle)->submitted);
    wake_events(t);
    return 0;
  }
  CHECK(cancellations < submits && t == pending[cancellations]);
  ++cancellations;
  return 0;
}

/* Set for a poll that must sleep, and cleared under cb_mutex as it does: once
 * the lock is free again, the poll is asleep. */
static int awaited;
static pthread_cond_t asleep = PTHREAD_COND_INITIALIZER;
static void falls_asleep(void) {
  awaited = 0;
  CHECK(!pthread_cond_signal(&asleep));
}

int __wrap_pthread_cond_timedwait(pthread_cond_t *c, pthread_mutex_t *m,
                                  const struct timespec *deadline) {
  CHECK(c == &dev.streams->cb_cond && m == &dev.streams->cb_mutex);
  if (awaited) { /* The deadline never comes, so only a signal can end this. */
    falls_asleep();
    return __real_pthread_cond_wait(c, m);
  }
  CHECK(deadline && cancellations == 2);
  if (stop_completes) {
    CHECK(!pthread_mutex_unlock(m));
    if (completing_at_stop) {
      /* Slot zero was between completion and resubmission at cancel time. */
      pending[0] = pending[1];
      pending[1] = NULL;
      submits = 1;
      rendezvous();
      CHECK(!pthread_join(contender, NULL));
      CHECK(!dev.streams->transfers[0]);
      completing = completing_at_stop = 0;
    }
    drain_transfers();
    CHECK(!pthread_mutex_lock(m));
    return 0;
  }
  ++timeouts;
  return ETIMEDOUT;
}

/* During resize, the original image and metadata pairs can coexist with
 * two staged replacements. Track requested bytes, not allocator rounding. */
static struct { void *ptr; size_t size; } extents[6];
static size_t live;
static int track_resize, reject_commit, resize_attempts;

static size_t capacity(const void *ptr) {
  for (size_t i = 0; i < live; ++i)
    if (extents[i].ptr == ptr)
      return extents[i].size;
  return 0;
}

static int refuse(int *countdown) {
  return *countdown && --*countdown == 0;
}

void *__wrap_malloc(size_t n) {
  if (refuse(&fail_alloc))
    return NULL;
  void *p = __real_malloc(n);
  CHECK(p);
  if (track_resize) {
    CHECK(live < sizeof(extents) / sizeof(extents[0]));
    extents[live].ptr = p;
    extents[live++].size = n;
  }
  ++buffers;
  return p;
}

static int empty_conversion; /* A converter asks for the 0 bytes of a 0x0 picture. */

void *__wrap_realloc(void *old, size_t n) {
  CHECK(n || empty_conversion);
  if (resizing) { /* The poll owns cb_mutex, and copies after this. */
    rendezvous();
    rendezvous();
  }
  if (refuse(&fail_alloc)) {
    if (expected_refusal) {
      CHECK(old == expected_refusal);
      expected_refusal = NULL;
    }
    return NULL;
  }
  if (!old)
    ++buffers;
  else if (!n)
    --buffers; /* freed, and nothing comes back */
  return __real_realloc(old, n);
}

void *__wrap_calloc(size_t n, size_t size) {
  if (refuse(&fail_calloc))
    return NULL;
  void *p = __real_calloc(n, size);
  CHECK(p);
  ++buffers;
  return p;
}

void __wrap_free(void *p) {
  int held = resizing == 2 && p == dev.streams->holdbuf;
  for (size_t i = 0; i < live; ++i) {
    if (extents[i].ptr == p) {
      extents[i] = extents[--live];
      break;
    }
  }
  if (p)
    --buffers;
  __real_free(p);
  if (held)
    meet_copy(1);
}

int __wrap_pthread_mutex_init(pthread_mutex_t *m, const pthread_mutexattr_t *a) {
  return refuse(&fail_sync) ? ENOMEM : __real_pthread_mutex_init(m, a);
}

int __wrap_pthread_cond_init(pthread_cond_t *c, const pthread_condattr_t *a) {
  return refuse(&fail_sync) ? ENOMEM : __real_pthread_cond_init(c, a);
}

int __wrap_pthread_create(pthread_t *t, const pthread_attr_t *a,
                          void *(*fn)(void *), void *arg) {
  if (refuse(&fail_thread))
    return EAGAIN;
  CHECK(__real_pthread_create(t, a, fn, arg) == 0);
  ++threads;
  return 0;
}

int __wrap_pthread_join(pthread_t t, void **result) {
  CHECK(threads == 1 && __real_pthread_join(t, result) == 0);
  --threads;
  return 0;
}

static int probing; /* The camera answers probes: payload 16, no size limit. */
static int commits, commit_result; /* A result other than 0 refuses them. */
static uint8_t committed[26]; /* The last one. */
static int submits_at_commit;
/* What a camera that is still plugged in ignores. */
static enum { NOTHING, CLEAR, EVERYTHING } unanswered;
static unsigned waited; /* for its answers, in milliseconds */
static int asked;       /* whether it answers at all */
static int ask_halt(libusb_device_handle *h, uint16_t value, uint16_t endpoint,
                    uint16_t length, unsigned int timeout);

/* Harmless for any camera, which answers or refuses it. */
static int ask_error_code(libusb_device_handle *h, uint8_t type, uint16_t index,
                          unsigned char *data, uint16_t length, unsigned int timeout) {
  CHECK(h == dev.usb_devh && type == 0xA1 && length == 1 && timeout);
  CHECK(index == dev.info->ctrl_if.bInterfaceNumber);
  CHECK(!submits && !transfers);
  ++asked;
  if (unanswered == EVERYTHING) {
    waited += timeout;
    return LIBUSB_ERROR_TIMEOUT;
  }
  memset(data, 0, length);
  return length;
}

int __wrap_libusb_control_transfer(libusb_device_handle *h, uint8_t type,
    uint8_t request, uint16_t value, uint16_t index, unsigned char *data,
    uint16_t length, unsigned int timeout) {
  if (type == LIBUSB_RECIPIENT_ENDPOINT && request == LIBUSB_REQUEST_CLEAR_FEATURE)
    return ask_halt(h, value, index, length, timeout);
  if (request == UVC_GET_CUR && value == UVC_VC_REQUEST_ERROR_CODE_CONTROL << 8)
    return ask_error_code(h, type, index, data, length, timeout);
  if (probing && value == (UVC_VS_PROBE_CONTROL << 8)) {
    static uint8_t chosen[2]; /* format and frame */
    CHECK(index == ctrl.bInterfaceNumber && length == 26);
    if (request == UVC_SET_CUR) {
      memcpy(chosen, data + 2, 2);
    } else {
      memcpy(data + 2, chosen, 2);
      if (probing == 2) {
        data[7] = 0x80;
        data[21] = 0xff;
      } else if (probing != 3 || request != UVC_GET_MAX) {
        data[22] = 16;
      }
    }
    return length;
  }
  CHECK(request == UVC_SET_CUR && value == (UVC_VS_COMMIT_CONTROL << 8));
  CHECK(h == dev.usb_devh && type == 0x21 && index == ctrl.bInterfaceNumber);
  CHECK(length == 26 && data[2] == ctrl.bFormatIndex && timeout == 5000);
  if (unanswered == EVERYTHING) {
    waited += timeout;
    return LIBUSB_ERROR_TIMEOUT;
  }
  if (track_resize && dev.streams) {
    CHECK(live == 6 && (uint32_t)DW_TO_UINT32(data + 18) == 2 * ctrl.dwMaxVideoFrameSize);
    ++resize_attempts;
    if (refuse(&reject_commit))
      return LIBUSB_ERROR_IO;
  }
  if (resizing && wakes_at_lock)
    resizing = 3;
  else if (resizing)
    meet_poll();
  ++commits;
  submits_at_commit = submits;
  memcpy(committed, data, sizeof(committed));
  return commit_result ? commit_result : length;
}

int __real_libusb_get_ss_endpoint_companion_descriptor(libusb_context *,
    const struct libusb_endpoint_descriptor *, struct libusb_ss_endpoint_companion_descriptor **);
int __wrap_libusb_get_ss_endpoint_companion_descriptor(libusb_context *usb_ctx,
    const struct libusb_endpoint_descriptor *endpoint,
    struct libusb_ss_endpoint_companion_descriptor **companion) {
  if (refuse(&fail_companion))
    return LIBUSB_ERROR_NO_MEM;
  return __real_libusb_get_ss_endpoint_companion_descriptor(usb_ctx, endpoint, companion);
}

int __wrap_libusb_set_interface_alt_setting(libusb_device_handle *h, int i, int a) {
  if (whole_camera(h))
    return 0;
  CHECK(h == dev.usb_devh && i == ctrl.bInterfaceNumber);
  alt = a;
  if (unanswered == EVERYTHING) {
    waited += 5000; /* As for the clear below. */
    return LIBUSB_ERROR_OTHER;
  }
  return 0;
}

int __wrap_libusb_detach_kernel_driver(libusb_device_handle *h, int i) {
  if (whole_camera(h)) {
    whole_camera(h)->detached = 1;
    return 0;
  }
  CHECK(h == dev.usb_devh && i == ctrl.bInterfaceNumber);
  ++detaches;
  return 0;
}

int __wrap_libusb_claim_interface(libusb_device_handle *h, int i) {
  if (whole_camera(h)) {
    whole_camera(h)->claimed = 1;
    return 0;
  }
  CHECK(h == dev.usb_devh && i == ctrl.bInterfaceNumber);
  ++claims;
  return 0;
}

int __wrap_libusb_release_interface(libusb_device_handle *h, int i) {
  if (whole_camera(h)) {
    CHECK(whole_camera(h)->claimed && !whole_camera(h)->submitted);
    whole_camera(h)->claimed = 0;
    return 0;
  }
  CHECK(h == dev.usb_devh && i == ctrl.bInterfaceNumber && !transfers && !threads);
  ++releases;
  return 0;
}

static uint32_t also_held; /* claims that outlive the one being released */

/* What a stopped bulk stream sends to its video endpoint. libusb wants no
 * request in flight then, and the interface has to be ours still. A stop
 * that still held cb_mutex would block here, and the event thread with it. */
static int halts, halt_result;
static void check_stopped(libusb_device_handle *h, unsigned endpoint) {
  uvc_stream_handle_t *s = dev.streams;
  CHECK(h == dev.usb_devh && s && endpoint == s->stream_if->bEndpointAddress);
  CHECK(!s->running && !transfers && (dev.claimed & 1u << s->stream_if->bInterfaceNumber));
  CHECK(!__real_pthread_mutex_lock(&s->cb_mutex));
  CHECK(!__real_pthread_mutex_unlock(&s->cb_mutex));
}

/* The request on its own, where the caller limits the wait. */
static int ask_halt(libusb_device_handle *h, uint16_t value, uint16_t endpoint,
                    uint16_t length, unsigned int timeout) {
  if (also_held) /* Another camera's stream; ours goes on. */
    return 0;
  check_stopped(h, endpoint);
  CHECK(!value && !length && timeout); /* 0 would wait for good. */
  if (!unanswered)
    return halt_result;
  waited += timeout;
  return LIBUSB_ERROR_TIMEOUT;
}

int __wrap_libusb_clear_halt(libusb_device_handle *h, unsigned char endpoint) {
  if (also_held)
    return 0;
  check_stopped(h, endpoint);
  ++halts;
  if (!unanswered)
    return halt_result;
  waited += 5000; /* Linux waits that long, and no caller can shorten it. */
  return LIBUSB_ERROR_TIMEOUT;
}

int __wrap_libusb_attach_kernel_driver(libusb_device_handle *h, int i) {
  if (whole_camera(h)) {
    whole_camera(h)->detached = 0;
    return 0;
  }
  CHECK(h == dev.usb_devh && i == ctrl.bInterfaceNumber && dev.claimed == also_held);
  ++attaches;
  return 0;
}

struct libusb_transfer *__wrap_libusb_alloc_transfer(int packets) {
  if (refuse(&fail_transfer))
    return NULL;
  ++transfers;
  return __real_libusb_alloc_transfer(packets);
}

void __wrap_libusb_free_transfer(struct libusb_transfer *t) {
  CHECK(t && t != pending[0] && t != pending[1]);
  CHECK(--transfers >= 0);
  __real_libusb_free_transfer(t);
}

int __wrap_libusb_submit_transfer(struct libusb_transfer *t) {
  if (whole_camera(t->dev_handle)) {
    CHECK(t->type == LIBUSB_TRANSFER_TYPE_INTERRUPT && t->endpoint == 0x83);
    if (refuse(&fail_submit))
      return submit_refusal;
    whole_camera(t->dev_handle)->submitted = 1;
    return 0;
  }
  if (completing) {
    pause_once(&pause_before_lock); /* A completion that didn't lock at all. */
    pause_once(&pause_in_submit);
    CHECK(!completing_at_stop);
    CHECK(!stopping); /* Never resubmit before meeting a stop that owns cb_mutex. */
    CHECK(submits == 2 - retired && t == pending[0]);
    completing = 0;
    if (refuse(&fail_submit)) {
      pending[0] = pending[1];
      pending[1] = NULL;
      --submits;
      ++retired;
      stopping = stop_at_end;
      stop_at_end = NULL;
      return LIBUSB_ERROR_IO;
    }
    return 0;
  }
  CHECK(t && t->buffer && t->length > 0 && submits < 2);
  CHECK(t == dev.streams->transfers[submits]);
  if (restarting && !submits) {
    uvc_stream_handle_t *s = t->user_data;
    CHECK(!s->last_polled_seq && !s->hold_seq && !s->hold_bytes && !s->meta_hold_bytes);
    CHECK(!s->got_bytes && !s->meta_got_bytes && !s->frame_had_errors);
    CHECK(!s->fid_valid && !s->loss_unplaced);
    CHECK(s->bulk_unaligned == kept_position && s->fail_next == kept_position);
    CHECK(!s->pts && !s->last_scr && !s->hold_pts && !s->hold_last_scr);
    CHECK(!s->capture_time_finished.tv_sec && !s->capture_time_finished.tv_nsec);
    CHECK(!held_written_unlocked);
    restarting = 0;
  }
  ++submit_attempts;
  if (refuse(&fail_submit))
    return submit_refusal;
  pending[submits++] = t;
  last_signalled = 0;
  return 0;
}

static uvc_stream_handle_t *open_stream(void) {
  uvc_stream_handle_t *s = NULL;
  dev.claimed = 1;
  CHECK(uvc_stream_open_ctrl(&dev, &s, &ctrl) == UVC_SUCCESS && s);
  return s;
}

/* Cancels every request in flight; the first had received n bytes. */
static void drain_received(const uint8_t *b, int n) {
  for (int i = 0; i < submits; ++i) {
    struct libusb_transfer *t = pending[i];
    pending[i] = NULL;
    t->status = LIBUSB_TRANSFER_CANCELLED;
    t->actual_length = i ? 0 : n;
    if (!i && n)
      memcpy(t->buffer, b, n);
    t->callback(t);
  }
  submits = 0;
}

static void drain_transfers(void) {
  drain_received(NULL, 0);
}

static void close_stream(uvc_stream_handle_t *s) {
  drain_transfers();
  uvc_stream_close(s);
  CHECK(!dev.streams && !dev.has_quarantined_stream && !dev.claimed);
  CHECK(!transfers && !buffers && !alt);
}

static void publish(uvc_stream_handle_t *s, size_t bytes, size_t meta) {
  memset(s->outbuf, s->seq, bytes);
  memset(s->meta_outbuf, s->seq + 10, meta);
  s->got_bytes = bytes;
  s->meta_got_bytes = meta;
  _uvc_swap_buffers(s);
}

/* Exercise the same transitions through each public delivery mode. */
static const struct { size_t bytes, meta; int refuse; } samples[] = {
  {5, 2, 0}, {5, 0, 0}, {5, 2, 1}, {5, 2, 0}, /* metadata only */
  {9, 0, 1}, {8, 0, 0}, {3, 0, 0}             /* image growth, then raw reuse */
};
static unsigned sample, delivered;
static int replay;

static void next_sample(uvc_stream_handle_t *s) {
  CHECK(sample < sizeof(samples) / sizeof(samples[0]) && !fail_alloc && !expected_refusal);
  if (sample == 3 || sample == 5) {
    CHECK(s->frame.sequence == sample - 1 && s->frame.data_bytes == 5);
    CHECK(s->frame.data && s->frame.metadata);
    for (size_t i = 0; i < 5; ++i)
      CHECK(((uint8_t *)s->frame.data)[i] == sample - 1);
    CHECK(s->frame.metadata_bytes == (sample == 3 ? 0 : 2));
    if (sample == 5)
      CHECK(!memcmp(s->frame.metadata, "\16\16", 2));
  }
  if (sample == 5)
    s->frame_format = UVC_FRAME_FORMAT_YUYV;
  fail_alloc = samples[sample].refuse;
  if (fail_alloc)
    expected_refusal = samples[sample].meta ? s->frame.metadata : s->frame.data;
  publish(s, samples[sample].bytes, samples[sample].meta);
  ++sample;
}

static void check_sample(uvc_frame_t *f, void *arg) {
  static const unsigned expected[] = {1, 2, 4, 6, 7};
  uvc_stream_handle_t *s = arg;
  CHECK(delivered < sizeof(expected) / sizeof(expected[0]));
  CHECK(sample == expected[delivered] && f->sequence == sample);
  CHECK(f->frame_format == (sample < 6 ? UVC_FRAME_FORMAT_H264 : UVC_FRAME_FORMAT_YUYV));
  CHECK(f->data && f->data_bytes == (sample < 6 ? 5 : 8));
  for (size_t i = 0; i < f->data_bytes; ++i)
    CHECK(((uint8_t *)f->data)[i] == (sample == 7 && i >= 3 ? 0 : sample));
  CHECK(f->metadata_bytes == (sample == 1 || sample == 4 ? 2 : 0));
  for (size_t i = 0; i < f->metadata_bytes; ++i)
    CHECK(f->metadata && ((uint8_t *)f->metadata)[i] == sample + 10);
  ++delivered;
  if (sample == 7)
    s->running = 0;
}

/* Inject exactly one publication at each wait, with the same unlock/relock
 * boundary as a real producer. A retry of a failed callback must not spin. */
static uvc_stream_handle_t *waiting;
static int broadcasts;
/* Every picture signalled since the list was last cleared: one completion
 * can publish two, and only the last one stays held. */
struct publication { unsigned seq; size_t bytes; uint8_t data[32]; };
static struct publication published[8];
static int publications;
int __wrap_pthread_cond_broadcast(pthread_cond_t *c) {
  int rc = __real_pthread_cond_broadcast(c);
  if (!rc && waiting && c == &waiting->cb_cond) {
    int queued = waiting->queued.used; /* behind the held one: the newest */
    unsigned seq = queued ? waiting->queued.seq : waiting->hold_seq;
    size_t bytes = queued ? waiting->queued.image_bytes : waiting->hold_bytes;
    ++broadcasts;
    if (seq && seq != last_signalled && bytes <= 32) {
      struct publication *p = &published[publications++ % 8];
      *p = (struct publication){seq, bytes, {0}};
      memcpy(p->data, queued ? waiting->queued.image : waiting->holdbuf, p->bytes);
    }
    last_signalled = seq;
  }
  return rc;
}
static int waits;
static void (*on_wait)(uvc_stream_handle_t *);
int __wrap_pthread_cond_wait(pthread_cond_t *c, pthread_mutex_t *m) {
  if (awaited)
    falls_asleep();
  if (!waiting) {
    int rc = __real_pthread_cond_wait(c, m);
    if (wakes_late) {
      wakes_late = 0;
      CHECK(!pthread_mutex_unlock(m));
      rendezvous();
      CHECK(!pthread_mutex_lock(m));
    }
    return rc;
  }
  CHECK(c == &waiting->cb_cond && ++waits <= (replay ? 7 : 2));
  CHECK(!pthread_mutex_unlock(m));
  if (on_wait)
    on_wait(waiting);
  else if (replay)
    next_sample(waiting);
  else
    publish(waiting, 5, waits == 2 ? 2 : 0);
  CHECK(!pthread_mutex_lock(m));
  return 0;
}

static void delivery_transitions(int callback, int wait) {
  int prior_waits = waits;
  uvc_stream_handle_t *s = open_stream();
  s->running = 1;
  s->seq = 1;
  s->frame_format = UVC_FRAME_FORMAT_H264;
  replay = 1;
  sample = delivered = 0;
  waits = 0;
  waiting = callback || wait ? s : NULL;
  if (callback) {
    s->user_cb = check_sample;
    s->user_ptr = s;
    _uvc_user_caller(s);
  } else {
    for (unsigned i = 0; i < sizeof(samples) / sizeof(samples[0]); ++i) {
      if (!wait)
        next_sample(s);
      uvc_frame_t *out = &s->frame;
      uvc_error_t result = uvc_stream_get_frame(s, &out, wait ? 0 : -1);
      CHECK(sample == i + 1);
      if (samples[i].refuse) {
        CHECK(result == UVC_ERROR_NO_MEM && !out);
      } else {
        CHECK(result == UVC_SUCCESS && out);
        check_sample(out, s);
      }
    }
  }
  CHECK(sample == 7 && delivered == 5 && !fail_alloc);
  CHECK(waits == (callback || wait ? 7 : 0));
  printf("deliveries=%u samples=%u waits=%d\n", delivered, sample, waits);
  replay = 0;
  waits += prior_waits;
  if (callback)
    callbacks += delivered;
  waiting = NULL;
  close_stream(s);
}

static void receive(uvc_frame_t *frame, void *arg) {
  uvc_stream_handle_t *s = arg;
  CHECK(++callbacks == 1 && frame->sequence == 2);
  CHECK(frame->frame_format == UVC_FRAME_FORMAT_H264);
  CHECK(frame->data_bytes == 5 && !memcmp(frame->data, "\2\2\2\2\2", 5));
  CHECK(frame->metadata_bytes == 2 && !memcmp(frame->metadata, "\14\14", 2));
  s->running = 0;
}

static uvc_frame_t *poll_frame(uvc_stream_handle_t *s, size_t bytes, size_t meta) {
  uvc_frame_t *frame = NULL;
  publish(s, bytes, meta);
  CHECK(uvc_stream_get_frame(s, &frame, -1) == UVC_SUCCESS && frame);
  CHECK(frame->sequence == s->hold_seq && frame->library_owns_data);
  CHECK(frame->frame_format == s->frame_format);
  CHECK(frame->metadata_bytes == meta);
  if (meta)
    CHECK(!memcmp(frame->metadata, s->meta_holdbuf, meta));
  if (bytes)
    CHECK(!memcmp(frame->data, s->holdbuf, bytes));
  return frame;
}

static void delivery(const char *name) {
  uvc_stream_handle_t *s = open_stream();
  s->running = 1;
  s->seq = 1;
  s->frame_format = UVC_FRAME_FORMAT_H264;
  if (!strcmp(name, "raw")) {
    static const struct { enum uvc_frame_format format; size_t step, size; } raw[] = {
      {UVC_FRAME_FORMAT_YUYV, 4, 8}, {UVC_FRAME_FORMAT_BGR, 6, 12},
      {UVC_FRAME_FORMAT_NV12, 2, 6}, {UVC_FRAME_FORMAT_P010, 4, 12},
      {UVC_FRAME_FORMAT_UYVY, 4, 8}, {UVC_FRAME_FORMAT_RGB, 6, 12},
      {UVC_FRAME_FORMAT_GRAY8, 2, 4}, {UVC_FRAME_FORMAT_GRAY16, 4, 8},
      {UVC_FRAME_FORMAT_I420, 2, 6}, {UVC_FRAME_FORMAT_NV21, 2, 6}
    };
    /* Their chroma has half the picture's width and height. */
    static const enum uvc_frame_format halved[] = {
      UVC_FRAME_FORMAT_NV12, UVC_FRAME_FORMAT_P010, UVC_FRAME_FORMAT_I420, UVC_FRAME_FORMAT_NV21
    };
    uvc_frame_desc_t *desc = dev.info->stream_ifs->format_descs->frame_descs;
    for (size_t j = 0; j < sizeof(raw) / sizeof(raw[0]); ++j) {
      s->frame_format = raw[j].format;
      CHECK(poll_frame(s, raw[j].size, 0)->data_bytes == raw[j].size);
      for (int n = 3; n >= 0; n -= 3) {
        uvc_frame_t *frame = poll_frame(s, n, 0);
        CHECK(frame->width == 2 && frame->height == 2 && frame->step == raw[j].step);
        CHECK(frame->data_bytes == raw[j].size);
        for (size_t i = n; i < raw[j].size; ++i)
          CHECK(((uint8_t *)frame->data)[i] == 0);
      }
    }
    for (size_t j = 0; j < 2 * sizeof(halved) / sizeof(halved[0]); ++j) {
      uvc_frame_t *frame = &s->frame;
      desc->wWidth = j % 2 ? 2 : 3;
      desc->wHeight = j % 2 ? 3 : 2;
      s->frame_format = halved[j / 2];
      publish(s, 12, 0);
      CHECK(uvc_stream_get_frame(s, &frame, -1) == UVC_ERROR_INVALID_MODE && !frame);
    }
    desc->wWidth = desc->wHeight = 2;
  } else if (!strcmp(name, "compressed")) {
    enum uvc_frame_format formats[] = {
      UVC_FRAME_FORMAT_H264, UVC_FRAME_FORMAT_H265, UVC_FRAME_FORMAT_MJPEG
    };
    size_t sizes[] = {0, 17, 3, 0, 9};
    for (int i = 0; i < 3; ++i) {
      s->frame_format = formats[i];
      for (int j = 0; j < 5; ++j) {
        uvc_frame_t *frame = poll_frame(s, sizes[j], 0);
        CHECK(!frame->step && frame->data_bytes == sizes[j]);
      }
    }
  } else if (!strcmp(name, "metadata")) {
    poll_frame(s, 3, 4);
    poll_frame(s, 2, 0);
    poll_frame(s, 1, 2);
  } else if (!strcmp(name, "callback")) {
    waiting = s;
    s->user_cb = receive;
    s->user_ptr = s;
    fail_alloc = 1;
    _uvc_user_caller(s);
    CHECK(callbacks == 1 && waits == 2 && !fail_alloc);
  } else {
    int wait = !strcmp(name, "wait_image");
    int metadata = !strcmp(name, "meta_failure");
    CHECK(wait || metadata || !strcmp(name, "image"));
    uvc_frame_t old = *poll_frame(s, 2, 1);
    uvc_frame_t *out = &s->frame;
    fail_alloc = metadata ? 2 : 1;
    if (wait)
      waiting = s;
    else
      publish(s, 5, metadata ? 3 : 0);
    CHECK(uvc_stream_get_frame(s, &out, wait ? 0 : -1) == UVC_ERROR_NO_MEM);
    CHECK(!out && !fail_alloc && waits == wait);
    CHECK(s->frame.sequence == old.sequence && s->frame.data_bytes == 2);
    CHECK(s->frame.metadata_bytes == 1 && s->frame.data && s->frame.metadata);
    CHECK(!memcmp(s->frame.data, "\1\1", 2) && *(uint8_t *)s->frame.metadata == 11);
    if (wait) {
      CHECK(uvc_stream_get_frame(s, &out, 0) == UVC_SUCCESS && out);
      CHECK(waits == 2 && out->sequence == 3 && out->data_bytes == 5);
      CHECK(out->frame_format == UVC_FRAME_FORMAT_H264);
    } else {
      CHECK(poll_frame(s, 7, 4)->data_bytes == 7);
      if (metadata) {
        fail_alloc = 1;
        publish(s, 3, 6);
        CHECK(uvc_stream_get_frame(s, &out, -1) == UVC_ERROR_NO_MEM && !out);
        CHECK(!fail_alloc && s->frame.sequence == 3 && s->frame.data_bytes == 7);
        CHECK(*(uint8_t *)s->frame.data == 3 && *(uint8_t *)s->frame.metadata == 13);
        poll_frame(s, 2, 0);
      }
    }
  }
  waiting = NULL;
  close_stream(s);
  int callback = !strcmp(name, "callback"), wait = !strcmp(name, "wait_image");
  if (callback || wait || !strcmp(name, "metadata"))
    delivery_transitions(callback, wait);
}

/* One callback can serve several cameras: each frame names its own. */
static void frame_source(void) {
  uvc_device_handle_t second = dev; /* another camera of the same model */
  uvc_device_handle_t *cameras[] = {&dev, &second};
  uvc_stream_handle_t *streams[2];

  for (int i = 0; i < 2; ++i) {
    cameras[i]->claimed = 1;
    CHECK(uvc_stream_open_ctrl(cameras[i], &streams[i], &ctrl) == UVC_SUCCESS);
    streams[i]->running = 1;
    streams[i]->seq = 1;
    streams[i]->frame_format = UVC_FRAME_FORMAT_H264;
  }
  for (int i = 0; i < 4; ++i)
    CHECK(poll_frame(streams[i % 2], 3, 0)->source == cameras[i % 2]);
  also_held = 1; /* The first camera keeps its claim while the second closes. */
  uvc_stream_close(streams[1]);
  CHECK(!second.streams && !second.claimed);
  also_held = 0;
  close_stream(streams[0]);
}

/* A camera can announce a 0x0 picture. The output of converting one still has a
 * block of memory, which must go when the frame does. */
static void empty_frame(void) {
  uvc_frame_t *in = uvc_allocate_frame(0), *out = uvc_allocate_frame(0);

  CHECK(in && out && buffers == 2);
  in->frame_format = UVC_FRAME_FORMAT_YUYV;
  empty_conversion = 1;
  CHECK(uvc_yuyv2bgr(in, out) == UVC_SUCCESS);
  empty_conversion = 0;
  CHECK(out->data && !out->data_bytes && buffers == 3);
  uvc_free_frame(out);
  uvc_free_frame(in);
  CHECK(!buffers);
}

/* An output that cannot grow stays as it was, and can be used again. */
static void refused_growth(void) {
  uvc_frame_t *in = uvc_allocate_frame(8), *out = uvc_allocate_frame(3);
  void *old = out->data;

  memset(in->data, 128, 8);
  memcpy(old, "abc", 3);
  in->frame_format = UVC_FRAME_FORMAT_YUYV;
  in->width = in->height = 2;
  fail_alloc = 1;
  expected_refusal = old;
  CHECK(uvc_yuyv2bgr(in, out) == UVC_ERROR_NO_MEM && !fail_alloc);
  CHECK(out->data == old && out->data_bytes == 3 && !memcmp(old, "abc", 3));
  CHECK(uvc_yuyv2bgr(in, out) == UVC_SUCCESS && out->data_bytes == 12);
  /* A 0x0 picture asks for no bytes, which frees the block instead. */
  in->width = in->height = 0;
  empty_conversion = 1;
  CHECK(uvc_yuyv2bgr(in, out) == UVC_ERROR_NO_MEM && !out->data && !out->data_bytes);
  empty_conversion = 0;
  uvc_free_frame(out);
  uvc_free_frame(in);
  CHECK(!buffers);
}

static uvc_frame_t *frame_with_metadata(size_t bytes, size_t meta, int value) {
  uvc_frame_t *f = uvc_allocate_frame(bytes);
  memset(f->data, value, bytes);
  f->metadata = malloc(meta);
  f->metadata_bytes = meta;
  memset(f->metadata, value, meta);
  return f;
}

/* Only a frame of the library gets a new block for the metadata, because nobody
 * would free it for a frame of the caller. */
static void duplicate_metadata(void) {
  uint8_t image[8] = {0}, room[2] = {0};
  uvc_frame_t *in = frame_with_metadata(5, 2, 7), *out = uvc_allocate_frame(0);
  uvc_frame_t own = {.data = image, .data_bytes = sizeof(image)};

  CHECK(uvc_duplicate_frame(in, out) == UVC_SUCCESS);
  CHECK(out->metadata_bytes == 2 && !memcmp(out->metadata, "\7\7", 2));
  int before = buffers;
  CHECK(uvc_duplicate_frame(in, &own) == UVC_SUCCESS);
  CHECK(!memcmp(image, "\7\7\7\7\7\0", 6));
  CHECK(!own.metadata && !own.metadata_bytes && buffers == before);
  own.metadata = room;
  own.metadata_bytes = sizeof(room);
  CHECK(uvc_duplicate_frame(in, &own) == UVC_SUCCESS && own.metadata == room);
  CHECK(own.metadata_bytes == 2 && !memcmp(room, "\7\7", 2));
  in->metadata_bytes = 0;
  own.metadata_bytes = sizeof(room);
  CHECK(uvc_duplicate_frame(in, &own) == UVC_SUCCESS && own.metadata == room);
  CHECK(!own.metadata_bytes);
  /* Restore the capacity after the empty result. */
  in->metadata_bytes = 2;
  memset(in->metadata, 3, 2);
  own.metadata_bytes = sizeof(room);
  CHECK(uvc_duplicate_frame(in, &own) == UVC_SUCCESS && own.metadata == room);
  CHECK(own.metadata_bytes == 2 && !memcmp(room, "\3\3", 2));
  own.metadata_bytes = 1; /* too little room */
  CHECK(uvc_duplicate_frame(in, &own) == UVC_SUCCESS && own.metadata == room);
  CHECK(!own.metadata_bytes && buffers == before);
  /* The next picture has none, so the last one's must not stay. */
  in->metadata_bytes = 0;
  CHECK(uvc_duplicate_frame(in, out) == UVC_SUCCESS && !out->metadata_bytes);
  uvc_free_frame(out);
  uvc_free_frame(in);
  CHECK(!buffers);
}

/* A copy that runs out of memory at either block leaves the output as it was. */
static void duplicate_refused(void) {
  uvc_frame_t *in = frame_with_metadata(5, 3, 7), *out = frame_with_metadata(2, 1, 1);

  for (int refused = 2; refused >= 1; --refused) {
    fail_alloc = refused;
    CHECK(uvc_duplicate_frame(in, out) == UVC_ERROR_NO_MEM && !fail_alloc);
    CHECK(out->data_bytes == 2 && !memcmp(out->data, "\1\1", 2));
    CHECK(out->metadata_bytes == 1 && *(uint8_t *)out->metadata == 1);
  }
  CHECK(uvc_duplicate_frame(in, out) == UVC_SUCCESS && out->data_bytes == 5);
  CHECK(out->metadata_bytes == 3 && !memcmp(out->metadata, in->metadata, 3));
  uvc_free_frame(out);
  uvc_free_frame(in);
  CHECK(!buffers);
}

static void failed_open(int sync, int index, int preclaimed) {
  uvc_stream_handle_t *s = NULL;
  dev.claimed = preclaimed;
  detaches = claims = releases = attaches = 0;
  if (sync)
    fail_sync = index;
  else
    fail_alloc = index;
  CHECK(uvc_stream_open_ctrl(&dev, &s, &ctrl) == UVC_ERROR_NO_MEM);
  CHECK(!s && !dev.streams && !buffers && !fail_sync && !fail_alloc);
  if (preclaimed) {
    CHECK(!detaches && !claims && !releases && !attaches && dev.claimed == 1);
  } else {
    CHECK(detaches == 1 && claims == 1);
    CHECK(releases == 1 && attaches == 1 && !dev.claimed);
  }
  CHECK(uvc_stream_open_ctrl(&dev, &s, &ctrl) == UVC_SUCCESS && s);
  close_stream(s);
}

static void check_partial_submission(void) {
  /* Partial submission is still a usable stream; only completion owns slot 0. */
  uvc_stream_handle_t *s = open_stream();
  submit_attempts = 0;
  fail_submit = 2;
  CHECK(uvc_stream_start(s, NULL, NULL, 0) == UVC_SUCCESS);
  CHECK(submit_attempts == 2 && !fail_submit);
  CHECK(submits == 1 && transfers == 1 && s->transfers[0] == pending[0]);
  CHECK(!s->transfers[1] && !callbacks);
  close_stream(s);
}

static void rejected_resize(uvc_stream_handle_t *s, uvc_stream_ctrl_t *larger) {
  s->seq = 1;
  s->frame_format = UVC_FRAME_FORMAT_H264;
  publish(s, 3, 2);
  uint8_t *out = s->outbuf, *hold = s->holdbuf;
  uint8_t *meta_out = s->meta_outbuf, *meta_hold = s->meta_holdbuf;
  out[0] = 42;
  meta_out[0] = 43;
  resize_attempts = 0;
  reject_commit = 1;
  CHECK(uvc_stream_ctrl(s, larger) == UVC_ERROR_IO);
  CHECK(!reject_commit && resize_attempts == 1 && live == 4);
  CHECK(s->cur_ctrl.dwMaxVideoFrameSize == ctrl.dwMaxVideoFrameSize);
  CHECK(s->outbuf == out && s->holdbuf == hold);
  CHECK(s->meta_outbuf == meta_out && s->meta_holdbuf == meta_hold);
  CHECK(capacity(out) >= ctrl.dwMaxVideoFrameSize && capacity(hold) >= ctrl.dwMaxVideoFrameSize);
  CHECK(capacity(meta_out) >= LIBUVC_XFER_META_BUF_SIZE && capacity(meta_hold) >= LIBUVC_XFER_META_BUF_SIZE);
  CHECK(out[0] == 42 && meta_out[0] == 43);
  CHECK(s->hold_seq == 1 && s->hold_bytes == 3 && s->meta_hold_bytes == 2);
  CHECK(!memcmp(hold, "\1\1\1", 3) && !memcmp(meta_hold, "\13\13", 2));
}

static void startup(const char *name) {
  if (!strcmp(name, "open_buffers") || !strcmp(name, "sync")) {
    int sync = !strcmp(name, "sync");
    for (int i = 1; i <= (sync ? 2 : 4); ++i)
      failed_open(sync, i, 1);
    /* The two image allocations follow interface acquisition. */
    if (!sync)
      for (int i = 3; i <= 4; ++i)
        failed_open(0, i, 0);
  } else {
    for (int iso = 0; iso <= 1; ++iso) {
      interface.num_altsetting = iso + 1;
      track_resize = !strcmp(name, "bounds");
      uvc_stream_handle_t *s = open_stream();
      uvc_error_t expected = UVC_ERROR_NO_MEM;
      if (!strcmp(name, "transfer"))
        fail_transfer = 2;
      else if (!strcmp(name, "buffer"))
        fail_alloc = 2;
      else if (!strcmp(name, "thread")) {
        fail_thread = 1;
        expected = UVC_ERROR_OTHER;
      } else if (!strcmp(name, "submission")) {
        fail_submit = 1;
        expected = UVC_ERROR_IO;
      } else {
        CHECK(!strcmp(name, "bounds"));
        uvc_stream_ctrl_t larger = ctrl;
        larger.dwMaxVideoFrameSize *= 2;
        fail_alloc = 2;
        CHECK(uvc_stream_ctrl(s, &larger) == UVC_ERROR_NO_MEM);
        CHECK(!fail_alloc && s->cur_ctrl.dwMaxVideoFrameSize == ctrl.dwMaxVideoFrameSize);
        rejected_resize(s, &larger);
        CHECK(uvc_stream_ctrl(s, &larger) == UVC_SUCCESS);
        CHECK(resize_attempts == 2 && live == 4);
        CHECK(s->cur_ctrl.dwMaxVideoFrameSize == larger.dwMaxVideoFrameSize);
        CHECK(s->outbuf != s->holdbuf && s->meta_outbuf != s->meta_holdbuf);
        CHECK(capacity(s->outbuf) >= larger.dwMaxVideoFrameSize);
        CHECK(capacity(s->holdbuf) >= larger.dwMaxVideoFrameSize);
        CHECK(capacity(s->meta_outbuf) >= LIBUVC_XFER_META_BUF_SIZE);
        CHECK(capacity(s->meta_holdbuf) >= LIBUVC_XFER_META_BUF_SIZE);
        s->running = 1;
        uvc_frame_t *out = &s->frame;
        CHECK(uvc_stream_get_frame(s, &out, -1) == UVC_SUCCESS && !out);
        out = poll_frame(s, larger.dwMaxVideoFrameSize, 1);
        CHECK(out->sequence == 2 && out->data_bytes == larger.dwMaxVideoFrameSize);
        CHECK(*(uint8_t *)out->metadata == 12);
        for (size_t i = 0; i < out->data_bytes; ++i)
          CHECK(((uint8_t *)out->data)[i] == 2);
        s->running = 0;
        s->cur_ctrl.dwMaxPayloadTransferSize = 0;
        expected = UVC_ERROR_INVALID_MODE;
      }
      CHECK(uvc_stream_start(s, receive, s, 0) == expected);
      CHECK(!s->running && !s->user_cb && !submits && !transfers && !alt && !threads);
      CHECK(!fail_transfer && !fail_alloc && !fail_submit && !fail_thread);
      close_stream(s);
      CHECK(!live);
      track_resize = 0;
    }
  }
  check_partial_submission();
}

/* The next start streams GRAY8, whose pictures end at the maximum size too,
 * or H.264, whose size shows no end. */
static void raw_camera(int raw) {
  memcpy(dev.info->stream_ifs->format_descs->guidFormat, raw ? "Y800" : "H264", 4);
}

static uvc_stream_handle_t *start_stream(int iso) {
  retired = 0;
  interface.num_altsetting = iso ? 2 : 1;
  uvc_stream_handle_t *s = open_stream();
  CHECK(uvc_stream_start(s, NULL, NULL, 0) == UVC_SUCCESS && submits == 2);
  return s;
}

/* Stops and starts the handle; the first cancelled request had received the
 * n bytes at b. Retired slots signal drains, not pictures. */
static void restart_stream(uvc_stream_handle_t *s, const uint8_t *b, int n) {
  uvc_stream_handle_t *watched = waiting;
  waiting = NULL;
  drain_received(b, n);
  CHECK(uvc_stream_stop(s) == UVC_SUCCESS);
  CHECK(uvc_stream_start(s, NULL, NULL, 0) == UVC_SUCCESS && submits == 2);
  waiting = watched;
  retired = 0;
}

/* One image byte, distinct PTS, SCR and metadata. */
static void packet(uvc_stream_handle_t *s, uint8_t flags, uint8_t value) {
  uint8_t p[] = {13, flags | UVC_STREAM_PTS | UVC_STREAM_SCR,
                 value + 10,0,0,0, value + 20,0,0,0,0,0, value + 30, value};
  _uvc_process_payload(s, p, sizeof(p));
}

/* What a case wants an isochronous transfer to hold, in a build that allows
 * LIBUVC_PACKETS_PER_TRANSFER_MAX of them. */
static int packets(int wanted) {
  return wanted < LIBUVC_PACKETS_PER_TRANSFER_MAX ? wanted : LIBUVC_PACKETS_PER_TRANSFER_MAX;
}

/* One packet's result: n bytes, copied from b unless they are in the buffer. */
struct iso_packet { int status, n; const uint8_t *b; };
enum { NOT_REPORTED = -1 }; /* the backend leaves what the submission set */

static void report_packet(struct libusb_transfer *t, int i, struct iso_packet p) {
  CHECK(i < t->num_iso_packets);
  if (p.b)
    memcpy(libusb_get_iso_packet_buffer_simple(t, i), p.b, p.n);
  if (p.status != NOT_REPORTED) {
    t->iso_packet_desc[i].status = p.status;
    t->iso_packet_desc[i].actual_length = p.n;
  }
}

/* Reports two packets in t, for the caller to set its status and complete it.
 * With one packet per transfer, the first completes here on its own and t is left
 * with the second. An empty good packet says nothing and needs no transfer. */
static void report_packets(struct libusb_transfer *t, struct iso_packet first,
                           struct iso_packet second) {
  t->actual_length = 0; /* libusb reports isochronous progress per packet. */
  report_packet(t, 0, first);
  if (t->num_iso_packets == 2) {
    report_packet(t, 1, second);
  } else if (second.status != LIBUSB_TRANSFER_COMPLETED || second.n) {
    CHECK(t->num_iso_packets == 1);
    t->status = LIBUSB_TRANSFER_COMPLETED;
    completing = 1;
    t->callback(t);
    CHECK(!completing);
    report_packet(t, 0, second);
  }
}

/* The same n bytes as one completion of pending[0] through the transport:
 * a bulk payload, or the first ISO packet with an empty second packet. */
static void send_bytes(const uint8_t *p, int n) {
  struct libusb_transfer *t = pending[0];
  memcpy(t->buffer, p, n);
  if (t->num_iso_packets)
    report_packets(t, (struct iso_packet){.status = LIBUSB_TRANSFER_COMPLETED, .n = n},
                   (struct iso_packet){.status = LIBUSB_TRANSFER_COMPLETED});
  else
    t->actual_length = n;
  t->status = LIBUSB_TRANSFER_COMPLETED;
  completing = 1;
  t->callback(t);
  CHECK(!completing);
}

/* packet()'s 13-byte header alone, which carries no picture. Right after a full
 * compressed payload only a header length that the camera has used before counts. */
static void show_header(uint8_t flags) {
  send_bytes((uint8_t[13]){13, flags | UVC_STREAM_PTS | UVC_STREAM_SCR | UVC_STREAM_EOF}, 13);
}

/* packet()'s payload, delivered through the transport. */
static void send_packet(uint8_t flags, uint8_t value) {
  uint8_t p[] = {13, flags | UVC_STREAM_PTS | UVC_STREAM_SCR,
                 value + 10,0,0,0, value + 20,0,0,0,0,0, value + 30, value};
  send_bytes(p, sizeof(p));
}

static void check_picture(uvc_frame_t *f, unsigned seq, uint8_t value) {
  CHECK(f && f->sequence == seq && f->frame_format == UVC_FRAME_FORMAT_H264);
  CHECK(f->data_bytes == 1 && *(uint8_t *)f->data == value);
  CHECK(f->metadata_bytes == 1 && *(uint8_t *)f->metadata == value + 30);
}

static void picture(uvc_stream_handle_t *s, unsigned seq, uint8_t value) {
  uvc_frame_t *f;
  CHECK(uvc_stream_get_frame(s, &f, -1) == UVC_SUCCESS);
  check_picture(f, seq, value);
  CHECK(s->hold_pts == value + 10u && s->hold_last_scr == value + 20u);
  CHECK(uvc_stream_get_frame(s, &f, -1) == UVC_SUCCESS && !f);
}

static void forbid_wait(uvc_stream_handle_t *s);

static void rollover(void) {
  uvc_stream_handle_t *s = start_stream(0);
  s->seq = UINT32_MAX;
  packet(s, UVC_STREAM_EOF, 10);
  picture(s, UINT32_MAX, 10);
  packet(s, UVC_STREAM_EOF, 11);
  waiting = s;
  on_wait = forbid_wait;
  uvc_frame_t *f;
  CHECK(uvc_stream_get_frame(s, &f, 0) == UVC_SUCCESS);
  check_picture(f, 0, 11);
  CHECK(uvc_stream_get_frame(s, &f, -1) == UVC_SUCCESS && !f);
  packet(s, UVC_STREAM_EOF, 12);
  picture(s, 1, 12);
  waiting = NULL;
  on_wait = NULL;
  close_stream(s);
}

static void damaged_tail(void) {
  uvc_stream_handle_t *s = start_stream(0);
  uint8_t bad[] = {2, UVC_STREAM_ERR};
  send_bytes(bad, sizeof(bad));
  CHECK(!s->silent_bytes);
  uint8_t data[10] = {2, 0};
  for (int i = 0; i < 4; ++i)
    send_bytes(data, sizeof(data));
  send_packet(UVC_STREAM_EOF, 11);
  uvc_frame_t *f;
  CHECK(uvc_stream_get_frame(s, &f, -1) == UVC_SUCCESS && !f);
  send_packet(UVC_STREAM_FID | UVC_STREAM_EOF, 12);
  picture(s, 2, 12);
  send_bytes((uint8_t[]){2, 0}, 2);
  restart_stream(s, NULL, 0);
  send_packet(UVC_STREAM_EOF, 13);
  CHECK(uvc_stream_get_frame(s, &f, -1) == UVC_SUCCESS && !f);
  send_packet(UVC_STREAM_FID | UVC_STREAM_EOF, 14);
  picture(s, 2, 14);
  close_stream(s);
}

static void boundaries(void) {
  uvc_stream_handle_t *s = start_stream(0);
  uint8_t eof[] = {2, UVC_STREAM_EOF}, empty[] = {3, UVC_STREAM_EOF, 99};
  packet(s, 0, 1);
  _uvc_process_payload(s, eof, 0);
  CHECK(s->seq == 1 && s->got_bytes == 1 && !s->hold_seq);
  _uvc_process_payload(s, eof, sizeof(eof));
  picture(s, 1, 1);
  _uvc_process_payload(s, empty, sizeof(empty));
  _uvc_process_payload(s, eof, sizeof(eof));
  CHECK(s->seq == 2 && s->hold_seq == 1 && tick == 1);
  packet(s, UVC_STREAM_EOF, 2);
  picture(s, 2, 2);
  packet(s, 0, 3);
  packet(s, UVC_STREAM_FID, 4);
  picture(s, 3, 3);
  packet(s, 0, 5);
  picture(s, 4, 4);
  _uvc_process_payload(s, eof, sizeof(eof));
  picture(s, 5, 5);
  /* Header-only packets of a finished picture carry nothing into the next. */
  uint8_t idle[] = {13, UVC_STREAM_PTS | UVC_STREAM_SCR, 90,0,0,0, 91,0,0,0,0,0, 92};
  uint8_t bare[] = {2, UVC_STREAM_FID | UVC_STREAM_EOF, 6};
  _uvc_process_payload(s, idle, sizeof(idle));
  _uvc_process_payload(s, bare, sizeof(bare));
  uvc_frame_t *f;
  CHECK(uvc_stream_get_frame(s, &f, -1) == UVC_SUCCESS && f && f->sequence == 6);
  CHECK(f->data_bytes == 1 && *(uint8_t *)f->data == 6 && !f->metadata_bytes);
  CHECK(!s->hold_pts && !s->hold_last_scr);
  /* A header longer than its payload is a loss; its flags still name and
   * end the picture. */
  uint8_t truncated[] = {4, UVC_STREAM_FID | UVC_STREAM_EOF};
  packet(s, UVC_STREAM_FID, 7);
  _uvc_process_payload(s, truncated, sizeof(truncated));
  CHECK(s->seq == 8 && s->hold_seq == 6 && !s->got_bytes && !s->frame_had_errors);
  packet(s, UVC_STREAM_EOF, 8);
  picture(s, 8, 8);
  printf("header EOF=1 empty=0 normal=2 FID=3,4 trailing=5 idle=6 truncated=7 lost, 8\n");
  close_stream(s);
}

static void wire_bounds(void) {
  uvc_stream_handle_t *s = start_stream(0);
  uint8_t large[35] = {2, 0};
  memset(large + 2, 77, 32);
  large[34] = 99;
  _uvc_process_payload(s, large, sizeof(large));
  uvc_frame_t *f;
  CHECK(uvc_stream_get_frame(s, &f, -1) == UVC_SUCCESS && !f);
  packet(s, UVC_STREAM_FID | UVC_STREAM_EOF, 11);
  picture(s, 2, 11);
  close_stream(s);

  s = start_stream(0);
  s->frame_format = UVC_FRAME_FORMAT_YUYV;
  _uvc_process_payload(s, large, sizeof(large));
  CHECK(uvc_stream_get_frame(s, &f, -1) == UVC_SUCCESS && f);
  CHECK(f->data_bytes == 32 && !memcmp(f->data, large + 2, 32));
  s->frame_format = UVC_FRAME_FORMAT_H264;
  dev.is_isight = 1;
  uint8_t header[] = {14, 0, 0x11,0x22,0x33,0x44,0xde,0xad,0xbe,0xef,0xde,0xad,0xfa,0xce};
  uint8_t raw[] = {2, UVC_STREAM_ERR, 42};
  _uvc_process_payload(s, header, sizeof(header));
  _uvc_process_payload(s, raw, sizeof(raw));
  header[1] = UVC_STREAM_FID;
  _uvc_process_payload(s, header, sizeof(header));
  CHECK(uvc_stream_get_frame(s, &f, -1) == UVC_SUCCESS && f && f->sequence == 2);
  CHECK(f->data_bytes == sizeof(raw) && !memcmp(f->data, raw, sizeof(raw)));
  _uvc_process_payload(s, large + 2, 33);
  CHECK(uvc_stream_get_frame(s, &f, -1) == UVC_SUCCESS && f && f->sequence == 3);
  CHECK(f->data_bytes == 32 && !memcmp(f->data, large + 2, 32));
  printf("wire 33 dropped; raw and iSight 33 -> 32; iSight raw=3\n");
  close_stream(s);
}

/* A real picture begins with a start code, or with FF D8 FF for MJPEG. */
static uint8_t sized_byte(size_t i) {
  static const uint8_t start_code[] = {0, 0, 0, 1}, jpeg[] = {0xff, 0xd8, 0xff};
  if (dev.streams->frame_format == UVC_FRAME_FORMAT_MJPEG)
    return i < sizeof(jpeg) ? jpeg[i] : i;
  return i < sizeof(start_code) ? start_code[i] : i;
}

/* A 32-byte limit, with the last payload crossing it by at most one. */
static void sized_picture(int bytes, uint8_t end) {
  for (int i = 0; i < bytes; i += 14) {
    int n = bytes - i > 14 ? 14 : bytes - i;
    uint8_t p[16] = {2, i + n == bytes ? end : 0};
    for (int j = 0; j < n; ++j)
      p[2 + j] = sized_byte(i + j);
    send_bytes(p, n + 2);
  }
}

static void sized_poll(uvc_stream_handle_t *s, unsigned seq, size_t bytes) {
  uvc_frame_t *f;
  CHECK(uvc_stream_get_frame(s, &f, -1) == UVC_SUCCESS && f && f->sequence == seq);
  CHECK(f->data_bytes == bytes && f->frame_format == s->frame_format);
  for (size_t i = 0; i < bytes; ++i)
    CHECK(((uint8_t *)f->data)[i] == sized_byte(i));
  CHECK(uvc_stream_get_frame(s, &f, -1) == UVC_SUCCESS && !f);
}

static void oversize_bounds(int iso) {
  const enum uvc_frame_format formats[] = {
    UVC_FRAME_FORMAT_H264, UVC_FRAME_FORMAT_H265, UVC_FRAME_FORMAT_MJPEG
  };
  for (size_t i = 0; i < sizeof(formats) / sizeof(formats[0]); ++i) {
    uvc_stream_handle_t *s = start_stream(iso);
    s->frame_format = formats[i];
    uvc_frame_t *f;
    sized_picture(31, UVC_STREAM_EOF);
    sized_poll(s, 1, 31);
    sized_picture(32, UVC_STREAM_EOF);
    sized_poll(s, 2, 32);
    sized_picture(33, UVC_STREAM_EOF);
    CHECK(uvc_stream_get_frame(s, &f, -1) == UVC_SUCCESS && !f);
    sized_picture(32, 0);
    CHECK(uvc_stream_get_frame(s, &f, -1) == UVC_SUCCESS && !f);
    send_bytes((uint8_t[]){2, UVC_STREAM_EOF}, 2);
    sized_poll(s, 4, 32);
    sized_picture(32, 0);
    CHECK(uvc_stream_get_frame(s, &f, -1) == UVC_SUCCESS && !f);
    send_packet(UVC_STREAM_FID, 11);
    sized_poll(s, 5, 32);
    send_bytes((uint8_t[]){2, UVC_STREAM_FID | UVC_STREAM_EOF}, 2);
    CHECK(uvc_stream_get_frame(s, &f, -1) == UVC_SUCCESS && f && f->sequence == 6);
    CHECK(f->data_bytes == 1 && *(uint8_t *)f->data == 11);
    close_stream(s);
  }
}

/* After an exact fit the same picture goes on, or its last payload fails. */
static void oversize_split(void) {
  for (int run = 0; run < 4; ++run) {
    uvc_stream_handle_t *s = waiting = start_stream(run % 2);
    publications = 0;
    send_packet(UVC_STREAM_EOF, 10); /* leave the last good picture unread */
    sized_picture(32, 0);
    send_packet(UVC_STREAM_EOF | (run / 2 ? UVC_STREAM_ERR : 0), 11);
    printf("publications including unread frame: %d; last length %zu\n",
           publications, s->hold_bytes);
    CHECK(publications == 1);
    picture(s, 1, 10);
    send_packet(UVC_STREAM_EOF, 12);
    picture(s, 3, 12);
    waiting = NULL;
    close_stream(s);
  }
}

static void error_eof(void) {
  uvc_stream_handle_t *s = start_stream(0);
  packet(s, UVC_STREAM_EOF, 1);
  packet(s, 0, 2);
  uint8_t end[] = {2, UVC_STREAM_ERR | UVC_STREAM_EOF};
  _uvc_process_payload(s, end, sizeof(end));
  CHECK(s->seq == 3 && !s->got_bytes && !s->frame_had_errors);
  picture(s, 1, 1);
  packet(s, UVC_STREAM_EOF, 3);
  picture(s, 3, 3);
  printf("header-only ERR EOF: delivered 1,3\n");
  close_stream(s);
}

static void error_fid(void) {
  uvc_stream_handle_t *s = start_stream(0);
  packet(s, 0, 1);
  packet(s, UVC_STREAM_FID | UVC_STREAM_ERR, 2);
  picture(s, 1, 1);
  packet(s, UVC_STREAM_EOF, 3);
  picture(s, 3, 3);
  packet(s, UVC_STREAM_FID, 4);
  packet(s, UVC_STREAM_FID | UVC_STREAM_ERR | UVC_STREAM_EOF, 5);
  CHECK(s->seq == 5 && s->hold_seq == 3 && !s->frame_had_errors);
  packet(s, UVC_STREAM_FID | UVC_STREAM_EOF, 6);
  picture(s, 5, 6);
  printf("ERR on FID and final data: delivered 1,3,5\n");
  close_stream(s);
}

static void damaged(uvc_stream_handle_t *s) {
  packet(s, UVC_STREAM_FID, 2);
  packet(s, UVC_STREAM_FID | UVC_STREAM_ERR, 90);
  packet(s, UVC_STREAM_FID | UVC_STREAM_EOF, 91);
}

static void damage_wait(uvc_stream_handle_t *s) {
  if (waits == 1 && s->seq == 2)
    damaged(s); /* Return from the wait even without a signal. */
  else if (waits == 2)
    packet(s, UVC_STREAM_EOF, 3);
  CHECK(broadcasts == 1 + (waits == 2));
}

static void damage_callback(uvc_frame_t *f, void *arg) {
  uvc_stream_handle_t *s = arg;
  check_picture(f, callbacks ? 3 : 1, callbacks ? 3 : 1);
  CHECK(f->capture_time_finished.tv_sec == callbacks + 1);
  if (++callbacks == 2)
    s->running = 0;
}

static void damage_delivery(int callback, int delayed) {
  uvc_stream_handle_t *s = start_stream(0);
  waiting = s; /* Count every publication signal, the first one included. */
  packet(s, UVC_STREAM_EOF, 1);
  CHECK(broadcasts == 1);
  if (delayed)
    damaged(s);
  on_wait = damage_wait;
  if (callback) {
    s->user_cb = damage_callback;
    s->user_ptr = s;
    _uvc_user_caller(s);
    CHECK(callbacks == 2 && waits == 2);
  } else {
    picture(s, 1, 1);
    if (!delayed) {
      uvc_frame_t *out = &s->frame;
      CHECK(uvc_stream_get_frame(s, &out, 0) == UVC_SUCCESS && !out && waits == 1);
    }
    CHECK(s->seq == 3 && s->hold_seq == 1 && tick == 1);
    CHECK(s->frame.capture_time_finished.tv_sec == 1 && s->frame.capture_time_finished.tv_nsec == 123);
    CHECK(!s->got_bytes && !s->meta_got_bytes && !s->pts && !s->last_scr && !s->frame_had_errors);
    packet(s, UVC_STREAM_EOF, 3);
    picture(s, 3, 3);
  }
  printf("delivered 1,3; damaged 2 skipped; clock=%ld\n", (long)tick);
  waiting = NULL;
  close_stream(s);
}

static void iso_damage(int idle) {
  tick = 0;
  uvc_stream_handle_t *s = start_stream(1);
  struct libusb_transfer *t = pending[0];
  CHECK(t->num_iso_packets == packets(2));
  packet(s, UVC_STREAM_EOF, 1);
  report_packets(t, (struct iso_packet){LIBUSB_TRANSFER_COMPLETED, 3,
                                        (uint8_t[]){2, UVC_STREAM_FID, 2}},
                 (struct iso_packet){.status = LIBUSB_TRANSFER_ERROR});
  t->status = LIBUSB_TRANSFER_COMPLETED;
  completing = 1;
  t->callback(t);
  CHECK(!completing && s->got_bytes == 1 && s->frame_had_errors);
  /* The failed packet may also have been the first one of #3. */
  packet(s, 0, 3);
  picture(s, 1, 1);
  CHECK(tick == 1);
  uint8_t eof[] = {2, UVC_STREAM_EOF};
  _uvc_process_payload(s, eof, sizeof(eof));
  uvc_frame_t *f;
  CHECK(uvc_stream_get_frame(s, &f, -1) == UVC_SUCCESS && !f);
  CHECK(s->hold_seq == 1 && s->seq == 4 && *s->holdbuf == 1);
  /* Loss before the first readable FID must still suppress the tail. */
  if (idle) /* A header-only packet of the finished picture doesn't claim the loss. */
    _uvc_process_payload(s, (uint8_t[]){2, UVC_STREAM_EOH}, 2);
  report_packets(t, (struct iso_packet){.status = LIBUSB_TRANSFER_ERROR},
                 (struct iso_packet){LIBUSB_TRANSFER_COMPLETED, 3,
                                     (uint8_t[]){2, UVC_STREAM_FID | UVC_STREAM_EOF, 4}});
  t->status = LIBUSB_TRANSFER_COMPLETED;
  completing = 1;
  t->callback(t);
  CHECK(!completing && s->hold_seq == 1 && s->seq == 5 && tick == 1);
  packet(s, UVC_STREAM_EOF, 5);
  picture(s, 5, 5);
  printf("ISO final loss and first loss%s: delivered 1,5\n", idle ? " after idle header" : "");
  close_stream(s);
}

enum event { IDLE, END, DATA, ERROR_BIT, TOGGLE, LOSS, EVENTS };

/* Drive one real completion of t. Bits carry the FID and any extra flag;
 * the second ISO descriptor reports an empty packet. */
static void complete(struct libusb_transfer *t, enum event event, uint8_t bits) {
  static const uint8_t flags[EVENTS] = {
    [END] = UVC_STREAM_EOF, [ERROR_BIT] = UVC_STREAM_ERR
  };
  uint8_t data[] = {13, bits | UVC_STREAM_PTS | UVC_STREAM_SCR,
                    12,0,0,0, 22,0,0,0,0,0, 32,2};
  unsigned length = event == LOSS ? 0 : event == DATA ? sizeof(data) : 2;
  if (event == DATA)
    memcpy(t->buffer, data, length);
  else
    memcpy(t->buffer, (uint8_t[]){2, bits | flags[event]}, 2);
  t->status = LIBUSB_TRANSFER_COMPLETED;
  if (t->num_iso_packets) {
    report_packets(t, (struct iso_packet){event == LOSS ? LIBUSB_TRANSFER_ERROR
                                                        : LIBUSB_TRANSFER_COMPLETED, .n = length},
                   (struct iso_packet){.status = LIBUSB_TRANSFER_COMPLETED});
  } else {
    if (event == LOSS) /* Keeps the payload boundary, unlike an overflow. */
      t->status = LIBUSB_TRANSFER_STALL;
    t->actual_length = length;
  }
  completing = 1;
  t->callback(t);
}

/* Partition the wire trace at EOF and at a toggle after data or explicit
 * ERR. An anonymous loss among idle headers belongs to the first attempt
 * with content, or to the next EOF if no content survives. One right before
 * a toggle that closes an attempt may have been the next attempt's first
 * packet, so it fails that one too. */
static unsigned traces;
static void loss_trace(int iso, const enum event order[EVENTS]) {
  ++traces;
  tick = 0;
  uvc_stream_handle_t *s = start_stream(iso);
  packet(s, UVC_STREAM_EOF, 1);
  unsigned seq = 2, held = 1, value = 1;
  uint8_t fid = 0;
  int data = 0, error = 0, lost = 0, unplaced = 0;
  char trace[EVENTS + 1] = {0};
  for (int i = 0; i < EVENTS; ++i)
    trace[i] = "IEDXTL"[order[i]];
  for (int i = 0; i <= EVENTS; ++i) {
    enum event e = i == EVENTS ? END : order[i];
    if (e == TOGGLE)
      fid ^= UVC_STREAM_FID;
    complete(pending[0], e, fid);
    data |= e == DATA;
    error |= e == ERROR_BIT;
    lost |= e == LOSS;
    if (e == END || (e == TOGGLE && (data || error))) {
      if (error || lost) {
        ++seq;
      } else if (data) {
        held = seq++;
        value = 2;
      }
      data = error = 0;
      lost = e == TOGGLE && unplaced;
    }
    unplaced = e == LOSS; /* Every other event has a readable header. */
    if (s->seq != seq || s->hold_seq != held)
      fprintf(stderr, "%s step %d: seq/held %u/%u expected %u/%u\n",
              trace, i, s->seq, s->hold_seq, seq, held);
    CHECK(!completing && s->seq == seq && s->hold_seq == held && tick == value);
    CHECK(s->hold_bytes == 1 && *s->holdbuf == value && s->meta_hold_bytes == 1 &&
          *s->meta_holdbuf == value + 30 && s->hold_pts == value + 10 &&
          s->hold_last_scr == value + 20 && s->capture_time_finished.tv_sec == value &&
          s->capture_time_finished.tv_nsec == 123);
  }
  picture(s, held, value);
  packet(s, UVC_STREAM_EOF, 7);
  picture(s, seq, 7);
  close_stream(s);
}

static void loss_orders(int iso, enum event order[EVENTS], int depth, unsigned used) {
  if (depth == EVENTS) {
    loss_trace(iso, order);
    return;
  }
  for (int e = 0; e < EVENTS; ++e) {
    if (!(used & (1u << e))) {
      order[depth] = e;
      loss_orders(iso, order, depth + 1, used | (1u << e));
    }
  }
}

/* A retried bulk transfer is a loss unless it timed out with nothing
 * received; an idle timeout must not suppress the next good picture. A
 * partial timeout and any overflow leave the payload boundary unknown, so
 * the completion after them is a loss too, and the next picture is charged.
 * Every picture arrives through the transport. */
static void bulk_retries(void) {
  static const struct { int status, length, lost; unsigned seq; } retries[] = {
    {LIBUSB_TRANSFER_TIMED_OUT, 0, 0, 2}, {LIBUSB_TRANSFER_TIMED_OUT, 3, 1, 2},
    {LIBUSB_TRANSFER_STALL, 0, 1, 3}, {LIBUSB_TRANSFER_OVERFLOW, 0, 1, 3}
  };
  tick = 0;
  uvc_stream_handle_t *s = start_stream(0);
  struct libusb_transfer *t = pending[0];
  unsigned held = 0;
  for (unsigned i = 0; i < sizeof(retries) / sizeof(retries[0]); ++i) {
    memcpy(t->buffer, (uint8_t[]){2, UVC_STREAM_EOH, 9}, 3); /* Same FID. */
    t->status = retries[i].status;
    t->actual_length = retries[i].length;
    completing = 1;
    t->callback(t);
    send_packet(UVC_STREAM_EOF, i + 1);
    if (!retries[i].lost)
      held = i + 1;
    CHECK(!completing && s->seq == retries[i].seq && s->hold_seq == held);
  }
  picture(s, 1, 1);
  uvc_frame_t *f;
  send_packet(UVC_STREAM_EOF, 5);
  CHECK(uvc_stream_get_frame(s, &f, -1) == UVC_SUCCESS && !f && s->seq == 4);
  send_packet(UVC_STREAM_EOF, 6);
  picture(s, 4, 6);
  printf("bulk retries: idle timeout kept 1; partial timeout and overflow with the completion "
         "after each, stall and the charged 5 lost; fresh 6 at 4\n");
  close_stream(s);
}

/* Stop owns cb_mutex when a damaged data EOF completes. The swap must wait
 * for it, so the callback sees running == 0 and retires its transfer. */
static void damage_stop(int iso) {
  tick = 0;
  uvc_stream_handle_t *s = start_stream(iso);
  packet(s, UVC_STREAM_EOF, 1);
  struct libusb_transfer *t = pending[0];
  complete(t, LOSS, 0);
  pending[0] = pending[1]; /* t completes below, so it is no longer in flight. */
  pending[1] = NULL;
  submits = 1;
  stopping = s;
  complete(t, DATA, UVC_STREAM_EOF);
  CHECK(!stopping && completing && !s->running);
  CHECK(!s->transfers[0] && s->transfers[1] == pending[0] && transfers == 1);
  CHECK(s->hold_seq == 1 && s->seq == 3 && tick == 1 && *s->holdbuf == 1);
  completing = 0;
  printf("%s damaged EOF met stop: retired, hold 1\n", iso ? "ISO" : "bulk");
  close_stream(s);
}

/* Names the regression row or sweep combination in progress if a CHECK
 * exits inside it. */
static char during[160];
static void report_during(void) {
  if (during[0])
    fprintf(stderr, "  during %s\n", during);
}

/* One real completion of t carrying n bytes {header_length, EOH | flags,
 * value...}. ISO puts them in the first packet, reported with
 * packet_status, and gives the second packet status cut, or leaves it
 * NOT_REPORTED. */
static uint8_t header_length = 2;
static int packet_status = LIBUSB_TRANSFER_COMPLETED;
static void wire(struct libusb_transfer *t, int status, uint8_t flags,
                 uint8_t value, int n, int cut) {
  CHECK(n <= t->length);
  memset(t->buffer, value, n);
  if (n) {
    t->buffer[0] = header_length;
    t->buffer[1] = UVC_STREAM_EOH | flags;
  }
  if (!t->num_iso_packets)
    t->actual_length = n;
  else
    report_packets(t, (struct iso_packet){.status = packet_status, .n = n}, (struct iso_packet){.status = cut});
  t->status = status;
  completing = 1;
  t->callback(t);
  CHECK(!completing);
}

/* The independent reviews' reproductions: good #1 (byte 11), an optional
 * EOF-less picture, a failed completion that received n bytes, the
 * following payload, a recovery picture (byte 55), then a fresh one (66)
 * with the other FID. After a bulk cut the library cannot tell whether the
 * following completion is the rest of the cut payload, so it is a loss and
 * the recovery picture may be charged with it (recovered 0). The failed
 * completion timed out unless complete; with stale it leaves every earlier
 * result untouched. The first word of each name also runs that row alone as
 * a case name. */
static const struct regression {
  const char *name;
  int iso, cut, buffer, complete, stale, packet_status;
  uint8_t first, buffered, lost, lost_value, n, header, next, next_value, recover;
  unsigned poll, polled, attempt, recovered, fresh;
} regressions[] = {
  {"q0 idle bulk timeout", .cut = LIBUSB_TRANSFER_TIMED_OUT, .buffer = -1,
   .first = UVC_STREAM_EOF, .lost = UVC_STREAM_FID, .lost_value = 33,
   .next = UVC_STREAM_FID | UVC_STREAM_EOF, .next_value = 44,
   .recover = UVC_STREAM_EOF, .poll = 2, .polled = 44, .attempt = 3, .recovered = 3,
   .fresh = 4},
  {"q1 bulk prefix of the next FID", .cut = LIBUSB_TRANSFER_TIMED_OUT, .buffer = 0,
   .first = UVC_STREAM_FID | UVC_STREAM_EOF, .buffered = 20, .lost = UVC_STREAM_FID,
   .lost_value = 33, .n = 8, .next = UVC_STREAM_FID | UVC_STREAM_EOF, .next_value = 44,
   .recover = UVC_STREAM_EOF, .poll = 2, .polled = 20, .attempt = 3, .fresh = 5},
  {"q2 bulk lost EOF, then fresh", .cut = LIBUSB_TRANSFER_TIMED_OUT, .buffer = -1,
   .first = UVC_STREAM_EOF, .lost = UVC_STREAM_FID | UVC_STREAM_EOF, .lost_value = 33,
   .n = 8, .next = UVC_STREAM_EOF, .next_value = 44,
   .recover = UVC_STREAM_FID | UVC_STREAM_EOF, .attempt = 3, .fresh = 4},
  {"q3 ISO lost middle", .iso = 1, .cut = LIBUSB_TRANSFER_TIMED_OUT,
   .buffer = UVC_STREAM_FID, .first = UVC_STREAM_EOF, .buffered = 20,
   .lost = UVC_STREAM_FID, .lost_value = 33, .n = 8,
   .next = UVC_STREAM_FID | UVC_STREAM_EOF, .next_value = 44,
   .recover = UVC_STREAM_EOF, .attempt = 3, .recovered = 3, .fresh = 4},
  {"q4 bulk lost middle", .cut = LIBUSB_TRANSFER_TIMED_OUT,
   .buffer = UVC_STREAM_FID, .first = UVC_STREAM_EOF, .buffered = 20,
   .lost = UVC_STREAM_FID, .lost_value = 33, .n = 8,
   .next = UVC_STREAM_FID | UVC_STREAM_EOF, .next_value = 44,
   .recover = UVC_STREAM_EOF, .attempt = 2, .fresh = 4},
  {"cr1 bulk prefix closes the buffered picture",
   .cut = LIBUSB_TRANSFER_TIMED_OUT, .buffer = UVC_STREAM_FID, .first = UVC_STREAM_EOF,
   .buffered = 7, .lost = 0, .lost_value = 88, .n = 3, .next = UVC_STREAM_EOF,
   .next_value = 2, .recover = UVC_STREAM_FID | UVC_STREAM_EOF, .poll = 2, .polled = 7,
   .attempt = 3, .fresh = 5},
  {"cr2 ISO timeout with a received packet", .iso = 1,
   .cut = LIBUSB_TRANSFER_COMPLETED, .buffer = -1, .first = UVC_STREAM_EOF,
   .lost = UVC_STREAM_FID, .lost_value = 2, .n = 3,
   .next = UVC_STREAM_FID | UVC_STREAM_EOF, .next_value = 4,
   .recover = UVC_STREAM_EOF, .attempt = 3, .recovered = 3, .fresh = 4},
  {"d1c ISO cancelled empty packet in a completed transfer", .iso = 1, .complete = 1,
   .cut = LIBUSB_TRANSFER_CANCELLED, .buffer = UVC_STREAM_FID, .first = UVC_STREAM_EOF,
   .buffered = 20, .lost = UVC_STREAM_FID, .lost_value = 33, .n = 8,
   .next = UVC_STREAM_FID | UVC_STREAM_EOF, .next_value = 44,
   .recover = UVC_STREAM_EOF, .attempt = 3, .recovered = 3, .fresh = 4},
  {"d1t ISO timed-out empty packet in a completed transfer", .iso = 1, .complete = 1,
   .cut = LIBUSB_TRANSFER_TIMED_OUT, .buffer = UVC_STREAM_FID, .first = UVC_STREAM_EOF,
   .buffered = 20, .lost = UVC_STREAM_FID, .lost_value = 33, .n = 8,
   .next = UVC_STREAM_FID | UVC_STREAM_EOF, .next_value = 44,
   .recover = UVC_STREAM_EOF, .attempt = 3, .recovered = 3, .fresh = 4},
  {"d2 bulk cut inside the optional header", .cut = LIBUSB_TRANSFER_TIMED_OUT, .buffer = 0,
   .first = UVC_STREAM_FID | UVC_STREAM_EOF, .buffered = 20,
   .lost = UVC_STREAM_FID | UVC_STREAM_PTS | UVC_STREAM_SCR, .lost_value = 33, .n = 8,
   .header = 12, .next = UVC_STREAM_FID | UVC_STREAM_EOF, .next_value = 44,
   .recover = UVC_STREAM_EOF, .poll = 2, .polled = 20, .attempt = 3, .fresh = 5},
  {"d3 ISO timeout leaves earlier results", .iso = 1, .stale = 1, .buffer = -1,
   .first = UVC_STREAM_EOF, .next = UVC_STREAM_FID | UVC_STREAM_EOF, .next_value = 4,
   .recover = UVC_STREAM_EOF, .attempt = 3, .recovered = 3, .fresh = 4},
  {"d6 ISO timeout with nothing open", .iso = 1, .cut = LIBUSB_TRANSFER_COMPLETED,
   .buffer = -1, .first = UVC_STREAM_EOF, .next = UVC_STREAM_FID | UVC_STREAM_EOF,
   .next_value = 44, .recover = UVC_STREAM_EOF, .attempt = 3, .recovered = 3, .fresh = 4},
  {"d3c ISO completed transfer leaves a packet unreported", .iso = 1, .complete = 1,
   .cut = NOT_REPORTED, .buffer = UVC_STREAM_FID, .first = UVC_STREAM_EOF, .buffered = 20,
   .lost = UVC_STREAM_FID, .lost_value = 33, .n = 8,
   .next = UVC_STREAM_FID | UVC_STREAM_EOF, .next_value = 44,
   .recover = UVC_STREAM_EOF, .attempt = 3, .recovered = 3, .fresh = 4},
  {"d2i ISO cancelled cut packet names its picture", .iso = 1, .complete = 1,
   .packet_status = LIBUSB_TRANSFER_CANCELLED, .cut = LIBUSB_TRANSFER_COMPLETED,
   .buffer = 0, .first = UVC_STREAM_FID | UVC_STREAM_EOF, .buffered = 20,
   .lost = UVC_STREAM_FID, .lost_value = 33, .n = 8,
   .next = UVC_STREAM_FID | UVC_STREAM_EOF, .next_value = 44, .recover = UVC_STREAM_EOF,
   .poll = 2, .polled = 20, .attempt = 4, .recovered = 4, .fresh = 5},
};

static void regression(const struct regression *r) {
  const int done = LIBUSB_TRANSFER_COMPLETED;
  snprintf(during, sizeof(during), "%s", r->name);
  tick = 0;
  uvc_stream_handle_t *s = start_stream(r->iso);
  struct libusb_transfer *t = pending[0];
  uvc_frame_t *f;
  wire(t, done, r->first, 11, 3, done);
  CHECK(uvc_stream_get_frame(s, &f, -1) == UVC_SUCCESS && f && f->sequence == 1);
  CHECK(f->data_bytes == 1 && *(uint8_t *)f->data == 11);
  if (r->buffer >= 0)
    wire(t, done, r->buffer, r->buffered, 3, done);
  int status = r->complete ? done : LIBUSB_TRANSFER_TIMED_OUT;
  if (r->stale) {
    report_packets(t, (struct iso_packet){.status = NOT_REPORTED}, (struct iso_packet){.status = NOT_REPORTED});
    t->status = status;
    completing = 1;
    t->callback(t);
    CHECK(!completing);
  } else {
    header_length = r->header ? r->header : 2;
    packet_status = r->packet_status;
    wire(t, status, r->lost, r->lost_value, r->n, r->cut);
    packet_status = LIBUSB_TRANSFER_COMPLETED;
    header_length = 2;
  }
  wire(t, done, r->next, r->next_value, 3, done);
  CHECK(uvc_stream_get_frame(s, &f, -1) == UVC_SUCCESS);
  if (r->poll)
    CHECK(f && f->sequence == r->poll && f->data_bytes == 1 && *(uint8_t *)f->data == r->polled);
  else
    CHECK(!f);
  CHECK(s->hold_seq == (r->poll ? r->poll : 1) && s->seq == r->attempt);
  CHECK(tick == (r->poll ? 2 : 1) && s->capture_time_finished.tv_sec == tick);
  wire(t, done, r->recover, 55, 3, done);
  CHECK(uvc_stream_get_frame(s, &f, -1) == UVC_SUCCESS);
  if (r->recovered)
    CHECK(f && f->sequence == r->recovered && f->data_bytes == 1 && *(uint8_t *)f->data == 55);
  else
    CHECK(!f);
  wire(t, done, (r->recover ^ UVC_STREAM_FID) | UVC_STREAM_EOF, 66, 3, done);
  CHECK(uvc_stream_get_frame(s, &f, -1) == UVC_SUCCESS && f && f->sequence == r->fresh);
  CHECK(f->data_bytes == 1 && *(uint8_t *)f->data == 66);
  printf("%s: polled %u, next attempt %u, recovered %u, fresh %u\n", r->name, r->poll,
         r->attempt, r->recovered, r->fresh);
  close_stream(s);
  during[0] = 0;
}

/* Whether a case name is the first word of a row name. */
static int row_named(const char *row, const char *name) {
  size_t n = strlen(name);
  return !strncmp(row, name, n) && row[n] == ' ';
}

/* Count, and optionally run, the rows a case name selects. */
static int regression_rows(const char *name, int run) {
  int rows = 0;
  for (size_t i = 0; i < sizeof(regressions) / sizeof(regressions[0]); ++i) {
    const struct regression *r = &regressions[i];
    if (!strcmp(name, "retry_regressions") || row_named(r->name, name)) {
      ++rows;
      if (run)
        regression(r);
    }
  }
  return rows;
}

/* The retry and timeout class: every failed completion shape below, at five
 * stream positions, with received bytes naming the open or the next FID
 * wherever they name one, and with or without EOF. The model states which
 * picture each shape loses; every step must match it exactly. */
enum place { BEFORE, MID, TOGGLED, IDLE_HEADER, RESTARTED, PLACES };
static const char *const places[PLACES] = {
  "before a good frame", "mid-frame", "after a FID toggle", "after an idle header",
  "after a restart"
};

static const struct retry_shape {
  const char *name;
  int status, eofable, named;
  int len, headerless;               /* bulk: bytes of {2, flags, 9, 9, 9} */
  struct { int status, data; } pkt[2]; /* ISO: {2, flags, 9 - i} per packet */
} bulk_shapes[] = {
  {"timeout, nothing", .status = LIBUSB_TRANSFER_TIMED_OUT},
  {"timeout, readable prefix", LIBUSB_TRANSFER_TIMED_OUT, 1, 1, .len = 3},
  {"timeout, all data", LIBUSB_TRANSFER_TIMED_OUT, 1, 1, .len = 5},
  {"timeout, cut header", LIBUSB_TRANSFER_TIMED_OUT, .len = 1},
  {"timeout, headerless prefix", LIBUSB_TRANSFER_TIMED_OUT, .len = 3, .headerless = 1},
  {"stall with data", LIBUSB_TRANSFER_STALL, .len = 5},
  {"overflow with data", LIBUSB_TRANSFER_OVERFLOW, .len = 5},
  {"stall without data", .status = LIBUSB_TRANSFER_STALL},
  {"overflow without data", .status = LIBUSB_TRANSFER_OVERFLOW},
  {"terminal error with data", LIBUSB_TRANSFER_ERROR, .len = 5},
}, iso_shapes[] = {
  {"timeout, nothing", .status = LIBUSB_TRANSFER_TIMED_OUT},
  {"timeout, first packet", LIBUSB_TRANSFER_TIMED_OUT, 1, 1,
   .pkt = {{LIBUSB_TRANSFER_COMPLETED, 1}}},
  {"timeout, second packet", LIBUSB_TRANSFER_TIMED_OUT, 1, 1,
   .pkt = {{LIBUSB_TRANSFER_COMPLETED, 0}, {LIBUSB_TRANSFER_COMPLETED, 1}}},
  {"timeout, cut packet reported", LIBUSB_TRANSFER_TIMED_OUT, 1, 1,
   .pkt = {{LIBUSB_TRANSFER_COMPLETED, 1}, {LIBUSB_TRANSFER_TIMED_OUT, 0}}},
  {"timeout, partial packet", LIBUSB_TRANSFER_TIMED_OUT, 1, 1,
   .pkt = {{LIBUSB_TRANSFER_COMPLETED, 0}, {LIBUSB_TRANSFER_TIMED_OUT, 1}}},
  {"timeout, all packets", LIBUSB_TRANSFER_TIMED_OUT, 1, 1,
   .pkt = {{LIBUSB_TRANSFER_COMPLETED, 1}, {LIBUSB_TRANSFER_COMPLETED, 1}}},
  {"timeout, all packets, one failed", LIBUSB_TRANSFER_TIMED_OUT, 0, 1,
   .pkt = {{LIBUSB_TRANSFER_COMPLETED, 1}, {LIBUSB_TRANSFER_ERROR, 1}}},
  {"stall with data", LIBUSB_TRANSFER_STALL, 0, 1, .pkt = {{LIBUSB_TRANSFER_COMPLETED, 1}}},
  {"overflow with data", LIBUSB_TRANSFER_OVERFLOW, 0, 1, .pkt = {{LIBUSB_TRANSFER_COMPLETED, 1}}},
  {"stall without data", .status = LIBUSB_TRANSFER_STALL},
  {"overflow without data", .status = LIBUSB_TRANSFER_OVERFLOW},
  {"terminal error with data", LIBUSB_TRANSFER_ERROR, .pkt = {{LIBUSB_TRANSFER_COMPLETED, 1}}},
};

static struct {
  struct expected {
    unsigned seq;
    size_t bytes, metas;
    uint8_t data[4], meta[4];
    uint32_t pts, scr;
    time_t tick;
  } held, open;
  int has_open, open_lost, pending, fid, unplaced, unaligned, charge;
  unsigned seq, good, lost;
} model;

static void model_check(uvc_stream_handle_t *s) {
  const struct expected *h = &model.held;
  CHECK(s->seq == model.seq && s->hold_seq == h->seq);
  CHECK(s->hold_bytes == h->bytes && !memcmp(s->holdbuf, h->data, h->bytes));
  CHECK(s->meta_hold_bytes == h->metas && !memcmp(s->meta_holdbuf, h->meta, h->metas));
  CHECK(s->hold_pts == h->pts && s->hold_last_scr == h->scr);
  CHECK(s->capture_time_finished.tv_sec == h->tick);
}

static void model_close(void) {
  if (model.open_lost) {
    ++model.lost;
    ++model.seq;
  } else {
    model.held = model.open;
    model.held.seq = model.seq++;
    model.held.tick = ++model.good;
  }
  model.has_open = 0;
}

/* A payload of picture fid arrives: a changed FID closes the open picture,
 * and a loss no header placed since may have been the new picture's head. */
static void model_payload(int fid) {
  if (model.fid != fid) {
    int carried = model.unplaced;
    if (model.has_open)
      model_close();
    else
      carried |= model.pending;
    model.pending = carried;
  }
  model.unplaced = 0;
  if (!model.has_open) {
    memset(&model.open, 0, sizeof(model.open));
    model.has_open = 1;
    model.open_lost = model.pending | model.charge;
    model.pending = model.charge = 0;
  }
  model.fid = fid;
}

static void model_data(int fid, uint8_t value, int eof) {
  model_payload(fid);
  model.open.data[model.open.bytes++] = value;
  if (eof)
    model_close();
}

static void model_lost(int fid, int eof) {
  model_payload(fid);
  model.open_lost = 1;
  if (eof)
    model_close();
}

static void model_anonymous(void) {
  if (model.has_open)
    model.open_lost = 1;
  else
    model.pending = 1;
  model.unplaced = 1;
}

/* A bulk request ended early with bytes, or overflowed: the open picture
 * fails, the next one that opens is charged with the rest of the payload
 * whether or not it comes, and no payload start is known. */
static void model_rest(void) {
  model.open_lost |= model.has_open;
  model.charge = 1;
  model.unaligned = 1;
}

/* A full packet() payload of picture fid, through the transport. While the
 * bulk payload boundary is unknown the payload is a loss; it ends short, so
 * the boundary is known after it. */
static void device(uvc_stream_handle_t *s, int fid, int eof, uint8_t value) {
  if (model.unaligned) {
    model_anonymous();
    model.unaligned = 0;
  } else {
    model_payload(fid);
    model.open.meta[model.open.metas++] = value + 30;
    model.open.pts = value + 10;
    model.open.scr = value + 20;
    model_data(fid, value, eof);
  }
  send_packet((fid ? UVC_STREAM_FID : 0) | (eof ? UVC_STREAM_EOF : 0), value);
  model_check(s);
}

static void forbid_wait(uvc_stream_handle_t *s) {
  (void)s;
  CHECK(!"a failed transfer must never leave a consumer waiting");
}

static int shape_named(int iso, const struct retry_shape *k) {
  if (!iso || k->status == LIBUSB_TRANSFER_ERROR)
    return k->named;
  return k->pkt[0].data || k->pkt[1].data;
}

/* One real completion of pending[0] in the given shape. */
static void fire(uvc_stream_handle_t *s, int iso, const struct retry_shape *k, int fid, int eof) {
  struct libusb_transfer *t = pending[0];
  uint8_t flags = UVC_STREAM_EOH | (fid ? UVC_STREAM_FID : 0);
  int terminal = k->status == LIBUSB_TRANSFER_ERROR;
  if (!iso) {
    uint8_t p[] = {k->headerless ? 0 : 2, flags | (eof ? UVC_STREAM_EOF : 0), 9, 9, 9};
    memcpy(t->buffer, p, sizeof(p));
    t->actual_length = k->len;
    if (k->status == LIBUSB_TRANSFER_TIMED_OUT && k->len && k->named)
      model_lost(fid, eof);
    else if (k->len ? k->status == LIBUSB_TRANSFER_TIMED_OUT
                    : k->status == LIBUSB_TRANSFER_STALL)
      model_anonymous();
    if (k->len || k->status == LIBUSB_TRANSFER_OVERFLOW)
      model_rest(); /* Each shape ends short of a full request. */
  } else {
    int last = k->pkt[1].data ? 1 : 0;
    uint8_t p[2][3];
    struct iso_packet sent[2];
    for (int i = 0; i < 2; ++i) {
      int status = k->pkt[i].status, end = eof && i == last;
      memcpy(p[i], (uint8_t[]){2, flags | (end ? UVC_STREAM_EOF : 0), 9 - i}, 3);
      sent[i] = (struct iso_packet){status, k->pkt[i].data ? sizeof(p[i]) : 0, p[i]};
      if (terminal)
        continue;
      if (status == LIBUSB_TRANSFER_COMPLETED) {
        if (k->pkt[i].data)
          model_data(fid, 9 - i, end);
      } else if (status == LIBUSB_TRANSFER_TIMED_OUT && k->pkt[i].data) {
        model_lost(fid, end);
      } else {
        model_anonymous(); /* A failed packet is a loss, empty or not. */
      }
    }
    model_anonymous(); /* The transfer ended early, open picture or not. */
    report_packets(t, sent[0], sent[1]);
  }
  t->status = k->status;
  if (terminal) { /* The library retires the slot instead of resubmitting. */
    pending[0] = pending[1];
    pending[1] = NULL;
    submits = 1;
    retired = 1;
  }
  completing = !terminal;
  t->callback(t);
  CHECK(!completing);
  if (terminal)
    CHECK(!s->transfers[0] && transfers == 1);
}

static unsigned combos;
static void retry_combo(int iso, const struct retry_shape *k, enum place at, int next, int eof) {
  ++combos;
  snprintf(during, sizeof(during), "%s %s, %s, %s FID%s", iso ? "ISO" : "bulk", k->name,
           places[at], next ? "next" : "same", eof ? ", EOF" : "");
  tick = 0;
  memset(&model, 0, sizeof(model));
  model.seq = 1;
  uvc_stream_handle_t *s = start_stream(iso);
  waiting = s;
  on_wait = forbid_wait;
  device(s, 0, 1, 1);
  if (at == MID) {
    device(s, 1, 0, 2);
  } else if (at == TOGGLED) {
    device(s, 1, 0, 2);
    device(s, 0, 0, 3);
  } else if (at == IDLE_HEADER) {
    send_bytes((uint8_t[]){2, UVC_STREAM_EOH}, 2);
  } else if (at == RESTARTED) {
    drain_transfers();
    CHECK(uvc_stream_stop(s) == UVC_SUCCESS);
    CHECK(uvc_stream_start(s, NULL, NULL, 0) == UVC_SUCCESS && submits == 2);
    memset(&model.held, 0, sizeof(model.held));
    model.seq = 1;
    model.charge = iso; /* An isochronous camera did not wait. */
  }
  model_check(s);
  fire(s, iso, k, model.fid ^ next, eof);
  model_check(s);
  /* Finish the open picture or send a new one, then two more; by the third
   * any loss is placed and the picture is accepted. */
  device(s, model.has_open ? model.fid : !model.fid, 1, 4);
  device(s, !model.fid, 1, 5);
  device(s, !model.fid, 1, 6);
  uvc_frame_t *f;
  CHECK(uvc_stream_get_frame(s, &f, -1) == UVC_SUCCESS && f && f->sequence == model.held.seq);
  CHECK(f->data_bytes == 1 && *(uint8_t *)f->data == 6);
  waiting = NULL;
  on_wait = NULL;
  close_stream(s);
  during[0] = 0;
}

static void retry_sweep(int iso) {
  const struct retry_shape *shapes = iso ? iso_shapes : bulk_shapes;
  size_t count = iso ? sizeof(iso_shapes) / sizeof(iso_shapes[0])
                     : sizeof(bulk_shapes) / sizeof(bulk_shapes[0]);
  unsigned lost = 0;
  for (size_t i = 0; i < count; ++i) {
    for (int at = 0; at < PLACES; ++at)
      for (int next = 0; next <= shape_named(iso, &shapes[i]); ++next)
        for (int eof = 0; eof <= shapes[i].eofable; ++eof) {
          retry_combo(iso, &shapes[i], at, next, eof);
          lost += model.lost;
        }
  }
  printf("%s retries: %u combinations, %u lost pictures, the third picture after each "
         "fault accepted through the transport\n", iso ? "ISO" : "bulk", combos, lost);
  CHECK(combos == (iso ? 150 : 80) && lost == (iso ? 168u : 127u));
}

static void restart(int late) {
  uvc_stream_handle_t *s = start_stream(0);
  for (int i = 1; i <= 3; ++i) {
    packet(s, UVC_STREAM_EOF, i);
    picture(s, i, i);
  }
  packet(s, UVC_STREAM_FID, 4);
  packet(s, UVC_STREAM_FID | UVC_STREAM_ERR, 5);
  if (late) {
    CHECK(uvc_stream_stop(s) == UVC_ERROR_TIMEOUT && timeouts == LIBUVC_STREAM_STOP_TIMEOUT_ATTEMPTS);
    CHECK(uvc_stream_start(s, NULL, NULL, 0) == UVC_ERROR_BUSY);
    CHECK(s->got_bytes == 1 && s->hold_seq == 3 && s->frame_had_errors);
    uvc_stream_close(s);
    CHECK(!dev.streams && dev.has_quarantined_stream && dev.claimed && transfers == 2);
    struct libusb_transfer *t = pending[--submits];
    pending[submits] = NULL;
    t->status = LIBUSB_TRANSFER_COMPLETED;
    t->actual_length = 2;
    memcpy(t->buffer, (uint8_t[]){2, UVC_STREAM_FID | UVC_STREAM_EOF}, 2);
    t->callback(t);
    drain_transfers();
    CHECK(!transfers && !s->transfers[0] && !s->transfers[1] && submit_attempts == 2);
    fail_transfer = 1; /* A mistaken restart must not submit after unlink. */
    CHECK(uvc_stream_start(s, NULL, NULL, 0) == UVC_ERROR_BUSY);
    CHECK(s->hold_seq == 3 && s->seq == 5 && !releases && !attaches);
    printf("timeout: pending and drained quarantine busy; retained until process exit\n");
    /* Only process exit frees a quarantined handle. Its transfers have drained,
     * so hand it back to the normal close to free it for the leak check. */
    dev.has_quarantined_stream = 0;
    DL_APPEND(dev.streams, s);
    close_stream(s);
    return;
  }
  drain_transfers();
  CHECK(uvc_stream_stop(s) == UVC_SUCCESS);
  watch_restart(s);
  CHECK(uvc_stream_start(s, NULL, NULL, 0) == UVC_SUCCESS && !restarting);
  uvc_frame_t *out;
  CHECK(uvc_stream_get_frame(s, &out, -1) == UVC_SUCCESS && !out);
  packet(s, UVC_STREAM_EOF, 7);
  picture(s, 1, 7);
  /* After another clean restart, a loss before the first header stays with
   * the first picture: the old attempt's FID no longer counts. */
  packet(s, UVC_STREAM_ERR, 8);
  drain_transfers();
  CHECK(uvc_stream_stop(s) == UVC_SUCCESS);
  watch_restart(s);
  CHECK(uvc_stream_start(s, NULL, NULL, 0) == UVC_SUCCESS && !restarting);
  complete(pending[0], LOSS, 0);
  packet(s, UVC_STREAM_FID | UVC_STREAM_EOF, 9);
  CHECK(!completing && s->seq == 2 && !s->hold_seq);
  packet(s, UVC_STREAM_EOF, 10);
  picture(s, 2, 10);
  /* A bulk camera waits for requests, so a restart doesn't end a cut: the
   * payload start stays unknown, and the cut's charges still apply. */
  packet(s, UVC_STREAM_FID, 12);
  wire(pending[0], LIBUSB_TRANSFER_TIMED_OUT, 0, 9, 1, 0);
  CHECK(s->loss_unplaced && s->bulk_unaligned && s->fail_next);
  kept_position = 1;
  drain_transfers();
  CHECK(uvc_stream_stop(s) == UVC_SUCCESS);
  watch_restart(s);
  CHECK(uvc_stream_start(s, NULL, NULL, 0) == UVC_SUCCESS && !restarting);
  wire(pending[0], LIBUSB_TRANSFER_COMPLETED, UVC_STREAM_FID | UVC_STREAM_EOF, 11, 3, 0);
  CHECK(uvc_stream_get_frame(s, &out, -1) == UVC_SUCCESS && !out && s->seq == 1);
  wire(pending[0], LIBUSB_TRANSFER_COMPLETED, UVC_STREAM_EOF, 13, 3, 0);
  CHECK(uvc_stream_get_frame(s, &out, -1) == UVC_SUCCESS && !out && s->seq == 2);
  wire(pending[0], LIBUSB_TRANSFER_COMPLETED, UVC_STREAM_FID | UVC_STREAM_EOF, 14, 3, 0);
  CHECK(uvc_stream_get_frame(s, &out, -1) == UVC_SUCCESS && out && out->sequence == 2);
  CHECK(out->data_bytes == 1 && *(uint8_t *)out->data == 14);
  printf("poll 1,2,3 -> clean restart -> empty, fresh 1; restart, lost 1, fresh 2; "
         "restart after a cut, possible rest and charged 1 lost, fresh 2\n");
  close_stream(s);
}

/* The rest of a cut payload: a bulk timeout cuts a payload of #2 after its
 * two flag bytes, and the device then sends the rest of that payload as the
 * next transfer. The rest has no header, though its first bytes read like
 * one; it must never be parsed. The loss of the rest is charged to #3
 * whether or not the cut payload ended #2. */
static const struct rest_row {
  const char *name;
  int final; /* the cut payload is #2's last one, with EOF */
  uint8_t flags; /* the rest's second byte */
} rests[] = {
  {"R1 rest reads as an EOF header", 0, UVC_STREAM_FID | UVC_STREAM_EOF},
  {"R2 rest of a cut final payload", 1, 0},
  {"R3 rest reads as a header", 0, 0},
};

static void rest_step(uvc_stream_handle_t *s, unsigned poll, uint8_t value,
                      unsigned held, unsigned next) {
  uvc_frame_t *f;
  CHECK(uvc_stream_get_frame(s, &f, -1) == UVC_SUCCESS);
  if (poll)
    CHECK(f && f->sequence == poll && f->data_bytes == 1 && *(uint8_t *)f->data == value);
  else
    CHECK(!f);
  CHECK(s->hold_seq == held && s->seq == next && broadcasts == tick);
  for (size_t i = 0; i < s->hold_bytes; ++i)
    CHECK(s->holdbuf[i] != 0xee);
}

static void rest_row(const struct rest_row *r) {
  const int done = LIBUSB_TRANSFER_COMPLETED;
  snprintf(during, sizeof(during), "%s", r->name);
  tick = 0;
  broadcasts = 0;
  uvc_stream_handle_t *s = start_stream(0);
  struct libusb_transfer *t = pending[0];
  waiting = s;
  wire(t, done, UVC_STREAM_EOF, 11, 3, done);
  rest_step(s, 1, 11, 1, 2);
  if (r->final) {
    wire(t, done, UVC_STREAM_FID, 20, 3, done);
    rest_step(s, 0, 0, 1, 2);
  }
  wire(t, LIBUSB_TRANSFER_TIMED_OUT, UVC_STREAM_FID | (r->final ? UVC_STREAM_EOF : 0), 21, 2, done);
  rest_step(s, 0, 0, 1, r->final ? 3 : 2);
  memcpy(t->buffer, (uint8_t[]){2, r->flags, 0xee, 0xee, 0xee, 0xee, 0xee}, 7);
  t->actual_length = 7;
  t->status = done;
  completing = 1;
  t->callback(t);
  CHECK(!completing);
  rest_step(s, 0, 0, 1, r->final ? 3 : 2);
  if (!r->final) {
    wire(t, done, UVC_STREAM_FID | UVC_STREAM_EOF, 22, 3, done);
    rest_step(s, 0, 0, 1, 3);
  }
  wire(t, done, UVC_STREAM_EOF, 33, 3, done);
  rest_step(s, 0, 0, 1, 4);
  wire(t, done, UVC_STREAM_FID | UVC_STREAM_EOF, 44, 3, done);
  rest_step(s, 4, 44, 4, 5);
  printf("%s: delivered 1,4; #2 and #3 lost\n", r->name);
  waiting = NULL;
  close_stream(s);
  during[0] = 0;
}

/* Scripted bulk completions with the publications the rule allows. Each
 * step is one completion of the current slot: its status and the bytes it
 * received; a terminal ERROR retires the slot and later steps use the other.
 * A picture publishes only if every payload of it arrived as one completion
 * that began a payload; a loss no header names is charged per the
 * drop-both decision. Expected: sequence, first byte and length of each
 * publication, in order; the first byte is the one after a start code, if there
 * is one. The first word of a name runs that row alone. The raw rows are about
 * full requests, which end a payload at once only if the pictures are raw. */
#define STEP(status, ...) {status, sizeof((uint8_t[]){__VA_ARGS__}), {__VA_ARGS__}}
#define EMPTY(status) {status, 0, {0}}
#define X6(v) v, v, v, v, v, v
#define X14(v) X6(v), X6(v), v, v
#define S14(v) 0, 0, 1, X6(v), v, v, v, v, v /* the same behind a start code */
/* Stop and start the handle; the first cancelled request had received the
 * step's bytes. A bulk camera then goes on where it was. In a raced restart
 * every request completes empty before its cancellation takes effect. */
enum { RESTART = 100, RACED_RESTART = 105 };
struct script_step { int status; size_t n; uint8_t b[16]; };
static const struct script_row {
  const char *name;
  struct script_step steps[16];
  struct { unsigned seq; uint8_t first; size_t bytes; } pubs[4];
  int iso, raw;
} sync_rows[] = {
  {"s1 abandoned rest, a fresh full payload follows",
   {STEP(0, 2, 0x82, 11), STEP(2, 2, 0x83, X6(33)), STEP(0, 2, 0x80, X14(44)),
    STEP(0, 2, 0x82, 55), STEP(0, 2, 0x83, 66), STEP(0, 2, 0x82, 77), EMPTY(-1)},
   .pubs = {{1, 11, 1}, {4, 77, 1}}},
  {"s2 a timeout that filled the request leaves no rest",
   {STEP(0, 2, 0x82, 11), STEP(2, 2, 0x83, X14(33)), STEP(0, 2, 0x80, X14(44)),
    STEP(0, 2, 0x82, 55), STEP(0, 2, 0x83, 66), EMPTY(-1)},
   .pubs = {{1, 11, 1}, {3, 44, 15}, {4, 66, 1}}, .raw = 1},
  {"s12 the same, compressed, once the camera has shown that it splits its pictures",
   {STEP(0, 2, 0x80, S14(11)), STEP(0, 2, 0x80, X14(12)), STEP(0, 2, 0x82, 13),
    STEP(2, 2, 0x83, S14(33)), STEP(0, 2, 0x80, S14(44)),
    STEP(0, 2, 0x82, 55), STEP(0, 2, 0x83, 66), EMPTY(-1)},
   .pubs = {{1, 11, 29}, {3, 44, 15}, {4, 66, 1}}},
  {"s14 the same, before that: the second payload may be the rest of the first",
   {STEP(0, 2, 0x82, 11), STEP(2, 2, 0x83, S14(33)), STEP(0, 2, 0x80, S14(44)),
    STEP(0, 2, 0x82, 55), STEP(0, 2, 0x83, 66), EMPTY(-1)},
   .pubs = {{1, 11, 1}, {4, 66, 1}}},
  {"s3 the rest shares a completion with the next payload",
   {STEP(0, 2, 0x82, 11), STEP(2, 2, 0x83, X6(33)),
    STEP(0, X6(33), 33, 33, 2, 0x80, X6(44)), STEP(0, 2, 0x82, 55, 55, 55, 55, 55),
    STEP(0, 2, 0x83, 66), STEP(0, 2, 0x82, 77), EMPTY(-1)},
   .pubs = {{1, 11, 1}, {4, 77, 1}}},
  {"s4 a stall before the rest",
   {STEP(0, 2, 0x82, 11), STEP(2, 2, 0x83, X6(33)), EMPTY(4), STEP(0, 2, 0x82, 44),
    STEP(0, 2, 0x83, 55), STEP(0, 2, 0x82, 66), EMPTY(-1)},
   .pubs = {{1, 11, 1}, {4, 66, 1}}},
  {"s5 a failed slot's continuation on the other slot",
   {STEP(0, 2, 0x82, 11), STEP(1, 2, 0x81, X6(33)), STEP(0, 2, 0x83, X6(0xee)),
    STEP(0, 2, 0x83, 55), STEP(0, 2, 0x82, 66), EMPTY(-1)},
   .pubs = {{1, 11, 1}, {3, 66, 1}}},
  {"s6 an empty timeout keeps the payload start unknown",
   {STEP(0, 2, 0x82, 11), STEP(2, 2, 0x83, X6(33)), EMPTY(2),
    STEP(0, 2, 0x83, 0xee, 0xee, 0xee, 0xee, 0xee), STEP(0, 2, 0x82, 44),
    STEP(0, 2, 0x83, 55), EMPTY(-1)},
   .pubs = {{1, 11, 1}, {4, 55, 1}}},
  {"s7 a mid-picture cut on an EOF-less camera, the rest resent",
   {STEP(0, 2, 0x80, 0x11), STEP(0, 2, 0x81, 0x21), STEP(2, 2, 0x81, X6(0x22)), STEP(0, X6(0x22)),
    STEP(0, 2, 0x81, 0x23), STEP(0, 2, 0x80, 0x31), STEP(0, 2, 0x81, 0x41), STEP(0, 2, 0x80, 0x51),
    EMPTY(-1)},
   .pubs = {{1, 0x11, 1}, {4, 0x41, 1}}},
  {"s8 a slot that fails with nothing received",
   {STEP(0, 2, 0x82, 11), EMPTY(1), STEP(0, 2, 0x83, 22), STEP(0, 2, 0x82, 33), EMPTY(-1)},
   .pubs = {{1, 11, 1}, {3, 33, 1}}},
  {"s9 the rest and a short payload fill a request together",
   {STEP(0, 2, 0x82, 11), STEP(2, 2, 0x81, X6(22)), STEP(0, X6(22), 22, 22, 2, 0x83, X6(23)),
    STEP(0, 2, 0x82, 33), STEP(0, 2, 0x83, 44), STEP(0, 2, 0x82, 55), STEP(0, 2, 0x83, 66), EMPTY(-1)},
   .pubs = {{1, 11, 1}, {4, 66, 1}}},
  {"s10 five pictures fill their requests after a cut, then one ends short",
   {STEP(0, 2, 0x82, 11), STEP(2, 2, 0x83, X6(22)), STEP(0, 2, 0x82, X14(40)),
    STEP(0, 2, 0x83, X14(41)), STEP(0, 2, 0x82, X14(42)), STEP(0, 2, 0x83, X14(43)),
    STEP(0, 2, 0x82, X14(44)), STEP(0, 2, 0x83, X6(45)), STEP(0, 2, 0x82, X14(46)),
    STEP(0, 2, 0x83, X14(47)), EMPTY(-1)},
   .pubs = {{1, 11, 1}, {4, 47, 14}}, .raw = 1},
  {"s13 the same, compressed: a picture's first bytes show a payload start",
   {STEP(0, 2, 0x82, 11), STEP(2, 2, 0x83, X6(22)), STEP(0, 2, 0x82, S14(40)),
    STEP(0, 2, 0x83, S14(41)), STEP(0, 2, 0x82, S14(42)), STEP(0, 2, 0x83, 43), EMPTY(-1)},
   .pubs = {{1, 11, 1}, {4, 41, 14}, {5, 42, 14}, {6, 43, 1}}},
  {"s11 eight pictures unread after a cut: thirteen lost",
   {STEP(0, 2, 0x83, 11), STEP(0, 2, 0x80, 12), STEP(2, 2), STEP(0, 2, 0x82, X14(40)),
    STEP(0, 2, 0x83, X14(41)), STEP(0, 2, 0x82, X14(42)), STEP(0, 2, 0x83, X14(43)),
    STEP(0, 2, 0x82, X14(44)), STEP(0, 2, 0x83, X14(45)), STEP(0, 2, 0x82, X14(46)),
    STEP(0, 2, 0x83, X6(47)), STEP(0, 2, 0x82, 48), STEP(0, 2, 0x83, 49), STEP(0, 2, 0x82, 50),
    EMPTY(-1)},
   .pubs = {{1, 11, 1}, {4, 50, 1}}},
  {"m1 ISO: a loss joins two maximum-size pictures, the second one's end follows",
   {STEP(0, 2, 0x82, 11), STEP(0, 2, 0x81, X14(21)), EMPTY(4), STEP(0, 2, 0x81, X14(31)),
    STEP(0, 2, 0x81, X14(32)), STEP(0, 2, 0x83, 33, 33, 33, 33), STEP(0, 2, 0x82, 44), EMPTY(-1)},
   .pubs = {{1, 11, 1}, {3, 44, 1}}, .iso = 1},
  {"m2 bulk: the same loss on an EOF-less camera",
   {STEP(0, 2, 0x82, 11), STEP(0, 2, 0x81, X14(21)), EMPTY(4), STEP(0, 2, 0x81, X14(31)),
    STEP(0, 2, 0x81, X14(32)), STEP(0, 2, 0x81, 33, 33, 33, 33), STEP(0, 2, 0x82, 44), EMPTY(-1)},
   .pubs = {{1, 11, 1}, {3, 44, 1}}, .raw = 1},
  {"m3 the same, compressed: the loss came in an open payload, so the next one is charged",
   {STEP(0, 2, 0x82, 11), STEP(0, 2, 0x81, S14(21)), EMPTY(4), STEP(0, 2, 0x81, X14(31)),
    STEP(0, 2, 0x81, X14(32)), STEP(0, 2, 0x81, 33, 33, 33, 33), STEP(0, 2, 0x82, 44),
    STEP(0, 2, 0x83, 55), EMPTY(-1)},
   .pubs = {{1, 11, 1}, {4, 55, 1}}},
  {"o1 an overflow that reports nothing hides a cut payload",
   {STEP(0, 2, 0x82, 11), EMPTY(6), STEP(0, 2, 0x83, X6(0xee)), STEP(0, 2, 0x83, 33),
    STEP(0, 2, 0x82, 44), EMPTY(-1)},
   .pubs = {{1, 11, 1}, {3, 44, 1}}},
  {"o2 an overflow inside a picture",
   {STEP(0, 2, 0x82, 11), STEP(0, 2, 0x81, 22), EMPTY(6), STEP(0, X6(0xee)), STEP(0, 2, 0x83, 23),
    STEP(0, 2, 0x82, 33), STEP(0, 2, 0x83, 44), EMPTY(-1)},
   .pubs = {{1, 11, 1}, {4, 44, 1}}},
  {"e1 an empty EOF after a cut and its rest doesn't pay the charge",
   {STEP(0, 2, 0x82, 11), STEP(2, 2, 0x83, X6(33)), STEP(0, X6(0xee), 0xee), STEP(0, 2, 0x83),
    STEP(0, 2, 0x82, 44), STEP(0, 2, 0x83, 55), EMPTY(-1)},
   .pubs = {{1, 11, 1}, {4, 55, 1}}},
  {"e2 an empty EOF with the error bit doesn't pay it either",
   {STEP(0, 2, 0x82, 11), STEP(2, 2, 0x83, X6(33)), STEP(0, X6(0xee), 0xee), STEP(0, 2, 0xc3),
    STEP(0, 2, 0x82, 44), STEP(0, 2, 0x83, 55), EMPTY(-1)},
   .pubs = {{1, 11, 1}, {5, 55, 1}}},
  {"e3 an empty payload with the error bit leaves the charge to its picture's data",
   {STEP(0, 2, 0x82, 11), STEP(2, 2, 0x83, X6(33)), STEP(0, X6(0xee), 0xee), STEP(0, 2, 0xc0),
    STEP(0, 2, 0x82, 44), STEP(0, 2, 0x83, 55), STEP(0, 2, 0x82, 66), EMPTY(-1)},
   .pubs = {{1, 11, 1}, {4, 55, 1}, {5, 66, 1}}},
  {"a1 abandoned rest after a cut EOF payload",
   {STEP(0, 2, 0x82, 0x11), STEP(2, 2, 0x83), STEP(0, 2, 0x80, 0x31), STEP(0, 2, 0x82, 0x32),
    STEP(0, 2, 0x83, 0x44), EMPTY(-1)},
   .pubs = {{1, 0x11, 1}, {4, 0x44, 1}}},
  {"a2 abandoned rest on an EOF-less camera",
   {STEP(0, 2, 0x80, 0x11), STEP(2, 2, 0x80), STEP(0, 2, 0x81, 0x21), STEP(0, 2, 0x81, 0x22),
    STEP(0, 2, 0x80, 0x31), STEP(0, 2, 0x81, 0x41), STEP(0, 2, 0x80, 0x51), EMPTY(-1)},
   .pubs = {{3, 0x31, 1}, {4, 0x41, 1}}},
}, restart_rows[] = {
  {"p1 bulk restart inside a picture",
   {STEP(0, 2, 0x82, 11), STEP(0, 2, 0x81, 22), EMPTY(RESTART), STEP(0, 2, 0x83, 33),
    STEP(0, 2, 0x82, 44), EMPTY(-1)},
   .pubs = {{1, 11, 1}, {2, 44, 1}}},
  {"p2 bulk restart after a cut, its rest reads like a header",
   {STEP(0, 2, 0x82, 11), STEP(2, 2, 0x83, X6(33)), EMPTY(RESTART), STEP(0, 2, 0x83, X6(0xee)),
    STEP(0, 2, 0x82, 44), STEP(0, 2, 0x83, 55), EMPTY(-1)},
   .pubs = {{1, 11, 1}, {2, 55, 1}}},
  {"p3 bulk restart inside a picture, a fresh one follows",
   {STEP(0, 2, 0x82, 11), STEP(0, 2, 0x81, 22), EMPTY(RESTART), STEP(0, 2, 0x82, 33), EMPTY(-1)},
   .pubs = {{1, 11, 1}, {1, 33, 1}}},
  {"p4 bulk restart between pictures",
   {STEP(0, 2, 0x82, 11), EMPTY(RESTART), STEP(0, 2, 0x82, 22), EMPTY(-1)},
   .pubs = {{1, 11, 1}, {1, 22, 1}}},
  {"p5 ISO restart inside a picture",
   {STEP(0, 2, 0x82, 11), STEP(0, 2, 0x81, 22), EMPTY(RESTART), STEP(0, 2, 0x83, 33),
    STEP(0, 2, 0x82, 44), EMPTY(-1)},
   .pubs = {{1, 11, 1}, {2, 44, 1}}, .iso = 1},
  {"p6 ISO restart, the next picture began during the pause",
   {STEP(0, 2, 0x82, 11), EMPTY(RESTART), STEP(0, 2, 0x83, 33), STEP(0, 2, 0x82, 44), EMPTY(-1)},
   .pubs = {{1, 11, 1}, {2, 44, 1}}, .iso = 1},
  {"p7 bulk restart after a loss no header placed",
   {STEP(0, 2, 0x82, 11), EMPTY(4), EMPTY(RESTART), STEP(0, 2, 0x83, 33), STEP(0, 2, 0x82, 44),
    EMPTY(-1)},
   .pubs = {{1, 11, 1}, {2, 44, 1}}},
  {"p8 bulk restart after a picture's header-only start",
   {STEP(0, 2, 0x82, 11), STEP(0, 6, 0x85, 1, 2, 3, 4), EMPTY(RESTART), STEP(0, 2, 0x83, 33),
    STEP(0, 2, 0x82, 44), EMPTY(-1)},
   .pubs = {{1, 11, 1}, {2, 44, 1}}},
  {"p9 ISO restart, an empty EOF doesn't pay the charge",
   {STEP(0, 2, 0x82, 11), EMPTY(RESTART), STEP(0, 2, 0x83), STEP(0, 2, 0x82, 33),
    STEP(0, 2, 0x83, 44), EMPTY(-1)},
   .pubs = {{1, 11, 1}, {2, 44, 1}}, .iso = 1},
  {"p10 bulk stop cuts a payload",
   {STEP(0, 2, 0x82, 11), STEP(RESTART, 2, 0x83, X6(33)), STEP(0, 2, 0x83, X6(0xee)),
    STEP(0, 2, 0x82, 44), STEP(0, 2, 0x83, 55), EMPTY(-1)},
   .pubs = {{1, 11, 1}, {2, 55, 1}}},
  {"p11 bulk, two restarts inside one picture",
   {STEP(0, 2, 0x82, 11), STEP(0, 2, 0x81, 22), EMPTY(RESTART), EMPTY(RESTART),
    STEP(0, 2, 0x83, 33), STEP(0, 2, 0x82, 44), EMPTY(-1)},
   .pubs = {{1, 11, 1}, {2, 44, 1}}},
  {"p13 bulk restart after a loss inside a picture",
   {STEP(0, 2, 0x82, 11), STEP(0, 2, 0x81, 22), EMPTY(4), EMPTY(RESTART), STEP(0, 2, 0x82, 33),
    STEP(0, 2, 0x83, 44), EMPTY(-1)},
   .pubs = {{1, 11, 1}, {2, 44, 1}}},
  {"p14 bulk restart after a loss and an idle header",
   {STEP(0, 2, 0x82, 11), EMPTY(4), STEP(0, 2, 0x80), EMPTY(RESTART), STEP(0, 2, 0x83, 33),
    STEP(0, 2, 0x82, 44), EMPTY(-1)},
   .pubs = {{1, 11, 1}, {2, 44, 1}}},
  {"p15 ISO restart whose requests all completed first",
   {STEP(0, 2, 0x82, 11), EMPTY(RACED_RESTART), STEP(0, 2, 0x83, 33), STEP(0, 2, 0x82, 44), EMPTY(-1)},
   .pubs = {{1, 11, 1}, {2, 44, 1}}, .iso = 1},
  {"p16 ISO restart, an empty payload with the error bit, then its picture's data",
   {STEP(0, 2, 0x82, 11), EMPTY(RESTART), STEP(0, 2, 0xc1), STEP(0, 2, 0x83, 44),
    STEP(0, 2, 0x82, 55), STEP(0, 2, 0x83, 66), EMPTY(-1)},
   .pubs = {{1, 11, 1}, {2, 55, 1}, {3, 66, 1}}, .iso = 1},
  {"p17 bulk restart inside a cut picture: the next one is still charged",
   {STEP(0, 2, 0x82, 11), STEP(0, 2, 0x81, 22), STEP(2, 2, 0x81, X6(23)), EMPTY(RESTART),
    STEP(0, X6(0xee), 0xee), STEP(0, 2, 0x83, 24), STEP(0, 2, 0x82, 33), STEP(0, 2, 0x83, 44), EMPTY(-1)},
   .pubs = {{1, 11, 1}, {3, 44, 1}}},
  {"p18 bulk restart after a loss and a header-only start: that picture pays",
   {STEP(0, 2, 0x82, 11), EMPTY(4), STEP(0, 2, 0x81), EMPTY(RESTART), STEP(0, 2, 0x83, 33),
    STEP(0, 2, 0x82, 44), EMPTY(-1)},
   .pubs = {{1, 11, 1}, {2, 44, 1}}},
  {"p21 bulk restart right after an empty EOF: the same ID starts a new picture",
   {STEP(0, 2, 0x82, 11), STEP(0, 2, 0x81, 22), STEP(0, 2, 0x83), EMPTY(RESTART),
    STEP(0, 2, 0x83, 33), EMPTY(-1)},
   .pubs = {{1, 11, 1}, {2, 22, 1}, {1, 33, 1}}},
}, field_rows[] = {
  {"h1 PTS declared with two field bytes",
   {STEP(0, 2, 0x82, 11), STEP(0, 4, 0x87, 1, 2, 22), STEP(0, 2, 0x82, 33), EMPTY(-1)},
   .pubs = {{1, 11, 1}, {3, 33, 1}}},
  {"h2 SCR declared without its SOF counter",
   {STEP(0, 2, 0x82, 11), STEP(0, 6, 0x8b, 1, 2, 3, 4, 22), STEP(0, 2, 0x82, 33), EMPTY(-1)},
   .pubs = {{1, 11, 1}, {3, 33, 1}}},
  {"h3 PTS and SCR declared with eight field bytes",
   {STEP(0, 2, 0x82, 11), STEP(0, 10, 0x8f, 1, 2, 3, 4, 5, 6, 7, 8, 22),
    STEP(0, 2, 0x82, 33), EMPTY(-1)},
   .pubs = {{1, 11, 1}, {3, 33, 1}}},
  {"h4 header length 2 with PTS declared",
   {STEP(0, 2, 0x82, 11), STEP(0, 2, 0x87, 66), STEP(0, 2, 0x82, 33), EMPTY(-1)},
   .pubs = {{1, 11, 1}, {3, 33, 1}}},
  {"h5 header-only EOF with an invalid SCR",
   {STEP(0, 2, 0x82, 11), STEP(0, 2, 0x81, 22), STEP(0, 2, 0x8b), STEP(0, 2, 0x82, 33), EMPTY(-1)},
   .pubs = {{1, 11, 1}, {3, 33, 1}}},
  {"h6 malformed fields inside a picture",
   {STEP(0, 2, 0x82, 11), STEP(0, 2, 0x81, 22), STEP(0, 4, 0x85, 1, 2, 23),
    STEP(0, 2, 0x83, 24), STEP(0, 2, 0x82, 33), EMPTY(-1)},
   .pubs = {{1, 11, 1}, {3, 33, 1}}},
  {"h7 complete optional fields still publish",
   {STEP(0, 2, 0x82, 11), STEP(0, 12, 0x8f, 1, 2, 3, 4, 5, 6, 7, 8, 9, 10, 22),
    STEP(0, 2, 0x82, 33), EMPTY(-1)},
   .pubs = {{1, 11, 1}, {2, 22, 1}, {3, 33, 1}}},
};

/* What the event thread does while uvc_stream_stop() waits. */
static void complete_stopped(uvc_stream_handle_t *s) {
  s->running = 0;
  waiting = NULL;
  for (int i = 0; i < submits; ++i) {
    struct libusb_transfer *t = pending[i];
    pending[i] = NULL;
    t->status = LIBUSB_TRANSFER_COMPLETED;
    t->actual_length = 0;
    for (int p = 0; p < t->num_iso_packets; ++p) {
      t->iso_packet_desc[p].status = LIBUSB_TRANSFER_COMPLETED;
      t->iso_packet_desc[p].actual_length = 0;
    }
    t->callback(t);
  }
  submits = 0;
  waiting = s;
  s->running = 1;
}

static void script_row(const struct script_row *r) {
  snprintf(during, sizeof(during), "%s", r->name);
  tick = 0;
  broadcasts = 0;
  raw_camera(r->raw);
  uvc_stream_handle_t *s = start_stream(r->iso);
  waiting = s;
  size_t got = 0;
  for (const struct script_step *p = r->steps; p->status >= 0; ++p) {
    if (p->status == RESTART || p->status == RACED_RESTART) {
      if (p->status == RACED_RESTART)
        complete_stopped(s);
      restart_stream(s, p->b, p->n);
      continue;
    }
    struct libusb_transfer *t = pending[0];
    int terminal = p->status == LIBUSB_TRANSFER_ERROR;
    memcpy(t->buffer, p->b, p->n);
    if (r->iso)
      report_packets(t, (struct iso_packet){.status = p->status, .n = p->n},
                     (struct iso_packet){.status = LIBUSB_TRANSFER_COMPLETED});
    t->status = p->status;
    t->actual_length = p->n;
    if (terminal) {
      pending[0] = pending[1];
      pending[1] = NULL;
      submits = 1;
      retired = 1;
    }
    completing = !terminal;
    waiting = terminal ? NULL : s; /* Retiring a slot signals drains, not a picture. */
    t->callback(t);
    waiting = s;
    CHECK(!completing);
    uvc_frame_t *f;
    while (uvc_stream_get_frame(s, &f, -1) == UVC_SUCCESS && f) {
      const uint8_t *first = f->data;
      if (f->data_bytes > 3 && !first[0] && !first[1] && first[2] == 1)
        first += 3;
      CHECK(got < 4 && f->sequence == r->pubs[got].seq && *first == r->pubs[got].first);
      /* A short raw picture is padded. */
      CHECK((r->raw ? s->hold_bytes : f->data_bytes) == r->pubs[got].bytes);
      ++got;
    }
    CHECK(!f && !s->lost);
  }
  CHECK((got == 4 || !r->pubs[got].seq) && broadcasts == tick && tick == (time_t)got);
  printf("%s: %zu published\n", r->name, got);
  waiting = NULL;
  close_stream(s);
  raw_camera(0);
  during[0] = 0;
}

/* iSight sends a picture's image payloads without a header: after a restart
 * inside a picture the next one goes on with it. */
static void isight_header(uint8_t fid) {
  uint8_t header[] = {14, fid, 0x11, 0x22, 0x33, 0x44, 0xde, 0xad,
                      0xbe, 0xef, 0xde, 0xad, 0xfa, 0xce};
  send_bytes(header, sizeof(header));
}

static void poll_byte(uvc_stream_handle_t *s, unsigned seq, uint8_t value) {
  uvc_frame_t *f;
  CHECK(uvc_stream_get_frame(s, &f, -1) == UVC_SUCCESS && !f == !seq);
  if (seq)
    CHECK(f->sequence == seq && f->data_bytes == 1 && *(uint8_t *)f->data == value);
}

static void isight_restart(void) {
  snprintf(during, sizeof(during), "p12 iSight restart inside a picture");
  dev.is_isight = 1;
  tick = 0;
  uvc_stream_handle_t *s = start_stream(0);
  isight_header(UVC_STREAM_FID);
  send_bytes((uint8_t[]){11}, 1);
  isight_header(0); /* ends picture 1 */
  poll_byte(s, 1, 11);
  send_bytes((uint8_t[]){22}, 1);
  drain_transfers();
  CHECK(uvc_stream_stop(s) == UVC_SUCCESS);
  CHECK(uvc_stream_start(s, NULL, NULL, 0) == UVC_SUCCESS && submits == 2);
  send_bytes((uint8_t[]){23}, 1); /* the rest of picture 2 */
  isight_header(UVC_STREAM_FID);
  poll_byte(s, 0, 0);
  send_bytes((uint8_t[]){33}, 1);
  isight_header(0);
  poll_byte(s, 2, 33);
  dev.is_isight = 0;
  close_stream(s);
  printf("%s: 2 published\n", during);
  during[0] = 0;
}

/* An isochronous start that failed after selecting the interface let the
 * camera begin, and nothing received what it sent. The next start charges
 * the first picture like any restart. */
static void failed_start(void) {
  snprintf(during, sizeof(during), "p19 ISO start after one that submitted nothing");
  tick = 0;
  interface.num_altsetting = 2;
  uvc_stream_handle_t *s = open_stream();
  fail_submit = 1;
  submit_refusal = LIBUSB_ERROR_NO_MEM;
  CHECK(uvc_stream_start(s, NULL, NULL, 0) == UVC_ERROR_NO_MEM && !submits && !fail_submit);
  CHECK(uvc_stream_start(s, NULL, NULL, 0) == UVC_SUCCESS && submits == 2);
  send_bytes((uint8_t[]){2, 0x83, 22}, 3); /* the end of picture 1 */
  poll_byte(s, 0, 0);
  send_bytes((uint8_t[]){2, 0x82, 33}, 3);
  poll_byte(s, 2, 33);
  close_stream(s);
  printf("%s: 1 published\n", during);
  during[0] = 0;
}

static void start_callback(uvc_frame_t *f, void *arg) {
  check_picture(f, *(unsigned *)arg, 12);
  ++callbacks;
  rendezvous();
}

/* After a refused start the next one delivers picture seq: the second one if
 * the camera had begun unseen. Returns the size of its packets. */
static unsigned start_delivers(uvc_stream_handle_t *s, unsigned seq, int callback) {
  uvc_frame_callback_t *cb = callback ? start_callback : NULL;
  cancellations = 0;
  CHECK(!pthread_barrier_init(&gate, NULL, 2));
  CHECK(uvc_stream_start(s, cb, &seq, 0) == UVC_SUCCESS && submits == 2 && threads == callback);
  unsigned packet = pending[0]->num_iso_packets ? pending[0]->iso_packet_desc[0].length : 0;
  if (seq == 2)
    send_packet(UVC_STREAM_EOF, 11);
  send_packet(UVC_STREAM_FID | UVC_STREAM_EOF, 12);
  if (callback)
    rendezvous();
  else
    picture(s, seq, 12);
  stop_completes = 1;
  CHECK(uvc_stream_stop(s) == UVC_SUCCESS && callbacks == callback && !threads);
  stop_completes = 0;
  CHECK(!pthread_barrier_destroy(&gate));
  close_stream(s);
  return packet;
}

/* A start whose first request libusb refuses returns the cause, calls nothing
 * and leaves nothing behind. */
static void refused_start(int cause, uvc_error_t result, int iso, int callback) {
  unsigned seq = 1 + iso;
  uvc_frame_callback_t *cb = callback ? start_callback : NULL;
  interface.num_altsetting = 1 + iso;
  callbacks = 0;
  uvc_stream_handle_t *s = open_stream();
  fail_submit = 1;
  submit_refusal = cause;
  CHECK(uvc_stream_start(s, cb, &seq, UVC_STREAM_NOTIFY_LOSS) == result);
  CHECK(!fail_submit && !s->running && !s->user_cb && !callbacks);
  CHECK(!submits && !transfers && !threads && !alt);
  start_delivers(s, seq, callback);
}

/* A SuperSpeed companion that can't be read for lack of memory is not a missing
 * one: the endpoint alone gives a smaller packet than the camera may send. The
 * start fails before it selects the interface, so the camera has not begun. */
static void companion_no_mem(void) {
  uint8_t companion[] = {6, LIBUSB_DT_SS_ENDPOINT_COMPANION, 0, 0, 24, 0};
  struct libusb_endpoint_descriptor ep = {.bEndpointAddress = 0x81, .wMaxPacketSize = 16,
    .extra = companion, .extra_length = sizeof(companion)};
  struct libusb_interface_descriptor alts[2] = {
    {0}, {.bAlternateSetting = 1, .bNumEndpoints = 1, .endpoint = &ep}};
  interface.altsetting = alts;
  interface.num_altsetting = 2;
  for (int callback = 0; callback < 2; ++callback) {
    uvc_stream_handle_t *s = open_stream();
    alt = -1;
    callbacks = 0;
    fail_companion = 1;
    CHECK(uvc_stream_start(s, callback ? start_callback : NULL, NULL, UVC_STREAM_NOTIFY_LOSS) ==
          UVC_ERROR_NO_MEM);
    CHECK(!fail_companion && alt == -1 && !s->running && !s->user_cb && !callbacks);
    CHECK(!submits && !transfers && !threads);
    CHECK(start_delivers(s, 1, callback) == 24);
  }
}

static int start_causes(const char *name) {
  static const struct { const char *name; int cause; uvc_error_t result; } rows[] = {
    {"start_cause_no_device", LIBUSB_ERROR_NO_DEVICE, UVC_ERROR_NO_DEVICE},
    {"start_cause_no_mem", LIBUSB_ERROR_NO_MEM, UVC_ERROR_NO_MEM},
    {"start_cause_busy", LIBUSB_ERROR_BUSY, UVC_ERROR_BUSY},
    {"start_cause_access", LIBUSB_ERROR_ACCESS, UVC_ERROR_ACCESS},
    {"start_cause_io", LIBUSB_ERROR_IO, UVC_ERROR_IO},
    {"start_cause_other", LIBUSB_ERROR_OTHER, UVC_ERROR_OTHER},
    {"start_cause_other", LIBUSB_ERROR_NOT_SUPPORTED, UVC_ERROR_OTHER},
    {"start_cause_other", -1000, UVC_ERROR_OTHER}
  };
  int ran = 0;
  for (size_t i = 0; i < sizeof(rows) / sizeof(rows[0]); ++i)
    for (int run = 0; !strcmp(name, rows[i].name) && run < 4; ++run, ++ran)
      refused_start(rows[i].cause, rows[i].result, run % 2, run / 2);
  return ran;
}

static uvc_device_handle_t *open_whole(int n) {
  uvc_device_handle_t *h = NULL;
  struct whole_camera *c = &whole[n];
  c->dev.ctx = &context;
  c->dev.usb_dev = (libusb_device *)c;
  c->dev.ref += !c->dev.ref; /* the caller's, so it is never freed */
  CHECK(uvc_open(&c->dev, &h) == UVC_SUCCESS && h && c->dev.ref == 2);
  CHECK(threads == 1 && c->opened && c->claimed && c->submitted == control.bNumEndpoints);
  return h;
}

static void whole_closed(int n) {
  struct whole_camera *c = &whole[n];
  CHECK(!c->opened && !c->detached && !c->claimed && !c->submitted && c->dev.ref == 1);
}

static void close_whole(uvc_device_handle_t *h, int n) {
  uvc_close(h);
  whole_closed(n);
}

/* An open that fails leaves everything as it was. */
static void refused_open(int n, uvc_error_t result) {
  uvc_device_handle_t *h = NULL, *open = context.open_devices;
  int had_buffers = buffers, had_transfers = transfers, had_threads = threads;
  whole[n].dev = (uvc_device_t){&context, 1, (libusb_device *)&whole[n]};
  CHECK(uvc_open(&whole[n].dev, &h) == result && !h);
  CHECK(!fail_thread && !fail_submit && !fail_transfer && context.open_devices == open);
  CHECK(buffers == had_buffers && transfers == had_transfers && threads == had_threads);
  whole_closed(n);
}

static int whole_opens(const char *name) {
  uvc_device_handle_t *first, *second;
  if (!strcmp(name, "thread_failure_first_open") || !strcmp(name, "thread_failure_reopen")) {
    for (control.bNumEndpoints = 0; control.bNumEndpoints < 2; ++control.bNumEndpoints) {
      if (!strcmp(name, "thread_failure_reopen"))
        close_whole(open_whole(0), 0);
      fail_thread = 1;
      refused_open(0, UVC_ERROR_NO_MEM);
      close_whole(open_whole(0), 0);
    }
  } else if (!strcmp(name, "thread_failure_second_device")) {
    /* The first camera's thread serves both, until the last one closes. */
    control.bNumEndpoints = 1;
    for (int order = 0; order < 2; ++order) {
      first = open_whole(0);
      fail_thread = 1;
      second = open_whole(1);
      CHECK(fail_thread == 1);
      close_whole(order ? first : second, !order);
      CHECK(threads == 1);
      close_whole(order ? second : first, order);
      CHECK(!threads);
      refused_open(1, UVC_ERROR_NO_MEM);
    }
  } else if (!strcmp(name, "open_status_refused") || !strcmp(name, "open_transfer_refused")) {
    /* Only a thread that this open started ends with it. */
    int submit = !strcmp(name, "open_status_refused");
    int *refusal = submit ? &fail_submit : &fail_transfer;
    uvc_error_t result = submit ? UVC_ERROR_NO_DEVICE : UVC_ERROR_NO_MEM;
    control.bNumEndpoints = 1;
    submit_refusal = LIBUSB_ERROR_NO_DEVICE;
    *refusal = 1;
    refused_open(0, result);
    first = open_whole(0);
    *refusal = 1;
    refused_open(1, result);
    second = open_whole(1);
    close_whole(first, 0);
    close_whole(second, 1);
  } else {
    return 0;
  }
  CHECK(!threads && !buffers && !transfers && !context.open_devices);
  CHECK(!context.has_quarantined_device);
  return 1;
}

/* Without memory for the context libusb must not be started either: nothing
 * would be left to end it. With the caller's libusb context and with an own one. */
static void init_no_mem(void) {
  for (int own = 0; own < 2; ++own) {
    libusb_context *usb_ctx = own ? NULL : (libusb_context *)&usb_contexts;
    uvc_context_t *ctx = NULL;
    fail_calloc = 1;
    CHECK(uvc_init(&ctx, usb_ctx) == UVC_ERROR_NO_MEM);
    CHECK(!fail_calloc && !ctx && !buffers && !usb_contexts);
    CHECK(uvc_init(&ctx, usb_ctx) == UVC_SUCCESS && ctx && usb_contexts == own);
    uvc_exit(ctx);
    CHECK(!buffers && !usb_contexts);
  }
}

/* Only the maximum size ends this camera's raw pictures. A bulk camera waits
 * while stopped, so after a stop between two pictures the next one is
 * delivered. After a stop inside a picture it may go on or begin again, and an
 * isochronous one kept sending. Then sizes show no end, and no shifted
 * picture may be published: the stream is reported lost. Nothing ends its
 * compressed pictures, so none is ever published. */
static void markerless_restart(void) {
  snprintf(during, sizeof(during), "p20 restart of a camera that marks no picture end");
  for (int run = 0; run < 32; ++run) {
    int at = 8 + run % 8, iso = run / 8 % 2, raw = run < 16, good = 0, lost = 0;
    raw_camera(raw);
    uvc_stream_handle_t *s = start_stream(iso);
    for (int i = 0; i < 160; ++i) {
      uint8_t p[16] = {12, UVC_STREAM_EOH | UVC_STREAM_PTS | UVC_STREAM_SCR};
      uvc_frame_t *f;
      memset(p + 12, i, 4);
      if (i == at)
        restart_stream(s, NULL, 0);
      send_bytes(p, sizeof(p));
      lost |= uvc_stream_get_frame(s, &f, -1) == UVC_ERROR_IO;
      CHECK(raw || !f);
      for (int b = 0; f && b < 32; ++b)
        CHECK(f->data_bytes == 32 && i % 8 == 7 && ((uint8_t *)f->data)[b] == i - 7 + b / 4);
      good += f && i >= at;
    }
    CHECK(run ? lost && !good : !lost && good == 19);
    close_stream(s);
  }
  raw_camera(0);
  printf("%s: 32 restarts\n", during);
  during[0] = 0;
}

/* Count, and optionally run, the scripted rows a case name selects. */
static int script_rows(const char *name, int run) {
  int rows = 0;
  for (size_t i = 0; i < sizeof(sync_rows) / sizeof(sync_rows[0]); ++i)
    if (!strcmp(name, "bulk_sync") || row_named(sync_rows[i].name, name))
      rows += run ? (script_row(&sync_rows[i]), 1) : 1;
  for (size_t i = 0; i < sizeof(restart_rows) / sizeof(restart_rows[0]); ++i)
    if (!strcmp(name, "restart_inside") || row_named(restart_rows[i].name, name))
      rows += run ? (script_row(&restart_rows[i]), 1) : 1;
  if (!strcmp(name, "restart_inside") || !strcmp(name, "p12"))
    rows += run ? (isight_restart(), 1) : 1;
  if (!strcmp(name, "restart_inside") || !strcmp(name, "p19"))
    rows += run ? (failed_start(), 1) : 1;
  if (!strcmp(name, "restart_inside") || !strcmp(name, "p20"))
    rows += run ? (markerless_restart(), 1) : 1;
  for (size_t i = 0; i < sizeof(field_rows) / sizeof(field_rows[0]); ++i)
    if (!strcmp(name, "header_fields") || row_named(field_rows[i].name, name))
      rows += run ? (script_row(&field_rows[i]), 1) : 1;
  return rows;
}

/* A camera whose payloads fill their requests: after a cut nothing shows
 * where a payload starts until a request ends short. With a 12-byte header
 * and four image bytes, a 32-byte picture is eight payloads. The library
 * gives up after eight such pictures, 1024 bytes, without a published one. */
enum { LOST_AT = 64 };
static void full_payload(int status, uint8_t flags, uint8_t value, int n) {
  uint8_t p[16] = {12, UVC_STREAM_EOH | UVC_STREAM_PTS | UVC_STREAM_SCR | flags};
  struct libusb_transfer *t = pending[0];
  memset(p + 12, value, 4);
  memcpy(t->buffer, p, n);
  t->status = status;
  t->actual_length = n;
  completing = 1;
  t->callback(t);
  CHECK(!completing);
}

/* The empty packet with which a camera ends a full payload. A raw one needs none. */
static void end_full(uvc_stream_handle_t *s) {
  if (s->payload_open)
    full_payload(LIBUSB_TRANSFER_COMPLETED, 0, 0, 0);
}

static void poll_full(uvc_stream_handle_t *s, uvc_error_t result, unsigned seq, uint8_t value) {
  uvc_frame_t *f;
  if (seq)
    end_full(s);
  CHECK(uvc_stream_get_frame(s, &f, -1) == result && !f == !seq);
  if (seq)
    CHECK(f->sequence == seq && f->data_bytes == 4 && *(uint8_t *)f->data == value);
}

/* Full payloads of one-payload pictures, with the FID toggling. */
static void full_pictures(uvc_stream_handle_t *s, int count, uvc_error_t result) {
  for (int i = 0; i < count; ++i) {
    full_payload(LIBUSB_TRANSFER_COMPLETED, UVC_STREAM_EOF | (i & 1), 40 + i, 16);
    poll_full(s, result, 0, 0);
  }
}

static void cut_full_camera(uvc_stream_handle_t *s) {
  full_payload(LIBUSB_TRANSFER_COMPLETED, UVC_STREAM_EOF, 11, 16);
  poll_full(s, UVC_SUCCESS, 1, 11);
  full_payload(LIBUSB_TRANSFER_TIMED_OUT, UVC_STREAM_FID | UVC_STREAM_EOF, 22, 8);
  poll_full(s, UVC_SUCCESS, 0, 0);
}

static void lost_wait(uvc_stream_handle_t *s) {
  int signals = broadcasts;
  CHECK(waits == 1);
  full_payload(LIBUSB_TRANSFER_COMPLETED, UVC_STREAM_EOF, 70, 16);
  CHECK(broadcasts == signals + 1);
  (void)s;
}

/* Like every callback written before streams could be lost, this one reads
 * its frame without checking it. It gets picture 1, then the first picture
 * after a request ended short again, and no call in between. */
static void lost_callback(uvc_frame_t *f, void *arg) {
  uvc_stream_handle_t *s = arg;
  uint8_t value = *(uint8_t *)f->data;
  CHECK(f->sequence == (callbacks ? 4 : 1) && value == (callbacks ? 82 : 11));
  if (++callbacks == 2)
    s->running = 0;
}

static void lost_callback_wait(uvc_stream_handle_t *s) {
  CHECK(waits <= 2 && callbacks == 1);
  if (waits == 1) {
    full_payload(LIBUSB_TRANSFER_TIMED_OUT, UVC_STREAM_FID | UVC_STREAM_EOF, 22, 8);
    for (int i = 0; i < LOST_AT; ++i)
      full_payload(LIBUSB_TRANSFER_COMPLETED, UVC_STREAM_EOF | (i & 1), 40 + i, 16);
  } else {
    int signals = broadcasts;
    for (int i = 0; i < LOST_AT; ++i) /* Reported once, however long it lasts. */
      full_payload(LIBUSB_TRANSFER_COMPLETED, UVC_STREAM_EOF | (i & 1), 60 + i, 16);
    CHECK(broadcasts == signals && library_logs == 1);
    full_payload(LIBUSB_TRANSFER_COMPLETED, 0, 0, 0);
    full_payload(LIBUSB_TRANSFER_COMPLETED, UVC_STREAM_EOF, 81, 16);
    full_payload(LIBUSB_TRANSFER_COMPLETED, UVC_STREAM_FID | UVC_STREAM_EOF, 82, 16);
    end_full(s);
  }
}

static void lost_poll(uvc_stream_handle_t *s) {
  cut_full_camera(s);
  full_pictures(s, LOST_AT - 1, UVC_SUCCESS);
  CHECK(!library_logs);
  full_pictures(s, 1, UVC_ERROR_IO);
  uvc_frame_t *f;
  on_wait = forbid_wait;
  CHECK(uvc_stream_get_frame(s, &f, 0) == UVC_ERROR_IO && !f);
  CHECK(uvc_stream_get_frame(s, &f, 1000000) == UVC_ERROR_IO && !f && !timeouts);
  full_pictures(s, 32, UVC_ERROR_IO);
  CHECK(library_logs == 1);
}

static void lost_wakes(uvc_stream_handle_t *s) {
  cut_full_camera(s);
  full_pictures(s, LOST_AT - 1, UVC_SUCCESS);
  uvc_frame_t *f;
  waits = 0;
  on_wait = lost_wait;
  CHECK(uvc_stream_get_frame(s, &f, 0) == UVC_ERROR_IO && !f && waits == 1);
}

static void lost_told(uvc_stream_handle_t *s) {
  full_payload(LIBUSB_TRANSFER_COMPLETED, UVC_STREAM_EOF, 11, 16);
  end_full(s);
  s->user_cb = lost_callback;
  s->user_ptr = s;
  waits = callbacks = 0;
  on_wait = lost_callback_wait;
  _uvc_user_caller(s);
  CHECK(callbacks == 2 && waits == 2);
}

static void lost_reopened(uvc_stream_handle_t *s) {
  cut_full_camera(s);
  full_pictures(s, LOST_AT - 1, UVC_SUCCESS);
  full_pictures(s, 1, UVC_ERROR_IO);
  waiting = NULL;
  close_stream(s);
  s = start_stream(0);
  full_payload(LIBUSB_TRANSFER_COMPLETED, UVC_STREAM_EOF, 91, 16);
  poll_full(s, UVC_SUCCESS, 1, 91);
}

static void lost_found(uvc_stream_handle_t *s) {
  cut_full_camera(s);
  full_pictures(s, LOST_AT - 1, UVC_SUCCESS);
  full_pictures(s, 3, UVC_ERROR_IO);
  full_payload(LIBUSB_TRANSFER_COMPLETED, 0, 0, 0); /* A request ended short. */
  poll_full(s, UVC_ERROR_IO, 0, 0); /* Only a published picture ends the loss. */
  full_payload(LIBUSB_TRANSFER_COMPLETED, UVC_STREAM_EOF, 81, 16);
  poll_full(s, UVC_ERROR_IO, 0, 0);
  full_payload(LIBUSB_TRANSFER_COMPLETED, UVC_STREAM_FID | UVC_STREAM_EOF, 82, 16);
  poll_full(s, UVC_SUCCESS, 4, 82);
  poll_full(s, UVC_SUCCESS, 0, 0);
}

/* A maximum-size picture that ends in a short payload is found in time: the
 * cut payload is the last one of picture 2 and its rest comes, so eight full
 * requests pass before picture 3 ends one short. */
static void lost_not(uvc_stream_handle_t *s) {
  cut_full_camera(s);
  full_pictures(s, 8, UVC_SUCCESS);
  full_payload(LIBUSB_TRANSFER_COMPLETED, 0, 99, 7);
  poll_full(s, UVC_SUCCESS, 0, 0);
  full_payload(LIBUSB_TRANSFER_COMPLETED, UVC_STREAM_FID | UVC_STREAM_EOF, 81, 16);
  poll_full(s, UVC_SUCCESS, 0, 0);
  full_payload(LIBUSB_TRANSFER_COMPLETED, UVC_STREAM_EOF, 82, 16);
  poll_full(s, UVC_SUCCESS, 4, 82);
}

static void lost_found_wait(uvc_stream_handle_t *s) {
  lost_wait(s);
  full_payload(LIBUSB_TRANSFER_COMPLETED, 0, 0, 0);
  full_payload(LIBUSB_TRANSFER_COMPLETED, UVC_STREAM_EOF, 81, 16);
  full_payload(LIBUSB_TRANSFER_COMPLETED, UVC_STREAM_FID | UVC_STREAM_EOF, 82, 16);
  end_full(s);
}

/* A picture is published before any poll sees the loss: first while a poll
 * waits, then between two polls. The picture comes first, then the loss, once. */
static void lost_briefly(uvc_stream_handle_t *s) {
  uvc_frame_t *f;
  cut_full_camera(s);
  full_pictures(s, LOST_AT - 1, UVC_SUCCESS);
  waits = 0;
  on_wait = lost_found_wait;
  CHECK(uvc_stream_get_frame(s, &f, 0) == UVC_SUCCESS && f && f->sequence == 4 && waits == 1);
  on_wait = forbid_wait;
  CHECK(uvc_stream_get_frame(s, &f, 0) == UVC_ERROR_IO && !f);
  poll_full(s, UVC_SUCCESS, 0, 0);
  CHECK(library_logs == 1);
  full_payload(LIBUSB_TRANSFER_TIMED_OUT, UVC_STREAM_EOF, 23, 8);
  for (int i = 0; i < LOST_AT; ++i)
    full_payload(LIBUSB_TRANSFER_COMPLETED, UVC_STREAM_EOF | (i & 1), 50 + i, 16);
  full_payload(LIBUSB_TRANSFER_COMPLETED, 0, 0, 0);
  full_payload(LIBUSB_TRANSFER_COMPLETED, UVC_STREAM_FID | UVC_STREAM_EOF, 81, 16);
  full_payload(LIBUSB_TRANSFER_COMPLETED, UVC_STREAM_EOF, 82, 16);
  poll_full(s, UVC_SUCCESS, 7, 82);
  poll_full(s, UVC_ERROR_IO, 0, 0);
  poll_full(s, UVC_SUCCESS, 0, 0);
  CHECK(library_logs == 2);
}

/* A reported loss gets a fresh budget. Stopping before the report must not
 * defer it forever. Cancel inside Stop, not by retiring the last live slot. */
static void lost_restarts(uvc_stream_handle_t *s) {
  cut_full_camera(s);
  full_pictures(s, LOST_AT - 1, UVC_SUCCESS);
  full_pictures(s, 1, UVC_ERROR_IO);
  for (int run = 1; run <= 3; ++run) {
    restart_stream(s, NULL, 0);
    poll_full(s, UVC_SUCCESS, 0, 0);
    full_pictures(s, LOST_AT - 1, UVC_SUCCESS);
    CHECK(library_logs == run);
    full_pictures(s, 2, UVC_ERROR_IO);
    CHECK(library_logs == run + 1);
  }
  restart_stream(s, NULL, 0);
  full_pictures(s, 4, UVC_SUCCESS);
  cancellations = 0;
  stop_completes = 1;
  CHECK(uvc_stream_stop(s) == UVC_SUCCESS && cancellations == 2);
  stop_completes = 0;
  CHECK(uvc_stream_start(s, NULL, NULL, 0) == UVC_SUCCESS);
  full_pictures(s, LOST_AT - 5, UVC_SUCCESS);
  full_pictures(s, 1, UVC_ERROR_IO);
  full_pictures(s, 4, UVC_ERROR_IO);
  CHECK(library_logs == 5);
}

/* A camera that sends short payloads is slow enough for queued requests to
 * expire one after another, each after some bytes. Those bytes fill few
 * requests, so the stream is not lost: it goes on once one ends short. Only
 * the bytes of 64 full requests, here in 128 halves, report it lost. */
static void lost_partly(uvc_stream_handle_t *s) {
  cut_full_camera(s);
  for (int i = 0; i < 2 * LOST_AT - 8; ++i) {
    full_payload(LIBUSB_TRANSFER_TIMED_OUT, 0, 0, 8);
    poll_full(s, UVC_SUCCESS, 0, 0);
  }
  full_payload(LIBUSB_TRANSFER_COMPLETED, 0, 0, 4);
  poll_full(s, UVC_SUCCESS, 0, 0);
  full_payload(LIBUSB_TRANSFER_COMPLETED, UVC_STREAM_EOF, 81, 16);
  poll_full(s, UVC_SUCCESS, 0, 0);
  full_payload(LIBUSB_TRANSFER_COMPLETED, UVC_STREAM_FID | UVC_STREAM_EOF, 82, 16);
  poll_full(s, UVC_SUCCESS, 4, 82);
  CHECK(!library_logs);
  full_payload(LIBUSB_TRANSFER_TIMED_OUT, UVC_STREAM_EOF, 23, 8);
  for (int i = 1; i < 2 * LOST_AT; ++i) {
    poll_full(s, UVC_SUCCESS, 0, 0);
    full_payload(LIBUSB_TRANSFER_TIMED_OUT, 0, 0, 8);
  }
  poll_full(s, UVC_ERROR_IO, 0, 0);
  CHECK(library_logs == 1);
}

/* The limit allows for any header, so one longer than the others, which may
 * come before or after the loss, does not move it. */
static void lost_longest_header(uvc_stream_handle_t *s) {
  uint8_t longest[16] = {14, UVC_STREAM_EOH | UVC_STREAM_PTS | UVC_STREAM_SCR | UVC_STREAM_EOF};
  uvc_frame_t *f;
  send_bytes(longest, sizeof(longest));
  CHECK(uvc_stream_get_frame(s, &f, -1) == UVC_SUCCESS && f && s->hold_bytes == 2);
  full_payload(LIBUSB_TRANSFER_COMPLETED, UVC_STREAM_FID | UVC_STREAM_EOF, 12, 16);
  poll_full(s, UVC_SUCCESS, 2, 12);
  full_payload(LIBUSB_TRANSFER_TIMED_OUT, UVC_STREAM_EOF, 22, 8);
  full_pictures(s, LOST_AT - 1, UVC_SUCCESS);
  full_pictures(s, 1, UVC_ERROR_IO);
}

/* An overflow's length means nothing, so it counts as a full request. */
static void lost_overflows(uvc_stream_handle_t *s) {
  cut_full_camera(s);
  for (int i = 0; i < LOST_AT; ++i) {
    poll_full(s, UVC_SUCCESS, 0, 0);
    full_payload(LIBUSB_TRANSFER_OVERFLOW, 0, 0, 0);
  }
  poll_full(s, UVC_ERROR_IO, 0, 0);
}

/* A picture published before the loss is still the next one polled. */
static void lost_after_picture(uvc_stream_handle_t *s) {
  full_payload(LIBUSB_TRANSFER_COMPLETED, UVC_STREAM_EOF, 11, 16);
  end_full(s);
  full_payload(LIBUSB_TRANSFER_TIMED_OUT, UVC_STREAM_FID | UVC_STREAM_EOF, 22, 8);
  for (int i = 0; i < LOST_AT; ++i)
    full_payload(LIBUSB_TRANSFER_COMPLETED, UVC_STREAM_EOF | (i & 1), 40 + i, 16);
  CHECK(library_logs == 1);
  poll_full(s, UVC_SUCCESS, 1, 11);
  poll_full(s, UVC_ERROR_IO, 0, 0);
}

/* Each picture ends short: k full payloads, then one with a single image byte.
 * So one loss must not look like a lost stream, even on a cold handle that has
 * received nothing else. If no picture ends, all are lost after eight of the
 * maximum size with 12-byte headers, or 255-byte ones in payloads that big. */
static void lost_cold(uvc_stream_handle_t *s) {
  static const struct { int status, n, size, header, k; unsigned seq; int lost_at; } losses[] = {
    {LIBUSB_TRANSFER_TIMED_OUT, 14, 16, 14, 15, 3, 64},
    {LIBUSB_TRANSFER_TIMED_OUT, 8, 16, 14, 15, 3, 64},
    {LIBUSB_TRANSFER_STALL, 250, 510, 255, 10, 2, 88},
    {LIBUSB_TRANSFER_STALL, 300, 768, 255, 10, 2, 88},
    {LIBUSB_TRANSFER_STALL, 510, 1023, 255, 10, 2, 88},
    {LIBUSB_TRANSFER_STALL, 512, 1024, 255, 10, 2, 88}
  };
  const uvc_stream_ctrl_t small = ctrl;
  for (size_t i = 0; i < 2 * sizeof(losses) / sizeof(losses[0]); ++i) {
    int status = losses[i / 2].status, n = losses[i / 2].n, size = losses[i / 2].size;
    int header = losses[i / 2].header, k = losses[i / 2].k, ends = !(i & 1);
    int rest = k * size + header + 1 - n; /* of the cut picture */
    uint8_t p[1024] = {header, UVC_STREAM_EOH | UVC_STREAM_PTS | UVC_STREAM_SCR};
    uvc_frame_t *f;
    waiting = NULL;
    close_stream(s);
    ctrl.dwMaxPayloadTransferSize = size;
    ctrl.dwMaxVideoFrameSize = k * (size - header) + 1;
    s = start_stream(0);
    waiting = s;
    library_logs = 0;
    struct libusb_transfer *t = pending[0];
    memcpy(t->buffer, p, n);
    t->status = status;
    t->actual_length = n;
    completing = 1;
    t->callback(t);
    CHECK(!completing);
    for (int full = ends ? rest / size : losses[i / 2].lost_at - 1; full; --full) {
      poll_full(s, UVC_SUCCESS, 0, 0);
      send_bytes(p, size);
    }
    poll_full(s, UVC_SUCCESS, 0, 0);
    if (ends) {
      send_bytes(p, rest % size);
      p[1] |= UVC_STREAM_FID | UVC_STREAM_EOF;
      send_bytes(p, size); /* pays the charge */
      end_full(s);
      poll_full(s, UVC_SUCCESS, 0, 0);
      p[1] ^= UVC_STREAM_FID;
      send_bytes(p, size);
      end_full(s);
      CHECK(uvc_stream_get_frame(s, &f, -1) == UVC_SUCCESS && f && !library_logs);
      CHECK(f->sequence == losses[i / 2].seq && s->hold_bytes == (size_t)(size - header));
    } else {
      send_bytes(p, size);
      poll_full(s, UVC_ERROR_IO, 0, 0);
      CHECK(library_logs == 1);
    }
  }
  ctrl = small;
}

/* A camera that sends no EOF and never changes the FID, against the
 * specification: only the maximum size ends its raw pictures, so a damaged one
 * never ends. A compressed one never does, so there the first has an EOF.
 * Later losses don't put off the report: it comes 64 payloads
 * after the last published picture, whether the damage stops or goes on. */
static void lost_endless(uvc_stream_handle_t *s, int period) {
  for (int run = 0; run < 4; ++run) {
    uint8_t p[16] = {12, UVC_STREAM_EOH | UVC_STREAM_PTS | UVC_STREAM_SCR, [12] = 5, 5, 5, 5};
    int raw = run < 2;
    uvc_frame_t *f;
    waiting = NULL;
    close_stream(s);
    raw_camera(raw);
    s = start_stream(run % 2);
    waiting = s;
    library_logs = 0;
    for (int i = 0; i < 8; ++i) {
      p[1] |= !raw && i == 7 ? UVC_STREAM_EOF : 0;
      send_bytes(p, sizeof(p));
    }
    p[1] &= ~UVC_STREAM_EOF;
    end_full(s);
    CHECK(uvc_stream_get_frame(s, &f, -1) == UVC_SUCCESS && f && f->data_bytes == 32);
    for (int i = 0; i < LOST_AT; ++i) {
      poll_full(s, UVC_SUCCESS, 0, 0);
      p[1] ^= i % period ? 0 : UVC_STREAM_ERR; /* one payload in each period */
      send_bytes(p, sizeof(p));
      p[1] &= ~UVC_STREAM_ERR;
    }
    for (int i = 0; i < 40; ++i) {
      poll_full(s, UVC_ERROR_IO, 0, 0);
      send_bytes(p, sizeof(p));
    }
    on_wait = forbid_wait;
    CHECK(uvc_stream_get_frame(s, &f, 0) == UVC_ERROR_IO && !f && library_logs == 1);
    on_wait = NULL;
    p[1] |= UVC_STREAM_FID | UVC_STREAM_EOF;
    send_bytes(p, sizeof(p));
    poll_full(s, UVC_SUCCESS, 3, 5);
    poll_full(s, UVC_SUCCESS, 0, 0);
  }
  raw_camera(0);
}

static void lost_damaged_once(uvc_stream_handle_t *s) { lost_endless(s, LOST_AT); }
static void lost_damaged_often(uvc_stream_handle_t *s) { lost_endless(s, 32); }

/* From a camera that marks no picture end, even the first picture runs on. */
static void oversize_markerless(void) {
  for (int iso = 0; iso <= 1; ++iso) {
    uvc_stream_handle_t *s = start_stream(iso);
    uint8_t p[16] = {12, UVC_STREAM_PTS | UVC_STREAM_SCR};
    show_header(0);
    for (int i = 0; i < LOST_AT; ++i) {
      send_bytes(p, sizeof(p));
      poll_full(s, i + 1 == LOST_AT ? UVC_ERROR_IO : UVC_SUCCESS, 0, 0);
    }
    send_packet(UVC_STREAM_FID | UVC_STREAM_EOF, 9);
    picture(s, 2, 9);
    close_stream(s);
  }
}

/* A picture past the limit of 32 bytes. Nine full payloads of four image bytes
 * reach the byte budget in the eighth picture. One byte too many behind 2-byte
 * headers takes 39 bytes a picture, far from the budget of 1024 after eight. */
static void oversize_picture(int short_header) {
  if (short_header)
    sized_picture(33, UVC_STREAM_EOF);
  for (int i = 0; !short_header && i < 9; ++i) {
    uint8_t p[16] = {12, UVC_STREAM_PTS | UVC_STREAM_SCR | (i == 8 ? UVC_STREAM_EOF : 0)};
    send_bytes(p, sizeof(p));
  }
}

/* Each picture consumes a sequence number, the limit is logged once, and the
 * eighth in a row reports the loss. A good one ends the count or the loss, and
 * a start begins a new count. */
static void oversize_loss(int short_header) {
  for (int iso = 0; iso <= 1; ++iso) {
    uvc_stream_handle_t *s = start_stream(iso);
    char *log = NULL;
    size_t size = 0;
    FILE *err = stderr;
    show_header(0);
    library_logs = 0;
    stderr = open_memstream(&log, &size);
    for (int i = 0; i < 7; ++i)
      oversize_picture(short_header);
    fclose(stderr);
    stderr = err;
    poll_full(s, UVC_SUCCESS, 0, 0);
    CHECK(library_logs == 1 && strstr(log, "dwMaxVideoFrameSize 32\n"));
    __real_free(log);
    send_packet(UVC_STREAM_EOF, 12);
    picture(s, 8, 12);
    for (int i = 1; i <= 9; ++i) {
      oversize_picture(short_header);
      poll_full(s, i < 8 ? UVC_SUCCESS : UVC_ERROR_IO, 0, 0);
    }
    CHECK(library_logs == 2); /* and the loss, once */
    send_packet(UVC_STREAM_EOF, 13);
    picture(s, 18, 13);
    /* With full payloads the bytes still report the eighth across a restart, which
     * keeps their count until a report. It also dooms the next isochronous picture,
     * which counts all the same. */
    int last = short_header ? 4 + 8 : 8;
    for (int run = 0; run < 2; ++run) {
      for (int i = 1; i <= last; ++i) {
        if (i == 5) {
          cancellations = 0;
          stop_completes = 1; /* Ended before the stop, the last request is a loss. */
          CHECK(uvc_stream_stop(s) == UVC_SUCCESS && cancellations == 2);
          stop_completes = 0;
          CHECK(uvc_stream_start(s, NULL, NULL, 0) == UVC_SUCCESS);
        }
        oversize_picture(short_header);
        poll_full(s, i < last ? UVC_SUCCESS : UVC_ERROR_IO, 0, 0);
      }
      restart_stream(s, NULL, 0);
      poll_full(s, UVC_SUCCESS, 0, 0);
    }
    CHECK(library_logs == 4);
    if (short_header) { /* Pictures past the old limit say nothing about a new one. */
      uvc_stream_ctrl_t next = ctrl;
      next.dwMaxVideoFrameSize = 64;
      for (int i = 0; i < 7; ++i)
        oversize_picture(1);
      cancellations = 0;
      stop_completes = 1;
      CHECK(uvc_stream_stop(s) == UVC_SUCCESS);
      stop_completes = 0;
      CHECK(uvc_stream_ctrl(s, &next) == UVC_SUCCESS);
      CHECK(uvc_stream_start(s, NULL, NULL, 0) == UVC_SUCCESS);
      for (int i = 1; i <= 8; ++i) {
        sized_picture(65, UVC_STREAM_EOF);
        poll_full(s, i < 8 ? UVC_SUCCESS : UVC_ERROR_IO, 0, 0);
      }
    }
    close_stream(s);
  }
}

static void oversize_event(uvc_frame_t *f, void *arg) {
  CHECK(arg == dev.streams && callbacks < 2);
  if (!callbacks)
    CHECK(!f);
  else
    check_picture(f, 10, 13);
  ++callbacks;
  rendezvous();
}

static void oversize_notify(int short_header) {
  interface.num_altsetting = 2;
  uvc_stream_handle_t *s = open_stream();
  CHECK(!pthread_barrier_init(&gate, NULL, 2));
  CHECK(uvc_stream_start(s, oversize_event, s, UVC_STREAM_NOTIFY_LOSS) == UVC_SUCCESS);
  for (int i = 0; i < 8; ++i)
    oversize_picture(short_header);
  rendezvous();
  oversize_picture(short_header);
  send_packet(UVC_STREAM_EOF, 13);
  rendezvous();
  stop_completes = 1;
  CHECK(uvc_stream_stop(s) == UVC_SUCCESS);
  close_stream(s);
  CHECK(callbacks == 2 && !threads && !pthread_barrier_destroy(&gate));
}

/* UVC lets a picture end in a full payload, which shows no payload start.
 * Here the cut picture and the two after it do, all of the maximum size, and
 * the next one ends short: the stream is found again without a report. One
 * more loss much later isn't reported either: good pictures reset the count. */
static void lost_full_eof(uvc_stream_handle_t *s) {
  uint8_t p[16] = {12, UVC_STREAM_EOH | UVC_STREAM_PTS | UVC_STREAM_SCR, [12] = 7, 7, 7, 7};
  struct libusb_transfer *t = pending[0];
  uvc_frame_t *f;
  memcpy(t->buffer, p, 8);
  t->status = LIBUSB_TRANSFER_TIMED_OUT;
  t->actual_length = 8;
  completing = 1;
  t->callback(t);
  for (int k = 0, next = 0; k < 200; ++k)
    for (int j = 0; j < (k == 3 ? 3 : 8); ++j) {
      uint8_t request[16]; /* the second half of one payload, the first of the next */
      p[1] = UVC_STREAM_EOH | UVC_STREAM_PTS | UVC_STREAM_SCR | (k & 1) |
             (j == (k == 3 ? 2 : 7) ? UVC_STREAM_EOF : 0) | (k == 100 && !j ? UVC_STREAM_ERR : 0);
      memcpy(request, p + 8, 8);
      memcpy(request + 8, p, 8);
      if (k < 4 && !(k == 3 && j == 2))
        send_bytes(request, sizeof(request));
      else
        send_bytes(p, k == 3 ? 13 : 16);
      if (p[1] & UVC_STREAM_EOF)
        end_full(s);
      CHECK(uvc_stream_get_frame(s, &f, -1) == UVC_SUCCESS && !library_logs);
      if (f)
        CHECK(k >= 6 && j == 7 && f->data_bytes == 32 && ++next == k - 5 - (k > 100));
    }
}

/* With one image byte per 32-byte payload a picture takes twice the limit, but
 * without a loss no byte is dropped, so nothing is reported. */
static void lost_nothing(uvc_stream_handle_t *s) {
  const uvc_stream_ctrl_t small = ctrl;
  uint8_t p[32] = {31, UVC_STREAM_EOH | UVC_STREAM_PTS | UVC_STREAM_SCR};
  waiting = NULL;
  close_stream(s);
  ctrl.dwMaxPayloadTransferSize = 32;
  ctrl.dwMaxVideoFrameSize = 64;
  s = start_stream(0);
  waiting = s;
  for (int i = 0; i < 128; ++i) {
    uvc_frame_t *f;
    p[1] = (p[1] & ~3) | i / 64 | (i % 64 == 63 ? UVC_STREAM_EOF : 0);
    send_bytes(p, sizeof(p));
    CHECK(uvc_stream_get_frame(s, &f, -1) == UVC_SUCCESS && !f == (i % 64 != 63));
  }
  CHECK(!library_logs);
  ctrl = small;
}

static void stall_run(uvc_stream_handle_t *s) {
  for (int i = 0; i < 7; ++i)
    full_payload(LIBUSB_TRANSFER_STALL, 0, 0, 0);
  poll_full(s, UVC_SUCCESS, 0, 0);
  full_payload(LIBUSB_TRANSFER_COMPLETED, 0, 0, 0);
  for (int i = 0; i < 7; ++i)
    full_payload(LIBUSB_TRANSFER_STALL, 0, 0, 0);
  poll_full(s, UVC_SUCCESS, 0, 0);
  full_payload(LIBUSB_TRANSFER_STALL, 0, 0, 0);
  poll_full(s, UVC_ERROR_IO, 0, 0);
  full_payload(LIBUSB_TRANSFER_COMPLETED, UVC_STREAM_EOF, 11, 16);
  full_payload(LIBUSB_TRANSFER_COMPLETED, UVC_STREAM_FID | UVC_STREAM_EOF, 12, 16);
  poll_full(s, UVC_SUCCESS, 2, 12);
  poll_full(s, UVC_SUCCESS, 0, 0);
}

static void loss_event(uvc_frame_t *frame, void *arg) {
  uvc_stream_handle_t *s = arg;
  CHECK(pthread_equal(pthread_self(), s->cb_thread));
  CHECK(!pthread_mutex_lock(&s->cb_mutex));
  CHECK(!pthread_mutex_unlock(&s->cb_mutex));
  if (callbacks == 1)
    check_picture(frame, 2, 12);
  else
    CHECK(!frame && callbacks < 3);
  ++callbacks;
  rendezvous();
}

static void notify_loss(uvc_stream_handle_t *s) {
  waiting = NULL;
  close_stream(s);
  alarm(3);
  CHECK(!pthread_barrier_init(&gate, NULL, 2));
  callbacks = 0;
  s = open_stream();
  CHECK(uvc_stream_start(s, loss_event, s, UVC_STREAM_NOTIFY_LOSS) == UVC_SUCCESS);
  show_header(UVC_STREAM_EOH);
  for (int i = 0; i < LOST_AT; ++i)
    full_payload(LIBUSB_TRANSFER_COMPLETED, UVC_STREAM_ERR, 11, 16);
  rendezvous();
  send_packet(UVC_STREAM_EOH | UVC_STREAM_EOF, 11);
  send_packet(UVC_STREAM_EOH | UVC_STREAM_FID | UVC_STREAM_EOF, 12);
  rendezvous();
  unplug();
  unplug();
  rendezvous();
  CHECK(uvc_stream_stop(s) == UVC_SUCCESS && callbacks == 3);
  CHECK(!pthread_barrier_destroy(&gate));
  alarm(0);
}

/* The low bit is reserved, not the opt-in: the same losses reach no callback. */
static void picture_only(uvc_frame_t *frame, void *arg) {
  (void) arg;
  CHECK(frame && !callbacks);
  check_picture(frame, 2, 12);
  ++callbacks;
  rendezvous();
}

static int loss_pending(uvc_stream_handle_t *s) {
  CHECK(!pthread_mutex_lock(&s->cb_mutex));
  int pending = s->lost && s->loss_unpolled;
  CHECK(!pthread_mutex_unlock(&s->cb_mutex));
  return pending;
}

static void reserved_bit(uvc_stream_handle_t *s) {
  waiting = NULL;
  close_stream(s);
  alarm(3);
  CHECK(!pthread_barrier_init(&gate, NULL, 2));
  callbacks = 0;
  s = open_stream();
  CHECK(uvc_stream_start(s, picture_only, s, 1) == UVC_SUCCESS);
  show_header(UVC_STREAM_EOH);
  for (int i = 0; i < LOST_AT; ++i)
    full_payload(LIBUSB_TRANSFER_COMPLETED, UVC_STREAM_ERR, 11, 16);
  CHECK(loss_pending(s));
  send_packet(UVC_STREAM_EOH | UVC_STREAM_EOF, 11);
  send_packet(UVC_STREAM_EOH | UVC_STREAM_FID | UVC_STREAM_EOF, 12);
  rendezvous();
  unplug();
  unplug();
  CHECK(loss_pending(s));
  CHECK(uvc_stream_stop(s) == UVC_SUCCESS && callbacks == 1);
  CHECK(!pthread_barrier_destroy(&gate));
  alarm(0);
}

/* Most rows run twice, first with raw pictures, whose full payloads end at once,
 * then with compressed ones. Two begin with one or two image bytes behind a long
 * header. That can't be a compressed picture, and after a start it isn't taken for
 * one. */
enum lost_kind { BOTH, RAW_ONLY, COMPRESSED_ONLY };
static const struct lost_row {
  const char *name;
  void (*run)(uvc_stream_handle_t *);
  enum lost_kind kind;
} lost_rows[] = {
  {"l1 full payloads after a cut: polling reports the lost stream", lost_poll, BOTH},
  {"l2 full payloads after a cut: a waiting poll wakes with the error", lost_wakes, BOTH},
  {"l3 full payloads after a cut: the callback is only called with frames", lost_told, BOTH},
  {"l4 a reopened stream delivers the first picture", lost_reopened, BOTH},
  {"l5 a request that ends short finds a lost stream again", lost_found, BOTH},
  {"l6 a maximum-size picture with a short end is not reported lost", lost_not, BOTH},
  {"l7 a loss that ends before any poll sees it is still returned once", lost_briefly, BOTH},
  {"l8 restarts of the same handle: one report per loss", lost_restarts, BOTH},
  {"l9 requests that expire part-filled count by their bytes", lost_partly, BOTH},
  {"l10 the headers seen do not move the limit", lost_longest_header, RAW_ONLY},
  {"l11 a picture not polled yet comes before the loss", lost_after_picture, BOTH},
  {"l12 an overflow counts as a full request", lost_overflows, BOTH},
  {"l13 a cold handle's first loss has the budget of a warm one", lost_cold, BOTH},
  {"l14 a damaged picture that never ends is reported lost", lost_damaged_once, COMPRESSED_ONLY},
  {"l15 damage that keeps coming back doesn't put off the report", lost_damaged_often, COMPRESSED_ONLY},
  {"l16 pictures that end in full payloads are not a lost stream", lost_full_eof, BOTH},
  {"l17 a healthy camera with long headers is not reported lost", lost_nothing, RAW_ONLY},
  {"l18 consecutive stalled requests report loss even without data", stall_run, BOTH},
  {"l19 opted-in callbacks receive loss, recovery and unplug", notify_loss, COMPRESSED_ONLY},
  {"l20 the reserved low bit asks for no loss report", reserved_bit, COMPRESSED_ONLY},
};

static int lost_named(const char *name, int run) {
  int rows = 0;
  for (size_t i = 0; i < sizeof(lost_rows) / sizeof(lost_rows[0]); ++i) {
    if (strcmp(name, "stream_lost") && !row_named(lost_rows[i].name, name))
      continue;
    ++rows;
    if (!run)
      continue;
    for (int raw = 1; raw >= 0; --raw) {
      if (lost_rows[i].kind == (raw ? COMPRESSED_ONLY : RAW_ONLY))
        continue;
      snprintf(during, sizeof(during), "%s, %s", lost_rows[i].name, raw ? "raw" : "compressed");
      tick = 0;
      library_logs = 0;
      raw_camera(raw);
      uvc_stream_handle_t *s = start_stream(0);
      waiting = s;
      lost_rows[i].run(s);
      waiting = NULL;
      on_wait = NULL;
      close_stream(dev.streams);
      raw_camera(0);
    }
    printf("%s\n", lost_rows[i].name);
    during[0] = 0;
  }
  return rows;
}

/* The camera is unplugged: the oldest request fails and its slot goes. */
static void unplug(void) {
  struct libusb_transfer *t = pending[0];
  pending[0] = pending[1];
  pending[1] = NULL;
  --submits;
  ++retired;
  t->status = LIBUSB_TRANSFER_NO_DEVICE;
  t->actual_length = 0;
  stopping = stop_at_end;
  stop_at_end = NULL;
  t->callback(t);
}

/* A request that delivers a picture is the last one of its slot: it can't be
 * submitted again, or the camera is unplugged right after it. */
static void end_slot(int refused, uint8_t flags, uint8_t value) {
  fail_submit = refused;
  send_packet(flags, value);
  CHECK(!fail_submit);
  if (!refused)
    unplug();
}

static void poll_gone(uvc_stream_handle_t *s) {
  static const int32_t limits[] = {-1, 0, 1000000, -1};
  waiting = s;
  on_wait = forbid_wait;
  for (size_t i = 0; i < sizeof(limits) / sizeof(limits[0]); ++i) {
    uvc_frame_t *f = &s->frame;
    CHECK(uvc_stream_get_frame(s, &f, limits[i]) == UVC_ERROR_IO && !f);
  }
  waiting = NULL;
  on_wait = NULL;
}

/* One slot that ends is no loss while the other can deliver. Once both have
 * ended, the last picture is still polled first. A restart ends the loss. */
static void gone_polled(int iso, int first, int last) {
  uvc_frame_t *f;
  uvc_stream_handle_t *s = start_stream(iso);
  end_slot(first, UVC_STREAM_EOF, 11);
  CHECK(transfers == 1);
  picture(s, 1, 11);
  send_packet(UVC_STREAM_FID | UVC_STREAM_EOF, 12); /* pays for an unplugged request */
  send_packet(UVC_STREAM_EOF, 13);
  picture(s, 3, 13);
  end_slot(last, UVC_STREAM_FID | UVC_STREAM_EOF, 14);
  CHECK(!transfers && uvc_stream_get_frame(s, &f, -1) == UVC_SUCCESS);
  check_picture(f, 4, 14);
  poll_gone(s);
  restart_stream(s, NULL, 0);
  CHECK(uvc_stream_get_frame(s, &f, -1) == UVC_SUCCESS && !f);
  send_packet(UVC_STREAM_EOF, 15);
  send_packet(UVC_STREAM_FID | UVC_STREAM_EOF, 16);
  picture(s, 2, 16);
  close_stream(s);
}

struct sleeper { uvc_stream_handle_t *s; int32_t limit; uvc_error_t result; uvc_frame_t *f; };
static void *sleep_in_poll(void *arg) {
  struct sleeper *p = arg;
  p->result = uvc_stream_get_frame(p->s, &p->f, p->limit);
  return NULL;
}

static void *wake_late_in_poll(void *arg) {
  wakes_late = 1;
  return sleep_in_poll(arg);
}

/* Starts a poll on its own thread and returns once it sleeps. */
static pthread_t start_sleeper(void *(*poll)(void *), struct sleeper *p) {
  pthread_t thread;
  awaited = 1;
  CHECK(!pthread_create(&thread, NULL, poll, p));
  CHECK(!pthread_mutex_lock(&p->s->cb_mutex));
  while (awaited)
    CHECK(!__real_pthread_cond_wait(&asleep, &p->s->cb_mutex));
  CHECK(!pthread_mutex_unlock(&p->s->cb_mutex));
  return thread;
}

static void *late_poll(void *arg) {
  pause_before_lock = 1;
  return sleep_in_poll(arg);
}

static void *retry_request(void *arg) {
  struct libusb_transfer *t = pending[0];
  t->status = LIBUSB_TRANSFER_TIMED_OUT;
  t->actual_length = 0;
  completing = 1;
  pause_before_lock = arg != NULL;
  pause_in_submit = arg == NULL;
  t->callback(t);
  return NULL;
}

static void stop_order(int iso, int poll, int stop_first) {
  uvc_stream_handle_t *s = start_stream(iso);
  struct sleeper p = {s, 0, UVC_ERROR_OTHER, &s->frame};
  alarm(3);
  CHECK(!pthread_barrier_init(&gate, NULL, 2));
  cancellations = 0;
  stop_completes = 1;
  completing_at_stop = !poll && stop_first;
  CHECK(!pthread_create(&contender, NULL, poll ? late_poll : retry_request,
                        stop_first ? &p : NULL));
  rendezvous();
  if (!stop_first) {
    /* Submission has begun: Stop must be unable to enter its cancel pass. */
    CHECK(pthread_mutex_trylock(&s->cb_mutex) == EBUSY);
    rendezvous();
    CHECK(!pthread_join(contender, NULL) && !completing);
  }
  CHECK(uvc_stream_stop(s) == UVC_SUCCESS && cancellations == 2 && !transfers);
  if (poll) {
    rendezvous(); /* The last wake has already happened. */
    CHECK(!pthread_join(contender, NULL));
    CHECK(p.result == UVC_ERROR_INVALID_PARAM && !p.f);
  }
  stop_completes = 0;
  CHECK(!pthread_barrier_destroy(&gate));
  alarm(0);
  close_stream(s);
}

/* A poll on its own thread really sleeps until the last slot goes, which it
 * reports, or until uvc_stream_stop() has drained both, which is no loss. */
static void gone_asleep(int iso, int timed, int stop) {
  uvc_stream_handle_t *s = start_stream(iso);
  struct sleeper p = {s, timed ? 1000000 : 0, UVC_ERROR_OTHER, &s->frame};
  if (!stop)
    unplug();
  pthread_t thread = start_sleeper(sleep_in_poll, &p);
  if (stop) {
    cancellations = 0;
    stop_completes = 1;
    CHECK(uvc_stream_stop(s) == UVC_SUCCESS);
    stop_completes = 0;
  } else {
    unplug();
  }
  CHECK(!pthread_join(thread, NULL) && !transfers);
  CHECK(p.result == (stop ? UVC_SUCCESS : UVC_ERROR_IO) && !p.f);
  CHECK(s->lost == !stop);
  close_stream(s);
}

/* A poll that a stop has woken can get cb_mutex back only after
 * uvc_stream_ctrl() has found the stream stopped and drained. If it comes before
 * the new control, it still copies the last picture under the old mode, and the
 * old buffers must outlive the copy. If it comes after, no picture is held any
 * more: neither one that was polled before, nor one that no poll has returned,
 * which would get the size of the new mode. AT_LOCK is the last moment before
 * the new control: the poll comes as uvc_stream_ctrl() asks for cb_mutex to store
 * it, and must not see any of it yet. With other_mode the new control has a
 * wider frame of the same maximum size, so the buffers stay. */
enum late_order { AFTER_CONTROL, IN_COPY, AT_LOCK };
static void late_control(enum late_order order, int other_mode) {
  int in_copy = order != AFTER_CONTROL;
  uvc_frame_desc_t *narrow = dev.info->stream_ifs->format_descs->frame_descs;
  uvc_frame_desc_t wide = *narrow;
  wide.bFrameIndex = 2;
  wide.wWidth = 2 * narrow->wWidth;
  narrow->next = &wide;
  uvc_stream_handle_t *s = start_stream(0);
  struct sleeper p = {s, 0, UVC_ERROR_OTHER, &s->frame};
  uvc_stream_ctrl_t next = ctrl;
  if (other_mode)
    next.bFrameIndex = wide.bFrameIndex;
  else
    next.dwMaxVideoFrameSize *= 2;
  int unpolled = in_copy || other_mode;
  alarm(3);
  CHECK(!pthread_barrier_init(&gate, NULL, 2));
  if (!unpolled) {
    send_packet(UVC_STREAM_EOF, 11);
    picture(s, 1, 11);
  }
  pthread_t thread = start_sleeper(wake_late_in_poll, &p);
  if (unpolled)
    send_packet(UVC_STREAM_EOF, 11);
  cancellations = 0;
  stop_completes = 1;
  CHECK(uvc_stream_stop(s) == UVC_SUCCESS && !transfers);
  stop_completes = 0;
  resizing = in_copy;
  wakes_at_lock = order == AT_LOCK;
  CHECK(uvc_stream_ctrl(s, &next) == UVC_SUCCESS && !resizing);
  if (!in_copy)
    rendezvous(); /* The poll gets cb_mutex back. */
  CHECK(!pthread_join(thread, NULL));
  CHECK(!freed_in_copy);
  CHECK(p.result == UVC_SUCCESS);
  if (in_copy) {
    check_picture(p.f, 1, 11);
    CHECK(p.f->width == narrow->wWidth);
  } else {
    CHECK(!p.f);
  }
  CHECK(s->cur_ctrl.dwMaxVideoFrameSize == next.dwMaxVideoFrameSize);
  CHECK(s->cur_ctrl.bFrameIndex == next.bFrameIndex);
  CHECK(!s->hold_seq && !s->hold_bytes && !s->meta_hold_bytes);
  CHECK(!pthread_barrier_destroy(&gate));
  alarm(0);
  close_stream(s);
  narrow->next = NULL;
}

struct ctrl_reader { uvc_stream_handle_t *s; uvc_stream_ctrl_t read; };
static void *read_ctrl(void *arg) {
  struct ctrl_reader *r = arg;
  CHECK(uvc_stream_get_current_ctrl(r->s, &r->read) == UVC_SUCCESS);
  return NULL;
}

/* Another thread reads the settings while uvc_stream_ctrl() replaces them, and
 * gets the old or the new ones whole. If the getter doesn't take cb_mutex,
 * ThreadSanitizer reports a race whichever comes first. If uvc_stream_ctrl()
 * doesn't, only when it stores them first: it also takes cb_mutex before that, to
 * look for transfers, which orders a getter that has already returned. */
static void current_ctrl(void) {
  uvc_stream_handle_t *s = open_stream();
  struct ctrl_reader r = {.s = s};
  uvc_stream_ctrl_t next = ctrl;
  pthread_t thread;
  next.bFrameIndex = 2;
  next.dwMaxVideoFrameSize *= 2;
  CHECK(!pthread_create(&thread, NULL, read_ctrl, &r));
  CHECK(uvc_stream_ctrl(s, &next) == UVC_SUCCESS);
  CHECK(!pthread_join(thread, NULL));
  const uvc_stream_ctrl_t *whole = r.read.bFrameIndex == next.bFrameIndex ? &next : &ctrl;
  CHECK(r.read.bFrameIndex == whole->bFrameIndex);
  CHECK(r.read.dwMaxVideoFrameSize == whole->dwMaxVideoFrameSize);
  read_ctrl(&r);
  CHECK(r.read.bFrameIndex == next.bFrameIndex);
  CHECK(r.read.dwMaxVideoFrameSize == next.dwMaxVideoFrameSize);
  close_stream(s);
}

/* A stop that gets cb_mutex just before the last slot goes has stopped it. */
static void gone_stopped(int iso, int refused, int unused) {
  uvc_stream_handle_t *s = start_stream(iso);
  (void)unused;
  unplug();
  stop_at_end = s;
  end_slot(refused, UVC_STREAM_EOF, 11);
  CHECK(!stop_at_end && !stopping && !s->running && !transfers && !s->lost);
  close_stream(s);
}

/* Only one request was submitted, and it fails before the start returns: the
 * slots that never were in flight don't hide that the last one is gone. */
static void gone_at_start(int iso, int unused, int also_unused) {
  (void)unused, (void)also_unused;
  interface.num_altsetting = iso + 1;
  uvc_stream_handle_t *s = open_stream();
  fail_submit = 2;
  unplug_after_start = 1;
  CHECK(uvc_stream_start(s, NULL, NULL, 0) == UVC_SUCCESS);
  CHECK(!fail_submit && !unplug_after_start && !transfers);
  poll_gone(s);
  close_stream(s);
}

static void gone_callback(uvc_frame_t *f, void *arg) {
  check_picture(f, callbacks ? 3 : 1, callbacks ? 13 : 11);
  ++callbacks;
  (void)arg;
}

static void gone_callback_wait(uvc_stream_handle_t *s) {
  if (waits == 1) {
    end_slot(1, UVC_STREAM_FID | UVC_STREAM_EOF, 12);
    end_slot(0, UVC_STREAM_EOF, 13);
  } else {
    s->running = 0;
  }
}

/* A callback gets the last picture and then nothing, not a NULL frame. */
static void gone_told(int iso, int unused, int also_unused) {
  uvc_stream_handle_t *s = start_stream(iso);
  (void)unused, (void)also_unused;
  send_packet(UVC_STREAM_EOF, 11);
  s->user_cb = gone_callback;
  s->user_ptr = s;
  waits = callbacks = 0;
  waiting = s;
  on_wait = gone_callback_wait;
  _uvc_user_caller(s);
  CHECK(callbacks == 2 && waits == 2 && !transfers);
  waiting = NULL;
  on_wait = NULL;
  close_stream(s);
}

/* When the last transfer slot goes while the stream runs, no picture can
 * follow. A slot goes when its request fails because the camera was unplugged,
 * or when its next submission is refused. Polls report it; it is no warning. */
static const struct gone_row {
  const char *name;
  void (*run)(int iso, int a, int b);
  int a, b;
} gone_rows[] = {
  {"stop_before_poll", stop_order, 1, 1},
  {"stop_before_retry", stop_order, 0, 1},
  {"retry_before_stop", stop_order, 0, 0},
  {"gone_unplugged_unplugged", gone_polled, 0, 0}, {"gone_refused_unplugged", gone_polled, 1, 0},
  {"gone_unplugged_refused", gone_polled, 0, 1}, {"gone_refused_refused", gone_polled, 1, 1},
  {"gone_wakes", gone_asleep, 0, 0}, {"gone_wakes_timed", gone_asleep, 1, 0},
  {"gone_stop_wakes", gone_asleep, 0, 1}, {"gone_stop_wakes_timed", gone_asleep, 1, 1},
  {"gone_stop_unplugged", gone_stopped, 0, 0}, {"gone_stop_refused", gone_stopped, 1, 0},
  {"gone_at_start", gone_at_start, 0, 0}, {"gone_told", gone_told, 0, 0}
};

static int gone_named(const char *name) {
  int rows = 0;
  for (int iso = 0; iso <= 1; ++iso)
    for (size_t i = 0; i < sizeof(gone_rows) / sizeof(gone_rows[0]); ++i) {
      snprintf(during, sizeof(during), "%s_%s", gone_rows[i].name, iso ? "iso" : "bulk");
      if (strcmp(name, iso ? "transfers_gone_iso" : "transfers_gone_bulk") && strcmp(name, during))
        continue;
      ++rows;
      gone_rows[i].run(iso, gone_rows[i].a, gone_rows[i].b);
      CHECK(!library_logs);
      printf("%s\n", during);
    }
  during[0] = 0;
  return rows;
}

/* Payloads dropped for a header shorter than its flags declare are logged
 * once per stream handle, with the header length and flags seen. Other lost
 * payloads, cut or with a header longer than they are, are not. */
static void header_warning(void) {
  static const uint8_t good[] = {2, 0x82, 11}, bad[] = {4, 0x87, 1, 2, 22};
  char *log = NULL;
  size_t size = 0, lines = 0;
  debug_stream = stderr;
  uvc_stream_handle_t *s = start_stream(0);
  stderr = open_memstream(&log, &size);
  send_bytes(good, sizeof(good));
  full_payload(LIBUSB_TRANSFER_TIMED_OUT, UVC_STREAM_FID, 22, 16);
  send_bytes((uint8_t[]){9, 0x82, 33}, 3);
  fflush(stderr);
  size_t before = size;
  for (int i = 0; i < 3; ++i)
    send_bytes(bad, sizeof(bad));
  drain_transfers();
  uvc_error_t stopped = uvc_stream_stop(s);
  uvc_error_t started = uvc_stream_start(s, NULL, NULL, 0);
  send_bytes(bad, sizeof(bad));
  fclose(stderr);
  stderr = debug_stream;
  debug_stream = NULL;
  for (size_t i = 0; i < size; ++i)
    lines += log[i] == '\n';
  CHECK(stopped == UVC_SUCCESS && started == UVC_SUCCESS);
  CHECK(!before && lines == 1 && !strcmp(log,
        "libuvc: dropping payloads whose header is shorter than its flags "
        "declare: bHeaderLength 4, bmHeaderInfo 0x87\n"));
  printf("4 short headers, 1 restart, logged once: %s", log);
  __real_free(log);
  close_stream(s);
}

/* ===== Independent reference model =====
 *
 * Written from the specifications and the owner's rule, not from
 * src/stream.c:
 * - USB Video Class 1.5, section 2.4.3.3 (Video and Still Image Payload
 *   Headers): bHeaderLength counts the whole header, never less than
 *   itself and bmHeaderInfo. In bmHeaderInfo, FID (bit 0) toggles at each
 *   frame start and holds for the frame; EOF (bit 1, optional) marks a
 *   frame's last payload; PTS (bit 2) adds a 4-byte field and SCR (bit 3) a
 *   6-byte one (a 4-byte clock and the 2-byte SOF counter); ERR (bit 6)
 *   reports an error in this payload; EOH is bit 7. A header shorter than
 *   the fields its flags declare is malformed.
 * - USB 2.0 section 5.8 with UVC bulk payload transfers: a payload ends with
 *   a short packet or at dwMaxPayloadTransferSize, and every request asks for
 *   that size, so a request ends at that size or after a payload shorter than
 *   it. A host timeout can end a request anywhere. The device may then send
 *   the rest of the payload, put the rest and the next payload in one
 *   request, or drop the rest; the host cannot tell which.
 * - USB 2.0 section 5.6: isochronous data is never retried; each packet
 *   stands alone.
 * - libusb 1.0 transfer status: COMPLETED delivers a request whole; TIMED_OUT
 *   and CANCELLED stop it early, so the bytes received are real but cut;
 *   ERROR, STALL and OVERFLOW leave received bytes untrusted.
 *
 * The generator builds every picture's payloads before delivery, so it knows
 * how many payloads each picture has and which bytes belong to which. The
 * rule under test: a picture is published only if every payload of it
 * arrived as one whole request that began a payload. A failure whose header
 * flags arrived names its picture; one without them fails the picture in
 * progress, or the next one when none is open, and the next one too when a
 * FID change follows before a header of the open picture. After a bulk
 * request ends early with bytes, or overflows, the open picture fails, the
 * next one with image data is charged whether or not the rest of the payload
 * comes, and no payload start is known until a completed request ends short.
 * If bytes are being dropped and the payloads that may hold image data add up
 * to eight maximum-size pictures since the last published one, or if eight
 * compressed pictures since then ran past the maximum, the stream is
 * lost until one is published or it is started again. A picture ends at
 * an EOF, at a FID change or, if it is raw and nothing of it failed, at the
 * maximum size: a loss longer than a picture joins two with the same FID, so
 * the size of a failed one shows no end. A compressed picture may be of any
 * size up to the maximum, so its size shows no end either, and one with more
 * bytes fails. A host restart doesn't stop the camera: a bulk
 * one waits for requests and goes on where it was, so a picture interrupted
 * there fails; an isochronous one kept sending, so the next picture is
 * charged. Every request the rule parses is first
 * checked to be exactly one whole payload, and every publication it predicts
 * to hold every payload of its picture, before the library's observable
 * state is compared with it after every completion. */
enum { SPEC_SEQUENCES = 10000, SPEC_PICTURES = 32, SPEC_UNITS = 256 };
enum spec_kind { SPEC_NONE, SPEC_WHOLE, SPEC_NAMED, SPEC_UNNAMED };
struct spec_unit {
  enum spec_kind kind;
  int picture; /* -1: an idle header, part of no picture */
  uint8_t flags;
  size_t data;
  int header;
};

/* One device payload, built before delivery. restart marks a host restart
 * before the next payload. */
static struct spec_payload {
  uint8_t b[16];
  size_t n;
  struct spec_unit meaning; /* what the payload says when received whole */
  int first, last, restart;
} spec_stream[SPEC_UNITS];
static int spec_units;

static struct spec_picture {
  uint8_t data[64], meta[8];
  size_t bytes, metas;
  uint32_t pts, scr;
  int sent; /* payloads built for it */
  int broken; /* one of them can't be received whole */
} spec_pictures[SPEC_PICTURES];

/* The rule above lets a full request end a payload, and trusts a payload start after
 * a request that failed without a byte and after a start. Compressed pictures have to
 * show both. So with those the library is compared with the rule only up to the first
 * such request, and after that with the truth: the generator knows every picture. */
static struct {
  int on;            /* past that request */
  int newest;        /* the last picture that came out */
  unsigned seq;      /* its number, 0 after a start */
  unsigned exact, judged, out; /* requests compared with each, and pictures judged */
} truth;

static struct {
  int open, image, failed, unnamed, sync, charge; /* what the host can know */
  int mid, resumed; /* inside a picture; no header since a restart */
  int lost, pending; /* no poll has returned the loss yet */
  size_t silent; /* bytes since the last publication */
  int over, overs; /* this picture ran past the maximum; how many did since then */
  uint8_t fid;
  unsigned members; /* pictures with a payload in the attempt */
  int parts; /* whole payloads of those pictures in the attempt */
  size_t bytes;
  int held; /* published picture, -1 for none */
  unsigned seq, held_seq, polled, step;
  time_t tick, held_tick;
  int signals;
} spec;

static struct { int p; size_t o; } spec_dev; /* the device's next byte */

static struct {
  int slot, outage, style, status, drop;
  struct spec_unit units[2];
  size_t bytes[2];
} spec_iso;

enum spec_cover {
  COVER_HEAD, COVER_TAIL, COVER_PARTIAL, COVER_EMPTY_FAILED, COVER_TRUNCATED,
  COVER_SHORT_HEADER, COVER_FIELDS, COVER_TIMEOUT_EMPTY, COVER_TIMEOUT_DATA,
  COVER_CANCELLED, COVER_STALE, COVER_STALL, COVER_RESENT, COVER_ABANDONED,
  COVER_MIXED, COVER_FULL, COVER_EXHAUSTED, COVER_DISCARDED, COVER_OUTAGE,
  COVER_TOGGLE, COVER_EOF, COVER_NO_EOF, COVER_HEADER_ONLY, COVER_ERR, COVER_IDLE,
  COVER_RESTART, COVER_PUBLISHED, COVER_DAMAGED, COVER_INTERRUPTED,
  COVER_FULL_CAMERA, COVER_STOP_CUT, COVER_SLOT, COVER_LOST, COVER_FOUND,
  COVER_REOPENED, COVER_EMPTY_ERROR, COVER_JOINED, COVER_PENDING, COVER_OVERSIZE,
  COVER_OVERSIZE_LOST, COVERS
};
static const char *const spec_cover_names[COVERS] = {
  "cut head", "cut tail", "partial payload", "empty failed packet", "truncated header",
  "short header", "missing fields", "empty timeout", "timeout with data", "cancelled",
  "untouched result", "stall or overflow", "rest resent", "rest abandoned",
  "mixed request", "full payload", "filled timeout", "discarded request", "outage",
  "FID toggle", "EOF picture", "EOF-less picture", "header-only payload", "error flag",
  "idle", "restart", "published", "damaged", "restart in a picture",
  "full-size camera", "payload cut by stop", "slot ended", "stream lost",
  "stream found", "stream reopened", "error before image", "joined pictures",
  "loss due at restart", "past the maximum", "lost past the maximum"
};
static unsigned spec_covered[COVERS];
static int spec_raw; /* the camera's pictures, else compressed */

static uint32_t spec_state;
static unsigned spec_index;
static unsigned spec_random(unsigned n) {
  spec_state ^= spec_state << 13;
  spec_state ^= spec_state >> 17;
  spec_state ^= spec_state << 5;
  return spec_state % n;
}

static struct publication spec_published[8];
static int spec_publications;

static void spec_close(void) {
  if (spec.failed) {
    ++spec.seq;
    ++spec_covered[COVER_DAMAGED];
  } else {
    int k = 0;
    while (k < SPEC_PICTURES && spec.members != 1u << k)
      ++k;
    /* The truth must allow every publication the rule predicts: the attempt
     * holds one picture and every payload built for it, within the maximum. */
    CHECK(k < SPEC_PICTURES && spec.parts == spec_pictures[k].sent);
    CHECK(spec_pictures[k].bytes <= ctrl.dwMaxVideoFrameSize);
    spec.held = k;
    spec.held_seq = spec.seq++;
    spec.held_tick = ++spec.tick;
    ++spec.signals;
    spec_covered[COVER_FOUND] += spec.lost;
    spec.lost = spec.silent = spec.overs = 0;
    ++spec_covered[COVER_PUBLISHED];
    struct publication *p = &spec_published[spec_publications++ % 8];
    *p = (struct publication){spec.held_seq, spec_pictures[k].bytes, {0}};
    memcpy(p->data, spec_pictures[k].data, p->bytes);
  }
  spec.open = spec.image = spec.failed = spec.over = 0;
  spec.members = 0;
  spec.parts = 0;
  spec.bytes = 0;
}

/* The first image data of a picture, or first payload that may have held
 * some, pays the charge. */
static void spec_open(void) {
  if (!spec.image) {
    spec.failed |= spec.charge;
    spec.charge = 0;
  }
  spec.open = spec.image = 1;
}

/* A readable header: a changed FID ends the attempt in progress. The first
 * one after a restart goes on with the interrupted picture if its FID did
 * not change. */
static void spec_header(uint8_t flags) {
  uint8_t fid = flags & UVC_STREAM_FID;
  if (spec.resumed && spec.mid && fid == spec.fid)
    spec.failed = spec.open = 1;
  spec.resumed = 0;
  spec.mid = !(flags & UVC_STREAM_EOF);
  if (fid != spec.fid) {
    int carried = spec.unnamed;
    if (spec.open) {
      spec_close();
    } else {
      carried |= spec.failed;
      spec.image = 0;
      spec.members = 0;
      spec.parts = 0;
    }
    spec.failed = carried;
  }
  spec.fid = fid;
  spec.unnamed = 0;
}

/* Bytes are being dropped; these may hold image data. Eight pictures of the maximum size
 * in full payloads is the limit, with headers of 255 bytes, but at most half
 * a payload and at least 12 bytes, whatever the headers were. */
static void spec_silence(size_t bytes) {
  const size_t size = ctrl.dwMaxPayloadTransferSize;
  size_t image = size - (size / 2 > 255 ? 255 : size / 2 > 12 ? size / 2 : 12);
  int budget = 8 * size * ((ctrl.dwMaxVideoFrameSize + image - 1) / image);
  spec.silent += bytes;
  if (!spec.lost && (spec.overs >= 8 || spec.silent >= (size_t)budget)) {
    spec_covered[COVER_OVERSIZE_LOST] += spec.silent < (size_t)budget;
    spec.lost = spec.pending = 1;
    ++spec.signals;
    ++spec_covered[COVER_LOST];
  }
}

/* One unit of which k bytes arrived. */
static void spec_apply(struct spec_unit u, size_t k) {
  if (u.kind == SPEC_NONE)
    return;
  if (u.kind == SPEC_UNNAMED) {
    spec.failed = spec.unnamed = 1;
    spec_silence(k);
    return;
  }
  int dropped = u.kind == SPEC_NAMED;
  spec_header(u.flags);
  spec.silent += u.data ? k : 0;
  if (u.picture >= 0)
    spec.members |= 1u << u.picture;
  if (u.kind == SPEC_NAMED) {
    if (u.data)
      spec_open();
    spec_covered[COVER_EMPTY_ERROR] += spec.charge && !(u.flags & UVC_STREAM_EOF);
    spec.failed = spec.open = 1;
  } else {
    spec.parts += u.picture >= 0;
    if (u.data) {
      spec_open();
      spec.bytes += u.data;
      if (spec.bytes > ctrl.dwMaxVideoFrameSize) {
        spec.bytes = ctrl.dwMaxVideoFrameSize;
        if (!spec_raw) {
          spec_covered[COVER_OVERSIZE] += !spec.failed;
          spec.overs += !spec.over;
          spec.over = spec.failed = dropped = 1;
        }
      }
    }
  }
  int full = spec.bytes == ctrl.dwMaxVideoFrameSize;
  spec_covered[COVER_JOINED] += full && spec.failed;
  if ((u.flags & UVC_STREAM_EOF) || (full && spec_raw && !spec.failed)) {
    spec.mid = 0;
    if (spec.open || spec.failed) {
      spec_close();
    } else {
      spec.members = 0;
      spec.parts = 0;
    }
  }
  if (dropped || spec.failed) /* Good payloads alone never report. */
    spec_silence(0);
}

/* Whatever comes out is one whole picture of the camera, a later one than before, and
 * its number shows if one is missing in between. */
static void spec_judge(uvc_stream_handle_t *s) {
  uvc_frame_t *f;
  uvc_error_t result;
  while ((result = uvc_stream_get_frame(s, &f, -1)) == UVC_SUCCESS && f) {
    int k = truth.newest + 1;
    while (k < SPEC_PICTURES && (spec_pictures[k].bytes != f->data_bytes ||
           memcmp(spec_pictures[k].data, f->data, f->data_bytes)))
      ++k;
    CHECK(k < SPEC_PICTURES && !spec_pictures[k].broken);
    const struct spec_picture *p = &spec_pictures[k];
    /* A payload dropped before its picture's first bytes was only a header: what that
     * said can be missing, but nothing else may take its place. */
    size_t m = 0;
    for (size_t i = 0; i < p->metas; ++i)
      m += m < f->metadata_bytes && ((uint8_t *)f->metadata)[m] == p->meta[i];
    CHECK(m == f->metadata_bytes);
    if (s->hold_seq == f->sequence) { /* else one behind it is held by now */
      CHECK(s->hold_pts == p->pts || !s->hold_pts);
      CHECK(s->hold_last_scr == p->scr || s->hold_last_scr < p->scr);
    }
    CHECK(f->sequence > truth.seq + (truth.seq && k > truth.newest + 1));
    truth.newest = k;
    truth.seq = f->sequence;
    ++truth.out;
  }
  CHECK(result == UVC_SUCCESS || result == UVC_ERROR_IO);
}

/* Compare everything a consumer can observe with the model. */
static void spec_compare(uvc_stream_handle_t *s, int iso) {
  static const struct spec_picture none;
  const struct spec_picture *p = spec.held >= 0 ? &spec_pictures[spec.held] : &none;
  uvc_frame_t *f;
  snprintf(during, sizeof(during), "spec_%s sequence %u step %u", iso ? "iso" : "bulk",
           spec_index, ++spec.step);
  /* The rule knows one picture only: the second that a request ends hides the first. */
  truth.on |= s->queued.used;
  if (truth.on) {
    ++truth.judged;
    spec_judge(s);
    publications = spec_publications = 0;
    return;
  }
  ++truth.exact;
  CHECK(s->seq == spec.seq && s->hold_seq == spec.held_seq);
  CHECK(tick == spec.tick && broadcasts == spec.signals);
  CHECK(s->hold_bytes == p->bytes && !memcmp(s->holdbuf, p->data, p->bytes));
  CHECK(s->meta_hold_bytes == p->metas && !memcmp(s->meta_holdbuf, p->meta, p->metas));
  CHECK(s->hold_pts == p->pts && s->hold_last_scr == p->scr);
  CHECK(s->capture_time_finished.tv_sec == (spec.held >= 0 ? spec.held_tick : 0));
  CHECK(publications == spec_publications);
  for (int i = 0; i < publications; ++i)
    CHECK(!memcmp(&published[i], &spec_published[i], sizeof(published[i])));
  publications = spec_publications = 0;
  uvc_error_t result = uvc_stream_get_frame(s, &f, -1);
  if (spec.held_seq == spec.polled) {
    CHECK(!f && result == (spec.lost || spec.pending ? UVC_ERROR_IO : UVC_SUCCESS));
    spec.pending = 0;
    return;
  }
  CHECK(result == UVC_SUCCESS);
  size_t shown = spec_raw && p->bytes < 4 ? 4 : p->bytes; /* A short raw picture is padded. */
  CHECK(f && f->sequence == spec.held_seq && f->data_bytes == shown);
  CHECK(!memcmp(f->data, p->data, shown) && f->metadata_bytes == p->metas);
  CHECK(!p->metas || !memcmp(f->metadata, p->meta, p->metas));
  spec.polled = truth.seq = spec.held_seq;
  truth.newest = spec.held;
  ++truth.out;
}

/* What a cut unit still tells: the flags once two bytes under a valid
 * header length arrived. */
static struct spec_unit spec_cut(const uint8_t *b, size_t m, struct spec_unit u) {
  if (m >= 2 && b[0] >= 2)
    return (struct spec_unit){SPEC_NAMED, u.picture, b[1], 1, 0};
  return (struct spec_unit){.kind = SPEC_UNNAMED};
}

/* What one isochronous packet that reported n bytes of payload u tells. */
static struct spec_unit spec_packet(int status, const uint8_t *b, size_t n, struct spec_unit u) {
  if (status == LIBUSB_TRANSFER_COMPLETED)
    return n ? u : (struct spec_unit){.kind = SPEC_NONE};
  if (n && (status == LIBUSB_TRANSFER_TIMED_OUT || status == LIBUSB_TRANSFER_CANCELLED))
    return spec_cut(b, n, u);
  return (struct spec_unit){.kind = SPEC_UNNAMED};
}

/* Bytes the device puts into one bulk request from its position: up to the
 * request size, ending early after a payload shorter than that. At a host
 * restart point the request is still waiting for more (ended 0). Returns the
 * count and the end position. */
static size_t spec_extent(int *end_p, size_t *end_o, int *ended) {
  const size_t size = ctrl.dwMaxPayloadTransferSize;
  int p = spec_dev.p;
  size_t o = spec_dev.o, c = 0;
  *ended = 0;
  while (c < size && p < spec_units && !(o == 0 && spec_stream[p].restart)) {
    size_t n = spec_stream[p].n, take = n - o < size - c ? n - o : size - c;
    c += take;
    o += take;
    if (o == n) {
      ++p;
      o = 0;
      if (n < size) {
        *ended = 1;
        break;
      }
    }
  }
  *ended |= c == size;
  *end_p = p;
  *end_o = o;
  return c;
}

/* Moves k device bytes into out. */
static void spec_take(uint8_t *out, size_t k) {
  while (k) {
    const struct spec_payload *u = &spec_stream[spec_dev.p];
    size_t take = u->n - spec_dev.o < k ? u->n - spec_dev.o : k;
    memcpy(out, u->b + spec_dev.o, take);
    out += take;
    k -= take;
    spec_dev.o += take;
    if (spec_dev.o == u->n) {
      ++spec_dev.p;
      spec_dev.o = 0;
    }
  }
}

/* The payload start is lost. The open picture fails, and the next one with
 * image data is charged with the rest of the payload, whether or not it
 * comes. */
static void spec_rest(void) {
  spec.failed |= spec.open;
  spec.charge = 1;
  spec.sync = 0;
}

/* The rule for one bulk request that reported k bytes. start is the device
 * position it began at; only the truth check uses it. */
static void spec_bulk_rule(int status, const uint8_t *buf, size_t k, int start_p, size_t start_o) {
  const size_t size = ctrl.dwMaxPayloadTransferSize;
  int overflow = status == LIBUSB_TRANSFER_OVERFLOW; /* its length means nothing */
  if (!spec.sync) {
    spec_covered[COVER_DISCARDED] += status == LIBUSB_TRANSFER_COMPLETED;
    if (status == LIBUSB_TRANSFER_COMPLETED && k < size)
      spec.sync = 1; /* A short request ended a payload. */
    spec_silence(overflow ? size : k);
  } else if (status == LIBUSB_TRANSFER_COMPLETED) {
    /* The rule parses this request as one payload: it must be one. */
    CHECK(!start_o && start_p < spec_units && k == spec_stream[start_p].n &&
          spec_dev.p == start_p + 1 && !spec_dev.o);
    spec_apply(spec_stream[start_p].meaning, k);
  } else if (status == LIBUSB_TRANSFER_TIMED_OUT || status == LIBUSB_TRANSFER_CANCELLED) {
    if (!k)
      return;
    CHECK(!start_o); /* The cut began a payload. */
    spec_apply(spec_cut(buf, k, spec_stream[start_p].meaning), k);
    if (k < size) /* A filled request cut nothing. */
      spec_rest();
  } else if (k || overflow) {
    spec_rest();
    spec_silence(overflow ? size : k);
  } else {
    spec_apply((struct spec_unit){.kind = SPEC_UNNAMED}, 0);
  }
}

/* Delivers one bulk request that reported k bytes, then applies the rule. */
static void spec_bulk_complete(uvc_stream_handle_t *s, int status, const uint8_t *buf, size_t k,
                               int start_p, size_t start_o) {
  struct libusb_transfer *t = pending[0];
  int terminal = status == LIBUSB_TRANSFER_ERROR;
  memcpy(t->buffer, buf, k);
  t->status = status;
  t->actual_length = k;
  if (terminal) {
    pending[0] = pending[1];
    pending[1] = NULL;
    submits = 1;
    retired = 1;
    ++spec.signals; /* for the retired slot */
  }
  completing = !terminal;
  t->callback(t);
  CHECK(!completing);
  truth.on |= !spec_raw && (k == ctrl.dwMaxPayloadTransferSize || s->unproven_starts);
  spec_bulk_rule(status, buf, k, start_p, start_o);
  spec_compare(s, 0);
}

/* A camera that begins again starts with a whole picture. */
static void spec_next_picture(void) {
  spec_dev.p += spec_dev.o != 0;
  spec_dev.o = 0;
  while (spec_dev.p < spec_units && !spec_stream[spec_dev.p].first)
    ++spec_dev.p;
}

/* The rule for a stop and start; the first cancelled bulk request had
 * received the k bytes at buf. */
static void spec_restart_rule(int iso, const uint8_t *buf, size_t k, int start_p, size_t start_o) {
  if (!iso)
    spec_bulk_rule(LIBUSB_TRANSFER_CANCELLED, buf, k, start_p, start_o);
  publications = spec_publications = 0;
  spec_covered[COVER_INTERRUPTED] += spec.mid;
  ++spec_covered[COVER_RESTART];
  spec_covered[COVER_PENDING] += spec.failed && !spec.open && !spec.unnamed && !spec.charge;
  spec.charge |= iso || spec.unnamed || (spec.failed && !spec.open);
  spec.mid &= !iso;
  spec.image &= !iso;
  spec.resumed = 1;
  spec.lost = spec.pending = spec.silent = spec.overs = 0;
  spec.open = spec.failed = spec.unnamed = spec.over = 0;
  spec.members = 0;
  spec.parts = 0;
  spec.bytes = 0;
  spec.held = -1;
  spec.seq = 1;
  spec.held_seq = spec.polled = 0;
  spec.tick = tick;
  spec.signals = broadcasts;
}

static void spec_restart(uvc_stream_handle_t *s, int iso, const uint8_t *buf, size_t k,
                         int start_p, size_t start_o) {
  restart_stream(s, buf, k);
  truth.on |= !spec_raw && !iso;
  truth.seq = 0;
  spec_restart_rule(iso, buf, k, start_p, start_o);
  spec_covered[COVER_STOP_CUT] += k != 0;
  if (spec_random(3) == 0) /* This camera did begin again. */
    spec_next_picture();
}

static void spec_begin(void) {
  memset(&spec, 0, sizeof(spec));
  spec.held = -1;
  spec.seq = 1;
  spec.sync = 1;
  spec.tick = tick;
  spec.signals = broadcasts;
}

/* What a consumer does when the stream is lost: closing and opening it
 * commits the format again, which starts the camera's stream. */
static uvc_stream_handle_t *spec_reopen(uvc_stream_handle_t *s) {
  waiting = NULL;
  close_stream(s);
  s = start_stream(0);
  waiting = s;
  publications = spec_publications = 0;
  truth.on = truth.seq = 0;
  spec_begin();
  spec_next_picture();
  ++spec_covered[COVER_REOPENED];
  return s;
}

static uvc_stream_handle_t *spec_bulk_run(uvc_stream_handle_t *s) {
  const size_t size = ctrl.dwMaxPayloadTransferSize;
  uint8_t buf[16];
  while (spec_dev.p < spec_units) {
    int start_p = spec_dev.p, end_p, ended;
    size_t start_o = spec_dev.o, end_o, c = spec_extent(&end_p, &end_o, &ended), k = c;
    if (!ended && end_p == spec_units)
      break; /* The camera has nothing left to end this request. */
    unsigned r = spec_random(1000);
    if (!ended || r < 8) {
      k = ended && c ? spec_random(c) : c;
      spec_take(buf, k);
      if (!ended)
        spec_dev.p = end_p + 1;
      spec_restart(s, 0, buf, k, start_p, start_o);
      spec_compare(s, 0);
      continue;
    }
    int status = LIBUSB_TRANSFER_COMPLETED;
    if (r < 120 && c) {
      status = LIBUSB_TRANSFER_TIMED_OUT;
      k = 1 + spec_random(c);
    } else if (r < 160) {
      status = LIBUSB_TRANSFER_TIMED_OUT;
      k = 0;
    } else if (r < 200) {
      status = spec_random(2) ? LIBUSB_TRANSFER_STALL : LIBUSB_TRANSFER_OVERFLOW;
      k = spec_random(c + 1);
    } else if (r < 210 && submits == 2) {
      status = LIBUSB_TRANSFER_ERROR;
      k = spec_random(c + 1);
      ++spec_covered[COVER_SLOT];
    }
    spec_take(buf, k);
    size_t reported = status == LIBUSB_TRANSFER_OVERFLOW ? spec_random(k + 1) : k;
    if (status == LIBUSB_TRANSFER_COMPLETED) {
      spec_dev.p = end_p; /* also past a zero-length payload */
      spec_dev.o = end_o;
      spec_covered[COVER_MIXED] += end_p > start_p + 1 || (end_p == start_p + 1 && end_o);
      spec_covered[COVER_FULL] += !start_o && k == size && end_p == start_p + 1 && !end_o;
    } else if (k) {
      if (status == LIBUSB_TRANSFER_TIMED_OUT) {
        ++spec_covered[COVER_PARTIAL];
        ++spec_covered[COVER_TIMEOUT_DATA];
        spec_covered[COVER_HEAD] += !start_o && spec_stream[start_p].first;
        spec_covered[COVER_TAIL] += !start_o && spec_stream[start_p].last;
        spec_covered[COVER_EXHAUSTED] += k == size;
      } else {
        ++spec_covered[COVER_STALL];
      }
      if (spec_dev.o) { /* Mid-payload: the device sends the rest or drops it. */
        if (spec_random(2)) {
          ++spec_dev.p;
          spec_dev.o = 0;
          ++spec_covered[COVER_ABANDONED];
        } else {
          ++spec_covered[COVER_RESENT];
        }
      }
    } else {
      ++spec_covered[status == LIBUSB_TRANSFER_TIMED_OUT ? COVER_TIMEOUT_EMPTY : COVER_STALL];
    }
    spec_bulk_complete(s, status, buf, reported, start_p, start_o);
    if (spec.lost && !spec_random(8))
      s = spec_reopen(s);
  }
  return s;
}

/* Completes the filled isochronous transfer: its packets in order, then
 * the transfer's own status. An early end lost what followed. */
static void spec_iso_fire(uvc_stream_handle_t *s) {
  struct libusb_transfer *t = pending[0];
  int status = spec_iso.outage >= 0 ? spec_iso.status : LIBUSB_TRANSFER_COMPLETED;
  t->status = status;
  t->actual_length = 0;
  completing = 1;
  t->callback(t);
  CHECK(!completing);
  for (int i = 0; i < t->num_iso_packets; ++i)
    spec_apply(spec_iso.units[i], spec_iso.bytes[i]);
  if (status != LIBUSB_TRANSFER_COMPLETED) {
    spec_apply((struct spec_unit){.kind = SPEC_UNNAMED}, 0);
    spec_iso.drop = spec_random(3);
    ++spec_covered[COVER_OUTAGE];
  }
  spec_iso.slot = 0;
  spec_iso.outage = -1;
  spec_compare(s, 1);
}

static void spec_iso_unit(uvc_stream_handle_t *s, const uint8_t *b, size_t n,
                          struct spec_unit u, int first, int last) {
  static const int empty_failures[] = {
    LIBUSB_TRANSFER_ERROR, LIBUSB_TRANSFER_TIMED_OUT, LIBUSB_TRANSFER_CANCELLED,
    LIBUSB_TRANSFER_STALL, LIBUSB_TRANSFER_OVERFLOW
  };
  static const int outages[] = {
    LIBUSB_TRANSFER_TIMED_OUT, LIBUSB_TRANSFER_TIMED_OUT, LIBUSB_TRANSFER_STALL,
    LIBUSB_TRANSFER_OVERFLOW
  };
  struct libusb_transfer *t = pending[0];
  if (spec_iso.drop) { /* Sent during the outage, never received. */
    --spec_iso.drop;
    return;
  }
  if (!spec_iso.slot && !spec_random(16)) {
    spec_iso.outage = spec_random(t->num_iso_packets);
    spec_iso.status = outages[spec_random(4)];
    spec_iso.style = spec_random(3);
  }
  struct libusb_iso_packet_descriptor *d = &t->iso_packet_desc[spec_iso.slot];
  uint8_t *packet_buffer = t->buffer + 16 * spec_iso.slot;
  int reported = 1;
  unsigned r = spec_random(100);
  if (spec_iso.outage >= 0 && spec_iso.slot >= spec_iso.outage) {
    /* The transfer ended before this packet: the backend reports it empty,
     * cancelled, or leaves its earlier results. */
    if (spec_iso.style < 2) {
      d->status = spec_iso.style ? LIBUSB_TRANSFER_CANCELLED : LIBUSB_TRANSFER_COMPLETED;
      d->actual_length = 0;
    } else {
      reported = 0;
      ++spec_covered[COVER_STALE];
    }
  } else if (r < 7 || (!n && r < 10)) {
    d->status = empty_failures[spec_random(5)];
    d->actual_length = 0;
    ++spec_covered[COVER_EMPTY_FAILED];
    spec_covered[COVER_CANCELLED] += d->status == LIBUSB_TRANSFER_CANCELLED;
  } else if (r < 12 && n) {
    size_t m = 1 + spec_random(n);
    static const int untrusted[] = {
      LIBUSB_TRANSFER_ERROR, LIBUSB_TRANSFER_STALL, LIBUSB_TRANSFER_OVERFLOW
    };
    memcpy(packet_buffer, b, m);
    d->status = untrusted[spec_random(3)];
    d->actual_length = m;
    ++spec_covered[COVER_STALL];
  } else if (r < 24 && n > 1) {
    size_t m = 1 + spec_random(n - 1);
    memcpy(packet_buffer, b, m);
    d->status = spec_random(2) ? LIBUSB_TRANSFER_TIMED_OUT : LIBUSB_TRANSFER_CANCELLED;
    d->actual_length = m;
    spec_covered[COVER_HEAD] += first;
    spec_covered[COVER_TAIL] += last;
    ++spec_covered[COVER_PARTIAL];
    ++spec_covered[COVER_TIMEOUT_DATA];
    spec_covered[COVER_CANCELLED] += d->status == LIBUSB_TRANSFER_CANCELLED;
  } else if (r < 29) { /* The backend leaves the earlier results. */
    reported = 0;
    ++spec_covered[COVER_STALE];
  } else {
    memcpy(packet_buffer, b, n);
    d->status = LIBUSB_TRANSFER_COMPLETED;
    d->actual_length = n;
    spec_covered[COVER_FULL] += n == 16;
  }
  spec_iso.bytes[spec_iso.slot] = reported ? d->actual_length : 0;
  spec_iso.units[spec_iso.slot++] = reported
      ? spec_packet(d->status, b, d->actual_length, u) : (struct spec_unit){.kind = SPEC_UNNAMED};
  if (spec_iso.slot == t->num_iso_packets)
    spec_iso_fire(s);
}

static void spec_iso_run(uvc_stream_handle_t *s) {
  static const uint8_t nothing[1];
  while (spec_dev.p < spec_units) {
    const struct spec_payload *u = &spec_stream[spec_dev.p++];
    if (u->restart) { /* A transfer still filling is cancelled with its packets. */
      spec_iso.slot = 0;
      spec_iso.outage = -1;
      spec_iso.drop = spec_random(3);
      spec_restart(s, 1, NULL, 0, 0, 0);
      spec_compare(s, 1);
      continue;
    }
    spec_iso_unit(s, u->b, u->n, u->meaning, u->first, u->last);
  }
  while (spec_iso.slot)
    spec_iso_unit(s, nothing, 0, (struct spec_unit){.kind = SPEC_NONE}, 0, 0);
}

/* Builds payload j of picture k (or an idle header) with data bytes, or as
 * a payload filling a whole request (every header field and three data
 * bytes) when full is set, and records the truth. Returns its data bytes. */
enum { BARE = 2 }; /* for full: a 2-byte header, with the data given */
static size_t spec_payload(int k, int j, uint8_t flags, size_t data, int full, int idle,
                           int first, int last) {
  CHECK(spec_units < SPEC_UNITS);
  struct spec_payload *u = &spec_stream[spec_units++];
  struct spec_picture *p = &spec_pictures[k];
  int bare = full == BARE, pts = !bare && (spec_random(2) || full);
  int scr = !bare && (spec_random(2) || full), meta = !bare && (!spec_random(3) || full);
  uint32_t pts_value = idle ? 0x3000 : 0x1000 + k, scr_value = idle ? 0x3001 : 0x2000 + 16 * k + j;
  size_t n = 2, header = 2 + 4 * pts + 6 * scr + meta;
  memset(u, 0, sizeof(*u));
  if (full && !bare)
    data = 16 - header;
  u->b[0] = header;
  u->b[1] = UVC_STREAM_EOH | flags | (pts ? UVC_STREAM_PTS : 0) | (scr ? UVC_STREAM_SCR : 0);
  if (pts) {
    for (int i = 0; i < 4; ++i)
      u->b[n++] = pts_value >> 8 * i;
  }
  if (scr) {
    for (int i = 0; i < 6; ++i)
      u->b[n++] = i < 4 ? scr_value >> 8 * i : 0;
  }
  if (meta)
    u->b[n++] = idle ? 0xee : 0xa0 + 4 * k + j;
  for (size_t i = 0; i < data; ++i)
    u->b[n++] = 1 + (31 * k + 15 * j + i) % 250;
  if (first && data > 4)
    memcpy(u->b + n - data, (uint8_t[]){0, 0, 0, 1}, 4); /* as a real picture begins */
  u->n = n;
  u->first = first;
  u->last = last;
  u->meaning = (struct spec_unit){SPEC_WHOLE, idle ? -1 : k, u->b[1], data, header};
  if (!idle) {
    if (pts)
      p->pts = pts_value;
    if (scr)
      p->scr = scr_value;
    if (meta)
      p->meta[p->metas++] = u->b[n - data - 1];
    memcpy(p->data + p->bytes, u->b + n - data, data);
    p->bytes += data;
    ++p->sent;
  }
  return data;
}

/* Damages the payload just built so it can't be received whole and valid. */
static void spec_impair(int k, int error) {
  struct spec_payload *u = &spec_stream[spec_units - 1];
  unsigned r = error ? 0 : spec_random(100);
  spec_pictures[k].broken |= r < 12;
  if (r < 4) {
    u->b[1] |= UVC_STREAM_ERR;
    u->meaning = (struct spec_unit){SPEC_NAMED, k, u->b[1], u->meaning.data, 0};
    ++spec_covered[COVER_ERR];
  } else if (r < 7) {
    u->b[0] = u->n + 1 + spec_random(8);
    u->meaning = (struct spec_unit){SPEC_NAMED, k, u->b[1], 1, 0};
    ++spec_covered[COVER_TRUNCATED];
  } else if (r < 9) {
    u->b[0] = spec_random(2);
    u->meaning = (struct spec_unit){.kind = SPEC_UNNAMED};
    ++spec_covered[COVER_SHORT_HEADER];
  } else if (r < 12) { /* Declare a field the header has no room for. */
    if (!(u->b[1] & UVC_STREAM_PTS))
      u->b[1] |= UVC_STREAM_PTS;
    else if (!(u->b[1] & UVC_STREAM_SCR))
      u->b[1] |= UVC_STREAM_SCR;
    else
      u->b[0] = 10; /* PTS and a 4-byte SCR, without the SOF counter */
    u->meaning = (struct spec_unit){SPEC_NAMED, k, u->b[1], 1, 0};
    ++spec_covered[COVER_FIELDS];
  }
}

static void spec_sequence(int iso, unsigned index) {
  memset(spec_pictures, 0, sizeof(spec_pictures));
  memset(&spec_iso, 0, sizeof(spec_iso));
  memset(&spec_dev, 0, sizeof(spec_dev));
  spec_units = 0;
  truth.on = truth.seq = 0;
  truth.newest = -1;
  spec_iso.outage = -1;
  spec_index = index;
  spec_state = (0x9e3779b9u ^ (index + 1) * 2654435761u ^ (iso ? 0x85ebca6bu : 0)) | 1;
  int full_camera = !spec_random(6); /* every payload fills its request */
  int fixed_camera = !full_camera && !spec_random(5); /* pictures of the maximum size */
  int over_camera = fixed_camera && !spec_raw && !spec_random(4); /* or all larger */
  int pictures = full_camera ? 14 + spec_random(7) : over_camera ? 24 + spec_random(7) : 3 + spec_random(6);
  int eof_style = spec_random(3);
  spec_covered[COVER_FULL_CAMERA] += full_camera;
  ctrl.dwMaxVideoFrameSize = full_camera && !iso ? 12 : 32; /* so that some are lost */
  uint8_t fid = spec_random(2) ? UVC_STREAM_FID : 0;
  for (int k = 0; k < pictures; ++k) {
    fid ^= UVC_STREAM_FID;
    ++spec_covered[COVER_TOGGLE];
    int eof = eof_style == 0 || (eof_style == 2 && spec_random(2));
    /* A byte too many, in the last payload (1) or in one more (2). */
    int over = over_camera ? 1 + spec_random(2) : fixed_camera && !spec_raw ? spec_random(4) : 0;
    int payloads = fixed_camera ? 3 + (over == 2) : 1 + spec_random(3);
    int trailer = eof && !full_camera && !(fixed_camera && spec_raw) && !spec_random(4);
    size_t total = 0;
    ++spec_covered[eof ? COVER_EOF : COVER_NO_EOF];
    for (int j = 0; j < payloads + trailer; ++j) {
      int last = j == payloads + trailer - 1;
      int full = full_camera || (j < payloads && !spec_random(5)), error = 0;
      if (!spec_random(60)) {
        CHECK(spec_units < SPEC_UNITS);
        spec_stream[spec_units++] = (struct spec_payload){.restart = 1};
        error = !full_camera && !fixed_camera && j < payloads - 1 && spec_random(2);
      }
      size_t data = j < payloads ? spec_random(4) : 0;
      if (j == payloads - 1 && !total && !data)
        data = 1 + spec_random(3);
      if (error) /* an empty payload with the error bit */
        full = data = 0;
      if (fixed_camera && j < payloads) {
        full = BARE;
        data = j < 2 ? 14 : j == 2 ? 4 + (over == 1) : 1;
      }
      data = spec_payload(k, j, fid | (eof && last ? UVC_STREAM_EOF : 0), data, full, 0, !j, last);
      total += data;
      spec_covered[COVER_HEADER_ONLY] += !data;
      if (!over_camera) /* Its payloads arrive whole, so that eight in a row run past. */
        spec_impair(k, error);
    }
    /* A full-size camera sends at most an occasional empty payload. */
    for (unsigned idle = full_camera ? !spec_random(8) : spec_random(3); idle; --idle) {
      ++spec_covered[COVER_IDLE];
      if (eof && !full_camera && spec_random(2)) {
        if (!spec_random(10)) { /* a broken payload between pictures */
          spec_payload(k, 0, fid, 0, 0, 1, 0, 0);
          spec_stream[spec_units - 1].b[0] = spec_random(2);
          spec_stream[spec_units - 1].meaning = (struct spec_unit){.kind = SPEC_UNNAMED};
          ++spec_covered[COVER_SHORT_HEADER];
        }
        spec_payload(k, 0, fid, 0, 0, 1, 0, 0);
        if (!spec_random(10)) {
          CHECK(spec_units < SPEC_UNITS);
          spec_stream[spec_units++] = (struct spec_payload){.restart = 1};
        }
      } else {
        CHECK(spec_units < SPEC_UNITS);
        spec_stream[spec_units++] = (struct spec_payload){.meaning = {.kind = SPEC_NONE}};
      }
    }
  }
  tick = 0;
  broadcasts = 0;
  publications = spec_publications = 0;
  spec_begin();
  uvc_stream_handle_t *s = start_stream(iso);
  waiting = s;
  on_wait = forbid_wait;
  if (iso)
    spec_iso_run(s);
  else
    s = spec_bulk_run(s);
  waiting = NULL;
  on_wait = NULL;
  close_stream(s);
  during[0] = 0;
}

static void spec_suite(int iso) {
  /* Shapes that exist on one transport only. */
  const uint64_t bulk_only = 1ull << COVER_TIMEOUT_EMPTY | 1ull << COVER_RESENT |
                             1ull << COVER_ABANDONED | 1ull << COVER_MIXED |
                             1ull << COVER_EXHAUSTED | 1ull << COVER_DISCARDED |
                             1ull << COVER_STOP_CUT | 1ull << COVER_SLOT |
                             1ull << COVER_LOST | 1ull << COVER_FOUND |
                             1ull << COVER_REOPENED;
  const uint64_t iso_only = 1ull << COVER_EMPTY_FAILED | 1ull << COVER_CANCELLED |
                            1ull << COVER_STALE | 1ull << COVER_OUTAGE;
  mute_library = 1;
  for (spec_raw = 0; spec_raw < 2; ++spec_raw) {
    raw_camera(spec_raw);
    memset(&truth, 0, sizeof(truth));
    unsigned published = spec_covered[COVER_PUBLISHED];
    for (unsigned i = 0; i < SPEC_SEQUENCES; ++i)
      spec_sequence(iso, i);
    published = spec_covered[COVER_PUBLISHED] - published;
    printf("spec_%s, %s: %u sequences, %u requests against the rule and %u against the truth, "
           "%u pictures out, %u by the rule\n", iso ? "iso" : "bulk", spec_raw ? "raw" : "compressed",
           SPEC_SEQUENCES, truth.exact, truth.judged, truth.out, published);
    /* Only compressed bulk pictures may cost more than the rule says. */
    CHECK(spec_raw || iso ? !truth.judged : truth.exact && truth.judged);
  }
  for (int c = 0; c < COVERS; ++c) {
    printf("  %-20s %u\n", spec_cover_names[c], spec_covered[c]);
    if (!((iso ? bulk_only : iso_only) & 1ull << c))
      CHECK(spec_covered[c] >= 20);
  }
}

/* ===== Liveness =====
 *
 * A camera that keeps sending good pictures must be seen again after any
 * single loss. This uses only what the camera did (which payloads make up a
 * picture, which bytes it sent) and what a consumer gets. It shares no state
 * or transition with the model above, which would agree with a library that
 * stays silent forever. The documented drop rule: every published picture is
 * whole. A later picture that ends before, or in, the first bulk request to
 * end short goes unread; besides those, at most four are lost: one before
 * the cut, the cut one and the two after the unread ones. If 384 bytes, eight
 * maximum-size pictures of three full payloads, come without a published
 * picture, polling reports the stream lost, and after a reopen the first
 * picture is published. Image bytes imitate payload headers.
 *
 * live_bulk and live_iso judge the library. A full request ends a payload only if
 * the pictures are raw, so live_bulk sends such, and live_compressed sends the same
 * losses to cameras with compressed pictures, with and without a start code. They send
 * no empty packet either, so a picture that ends in a full payload comes out of the
 * next request. live_model puts the same traces
 * through the rule of the model above and judges what that publishes, so the
 * two models can't agree on a blind spot: they must publish the same
 * pictures as the library, and the model must keep the drop rule itself. */
static const struct camera {
  const char *name;
  int payloads, eof, full; /* eof 2: a header-only last payload carries it */
} cameras[] = {
  {"one payload", 1, 1, 0}, {"three payloads", 3, 1, 0}, {"header-only EOF", 3, 2, 0},
  {"no EOF", 2, 0, 0}, {"full payloads", 2, 1, 1}, {"full payloads, no EOF", 2, 0, 1},
  {"one full payload", 1, 1, 1}
};

/* Pictures of one stream that end differently. */
enum style { FULL, FULL_NO_EOF, TWO_FULL, SHORT, SHORT_NO_EOF, TWO, STYLES };
static const struct camera styles[STYLES] = {
  {"one full payload", 1, 1, 1}, {"one full payload, no EOF", 1, 0, 1},
  {"two full payloads", 2, 1, 1}, {"one short payload", 1, 1, 0},
  {"one short payload, no EOF", 1, 0, 0}, {"two payloads", 2, 1, 0}
};

static struct {
  const struct camera *c; /* every picture after the mixed ones */
  int mixed;
  uint8_t mix[16];
  int k, j; /* the payload the camera sends next, from byte o */
  size_t o;
  int from_k, from_j; /* where the current request or packet began */
  size_t from_o;
  size_t last, quiet; /* bytes of the last request; since the last publication */
  int touched, found; /* last picture the loss touched; a request ended short */
  int unread; /* later pictures that ended by then */
  int first; /* first picture published after the touched one */
  int newest, polled, gap; /* pictures published, polled, missing in between */
} cam;
static int shadow; /* judge the model's publications, not the library's */
static int joins; /* its pictures are compressed */
static int start_codes; /* and begin with a start code. Else they are too short to tell. */
enum { LIVE_LOST = 384, UNREAD = 12 };

static const struct camera *live_style(int k) {
  return k < cam.mixed ? &styles[cam.mix[k]] : cam.c;
}

/* Payload j of picture k; its last image byte names both. */
static size_t live_payload(int k, int j, uint8_t *b) {
  const struct camera *c = live_style(k);
  int last = j == c->payloads - 1;
  size_t n = last && c->eof == 2 ? 12 : last && !c->full ? 13 : 16;
  b[0] = 12;
  b[1] = UVC_STREAM_EOH | UVC_STREAM_PTS | UVC_STREAM_SCR | (k & 1) |
         (last && c->eof ? UVC_STREAM_EOF : 0);
  for (size_t i = 2; i < n; ++i)
    b[i] = i & 1 ? 0x82 | (k & 1) : 2;
  if (start_codes && !j && n == 16)
    memcpy(b + 12, (uint8_t[]){0, 0, 1}, 3);
  if (n > 12)
    b[n - 1] = 0x40 + 4 * k + j;
  return n;
}

static void live_next(void) {
  cam.o = 0;
  if (++cam.j == live_style(cam.k)->payloads) {
    cam.j = 0;
    ++cam.k;
  }
}

static void live_mark(void) {
  cam.from_k = cam.k;
  cam.from_j = cam.j;
  cam.from_o = cam.o;
}

/* The camera's next bytes for one request, limit at most. */
static size_t live_take(uint8_t *b, size_t limit) {
  size_t got = 0;
  live_mark();
  while (got < limit) {
    uint8_t p[16];
    size_t n = live_payload(cam.k, cam.j, p);
    size_t take = n - cam.o < limit - got ? n - cam.o : limit - got;
    memcpy(b + got, p + cam.o, take);
    got += take;
    cam.o += take;
    if (cam.o == n) {
      live_next();
      if (n < 16)
        break;
    }
  }
  return got;
}

/* Tells the model above which payloads this camera sends. */
static struct spec_payload *shadow_payload(int k, int j) {
  return &spec_stream[k * cam.c->payloads + j];
}
static void shadow_camera(void) {
  memset(spec_pictures, 0, sizeof(spec_pictures));
  spec_units = 0;
  for (int k = 0; k < SPEC_PICTURES; ++k) {
    for (int j = 0; j < cam.c->payloads; ++j) {
      struct spec_picture *p = &spec_pictures[k];
      struct spec_payload *u = shadow_payload(k, j);
      CHECK(u == &spec_stream[spec_units++] && spec_units <= SPEC_UNITS);
      u->n = live_payload(k, j, u->b);
      u->meaning = (struct spec_unit){SPEC_WHOLE, k, u->b[1], u->n - 12, 12};
      memcpy(p->data + p->bytes, u->b + 12, u->n - 12);
      p->bytes += u->n - 12;
      ++p->sent;
    }
  }
  spec_publications = 0;
  spec_begin();
}

static void live_deliver(int iso, int status, const uint8_t *b, size_t n, size_t reported) {
  struct libusb_transfer *t = pending[0];
  int terminal = !iso && status == LIBUSB_TRANSFER_ERROR;
  memcpy(t->buffer, b, n);
  t->status = iso ? LIBUSB_TRANSFER_COMPLETED : status;
  if (iso)
    report_packets(t, (struct iso_packet){.status = status, .n = reported},
                   (struct iso_packet){.status = LIBUSB_TRANSFER_COMPLETED});
  else
    t->actual_length = reported;
  if (terminal) {
    pending[0] = pending[1];
    pending[1] = NULL;
    submits = 1;
    retired = 1;
  }
  completing = !terminal;
  t->callback(t);
  CHECK(!completing);
  cam.last = status == LIBUSB_TRANSFER_OVERFLOW ? 16 : reported; /* its length means nothing */
  cam.quiet += cam.last;
  if (shadow) {
    int p = cam.from_k * cam.c->payloads + cam.from_j;
    spec_dev.p = cam.k * cam.c->payloads + cam.j;
    spec_dev.o = cam.o;
    if (iso)
      spec_apply(spec_packet(status, b, n, spec_stream[p].meaning), n);
    else
      spec_bulk_rule(status, b, reported, p, cam.from_o);
  }
}

/* The picture an image belongs to; the image must be whole. */
static int live_picture(const uint8_t *data, size_t bytes) {
  CHECK(bytes);
  int k = (data[bytes - 1] - 0x40) / 4;
  uint8_t whole[64];
  size_t n = 0;
  for (int j = 0; j < live_style(k)->payloads; ++j) {
    uint8_t b[16];
    size_t size = live_payload(k, j, b);
    memcpy(whole + n, b + 12, size - 12);
    n += size - 12;
  }
  CHECK(n == bytes && !memcmp(whole, data, n));
  return k;
}

/* Judges what was published since the last call. */
static void live_seen(void) {
  const struct publication *list = shadow ? spec_published : published;
  CHECK(publications <= 8);
  if (shadow) {
    CHECK(publications == spec_publications);
    for (int i = 0; i < publications; ++i)
      CHECK(!memcmp(&published[i], &spec_published[i], sizeof(published[i])));
  }
  for (int i = 0; i < publications; ++i) {
    int k = live_picture(list[i].data, list[i].bytes);
    CHECK(k > cam.newest);
    if (k - cam.newest - 1 > cam.gap)
      cam.gap = k - cam.newest - 1;
    if (cam.newest <= cam.touched)
      cam.first = k;
    cam.newest = k;
    /* Without an EOF the next one's start ends it, and shows the end of a full
     * compressed payload. */
    cam.quiet = live_style(k)->eof && !(joins && live_style(k)->full) ? 0 : cam.last;
  }
  publications = spec_publications = 0;
}

static void live_request(int iso) {
  uint8_t b[16];
  size_t n;
  if (iso) {
    live_mark();
    n = live_payload(cam.k, cam.j, b);
    live_next();
  } else {
    int next = cam.k > cam.touched ? cam.k : cam.touched + 1;
    n = live_take(b, sizeof(b));
    if (!cam.found && cam.k > next)
      cam.unread += cam.k - next;
    cam.found |= n < sizeof(b);
  }
  live_deliver(iso, LIBUSB_TRANSFER_COMPLETED, b, n, n);
  live_seen();
}

/* A poll must hand over the newest picture, once. */
static uvc_error_t live_poll(void) {
  uvc_frame_t *f;
  uvc_error_t result = uvc_stream_get_frame(waiting, &f, -1);
  CHECK(!f == (cam.polled == cam.newest));
  if (f && waiting->hold_seq > f->sequence) { /* The request ended two. */
    CHECK(joins && live_picture(f->data, f->data_bytes) > cam.polled);
    result = uvc_stream_get_frame(waiting, &f, -1);
    CHECK(f);
  }
  if (f) /* A short raw picture is padded. */
    CHECK(live_picture(f->data, joins ? f->data_bytes : waiting->hold_bytes) == cam.newest);
  if (shadow)
    CHECK(result == (!f && spec.lost ? UVC_ERROR_IO : UVC_SUCCESS));
  cam.polled = cam.newest;
  return result;
}

static uvc_stream_handle_t *live_start(int iso) {
  uvc_stream_handle_t *s = start_stream(iso);
  waiting = s;
  publications = 0;
  cam.quiet = 0;
  if (shadow)
    spec_begin();
  return s;
}

/* Losses: a request or packet that ends with the given status after n bytes,
 * a payload the camera damaged, or a stop and start. */
enum { ERR_BIT = 101, SHORT_FIELDS, UNREPORTED, EARLY_END };
enum after { GOES_ON, DROPS_REST, BEGINS_AGAIN, AFTERS };

static void live_loss(int iso, int kind, size_t n, enum after after, int paused) {
  uint8_t b[16];
  if (kind == ERR_BIT || kind == SHORT_FIELDS) {
    live_mark();
    size_t size = live_payload(cam.k, cam.j, b);
    if (kind == ERR_BIT)
      b[1] |= UVC_STREAM_ERR;
    else
      b[0] = 10; /* no SOF counter */
    if (shadow)
      shadow_payload(cam.k, cam.j)->meaning =
          (struct spec_unit){SPEC_NAMED, cam.k, b[1], kind == ERR_BIT ? size - 12 : 1, 0};
    live_next();
    live_deliver(iso, LIBUSB_TRANSFER_COMPLETED, b, size, size);
    return;
  }
  live_mark();
  if (iso) {
    struct libusb_transfer *t = pending[0];
    live_payload(cam.k, cam.j, b);
    if (kind != RESTART)
      live_next();
    for (int i = 0; i < paused; ++i)
      live_next();
    if (kind == UNREPORTED || kind == EARLY_END) {
      for (int i = 0; kind == EARLY_END && i < t->num_iso_packets; ++i)
        report_packet(t, i, (struct iso_packet){.status = LIBUSB_TRANSFER_COMPLETED});
      t->status = kind == EARLY_END ? LIBUSB_TRANSFER_TIMED_OUT : LIBUSB_TRANSFER_COMPLETED;
      completing = 1;
      t->callback(t);
      CHECK(!completing);
      if (shadow)
        spec_apply((struct spec_unit){.kind = SPEC_UNNAMED}, 0);
    } else if (kind != RESTART) {
      live_deliver(1, kind, b, n, n);
    }
  } else {
    live_take(b, n);
    if (kind != RESTART)
      live_deliver(0, kind, b, n, kind == LIBUSB_TRANSFER_OVERFLOW ? 0 : n);
  }
  if (kind == RESTART) {
    live_seen();
    restart_stream(waiting, b, iso ? 0 : n);
    if (shadow)
      spec_restart_rule(iso, b, n, cam.from_k * cam.c->payloads + cam.from_j, cam.from_o);
    publications = cam.quiet = 0;
    cam.polled = cam.newest; /* a picture not polled before the stop is gone */
  }
  if (after == DROPS_REST && cam.o)
    live_next();
  while (after == BEGINS_AGAIN && (cam.o || cam.j))
    live_next();
}

static unsigned live_combos, live_reopens;
static void live_combo(int iso, int at, int kind, size_t n, enum after after, int paused) {
  unsigned reopens = live_reopens;
  ++live_combos;
  snprintf(during, sizeof(during), "%s, %s, payload %d, loss %d after %zu bytes, then %d, pause %d",
           iso ? "ISO" : "bulk", live_style(1)->name, at, kind, n, after, paused);
  for (int i = 0; i < cam.mixed; ++i)
    snprintf(during + strlen(during), sizeof(during) - strlen(during), "%c", "FfTsSt"[cam.mix[i]]);
  tick = 0;
  cam.k = cam.j = 0;
  cam.o = 0;
  cam.newest = cam.polled = -1;
  cam.touched = 99; /* none yet */
  if (shadow)
    shadow_camera();
  uvc_stream_handle_t *s = live_start(iso);
  while (cam.k < 1 || cam.j < at)
    live_request(iso);
  live_loss(iso, kind, n, after, paused);
  live_seen();
  int touched = cam.k - !(cam.j || cam.o); /* last picture begun before the loss ended */
  touched = cam.touched = touched < 1 ? 1 : touched;
  cam.gap = cam.found = cam.unread = 0;
  while (cam.newest <= touched) {
    uvc_error_t result = live_poll();
    if (result != UVC_SUCCESS) {
      CHECK(result == UVC_ERROR_IO && !iso && cam.quiet >= LIVE_LOST);
      CHECK(cam.quiet - cam.last < LIVE_LOST);
      waiting = NULL;
      close_stream(s);
      s = live_start(0);
      while (cam.o || cam.j)
        live_next();
      int first = cam.k;
      cam.gap = 0;
      cam.newest = cam.polled = first - 1;
      while (cam.newest < first)
        live_request(0);
      CHECK(!cam.gap);
      ++live_reopens;
      break;
    }
    /* Silent for good, or past the request that must report the loss. */
    CHECK(cam.k <= touched + cam.unread + 5 && cam.quiet < LIVE_LOST);
    live_request(iso);
  }
  CHECK(cam.first <= touched + cam.unread + 3 || live_reopens != reopens);
  waiting = NULL;
  close_stream(s);
  during[0] = 0;
}

static void live_sweep(int iso) {
  static const int bulk_kinds[] = {
    LIBUSB_TRANSFER_TIMED_OUT, LIBUSB_TRANSFER_STALL, LIBUSB_TRANSFER_OVERFLOW,
    LIBUSB_TRANSFER_ERROR, RESTART
  }, iso_kinds[] = {
    LIBUSB_TRANSFER_ERROR, LIBUSB_TRANSFER_TIMED_OUT, LIBUSB_TRANSFER_CANCELLED,
    LIBUSB_TRANSFER_STALL, UNREPORTED, EARLY_END, RESTART
  };
  ctrl.dwMaxVideoFrameSize = iso ? 32 : 12;
  mute_library = 1;
  live_combos = live_reopens = 0;
  for (size_t c = 0; c < sizeof(cameras) / sizeof(cameras[0]); ++c) {
    cam.c = &cameras[c];
    for (int at = 0; at < cam.c->payloads; ++at) {
      uint8_t b[16];
      size_t size = live_payload(1, at, b);
      live_combo(iso, at, ERR_BIT, 0, GOES_ON, 0);
      live_combo(iso, at, SHORT_FIELDS, 0, GOES_ON, 0);
      for (size_t i = 0; iso && i < sizeof(iso_kinds) / sizeof(iso_kinds[0]); ++i)
        for (int paused = 0; paused <= (iso_kinds[i] == RESTART || iso_kinds[i] == EARLY_END ? 3 : 0); ++paused)
          for (size_t n = 0; n < (iso_kinds[i] == LIBUSB_TRANSFER_TIMED_OUT ? size : 1); ++n)
            live_combo(1, at, iso_kinds[i], n, GOES_ON, paused);
      for (size_t i = 0; !iso && i < sizeof(bulk_kinds) / sizeof(bulk_kinds[0]); ++i)
        for (size_t n = 0; n < size + (bulk_kinds[i] == LIBUSB_TRANSFER_TIMED_OUT); ++n)
          for (int after = 0; after < (bulk_kinds[i] == RESTART ? AFTERS : BEGINS_AGAIN); ++after)
            live_combo(0, at, bulk_kinds[i], n, after, 0);
    }
  }
  printf("live_%s%s: %u single losses, %u streams lost and reopened\n", iso ? "iso" : "bulk",
         shadow ? " in the model" : "", live_combos, live_reopens);
  CHECK(live_combos == (iso ? 407 : 2377));
  if (!joins)
    CHECK(live_reopens == (iso ? 0 : 835));
  else if (start_codes) /* It shows where a payload starts, so fewer streams stay lost. */
    CHECK(live_reopens < 835);
}

/* The most pictures one loss can cost. The pictures around it end in every
 * mix of styles: one before, the one it touches, for bulk a run that fills
 * its requests and one that ends it, then two more. */
static int cost_worst, cost_by_unread[UNREAD + 1];
static void cost_streams(int iso) {
  static const int bulk_kinds[] = {LIBUSB_TRANSFER_TIMED_OUT, LIBUSB_TRANSFER_OVERFLOW, RESTART};
  static const int iso_kinds[] = {
    LIBUSB_TRANSFER_ERROR, LIBUSB_TRANSFER_TIMED_OUT, UNREPORTED, EARLY_END, RESTART
  };
  static const size_t sizes[] = {0, 1, 2, 12, 13, 15};
  for (int at = 0; at < live_style(1)->payloads; ++at) {
    uint8_t b[16];
    size_t size = live_payload(1, at, b);
    for (int i = 0; i < (iso ? 5 : 3); ++i) {
      int kind = iso ? iso_kinds[i] : bulk_kinds[i];
      for (int z = 0; z < 6 && sizes[z] < size; ++z) {
        if (iso && sizes[z] && kind != LIBUSB_TRANSFER_TIMED_OUT)
          break;
        for (int after = GOES_ON; after <= (iso ? GOES_ON : DROPS_REST); ++after) {
          unsigned reopened = live_reopens;
          live_combo(iso, at, kind, sizes[z], after, 0);
          if (live_reopens != reopened)
            continue; /* reported lost */
          CHECK(iso ? cam.gap <= 3 : cam.unread <= UNREAD && cam.gap <= cam.unread + 4);
          if (cam.gap > cost_worst)
            cost_worst = cam.gap;
          if (!iso && cam.gap > cost_by_unread[cam.unread])
            cost_by_unread[cam.unread] = cam.gap;
        }
      }
    }
  }
}

static void cost_sweep(int iso) {
  static const uint8_t tails[] = {FULL, SHORT, SHORT_NO_EOF};
  mute_library = 1;
  cam.c = &styles[SHORT];
  for (int before = SHORT; before <= SHORT_NO_EOF; ++before)
    for (int touched = 0; touched < STYLES; ++touched)
      for (int run = 0; run <= (iso ? 0 : 8); ++run)
        for (int filled = FULL; filled <= (run ? FULL_NO_EOF : FULL); ++filled)
          for (int end = iso ? FULL : SHORT; end < STYLES; ++end)
            for (int tail = 0; tail < 9; ++tail) {
              cam.mixed = 0;
              cam.mix[cam.mixed++] = before;
              cam.mix[cam.mixed++] = touched;
              for (int i = 0; i < run; ++i)
                cam.mix[cam.mixed++] = filled;
              cam.mix[cam.mixed++] = end;
              cam.mix[cam.mixed++] = tails[tail / 3];
              cam.mix[cam.mixed++] = tails[tail % 3];
              cost_streams(iso);
            }
  cam.mixed = 0;
  printf("cost_%s: %u losses, %u lost and reopened, at most %d pictures", iso ? "iso" : "bulk",
         live_combos, live_reopens, cost_worst);
  for (int n = 0; !iso && n <= UNREAD; ++n)
    printf("%s%d", n ? "," : "; with 0-12 pictures unread: ", cost_by_unread[n]);
  printf("\n");
  /* A start code can end a loss before a short request does, never later. */
  for (int n = 1; !iso && n <= UNREAD; ++n)
    CHECK(joins ? cost_by_unread[n] <= n + 4 : cost_by_unread[n] == n + 4);
  CHECK(joins ? cost_worst <= 16 : cost_worst == (iso ? 3 : 16));
}

enum { TARGET = 0x81, OTHER = 0x82, NONE = -1 };

static void unknown_maximum(void) {
  uvc_frame_desc_t *desc = dev.info->stream_ifs->format_descs->frame_descs;
  uint32_t intervals[] = {333333, 0};
  desc->intervals = intervals;
  probing = 3;
  dev.claimed = 1;
  uvc_stream_ctrl_t request = {0};
  CHECK(uvc_get_stream_ctrl_format_size(&dev, &request, UVC_FRAME_FORMAT_H264,
                                       2, 2, 30) == UVC_SUCCESS);
  CHECK(request.dwMaxPayloadTransferSize == 16);
  desc->intervals = NULL;
  dev.claimed = probing = 0;
}

static void payload_fallback(void) {
  uvc_frame_desc_t *desc = dev.info->stream_ifs->format_descs->frame_descs;
  desc->dwMaxBitRate = 80000000;
  probing = 2;
  uvc_stream_ctrl_t request = ctrl;
  request.dwMaxPayloadTransferSize = 16;
  CHECK(uvc_probe_stream_ctrl(&dev, &request) == UVC_SUCCESS);
  CHECK(request.dwFrameInterval == 0x80000000u && request.dwMaxVideoFrameSize == 0xff000000u);
  CHECK(request.dwMaxPayloadTransferSize == 16);
  request.dwMaxPayloadTransferSize = 0;
  CHECK(uvc_probe_stream_ctrl(&dev, &request) == UVC_SUCCESS);
  CHECK(!request.dwMaxPayloadTransferSize);
  probing = 0;
}

static void high_timestamps(void) {
  uvc_stream_handle_t *s = start_stream(0);
  uint8_t data[] = {12, UVC_STREAM_PTS | UVC_STREAM_SCR | UVC_STREAM_EOF,
                    1, 2, 3, 0x80, 4, 5, 6, 0xff, 0, 0, 11};
  send_bytes(data, sizeof(data));
  CHECK(s->hold_seq == 1 && s->hold_pts == 0x80030201u && s->hold_last_scr == 0xff060504u);
  close_stream(s);
}

static void bulk_endpoints(void) {
  struct libusb_endpoint_descriptor eps[] = {
    {.bEndpointAddress = 1, .bmAttributes = LIBUSB_TRANSFER_TYPE_BULK},
    {.bEndpointAddress = TARGET, .bmAttributes = LIBUSB_TRANSFER_TYPE_BULK}
  };
  struct libusb_interface_descriptor bulk = {.endpoint = eps};
  interface.altsetting = &bulk;
  interface.num_altsetting = 1;
  ctrl.dwMaxPayloadTransferSize = 16;
  uvc_stream_handle_t *s = open_stream();
  submit_attempts = 0;
  for (int count = 0; count <= 1; ++count) {
    bulk.bNumEndpoints = count;
    CHECK(uvc_stream_start(s, NULL, NULL, 0) == UVC_ERROR_INVALID_MODE);
    CHECK(!submit_attempts && !transfers && !s->running);
  }
  bulk.bNumEndpoints = 2;
  eps[1].bmAttributes = LIBUSB_TRANSFER_TYPE_INTERRUPT;
  CHECK(uvc_stream_start(s, NULL, NULL, 0) == UVC_ERROR_INVALID_MODE && !submit_attempts);
  eps[1].bmAttributes = LIBUSB_TRANSFER_TYPE_BULK;
  CHECK(uvc_stream_start(s, NULL, NULL, 0) == UVC_SUCCESS && submit_attempts == 2);
  CHECK(pending[0]->endpoint == TARGET && pending[1]->endpoint == TARGET);
  close_stream(s);
}

/* These formats halve the picture's width and height for their chroma, so an odd
 * size has no layout. A start that accepted one never delivered a picture. */
static void odd_size_start(void) {
  static const struct { char id[5]; int halved; } formats[] = {
    {"NV12", 1}, {"I420", 1}, {"NV21", 1}, {"P010", 1}, {"YUY2", 0}, {"H264", 0}
  };
  static const uint16_t sizes[][2] = {{33, 17}, {33, 18}, {34, 17}, {34, 18}};
  uvc_format_desc_t *format = dev.info->stream_ifs->format_descs;

  for (size_t i = 0; i < 2 * sizeof(formats) / sizeof(formats[0]); ++i)
    for (size_t j = 0; j < sizeof(sizes) / sizeof(sizes[0]); ++j) {
      int refused = formats[i / 2].halved && j < 3;
      memcpy(format->guidFormat, formats[i / 2].id, 4);
      format->frame_descs->wWidth = sizes[j][0];
      format->frame_descs->wHeight = sizes[j][1];
      interface.num_altsetting = 1 + i % 2;
      uvc_stream_handle_t *s = open_stream();
      alt = -1;
      uvc_error_t result = uvc_stream_start(s, NULL, NULL, 0);
      printf("%s %dx%d %s: result=%d\n", formats[i / 2].id, sizes[j][0], sizes[j][1],
             i % 2 ? "ISO" : "bulk", result);
      CHECK(result == (refused ? UVC_ERROR_INVALID_MODE : UVC_SUCCESS));
      /* Refused before it selects an altsetting or allocates anything. */
      CHECK(submits == (refused ? 0 : 2) && transfers == submits);
      CHECK(s->running == !refused && alt == (refused || !(i % 2) ? -1 : 1));
      alt = 0;
      close_stream(s);
    }
}

/* libusb before 1.0.30 can report endpoints without an array for them, if the
 * descriptors are cut short. Such an altsetting has no endpoint to stream from: it
 * is passed over, and without another the start is refused before it selects an
 * altsetting or allocates anything. */
static void null_endpoint(int iso) {
  struct libusb_endpoint_descriptor ep = {.bEndpointAddress = TARGET, .wMaxPacketSize = 16};
  struct libusb_interface_descriptor alts[3] = {
    {.bNumEndpoints = 1}, {.bAlternateSetting = 1, .bNumEndpoints = 1},
    {.bAlternateSetting = 2, .bNumEndpoints = 1, .endpoint = &ep}
  };
  interface.altsetting = alts;
  interface.num_altsetting = iso ? 2 : 1;
  uvc_stream_handle_t *s = open_stream();
  alt = -1;
  fail_transfer = fail_alloc = fail_submit = 1;
  CHECK(uvc_stream_start(s, NULL, NULL, 0) == UVC_ERROR_INVALID_MODE && alt == -1);
  CHECK(fail_transfer && fail_alloc && fail_submit && !transfers && !s->running);
  alt = fail_transfer = fail_alloc = fail_submit = 0;
  if (iso) {
    interface.num_altsetting = 3;
    CHECK(uvc_stream_start(s, NULL, NULL, 0) == UVC_SUCCESS && submits == 2 && alt == 2);
  }
  close_stream(s);
}

/* The other interface comes first and reuses the stream's format and frame
 * indices for other sizes. The camera reports no size limit, so the limit, the
 * picture and the endpoint all come from descriptors. They must be the
 * stream's own, before and after it is reconfigured. */
static void stream_interface(void) {
  static const uint8_t yuy2[16] =
      {'Y','U','Y','2',0,0,0x10,0,0x80,0,0,0xaa,0,0x38,0x9b,0x71};
  static const uint16_t sizes[4][2] = {{2, 2}, {10, 2}, {4, 6}, {6, 4}};
  uint32_t intervals[] = {333333, 0};
  uvc_streaming_interface_t *own = dev.info->stream_ifs;
  uvc_streaming_interface_t other = {.parent = dev.info, .bInterfaceNumber = 1,
    .bEndpointAddress = OTHER};
  uvc_format_desc_t *format = own->format_descs;
  memcpy(format->guidFormat, yuy2, sizeof(yuy2));
  format->frame_descs = NULL;
  uvc_format_desc_t other_format = *format;
  other_format.parent = &other;
  other.format_descs = &other_format;
  uvc_frame_desc_t frames[4];
  for (int i = 0; i < 4; ++i) {
    uvc_format_desc_t *parent = i < 2 ? format : &other_format;
    frames[i] = (uvc_frame_desc_t){.parent = parent, .bFrameIndex = i % 2 + 1,
      .wWidth = sizes[i][0], .wHeight = sizes[i][1], .intervals = intervals,
      .dwMaxVideoFrameBufferSize = 2 * sizes[i][0] * sizes[i][1]};
    DL_APPEND(parent->frame_descs, &frames[i]);
  }
  dev.info->stream_ifs = NULL;
  DL_APPEND(dev.info->stream_ifs, &other);
  DL_APPEND(dev.info->stream_ifs, own);
  interface.num_altsetting = 2;
  dev.claimed = probing = 1;

  uvc_stream_handle_t *s = NULL;
  for (int i = 0; i < 2; ++i) {
    uvc_frame_desc_t *d = &frames[i];
    CHECK(uvc_get_stream_ctrl_format_size(&dev, &ctrl, UVC_FRAME_FORMAT_YUYV,
                                          d->wWidth, d->wHeight, 30) == UVC_SUCCESS);
    CHECK(!ctrl.bInterfaceNumber && ctrl.bFrameIndex == i + 1);
    printf("%dx%d: frame limit=%u\n", d->wWidth, d->wHeight, ctrl.dwMaxVideoFrameSize);
    CHECK(ctrl.dwMaxVideoFrameSize == d->dwMaxVideoFrameBufferSize);
    if (!s) {
      s = open_stream();
    } else {
      drain_transfers();
      CHECK(uvc_stream_stop(s) == UVC_SUCCESS && uvc_stream_ctrl(s, &ctrl) == UVC_SUCCESS);
    }
    CHECK(uvc_stream_start(s, NULL, NULL, 0) == UVC_SUCCESS && submits == 2 && alt == 1);
    for (int j = 0; j < submits; ++j) {
      CHECK(pending[j]->endpoint == TARGET && pending[j]->iso_packet_desc[0].length == 16);
      CHECK(pending[j]->num_iso_packets == packets(i ? 3 : 1)); /* 40 or 8 bytes */
      CHECK(pending[j]->length == 16 * packets(i ? 3 : 1));
    }
    uvc_frame_t *f = poll_frame(s, d->dwMaxVideoFrameBufferSize, 1);
    CHECK(f->width == d->wWidth && f->height == d->wHeight && f->step == 2u * d->wWidth);
    CHECK(f->data_bytes == d->dwMaxVideoFrameBufferSize);
  }
  close_stream(s);
}

/* Only the endpoint the stream names may size its packets, wherever it stands
 * among the others, and a budget that cannot carry the payload starts nothing. */
static const struct budget_row {
  const char *name;
  uint32_t payload; /* negotiated */
  /* Altsettings 1 and 2 in descriptor order; bytes is the interval budget of
   * the SuperSpeed companion. A row without endpoints is a bulk interface. */
  struct { uint8_t address; uint16_t packet; int bytes; } eps[2][2];
  int alt; /* to select; 0 refuses the start */
  unsigned length; /* of each packet */
} budgets[] = {
  {"opposite_direction", 16, {{{0x01, 64, 64}, {TARGET, 16, 16}}}, 1, 16},
  {"reserved_bits", 16, {{{0x91, 64, 64}}}, 0, 0},
  {"other_larger", 16, {{{OTHER, 64, 64}, {TARGET, 16, 16}}}, 1, 16},
  {"other_smaller", 16, {{{OTHER, 8, 8}, {TARGET, 16, 16}}}, 1, 16},
  {"other_hides_next", 16, {{{OTHER, 64, 64}, {TARGET, 8, 8}},
                            {{OTHER, 64, 64}, {TARGET, 16, 16}}}, 2, 16},
  {"target_first", 16, {{{TARGET, 16, 16}, {OTHER, 64, 64}}}, 1, 16},
  {"no_companion", 16, {{{OTHER, 64, 64}, {TARGET, 16, NONE}}}, 1, 16},
  {"no_companion_first", 16, {{{TARGET, 16, NONE}, {OTHER, 64, 64}}}, 1, 16},
  {"no_target", 16, {{{OTHER, 64, 64}}, {{OTHER, 16, NONE}}}, 0, 0},
  {"zero_companion", 16, {{{OTHER, 64, 64}, {TARGET, 16, 0}}}, 0, 0},
  {"zero_packet", 16, {{{OTHER, 64, NONE}, {TARGET, 0, NONE}}}, 0, 0},
  {"zero_then_next", 16, {{{TARGET, 16, 0}}, {{TARGET, 16, 16}}}, 2, 16},
  {"zero_payload", 0, {{{TARGET, 16, 16}}}, 0, 0},
  {"huge_payload", 0x80000000u, {{{0}}}, 0, 0},
  {"smaller_payload", 9, {{{TARGET, 8, NONE}}, {{TARGET, 16, NONE}}}, 2, 16},
  {"high_bandwidth", 3000, {{{TARGET, 2 << 11 | 1024, NONE}}}, 1, 3072},
};

static void budget_row(const struct budget_row *r) {
  uint8_t companions[2][2][6];
  struct libusb_endpoint_descriptor eps[2][2] = {0};
  struct libusb_interface_descriptor alts[3] = {0};
  for (int a = 0; a < 2; ++a) {
    alts[a + 1].bAlternateSetting = a + 1;
    alts[a + 1].endpoint = eps[a];
    for (int e = 0; e < 2 && r->eps[a][e].address; ++e) {
      int bytes = r->eps[a][e].bytes;
      uint8_t companion[] = {6, LIBUSB_DT_SS_ENDPOINT_COMPANION, 0, 0, bytes, bytes >> 8};
      memcpy(companions[a][e], companion, sizeof(companion));
      eps[a][e].bEndpointAddress = r->eps[a][e].address;
      eps[a][e].wMaxPacketSize = r->eps[a][e].packet;
      eps[a][e].extra = companions[a][e];
      eps[a][e].extra_length = bytes == NONE ? 0 : sizeof(companion);
      ++alts[a + 1].bNumEndpoints;
    }
  }
  interface.altsetting = alts;
  interface.num_altsetting = alts[1].bNumEndpoints ? 3 : 1;
  ctrl.dwMaxPayloadTransferSize = r->payload;
  uvc_stream_handle_t *s = open_stream();
  if (r->alt) {
    uvc_error_t result = uvc_stream_start(s, NULL, NULL, 0);
    printf("%s: result=%d alt=%d packet=%u\n", r->name, result, alt,
           submits ? pending[0]->iso_packet_desc[0].length : 0);
    CHECK(result == UVC_SUCCESS && submits == 2 && alt == r->alt);
    for (int i = 0; i < submits; ++i) {
      struct libusb_transfer *t = pending[i];
      CHECK(t->endpoint == TARGET && t->num_iso_packets == packets(r->length == 16 ? 2 : 1));
      CHECK((unsigned)t->length == t->num_iso_packets * r->length);
      for (int p = 0; p < t->num_iso_packets; ++p)
        CHECK(t->iso_packet_desc[p].length == r->length);
    }
  } else {
    /* Refused before it selects an altsetting or allocates anything. */
    alt = -1;
    fail_transfer = fail_alloc = fail_submit = 1;
    uvc_error_t result = uvc_stream_start(s, NULL, NULL, 0);
    printf("%s: result=%d touched=%d\n", r->name, result, alt != -1 || !fail_transfer);
    CHECK(result == UVC_ERROR_INVALID_MODE && alt == -1);
    CHECK(fail_transfer && fail_alloc && fail_submit && !transfers && !s->running);
    alt = fail_transfer = fail_alloc = fail_submit = 0;
  }
  close_stream(s);
}

static int budget_named(const char *name, int run) {
  int found = 0;
  for (size_t i = 0; i < sizeof(budgets) / sizeof(budgets[0]); ++i)
    if (!strcmp(name, "endpoint_budget") || !strcmp(name, budgets[i].name)) {
      found = 1;
      if (run)
        budget_row(&budgets[i]);
    }
  return found;
}

/* A stream finds its USB interface by number, which need not be its position in
 * the configuration. Packets are 16, 32 and 48 bytes by position, so reading
 * another interface shows. */
static const struct lookup_row {
  const char *name;
  int numbers[3]; /* in descriptor order; NONE is an interface without altsettings */
  int own;        /* the stream's */
  unsigned length; /* of its packets; 0 refuses the start */
} lookups[] = {
  {"number_is_position", {0, 1, 2}, 1, 32},
  {"number_after_gap", {0, 2, 3}, 2, 32},
  {"number_is_count", {1, 2, 3}, 3, 48},
  {"number_after_empty", {0, NONE, 2}, 2, 48},
  {"number_in_gap", {0, 2, 3}, 1, 0},
  {"number_past_end", {0, 1, 2}, 3, 0},
  {"number_below_first", {3, 4, 5}, 0, 0},
};

static void lookup_row(const struct lookup_row *r) {
  struct libusb_endpoint_descriptor eps[3] = {0};
  struct libusb_interface_descriptor alts[3][2] = {0};
  struct libusb_interface interfaces[3] = {0};
  struct libusb_config_descriptor config = {.bNumInterfaces = 3, .interface = interfaces};
  for (int i = 0; i < 3; ++i) {
    if (r->numbers[i] == NONE)
      continue;
    eps[i].bEndpointAddress = TARGET;
    eps[i].wMaxPacketSize = 16 * (i + 1);
    alts[i][0].bInterfaceNumber = alts[i][1].bInterfaceNumber = r->numbers[i];
    alts[i][1].bAlternateSetting = alts[i][1].bNumEndpoints = 1;
    alts[i][1].endpoint = &eps[i];
    interfaces[i].altsetting = alts[i];
    interfaces[i].num_altsetting = 2;
  }
  dev.info->config = &config;
  dev.info->stream_ifs->bInterfaceNumber = ctrl.bInterfaceNumber = r->own;
  uvc_stream_handle_t *s = NULL;
  CHECK(uvc_stream_open_ctrl(&dev, &s, &ctrl) == UVC_SUCCESS && s);
  alt = -1;
  if (!r->length)
    fail_transfer = fail_alloc = fail_submit = 1;
  uvc_error_t result = uvc_stream_start(s, NULL, NULL, 0);
  printf("%s: result=%d packet=%u\n", r->name, result,
         submits ? pending[0]->iso_packet_desc[0].length : 0);
  if (r->length) {
    CHECK(result == UVC_SUCCESS && submits == 2 && alt == 1);
    CHECK(pending[0]->iso_packet_desc[0].length == r->length);
  } else {
    /* Refused before it selects an altsetting or allocates anything. */
    CHECK(result == UVC_ERROR_INVALID_PARAM && alt == -1 && !s->running);
    CHECK(fail_transfer && fail_alloc && fail_submit && !transfers);
    fail_transfer = fail_alloc = fail_submit = 0;
  }
  close_stream(s);
}

static int lookup_rows(const char *name) {
  int rows = 0;
  for (size_t i = 0; i < sizeof(lookups) / sizeof(lookups[0]); ++i)
    if (!strcmp(name, "interface_lookup") || !strcmp(name, lookups[i].name)) {
      ++rows;
      lookup_row(&lookups[i]);
    }
  return rows;
}

/* A handle records its claims in 32 bits. An interface without a bit is refused
 * before its driver is touched, whichever bits are set. */
static const struct claim_row { const char *name; int first, last; } claim_numbers[] = {
  {"claim_0_to_30", 0, 30}, {"claim_31", 31, 31}, {"claim_32_to_255", 32, 255},
  {"claim_negative", -1, -1}
};

static void claim_number(int n) {
  ctrl.bInterfaceNumber = n;
  detaches = claims = releases = attaches = 0;
  alt = -1;
  if (n >= 0 && n <= 31) {
    for (int again = 0; again < 2; ++again) {
      CHECK(uvc_claim_if(&dev, n) == UVC_SUCCESS && dev.claimed == 1u << n);
      CHECK(detaches == 1 && claims == 1 && !releases && !attaches && alt == -1);
    }
    for (int again = 0; again < 2; ++again) {
      CHECK(uvc_release_if(&dev, n) == UVC_SUCCESS && !dev.claimed);
      CHECK(detaches == 1 && claims == 1 && releases == 1 && attaches == 1 && !alt);
    }
    return;
  }
  for (int all = 0; all < 2; ++all) {
    dev.claimed = all ? UINT32_MAX : 0;
    CHECK(uvc_claim_if(&dev, n) == UVC_ERROR_INVALID_PARAM);
    CHECK(uvc_release_if(&dev, n) == UVC_ERROR_INVALID_PARAM);
    CHECK(dev.claimed == (all ? UINT32_MAX : 0) && alt == -1);
    CHECK(!detaches && !claims && !releases && !attaches);
  }
  dev.claimed = 0;
}

/* Two interfaces held at once, in both orders: neither claim nor release may
 * take the other's bit for its own. */
static void claim_pair(int first, int second) {
  detaches = claims = releases = attaches = 0;
  ctrl.bInterfaceNumber = first;
  CHECK(uvc_claim_if(&dev, first) == UVC_SUCCESS && dev.claimed == 1u << first);
  ctrl.bInterfaceNumber = second;
  CHECK(uvc_release_if(&dev, second) == UVC_SUCCESS && !releases && !attaches);
  CHECK(uvc_claim_if(&dev, second) == UVC_SUCCESS && detaches == 2 && claims == 2);
  CHECK(dev.claimed == (1u << first | 1u << second));
  also_held = 1u << first;
  CHECK(uvc_release_if(&dev, second) == UVC_SUCCESS && dev.claimed == 1u << first);
  CHECK(releases == 1 && attaches == 1);
  also_held = 0;
  ctrl.bInterfaceNumber = first;
  CHECK(uvc_release_if(&dev, first) == UVC_SUCCESS && !dev.claimed);
  CHECK(releases == 2 && attaches == 2 && detaches == 2 && claims == 2);
}

static int claim_rows(const char *name) {
  int rows = 0;
  if (!strcmp(name, "claim_numbers") || !strcmp(name, "claim_pairs")) {
    ++rows;
    for (int first = 0; first < 32; ++first)
      for (int second = 0; second < 32; ++second)
        if (first != second)
          claim_pair(first, second);
  }
  for (size_t i = 0; i < sizeof(claim_numbers) / sizeof(claim_numbers[0]); ++i)
    if (!strcmp(name, "claim_numbers") || !strcmp(name, claim_numbers[i].name)) {
      ++rows;
      for (int n = claim_numbers[i].first; n <= claim_numbers[i].last; ++n)
        claim_number(n);
    }
  return rows;
}

/* Both requests are cancelled and complete while the stop waits for them. */
static void stop_as_cancelled(uvc_stream_handle_t *s) {
  cancellations = 0;
  stop_completes = 1;
  CHECK(uvc_stream_stop(s) == UVC_SUCCESS && cancellations == 2);
  stop_completes = 0;
}

/* Every stop of a bulk stream clears its endpoint's halt once, and an
 * isochronous one never does. The mock checks when. */
static void stop_request(int iso) {
  const int sent = !iso;
  int stops = 0;

  uvc_stream_handle_t *s = start_stream(iso);
  CHECK(!halts); /* A start leaves the endpoint alone. */
  stop_as_cancelled(s);
  CHECK(halts == sent * ++stops && !releases);
  CHECK(uvc_stream_stop(s) == UVC_ERROR_INVALID_PARAM && halts == sent * stops);
  CHECK(uvc_stream_start(s, NULL, NULL, 0) == UVC_SUCCESS && submits == 2);
  stop_as_cancelled(s);
  CHECK(halts == sent * ++stops);
  /* A close stops a running stream first. */
  CHECK(uvc_stream_start(s, NULL, NULL, 0) == UVC_SUCCESS && submits == 2);
  cancellations = 0;
  stop_completes = 1;
  uvc_stream_close(s);
  stop_completes = 0;
  CHECK(cancellations == 2 && halts == sent * ++stops && releases == 1);
  CHECK(!dev.streams && !dev.has_quarantined_stream && !dev.claimed);

  /* A camera left halted fails every request of the next start, which reports
   * the stream lost. That one needs it most. */
  s = start_stream(iso);
  drain_transfers();
  CHECK(s->lost && uvc_stream_stop(s) == UVC_SUCCESS && halts == sent * ++stops);
  close_stream(s);

  /* Never with requests in flight, not even once they drain later. */
  cancellations = timeouts = 0;
  s = start_stream(iso);
  CHECK(uvc_stream_stop(s) == UVC_ERROR_TIMEOUT);
  CHECK(timeouts == LIBUVC_STREAM_STOP_TIMEOUT_ATTEMPTS);
  close_stream(s);
  CHECK(halts == sent * stops);

  /* A camera that refuses it or is gone still stops and is released. */
  static const int failures[] = {LIBUSB_ERROR_OTHER, LIBUSB_ERROR_NOT_FOUND,
                                 LIBUSB_ERROR_NO_DEVICE};
  for (size_t i = 0; i < sizeof(failures) / sizeof(failures[0]); ++i) {
    int released = releases;
    halt_result = failures[i];
    s = start_stream(iso);
    stop_as_cancelled(s);
    CHECK(halts == sent * ++stops);
    close_stream(s);
    CHECK(releases == released + 1);
  }

  /* One that is plugged in but ignores it holds the stop up for a second at most,
   * and is released as well. If it ignores everything, the release doesn't reset the
   * interface, which would hold it up for 5 s. If it answers something, it does.
   * An isochronous stop sends no clear. Only the release asks. */
  for (int ignored = CLEAR; ignored <= EVERYTHING; ++ignored) {
    int released = releases;
    s = start_stream(iso);
    unanswered = ignored;
    waited = 0;
    stop_as_cancelled(s);
    printf("%s stop waited %u ms for a camera that ignores %s\n", iso ? "ISO" : "bulk",
           waited, ignored == CLEAR ? "the clear" : "everything");
    CHECK(iso ? !waited : waited && waited <= 1000);
    CHECK(halts == sent * stops);
    alt = -1;
    attaches = 0;
    uvc_stream_close(s);
    printf("%u ms once it was closed\n", waited);
    CHECK(waited <= 2000);
    CHECK(alt == (ignored == CLEAR ? 0 : -1));
    CHECK(releases == released + 1 && attaches == 1);
    CHECK(!dev.streams && !dev.has_quarantined_stream && !dev.claimed && !buffers);
    unanswered = NOTHING;
  }

  /* Stop alone permits restart. Only release checks the video controls. */
  waited = 0;
  asked = 0;
  s = start_stream(iso);
  stop_as_cancelled(s);
  CHECK(!waited && !asked);
  close_stream(s);
  CHECK(!waited && asked == 1);
}

/* Setup worked, but selecting the video setting fails all three times. */
static void failed_iso_start(void) {
  interface.num_altsetting = 2;
  for (int recovered = 0; recovered <= 1; ++recovered) {
    uvc_stream_handle_t *s = open_stream();
    int released = releases, attached = attaches;
    unanswered = EVERYTHING;
    waited = asked = 0;
    CHECK(uvc_stream_start(s, NULL, NULL, 0) == UVC_ERROR_OTHER);
    CHECK(waited == 15000 && !asked && !submits && !transfers);
    if (recovered)
      unanswered = NOTHING;
    alt = -1;
    uvc_stream_close(s);
    printf("failed ISO start: close asked %d times and waited %u ms\n", asked, waited - 15000);
    CHECK(asked == 1 && waited == (recovered ? 15000 : 15500));
    CHECK(alt == (recovered ? 0 : -1));
    CHECK(releases == released + 1 && attaches == attached + 1);
    CHECK(!dev.streams && !dev.claimed && !buffers);
    unanswered = NOTHING;
  }
}

/* Clearing the halt can end the stream on the camera's side, so the next start
 * of a bulk stream sends the same settings again, before any request. */
static void restart_commit(int iso) {
  const int sent = !iso;
  uint8_t chosen[sizeof(committed)];

  halt_result = 0;
  uvc_stream_handle_t *s = start_stream(iso);
  int expected = commits;
  memcpy(chosen, committed, sizeof(chosen));
  for (int i = 0; i < 2; ++i) {
    stop_as_cancelled(s);
    CHECK(commits == expected); /* Only the start sends it. */
    memset(committed, 0, sizeof(committed));
    CHECK(uvc_stream_start(s, NULL, NULL, 0) == UVC_SUCCESS && submits == 2);
    CHECK(commits == (expected += sent) && !submits_at_commit);
    CHECK(iso || !memcmp(committed, chosen, sizeof(chosen)));
  }

  /* Not twice if the program has just sent settings. */
  stop_as_cancelled(s);
  CHECK(uvc_stream_ctrl(s, &ctrl) == UVC_SUCCESS && commits == ++expected);
  CHECK(uvc_stream_start(s, NULL, NULL, 0) == UVC_SUCCESS && submits == 2);
  CHECK(commits == expected);

  /* A refusal fails the start with its cause, and the next one tries again. */
  stop_as_cancelled(s);
  static const int failures[] = {LIBUSB_ERROR_PIPE, LIBUSB_ERROR_NO_DEVICE};
  for (size_t i = 0; !iso && i < sizeof(failures) / sizeof(failures[0]); ++i) {
    commit_result = failures[i];
    CHECK(uvc_stream_start(s, NULL, NULL, 0) == (uvc_error_t)failures[i]);
    CHECK(commits == ++expected && !s->running && !submits && !transfers);
  }
  commit_result = 0;
  CHECK(uvc_stream_start(s, NULL, NULL, 0) == UVC_SUCCESS && submits == 2);
  CHECK(commits == (expected += sent));

  /* A camera that refused the clear may still be streaming, and one that streams
   * may refuse settings. It goes on as before. */
  halt_result = LIBUSB_ERROR_PIPE;
  stop_as_cancelled(s);
  CHECK(uvc_stream_start(s, NULL, NULL, 0) == UVC_SUCCESS && submits == 2);
  CHECK(commits == expected);
  close_stream(s);
  if (iso)
    return;

  /* One that answers nothing any more fails the start after 5 s, and the close that
   * follows doesn't wait another 5 s for its interface. */
  halt_result = 0;
  s = start_stream(iso);
  stop_as_cancelled(s);
  unanswered = EVERYTHING;
  waited = 0;
  alt = -1;
  CHECK(uvc_stream_start(s, NULL, NULL, 0) == UVC_ERROR_TIMEOUT && waited == 5000);
  CHECK(!s->running && !submits && !transfers);
  uvc_stream_close(s);
  printf("start and close waited %u ms for a camera that ignores everything\n", waited);
  CHECK(waited <= 6000 && alt == -1);
  CHECK(!dev.streams && !dev.claimed && !buffers);

  /* If it takes settings again after a stop that it ignored, it is released as usual. */
  unanswered = NOTHING;
  s = start_stream(iso);
  unanswered = EVERYTHING;
  stop_as_cancelled(s);
  unanswered = NOTHING;
  CHECK(uvc_stream_ctrl(s, &ctrl) == UVC_SUCCESS);
  asked = 0;
  close_stream(s);
  CHECK(!asked);
}

/* Loses streams on purpose, allocated through the same wraps as in every other
 * case, to prove that an AddressSanitizer build reports a leak. CTest runs it
 * only there and expects the report, see CMakeLists.txt. Not inlined, so that
 * main() keeps no pointer to them. */
static void __attribute__((noinline)) leak_control(void) {
  for (int i = 0; i < 4; ++i) {
    open_stream();
    dev.streams = NULL;
  }
}

int main(int argc, char **argv) {
  struct libusb_endpoint_descriptor ep = {.bEndpointAddress = 0x81, .wMaxPacketSize = 16};
  struct libusb_endpoint_descriptor bulk = {.bEndpointAddress = TARGET,
    .bmAttributes = LIBUSB_TRANSFER_TYPE_BULK};
  struct libusb_interface_descriptor alts[2] = {
    {.bNumEndpoints = 1, .endpoint = &bulk},
    {.bAlternateSetting = 1, .bNumEndpoints = 1, .endpoint = &ep}
  };
  struct libusb_config_descriptor config = {.bNumInterfaces = 1, .interface = &interface};
  uvc_device_info_t info = {.config = &config};
  uvc_streaming_interface_t stream_if = {.parent = &info, .bEndpointAddress = 0x81};
  uvc_format_desc_t format = {.parent = &stream_if, .bFormatIndex = 1,
    .guidFormat = {'H','2','6','4',0,0,0x10,0,0x80,0,0,0xaa,0,0x38,0x9b,0x71}};
  uvc_frame_desc_t frame = {.parent = &format, .bFrameIndex = 1, .wWidth = 2, .wHeight = 2};
  interface.altsetting = alts;
  interface.num_altsetting = 1;
  format.frame_descs = &frame;
  stream_if.format_descs = &format;
  info.stream_ifs = &stream_if;
  dev.info = &info;
  dev.transfer_buffer_count = 2;
  CHECK(argc == 3 && !strcmp(argv[1], "--case"));
  const char *name = argv[2];
  case_name = name;
  atexit(report_during);
  if (!strcmp(name, "bulk_endpoints"))
    bulk_endpoints();
  else if (!strcmp(name, "unknown_maximum"))
    unknown_maximum();
  else if (!strcmp(name, "payload_fallback"))
    payload_fallback();
  else if (!strcmp(name, "high_timestamps"))
    high_timestamps();
  else if (!strcmp(name, "rollover"))
    rollover();
  else if (!strcmp(name, "damaged_tail"))
    damaged_tail();
  else if (!strcmp(name, "boundaries")) {
    boundaries();
    damaged_tail();
    rollover();
    high_timestamps();
  } else if (!strcmp(name, "wire_bounds"))
    wire_bounds();
  else if (!strcmp(name, "oversize_bulk") || !strcmp(name, "oversize_iso"))
    oversize_bounds(!strcmp(name, "oversize_iso"));
  else if (!strcmp(name, "oversize_split"))
    oversize_split();
  else if (!strcmp(name, "oversize_markerless"))
    oversize_markerless();
  else if (!strcmp(name, "oversize_loss") || !strcmp(name, "oversize_loss_short"))
    oversize_loss(!strcmp(name, "oversize_loss_short"));
  else if (!strcmp(name, "oversize_notify") || !strcmp(name, "oversize_notify_short"))
    oversize_notify(!strcmp(name, "oversize_notify_short"));
  else if (!strcmp(name, "error_fid"))
    error_fid();
  else if (!strcmp(name, "error_eof"))
    error_eof();
  else if (!strcmp(name, "iso_damage")) {
    iso_damage(0);
    iso_damage(1);
  } else if (!strcmp(name, "iso_orders") || !strcmp(name, "bulk_orders")) {
    int iso = !strcmp(name, "iso_orders");
    loss_orders(iso, (enum event[EVENTS]){0}, 0, 0);
    CHECK(traces == 720);
    printf("orders=%u\n", traces);
    if (!iso)
      bulk_retries();
  } else if (!strcmp(name, "damage_stop")) {
    damage_stop(1);
    damage_stop(0);
  } else if (regression_rows(name, 0)) {
    CHECK(regression_rows(name, 1) == (strcmp(name, "retry_regressions") ? 1 : 14));
  } else if (script_rows(name, 0)) {
    script_rows(name, 1);
  } else if (!strcmp(name, "bulk_rest") || !strcmp(name, "R1") || !strcmp(name, "R2") ||
             !strcmp(name, "R3")) {
    for (size_t i = 0; i < sizeof(rests) / sizeof(rests[0]); ++i)
      if (!strcmp(name, "bulk_rest") || row_named(rests[i].name, name))
        rest_row(&rests[i]);
  } else if (lost_named(name, 0)) {
    lost_named(name, 1);
  } else if (budget_named(name, 0)) {
    budget_named(name, 1);
    if (!strcmp(name, "endpoint_budget")) {
      payload_fallback();
      unknown_maximum();
      bulk_endpoints();
    }
  } else if (lookup_rows(name) || claim_rows(name) || gone_named(name) ||
             start_causes(name) || whole_opens(name)) {
    ; /* ran */
  } else if (!strcmp(name, "resize_in_copy")) {
    late_control(IN_COPY, 0);
  } else if (!strcmp(name, "resize_before_wake")) {
    late_control(AFTER_CONTROL, 0);
  } else if (!strcmp(name, "resize_poll")) {
    late_control(IN_COPY, 0);
    late_control(AFTER_CONTROL, 0);
  } else if (!strcmp(name, "mode_poll")) {
    late_control(AFTER_CONTROL, 1);
    late_control(IN_COPY, 1);
    late_control(AT_LOCK, 1);
  } else if (!strcmp(name, "current_ctrl")) {
    current_ctrl();
  } else if (!strcmp(name, "companion_no_mem")) {
    companion_no_mem();
  } else if (!strcmp(name, "init_no_mem")) {
    init_no_mem();
  } else if (!strcmp(name, "null_endpoint_bulk") || !strcmp(name, "null_endpoint_iso")) {
    null_endpoint(!strcmp(name, "null_endpoint_iso"));
  } else if (!strcmp(name, "stop_request_bulk") || !strcmp(name, "stop_request_iso")) {
    stop_request(!strcmp(name, "stop_request_iso"));
    restart_commit(!strcmp(name, "stop_request_iso"));
    if (!strcmp(name, "stop_request_iso"))
      failed_iso_start();
  } else if (!strcmp(name, "stream_interface")) {
    stream_interface();
  } else if (!strcmp(name, "frame_source")) {
    frame_source();
  } else if (!strcmp(name, "empty_frame")) {
    empty_frame();
  } else if (!strcmp(name, "refused_growth")) {
    refused_growth();
  } else if (!strcmp(name, "duplicate_metadata")) {
    duplicate_metadata();
  } else if (!strcmp(name, "duplicate_refused")) {
    duplicate_refused();
  } else if (!strcmp(name, "odd_size_start")) {
    odd_size_start();
  } else if (!strcmp(name, "header_warning")) {
    header_warning();
  } else if (!strcmp(name, "leak_control")) {
    leak_control();
  } else if (!strcmp(name, "live_bulk") || !strcmp(name, "live_iso")) {
    raw_camera(!strcmp(name, "live_bulk"));
    live_sweep(!strcmp(name, "live_iso"));
  } else if (!strcmp(name, "live_compressed")) {
    joins = 1;
    for (start_codes = 0; start_codes < 2; ++start_codes)
      live_sweep(0);
  } else if (!strcmp(name, "live_model")) {
    shadow = spec_raw = 1;
    raw_camera(1);
    live_sweep(0);
    raw_camera(spec_raw = 0);
    live_sweep(1);
  } else if (!strcmp(name, "cost_bulk") || !strcmp(name, "cost_iso")) {
    raw_camera(!strcmp(name, "cost_bulk"));
    cost_sweep(!strcmp(name, "cost_iso"));
  } else if (!strcmp(name, "cost_compressed")) {
    joins = start_codes = 1;
    cost_sweep(0);
  } else if (!strcmp(name, "spec_bulk") || !strcmp(name, "spec_iso")) {
    spec_suite(!strcmp(name, "spec_iso"));
  } else if (!strcmp(name, "bulk_timeouts") || !strcmp(name, "iso_timeouts")) {
    retry_sweep(!strcmp(name, "iso_timeouts"));
  } else if (!strcmp(name, "delayed_callback"))
    damage_delivery(1, 1);
  else if (!strcmp(name, "damage_callback") || !strcmp(name, "damage_poll") || !strcmp(name, "damage_delayed"))
    damage_delivery(!strcmp(name, "damage_callback"), !strcmp(name, "damage_delayed"));
  else if (!strcmp(name, "restart") || !strcmp(name, "late_completion"))
    restart(!strcmp(name, "late_completion"));
  else if (!strcmp(name, "raw") || !strcmp(name, "compressed") || !strcmp(name, "metadata") ||
      !strcmp(name, "image") || !strcmp(name, "wait_image") ||
      !strcmp(name, "meta_failure") || !strcmp(name, "callback"))
    delivery(name);
  else
    startup(name);
  printf("PASS %s: buffers=%d transfers=%d callbacks=%d waits=%d threads=%d\n",
         name, buffers, transfers, callbacks, waits, threads);
  return EXIT_SUCCESS;
}
