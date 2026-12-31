/* USB teardown ordering assertions for uvc_close().
 *
 * The kernel-visible defects these lock down are invisible to a pure-logic test:
 * both are about the ORDER of libusb calls a close emits, and about which calls
 * are emitted at all. So every relevant libusb entry point is `--wrap`ped into an
 * ordered operation log, the REAL uvc_close() is driven over a synthetic handle,
 * and the log is asserted.
 *
 * The libusb event thread is modelled WITHOUT a thread: the wraps for the USB
 * calls uvc_close() makes -- plus nanosleep(), which is where its bounded drain
 * waits -- deliver one status-transfer callback each. That is exactly the
 * interleaving a real event thread produces at those points, deterministically,
 * and with no window in which a background thread could touch the handle after
 * uvc_close() frees it.
 *
 * A program that supplies its own libusb context may have no such thread. With
 * no_event_thread set, a callback runs only when the library itself handles
 * events.
 *
 * libusb_cancel_transfer() deliberately does NOT deliver: production calls it
 * holding devh->status_mutex, and the callback takes the same (non-recursive)
 * mutex.
 */
#include "libuvc/libuvc.h"
#include "libuvc/libuvc_internal.h"

#include <errno.h>
#include <semaphore.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <time.h>

void LIBUSB_CALL _uvc_status_callback(struct libusb_transfer *transfer);

#define CHECK(expression) do { \
  if (!(expression)) { \
    fprintf(stderr, "CHECK failed at %s:%d: %s\n", \
            __FILE__, __LINE__, #expression); \
    dump_ops(); \
    return EXIT_FAILURE; \
  } \
} while (0)

typedef enum {
  OP_SUBMIT,
  OP_CANCEL,
  OP_CALLBACK,
  OP_CLEAR,
  OP_HALT,
  OP_VIDEO,
  OP_SETALT,
  OP_RELEASE,
  OP_ATTACH,
  OP_CLOSE
} op_kind;

typedef struct {
  op_kind kind;
  int iface;
} op_t;

#define MAX_OPS 64

static op_t ops[MAX_OPS];
static int op_count;
static int urb_in_flight;
static int cancel_requested;
static int deliver_callbacks;
static int no_event_thread;
static int cancel_returns_not_found;
/* The camera is plugged in but answers nothing. Linux waits 5 s for each request
 * that has no limit of its own. */
static int silent;
/* It hangs too, but still answers what every USB device has to. */
static int no_video;
/* It answers, but refuses the question. That is normal for a camera. */
static int refuses;
static int unplugged;
static unsigned answer_ms;
static unsigned waited; /* in milliseconds */
static int asked; /* whether it answers at all */
static uint8_t control_interface;
/* A camera from uvc_wrap(): libusb attaches the driver within the release. */
static int auto_detach;

static void wait_for_camera(unsigned limit) {
  if (silent)
    waited += limit;
}

/* The driver that gets the camera back sends video requests. */
static void wait_for_driver(void) {
  if (silent || no_video)
    waited += 5000; /* At least: it sends more than one. */
}

/* What the helper process did, in memory that it shares with this one. */
static struct handover {
  sem_t done;
  int closed; /* our handle, before any of it */
  int too_early;
  uint32_t interfaces;
} *handover;

static const char *op_name(op_kind kind) {
  switch (kind) {
  case OP_SUBMIT:   return "submit";
  case OP_CANCEL:   return "cancel";
  case OP_CALLBACK: return "status_callback";
  case OP_CLEAR:    return "clear_feature";
  case OP_HALT:     return "clear_halt";
  case OP_VIDEO:    return "video";
  case OP_SETALT:   return "set_alt";
  case OP_RELEASE:  return "release_if";
  case OP_ATTACH:   return "attach_driver";
  case OP_CLOSE:    return "close";
  }
  return "?";
}

static void dump_ops(void) {
  int i;
  fprintf(stderr, "  observed teardown sequence (%d ops):\n", op_count);
  for (i = 0; i < op_count; i++)
    fprintf(stderr, "    %2d  %-14s iface=%d\n", i, op_name(ops[i].kind), ops[i].iface);
}

static void record(op_kind kind, int iface) {
  if (op_count < MAX_OPS) {
    ops[op_count].kind = kind;
    ops[op_count].iface = iface;
  }
  op_count++;
}

static int index_of_first(op_kind kind, int iface) {
  int i;
  for (i = 0; i < op_count && i < MAX_OPS; i++)
    if (ops[i].kind == kind && ops[i].iface == iface)
      return i;
  return -1;
}

static int index_of_first_any(op_kind kind) {
  int i;
  for (i = 0; i < op_count && i < MAX_OPS; i++)
    if (ops[i].kind == kind)
      return i;
  return -1;
}

static int index_of_last(op_kind kind) {
  int i, found = -1;
  for (i = 0; i < op_count && i < MAX_OPS; i++)
    if (ops[i].kind == kind)
      found = i;
  return found;
}

static int count_of(op_kind kind) {
  int i, n = 0;
  for (i = 0; i < op_count && i < MAX_OPS; i++)
    if (ops[i].kind == kind)
      n++;
  return n;
}

static struct libusb_transfer *status_xfer;

/* Stand in for handling libusb's events once: hand the URB back and run the
 * real callback, which re-arms it unless uvc_close() told it to stop. */
static void handle_events(void) {
  if (!deliver_callbacks || !urb_in_flight || status_xfer == NULL)
    return;
  urb_in_flight = 0;
  status_xfer->status = cancel_requested ? LIBUSB_TRANSFER_CANCELLED
                                         : LIBUSB_TRANSFER_TIMED_OUT;
  record(OP_CALLBACK, -1);
  _uvc_status_callback(status_xfer);
}

static void pump_event_thread(void) {
  if (!no_event_thread)
    handle_events();
}

int __wrap_libusb_handle_events_timeout_completed(libusb_context *usb_ctx,
                                                  struct timeval *limit,
                                                  int *completed) {
  (void) usb_ctx;
  (void) limit;
  (void) completed;
  handle_events();
  return LIBUSB_SUCCESS;
}

int __wrap_libusb_submit_transfer(struct libusb_transfer *transfer) {
  (void) transfer;
  record(OP_SUBMIT, -1);
  urb_in_flight = 1;
  return LIBUSB_SUCCESS;
}

int __wrap_libusb_cancel_transfer(struct libusb_transfer *transfer) {
  (void) transfer;
  record(OP_CANCEL, -1);
  if (!urb_in_flight)
    return LIBUSB_ERROR_NOT_FOUND;
  cancel_requested = 1;
  /* "already cancelled" is one of the three things libusb reports as NOT_FOUND,
   * and it is the one where the completion callback has NOT run yet. The URB
   * therefore stays in flight here: the cancellation is pending, not finished. */
  if (cancel_returns_not_found)
    return LIBUSB_ERROR_NOT_FOUND;
  return LIBUSB_SUCCESS;
}

int __wrap_nanosleep(const struct timespec *req, struct timespec *rem) {
  (void) req;
  (void) rem;
  pump_event_thread();
  return 0;
}

int __wrap_libusb_set_interface_alt_setting(libusb_device_handle *devh,
                                            int interface_number,
                                            int alternate_setting) {
  (void) devh;
  (void) alternate_setting;
  record(OP_SETALT, interface_number);
  wait_for_camera(5000);
  pump_event_thread();
  return silent ? LIBUSB_ERROR_OTHER : LIBUSB_SUCCESS;
}

static const struct libusb_interface_descriptor bulk_alt = {.bInterfaceNumber = 5};
static const struct libusb_interface bulk = {&bulk_alt, 1};
static const struct libusb_interface_descriptor iso_alts[] = {
  {.bInterfaceNumber = 5}, {.bInterfaceNumber = 5, .bAlternateSetting = 1}
};
static const struct libusb_interface iso = {iso_alts, 2};
static struct libusb_config_descriptor config = {.bNumInterfaces = 1, .interface = &bulk};

void __wrap_libusb_free_config_descriptor(struct libusb_config_descriptor *descriptor) {
  if (descriptor != &config)
    abort();
}

int __wrap_libusb_clear_halt(libusb_device_handle *devh, unsigned char endpoint) {
  (void) devh;
  record(OP_HALT, endpoint);
  return LIBUSB_SUCCESS;
}

int __wrap_libusb_control_transfer(libusb_device_handle *devh, uint8_t type,
                                   uint8_t request, uint16_t value,
                                   uint16_t index, unsigned char *data,
                                   uint16_t length, unsigned int timeout) {
  int video = type == 0xA1;

  (void) devh;
  if (type == LIBUSB_RECIPIENT_ENDPOINT && request == LIBUSB_REQUEST_CLEAR_FEATURE
      && !value && !length && timeout == 500) {
    record(OP_CLEAR, index);
    return LIBUSB_SUCCESS;
  }
  if (video ? request != UVC_GET_CUR || value != UVC_VC_REQUEST_ERROR_CODE_CONTROL << 8
              || index != control_interface || length != 1 || timeout == 0
            : type != LIBUSB_ENDPOINT_IN || request != LIBUSB_REQUEST_GET_STATUS
              || value != 0 || index != 0 || length != 2 || timeout == 0) {
    fprintf(stderr, "unexpected request %02x %02x, limit %u ms\n", type, request, timeout);
    abort();
  }
  ++asked;
  if (video)
    record(OP_VIDEO, index);
  if (unplugged)
    return LIBUSB_ERROR_NO_DEVICE;
  if (silent || (video && (no_video || answer_ms > timeout))) {
    waited += timeout;
    return LIBUSB_ERROR_TIMEOUT;
  }
  waited += answer_ms;
  if (video && refuses)
    return LIBUSB_ERROR_PIPE;
  memset(data, 0, length);
  return length;
}

int __wrap_libusb_release_interface(libusb_device_handle *devh,
                                    int interface_number) {
  (void) devh;
  record(OP_RELEASE, interface_number);
  if (auto_detach)
    wait_for_driver();
  pump_event_thread();
  return LIBUSB_SUCCESS;
}

int __wrap_libusb_set_auto_detach_kernel_driver(libusb_device_handle *devh,
                                                int enable) {
  (void) devh;
  auto_detach = enable;
  return LIBUSB_SUCCESS;
}

int __wrap_libusb_attach_kernel_driver(libusb_device_handle *devh,
                                       int interface_number) {
  (void) devh;
  record(OP_ATTACH, interface_number);
  wait_for_driver();
  pump_event_thread();
  return LIBUSB_SUCCESS;
}

void __wrap_libusb_close(libusb_device_handle *devh) {
  (void) devh;
  record(OP_CLOSE, -1);
  if (handover != NULL)
    handover->closed = 1;
}

void __wrap_libusb_unref_device(libusb_device *dev) {
  (void) dev;
}

static uvc_context_t ctx;
static uvc_device_t dev;

/* Build the handle uvc_open_internal() would have produced: `claimed` carries the
 * interfaces libuvc holds, `ctrl_iface` is the VideoControl interface number, and
 * a non-zero control endpoint means the status interrupt transfer was submitted
 * and is self-re-arming. */
static uvc_device_handle_t *make_handle_on(uint32_t claimed, uint8_t ctrl_endpoint,
                                           uint8_t ctrl_iface) {
  uvc_device_handle_t *devh = calloc(1, sizeof(*devh));
  uvc_device_info_t *info = calloc(1, sizeof(*info));

  if (devh == NULL || info == NULL) {
    free(devh);
    free(info);
    return NULL;
  }

  memset(&ctx, 0, sizeof(ctx));
  memset(&dev, 0, sizeof(dev));
  dev.ctx = &ctx;
  /* Two refs so uvc_unref_device() never free()s this static. */
  dev.ref = 2;
  /* Not the context owner: uvc_close() then takes the branch that closes only
   * this handle instead of killing and joining an event-handler thread. */
  ctx.own_usb_ctx = 0;

  info->ctrl_if.bInterfaceNumber = ctrl_iface;
  info->ctrl_if.bEndpointAddress = ctrl_endpoint;

  devh->dev = &dev;
  devh->info = info;
  devh->claimed = claimed;
  control_interface = ctrl_iface;

  op_count = 0;
  urb_in_flight = 0;
  cancel_requested = 0;
  deliver_callbacks = 1;
  no_event_thread = 0;
  cancel_returns_not_found = 0;
  status_xfer = NULL;

  if (ctrl_endpoint) {
    status_xfer = libusb_alloc_transfer(0);
    if (status_xfer == NULL) {
      free(info);
      free(devh);
      return NULL;
    }
    status_xfer->user_data = devh;
    devh->status_xfer = status_xfer;
    devh->status_xfer_submitted = 1;
    urb_in_flight = 1;
  }

  DL_APPEND(ctx.open_devices, devh);
  return devh;
}

static uvc_device_handle_t *make_handle(uint32_t claimed, uint8_t ctrl_endpoint) {
  return make_handle_on(claimed, ctrl_endpoint, 0);
}

/* An open stream that is not running, on a claimed interface. uvc_close() ends it. */
static uvc_stream_handle_t *link_stream(uvc_device_handle_t *devh, uint8_t iface) {
  uvc_streaming_interface_t *stream_if = calloc(1, sizeof(*stream_if));
  uvc_stream_handle_t *strmh = calloc(1, sizeof(*strmh));

  if (stream_if == NULL || strmh == NULL) {
    free(stream_if);
    free(strmh);
    return NULL;
  }
  stream_if->bInterfaceNumber = iface;
  DL_APPEND(devh->info->stream_ifs, stream_if);
  strmh->devh = devh;
  strmh->stream_if = stream_if;
  strmh->frame.library_owns_data = 1;
  pthread_mutex_init(&strmh->cb_mutex, NULL);
  pthread_cond_init(&strmh->cb_cond, NULL);
  DL_APPEND(devh->streams, strmh);
  return strmh;
}

/* For a close that must free the handle and its transfer. Our own pointer to the
 * transfer would hide one that it failed to free from the leak check. */
static void close_and_forget(uvc_device_handle_t *devh) {
  uvc_close(devh);
  status_xfer = NULL;
}

/* A camera whose VideoControl interface carries a status interrupt endpoint. The
 * URB must stop before the interface it rides on is released: a submission that
 * lands after libusb_attach_kernel_driver() makes usbfs re-claim the interface,
 * evicting the driver, and the following libusb_close() then leaves it bound to
 * nothing at all. */
static int check_status_xfer_stops(int without_event_thread) {
  uvc_device_handle_t *devh = make_handle(1u << 0, 0x81);
  int last_submit, release_ctrl;

  CHECK(devh != NULL);
  no_event_thread = without_event_thread;
  close_and_forget(devh);

  CHECK(ctx.has_quarantined_device == 0);
  CHECK(count_of(OP_CANCEL) >= 1);
  release_ctrl = index_of_first(OP_RELEASE, 0);
  CHECK(release_ctrl >= 0);
  last_submit = index_of_last(OP_SUBMIT);
  CHECK(last_submit < release_ctrl);
  CHECK(index_of_first(OP_ATTACH, 0) > release_ctrl);
  CHECK(index_of_last(OP_CLOSE) > index_of_first(OP_ATTACH, 0));
  CHECK(index_of_last(OP_SUBMIT) < index_of_last(OP_CLOSE));
  return EXIT_SUCCESS;
}

static int check_status_xfer_stops_before_control_release(void) {
  CHECK(check_status_xfer_stops(0) == EXIT_SUCCESS);
  CHECK(check_status_xfer_stops(1) == EXIT_SUCCESS);
  return EXIT_SUCCESS;
}

/* A negotiation that claimed the streaming interface but never reached
 * uvc_stream_close() must still have it released, BEFORE the control interface:
 * reattaching the driver to control is what makes uvcvideo probe the function,
 * and that probe claims the streaming interfaces itself. */
static int check_every_claimed_interface_is_released_control_last(void) {
  uvc_device_handle_t *devh = make_handle((1u << 0) | (1u << 1), 0);
  int release_stream, release_ctrl;

  CHECK(devh != NULL);
  uvc_close(devh);

  release_stream = index_of_first(OP_RELEASE, 1);
  release_ctrl = index_of_first(OP_RELEASE, 0);
  CHECK(release_stream >= 0);
  CHECK(release_ctrl >= 0);
  CHECK(release_stream < release_ctrl);
  CHECK(index_of_first(OP_ATTACH, 1) >= 0);
  CHECK(index_of_first(OP_ATTACH, 0) > release_ctrl);
  CHECK(count_of(OP_RELEASE) == 2);
  return EXIT_SUCCESS;
}

/* Negative control: a VideoControl interface with no status endpoint (the RØDE
 * HDMI-to-USB-C shape) never submitted a URB, so nothing about its teardown may
 * change. Passes before and after the fix. */
static int check_handle_without_status_endpoint_is_unchanged(void) {
  uvc_device_handle_t *devh = make_handle(1u << 0, 0);

  CHECK(devh != NULL);
  uvc_close(devh);

  CHECK(count_of(OP_SUBMIT) == 0);
  CHECK(count_of(OP_CANCEL) == 0);
  CHECK(count_of(OP_RELEASE) == 1);
  CHECK(index_of_first(OP_RELEASE, 0) >= 0);
  CHECK(index_of_first(OP_ATTACH, 0) > index_of_first(OP_RELEASE, 0));
  CHECK(index_of_last(OP_CLOSE) == op_count - 1);
  return EXIT_SUCCESS;
}

/* Both teardown invariants over an ARBITRARY interface layout. The two cases
 * above pin the reproduction device's shape -- VideoControl at interface 0 with
 * at most one VideoStreaming interface next to it -- which a release loop that
 * simply special-cased index 0 would also satisfy. A UVC function may sit
 * anywhere in a configuration's interface space and expose several
 * VideoStreaming interfaces, so the order has to come from devh->claimed and
 * info->ctrl_if.bInterfaceNumber and nothing else. */
static int check_generic_layout(int ctrl_iface, const int *stream_ifaces,
                                int stream_count, uint8_t ctrl_endpoint) {
  uint32_t claimed = 1u << ctrl_iface;
  uvc_device_handle_t *devh;
  int release_ctrl, i;

  for (i = 0; i < stream_count; i++)
    claimed |= 1u << stream_ifaces[i];

  devh = make_handle_on(claimed, ctrl_endpoint, (uint8_t) ctrl_iface);
  CHECK(devh != NULL);
  close_and_forget(devh);

  release_ctrl = index_of_first(OP_RELEASE, ctrl_iface);
  CHECK(release_ctrl >= 0);
  CHECK(count_of(OP_RELEASE) == stream_count + 1);

  for (i = 0; i < stream_count; i++) {
    int release_stream = index_of_first(OP_RELEASE, stream_ifaces[i]);
    CHECK(release_stream >= 0);
    CHECK(release_stream < release_ctrl);
    CHECK(index_of_first(OP_ATTACH, stream_ifaces[i]) > release_stream);
  }

  CHECK(index_of_first(OP_ATTACH, ctrl_iface) > release_ctrl);
  CHECK(index_of_last(OP_SUBMIT) < index_of_first_any(OP_RELEASE));
  CHECK(index_of_last(OP_CLOSE) == op_count - 1);
  return EXIT_SUCCESS;
}

/* VideoControl at a nonzero index, three VideoStreaming interfaces around it,
 * and a status interrupt endpoint -- so the status stop and the release order
 * are both exercised on a layout nothing in the fix can have been tuned to. */
static int check_sparse_interfaces_control_released_last(void) {
  static const int stream_ifaces[] = { 1, 5, 7 };
  return check_generic_layout(3, stream_ifaces, 3, 0x83);
}

/* The same contract far away from the low bits the reproduction used, which is
 * where a release scan that stopped early or assumed contiguity would show up.
 * No status endpoint here, so this isolates the interface walk itself. */
static int check_high_index_interfaces_released(void) {
  static const int stream_ifaces[] = { 9, 17, 24 };
  return check_generic_layout(2, stream_ifaces, 3, 0);
}

/* A cancel that reports LIBUSB_ERROR_NOT_FOUND must still be waited out. libusb
 * documents that code as "not in progress, already complete, OR ALREADY
 * CANCELLED", and in the last of those the completion callback has not run yet:
 * the close would go on to release the interface, free the transfer libusb is
 * still about to complete (undefined behaviour by libusb's own contract) and
 * free the devh that the pending callback dereferences. So the callback has to
 * land BEFORE the first USB operation of the teardown, not somewhere in the
 * middle of it. */
static int check_cancel_not_found_still_drains(void) {
  uvc_device_handle_t *devh = make_handle(1u << 0, 0x81);
  int callback;

  CHECK(devh != NULL);
  cancel_returns_not_found = 1;
  close_and_forget(devh);

  CHECK(count_of(OP_CANCEL) == 1);
  callback = index_of_first_any(OP_CALLBACK);
  CHECK(callback >= 0);
  CHECK(callback < index_of_first_any(OP_SETALT));
  CHECK(callback < index_of_first(OP_RELEASE, 0));
  CHECK(count_of(OP_SUBMIT) == 0);
  CHECK(count_of(OP_RELEASE) == 1);
  CHECK(index_of_last(OP_CLOSE) == op_count - 1);
  return EXIT_SUCCESS;
}

/* The same order when the close also has to end a stream: that stream's interface
 * goes back with the others, not before the status transfer is done. */
static int check_linked_stream_released_after_status(void) {
  uvc_device_handle_t *devh = make_handle_on((1u << 3) | (1u << 5), 0x83, 3);
  int callback;

  CHECK(devh != NULL && link_stream(devh, 5) != NULL);
  close_and_forget(devh);

  callback = index_of_last(OP_CALLBACK);
  CHECK(callback >= 0);
  CHECK(callback < index_of_first_any(OP_SETALT));
  CHECK(callback < index_of_first_any(OP_RELEASE));
  CHECK(count_of(OP_SUBMIT) == 0);
  CHECK(count_of(OP_RELEASE) == 2);
  CHECK(index_of_first(OP_ATTACH, 5) > index_of_first(OP_RELEASE, 5));
  CHECK(index_of_first(OP_RELEASE, 3) > index_of_first(OP_ATTACH, 5));
  CHECK(index_of_first(OP_ATTACH, 3) > index_of_first(OP_RELEASE, 3));
  CHECK(index_of_last(OP_CLOSE) == op_count - 1);
  return EXIT_SUCCESS;
}

/* Only process exit frees a quarantined handle. Once a case has checked the
 * quarantine, let the callback arrive and hand the handle back to the normal
 * close, so that the leak check sees it freed. If the library had freed it
 * already, this is a use-after-free that AddressSanitizer reports. */
static int close_quarantined_handle(uvc_device_handle_t *devh) {
  int held = __builtin_popcount(devh->claimed);

  devh->has_quarantined_status_xfer = 0;
  ctx.has_quarantined_device = 0;
  deliver_callbacks = 1;
  op_count = 0;
  DL_APPEND(ctx.open_devices, devh);
  close_and_forget(devh);

  CHECK(count_of(OP_RELEASE) == held);
  CHECK(count_of(OP_CLOSE) == 1);
  return EXIT_SUCCESS;
}

/* A wedged event thread must not hang the close, and must not let it free a
 * handle libusb still references through the transfer's user_data. */
static int check_undeliverable_status_xfer_quarantines_the_handle(void) {
  uvc_device_handle_t *devh = make_handle(1u << 0, 0x81);

  CHECK(devh != NULL);
  deliver_callbacks = 0;
  uvc_close(devh);

  CHECK(count_of(OP_CANCEL) == 1);
  CHECK(count_of(OP_RELEASE) == 0);
  CHECK(count_of(OP_CLOSE) == 0);
  CHECK(devh->has_quarantined_status_xfer == 1);
  CHECK(ctx.has_quarantined_device == 1);
  CHECK(ctx.open_devices == NULL);
  return close_quarantined_handle(devh);
}

/* Nothing in this file may touch /dev: the guard's helper is only here to be
 * inspected, never to act. */
static int inert_open_device(const struct uvc_reattach_record *record) {
  (void) record;
  return -1;
}

static int inert_rebind(int fd, uint8_t interface_number) {
  (void) fd;
  (void) interface_number;
  return 0;
}

static void inert_close_device(int fd) {
  (void) fd;
}

static const uvc_reattach_backend_t inert_backend = {
  inert_open_device,
  inert_rebind,
  inert_close_device
};

/* The quarantine branch releases nothing, on purpose: libusb still owns a URB
 * on the VideoControl status endpoint, so handing the interface back here would
 * let the next resubmission make usbfs evict the driver it was just given --
 * the very defect the status stop exists to prevent. That leaves the interface
 * detached for as long as this process lives, which is exactly the case the
 * out-of-process backstop covers. So a quarantining close must leave the guard
 * ARMED, and a future "tidy-up" that disarms or destroys it here would silently
 * turn a process-lifetime leak back into a permanently wedged camera. */
static int arm_with(uvc_device_handle_t *devh, const uvc_reattach_backend_t *backend) {
  int idx;

  uvc_reattach_guard_set_backend(backend);
  devh->reattach_guard = uvc_reattach_guard_create(1, 2, 0x1234, 0x5678, 0x0100);
  CHECK(devh->reattach_guard != NULL);
  for (idx = 0; idx < 32; idx++)
    if (devh->claimed & (1u << idx))
      uvc_reattach_guard_arm(devh->reattach_guard, idx);
  return EXIT_SUCCESS;
}

static int arm_claimed_interfaces(uvc_device_handle_t *devh) {
  return arm_with(devh, &inert_backend);
}

/* These run in the helper process. */
static int recording_open_device(const struct uvc_reattach_record *guarded) {
  (void) guarded;
  return 7;
}

static int recording_rebind(int fd, uint8_t interface_number) {
  (void) fd;
  if (!handover->closed)
    handover->too_early = 1;
  handover->interfaces |= 1u << interface_number;
  return 0;
}

static void recording_close_device(int fd) {
  (void) fd;
  sem_post(&handover->done);
}

static const uvc_reattach_backend_t recording_backend = {
  recording_open_device,
  recording_rebind,
  recording_close_device
};

static int share_handover(void) {
  handover = mmap(NULL, sizeof(*handover), PROT_READ | PROT_WRITE,
                  MAP_SHARED | MAP_ANONYMOUS, -1, 0);
  CHECK(handover != MAP_FAILED && sem_init(&handover->done, 1, 0) == 0);
  return EXIT_SUCCESS;
}

static int arm_recording(uvc_device_handle_t *devh) {
  handover->closed = handover->too_early = 0;
  handover->interfaces = 0;
  return arm_with(devh, &recording_backend);
}

/* The helper gave exactly these interfaces back, once the handle was closed. */
static int check_handed_over(uint32_t interfaces) {
  struct timespec limit;

  CHECK(clock_gettime(CLOCK_REALTIME, &limit) == 0);
  limit.tv_sec += 20; /* For a hang only: the helper takes milliseconds. */
  while (sem_timedwait(&handover->done, &limit) != 0)
    CHECK(errno == EINTR);
  CHECK(handover->interfaces == interfaces && !handover->too_early);
  return EXIT_SUCCESS;
}

/* Closes a camera that didn't answer the last request of its stop. */
static int close_unanswered(int answers_nothing, int with_helper) {
  const uint32_t claimed = (1u << 3) | (1u << 5);
  uvc_device_handle_t *devh = make_handle_on(claimed, 0x83, 3);

  CHECK(devh != NULL && link_stream(devh, 5) != NULL);
  if (with_helper)
    CHECK(arm_recording(devh) == EXIT_SUCCESS);
  devh->unanswered = 1;
  silent = answers_nothing;
  auto_detach = 1;
  waited = 0;
  close_and_forget(devh);
  printf("%s, %s helper: closed after %u ms\n",
         answers_nothing ? "answers nothing" : "answers again",
         with_helper ? "with" : "without", waited);

  /* Whatever it answers, both go back, the control interface last. */
  CHECK(count_of(OP_RELEASE) == 2 && index_of_first(OP_RELEASE, 5) >= 0);
  CHECK(index_of_first(OP_RELEASE, 5) < index_of_first(OP_RELEASE, 3));
  CHECK(index_of_last(OP_CLOSE) == op_count - 1);
  return EXIT_SUCCESS;
}

/* Linux waits 5 s for a camera that answers nothing each time an interface is
 * reset, and again for each request of a driver that gets it back. The close may
 * do neither. The helper brings the driver back instead, once the handle is closed. */
static int check_silent_camera_closes_in_time(void) {
  int with_helper;

  CHECK(share_handover() == EXIT_SUCCESS);
  for (with_helper = 0; with_helper <= LIBUVC_REATTACH_GUARD; ++with_helper) {
    /* It ignored one request only, so it gets the whole cleanup. */
    CHECK(close_unanswered(0, with_helper) == EXIT_SUCCESS);
    CHECK(count_of(OP_SETALT) == 2 && count_of(OP_ATTACH) == 2 && waited == 0);
    CHECK(index_of_first(OP_ATTACH, 5) < index_of_first(OP_RELEASE, 3));

    CHECK(close_unanswered(1, with_helper) == EXIT_SUCCESS);
    CHECK(count_of(OP_SETALT) == 0);
    if (with_helper) {
      CHECK(count_of(OP_ATTACH) == 0 && waited > 0 && waited <= 1500);
      CHECK(check_handed_over((1u << 3) | (1u << 5)) == EXIT_SUCCESS);
    } else {
      /* Nobody else would bring the driver back, so the close still does. */
      CHECK(count_of(OP_ATTACH) == 2);
      CHECK(index_of_first(OP_ATTACH, 3) > index_of_first(OP_RELEASE, 3));
    }
  }
  return EXIT_SUCCESS;
}

enum hang { NONE, REFUSES, WHOLE, VIDEO, UNPLUGGED };

/* Returns whether the camera leaves the question without any answer. */
static int hang(enum hang how) {
  silent = how == WHOLE;
  no_video = how == VIDEO;
  refuses = how == REFUSES;
  unplugged = how == UNPLUGGED;
  waited = 0;
  return silent || no_video;
}

static int check_question(uvc_device_handle_t *devh, enum hang how) {
  int hung = hang(how);

  CHECK(uvc_check_response(devh, 2000) == (hung ? UVC_ERROR_TIMEOUT : UVC_SUCCESS));
  CHECK(waited == (hung ? 2000 : 0));
  return EXIT_SUCCESS;
}

/* A program asks an open camera twice whether it answers, before it sets anything up,
 * and closes it. The last answer counts: only after silence does the close ask once
 * more, and only if there is still no answer is it shorter. A refusal is an answer, at
 * the close as well. It makes no difference whether the camera hangs as a whole or only
 * its video part does. */
static int check_question_decides_close(void) {
  static const struct { enum hang first, last, at_close; } hangs[] = {
    {NONE, NONE, NONE}, {WHOLE, NONE, NONE}, {NONE, WHOLE, NONE}, {NONE, WHOLE, WHOLE},
    {VIDEO, NONE, NONE}, {NONE, VIDEO, NONE}, {NONE, VIDEO, VIDEO},
    {WHOLE, REFUSES, REFUSES}, {NONE, WHOLE, REFUSES}
  };
  int with_helper;
  size_t i;

  CHECK(share_handover() == EXIT_SUCCESS);
  for (with_helper = 0; with_helper <= LIBUVC_REATTACH_GUARD; ++with_helper) {
    for (i = 0; i < sizeof(hangs) / sizeof(hangs[0]); ++i) {
      uvc_device_handle_t *devh = make_handle_on(1u << 3, 0x83, 3);
      int hung;

      CHECK(devh != NULL);
      if (with_helper)
        CHECK(arm_recording(devh) == EXIT_SUCCESS);
      auto_detach = 1;
      CHECK(check_question(devh, hangs[i].first) == EXIT_SUCCESS);
      CHECK(check_question(devh, hangs[i].last) == EXIT_SUCCESS);

      asked = 0;
      hung = hang(hangs[i].at_close);
      close_and_forget(devh);
      printf("hangs first=%d, last=%d, at close=%d, %s helper: asked %d more, closed after %u ms\n",
             hangs[i].first, hangs[i].last, hangs[i].at_close, with_helper ? "with" : "without",
             asked, waited);
      CHECK(asked == (hangs[i].last == WHOLE || hangs[i].last == VIDEO));
      CHECK(count_of(OP_RELEASE) == 1 && index_of_last(OP_CLOSE) == op_count - 1);
      CHECK(count_of(OP_SETALT) == !hung);
      CHECK(count_of(OP_ATTACH) == !(hung && with_helper));
      if (!hung)
        CHECK(waited == 0);
      else if (with_helper)
        CHECK(waited > 0 && waited <= 500 && check_handed_over(1u << 3) == EXIT_SUCCESS);
    }
  }
  return EXIT_SUCCESS;
}

/* A successful clear says nothing about video. Exercise both ways of
 * releasing a running stream, including the driver's work during release. */
static int check_handback(int standalone, int helper, enum hang how, unsigned delay) {
  const uint32_t claimed = (1u << 3) | (1u << 5);
  uvc_device_handle_t *devh = make_handle_on(claimed, 0x83, 3);
  uvc_stream_handle_t *stream;
  int timeout = hang(how) || delay > 500;

  CHECK(devh != NULL);
  if (helper)
    CHECK(arm_recording(devh) == EXIT_SUCCESS);
  devh->info->config = &config;
  stream = link_stream(devh, 5);
  CHECK(stream != NULL);
  stream->stream_if->bEndpointAddress = 0x82;
  stream->running = 1;
  auto_detach = 1;
  answer_ms = delay;
  asked = 0;
  if (standalone) {
    uvc_stream_close(stream);
    CHECK(devh->claimed == (1u << 3) && count_of(OP_RELEASE) == 1);
  }
  close_and_forget(devh);
  printf("iso=%d silent=%d standalone=%d helper=%d video_silent=%d refuses=%d delay=%u clear=%d halt=%d "
         "questions=%d resets=%d releases=%d attaches=%d waited=%u ms\n",
         config.interface == &iso, silent, standalone, helper, no_video, refuses, delay,
         count_of(OP_CLEAR), count_of(OP_HALT),
         asked, count_of(OP_SETALT), count_of(OP_RELEASE), count_of(OP_ATTACH), waited);
  if (config.interface == &bulk) {
    CHECK(count_of(OP_CLEAR) == 1 && index_of_first(OP_CLEAR, 0x82) >= 0);
    CHECK(count_of(OP_HALT) == 1 && index_of_first(OP_HALT, 0x82) > index_of_first_any(OP_CLEAR));
  } else {
    CHECK(count_of(OP_CLEAR) == 0 && count_of(OP_HALT) == 0);
  }
  CHECK(count_of(OP_RELEASE) == 2 && index_of_first(OP_RELEASE, 5) >= 0);
  CHECK(index_of_first(OP_RELEASE, 5) < index_of_first(OP_RELEASE, 3));
  CHECK(index_of_last(OP_CALLBACK) >= 0);
  CHECK(index_of_last(OP_CALLBACK) < index_of_first(OP_RELEASE, standalone ? 3 : 5));
  CHECK(index_of_last(OP_CLOSE) == op_count - 1);
  CHECK(count_of(OP_ATTACH) == (timeout && helper ? 0 : 2));
  CHECK(count_of(OP_SETALT) == (timeout ? 0 : 2));
  CHECK(asked == 2 && count_of(OP_VIDEO) == 2);
  CHECK(index_of_first_any(OP_VIDEO) > index_of_first_any(OP_HALT));
  CHECK(index_of_first_any(OP_VIDEO) < index_of_first(OP_RELEASE, 5));
  CHECK(index_of_last(OP_VIDEO) > index_of_first(OP_RELEASE, 5));
  CHECK(index_of_last(OP_VIDEO) < index_of_first(OP_RELEASE, 3));
  if (timeout && helper)
    CHECK(check_handed_over(claimed) == EXIT_SUCCESS);
  /* Without a helper both auto-detach and explicit attach wait on the driver. */
  CHECK(waited == 2 * (timeout ? 500 : delay) + (!helper && (silent || no_video) ? 20000 : 0));
  return EXIT_SUCCESS;
}

static int check_stream_closes(void) {
  int standalone, helper;
  int result = EXIT_SUCCESS;

  for (helper = LIBUVC_REATTACH_GUARD; helper >= 0; --helper) {
    for (standalone = 0; standalone <= 1; ++standalone) {
      config.interface = &bulk;
      result |= check_handback(standalone, helper, VIDEO, 0);
      result |= check_handback(standalone, helper, NONE, 0);
      result |= check_handback(standalone, helper, NONE, 499);
      result |= check_handback(standalone, helper, NONE, 501);
      result |= check_handback(standalone, helper, REFUSES, 0);
      result |= check_handback(standalone, helper, UNPLUGGED, 0);
      config.interface = &iso;
      result |= check_handback(standalone, helper, WHOLE, 0);
      result |= check_handback(standalone, helper, VIDEO, 0);
      result |= check_handback(standalone, helper, NONE, 0);
      result |= check_handback(standalone, helper, REFUSES, 0);
      result |= check_handback(standalone, helper, UNPLUGGED, 0);
    }
  }
  return result;
}

static int check_quarantined_handle_stays_armed(void) {
  uvc_device_handle_t *devh = make_handle(1u << 0, 0x81);

  CHECK(devh != NULL);
  CHECK(arm_claimed_interfaces(devh) == EXIT_SUCCESS);

  deliver_callbacks = 0;
  uvc_close(devh);

  CHECK(devh->has_quarantined_status_xfer == 1);
  CHECK(count_of(OP_RELEASE) == 0);
  CHECK(count_of(OP_ATTACH) == 0);
  CHECK(uvc_reattach_guard_armed_mask(devh->reattach_guard) == (1u << 0));
  return close_quarantined_handle(devh);
}

/* A quarantining close releases nothing, not even the interface of a stream that
 * it has just ended without trouble. */
static int check_nothing_given_back(uvc_device_handle_t *devh, uint32_t claimed) {
  CHECK(count_of(OP_SETALT) == 0);
  CHECK(count_of(OP_RELEASE) == 0);
  CHECK(count_of(OP_ATTACH) == 0);
  CHECK(count_of(OP_CLOSE) == 0);
  CHECK(devh->claimed == claimed);
  CHECK(uvc_reattach_guard_armed_mask(devh->reattach_guard) == claimed);
  CHECK(devh->streams == NULL && ctx.has_quarantined_device == 1);
  return EXIT_SUCCESS;
}

static int check_quarantined_status_keeps_linked_stream(void) {
  const uint32_t claimed = (1u << 3) | (1u << 5);
  uvc_device_handle_t *devh = make_handle_on(claimed, 0x83, 3);

  CHECK(devh != NULL && link_stream(devh, 5) != NULL);
  CHECK(arm_claimed_interfaces(devh) == EXIT_SUCCESS);
  deliver_callbacks = 0;
  uvc_close(devh);

  CHECK(devh->has_quarantined_status_xfer == 1);
  CHECK(check_nothing_given_back(devh, claimed) == EXIT_SUCCESS);
  return close_quarantined_handle(devh);
}

/* One of two streams still has a transfer that libusb owns. The other ends first
 * and could be released, but the function is probed as a whole. */
static int check_quarantined_stream_keeps_other_stream(void) {
  const uint32_t claimed = (1u << 3) | (1u << 5) | (1u << 7);
  uvc_device_handle_t *devh = make_handle_on(claimed, 0, 3);
  uvc_stream_handle_t *stuck;

  CHECK(devh != NULL && link_stream(devh, 5) != NULL);
  stuck = link_stream(devh, 7);
  CHECK(stuck != NULL);
  stuck->transfers[0] = libusb_alloc_transfer(0);
  CHECK(stuck->transfers[0] != NULL);
  CHECK(arm_claimed_interfaces(devh) == EXIT_SUCCESS);
  uvc_close(devh);

  CHECK(devh->has_quarantined_stream == 1 && stuck->quarantined == 1);
  CHECK(check_nothing_given_back(devh, claimed) == EXIT_SUCCESS);

  /* The transfer comes back after all. */
  libusb_free_transfer(stuck->transfers[0]);
  stuck->transfers[0] = NULL;
  devh->has_quarantined_stream = 0;
  DL_APPEND(devh->streams, stuck);
  return close_quarantined_handle(devh);
}

int main(int argc, char **argv) {
  CHECK(argc == 3 && strcmp(argv[1], "--case") == 0);
  if (strcmp(argv[2], "status_xfer_stops_before_control_release") == 0)
    return check_status_xfer_stops_before_control_release();
  if (strcmp(argv[2], "every_claimed_interface_released_control_last") == 0)
    return check_every_claimed_interface_is_released_control_last();
  if (strcmp(argv[2], "no_status_endpoint_unchanged") == 0)
    return check_handle_without_status_endpoint_is_unchanged();
  if (strcmp(argv[2], "sparse_interfaces_control_released_last") == 0)
    return check_sparse_interfaces_control_released_last();
  if (strcmp(argv[2], "high_index_interfaces_released") == 0)
    return check_high_index_interfaces_released();
  if (strcmp(argv[2], "cancel_not_found_still_drains") == 0)
    return check_cancel_not_found_still_drains();
  if (strcmp(argv[2], "undeliverable_status_xfer_quarantines") == 0)
    return check_undeliverable_status_xfer_quarantines_the_handle();
  if (strcmp(argv[2], "quarantined_handle_stays_armed") == 0)
    return check_quarantined_handle_stays_armed();
  if (strcmp(argv[2], "linked_stream_released_after_status") == 0)
    return check_linked_stream_released_after_status();
  if (strcmp(argv[2], "silent_camera_closes_in_time") == 0)
    return check_silent_camera_closes_in_time() || check_stream_closes();
  if (strcmp(argv[2], "question_decides_close") == 0)
    return check_question_decides_close();
  if (strcmp(argv[2], "quarantined_status_keeps_linked_stream") == 0)
    return check_quarantined_status_keeps_linked_stream();
  if (strcmp(argv[2], "quarantined_stream_keeps_other_stream") == 0)
    return check_quarantined_stream_keeps_other_stream();
  fprintf(stderr, "unknown case: %s\n", argv[2]);
  return EXIT_FAILURE;
}
