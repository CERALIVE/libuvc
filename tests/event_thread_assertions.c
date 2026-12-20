/* The libusb event thread across closing and reopening a camera on one context.
 *
 * On a context libuvc owns, uvc_open() starts one thread that runs libusb's event
 * loop, and closing the last device sets ctx->kill_handler_thread and joins it.
 * Every transfer completes on that thread. If the flag is still set when the next
 * uvc_open() starts a new one, that thread returns at once: the camera opens,
 * negotiates and submits its transfers without an error, and no frame ever
 * arrives.
 *
 * So the real uvc_start_handler_thread() and uvc_close() are driven over a
 * synthetic handle. The wrapped event call waits for close to wake it up.
 */
#include "libuvc/libuvc.h"
#include "libuvc/libuvc_internal.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define ROUNDS 3

#define WAIT_SECONDS 5

#define CHECK(expression) do { \
  if (!(expression)) { \
    fprintf(stderr, "CHECK failed at %s:%d: %s\n", \
            __FILE__, __LINE__, #expression); \
    return EXIT_FAILURE; \
  } \
} while (0)

static pthread_mutex_t mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t changed = PTHREAD_COND_INITIALIZER;
static int entered;
static int closed;

static uvc_context_t ctx;
static uvc_device_t dev;

/* Caller holds mutex. A signal before the waiter arrives still counts. */
static void wait_for(const int *ready, const char *what) {
  struct timespec deadline;
  if (clock_gettime(CLOCK_REALTIME, &deadline) != 0) {
    perror("clock_gettime");
    exit(EXIT_FAILURE);
  }
  deadline.tv_sec += WAIT_SECONDS;
  while (!*ready) {
    int err = pthread_cond_timedwait(&changed, &mutex, &deadline);
    if (err && !*ready) {
      fprintf(stderr, "%s: %s\n", what, strerror(err));
      exit(EXIT_FAILURE);
    }
  }
}

/* Stands in for libusb waiting for events and finding none. */
int __wrap_libusb_handle_events_completed(libusb_context *usb_ctx,
                                          int *completed) {
  (void) usb_ctx;
  (void) completed;
  pthread_mutex_lock(&mutex);
  entered = 1;
  pthread_cond_signal(&changed);
  wait_for(&closed, "waiting for libusb_close");
  pthread_mutex_unlock(&mutex);
  return LIBUSB_SUCCESS;
}

void __wrap_libusb_close(libusb_device_handle *devh) {
  (void) devh;
  /* uvc_close wrote the stop flag. Only now may the loop read it again. */
  pthread_mutex_lock(&mutex);
  closed = 1;
  pthread_cond_signal(&changed);
  pthread_mutex_unlock(&mutex);
}

void __wrap_libusb_unref_device(libusb_device *device) {
  (void) device;
}

/* What uvc_open_internal() does once it has claimed the control interface. The
 * handle has no status endpoint and holds no interface, so uvc_close() goes
 * straight to the event thread. */
static uvc_device_handle_t *open_handle(void) {
  uvc_device_handle_t *devh = calloc(1, sizeof(*devh));
  uvc_device_info_t *info = calloc(1, sizeof(*info));

  if (devh == NULL || info == NULL ||
      pthread_mutex_init(&devh->status_mutex, NULL) != 0) {
    free(devh);
    free(info);
    return NULL;
  }

  devh->dev = &dev;
  devh->info = info;
  dev.ref++;

  if (ctx.own_usb_ctx && ctx.open_devices == NULL && !ctx.has_quarantined_device)
    uvc_start_handler_thread(&ctx);
  DL_APPEND(ctx.open_devices, devh);
  return devh;
}

static int check_reopen_services_events(void) {
  int round;

  memset(&ctx, 0, sizeof(ctx));
  memset(&dev, 0, sizeof(dev));
  ctx.own_usb_ctx = 1;
  dev.ctx = &ctx;
  /* An extra ref so uvc_unref_device() never free()s this static. */
  dev.ref = 1;

  for (round = 1; round <= ROUNDS; round++) {
    uvc_device_handle_t *devh;
    char failure[64];

    /* The previous close joined its worker before we reuse these flags. */
    entered = closed = 0;
    devh = open_handle();
    CHECK(devh != NULL);
    snprintf(failure, sizeof(failure), "no event thread after open %d of %d",
             round, ROUNDS);
    pthread_mutex_lock(&mutex);
    wait_for(&entered, failure);
    pthread_mutex_unlock(&mutex);
    uvc_close(devh);

    CHECK(ctx.open_devices == NULL);
    CHECK(ctx.has_quarantined_device == 0);
  }
  return EXIT_SUCCESS;
}

int main(int argc, char **argv) {
  CHECK(argc == 3 && strcmp(argv[1], "--case") == 0);
  if (strcmp(argv[2], "reopen_services_events") == 0)
    return check_reopen_services_events();
  fprintf(stderr, "unknown case: %s\n", argv[2]);
  return EXIT_FAILURE;
}
