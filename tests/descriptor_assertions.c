#include "libuvc/libuvc.h"
#include "libuvc/libuvc_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <unistd.h>

uvc_error_t uvc_parse_vs_frame_format(uvc_streaming_interface_t *,
                                      const unsigned char *, size_t);
uvc_error_t uvc_parse_vs_frame_frame(uvc_streaming_interface_t *,
                                     const unsigned char *, size_t);
uvc_error_t uvc_scan_control(uvc_device_handle_t *, uvc_device_info_t *);
uvc_error_t uvc_scan_streaming(uvc_device_t *, uvc_device_info_t *, int);
uvc_error_t uvc_parse_vc(uvc_device_t *, uvc_device_info_t *,
                         const unsigned char *, size_t);
uvc_error_t uvc_parse_vs(uvc_device_t *, uvc_device_info_t *,
                         uvc_streaming_interface_t *,
                         const unsigned char *, size_t);
void uvc_free_device_info(uvc_device_info_t *);
void uvc_print_frameformats(uvc_device_handle_t *);

uvc_error_t __wrap_uvc_get_device_descriptor(uvc_device_t *device,
                                             uvc_device_descriptor_t **desc) {
  (void) device;
  *desc = calloc(1, sizeof(**desc));
  return *desc ? UVC_SUCCESS : UVC_ERROR_NO_MEM;
}

int __wrap_libusb_get_device_descriptor(
    libusb_device *device, struct libusb_device_descriptor *descriptor) {
  (void) device;
  (void) descriptor;
  return LIBUSB_ERROR_NO_DEVICE;
}

#define CHECK(expression) do { \
  if (!(expression)) { \
    fprintf(stderr, "CHECK failed at %s:%d: %s\n", \
            __FILE__, __LINE__, #expression); \
    return EXIT_FAILURE; \
  } \
} while (0)

static const unsigned char h264_guid[16] = {
  'H', '2', '6', '4', 0x00, 0x00, 0x10, 0x00,
  0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71
};
static const unsigned char h265_guid[16] = {
  'H', '2', '6', '5', 0x00, 0x00, 0x10, 0x00,
  0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71
};

static void make_format(unsigned char block[28], const unsigned char guid[16]) {
  memset(block, 0, 28);
  block[0] = 28;
  block[1] = 0x24;
  block[2] = UVC_VS_FORMAT_FRAME_BASED;
  block[3] = 7;
  block[4] = 1;
  memcpy(block + 5, guid, 16);
  block[21] = 0;
  block[22] = 1;
}

static void put_u32(unsigned char *destination, uint32_t value) {
  destination[0] = (unsigned char) value;
  destination[1] = (unsigned char) (value >> 8);
  destination[2] = (unsigned char) (value >> 16);
  destination[3] = (unsigned char) (value >> 24);
}

static void make_frame(unsigned char block[30], uint32_t buffer_size,
                       uint32_t default_interval) {
  memset(block, 0, 30);
  block[0] = 30;
  block[1] = 0x24;
  block[2] = UVC_VS_FRAME_FRAME_BASED;
  block[3] = 3;
  block[5] = 0x80;
  block[6] = 0x07;
  block[7] = 0x38;
  block[8] = 0x04;
  put_u32(block + 17, default_interval);
  block[21] = 1;
  put_u32(block + 22, buffer_size);
  put_u32(block + 26, 333333);
}

static void release_stream(uvc_streaming_interface_t *stream_if) {
  uvc_format_desc_t *format = stream_if->format_descs;
  if (format) {
    uvc_frame_desc_t *frame = format->frame_descs;
    if (frame) {
      free(frame->intervals);
      free(frame);
    }
    free(format);
  }
  stream_if->format_descs = NULL;
}

static uvc_error_t scan_streaming_extra(const unsigned char *extra,
                                        size_t extra_length) {
  unsigned char *owned_extra = malloc(extra_length);
  struct libusb_interface_descriptor altsetting = {0};
  struct libusb_interface interface = {0};
  struct libusb_config_descriptor config = {0};
  uvc_device_info_t info = {0};
  uvc_device_t device = {0};
  uvc_error_t result;

  if (!owned_extra)
    return UVC_ERROR_NO_MEM;
  memcpy(owned_extra, extra, extra_length);
  altsetting.extra = owned_extra;
  altsetting.extra_length = (int) extra_length;
  interface.altsetting = &altsetting;
  interface.num_altsetting = 1;
  config.interface = &interface;
  config.bNumInterfaces = 1;
  info.config = &config;

  result = uvc_scan_streaming(&device, &info, 0);
  if (info.stream_ifs) {
    release_stream(info.stream_ifs);
    free(info.stream_ifs);
  }
  free(owned_extra);
  return result;
}

static uvc_error_t scan_control_extra(const unsigned char *extra,
                                      size_t extra_length) {
  unsigned char *owned_extra = malloc(extra_length);
  struct libusb_interface_descriptor altsetting = {0};
  struct libusb_interface interface = {0};
  struct libusb_config_descriptor config = {0};
  uvc_device_info_t info = {0};
  uvc_device_t device = {0};
  uvc_device_handle_t device_handle = {0};
  uvc_error_t result;

  if (!owned_extra)
    return UVC_ERROR_NO_MEM;
  memcpy(owned_extra, extra, extra_length);
  altsetting.bInterfaceClass = 14;
  altsetting.bInterfaceSubClass = 1;
  altsetting.extra = owned_extra;
  altsetting.extra_length = (int) extra_length;
  interface.altsetting = &altsetting;
  interface.num_altsetting = 1;
  config.interface = &interface;
  config.bNumInterfaces = 1;
  info.config = &config;
  device_handle.dev = &device;

  result = uvc_scan_control(&device_handle, &info);
  free(owned_extra);
  return result;
}

static int check_codec(const unsigned char guid[16]) {
  unsigned char block[28];
  uvc_streaming_interface_t stream_if = {0};
  uvc_format_desc_t *format;

  make_format(block, guid);
  CHECK(uvc_parse_vs_frame_format(&stream_if, block, sizeof(block)) == UVC_SUCCESS);
  format = stream_if.format_descs;
  CHECK(format != NULL);
  CHECK(format->bDescriptorSubtype == UVC_VS_FORMAT_FRAME_BASED);
  CHECK(format->bFormatIndex == 7);
  CHECK(format->bNumFrameDescriptors == 1);
  CHECK(memcmp(format->guidFormat, guid, 16) == 0);
  release_stream(&stream_if);
  return EXIT_SUCCESS;
}

static int check_truncated_format(void) {
  unsigned char block[28];
  uvc_streaming_interface_t stream_if = {0};
  uvc_error_t result;

  make_format(block, h264_guid);
  result = uvc_parse_vs_frame_format(&stream_if, block, 27);
  if (result != UVC_ERROR_INVALID_DEVICE)
    fprintf(stderr, "observed=%d required=%d\n", result,
            UVC_ERROR_INVALID_DEVICE);
  CHECK(result == UVC_ERROR_INVALID_DEVICE);
  CHECK(stream_if.format_descs == NULL);
  return EXIT_SUCCESS;
}

static int check_truncated_frame(void) {
  unsigned char format_block[28];
  unsigned char frame_block[30];
  uvc_streaming_interface_t stream_if = {0};
  uvc_streaming_interface_t unordered = {0};

  make_format(format_block, h264_guid);
  make_frame(frame_block, 4147200, 333333);
  CHECK(uvc_parse_vs_frame_format(&stream_if, format_block,
                                  sizeof(format_block)) == UVC_SUCCESS);
  {
    uvc_error_t result = uvc_parse_vs_frame_frame(&stream_if, frame_block, 29);
    if (result != UVC_ERROR_INVALID_DEVICE)
      fprintf(stderr, "observed=%d required=%d\n", result,
              UVC_ERROR_INVALID_DEVICE);
    CHECK(result == UVC_ERROR_INVALID_DEVICE);
  }
  CHECK(stream_if.format_descs->frame_descs == NULL);
  CHECK(uvc_parse_vs_frame_frame(&unordered, frame_block,
                                 sizeof(frame_block)) ==
        UVC_ERROR_INVALID_DEVICE);
  release_stream(&stream_if);
  return EXIT_SUCCESS;
}

static int check_degenerate(void) {
  unsigned char format_block[28];
  unsigned char frame_block[30];
  uvc_streaming_interface_t stream_if = {0};
  uvc_frame_desc_t *frame;

  make_format(format_block, h265_guid);
  make_frame(frame_block, 0, 0);
  CHECK(uvc_parse_vs_frame_format(&stream_if, format_block,
                                  sizeof(format_block)) == UVC_SUCCESS);
  CHECK(uvc_parse_vs_frame_frame(&stream_if, frame_block,
                                 sizeof(frame_block)) == UVC_SUCCESS);
  frame = stream_if.format_descs->frame_descs;
  CHECK(frame != NULL);
  CHECK(frame->wWidth == 1920 && frame->wHeight == 1080);
  CHECK(frame->dwMaxVideoFrameBufferSize == 1920U * 1080U * 2U);
  CHECK(frame->dwDefaultFrameInterval == 333333);
  CHECK(frame->intervals[0] == 333333 && frame->intervals[1] == 0);
  release_stream(&stream_if);
  return EXIT_SUCCESS;
}

static int check_scanner_vs_oversized(void) {
  const unsigned char extra[3] = {
    28, 0x24, UVC_VS_FORMAT_FRAME_BASED
  };

  /* Given a three-byte VS descriptor that declares 28 bytes. */
  /* When the production VideoStreaming scanner walks the descriptor. */
  uvc_error_t result = scan_streaming_extra(extra, sizeof(extra));
  /* Then it rejects the descriptor before parser dispatch. */
  CHECK(result == UVC_ERROR_INVALID_DEVICE);
  return EXIT_SUCCESS;
}

static int check_scanner_vs_zero(void) {
  const unsigned char extra[3] = {0, 0x24, UVC_VS_OUTPUT_HEADER};

  /* Given a complete VS header whose declared length is zero. */
  /* When the production VideoStreaming scanner walks the descriptor. */
  uvc_error_t result = scan_streaming_extra(extra, sizeof(extra));
  /* Then it rejects the descriptor without stalling. */
  CHECK(result == UVC_ERROR_INVALID_DEVICE);
  return EXIT_SUCCESS;
}

static int check_scanner_vs_header_short(void) {
  const unsigned char extra[2] = {2, 0x24};

  /* Given a VS extra block shorter than the three-byte header. */
  /* When the production VideoStreaming scanner walks the descriptor. */
  uvc_error_t result = scan_streaming_extra(extra, sizeof(extra));
  /* Then it rejects the incomplete header. */
  CHECK(result == UVC_ERROR_INVALID_DEVICE);
  return EXIT_SUCCESS;
}

static int check_scanner_vc_oversized(void) {
  const unsigned char extra[3] = {
    28, 0x24, UVC_VC_INPUT_TERMINAL
  };

  /* Given a three-byte VC descriptor that declares 28 bytes. */
  /* When the production VideoControl scanner walks the descriptor. */
  uvc_error_t result = scan_control_extra(extra, sizeof(extra));
  /* Then it rejects the descriptor before parser dispatch. */
  CHECK(result == UVC_ERROR_INVALID_DEVICE);
  return EXIT_SUCCESS;
}

static int check_scanner_vc_zero(void) {
  const unsigned char extra[3] = {0, 0x24, UVC_VC_OUTPUT_TERMINAL};

  /* Given a complete VC header whose declared length is zero. */
  /* When the production VideoControl scanner walks the descriptor. */
  uvc_error_t result = scan_control_extra(extra, sizeof(extra));
  /* Then it rejects the descriptor without stalling. */
  CHECK(result == UVC_ERROR_INVALID_DEVICE);
  return EXIT_SUCCESS;
}

static int check_scanner_vc_header_short(void) {
  const unsigned char extra[2] = {2, 0x24};

  /* Given a VC extra block shorter than the three-byte header. */
  /* When the production VideoControl scanner walks the descriptor. */
  uvc_error_t result = scan_control_extra(extra, sizeof(extra));
  /* Then it rejects the incomplete header. */
  CHECK(result == UVC_ERROR_INVALID_DEVICE);
  return EXIT_SUCCESS;
}

enum { NONE = -1 };

/* A camera names an interface by its number, which need not be its position in the
 * configuration. Every interface has its own endpoint, so reading another shows. */
static const struct scan_row {
  const char *group, *name;
  int numbers[3]; /* in descriptor order; NONE is an interface without altsettings */
  int control;    /* position of the VideoControl interface */
  int named;      /* the number its header gives for the stream */
  int found;      /* position of the interface to read; NONE refuses the camera */
} scan_rows[] = {
  {"interface_numbers", "scan_position", {0, 1, 2}, 0, 1, 1},
  {"interface_numbers", "scan_after_gap", {0, 2, 3}, 0, 2, 1},
  {"interface_numbers", "scan_past_count", {0, 1, 7}, 0, 7, 2},
  {"interface_numbers", "scan_offset", {4, 5, 6}, 0, 5, 1},
  {"interface_numbers", "scan_control_last", {5, 6, 7}, 2, 5, 0},
  {"interface_numbers", "scan_in_gap", {0, 2, 3}, 0, 1, NONE},
  {"interface_numbers", "scan_repeated", {0, 1, 1}, 0, 1, 1},
  {"missing_altsetting", "scan_empty_first", {NONE, 1, 2}, 1, 2, 2},
  {"missing_altsetting", "scan_empty_between", {0, NONE, 2}, 0, 2, 2},
  {"missing_altsetting", "scan_empty_named", {0, NONE, 2}, 0, 1, NONE},
  {"missing_altsetting", "scan_all_empty", {NONE, NONE, NONE}, NONE, 0, NONE},
};

static int check_scan(const struct scan_row *r) {
  const unsigned char control[13] = {13, 0x24, UVC_VC_HEADER, 0x10, 0x01, 13, 0,
                                     0, 0, 0, 0, 1, (unsigned char) r->named};
  unsigned char headers[3][13] = {{0}};
  struct libusb_interface_descriptor altsettings[3] = {{0}};
  struct libusb_interface interfaces[3] = {{0}};
  struct libusb_config_descriptor config = {0};
  uvc_device_info_t *info = calloc(1, sizeof(*info));
  uvc_device_t device = {0};
  uvc_device_handle_t handle = {.dev = &device};
  uvc_error_t result;
  int i;

  CHECK(info != NULL);
  for (i = 0; i < 3; ++i) {
    if (r->numbers[i] == NONE)
      continue;
    headers[i][0] = 13;
    headers[i][1] = 0x24;
    headers[i][2] = UVC_VS_INPUT_HEADER;
    headers[i][6] = (unsigned char) (0x81 + i);
    altsettings[i].bInterfaceNumber = (uint8_t) r->numbers[i];
    altsettings[i].bInterfaceClass = 14;
    altsettings[i].bInterfaceSubClass = i == r->control ? 1 : 2;
    altsettings[i].extra = i == r->control ? control : headers[i];
    altsettings[i].extra_length = 13;
    interfaces[i].altsetting = &altsettings[i];
    interfaces[i].num_altsetting = 1;
  }
  config.interface = interfaces;
  config.bNumInterfaces = 3;
  info->config = &config;

  result = uvc_scan_control(&handle, info);
  printf("%s: result=%d control=%d endpoint=%02x\n", r->name, result,
         info->ctrl_if.bInterfaceNumber,
         info->stream_ifs ? info->stream_ifs->bEndpointAddress : 0);
  CHECK(result == (r->found == NONE ? UVC_ERROR_INVALID_DEVICE : UVC_SUCCESS));
  CHECK(r->control == NONE ||
        info->ctrl_if.bInterfaceNumber == r->numbers[r->control]);
  if (r->found == NONE) {
    CHECK(info->stream_ifs == NULL);
  } else {
    CHECK(info->stream_ifs != NULL && info->stream_ifs->next == NULL);
    CHECK(info->stream_ifs->bInterfaceNumber == r->named);
    CHECK(info->stream_ifs->bEndpointAddress == 0x81 + r->found);
  }
  info->config = NULL;
  uvc_free_device_info(info);
  return EXIT_SUCCESS;
}

/* One descriptor for each parser. Every length up to need is tried, and need is
 * the first that holds all the fields the parser reads. A shorter one refuses the
 * camera, except that a still image frame is skipped, and records nothing. */
static const struct length_row {
  const char *group, *name;
  int is_control;
  unsigned char block[38]; /* the length is filled in */
  size_t need;
  uvc_error_t shorter;
  int records; /* whether the complete descriptor is recorded */
  int bare;    /* no format comes first, so not even that one is accepted */
} length_rows[] = {
  {"descriptor_lengths", "length_vc_header", 1,
    {0, 0x24, UVC_VC_HEADER, 0x10, 0x01}, 12, UVC_ERROR_INVALID_DEVICE, 1, 0},
  {"descriptor_lengths", "length_camera_terminal", 1,
    {0, 0x24, UVC_VC_INPUT_TERMINAL, 1, 0x01, 0x02, [14] = 2, 1, 2}, 17, UVC_ERROR_INVALID_DEVICE, 1, 0},
  {"descriptor_lengths", "length_other_terminal", 1,
    {0, 0x24, UVC_VC_INPUT_TERMINAL, 1, 0x00, 0x02}, 6, UVC_ERROR_INVALID_DEVICE, 0, 0},
  {"descriptor_lengths", "length_selector", 1,
    {0, 0x24, UVC_VC_SELECTOR_UNIT, 4}, 4, UVC_ERROR_INVALID_DEVICE, 1, 0},
  {"descriptor_lengths", "length_processing", 1,
    {0, 0x24, UVC_VC_PROCESSING_UNIT, 2, 1, [7] = 2, 1, 2}, 10, UVC_ERROR_INVALID_DEVICE, 1, 0},
  {"descriptor_lengths", "length_extension", 1,
    {0, 0x24, UVC_VC_EXTENSION_UNIT, 3, [21] = 1, 2, 2, 1, 2}, 26, UVC_ERROR_INVALID_DEVICE, 1, 0},
  {"descriptor_lengths", "length_vs_header", 0,
    {0, 0x24, UVC_VS_INPUT_HEADER, 1, [6] = 0x81, 0, 3, 2}, 10, UVC_ERROR_INVALID_DEVICE, 1, 0},
  {"descriptor_lengths", "length_uncompressed", 0,
    {0, 0x24, UVC_VS_FORMAT_UNCOMPRESSED, 2}, 27, UVC_ERROR_INVALID_DEVICE, 1, 0},
  {"descriptor_lengths", "length_mjpeg", 0,
    {0, 0x24, UVC_VS_FORMAT_MJPEG, 2}, 11, UVC_ERROR_INVALID_DEVICE, 1, 0},
  {"descriptor_lengths", "length_frame_based", 0,
    {0, 0x24, UVC_VS_FORMAT_FRAME_BASED, 2}, 28, UVC_ERROR_INVALID_DEVICE, 1, 0},
  {"descriptor_lengths", "length_uncompressed_list", 0,
    {0, 0x24, UVC_VS_FRAME_UNCOMPRESSED, 1, [25] = 2}, 34, UVC_ERROR_INVALID_DEVICE, 1, 0},
  {"descriptor_lengths", "length_uncompressed_range", 0,
    {0, 0x24, UVC_VS_FRAME_UNCOMPRESSED, 1}, 38, UVC_ERROR_INVALID_DEVICE, 1, 0},
  {"descriptor_lengths", "length_mjpeg_list", 0,
    {0, 0x24, UVC_VS_FRAME_MJPEG, 1, [25] = 2}, 34, UVC_ERROR_INVALID_DEVICE, 1, 0},
  {"descriptor_lengths", "length_mjpeg_range", 0,
    {0, 0x24, UVC_VS_FRAME_MJPEG, 1}, 38, UVC_ERROR_INVALID_DEVICE, 1, 0},
  {"descriptor_lengths", "length_frame_based_list", 0,
    {0, 0x24, UVC_VS_FRAME_FRAME_BASED, 1, [21] = 2}, 34, UVC_ERROR_INVALID_DEVICE, 1, 0},
  {"descriptor_lengths", "length_frame_based_range", 0,
    {0, 0x24, UVC_VS_FRAME_FRAME_BASED, 1}, 38, UVC_ERROR_INVALID_DEVICE, 1, 0},
  {"descriptor_lengths", "length_still", 0,
    {0, 0x24, UVC_VS_STILL_IMAGE_FRAME, 0, 1, 0x80, 2, 0xe0, 1, 1, 5}, 11, UVC_SUCCESS, 1, 0},
  {"missing_format", "bare_uncompressed", 0,
    {0, 0x24, UVC_VS_FRAME_UNCOMPRESSED, 1}, 38, UVC_ERROR_INVALID_DEVICE, 0, 1},
  {"missing_format", "bare_mjpeg", 0,
    {0, 0x24, UVC_VS_FRAME_MJPEG, 1}, 38, UVC_ERROR_INVALID_DEVICE, 0, 1},
  {"missing_format", "bare_frame_based", 0,
    {0, 0x24, UVC_VS_FRAME_FRAME_BASED, 1}, 38, UVC_ERROR_INVALID_DEVICE, 0, 1},
  {"missing_format", "bare_still", 0,
    {0, 0x24, UVC_VS_STILL_IMAGE_FRAME, 0, 0, 0}, 6, UVC_SUCCESS, 0, 1},
  /* Not class-specific, so its third byte is not a frame subtype. */
  {"foreign_descriptor", "foreign_frame", 0,
    {0, 0x41, UVC_VS_FRAME_UNCOMPRESSED, 0}, 4, UVC_SUCCESS, 0, 0},
};

static int check_length(const struct length_row *r) {
  size_t size;

  for (size = 3; size <= r->need; ++size) {
    uvc_device_info_t *info = calloc(1, sizeof(*info)), info_before;
    uvc_streaming_interface_t *stream_if = calloc(1, sizeof(*stream_if)), stream_before;
    uvc_format_desc_t *format = calloc(1, sizeof(*format)), format_before;
    unsigned char *block = malloc(size); /* no slack, so a sanitizer sees a read past it */
    uvc_error_t result, wanted;
    int recorded;

    CHECK(info && stream_if && format && block);
    DL_APPEND(info->stream_ifs, stream_if);
    if (r->bare)
      free(format);
    else
      DL_APPEND(stream_if->format_descs, format);
    memcpy(block, r->block, size);
    block[0] = (unsigned char) size;
    memcpy(&info_before, info, sizeof(info_before));
    memcpy(&stream_before, stream_if, sizeof(stream_before));
    if (!r->bare)
      memcpy(&format_before, format, sizeof(format_before));

    result = r->is_control ? uvc_parse_vc(NULL, info, block, size)
                           : uvc_parse_vs(NULL, info, stream_if, block, size);
    recorded = memcmp(&info_before, info, sizeof(info_before)) != 0
        || memcmp(&stream_before, stream_if, sizeof(stream_before)) != 0
        || (!r->bare && memcmp(&format_before, format, sizeof(format_before)) != 0);
    free(block);
    uvc_free_device_info(info);

    wanted = size < r->need || r->bare ? r->shorter : UVC_SUCCESS;
    if (result != wanted || recorded != (size == r->need && r->records))
      fprintf(stderr, "%s: %zu of %zu bytes: result=%d recorded=%d\n", r->name,
              size, r->need, result, recorded);
    CHECK(result == wanted);
    CHECK(recorded == (size == r->need && r->records));
  }
  return EXIT_SUCCESS;
}

/* Runs a group, or one row by name. Returns the number of rows, or -1. */
static int check_rows(const char *name) {
  int rows = 0, failed = 0;
  size_t i;

  for (i = 0; i < sizeof(scan_rows) / sizeof(scan_rows[0]); ++i)
    if (!strcmp(name, scan_rows[i].group) || !strcmp(name, scan_rows[i].name)) {
      ++rows;
      failed |= check_scan(&scan_rows[i]) != EXIT_SUCCESS;
    }
  for (i = 0; i < sizeof(length_rows) / sizeof(length_rows[0]); ++i)
    if (!strcmp(name, length_rows[i].group) || !strcmp(name, length_rows[i].name)) {
      ++rows;
      failed |= check_length(&length_rows[i]) != EXIT_SUCCESS;
    }
  return failed ? -1 : rows;
}

/* Four-byte fields with the top bit set. Decoding them must not shift into the
 * sign bit of an int, which only an undefined-behaviour sanitizer reports. */
static int check_high_values(void) {
  unsigned char header[12] = {12, 0x24, UVC_VC_HEADER, 0x10, 0x01};
  unsigned char block[38] = {38, 0x24, UVC_VS_FRAME_MJPEG, 1};
  uvc_device_info_t info = {0};
  uvc_format_desc_t format = {.prev = &format};
  uvc_streaming_interface_t stream_if = {.format_descs = &format};
  uvc_frame_desc_t *frame;

  put_u32(header + 7, 0x80000000u);
  CHECK(uvc_parse_vc(NULL, &info, header, sizeof(header)) == UVC_SUCCESS);
  CHECK(info.ctrl_if.dwClockFrequency == 0x80000000u);

  put_u32(block + 13, UINT32_MAX);
  put_u32(block + 26, 0x80000000u);
  put_u32(block + 30, UINT32_MAX);
  put_u32(block + 34, 0x80000001u);
  CHECK(uvc_parse_vs(NULL, &info, &stream_if, block, sizeof(block)) == UVC_SUCCESS);
  frame = format.frame_descs;
  CHECK(frame != NULL && frame->dwMaxBitRate == UINT32_MAX);
  CHECK(frame->dwMinFrameInterval == 0x80000000u);
  CHECK(frame->dwMaxFrameInterval == UINT32_MAX);
  CHECK(frame->dwFrameIntervalStep == 0x80000001u);
  free(frame);
  return EXIT_SUCCESS;
}

/* A camera can leave every interval at 0. Both listings still describe it, and a
 * rate of 0 is what they already print for an interval above one second. */
static int check_zero_intervals(int formats_only) {
  uvc_frame_desc_t frames[2] = {
    {0}, {.dwDefaultFrameInterval = 333333, .dwMinFrameInterval = 166666,
          .dwMaxFrameInterval = 0x80000000u, .dwFrameIntervalStep = 100000}
  };
  uvc_format_desc_t format = {.bDescriptorSubtype = UVC_VS_FORMAT_MJPEG};
  uvc_streaming_interface_t stream_if = {.format_descs = &format};
  uvc_device_info_t info = {.stream_ifs = &stream_if};
  uvc_device_handle_t handle = {.info = &info};
  char text[4096] = {0};
  FILE *out = tmpfile();
  int saved;

  CHECK(out != NULL);
  DL_APPEND(format.frame_descs, &frames[0]);
  DL_APPEND(format.frame_descs, &frames[1]);
  info.ctrl_if.bcdUVC = 0x0110;
  if (formats_only) {
    fflush(stdout);
    saved = dup(STDOUT_FILENO);
    CHECK(saved >= 0 && dup2(fileno(out), STDOUT_FILENO) >= 0);
    uvc_print_frameformats(&handle);
    fflush(stdout);
    CHECK(dup2(saved, STDOUT_FILENO) >= 0 && close(saved) == 0);
  } else {
    uvc_print_diag(&handle, out);
  }
  rewind(out);
  CHECK(fread(text, 1, sizeof(text) - 1, out) > 0);
  fclose(out);
  CHECK(strstr(text, "default interval: 1/0\n") != NULL);
  CHECK(strstr(text, "min interval[0] = 1/0\n") != NULL);
  CHECK(strstr(text, "max interval[0] = 1/0\n") != NULL);
  CHECK(strstr(text, "default interval: 1/30\n") != NULL);
  CHECK(strstr(text, "min interval[166666] = 1/60\n") != NULL);
  CHECK(strstr(text, "max interval[2147483648] = 1/0\n") != NULL);
  CHECK(strstr(text, "interval step[100000] = 1/100\n") != NULL);
  return EXIT_SUCCESS;
}

int main(int argc, char **argv) {
  int rows;

  CHECK(argc == 3 && strcmp(argv[1], "--case") == 0);
  if (strcmp(argv[2], "h264") == 0)
    return check_codec(h264_guid);
  if (strcmp(argv[2], "h265") == 0)
    return check_codec(h265_guid);
  if (strcmp(argv[2], "truncated_format") == 0)
    return check_truncated_format();
  if (strcmp(argv[2], "truncated_frame") == 0)
    return check_truncated_frame();
  if (strcmp(argv[2], "degenerate_h26x") == 0)
    return check_degenerate();
  if (strcmp(argv[2], "scanner_vs_oversized") == 0)
    return check_scanner_vs_oversized();
  if (strcmp(argv[2], "scanner_vs_zero") == 0)
    return check_scanner_vs_zero();
  if (strcmp(argv[2], "scanner_vs_header_short") == 0)
    return check_scanner_vs_header_short();
  if (strcmp(argv[2], "scanner_vc_oversized") == 0)
    return check_scanner_vc_oversized();
  if (strcmp(argv[2], "scanner_vc_zero") == 0)
    return check_scanner_vc_zero();
  if (strcmp(argv[2], "scanner_vc_header_short") == 0)
    return check_scanner_vc_header_short();
  if (strcmp(argv[2], "high_values") == 0)
    return check_high_values();
  if (strcmp(argv[2], "diag_intervals") == 0)
    return check_zero_intervals(0);
  if (strcmp(argv[2], "format_intervals") == 0)
    return check_zero_intervals(1);
  if ((rows = check_rows(argv[2])) != 0)
    return rows > 0 ? EXIT_SUCCESS : EXIT_FAILURE;
  fprintf(stderr, "unknown case: %s\n", argv[2]);
  return EXIT_FAILURE;
}
