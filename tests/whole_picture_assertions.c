/* Cameras that send more than they state, and cameras that don't. Each case builds
 * the bytes a camera puts on the wire, cuts them into the library's own requests
 * the way USB does, and polls after every request. Every frame that comes out must
 * be byte for byte one picture that the camera sent, in order. */
#include <pthread.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
#include "libuvc/libuvc.h"
#include "libuvc/libuvc_internal.h"

static const char *case_name = "setup";
static char during[128];
#define CHECK(expr) do { \
  if (!(expr)) { \
    fprintf(stderr, "%s: CHECK failed at line %d: %s (%s)\n", case_name, __LINE__, #expr, during); \
    exit(EXIT_FAILURE); \
  } \
} while (0)

enum { EOH = UVC_STREAM_EOH, EOF_ = UVC_STREAM_EOF, ERR = UVC_STREAM_ERR };
typedef enum libusb_transfer_status status_t;
static const status_t DONE = LIBUSB_TRANSFER_COMPLETED;

/* ===== The device ===== */

static struct libusb_endpoint_descriptor endpoint = {
  .bEndpointAddress = 0x81, .bmAttributes = LIBUSB_TRANSFER_TYPE_BULK, .wMaxPacketSize = 512};
static struct libusb_endpoint_descriptor iso_endpoint = {
  .bEndpointAddress = 0x81, .bmAttributes = LIBUSB_TRANSFER_TYPE_ISOCHRONOUS, .wMaxPacketSize = 1024};
static struct libusb_interface_descriptor alts[2] = {
  {.bNumEndpoints = 1, .endpoint = &endpoint},
  {.bAlternateSetting = 1, .bNumEndpoints = 1, .endpoint = &iso_endpoint}};
static struct libusb_interface interface = {.altsetting = alts, .num_altsetting = 1};
static struct libusb_config_descriptor config = {.bNumInterfaces = 1, .interface = &interface};
static uvc_device_info_t info = {.config = &config};
static uvc_streaming_interface_t stream_if = {.parent = &info, .bEndpointAddress = 0x81};
static uvc_format_desc_t format = {.parent = &stream_if, .bFormatIndex = 1};
static uvc_frame_desc_t frame = {.parent = &format, .bFrameIndex = 1, .wWidth = 64, .wHeight = 64};
static uvc_device_handle_t dev = {.info = &info, .transfer_buffer_count = 4};
static uvc_stream_ctrl_t ctrl = {.bFormatIndex = 1, .bFrameIndex = 1};
static uvc_stream_handle_t *stream;

/* Requests in flight, oldest first. */
static struct libusb_transfer *flight[LIBUVC_NUM_TRANSFER_BUFS];
static int in_flight;

int __wrap_libusb_submit_transfer(struct libusb_transfer *t) {
  flight[in_flight++] = t;
  return 0;
}

static struct libusb_transfer *oldest(void) {
  CHECK(in_flight);
  struct libusb_transfer *t = flight[0];
  memmove(flight, flight + 1, --in_flight * sizeof(flight[0]));
  return t;
}

/* A stop cancels every request; they end while it waits. stop_with is what the
 * oldest one had received. */
static struct { const uint8_t *b; size_t n; } stop_with;
int __wrap_libusb_cancel_transfer(struct libusb_transfer *t) {
  (void)t;
  return 0;
}
int __wrap_pthread_cond_timedwait(pthread_cond_t *c, pthread_mutex_t *m, const struct timespec *limit) {
  (void)c;
  (void)limit;
  pthread_mutex_unlock(m);
  while (in_flight) {
    struct libusb_transfer *t = oldest();
    t->status = LIBUSB_TRANSFER_CANCELLED;
    t->actual_length = stop_with.n;
    if (stop_with.n)
      memcpy(t->buffer, stop_with.b, stop_with.n);
    stop_with.n = 0;
    t->callback(t);
  }
  pthread_mutex_lock(m);
  return 0;
}

int __wrap_libusb_control_transfer(libusb_device_handle *h, uint8_t type, uint8_t request,
                                   uint16_t value, uint16_t index, unsigned char *data,
                                   uint16_t length, unsigned int timeout) {
  (void)h; (void)type; (void)request; (void)value; (void)index; (void)data; (void)timeout;
  return length;
}
int __wrap_libusb_claim_interface(libusb_device_handle *h, int i) { (void)h; (void)i; return 0; }
int __wrap_libusb_release_interface(libusb_device_handle *h, int i) { (void)h; (void)i; return 0; }
int __wrap_libusb_detach_kernel_driver(libusb_device_handle *h, int i) { (void)h; (void)i; return 0; }
int __wrap_libusb_attach_kernel_driver(libusb_device_handle *h, int i) { (void)h; (void)i; return 0; }
int __wrap_libusb_set_interface_alt_setting(libusb_device_handle *h, int i, int a) {
  (void)h; (void)i; (void)a;
  return 0;
}
int __wrap_libusb_get_ss_endpoint_companion_descriptor(
    libusb_context *c, const struct libusb_endpoint_descriptor *e,
    struct libusb_ss_endpoint_companion_descriptor **companion) {
  (void)c; (void)e; (void)companion;
  return LIBUSB_ERROR_NOT_FOUND;
}

static void set_format(enum uvc_frame_format f) {
  static const uint8_t tail[] = {0, 0, 0x10, 0, 0x80, 0, 0, 0xaa, 0, 0x38, 0x9b, 0x71};
  memcpy(format.guidFormat, f == UVC_FRAME_FORMAT_MJPEG ? "MJPG" : f == UVC_FRAME_FORMAT_H265 ? "H265" :
         f == UVC_FRAME_FORMAT_YUYV ? "YUY2" : "H264", 4);
  memcpy(format.guidFormat + 4, tail, sizeof(tail));
  if (f == UVC_FRAME_FORMAT_MJPEG)
    memset(format.guidFormat + 4, 0, sizeof(tail));
}

/* ===== The camera ===== */

enum { PICTURES = 4096 };
static struct { uint8_t *image; size_t n; } sent[PICTURES];
static int pictures, delivered, newest = -1; /* index of the last delivered one */
static unsigned sequence;                    /* its number; 0 after a start */
static uint8_t fid;
static int mjpeg;

static uint32_t random_state = 1;
static uint32_t rnd(uint32_t n) {
  random_state ^= random_state << 13;
  random_state ^= random_state >> 17;
  random_state ^= random_state << 5;
  return random_state % n;
}

/* One wire payload: a 2-byte header and a picture of n bytes that begins as real
 * ones do and is noise after that. The caller owns it. */
static uint8_t *payload(size_t n, uint8_t flags) {
  uint8_t *b = malloc(n + 2);
  CHECK(b && pictures < PICTURES);
  b[0] = 2;
  b[1] = EOH | flags | fid;
  fid ^= UVC_STREAM_FID;
  for (size_t i = 0; i < n; ++i)
    b[2 + i] = rnd(256);
  if (mjpeg)
    memcpy(b + 2, (uint8_t[]){0xff, 0xd8, 0xff, 0xdb}, n < 4 ? n : 4);
  else
    memcpy(b + 2, (uint8_t[]){0, 0, 0, 1, 0x65}, n < 5 ? n : 5);
  sent[pictures].image = malloc(n ? n : 1);
  CHECK(sent[pictures].image);
  memcpy(sent[pictures].image, b + 2, n);
  sent[pictures++].n = n;
  return b;
}

static void judge(const uvc_frame_t *f) {
  int k = newest + 1;
  while (k < pictures && (sent[k].n != f->data_bytes || memcmp(sent[k].image, f->data, sent[k].n)))
    ++k;
  if (k == pictures)
    fprintf(stderr, "frame %u of %zu bytes is no picture the camera sent\n", f->sequence, f->data_bytes);
  CHECK(k < pictures);
  CHECK(f->sequence > sequence);
  /* Whoever decodes H.26x has to know that a picture is missing. Before the first
   * one after a start there is nothing to miss. */
  CHECK(!sequence || k == newest + 1 || f->sequence > sequence + 1);
  sequence = f->sequence;
  newest = k;
  ++delivered;
}

static int polls;
static void poll_all(void) {
  uvc_frame_t *f;
  uvc_error_t result;
  while ((result = uvc_stream_get_frame(stream, &f, -1)) == UVC_SUCCESS && f)
    judge(f);
  CHECK(result == UVC_SUCCESS || result == UVC_ERROR_IO);
  polls = result;
}

static size_t request(void) {
  CHECK(in_flight);
  return flight[0]->length;
}

/* The oldest request ends with n bytes. */
static void complete(status_t status, const uint8_t *b, size_t n) {
  struct libusb_transfer *t = oldest();
  CHECK(n <= (size_t)t->length);
  if (n)
    memcpy(t->buffer, b, n);
  t->status = status;
  t->actual_length = n;
  t->callback(t);
  if (!stream->user_cb)
    poll_all();
}

/* The bytes of one payload from offset `from`: full requests, then a short one. An
 * exact multiple of the packet size needs an empty packet to end. */
static void send_rest(const uint8_t *b, size_t from, size_t n, int empty_packet) {
  while (from < n) {
    size_t take = n - from < request() ? n - from : request();
    complete(DONE, b + from, take);
    from += take;
    if (from == n && take == request() && empty_packet)
      complete(DONE, NULL, 0);
  }
}

static void send_picture(size_t n, uint8_t flags) {
  uint8_t *b = payload(n, flags);
  send_rest(b, 0, n + 2, 1);
  free(b);
}

static void small_pictures(int count) {
  while (count--)
    send_picture(100 + rnd(900), EOF_);
}

static void open_camera(uint32_t frame_size, uint32_t payload_size) {
  ctrl.dwMaxVideoFrameSize = frame_size;
  ctrl.dwMaxPayloadTransferSize = payload_size;
  dev.claimed = 1;
  CHECK(uvc_stream_open_ctrl(&dev, &stream, &ctrl) == UVC_SUCCESS);
}

static void start(uvc_frame_callback_t *callback) {
  sequence = 0;
  CHECK(uvc_stream_start(stream, callback, NULL, 0) == UVC_SUCCESS && in_flight == 4);
}

static void stop(void) {
  CHECK(uvc_stream_stop(stream) == UVC_SUCCESS && !in_flight);
}

static void close_camera(void) {
  uvc_stream_close(stream);
  CHECK(!in_flight && !dev.streams && !dev.has_quarantined_stream);
  while (pictures)
    free(sent[--pictures].image);
  delivered = 0;
  newest = -1;
  fid = 0;
}

/* Every size and packet the matrix runs with. A frame of 64x64 allows 16,384
 * bytes, unless the camera states more. */
static const struct shape { uint32_t frame, payload, request; uint16_t packet; } shapes[] = {
  {4096, 4096, 4096, 512}, {4098, 4096, 4096, 512}, {4096, 4098, 4608, 512},
  {8192, 1024, 1024, 512}, {4096, 4096, 4096, 1024}, {4000, 4000, 4096, 1024},
  {16384, 3072, 3072, 1024}
};
static const enum uvc_frame_format compressed[] = {
  UVC_FRAME_FORMAT_H264, UVC_FRAME_FORMAT_H265, UVC_FRAME_FORMAT_MJPEG
};
static const struct shape *shape;

static void each_camera(void (*run)(void)) {
  for (size_t i = 0; i < sizeof(shapes) / sizeof(shapes[0]); ++i)
    for (int f = 0; f < 3; ++f) {
      shape = &shapes[i];
      snprintf(during, sizeof(during), "frame %u, payload %u, packet %u, format %d",
               shape->frame, shape->payload, shape->packet, compressed[f]);
      endpoint.wMaxPacketSize = shape->packet;
      set_format(compressed[f]);
      mjpeg = compressed[f] == UVC_FRAME_FORMAT_MJPEG;
      open_camera(shape->frame, shape->payload);
      start(NULL);
      run();
      close_camera();
    }
  during[0] = 0;
}

/* After any trouble: small pictures flow again, and a large one is still joined. */
static void recovers(int lost_at_most) {
  int before = pictures, had = delivered;
  small_pictures(4);
  CHECK(newest == pictures - 1);
  CHECK(delivered - had >= pictures - before - lost_at_most);
  int large = delivered;
  for (int i = 0; i < 3; ++i)
    send_picture(shape->request + 700 + rnd(3000), EOF_);
  /* An unclear boundary may cost one more. Never all of them. */
  CHECK(delivered > large);
  small_pictures(3);
  CHECK(newest == pictures - 1);
}

/* ===== The cases ===== */

/* Pictures of every length around the stated sizes, each as one payload. */
static void all_whole(void) {
  small_pictures(3);
  for (int i = 0; i < 120; ++i) {
    send_picture(rnd(2) ? 1 + rnd(16384) : 100 + rnd(400), EOF_);
    CHECK(delivered == pictures && sequence == (unsigned)pictures);
  }
}

/* The payload ends exactly with a request, and then an empty packet says so. */
static void exact_empty(void) {
  small_pictures(1);
  for (int i = 1; i * request() - 2 <= 16384 && i < 5; ++i) {
    send_picture(i * request() - 2, EOF_);
    CHECK(delivered == pictures && sequence == (unsigned)pictures);
    send_picture(300, EOF_);
    CHECK(delivered == pictures && sequence == (unsigned)pictures);
  }
}

/* The same without the empty packet: the next picture has to show it. Both come out
 * of one request, and the client gets both, in order. */
static void exact_no_empty(void) {
  small_pictures(1);
  for (int i = 0; i < 20; ++i) {
    uint8_t *b = payload(request() - 2, EOF_);
    send_rest(b, 0, request(), 0);
    free(b);
    CHECK(delivered == pictures - 1);
    send_picture(300, EOF_);
    CHECK(delivered == pictures && sequence == (unsigned)pictures);
  }
}

/* Pictures padded to the stated size, back to back. After two of them the camera has
 * shown where its payloads end, and nothing waits any more. */
static void padded(void) {
  for (int i = 0; i < 20; ++i) {
    uint8_t *b = payload(request() - 2, EOF_);
    send_rest(b, 0, request(), 0);
    free(b);
    CHECK(delivered == (i < 2 ? pictures - 1 : pictures));
  }
}

/* No end-of-frame flag: a picture ends when the next one begins. */
static void no_eof(void) {
  for (int i = 0; i < 80; ++i) {
    send_picture(rnd(2) ? 1 + rnd(16384) : 100 + rnd(400), 0);
    /* The rest of a picture that looks like the next payload can cost it. */
    CHECK(newest >= pictures - 4);
  }
  send_picture(100, EOF_);
  CHECK(delivered >= pictures - 4 && newest == pictures - 1);
}

/* EOF only on pictures that fit one request, as Linux' own camera side does it. */
static void eof_if_it_fits(void) {
  for (int i = 0; i < 80; ++i) {
    size_t n = rnd(2) ? 1 + rnd(16384) : 100 + rnd(400);
    send_picture(n, n + 2 < request() ? EOF_ : 0);
  }
  send_picture(100, EOF_);
  CHECK(delivered >= pictures - 4 && newest == pictures - 1);
}

/* The camera says a large picture is bad. Its rest goes with it, and nothing else. */
static void error_flag(void) {
  small_pictures(2);
  for (int i = 0; i < 40; ++i) {
    unsigned before = sequence;
    uint8_t *b = payload(shape->request + 500 + rnd(3000), EOF_ | ERR);
    size_t n = sent[pictures - 1].n + 2;
    sent[pictures - 1].n = 0; /* must not come out */
    send_rest(b, 0, n, 1);
    free(b);
    CHECK(sequence == before);
    small_pictures(3);
    CHECK(newest == pictures - 1);
  }
}

/* Every way a request can fail, in every request of a payload. The camera then goes
 * on with the rest, or drops it. */
static void faults(void) {
  static const struct { status_t status; int bytes; } kinds[] = {
    {LIBUSB_TRANSFER_STALL, 0}, {LIBUSB_TRANSFER_STALL, 1},
    {LIBUSB_TRANSFER_TIMED_OUT, 0}, {LIBUSB_TRANSFER_TIMED_OUT, 1},
    {LIBUSB_TRANSFER_OVERFLOW, 0}, {LIBUSB_TRANSFER_OVERFLOW, 1}
  };
  small_pictures(3);
  for (size_t k = 0; k < sizeof(kinds) / sizeof(kinds[0]); ++k)
    for (int at = 0; at < 3; ++at)
      for (int resumes = 0; resumes < 2; ++resumes) {
        /* An empty timeout and no rest leave no trace of the picture. Its requests
         * have no time limit, so only a stop can end one like that. */
        if (kinds[k].status == LIBUSB_TRANSFER_TIMED_OUT && !kinds[k].bytes && !at && !resumes)
          continue;
        snprintf(during, sizeof(during), "status %d, %s, request %d, %s, frame %u, payload %u",
                 kinds[k].status, kinds[k].bytes ? "some bytes" : "no bytes", at,
                 resumes ? "the rest follows" : "the rest is dropped", shape->frame, shape->payload);
        size_t q = request(), n = 4 * q + 300;
        uint8_t *b = payload(n - 2, EOF_);
        sent[pictures - 1].n = 0;
        if (at)
          send_rest(b, 0, at * q, 0);
        /* What had arrived when it failed is gone, whether or not it was counted. */
        size_t gone = 1 + rnd(q - 1);
        complete(kinds[k].status, b, kinds[k].bytes ? gone : 0);
        if (resumes)
          send_rest(b, at * q + gone, n, 1);
        free(b);
        /* The loss is charged to the next picture too, and without the rest the
         * library may take a whole picture for it. */
        recovers(resumes ? 2 : 3);
      }
}

/* A stop inside a large picture, then a start: the camera goes on with the rest. */
static void restart_inside(void) {
  for (int i = 0; i < 60; ++i) {
    small_pictures(1 + rnd(2));
    size_t q = request(), n = 3 * q + 1 + rnd(q - 1), had = rnd(3) * q, cut = rnd(2) ? rnd(q) : 0;
    uint8_t *b = payload(n - 2, EOF_);
    if (had + cut) /* else the stop came before it */
      sent[pictures - 1].n = 0;
    if (had)
      send_rest(b, 0, had, 0);
    stop_with.b = b + had;
    stop_with.n = cut;
    stop();
    start(NULL);
    send_rest(b, had + cut, n, 1);
    free(b);
    recovers(2);
  }
}

/* The same, but the camera has forgotten the old picture. */
static void restart_fresh(void) {
  for (int i = 0; i < 40; ++i) {
    small_pictures(2);
    size_t q = request();
    uint8_t *b = payload(3 * q, EOF_);
    sent[pictures - 1].n = 0;
    send_rest(b, 0, q, 0);
    free(b);
    stop();
    start(NULL);
    if (rnd(2))
      fid ^= UVC_STREAM_FID;
    int had = delivered;
    small_pictures(1);
    CHECK(delivered == had + 1); /* costs nothing */
    recovers(0);
  }
}

/* The last program died: a new stream first gets the rest of an old payload. */
static void leftover_at_start(void) {
  for (int i = 0; i < 400; ++i) {
    size_t n = 21 + rnd(3 * request()); /* Less can't be told from a tiny picture. */
    uint8_t *b = malloc(n);
    CHECK(b);
    for (size_t j = 0; j < n; ++j)
      b[j] = rnd(256);
    if (n > 100 && i % 4 == 0) { /* It looks like a good header, but begins no picture. */
      b[0] = 2;
      b[1] = EOH | EOF_ | rnd(2);
      b[2] = 0x37;
    }
    close_camera();
    open_camera(shape->frame, shape->payload);
    start(NULL);
    send_rest(b, 0, n, 1);
    free(b);
    CHECK(!delivered);
    small_pictures(3);
    CHECK(delivered >= 2 && newest == pictures - 1);
  }
}

/* The rest of a picture looks as much like a new payload as it can without being one:
 * the same length and flags, the other frame ID, but no start code after it. Also a
 * header with a start code whose flags don't fit. Neither may ever come out cut. */
static void lookalikes(void) {
  small_pictures(3);
  for (int i = 0; i < 60; ++i) {
    size_t q = request(), n = 2 * q + 200;
    if (i % 3 == 2)
      send_picture(q + 50 + rnd(500), EOF_); /* the camera has shown that it goes on */
    uint8_t *b = payload(n - 2, EOF_);
    uint8_t *rest = b + q;
    rest[0] = i & 1 ? 40 : 2;
    rest[1] = i & 1 ? 0x21 : b[1] ^ UVC_STREAM_FID;
    memcpy(rest + rest[0], i & 1 ? "\0\0\0\1\x65" : "\x37\x11\x22\x33\x44", 5);
    memcpy(sent[pictures - 1].image + q - 2, rest, 50);
    send_rest(b, 0, n, 1);
    free(b);
    small_pictures(3);
    CHECK(newest == pictures - 1);
  }
}

/* Stated limits are no limits, four bytes per pixel are. Past that a picture goes as
 * a whole, takes one number and doesn't harm the next. */
static void ceiling(void) {
  size_t most = shape->frame > 16384 ? shape->frame : 16384;
  small_pictures(3);
  for (int i = 0; i < 6; ++i) {
    send_picture(most - i, EOF_);
    CHECK(delivered == pictures);
  }
  for (int i = 1; i < 6; ++i) {
    int had = delivered;
    unsigned before = sequence;
    send_picture(most + i * i * 300 - 299, EOF_);
    CHECK(delivered == had && polls == UVC_SUCCESS);
    sent[pictures - 1].n = 0;
    small_pictures(1);
    CHECK(delivered == had + 1 && sequence == before + 2);
  }
}

/* A payload that never ends takes no more memory than the ceiling, and the stream is
 * reported lost. Once it ends, pictures flow again. */
static void endless(void) {
  static const uint8_t noise[8192] = {0x37};
  small_pictures(3);
  uint8_t *b = payload(request() - 2, EOF_);
  sent[pictures - 1].n = 0;
  complete(DONE, b, request());
  free(b);
  int reported = 0;
  for (int i = 0; i < 400; ++i) {
    complete(DONE, noise, request());
    reported |= polls == UVC_ERROR_IO;
  }
  CHECK(reported);
  complete(DONE, noise, 7);
  small_pictures(2);
  CHECK(newest == pictures - 1);
}

/* A camera that keeps its stated size: 15,360 bytes a payload with no short packet
 * between them, as the MS2130 HDMI stick sends them, and a short one at the end of
 * most pictures. Each picture comes out of the request that ends it. */
static void split_pictures(void) {
  static uint8_t unit[15360];
  frame.wWidth = 1920;
  frame.wHeight = 1080;
  for (int f = 0; f < 3; ++f)
    for (int eof = 1; eof >= 0; --eof) {
      endpoint.wMaxPacketSize = 512;
      set_format(compressed[f]);
      mjpeg = compressed[f] == UVC_FRAME_FORMAT_MJPEG;
      open_camera(4147200, sizeof(unit));
      start(NULL);
      CHECK(request() == sizeof(unit));
      for (int i = 0; i < 60; ++i) {
        /* Every fifth ends in a full payload. */
        size_t n = i % 5 == 4 ? 15358 * (1 + rnd(6)) : 15359 + rnd(90000);
        uint8_t *b = payload(n, 0);
        for (size_t at = 0; at < n; at += 15358) {
          size_t take = n - at < 15358 ? n - at : 15358;
          unit[0] = 2;
          unit[1] = b[1] | (eof && at + take == n ? EOF_ : 0);
          memcpy(unit + 2, b + 2 + at, take);
          CHECK(delivered == pictures - 1 - (!eof && !at && i));
          complete(DONE, unit, take + 2);
        }
        free(b);
        CHECK(delivered == pictures - !eof);
      }
      close_camera();
    }
  frame.wWidth = frame.wHeight = 64;
}

/* An old camera with other headers for the first payload of a picture than for the rest,
 * and with a length that changes. It splits its pictures, and nothing may be lost once
 * it has shown its headers. */
static void changing_headers(void) {
  static uint8_t unit[1024];
  set_format(UVC_FRAME_FORMAT_H264);
  mjpeg = 0;
  open_camera(8192, sizeof(unit));
  start(NULL);
  for (int i = 0; i < 40; ++i) {
    size_t n = 5000;
    uint8_t *b = payload(n, 0);
    for (size_t at = 0, j = 0, take; at < n; at += take, ++j) {
      size_t header = j == 0 ? 12 : j == 1 ? 2 : 16;
      take = n - at < sizeof(unit) - header ? n - at : sizeof(unit) - header;
      memset(unit, 0, header);
      unit[0] = header;
      unit[1] = b[1] | (header == 2 ? 0 : UVC_STREAM_PTS | UVC_STREAM_SCR) |
                (at + take == n ? EOF_ : 0);
      memcpy(unit + header, b + 2 + at, take);
      complete(DONE, unit, take + header);
    }
    free(b);
    CHECK(delivered == pictures);
  }
  close_camera();
}

/* What the library asks USB for. Only compressed bulk requests change: whole packets,
 * so that a payload that goes on can't overflow, and no time limit. */
static void requests(void) {
  static const struct { uint32_t frame, payload, length; uint16_t packet; } rows[] = {
    {622080, 622080, 622592, 1024}, {622080, 622080, 622080, 512}, {276480, 276480, 276480, 1024},
    {1000, 1000, 1024, 512}, {1000, 512, 512, 512}, {4147200, 15360, 15360, 1024}
  };
  for (size_t i = 0; i < sizeof(rows) / sizeof(rows[0]); ++i)
    for (int raw = 0; raw < 2; ++raw) {
      endpoint.wMaxPacketSize = rows[i].packet;
      set_format(raw ? UVC_FRAME_FORMAT_YUYV : UVC_FRAME_FORMAT_H264);
      open_camera(rows[i].frame, rows[i].payload);
      start(NULL);
      CHECK(request() == (raw ? rows[i].payload : rows[i].length));
      CHECK(flight[0]->timeout == (raw ? 5000 : 0));
      close_camera();
    }
}

/* Raw pictures have a known size: a full request ends a payload at once, as ever, and
 * a picture never grows past the stated size. */
static void raw_unchanged(void) {
  static uint8_t unit[4096];
  uvc_frame_t *f;
  set_format(UVC_FRAME_FORMAT_YUYV);
  open_camera(8192, sizeof(unit));
  start(NULL);
  for (unsigned i = 1; i <= 20; ++i) {
    memset(unit, i, sizeof(unit));
    unit[0] = 2;
    unit[1] = EOH | (i & 1);
    struct libusb_transfer *t;
    for (int j = 0; j < 3; ++j) { /* 12,282 bytes: 8,192 fit */
      if (j == 2)
        unit[1] |= EOF_;
      t = oldest();
      memcpy(t->buffer, unit, sizeof(unit));
      t->status = DONE;
      t->actual_length = sizeof(unit);
      t->callback(t);
      CHECK(uvc_stream_get_frame(stream, &f, -1) == UVC_SUCCESS);
      if (j == 2) {
        CHECK(f && f->data_bytes == 8192 && f->sequence == i);
        CHECK(((uint8_t *)f->data)[4089] == i);
      } else {
        CHECK(!f);
      }
    }
  }
  close_camera();
}

/* Isochronous packets are payloads of their own and are never joined: a packet without
 * a header is lost, whatever came before it. */
static void iso_unchanged(void) {
  uvc_frame_t *f;
  interface.num_altsetting = 2;
  set_format(UVC_FRAME_FORMAT_H264);
  open_camera(4096, 1024);
  start(NULL);
  for (unsigned i = 1; i <= 10; ++i) {
    struct libusb_transfer *t = oldest();
    CHECK(t->num_iso_packets == 4 && t->timeout == 5000);
    int spoiled = i % 2 == 0;
    for (int p = 0; p < 4; ++p) {
      uint8_t *b = libusb_get_iso_packet_buffer_simple(t, p);
      memset(b, spoiled && p == 2 ? 0 : i, 1024);
      if (!spoiled || p != 2) {
        b[0] = 2;
        b[1] = EOH | (i & 1) | (p == 3 ? EOF_ : 0);
      }
      t->iso_packet_desc[p].status = DONE;
      t->iso_packet_desc[p].actual_length = 1024;
    }
    t->status = DONE;
    t->callback(t);
    CHECK(uvc_stream_get_frame(stream, &f, -1) == UVC_SUCCESS && (f == NULL) == spoiled);
    if (f)
      CHECK(f->sequence == i && f->data_bytes == 4 * 1022);
  }
  close_camera();
  interface.num_altsetting = 1;
}

/* The camera goes in the middle of a large picture: nothing of it comes out, the
 * stream is reported lost, and closing it frees everything. */
static void unplugged(void) {
  small_pictures(3);
  uint8_t *b = payload(3 * request(), EOF_);
  sent[pictures - 1].n = 0;
  send_rest(b, 0, 2 * request(), 0);
  free(b);
  int had = delivered;
  while (in_flight) {
    struct libusb_transfer *t = oldest();
    t->status = LIBUSB_TRANSFER_NO_DEVICE;
    t->actual_length = 0;
    t->callback(t);
    poll_all();
  }
  CHECK(delivered == had && polls == UVC_ERROR_IO);
}

/* Everything at once, for every camera: any length, with and without EOF, any fault
 * anywhere, restarts. Only whole pictures come out, and they keep coming. */
static void storm(void) {
  for (int i = 0; i < 500; ++i) {
    uint8_t *b = payload(rnd(3) ? 1 + rnd(16384) : 100 + rnd(400), rnd(8) ? EOF_ : 0);
    size_t n = sent[pictures - 1].n + 2, at = 0;
    while (at < n) {
      size_t q = request(), take = n - at < q ? n - at : q, r = rnd(40), gone;
      if (r < 4) {
        static const status_t status[] = {LIBUSB_TRANSFER_STALL, LIBUSB_TRANSFER_OVERFLOW,
                                          LIBUSB_TRANSFER_TIMED_OUT, LIBUSB_TRANSFER_TIMED_OUT};
        /* Bytes that a failed request doesn't report are lost all the same. A whole
         * payload can't go that way: the request would have completed with it. */
        gone = 1 + rnd(take > 1 ? take - 1 : 1);
        complete(status[r], b + at, r == 2 ? gone : 0);
        at += gone;
      } else {
        complete(DONE, b + at, take);
        at += take;
        if (at == n && take == q)
          complete(DONE, NULL, 0);
      }
    }
    free(b);
    if (!rnd(25)) {
      stop();
      if (rnd(2))
        fid ^= UVC_STREAM_FID;
      start(NULL);
    }
  }
  small_pictures(5);
  CHECK(newest == pictures - 1);
  CHECK(delivered > pictures / 4);
}

/* ===== The callback client ===== */

static pthread_mutex_t got_mutex = PTHREAD_MUTEX_INITIALIZER;
static pthread_cond_t got_cond = PTHREAD_COND_INITIALIZER;
int __real_pthread_cond_timedwait(pthread_cond_t *, pthread_mutex_t *, const struct timespec *);

static void on_frame(uvc_frame_t *f, void *arg) {
  (void)arg;
  pthread_mutex_lock(&got_mutex);
  judge(f);
  pthread_cond_signal(&got_cond);
  pthread_mutex_unlock(&got_mutex);
}

/* One request ends two pictures. The callback gets both, however late its thread runs. */
static void callback_gets_both(void) {
  set_format(UVC_FRAME_FORMAT_H264);
  mjpeg = 0;
  open_camera(4096, 4096);
  start(on_frame);
  for (int i = 1; i <= 200; ++i) {
    uint8_t *full = payload(4094, EOF_), *next = payload(300, EOF_);
    complete(DONE, full, 4096);
    complete(DONE, next, 302);
    struct timespec limit;
    clock_gettime(CLOCK_REALTIME, &limit);
    limit.tv_sec += 10;
    pthread_mutex_lock(&got_mutex);
    while (delivered < 2 * i)
      CHECK(!__real_pthread_cond_timedwait(&got_cond, &got_mutex, &limit));
    pthread_mutex_unlock(&got_mutex);
    free(full);
    free(next);
  }
  close_camera();
}

/* The hard limit, whatever size the camera claims. 65,535 x 65,535 pixels would allow
 * 16 GB. */
static void hard_ceiling(void) {
  enum { MIB = 1024 * 1024 };
  uint8_t *b = calloc(1, 8 * MIB);
  CHECK(b);
  frame.wWidth = frame.wHeight = 65535;
  set_format(UVC_FRAME_FORMAT_H264);
  open_camera(8 * MIB, 8 * MIB);
  dev.transfer_buffer_count = 4;
  start(NULL);
  small_pictures(1);
  memcpy(b, (uint8_t[]){2, EOH | EOF_ | fid, 0, 0, 0, 1, 0x65}, 7);
  complete(DONE, b, 8 * MIB);
  memset(b, 0, 8);
  for (int i = 1; i < 17; ++i)
    complete(DONE, b, 8 * MIB);
  complete(DONE, b, 9);
  fid ^= UVC_STREAM_FID;
  CHECK(delivered == 1);
  small_pictures(1);
  CHECK(delivered == 2 && sequence == 3);
  close_camera();
  frame.wWidth = frame.wHeight = 64;
  free(b);
}

static const struct {
  const char *name;
  void (*matrix)(void); /* runs once per camera and format */
  void (*single)(void);
} cases[] = {
  {"all_whole", all_whole, NULL},
  {"exact_empty", exact_empty, NULL},
  {"exact_no_empty", exact_no_empty, NULL},
  {"padded", padded, NULL},
  {"no_eof", no_eof, NULL},
  {"eof_if_it_fits", eof_if_it_fits, NULL},
  {"error_flag", error_flag, NULL},
  {"faults", faults, NULL},
  {"restart_inside", restart_inside, NULL},
  {"restart_fresh", restart_fresh, NULL},
  {"leftover_at_start", leftover_at_start, NULL},
  {"lookalikes", lookalikes, NULL},
  {"ceiling", ceiling, NULL},
  {"endless", endless, NULL},
  {"unplugged", unplugged, NULL},
  {"storm", storm, NULL},
  {"split_pictures", NULL, split_pictures},
  {"changing_headers", NULL, changing_headers},
  {"requests", NULL, requests},
  {"raw_unchanged", NULL, raw_unchanged},
  {"iso_unchanged", NULL, iso_unchanged},
  {"callback_gets_both", NULL, callback_gets_both},
  {"hard_ceiling", NULL, hard_ceiling}
};

int main(int argc, char **argv) {
  format.frame_descs = &frame;
  stream_if.format_descs = &format;
  info.stream_ifs = &stream_if;
  CHECK(argc == 3 && !strcmp(argv[1], "--case"));
  case_name = argv[2];
  for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
    if (strcmp(cases[i].name, case_name))
      continue;
    if (cases[i].matrix)
      each_camera(cases[i].matrix);
    else
      cases[i].single();
    printf("PASS %s\n", case_name);
    return EXIT_SUCCESS;
  }
  fprintf(stderr, "unknown case %s\n", case_name);
  return EXIT_FAILURE;
}
