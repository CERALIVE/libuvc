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
 * synthetic handle, and libusb_handle_events_completed() is `--wrap`ped to count
 * the passes that thread makes.
 */
#include "libuvc/libuvc.h"
#include "libuvc/libuvc_internal.h"

#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>

#define ROUNDS 3

/* Only ever used up when no thread is servicing events. */
#define EVENT_WAIT_MS 5000

#define CHECK(expression) do { \
  if (!(expression)) { \
    fprintf(stderr, "CHECK failed at %s:%d: %s\n", \
            __FILE__, __LINE__, #expression); \
    return EXIT_FAILURE; \
  } \
} while (0)

static pthread_mutex_t passes_mutex = PTHREAD_MUTEX_INITIALIZER;
static unsigned int passes;

static uvc_context_t ctx;
static uvc_device_t dev;

static void sleep_one_ms(void) {
  const struct timespec one_ms = { 0, 1000000 };
  nanosleep(&one_ms, NULL);
}

static unsigned int current_passes(void) {
  unsigned int value;

  pthread_mutex_lock(&passes_mutex);
  value = passes;
  pthread_mutex_unlock(&passes_mutex);
  return value;
}

/* Stands in for libusb waiting for events and finding none. */
int __wrap_libusb_handle_events_completed(libusb_context *usb_ctx,
                                          int *completed) {
  (void) usb_ctx;
  (void) completed;
  pthread_mutex_lock(&passes_mutex);
  passes++;
  pthread_mutex_unlock(&passes_mutex);
  sleep_one_ms();
  return LIBUSB_SUCCESS;
}

void __wrap_libusb_close(libusb_device_handle *devh) {
  (void) devh;
}

void __wrap_libusb_unref_device(libusb_device *device) {
  (void) device;
}

static int events_are_serviced(void) {
  const unsigned int before = current_passes();
  int waited_ms;

  for (waited_ms = 0; waited_ms < EVENT_WAIT_MS; waited_ms++) {
    if (current_passes() != before)
      return 1;
    sleep_one_ms();
  }
  return 0;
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
    uvc_device_handle_t *devh = open_handle();
    int serviced;

    CHECK(devh != NULL);
    serviced = events_are_serviced();
    if (!serviced)
      fprintf(stderr, "  no event thread after open %d of %d\n", round, ROUNDS);
    uvc_close(devh);

    CHECK(serviced);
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
