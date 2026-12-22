/* The MJPEG decoder in src/frame-mjpeg.c. libjpeg makes the pictures here, so there
 * are no fixtures. The cases follow upstream's test/test_frame_mjpeg.cc by Nicolas
 * Boichat. libjpeg is not built with a sanitizer, so AddressSanitizer does not see
 * where it writes: the bytes after a buffer are compared instead. */
#include "libuvc/libuvc.h"
#include "libuvc/libuvc_internal.h"

#include <setjmp.h>
#include <stdint.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <jpeglib.h>

#define CHECK(expression) do { \
  if (!(expression)) { \
    fprintf(stderr, "CHECK failed at %s:%d: %s\n", \
            __FILE__, __LINE__, #expression); \
    return EXIT_FAILURE; \
  } \
} while (0)

#define SIDE 16 /* the frames are SIDE x SIDE */
#define TOLERANCE 3 /* YCbCr rounding and the approximate transform, on flat blocks */
#define FILL 0xa5

enum step { NOWHERE, CREATE, HEADER, SIZE, START, ROW, FINISH };

static int created, destroyed, started, rows_read;
static enum step fail_at; /* where libjpeg reports a fatal error */
static int no_memory; /* realloc() fails */
static int narrow; /* uvc_ensure_frame_size() gets the low 32 bits of the size */
static int components; /* in libjpeg's answer about the output, or 0 for its own */

static void reach(j_decompress_ptr jpeg, enum step step) {
  if (step == fail_at)
    jpeg->err->error_exit((j_common_ptr) jpeg);
}

static void quiet(j_common_ptr jpeg) {
  (void) jpeg;
}

struct jpeg_error_mgr *__real_jpeg_std_error(struct jpeg_error_mgr *err);
struct jpeg_error_mgr *__wrap_jpeg_std_error(struct jpeg_error_mgr *err) {
  __real_jpeg_std_error(err);
  err->output_message = quiet;
  return err;
}

void __real_jpeg_CreateDecompress(j_decompress_ptr jpeg, int version, size_t size);
void __wrap_jpeg_CreateDecompress(j_decompress_ptr jpeg, int version, size_t size) {
  ++created;
  __real_jpeg_CreateDecompress(jpeg, version, size);
  reach(jpeg, CREATE);
}

void __real_jpeg_destroy_decompress(j_decompress_ptr jpeg);
void __wrap_jpeg_destroy_decompress(j_decompress_ptr jpeg) {
  ++destroyed;
  __real_jpeg_destroy_decompress(jpeg);
}

int __real_jpeg_read_header(j_decompress_ptr jpeg, boolean require_image);
int __wrap_jpeg_read_header(j_decompress_ptr jpeg, boolean require_image) {
  reach(jpeg, HEADER);
  return __real_jpeg_read_header(jpeg, require_image);
}

void __real_jpeg_calc_output_dimensions(j_decompress_ptr jpeg);
void __wrap_jpeg_calc_output_dimensions(j_decompress_ptr jpeg) {
  reach(jpeg, SIZE);
  __real_jpeg_calc_output_dimensions(jpeg);
  if (components)
    jpeg->output_components = components;
}

boolean __real_jpeg_start_decompress(j_decompress_ptr jpeg);
boolean __wrap_jpeg_start_decompress(j_decompress_ptr jpeg) {
  ++started;
  reach(jpeg, START);
  return __real_jpeg_start_decompress(jpeg);
}

JDIMENSION __real_jpeg_read_scanlines(j_decompress_ptr jpeg, JSAMPARRAY lines, JDIMENSION count);
JDIMENSION __wrap_jpeg_read_scanlines(j_decompress_ptr jpeg, JSAMPARRAY lines, JDIMENSION count) {
  if (++rows_read == SIDE / 2)
    reach(jpeg, ROW);
  return __real_jpeg_read_scanlines(jpeg, lines, count);
}

boolean __real_jpeg_finish_decompress(j_decompress_ptr jpeg);
boolean __wrap_jpeg_finish_decompress(j_decompress_ptr jpeg) {
  reach(jpeg, FINISH);
  return __real_jpeg_finish_decompress(jpeg);
}

void *__real_realloc(void *data, size_t size);
void *__wrap_realloc(void *data, size_t size) {
  return no_memory ? NULL : __real_realloc(data, size);
}

uvc_error_t __real_uvc_ensure_frame_size(uvc_frame_t *frame, size_t need_bytes);
uvc_error_t __wrap_uvc_ensure_frame_size(uvc_frame_t *frame, size_t need_bytes) {
  return __real_uvc_ensure_frame_size(frame, narrow ? (uint32_t) need_bytes : need_bytes);
}

/* The converters once more, from the same source, with the size arithmetic of a
 * system whose size_t has 32 bits. */
uvc_error_t uvc_ensure_frame_size(uvc_frame_t *frame, size_t need_bytes);
static uvc_error_t ensure_frame_size32(uvc_frame_t *frame, uint32_t need_bytes) {
  return uvc_ensure_frame_size(frame, need_bytes);
}
#undef SIZE_MAX
#define SIZE_MAX UINT32_MAX
#define size_t uint32_t
#define uvc_ensure_frame_size ensure_frame_size32
#define uvc_mjpeg2rgb mjpeg2rgb32
#define uvc_mjpeg2bgr mjpeg2bgr32
#define uvc_mjpeg2gray mjpeg2gray32
#include "../src/frame-mjpeg.c"
#undef size_t
#undef uvc_ensure_frame_size
#undef uvc_mjpeg2rgb
#undef uvc_mjpeg2bgr
#undef uvc_mjpeg2gray

typedef uvc_error_t convert_fn(uvc_frame_t *in, uvc_frame_t *out);

static const struct {
  const char *name;
  convert_fn *direct, *direct32, *any;
  enum uvc_frame_format format;
  size_t bytes; /* per pixel */
} outputs[] = {
  {"rgb", uvc_mjpeg2rgb, mjpeg2rgb32, uvc_any2rgb, UVC_FRAME_FORMAT_RGB, 3},
  {"bgr", uvc_mjpeg2bgr, mjpeg2bgr32, uvc_any2bgr, UVC_FRAME_FORMAT_BGR, 3},
  {"gray", uvc_mjpeg2gray, mjpeg2gray32, NULL, UVC_FRAME_FORMAT_GRAY8, 1}
};
#define OUTPUTS (sizeof(outputs) / sizeof(outputs[0]))

/* Every 8x8 block has one color. Four of them repeat in both directions. */
typedef unsigned char palette[4][3];
static const palette red = {{255, 0, 0}, {255, 0, 0}, {255, 0, 0}, {255, 0, 0}};
static const palette blocks = {{255, 0, 0}, {0, 255, 0}, {0, 0, 255}, {200, 100, 50}};

struct picture {
  int width, height, components;
  int sampling; /* 2 halves the color resolution both ways, as 4:2:0 */
  int progressive;
  const palette *colors;
};

struct jpeg {
  unsigned char *data;
  unsigned long size;
};

static const unsigned char *color_at(const palette *colors, int x, int y) {
  return (*colors)[y / 8 % 2 * 2 + x / 8 % 2];
}

static int luma(const unsigned char *rgb) {
  return (299 * rgb[0] + 587 * rgb[1] + 114 * rgb[2] + 500) / 1000;
}

static struct jpeg make_jpeg(const struct picture *picture) {
  static const J_COLOR_SPACE spaces[] = {
    JCS_UNKNOWN, JCS_GRAYSCALE, JCS_UNKNOWN, JCS_RGB, JCS_CMYK
  };
  struct jpeg_compress_struct encoder;
  struct jpeg_error_mgr err;
  struct jpeg jpeg = {0};
  unsigned char line[4 * 2 * SIDE];
  JSAMPROW lines[] = {line};

  encoder.err = __real_jpeg_std_error(&err);
  jpeg_create_compress(&encoder);
  jpeg_mem_dest(&encoder, &jpeg.data, &jpeg.size);
  encoder.image_width = picture->width;
  encoder.image_height = picture->height;
  encoder.input_components = picture->components;
  encoder.in_color_space = spaces[picture->components];
  jpeg_set_defaults(&encoder);
  jpeg_set_quality(&encoder, 100, TRUE);
  encoder.comp_info[0].h_samp_factor = encoder.comp_info[0].v_samp_factor = picture->sampling;
  if (picture->progressive)
    jpeg_simple_progression(&encoder);
  jpeg_start_compress(&encoder, TRUE);
  while (encoder.next_scanline < encoder.image_height) {
    int x, i;

    for (x = 0; x < picture->width; ++x) {
      const unsigned char *color = color_at(picture->colors, x, encoder.next_scanline);

      for (i = 0; i < picture->components; ++i)
        line[x * picture->components + i] = picture->components == 1 ? luma(color) : color[i % 3];
    }
    jpeg_write_scanlines(&encoder, lines, 1);
  }
  jpeg_finish_compress(&encoder);
  jpeg_destroy_compress(&encoder);
  return jpeg;
}

/* The first segment with this marker, or NULL. Every segment before the picture
 * data has a marker and a length. */
static unsigned char *segment(const struct jpeg *jpeg, unsigned char marker) {
  unsigned char *at = jpeg->data + 2;

  while (at[1] != marker) {
    if (at[1] == 0xda)
      return NULL;
    at += 2 + (at[2] << 8 | at[3]);
  }
  return at;
}

/* Many cameras leave out the Huffman tables, which are then the standard ones. A
 * progressive picture has its own. */
static void drop_huffman_tables(struct jpeg *jpeg) {
  unsigned char *at;

  while ((at = segment(jpeg, 0xc4)) != NULL) {
    size_t size = 2 + (at[2] << 8 | at[3]);

    jpeg->size -= size;
    memmove(at, at + size, jpeg->size - (at - jpeg->data));
  }
}

/* What the picture says about its size. The data stays that of the small one. */
static void claim_size(struct jpeg *jpeg, unsigned width, unsigned height) {
  unsigned char *frame = segment(jpeg, 0xc0);

  if (!frame)
    frame = segment(jpeg, 0xc2);
  frame[5] = height >> 8;
  frame[6] = height & 0xff;
  frame[7] = width >> 8;
  frame[8] = width & 0xff;
}

/* A caller's buffer and the bytes after it, which are not the library's to write.
 * Decoded without a check, a picture twice the frame each way ends at byte 1584. */
static unsigned char memory[SIDE * SIDE * 3 + 4096];

static int touched(size_t from) {
  while (from < sizeof(memory))
    if (memory[from++] != FILL)
      return 1;
  return 0;
}

static uvc_frame_t mjpeg_frame(struct jpeg jpeg, uint32_t width, uint32_t height) {
  uvc_frame_t frame = {.data = jpeg.data, .data_bytes = jpeg.size, .width = width,
                       .height = height, .frame_format = UVC_FRAME_FORMAT_MJPEG};
  return frame;
}

static uvc_error_t decode(convert_fn *convert, struct jpeg jpeg, uint32_t width,
                          uint32_t height, size_t size) {
  uvc_frame_t in = mjpeg_frame(jpeg, width, height);
  uvc_frame_t out = {.data = memory, .data_bytes = size};

  memset(memory, FILL, sizeof(memory));
  created = destroyed = started = rows_read = 0;
  return convert(&in, &out);
}

/* The colors, their order and the fields of the frame. uvc_any2rgb() and
 * uvc_any2bgr() give the same bytes, and so does a picture as cameras send it:
 * without Huffman tables, without its end marker or with padding after it. */
static int check_pixels(void) {
  static const struct { const char *name; struct picture picture; } rows[] = {
    {"red", {SIDE, SIDE, 3, 2, 0, &red}},
    {"blocks", {SIDE, SIDE, 3, 1, 0, &blocks}},
    {"progressive", {SIDE, SIDE, 3, 1, 1, &blocks}},
    {"one component", {SIDE, SIDE, 1, 1, 0, &blocks}}
  };
  size_t row, i;

  for (row = 0; row < sizeof(rows) / sizeof(rows[0]); ++row) {
    const struct picture *picture = &rows[row].picture;
    struct jpeg jpeg = make_jpeg(picture);
    struct jpeg bare = make_jpeg(picture), endless = jpeg, padded = {0};

    if (!picture->progressive) {
      drop_huffman_tables(&bare);
      CHECK(bare.size < jpeg.size);
    }
    endless.size -= 2;
    padded.size = jpeg.size + 512;
    padded.data = calloc(1, padded.size);
    CHECK(padded.data != NULL);
    memcpy(padded.data, jpeg.data, jpeg.size);

    for (i = 0; i < OUTPUTS; ++i) {
      const size_t bytes = outputs[i].bytes, size = SIDE * SIDE * bytes;
      uvc_frame_t in = mjpeg_frame(jpeg, SIDE, SIDE);
      uvc_frame_t *out = uvc_allocate_frame(0);
      const unsigned char *pixels;
      int worst = 0;
      size_t at;

      CHECK(out != NULL);
      in.sequence = 7;
      in.capture_time.tv_sec = 1;
      in.capture_time_finished.tv_sec = 2;
      in.source = (uvc_device_handle_t *) &in;
      CHECK(outputs[i].direct(&in, out) == UVC_SUCCESS);
      CHECK(out->frame_format == outputs[i].format && out->data_bytes == size);
      CHECK(out->width == SIDE && out->height == SIDE && out->step == SIDE * bytes);
      CHECK(out->sequence == 7 && out->source == in.source);
      CHECK(out->capture_time.tv_sec == 1 && out->capture_time_finished.tv_sec == 2);

      pixels = out->data;
      for (at = 0; at < size; ++at) {
        const unsigned char *color = color_at(picture->colors, at / bytes % SIDE, at / bytes / SIDE);
        int channel = outputs[i].format == UVC_FRAME_FORMAT_BGR ? 2 - at % 3 : at % 3;
        int want = bytes == 1 || picture->components == 1 ? luma(color) : color[channel];

        worst = MAX(worst, abs(pixels[at] - want));
      }
      printf("%s to %s: first pixel %d %d %d, largest error %d\n", rows[row].name,
             outputs[i].name, pixels[0], pixels[1], pixels[2], worst);
      CHECK(worst <= TOLERANCE);

      if (outputs[i].any) {
        CHECK(decode(outputs[i].any, jpeg, SIDE, SIDE, size) == UVC_SUCCESS);
        CHECK(!memcmp(memory, pixels, size));
      }
      CHECK(decode(outputs[i].direct, bare, SIDE, SIDE, size) == UVC_SUCCESS);
      CHECK(!memcmp(memory, pixels, size));
      CHECK(decode(outputs[i].direct, endless, SIDE, SIDE, size) == UVC_SUCCESS);
      CHECK(!memcmp(memory, pixels, size));
      CHECK(decode(outputs[i].direct, padded, SIDE, SIDE, size) == UVC_SUCCESS);
      CHECK(!memcmp(memory, pixels, size));
      uvc_free_frame(out);
    }
    free(jpeg.data);
    free(bare.data);
    free(padded.data);
  }
  return EXIT_SUCCESS;
}

/* The size of the frame comes from the negotiated format, that of the picture from
 * the camera's data. A picture of another size is refused before libjpeg starts on
 * it: a progressive one is read as a whole at the start, into memory for the size
 * that it claims. One component is enough for every output, and any number other
 * than 1 and 3 is refused. */
static int check_geometry(void) {
  static const struct { const char *name; struct picture picture; int fits, result; } rows[] = {
    {"twice the size", {2 * SIDE, 2 * SIDE, 3, 1, 0, &blocks}, 0, UVC_ERROR_OTHER},
    {"twice the width", {2 * SIDE, SIDE, 3, 1, 0, &blocks}, 0, UVC_ERROR_OTHER},
    {"twice the height", {SIDE, 2 * SIDE, 3, 1, 0, &blocks}, 0, UVC_ERROR_OTHER},
    {"half the size", {SIDE / 2, SIDE / 2, 3, 1, 0, &blocks}, 0, UVC_ERROR_OTHER},
    {"half the width", {SIDE / 2, SIDE, 3, 1, 0, &blocks}, 0, UVC_ERROR_OTHER},
    {"half the height", {SIDE, SIDE / 2, 3, 1, 0, &blocks}, 0, UVC_ERROR_OTHER},
    {"twice the size, progressive", {2 * SIDE, 2 * SIDE, 3, 1, 1, &blocks}, 0, UVC_ERROR_OTHER},
    {"twice the size, 1 component", {2 * SIDE, 2 * SIDE, 1, 1, 0, &blocks}, 0, UVC_ERROR_OTHER},
    {"1 component", {SIDE, SIDE, 1, 1, 0, &blocks}, 1, UVC_SUCCESS},
    {"2 components", {SIDE, SIDE, 2, 1, 0, &blocks}, 1, UVC_ERROR_OTHER},
    {"3 components", {SIDE, SIDE, 3, 1, 0, &blocks}, 1, UVC_SUCCESS},
    {"4 components", {SIDE, SIDE, 4, 1, 0, &blocks}, 1, UVC_ERROR_OTHER}
  };
  static const struct picture picture = {SIDE, SIDE, 3, 1, 0, &blocks};
  struct jpeg right_size = make_jpeg(&picture);
  size_t row, i;
  int failed = 0;

  for (row = 0; row < sizeof(rows) / sizeof(rows[0]); ++row) {
    struct jpeg jpeg = make_jpeg(&rows[row].picture);

    for (i = 0; i < OUTPUTS; ++i) {
      const size_t size = SIDE * SIDE * outputs[i].bytes;
      uvc_error_t result = decode(outputs[i].direct, jpeg, SIDE, SIDE, size);
      int overrun = touched(size), written = touched(0);

      printf("%s to %s: result=%d started=%d written=%d overrun=%d\n", rows[row].name,
             outputs[i].name, result, started, written, overrun);
      failed |= result != rows[row].result || overrun || written != (result == UVC_SUCCESS);
      failed |= started != rows[row].fits;
      CHECK(created == 1 && destroyed == 1);
    }
    free(jpeg.data);
  }

  /* libjpeg answers with as many components as the output has, or refuses the
   * picture later. Any other answer has to be refused at once. */
  for (i = 0; i < OUTPUTS; ++i) {
    const size_t size = SIDE * SIDE * outputs[i].bytes;

    for (components = 1; components <= 4; ++components) {
      int fits = components == (int) outputs[i].bytes;
      uvc_error_t result = decode(outputs[i].direct, right_size, SIDE, SIDE, size);

      printf("%d components for %s: result=%d started=%d written=%d\n", components,
             outputs[i].name, result, started, touched(0));
      failed |= result != (fits ? UVC_SUCCESS : UVC_ERROR_OTHER);
      failed |= started != fits || touched(0) != fits || touched(size);
      CHECK(created == 1 && destroyed == 1);
    }
    components = 0;
  }
  free(right_size.data);
  CHECK(!failed);
  return EXIT_SUCCESS;
}

/* Nothing, no picture, every shorter part of one, and one with any byte replaced.
 * The decoder is freed and stays inside the buffer. A picture that is cut in its
 * data is not refused: libjpeg only warns, and makes up the rest. */
static int check_broken_input(void) {
  static const struct picture picture = {SIDE, SIDE, 3, 1, 0, &blocks};
  static unsigned char garbage[4096];
  struct jpeg jpeg = make_jpeg(&picture);
  const struct jpeg nothing[] = {
    {NULL, 0}, {garbage, 0}, {garbage, 1}, {garbage, sizeof(garbage)}, {garbage + 2, sizeof(garbage) - 2}
  };
  unsigned char *scan = segment(&jpeg, 0xda);
  /* The last 3 bytes of the header matter only to a progressive picture. */
  const size_t header = scan - jpeg.data + 2 + (scan[2] << 8 | scan[3]) - 3;
  size_t i, at;

  garbage[0] = 0xff; /* starts as a picture does */
  garbage[1] = 0xd8;
  for (at = 2; at < sizeof(garbage); ++at)
    garbage[at] = at * 7 + 13;

  for (i = 0; i < OUTPUTS; ++i) {
    const size_t size = SIDE * SIDE * outputs[i].bytes;
    int accepted[2] = {0};

    for (at = 0; at < sizeof(nothing) / sizeof(nothing[0]); ++at) {
      CHECK(decode(outputs[i].direct, nothing[at], SIDE, SIDE, size) == UVC_ERROR_OTHER);
      CHECK(!touched(0) && created == 1 && destroyed == 1);
    }

    for (at = 0; at < jpeg.size; ++at) {
      struct jpeg cut = {jpeg.data, at};
      uvc_error_t result = decode(outputs[i].direct, cut, SIDE, SIDE, size);

      CHECK(result == UVC_ERROR_OTHER || (result == UVC_SUCCESS && at >= header));
      CHECK(!touched(size) && created == 1 && destroyed == 1);
      CHECK(at >= header || !touched(0));
      accepted[0] += result == UVC_SUCCESS;
    }

    for (at = 0; at < 2 * jpeg.size; ++at) {
      unsigned char *byte = jpeg.data + at / 2, was = *byte;
      uvc_error_t result;

      *byte = at % 2 ? 0xff : 0;
      result = decode(outputs[i].direct, jpeg, SIDE, SIDE, size);
      *byte = was;
      CHECK(result == UVC_ERROR_OTHER || result == UVC_SUCCESS);
      CHECK(!touched(size) && created == 1 && destroyed == 1);
      accepted[1] += result == UVC_SUCCESS;
    }
    printf("%s: %lu bytes, %zu of them the header; decoded %d of %lu cut ones and %d of %lu "
           "with a byte replaced\n", outputs[i].name, jpeg.size, header, accepted[0], jpeg.size,
           accepted[1], 2 * jpeg.size);
    CHECK(decode(outputs[i].direct, jpeg, SIDE, SIDE, size) == UVC_SUCCESS);
  }
  free(jpeg.data);
  return EXIT_SUCCESS;
}

/* A caller's buffer has to hold the frame. With 3 bytes per pixel, the wide sizes
 * wrap to at most 104 bytes: all of them in 32 bits, the last one also in 64. */
static int check_output_size(void) {
  static const struct { uint32_t width, height; } wide[] = {
    {0x10000, 0x10000}, {0x80000000, 2}, {0x55555556, 1}, {22200, 64489},
    {0xfdd9141e, 0xac1d0fb1}
  };
  static const struct picture picture = {SIDE, SIDE, 3, 1, 0, &blocks};
  struct jpeg jpeg = make_jpeg(&picture), large = make_jpeg(&picture);
  size_t i, row;
  int failed = 0;

  claim_size(&large, 22200, 64489);

  for (i = 0; i < OUTPUTS; ++i) {
    const size_t size = SIDE * SIDE * outputs[i].bytes;
    uvc_frame_t in = mjpeg_frame(jpeg, SIDE, SIDE), out = {.data_bytes = size};

    CHECK(decode(outputs[i].direct, jpeg, SIDE, SIDE, size - 1) == UVC_ERROR_NO_MEM);
    CHECK(created == 0 && !touched(0));
    CHECK(outputs[i].direct(&in, &out) == UVC_ERROR_NO_MEM);
    CHECK(decode(outputs[i].direct, jpeg, SIDE, SIDE, size) == UVC_SUCCESS && !touched(size));
    CHECK(decode(outputs[i].direct, jpeg, SIDE, SIDE, size + 100) == UVC_SUCCESS);
    CHECK(!touched(size));
    CHECK(decode(outputs[i].direct32, jpeg, SIDE, SIDE, size - 1) == UVC_ERROR_NO_MEM);
    CHECK(decode(outputs[i].direct32, jpeg, SIDE, SIDE, size) == UVC_SUCCESS && !touched(size));

    in.frame_format = UVC_FRAME_FORMAT_YUYV;
    CHECK(outputs[i].direct(&in, &out) == UVC_ERROR_INVALID_PARAM);

    for (row = 0; row < sizeof(wide) / sizeof(wide[0]); ++row) {
      int bits;

      for (bits = 32; bits <= 64; bits += 32) {
        uvc_error_t result = decode(bits == 32 ? outputs[i].direct32 : outputs[i].direct, jpeg,
                                    wide[row].width, wide[row].height, 1024);

        printf("%s: %u x %u in 1024 bytes, size_t of %d bits: result=%d created=%d\n",
               outputs[i].name, wide[row].width, wide[row].height, bits, result, created);
        failed |= result != UVC_ERROR_NO_MEM || created != 0 || touched(0);
      }
    }

    /* A buffer that is too small and still gets as far as the decoder is refused
     * there. The largest JPEG with one byte per pixel does not wrap in 32 bits. */
    if (outputs[i].bytes == 3) {
      uvc_error_t result;

      narrow = 1;
      fail_at = START;
      result = decode(outputs[i].direct, large, 22200, 64489, 1024);
      narrow = 0;
      fail_at = NOWHERE;
      printf("%s: 22200 x 64489 in 1024 bytes, let through: result=%d started=%d\n",
             outputs[i].name, result, started);
      failed |= result != UVC_ERROR_OTHER || created != 1 || started != 0 || touched(0);
    }
  }
  free(jpeg.data);
  free(large.data);
  CHECK(!failed);
  return EXIT_SUCCESS;
}

/* libjpeg can end any call with an error, which leaves the function by longjmp(). */
static int check_decoder_errors(void) {
  static const struct picture picture = {SIDE, SIDE, 3, 1, 0, &blocks};
  struct jpeg jpeg = make_jpeg(&picture);
  size_t i;
  int step;

  for (i = 0; i < OUTPUTS; ++i) {
    const size_t size = SIDE * SIDE * outputs[i].bytes;

    for (step = NOWHERE; step <= FINISH; ++step) {
      uvc_error_t result;

      fail_at = step;
      result = decode(outputs[i].direct, jpeg, SIDE, SIDE, size);
      printf("%s: error at step %d: result=%d created=%d destroyed=%d rows=%d\n",
             outputs[i].name, step, result, created, destroyed, rows_read);
      CHECK(result == (step == NOWHERE ? UVC_SUCCESS : UVC_ERROR_OTHER));
      CHECK(created == 1 && destroyed == 1 && !touched(size));
      CHECK(rows_read == (step == ROW ? SIDE / 2 : step == FINISH || step == NOWHERE ? SIDE : 0));
    }
    fail_at = NOWHERE;
  }
  free(jpeg.data);
  return EXIT_SUCCESS;
}

/* When the output cannot grow, it keeps the buffer it had and can be used again. A
 * frame without pixels gets no buffer, and freeing it is still allowed. */
static int check_no_memory(void) {
  static const struct picture picture = {SIDE, SIDE, 3, 1, 0, &blocks};
  struct jpeg jpeg = make_jpeg(&picture);
  size_t i, had;

  for (i = 0; i < OUTPUTS; ++i) {
    for (had = 0; had <= 100; had += 100) {
      uvc_frame_t in = mjpeg_frame(jpeg, SIDE, SIDE);
      uvc_frame_t *out = uvc_allocate_frame(had);
      void *data;
      uvc_error_t result;

      CHECK(out != NULL);
      data = out->data;
      no_memory = 1;
      result = outputs[i].direct(&in, out);
      no_memory = 0;
      printf("%s: had %zu bytes: result=%d kept=%d size=%zu\n", outputs[i].name, had, result,
             out->data == data, out->data_bytes);
      CHECK(result == UVC_ERROR_NO_MEM && out->data == data && out->data_bytes == had);

      CHECK(outputs[i].direct(&in, out) == UVC_SUCCESS);
      CHECK(out->data_bytes == SIDE * SIDE * outputs[i].bytes);
      in.width = 0;
      CHECK(outputs[i].direct(&in, out) < 0);
      in.width = SIDE;
      in.height = 0;
      CHECK(outputs[i].direct(&in, out) < 0);
      uvc_free_frame(out);
    }
  }
  free(jpeg.data);
  return EXIT_SUCCESS;
}

int main(int argc, char **argv) {
  CHECK(argc == 3 && strcmp(argv[1], "--case") == 0);
  if (strcmp(argv[2], "pixels") == 0)
    return check_pixels();
  if (strcmp(argv[2], "geometry") == 0)
    return check_geometry();
  if (strcmp(argv[2], "broken_input") == 0)
    return check_broken_input();
  if (strcmp(argv[2], "output_size") == 0)
    return check_output_size();
  if (strcmp(argv[2], "decoder_errors") == 0)
    return check_decoder_errors();
  if (strcmp(argv[2], "no_memory") == 0)
    return check_no_memory();
  fprintf(stderr, "unknown case: %s\n", argv[2]);
  return EXIT_FAILURE;
}
