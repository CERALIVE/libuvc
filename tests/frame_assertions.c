#include "libuvc/libuvc.h"
#include "libuvc/libuvc_internal.h"
#include <errno.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static const char *case_name = "setup";
#define CHECK(expr) do { \
  if (!(expr)) { \
    fprintf(stderr, "%s: CHECK failed at %s:%d: %s\n", case_name, __FILE__, __LINE__, #expr); \
    exit(EXIT_FAILURE); \
  } \
} while (0)

void _uvc_swap_buffers(uvc_stream_handle_t *);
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

static uvc_device_handle_t dev;
static uvc_stream_ctrl_t ctrl = {
  .bFormatIndex = 1, .bFrameIndex = 1,
  .dwMaxVideoFrameSize = 32, .dwMaxPayloadTransferSize = 16
};
static struct libusb_interface interface;
static int fail_alloc, fail_transfer, fail_submit, fail_thread, fail_sync;
static void *expected_refusal;
static int buffers, transfers, submits, submit_attempts, callbacks, alt, threads;
static int detaches, claims, releases, attaches;
static struct libusb_transfer *pending[2];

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

void *__wrap_realloc(void *old, size_t n) {
  CHECK(n);
  if (refuse(&fail_alloc)) {
    if (expected_refusal) {
      CHECK(old == expected_refusal);
      expected_refusal = NULL;
    }
    return NULL;
  }
  if (!old)
    ++buffers;
  return __real_realloc(old, n);
}

void *__wrap_calloc(size_t n, size_t size) {
  void *p = __real_calloc(n, size);
  CHECK(p);
  ++buffers;
  return p;
}

void __wrap_free(void *p) {
  for (size_t i = 0; i < live; ++i) {
    if (extents[i].ptr == p) {
      extents[i] = extents[--live];
      break;
    }
  }
  if (p)
    --buffers;
  __real_free(p);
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

int __wrap_libusb_control_transfer(libusb_device_handle *h, uint8_t type,
    uint8_t request, uint16_t value, uint16_t index, unsigned char *data,
    uint16_t length, unsigned int timeout) {
  CHECK(request == UVC_SET_CUR && value == (UVC_VS_COMMIT_CONTROL << 8));
  CHECK(h == dev.usb_devh && type == 0x21 && index == ctrl.bInterfaceNumber);
  CHECK(length == 26 && data[2] == ctrl.bFormatIndex && !timeout);
  if (track_resize && dev.streams) {
    CHECK(live == 6 && (uint32_t)DW_TO_INT(data + 18) == 2 * ctrl.dwMaxVideoFrameSize);
    ++resize_attempts;
    if (refuse(&reject_commit))
      return LIBUSB_ERROR_IO;
  }
  return length;
}

int __wrap_libusb_set_interface_alt_setting(libusb_device_handle *h, int i, int a) {
  CHECK(h == dev.usb_devh && i == ctrl.bInterfaceNumber);
  alt = a;
  return 0;
}

int __wrap_libusb_detach_kernel_driver(libusb_device_handle *h, int i) {
  CHECK(h == dev.usb_devh && i == ctrl.bInterfaceNumber);
  ++detaches;
  return 0;
}

int __wrap_libusb_claim_interface(libusb_device_handle *h, int i) {
  CHECK(h == dev.usb_devh && i == ctrl.bInterfaceNumber);
  ++claims;
  return 0;
}

int __wrap_libusb_release_interface(libusb_device_handle *h, int i) {
  CHECK(h == dev.usb_devh && i == ctrl.bInterfaceNumber && !transfers && !threads);
  ++releases;
  return 0;
}

int __wrap_libusb_attach_kernel_driver(libusb_device_handle *h, int i) {
  CHECK(h == dev.usb_devh && i == ctrl.bInterfaceNumber && !dev.claimed);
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
  CHECK(t && t->buffer && t->length > 0 && submits < 2);
  CHECK(t == dev.streams->transfers[submits]);
  ++submit_attempts;
  if (refuse(&fail_submit))
    return LIBUSB_ERROR_IO;
  pending[submits++] = t;
  return 0;
}

static uvc_stream_handle_t *open_stream(void) {
  uvc_stream_handle_t *s = NULL;
  dev.claimed = 1;
  CHECK(uvc_stream_open_ctrl(&dev, &s, &ctrl) == UVC_SUCCESS && s);
  return s;
}

static void close_stream(uvc_stream_handle_t *s) {
  for (int i = 0; i < submits; ++i) {
    struct libusb_transfer *t = pending[i];
    pending[i] = NULL;
    t->status = LIBUSB_TRANSFER_CANCELLED;
    t->callback(t);
  }
  submits = 0;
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
static int waits;
int __wrap_pthread_cond_wait(pthread_cond_t *c, pthread_mutex_t *m) {
  if (!waiting)
    return __real_pthread_cond_wait(c, m);
  CHECK(c == &waiting->cb_cond && ++waits <= (replay ? 7 : 2));
  CHECK(!pthread_mutex_unlock(m));
  if (replay)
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
  CHECK(frame->data_bytes == 5 && !memcmp(frame->data, "\2\2\2\2\2", 5));
  CHECK(frame->metadata_bytes == 2 && !memcmp(frame->metadata, "\14\14", 2));
  s->running = 0;
}

static uvc_frame_t *poll_frame(uvc_stream_handle_t *s, size_t bytes, size_t meta) {
  uvc_frame_t *frame = NULL;
  publish(s, bytes, meta);
  CHECK(uvc_stream_get_frame(s, &frame, -1) == UVC_SUCCESS && frame);
  CHECK(frame->sequence == s->hold_seq && frame->library_owns_data);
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
      {UVC_FRAME_FORMAT_GRAY8, 2, 4}, {UVC_FRAME_FORMAT_GRAY16, 4, 8}
    };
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

int main(int argc, char **argv) {
  struct libusb_endpoint_descriptor ep = {.bEndpointAddress = 0x81, .wMaxPacketSize = 16};
  struct libusb_interface_descriptor alts[2] = {
    {0}, {.bAlternateSetting = 1, .bNumEndpoints = 1, .endpoint = &ep}
  };
  struct libusb_config_descriptor config = {.bNumInterfaces = 1, .interface = &interface};
  uvc_device_info_t info = {.config = &config};
  uvc_streaming_interface_t stream_if = {.parent = &info, .bEndpointAddress = 0x81};
  uvc_format_desc_t format = {.parent = &stream_if, .bFormatIndex = 1,
    .guidFormat = {'H','2','6','4',0,0,0x10,0,0x80,0,0,0xaa,0,0x38,0x9b,0x71}};
  uvc_frame_desc_t frame = {.parent = &format, .bFrameIndex = 1, .wWidth = 2, .wHeight = 2};
  interface.altsetting = alts;
  format.frame_descs = &frame;
  stream_if.format_descs = &format;
  info.stream_ifs = &stream_if;
  dev.info = &info;
  dev.transfer_buffer_count = 2;
  CHECK(argc == 3 && !strcmp(argv[1], "--case"));
  const char *name = argv[2];
  case_name = name;
  if (!strcmp(name, "raw") || !strcmp(name, "compressed") || !strcmp(name, "metadata") ||
      !strcmp(name, "image") || !strcmp(name, "wait_image") ||
      !strcmp(name, "meta_failure") || !strcmp(name, "callback"))
    delivery(name);
  else
    startup(name);
  printf("PASS %s: buffers=%d transfers=%d callbacks=%d waits=%d threads=%d\n",
         name, buffers, transfers, callbacks, waits, threads);
  return EXIT_SUCCESS;
}
