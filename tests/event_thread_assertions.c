/* The libusb event thread across closing and reopening a camera on one context.
 *
 * On a context libuvc owns, uvc_open() starts one thread that runs libusb's event
 * loop, and closing the last device stops it: that sets ctx->kill_handler_thread,
 * interrupts the thread and joins it. An open that fails after starting the
 * thread stops it too.
 * Every transfer completes on that thread. If the flag is still set when the next
 * uvc_open() starts a new one, that thread returns at once: the camera opens,
 * negotiates and submits its transfers without an error, and no frame ever
 * arrives.
 *
 * So the real uvc_start_handler_thread() and uvc_close() are driven over a
 * synthetic handle. The wrapped event call waits for the interrupt. libusb keeps
 * an interrupt until a thread handles events, so one that comes first still counts.
 *
 * The other cases run the real uvc_open() on a fake camera and stop the thread
 * at once, without waiting until it handles events. The ThreadSanitizer job then
 * sees whether the stop flag is shared safely.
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
static int interrupted;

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

/* Stands in for libusb waiting for events and finding none. Another thread that
 * handles events could take the interrupt, so the wait must have a limit. */
int __wrap_libusb_handle_events_timeout_completed(libusb_context *usb_ctx,
                                                  struct timeval *limit,
                                                  int *completed) {
  (void) usb_ctx;
  if (limit == NULL || limit->tv_sec > 1 || completed != NULL) {
    fprintf(stderr, "the event thread waits without a limit\n");
    exit(EXIT_FAILURE);
  }
  pthread_mutex_lock(&mutex);
  entered = 1;
  pthread_cond_signal(&changed);
  wait_for(&interrupted, "waiting for the interrupt");
  pthread_mutex_unlock(&mutex);
  return LIBUSB_SUCCESS;
}

void __wrap_libusb_interrupt_event_handler(libusb_context *usb_ctx) {
  (void) usb_ctx;
  /* The stop flag is written. Only now may the loop read it again. */
  pthread_mutex_lock(&mutex);
  interrupted = 1;
  pthread_cond_signal(&changed);
  pthread_mutex_unlock(&mutex);
}

void __wrap_libusb_close(libusb_device_handle *devh) {
  (void) devh;
}

/* The fake camera: one control interface, whose status request is refused. */
static struct libusb_endpoint_descriptor status = {
  .bEndpointAddress = 0x83, .bmAttributes = LIBUSB_TRANSFER_TYPE_INTERRUPT
};
static struct libusb_interface_descriptor control = {
  .bInterfaceClass = 14, .bInterfaceSubClass = 1, .endpoint = &status
};

int __wrap_libusb_open(libusb_device *device, libusb_device_handle **devh) {
  *devh = (libusb_device_handle *) device;
  return LIBUSB_SUCCESS;
}

int __wrap_libusb_get_config_descriptor(libusb_device *device, uint8_t index,
                                        struct libusb_config_descriptor **config) {
  static const struct libusb_interface interface = {&control, 1};
  static struct libusb_config_descriptor only = {
    .bNumInterfaces = 1, .interface = &interface
  };
  (void) device;
  (void) index;
  *config = &only;
  return LIBUSB_SUCCESS;
}

void __wrap_libusb_free_config_descriptor(struct libusb_config_descriptor *config) {
  (void) config;
}

/* Without a descriptor no reattach guard is started, see reattach_guard_assertions.c. */
int __wrap_libusb_get_device_descriptor(libusb_device *device,
                                        struct libusb_device_descriptor *desc) {
  (void) device;
  memset(desc, 0, sizeof(*desc));
  return LIBUSB_ERROR_NO_DEVICE;
}

libusb_device *__wrap_libusb_ref_device(libusb_device *device) {
  return device;
}

int __wrap_libusb_detach_kernel_driver(libusb_device_handle *devh, int interface) {
  (void) devh;
  (void) interface;
  return LIBUSB_SUCCESS;
}

int __wrap_libusb_claim_interface(libusb_device_handle *devh, int interface) {
  (void) devh;
  (void) interface;
  return LIBUSB_SUCCESS;
}

int __wrap_libusb_set_interface_alt_setting(libusb_device_handle *devh, int interface,
                                            int alternate) {
  (void) devh;
  (void) interface;
  (void) alternate;
  return LIBUSB_SUCCESS;
}

int __wrap_libusb_release_interface(libusb_device_handle *devh, int interface) {
  (void) devh;
  (void) interface;
  return LIBUSB_SUCCESS;
}

int __wrap_libusb_attach_kernel_driver(libusb_device_handle *devh, int interface) {
  (void) devh;
  (void) interface;
  return LIBUSB_SUCCESS;
}

int __wrap_libusb_submit_transfer(struct libusb_transfer *transfer) {
  (void) transfer;
  return LIBUSB_ERROR_NO_DEVICE;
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

static void reset(void) {
  memset(&ctx, 0, sizeof(ctx));
  memset(&dev, 0, sizeof(dev));
  ctx.own_usb_ctx = 1;
  dev.ctx = &ctx;
  /* An extra ref so uvc_unref_device() never free()s this static. */
  dev.ref = 1;
}

/* Stops a thread that may not have run yet: on a failed open, or by closing
 * right after a good one. ThreadSanitizer also reports a thread left behind. */
static int check_stops_thread(int failed_open) {
  int round;

  reset();
  control.bNumEndpoints = failed_open;
  for (round = 1; round <= ROUNDS; round++) {
    uvc_device_handle_t *devh = NULL;

    /* The previous stop joined the thread before we reuse these flags. */
    entered = interrupted = 0;
    if (failed_open) {
      CHECK(uvc_open(&dev, &devh) == UVC_ERROR_NO_DEVICE && devh == NULL);
    } else {
      CHECK(uvc_open(&dev, &devh) == UVC_SUCCESS && devh != NULL);
      uvc_close(devh);
    }
    CHECK(interrupted && ctx.open_devices == NULL && dev.ref == 1);
    CHECK(ctx.has_quarantined_device == 0);
  }
  return EXIT_SUCCESS;
}

static int check_reopen_services_events(void) {
  int round;

  reset();
  for (round = 1; round <= ROUNDS; round++) {
    uvc_device_handle_t *devh;
    char failure[64];

    /* The previous close joined its worker before we reuse these flags. */
    entered = interrupted = 0;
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
  if (strcmp(argv[2], "failed_open_stops_thread") == 0)
    return check_stops_thread(1);
  if (strcmp(argv[2], "close_stops_thread") == 0)
    return check_stops_thread(0);
  fprintf(stderr, "unknown case: %s\n", argv[2]);
  return EXIT_FAILURE;
}
