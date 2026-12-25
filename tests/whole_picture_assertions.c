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
static char during[160];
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
int __wrap_libusb_clear_halt(libusb_device_handle *h, unsigned char e) { (void)h; (void)e; return 0; }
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

static unsigned seed = 1, seeds = 10; /* Every random case runs once with each. */
static uint32_t random_state = 1;
static uint32_t rnd(uint32_t n) {
  random_state ^= random_state << 13;
  random_state ^= random_state >> 17;
  random_state ^= random_state << 5;
  return random_state % n;
}

/* Where a packet begins, the data of a picture can look like a header by chance. That can
 * cost the picture, and with a fault in the library a damaged one comes out. This edits the
 * data so that it never does, and so it hides such faults too. Only a case that counts on
 * every picture sets it, and the same must also run on unedited noise. */
static int no_chance;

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
  for (size_t at = endpoint.wMaxPacketSize; no_chance && at < n + 2; at += endpoint.wMaxPacketSize) {
    b[at] = 0x55;
    if (at <= n)
      b[at + 1] = 0; /* no EOH */
  }
  sent[pictures].image = malloc(n ? n : 1);
  CHECK(sent[pictures].image);
  memcpy(sent[pictures].image, b + 2, n);
  sent[pictures++].n = n;
  return b;
}

/* Whole pictures can go in a request that reports no byte. Nobody sees that. */
static int hidden_gaps;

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
  CHECK(hidden_gaps || !sequence || k == newest + 1 || f->sequence > sequence + 1);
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
  int before = no_chance;
  no_chance = 1; /* Cases count on these. */
  while (count--)
    send_picture(100 + rnd(900), EOF_);
  no_chance = before;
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
  fid = no_chance = 0;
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
      snprintf(during, sizeof(during), "seed %u, frame %u, payload %u, packet %u, format %d",
               seed, shape->frame, shape->payload, shape->packet, compressed[f]);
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

/* Pictures of every length around the stated sizes, each as one payload. Every one comes
 * out of the request that ends it. */
static void all_whole(void) {
  no_chance = 1;
  small_pictures(3);
  for (int i = 0; i < 120; ++i) {
    send_picture(rnd(2) ? 1 + rnd(16384) : 100 + rnd(400), EOF_);
    CHECK(delivered == pictures && sequence == (unsigned)pictures);
  }
}

/* The same with pure noise. Now a few may go, but each comes out at once or never. */
static void all_whole_noise(void) {
  small_pictures(3);
  for (int i = 0; i < 120; ++i) {
    int had = delivered;
    send_picture(rnd(2) ? 1 + rnd(16384) : 100 + rnd(400), EOF_);
    CHECK(newest == pictures - 1 || delivered == had);
  }
  CHECK(delivered >= pictures - 3);
}

/* The payload ends exactly with a request, and then an empty packet says so. */
static void exact_empty(void) {
  no_chance = 1;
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

/* Pictures padded to the stated size, back to back. Each waits for the next one, however
 * many came before: the camera can always go past the size later, and then it does. */
static void padded(void) {
  no_chance = 1;
  for (int i = 0; i < 40; ++i) {
    uint8_t *b = payload(request() - 2, EOF_);
    send_rest(b, 0, request(), 0);
    free(b);
    CHECK(delivered == pictures - 1);
    if (i % 10 == 9) {
      send_picture(request() + 1 + rnd(3000), EOF_);
      CHECK(delivered == pictures);
    }
  }
}

/* No end-of-frame flag: a picture ends when the next one begins. Without the flag more
 * than one large picture in twenty is unclear, until one of them is joined. After that
 * it is one in thousands. So this many losses don't happen by chance. */
enum { UNCLEAR_AT_FIRST = 10 };
static void no_eof(void) {
  for (int i = 0; i < 80; ++i) {
    send_picture(rnd(2) ? 1 + rnd(16384) : 100 + rnd(400), 0);
    CHECK(newest >= pictures - UNCLEAR_AT_FIRST);
  }
  send_picture(100, EOF_);
  CHECK(delivered >= pictures - UNCLEAR_AT_FIRST && newest == pictures - 1);
}

/* EOF only on pictures that fit one request, as Linux' own camera side does it. */
static void eof_if_it_fits(void) {
  for (int i = 0; i < 80; ++i) {
    size_t n = rnd(2) ? 1 + rnd(16384) : 100 + rnd(400);
    send_picture(n, n + 2 < request() ? EOF_ : 0);
  }
  send_picture(100, EOF_);
  CHECK(delivered >= pictures - UNCLEAR_AT_FIRST && newest == pictures - 1);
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
        snprintf(during, sizeof(during), "seed %u, status %d, %s, request %d, %s, frame %u, payload %u",
                 seed, kinds[k].status, kinds[k].bytes ? "some bytes" : "no bytes", at,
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
  for (int i = 0; i < 30; ++i) {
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
  /* The rest is as short as a tiny picture and reads as one, with both frame IDs. */
  for (int i = 0; i < 10; ++i) {
    small_pictures(2);
    size_t q = request(), n = q + 2 + i / 2;
    uint8_t *b = payload(n - 2, EOF_);
    sent[pictures - 1].n = 0;
    b[q] = 2;
    b[q + 1] = b[1] ^ (i & 1);
    send_rest(b, 0, q, 0);
    stop();
    start(NULL);
    send_rest(b, q, n, 1);
    free(b);
    recovers(2);
  }
}

/* The same, but the camera has forgotten the old picture. */
static void restart_fresh(void) {
  for (int i = 0; i < 20; ++i) {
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
  for (int i = 0; i < 100; ++i) {
    size_t n = 18 + rnd(3 * request()); /* Less can read as a header and a tiny picture. */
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
  static long came, went;
  size_t most = shape->frame > 16384 ? shape->frame : 16384;
  /* First every picture counts. Then the same on unedited noise, which may cost a few. */
  for (int edited = 1; edited >= 0; --edited) {
    no_chance = edited;
    small_pictures(3);
    for (int i = 0; i < 6; ++i) {
      int had = delivered;
      send_picture(most - i, EOF_);
      CHECK(!edited || delivered == had + 1);
      came += delivered - had;
      ++went;
    }
    small_pictures(1);
    for (int i = 1; i < 6; ++i) {
      int had = delivered;
      unsigned before = sequence;
      send_picture(most + i * i * 300 - 299, EOF_);
      CHECK(delivered == had && polls == UVC_SUCCESS);
      sent[pictures - 1].n = 0;
      small_pictures(1);
      CHECK(delivered == had + 1 && (!edited || sequence == before + 2));
    }
  }
  CHECK(went < 1000 || 100 * came >= 97 * went); /* a rate over all cameras so far */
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
 * most pictures. Each picture comes out of the request that ends it, or of the next one
 * if it has no EOF or ends in a full payload. One can go: the first that is split, if it
 * has two payloads and no time stamp. Nothing tells it from the picture in
 * one_look_alike(). */
static void split_pictures(void) {
  static uint8_t unit[15360];
  frame.wWidth = 1920;
  frame.wHeight = 1080;
  for (int f = 0; f < 3; ++f)
    for (int mode = 0; mode < 4; ++mode) {
      int eof = !(mode & 1), header = mode & 2 ? 6 : 2; /* 6: with a time stamp */
      size_t room = sizeof(unit) - header;
      snprintf(during, sizeof(during), "seed %u, format %d, mode %d", seed, compressed[f], mode);
      endpoint.wMaxPacketSize = 512;
      set_format(compressed[f]);
      mjpeg = compressed[f] == UVC_FRAME_FORMAT_MJPEG;
      open_camera(4147200, sizeof(unit));
      start(NULL);
      CHECK(request() == sizeof(unit));
      for (int i = 0, waits = 0, gone = 0; i < 30; ++i) {
        /* Every fifth ends in a full payload. */
        size_t n = i % 5 == 4 ? room * (1 + rnd(6)) : room + 1 + rnd(90000);
        uint8_t *b = payload(n, 0);
        for (size_t at = 0; at < n; at += room) {
          size_t take = n - at < room ? n - at : room;
          unit[0] = header;
          unit[1] = b[1] | (eof && at + take == n ? EOF_ : 0) | (header == 6 ? UVC_STREAM_PTS : 0);
          if (header == 6)
            memset(unit + 2, i + 1, 4);
          memcpy(unit + header, b + 2 + at, take);
          CHECK(delivered == pictures - 1 - gone - (waits && !at));
          complete(DONE, unit, take + header);
        }
        free(b);
        gone += !i && header == 2 && n <= 2 * room;
        waits = !(gone && !i) && (!eof || n % room == 0);
        CHECK(delivered == pictures - gone - waits);
      }
      close_camera();
    }
  during[0] = 0;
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
  for (int i = 0; i < 200; ++i) {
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
  /* How many come out is a rate, over all cameras so far. */
  static long came, went;
  came += delivered;
  went += pictures;
  CHECK(went < 4000 || 3 * came > went);
}

/* The rest of a picture reads as a new one: a header whose flags all fit, with the other
 * frame ID and a start code behind it, but of a length this camera has never used. It is
 * no proof, not even when it comes again. */
static void other_header_length(void) {
  small_pictures(3);
  for (int i = 0; i < 40; ++i) {
    size_t q = request(), n = 2 * q + 200;
    uint8_t *b = payload(n - 2, EOF_), *rest = b + q;
    rest[0] = i & 1 ? 14 : 3;
    rest[1] = b[1] ^ UVC_STREAM_FID;
    memcpy(rest + rest[0], mjpeg ? "\xff\xd8\xff\xdb\x44" : "\0\0\0\1\x65", 5);
    memcpy(sent[pictures - 1].image + q - 2, rest, 50);
    send_rest(b, 0, n, 1);
    free(b);
    small_pictures(3);
    CHECK(newest == pictures - 1);
  }
}

/* The same inside a request, where a packet begins. A header without EOH, which this camera
 * always sets, and one that is longer than its flags declare are neither used by this camera
 * nor standard. So they are no next payload and don't cost the picture.
 *
 * A standard header does cost it, even one with fields that the camera has never sent. A
 * camera that leaves out the empty packet and begins to send time stamps puts the same bytes
 * there, and then going on would make one picture of two. */
static void other_header_inside(void) {
  small_pictures(3);
  for (int i = 0; i < 60; ++i) {
    static const struct { uint8_t length, changes; int standard; } headers[] = {
      {2, EOH, 0}, {14, UVC_STREAM_PTS | UVC_STREAM_SCR, 0}, {12, UVC_STREAM_PTS | UVC_STREAM_SCR, 1}
    };
    size_t packet = endpoint.wMaxPacketSize;
    uint8_t *b = payload(packet + 100, EOF_), *next = b + packet;
    int had = delivered, standard = headers[i % 3].standard;
    next[0] = headers[i % 3].length;
    next[1] = b[1] ^ (UVC_STREAM_FID | headers[i % 3].changes);
    memcpy(next + next[0], mjpeg ? "\xff\xd8\xff\xdb\x44" : "\0\0\0\1\x65", 5);
    memcpy(sent[pictures - 1].image + packet - 2, next, 50);
    if (standard)
      sent[pictures - 1].n = 0;
    send_rest(b, 0, packet + 102, 1);
    free(b);
    CHECK(delivered == had + !standard);
    small_pictures(1);
    CHECK(newest == pictures - 1);
  }
}

/* A new stream of a camera that leaves out the empty packet. Its first payload ends with a
 * whole packet, so the next picture follows in the same request, and only its header shows
 * it. The two can't be told apart for sure: both go, and never as one. The first payload
 * has a header of h bytes and these flags, the next one of h2 bytes and flags2. */
static void share_request(int again, int past_size, size_t h, uint8_t flags, size_t h2, uint8_t flags2) {
  static uint8_t shared[4096];
  if (again) {
    close_camera();
    open_camera(shape->frame, shape->payload);
    start(NULL);
  }
  size_t packet = endpoint.wMaxPacketSize, q = past_size ? request() : 0, n = 100 + rnd(300);
  uint8_t *b = payload(q + packet - h, EOF_ | flags), *full = calloc(1, q + packet), *next;
  CHECK(full && packet + h2 + n < request());
  full[0] = h;
  full[1] = b[1];
  memcpy(full + h, b + 2, q + packet - h);
  next = payload(n, EOF_ | flags2);
  memcpy(shared, full + q, packet);
  memset(shared + packet, 0, h2);
  shared[packet] = h2;
  shared[packet + 1] = next[1];
  memcpy(shared + packet + h2, next + 2, n);
  sent[0].n = sent[1].n = 0;
  if (past_size)
    complete(DONE, full, q);
  complete(DONE, shared, packet + h2 + n);
  CHECK(!delivered);
  free(full);
  free(b);
  free(next);
  small_pictures(3);
  CHECK(delivered >= 2 && newest == pictures - 1);
}

/* The first payload also goes past the stated size. What the library forgets about headers
 * at this moment must not include that one: a length that its flags don't declare, or time
 * stamps from the first payload on. */
static void shared_request(void) {
  for (int i = 0; i < 20; ++i) {
    size_t h = i & 1 ? 14 : 12;
    uint8_t flags = i & 1 ? 0 : UVC_STREAM_PTS | UVC_STREAM_SCR;
    share_request(i, 1, h, flags, h, flags);
  }
}

/* The second picture has another header than any before it, but a standard one. */
static void changed_header(void) {
  static const struct { uint8_t h, flags, h2, flags2; } changes[] = {
    {2, 0, 12, UVC_STREAM_PTS | UVC_STREAM_SCR}, {12, UVC_STREAM_PTS | UVC_STREAM_SCR, 2, 0},
    {12, UVC_STREAM_PTS | UVC_STREAM_SCR, 6, UVC_STREAM_PTS}, {2, 0, 8, UVC_STREAM_SCR},
    {2, 0, 2, UVC_STREAM_STI}, {14, 0, 2, 0}
  };
  int count = sizeof(changes) / sizeof(changes[0]);
  for (int i = 0; i < 2 * count; ++i)
    share_request(i, i >= count, changes[i % count].h, changes[i % count].flags,
                  changes[i % count].h2, changes[i % count].flags2);
}

/* A request that is only a header, after a full one. A camera that has kept to its size may
 * send that between its pictures, and then the full one is whole. But once a payload went
 * past the size, the last two bytes of one can read the same, and nothing may come out
 * without them. */
static void bare_header(void) {
  no_chance = 1;
  small_pictures(3);
  for (int i = 0; i < 20; ++i) {
    uint8_t *b = payload(request() - 2, EOF_);
    send_rest(b, 0, request(), 0);
    free(b);
    complete(DONE, (uint8_t[]){2, EOH | fid}, 2);
    CHECK(delivered == pictures);
    small_pictures(rnd(2));
  }
  for (int i = 0; i < 20; ++i) {
    send_picture(request() + 700 + rnd(3000), EOF_);
    uint8_t *b = payload(request(), EOF_);
    size_t q = request();
    b[q] = 2;
    b[q + 1] = b[1] ^ (rnd(2) | rnd(2) * EOF_);
    memcpy(sent[pictures - 1].image + q - 2, b + q, 2);
    send_rest(b, 0, q + 2, 1);
    free(b);
    small_pictures(3);
    CHECK(newest == pictures - 1);
  }
}

/* The rest of the first large picture reads as the header of a payload that goes on with
 * it: the right length and flags and the same frame ID, and with a time stamp just not the
 * same one. A camera that splits its pictures can send exactly that, but one such header
 * is no proof, so no part may come out alone. Later large pictures are joined again. */
static void one_look_alike(void) {
  for (int i = 0; i < 20; ++i) {
    if (i) {
      close_camera();
      open_camera(shape->frame, shape->payload);
      start(NULL);
    }
    small_pictures(rnd(3));
    size_t header = i & 2 ? 6 : 2, q = request(), n = q + 40 + rnd(q - 40);
    uint8_t *b = payload(n - header, 0), *stamped = malloc(n);
    CHECK(stamped);
    stamped[0] = header;
    stamped[1] = b[1] | (header == 6 ? UVC_STREAM_PTS : 0);
    memset(stamped + 2, 0x11, header - 2);
    memcpy(stamped + header, b + 2, n - header);
    memcpy(stamped + q, stamped, 2);
    stamped[q + 1] |= i & 1 ? EOF_ : 0;
    memcpy(sent[pictures - 1].image + q - header, stamped + q, 2);
    send_rest(stamped, 0, n, 1);
    free(stamped);
    free(b);
    no_chance = 1;
    int had = delivered;
    for (int k = 0; k < 4; ++k)
      send_picture(q + 700 + rnd(3000), EOF_);
    CHECK(delivered >= had + 3 && newest == pictures - 1); /* one more to see the mistake */
    no_chance = 0;
  }
}

/* Two rests in a row after a stop, then the end of the same picture with a good header.
 * What a rest has where the flags would be names no picture and ends none, so that end
 * doesn't come out as a picture. */
static void rests_name_nothing(void) {
  static uint8_t rest[300];
  for (int i = 0; i < 60; ++i) {
    small_pictures(2);
    uint8_t old = fid ^ UVC_STREAM_FID;
    for (int part = 0; part < 3; ++part) {
      for (size_t j = 0; j < sizeof(rest); ++j)
        rest[j] = rnd(256);
      rest[0] = part == 2 ? 2 : 20 + 20 * part + rnd(20);
      rest[1] = EOH | EOF_ | (part == 2 ? old : fid);
      rest[2] = 0x37;
      if (part < 2) {
        stop();
        start(NULL);
      }
      int had = delivered;
      complete(DONE, rest, 100 + rnd(200));
      CHECK(delivered == had);
    }
    small_pictures(3);
    CHECK(newest == pictures - 1);
  }
}

/* Whatever the camera did before, its next full payload can go on: after exact fits,
 * after a request that failed behind one, and after a rest that read as a header. */
static void nothing_earns_trust(void) {
  small_pictures(3);
  for (int i = 0; i < 30; ++i) {
    size_t q = request();
    for (int fits = rnd(4); fits; --fits) { /* no empty packet behind them */
      uint8_t *b = payload(q - 2, EOF_);
      send_rest(b, 0, q, 0);
      free(b);
    }
    if (i % 3 == 1) {
      complete(LIBUSB_TRANSFER_STALL, NULL, 0);
    } else if (i % 3 == 2) {
      uint8_t *b = payload(2 * q + 100, EOF_);
      b[q] = 2;
      b[q + 1] = b[1]; /* the same frame ID */
      memcpy(sent[pictures - 1].image + q - 2, b + q, 2);
      send_rest(b, 0, 2 * q + 102, 1);
      free(b);
    }
    recovers(3);
  }
}

/* A new mode is a new camera: neither what it did with full payloads nor its headers
 * carry over, in either direction. */
static void mode_change(void) {
  static const uint32_t modes[][2] = {{4096, 4096}, {65536, 4096}};
  static uint8_t unit[4096];
  frame.wWidth = frame.wHeight = 128;
  endpoint.wMaxPacketSize = 512;
  for (int f = 0; f < 3; ++f) {
    set_format(compressed[f]);
    mjpeg = compressed[f] == UVC_FRAME_FORMAT_MJPEG;
    no_chance = 1;
    open_camera(modes[0][0], modes[0][1]);
    for (int i = 0; i < 12; ++i) {
      int splits = i & 1;
      snprintf(during, sizeof(during), "seed %u, format %d, mode %d", seed, compressed[f], i);
      if (i) {
        stop();
        ctrl.dwMaxVideoFrameSize = modes[splits][0];
        ctrl.dwMaxPayloadTransferSize = modes[splits][1];
        CHECK(uvc_stream_ctrl(stream, &ctrl) == UVC_SUCCESS);
      }
      CHECK(stream->overruns == !splits && !stream->splits && !stream->fid_toggles &&
            !stream->open_length && !stream->odd_flags);
      start(NULL);
      int had = delivered, before = pictures;
      if (!splits) {
        for (int k = 0; k < 10; ++k)
          send_picture(rnd(3) ? 4095 + rnd(9000) : 100 + rnd(900), EOF_);
      } else {
        for (int k = 0; k < 10; ++k) {
          size_t n = k ? 4095 + rnd(20000) : 8189 + rnd(16000); /* first a third header */
          uint8_t *b = payload(n, 0);
          for (size_t at = 0, take; at < n; at += take) {
            take = n - at < 4094 ? n - at : 4094;
            unit[0] = 2;
            unit[1] = b[1] | (at + take == n ? EOF_ : 0);
            memcpy(unit + 2, b + 2 + at, take);
            complete(DONE, unit, take + 2);
          }
          free(b);
        }
        send_picture(100, EOF_); /* ends one that ended in a full payload */
      }
      CHECK(delivered - had == pictures - before);
    }
    /* A header of 14 bytes in one mode. In the next one, the rest of a picture reads as a
     * new one with such a header. */
    size_t q = request(), n = 100;
    uint8_t *b = payload(n, EOF_), *rest;
    memset(unit, 0, 14);
    unit[0] = 14;
    unit[1] = b[1];
    memcpy(unit + 14, b + 2, n);
    complete(DONE, unit, 14 + n);
    free(b);
    CHECK(newest == pictures - 1);
    stop();
    CHECK(uvc_stream_ctrl(stream, &ctrl) == UVC_SUCCESS);
    start(NULL);
    small_pictures(2);
    b = payload(2 * q + 100, EOF_);
    rest = b + q;
    rest[0] = 14;
    rest[1] = b[1] ^ UVC_STREAM_FID;
    memcpy(rest + 14, mjpeg ? "\xff\xd8\xff\xdb\x44" : "\0\0\0\1\x65", 5);
    memcpy(sent[pictures - 1].image + q - 2, rest, 50);
    send_rest(b, 0, 2 * q + 102, 1);
    free(b);
    small_pictures(3);
    CHECK(newest == pictures - 1);
    close_camera();
  }
  frame.wWidth = frame.wHeight = 64;
}

/* ===== Cameras on the wire =====
 *
 * Above, a camera ends each payload the way USB asks for. These also leave out the empty
 * packet behind whole packets, so a next payload can follow in the same request, change
 * their header flags and lengths, keep one frame ID, fill every request or go past their
 * size, in any mix. The wire is one row of bytes; a mark is where a short or an empty
 * packet ends a request. */
enum header_style {
  PLAIN, STAMPED, UNDECLARED, SHORT_LATER, EOH_FIRST, EOH_FIRST_STAMPED, NO_EOH_LAST,
  RES_LATER, STI_SOMETIMES, NO_EOH, GROWING
};
static const struct wire_camera {
  const char *name;
  uint32_t frame, payload;
  int splits;            /* its pictures, into payloads of the stated size */
  enum header_style header;
  int eof;               /* 0: never. 2: only if the picture fits one payload */
  int no_empty, one_id;
  int large, exact;      /* percent: past the size, or a payload that fills the request */
  int trouble;           /* faults, stops and rests that never come */
  int whole;             /* percent of its pictures that must come out */
} wire_cameras[] = {
  /* One payload for each picture. The first four are the common kind. */
  {"understates", 8192, 8192, 0, PLAIN, 1, 0, 0, 20, 10, 0, 98},
  {"understates, stamped", 8192, 8192, 0, STAMPED, 1, 0, 0, 20, 10, 0, 98},
  {"understates, two sizes", 16384, 8192, 0, UNDECLARED, 1, 0, 0, 20, 10, 0, 98},
  {"understates, no EOF", 16384, 8192, 0, PLAIN, 0, 0, 0, 20, 10, 0, 95},
  {"understates, EOF if it fits", 16384, 8192, 0, STAMPED, 2, 0, 0, 20, 10, 0, 95},
  {"understates, one ID", 8192, 8192, 0, PLAIN, 1, 0, 1, 20, 10, 0, 98},
  {"skips empty packets and overruns", 8192, 8192, 0, PLAIN, 1, 1, 0, 20, 50, 0, 95},
  {"mostly fills, skips and overruns", 8192, 8192, 0, PLAIN, 1, 1, 0, 10, 90, 0, 95},
  {"fills every request", 8192, 8192, 0, PLAIN, 1, 1, 0, 0, 100, 0, 98},
  {"fills every request, one ID", 8192, 8192, 0, PLAIN, 1, 1, 1, 0, 100, 0, 98},
  {"keeps the size, one ID", 8192, 8192, 0, PLAIN, 1, 1, 1, 0, 30, 0, 97},
  /* Cameras that keep to the stated size. */
  {"splits", 262144, 3072, 1, PLAIN, 1, 1, 0, 50, 10, 0, 97},
  {"splits, stamped", 262144, 3072, 1, STAMPED, 1, 1, 0, 50, 10, 0, 97},
  {"splits, short headers later", 262144, 3072, 1, SHORT_LATER, 1, 1, 0, 50, 10, 0, 97},
  {"splits, EOH first only", 262144, 3072, 1, EOH_FIRST, 1, 1, 0, 50, 10, 0, 95},
  {"splits, stamped, EOH first only", 262144, 3072, 1, EOH_FIRST_STAMPED, 1, 1, 0, 50, 10, 0, 95},
  {"splits, no EOH at the end", 262144, 3072, 1, NO_EOH_LAST, 1, 1, 0, 50, 10, 0, 95},
  {"splits, reserved flag later", 262144, 3072, 1, RES_LATER, 1, 1, 0, 50, 10, 0, 95},
  {"splits, still flag at times", 262144, 3072, 1, STI_SOMETIMES, 1, 1, 0, 50, 10, 0, 95},
  {"splits, never EOH", 262144, 3072, 1, NO_EOH, 1, 1, 0, 50, 10, 0, 97},
  {"splits, growing headers", 262144, 3072, 1, GROWING, 1, 1, 0, 50, 10, 0, 95},
  {"splits, no EOF", 262144, 3072, 1, STAMPED, 0, 1, 0, 50, 10, 0, 95},
  {"splits, one ID", 262144, 3072, 1, PLAIN, 1, 1, 1, 50, 10, 0, 97},
  {"splits, fills every request", 262144, 3072, 1, PLAIN, 1, 1, 0, 50, 100, 0, 97},
  {"splits, fills, EOH first only", 262144, 3072, 1, EOH_FIRST, 1, 1, 0, 50, 100, 0, 93},
  /* The same with failed requests, stops and lost bytes at any place. */
  {"understates, trouble", 8192, 8192, 0, PLAIN, 1, 0, 0, 20, 10, 1, 60},
  {"understates, two sizes, trouble", 16384, 8192, 0, STAMPED, 1, 0, 0, 20, 10, 1, 60},
  {"understates, no EOF, trouble", 8192, 8192, 0, PLAIN, 0, 0, 0, 20, 10, 1, 50},
  {"skips and overruns, trouble", 8192, 8192, 0, PLAIN, 1, 1, 0, 20, 50, 1, 50},
  {"splits, trouble", 262144, 3072, 1, STAMPED, 1, 1, 0, 50, 10, 1, 50},
  {"splits, EOH first only, trouble", 262144, 3072, 1, EOH_FIRST, 1, 1, 0, 50, 10, 1, 45},
};

enum { WIRE = 1 << 20, WIRE_PICTURES = 120 };
static struct {
  const struct wire_camera *c;
  uint8_t bytes[WIRE];
  size_t n, at;              /* sent, and taken by the host */
  size_t marks[4096], starts[4096]; /* where a request ends early, where payloads begin */
  int mark_count, start_count;
} wire;

/* The header of payload j; last says whether it ends the picture. */
static size_t wire_header(uint8_t *h, int j, int last, uint8_t id) {
  const struct wire_camera *c = wire.c;
  enum header_style style = c->header;
  size_t n = style == PLAIN || style == EOH_FIRST || (style == SHORT_LATER && j) ? 2 :
      style == GROWING ? 12 + 4 * (j % 3) : 12;
  uint8_t flags = EOH | id;
  if (last && (c->eof == 1 || (c->eof == 2 && !j)))
    flags |= EOF_;
  if (n > 2 && style != UNDECLARED)
    flags |= UVC_STREAM_PTS | UVC_STREAM_SCR;
  if (style == NO_EOH || (j && (style == EOH_FIRST || style == EOH_FIRST_STAMPED)) ||
      (last && style == NO_EOH_LAST))
    flags &= ~EOH;
  if ((j && style == RES_LATER))
    flags |= UVC_STREAM_RES;
  if (style == STI_SOMETIMES && !rnd(50))
    flags |= UVC_STREAM_STI;
  for (size_t i = 2; i < n; ++i)
    h[i] = rnd(256);
  h[0] = n;
  h[1] = flags;
  return n;
}

static void wire_payload(const uint8_t *header, size_t h, const uint8_t *data, size_t n) {
  CHECK(wire.n + h + n <= WIRE && wire.start_count < 4096 && wire.mark_count < 4096);
  wire.starts[wire.start_count++] = wire.n;
  memcpy(wire.bytes + wire.n, header, h);
  memcpy(wire.bytes + wire.n + h, data, n);
  wire.n += h + n;
  if ((h + n) % endpoint.wMaxPacketSize || !wire.c->no_empty)
    wire.marks[wire.mark_count++] = wire.n;
}

static void wire_picture(void) {
  const struct wire_camera *c = wire.c;
  uint8_t header[32], id = fid;
  size_t q = c->payload, h = c->header == PLAIN || c->header == EOH_FIRST ? 2 : 12, n;
  int exact = rnd(100) < (uint32_t)c->exact, large = rnd(100) < (uint32_t)c->large;
  size_t payloads = large ? 1 + rnd(4) : 1;
  if (!exact)
    n = large ? q + 1 + rnd(4 * q) : 60 + rnd(q - 100);
  else if (c->splits && c->header == SHORT_LATER)
    n = q - 12 + (payloads - 1) * (q - 2);
  else
    n = payloads * (c->splits ? q - h : q) - (c->splits ? 0 : h);
  uint8_t *b = payload(n, 0);
  const uint8_t *image = b + 2;
  if (c->one_id)
    fid = id;
  if (c->splits) {
    size_t take;
    for (size_t at = 0, j = 0; at < n; at += take, ++j) {
      h = wire_header(header, j, 0, id);
      take = n - at < q - h ? n - at : q - h;
      if (at + take == n)
        h = wire_header(header, j, 1, id);
      wire_payload(header, h, image + at, take);
    }
  } else {
    h = wire_header(header, 0, 1, id);
    if (c->eof == 2 && n + h >= q)
      header[1] &= ~EOF_;
    wire_payload(header, h, image, n);
  }
  free(b);
}

/* After lost bytes the camera goes on, drops the payload, or begins with a new one. */
static void wire_skips(size_t from, int how) {
  if (!how)
    return;
  int i = 0;
  while (i < wire.start_count && wire.starts[i] < from)
    ++i;
  wire.at = i < wire.start_count ? wire.starts[i] : wire.n;
}

/* Serves requests for as long as the wire can fill or end them. */
static void wire_serve(void) {
  static int mark;
  if (!wire.at)
    mark = 0;
  for (;;) {
    while (mark < wire.mark_count && wire.marks[mark] < wire.at)
      ++mark;
    size_t q = request(), left = wire.n - wire.at;
    int ends = mark < wire.mark_count && wire.marks[mark] - wire.at < q;
    if (!ends && left < q)
      return;
    size_t take = ends ? wire.marks[mark] - wire.at : q;
    const uint8_t *b = wire.bytes + wire.at;
    if (wire.c->trouble && !rnd(40)) {
      size_t lost = rnd(take + 1), told = rnd(3) ? lost : 0;
      wire.at += lost;
      if (rnd(4)) {
        /* A stream request has no time limit, so none ends that way. */
        complete(rnd(2) ? LIBUSB_TRANSFER_STALL : LIBUSB_TRANSFER_OVERFLOW, b, told);
      } else {
        stop_with.b = b;
        stop_with.n = told;
        stop();
        start(NULL);
      }
      if (lost)
        wire_skips(wire.at, rnd(2));
      continue;
    }
    wire.at += take;
    mark += ends;
    complete(DONE, b, take);
  }
}

static void wire_run(void) {
  frame.wWidth = frame.wHeight = 128;
  for (size_t i = 0; i < sizeof(wire_cameras) / sizeof(wire_cameras[0]); ++i) {
    static long came[sizeof(wire_cameras) / sizeof(wire_cameras[0])],
        went[sizeof(wire_cameras) / sizeof(wire_cameras[0])];
    const struct wire_camera *c = wire.c = &wire_cameras[i];
    snprintf(during, sizeof(during), "seed %u, %s", seed, c->name);
    endpoint.wMaxPacketSize = 512;
    set_format(compressed[seed % 3]);
    mjpeg = compressed[seed % 3] == UVC_FRAME_FORMAT_MJPEG;
    open_camera(c->frame, c->payload);
    start(NULL);
    wire.n = wire.at = 0;
    wire.mark_count = wire.start_count = 0;
    hidden_gaps = c->trouble;
    for (int k = 0; k < WIRE_PICTURES; ++k) {
      if (wire.n > WIRE / 2 && wire.at == wire.n)
        wire.n = wire.at = wire.mark_count = wire.start_count = 0;
      wire_picture();
      wire_serve();
    }
    went[i] += pictures;
    came[i] += delivered;
    hidden_gaps = 0;
    close_camera();
    if (seed == seeds) { /* a rate over all seeds, not a bound for one */
      printf("  %-34s %ld of %ld\n", c->name, came[i], went[i]);
      CHECK(100 * came[i] >= c->whole * went[i]);
    }
  }
  frame.wWidth = frame.wHeight = 64;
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
  int fixed; /* nothing in it is random: one seed is enough */
} cases[] = {
  {"all_whole", all_whole, NULL, 0},
  {"all_whole_noise", all_whole_noise, NULL, 0},
  {"exact_empty", exact_empty, NULL, 0},
  {"exact_no_empty", exact_no_empty, NULL, 0},
  {"padded", padded, NULL, 0},
  {"no_eof", no_eof, NULL, 0},
  {"eof_if_it_fits", eof_if_it_fits, NULL, 0},
  {"error_flag", error_flag, NULL, 0},
  {"faults", faults, NULL, 0},
  {"restart_inside", restart_inside, NULL, 0},
  {"restart_fresh", restart_fresh, NULL, 0},
  {"leftover_at_start", leftover_at_start, NULL, 0},
  {"lookalikes", lookalikes, NULL, 0},
  {"other_header_length", other_header_length, NULL, 0},
  {"other_header_inside", other_header_inside, NULL, 0},
  {"shared_request", shared_request, NULL, 0},
  {"changed_header", changed_header, NULL, 0},
  {"bare_header", bare_header, NULL, 0},
  {"one_look_alike", one_look_alike, NULL, 0},
  {"rests_name_nothing", rests_name_nothing, NULL, 0},
  {"nothing_earns_trust", nothing_earns_trust, NULL, 0},
  {"ceiling", ceiling, NULL, 0},
  {"endless", endless, NULL, 0},
  {"unplugged", unplugged, NULL, 0},
  {"storm", storm, NULL, 0},
  {"split_pictures", NULL, split_pictures, 0},
  {"changing_headers", NULL, changing_headers, 0},
  {"mode_change", NULL, mode_change, 0},
  {"wire", NULL, wire_run, 0},
  {"requests", NULL, requests, 1},
  {"raw_unchanged", NULL, raw_unchanged, 1},
  {"iso_unchanged", NULL, iso_unchanged, 1},
  {"callback_gets_both", NULL, callback_gets_both, 0},
  {"hard_ceiling", NULL, hard_ceiling, 1}
};

int main(int argc, char **argv) {
  format.frame_descs = &frame;
  stream_if.format_descs = &format;
  info.stream_ifs = &stream_if;
  CHECK(argc >= 3 && argc <= 5 && !strcmp(argv[1], "--case"));
  case_name = argv[2]; /* then the last and the first seed, to run more or just one */
  if (argc > 3)
    seeds = strtoul(argv[3], NULL, 10);
  unsigned first = argc > 4 ? strtoul(argv[4], NULL, 10) : 1;
  for (size_t i = 0; i < sizeof(cases) / sizeof(cases[0]); ++i) {
    if (strcmp(cases[i].name, case_name))
      continue;
    if (cases[i].fixed)
      seeds = first;
    for (seed = first; seed <= seeds; ++seed) {
      random_state = seed * 2654435761u | 1;
      if (cases[i].matrix)
        each_camera(cases[i].matrix);
      else
        cases[i].single();
    }
    printf("PASS %s, seeds %u to %u\n", case_name, first, seeds);
    return EXIT_SUCCESS;
  }
  fprintf(stderr, "unknown case %s\n", case_name);
  return EXIT_FAILURE;
}
