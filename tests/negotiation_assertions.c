#include "libuvc/libuvc.h"
#include "libuvc/libuvc_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

uvc_frame_desc_t *uvc_find_frame_desc(uvc_device_handle_t *, uint16_t, uint16_t);

/* Built programs contain these numbers. Upstream has no H.265, so every value
 * after H.264 is one lower there: a sync must not renumber ours, and a new
 * format goes after the last one. */
#define KEEPS(name, value) _Static_assert(name == value, #name " changed")
KEEPS(UVC_FRAME_FORMAT_UNKNOWN, 0);
KEEPS(UVC_FRAME_FORMAT_ANY, 0);
KEEPS(UVC_FRAME_FORMAT_UNCOMPRESSED, 1);
KEEPS(UVC_FRAME_FORMAT_COMPRESSED, 2);
KEEPS(UVC_FRAME_FORMAT_YUYV, 3);
KEEPS(UVC_FRAME_FORMAT_UYVY, 4);
KEEPS(UVC_FRAME_FORMAT_RGB, 5);
KEEPS(UVC_FRAME_FORMAT_BGR, 6);
KEEPS(UVC_FRAME_FORMAT_MJPEG, 7);
KEEPS(UVC_FRAME_FORMAT_H264, 8);
KEEPS(UVC_FRAME_FORMAT_H265, 9);
KEEPS(UVC_FRAME_FORMAT_GRAY8, 10);
KEEPS(UVC_FRAME_FORMAT_GRAY16, 11);
KEEPS(UVC_FRAME_FORMAT_BY8, 12);
KEEPS(UVC_FRAME_FORMAT_BA81, 13);
KEEPS(UVC_FRAME_FORMAT_SGRBG8, 14);
KEEPS(UVC_FRAME_FORMAT_SGBRG8, 15);
KEEPS(UVC_FRAME_FORMAT_SRGGB8, 16);
KEEPS(UVC_FRAME_FORMAT_SBGGR8, 17);
KEEPS(UVC_FRAME_FORMAT_NV12, 18);
KEEPS(UVC_FRAME_FORMAT_P010, 19);
KEEPS(UVC_FRAME_FORMAT_I420, 20);
KEEPS(UVC_FRAME_FORMAT_NV21, 21);
KEEPS(UVC_FRAME_FORMAT_COUNT, 22);
KEEPS(UVC_VC_VIDEO_POWER_MODE_FULL, 0x0b);
KEEPS(UVC_VC_VIDEO_POWER_MODE_DEVICE_DEPENDENT, 0x1b);

#define CHECK(expression) do { \
  if (!(expression)) { \
    fprintf(stderr, "CHECK failed at %s:%d: %s\n", \
            __FILE__, __LINE__, #expression); \
    return EXIT_FAILURE; \
  } \
} while (0)

enum mock_mode {
  MOCK_SUCCESS,
  MOCK_SET_ERROR,
  MOCK_GET_ERROR,
  MOCK_IGNORES_MAX,
  MOCK_NO_VIDEO, /* hangs, but answers what every USB device has to */
  MOCK_STILL_CAMERA_SIZES,
  MOCK_STILL_HOST_SIZES
};

static enum mock_mode mode;
static int call_count;
static int unexpected_call;
static uint8_t last_format;
static uint8_t last_frame;
static unsigned char last_interval[4];
static uint32_t max_payload, cur_payload; /* reported by GET_MAX and GET_CUR */
static uint32_t proposed;
static int max_result, allocations;
static int cur_result, expected_length, selector;
static unsigned char sent[48];
static uint8_t last_hint;
static int detaches, claims, attaches, claim_result;
/* How long the camera takes for each answer. */
#define NEVER 0xffffffffu
static unsigned answer_ms, waited_ms;
static int unlimited; /* requests that would wait for good */
static int asked;     /* whether the camera answers at all */

/* What GET_CUR answers: the request, or the request with one thing changed. */
enum answer {
  ECHO, OTHER_FORMAT, OTHER_FRAME, OTHER_INTERVAL, ZERO_INTERVAL, EMPTY
};
static enum answer answer;

struct libusb_transfer *__wrap_libusb_alloc_transfer(int packets) {
  (void) packets;
  ++allocations;
  return NULL;
}

int __wrap_libusb_detach_kernel_driver(libusb_device_handle *h, int i) {
  (void) h;
  detaches++;
  unexpected_call |= i != 2;
  return 0;
}

int __wrap_libusb_claim_interface(libusb_device_handle *h, int i) {
  (void) h;
  claims++;
  unexpected_call |= i != 2;
  return claim_result;
}

int __wrap_libusb_attach_kernel_driver(libusb_device_handle *h, int i) {
  (void) h;
  attaches++;
  unexpected_call |= i != 2;
  return 0;
}

int __wrap_libusb_control_transfer(libusb_device_handle *device_handle,
    uint8_t request_type, uint8_t request, uint16_t value, uint16_t index,
    unsigned char *data, uint16_t length, unsigned int timeout) {
  int basic = request_type == LIBUSB_ENDPOINT_IN && request == LIBUSB_REQUEST_GET_STATUS;

  (void) device_handle;
  /* Interface 0 is the one for control. On the stream's, this would be the commit. */
  if (basic || (index == 0 && value == UVC_VC_REQUEST_ERROR_CODE_CONTROL << 8)) {
    unexpected_call |= basic ? value || index || length != 2
                             : request_type != 0xA1 || request != UVC_GET_CUR || length != 1;
    unexpected_call |= !timeout || timeout > 500;
    ++asked;
    if (answer_ms != NEVER && (basic || mode != MOCK_NO_VIDEO))
      return length;
    waited_ms += timeout;
    return LIBUSB_ERROR_TIMEOUT;
  }
  call_count++;
  if (value != (selector << 8) || index != 2 || length != expected_length) {
    fprintf(stderr, "request=%#x interface=%u selector=%u length=%u expected=%d\n",
            request, index, value >> 8, length, expected_length);
    unexpected_call = 1;
    return LIBUSB_ERROR_INVALID_PARAM;
  }
  unlimited += !timeout;
  if (answer_ms == NEVER || (timeout && answer_ms >= timeout) || mode == MOCK_NO_VIDEO
      || (mode == MOCK_IGNORES_MAX && request == UVC_GET_MAX)) {
    waited_ms += timeout;
    return LIBUSB_ERROR_TIMEOUT;
  }
  if (mode == MOCK_STILL_CAMERA_SIZES || mode == MOCK_STILL_HOST_SIZES) {
    if (request == UVC_SET_CUR) {
      memcpy(sent, data, length);
    } else if (request == UVC_GET_CUR) {
      memcpy(data, sent, length);
      memset(sent, 0, length); /* Only the commit may supply the final sizes. */
      selector = UVC_VS_STILL_COMMIT_CONTROL;
    } else if (request != UVC_GET_MAX) {
      unexpected_call = 1;
      return LIBUSB_ERROR_INVALID_PARAM;
    }
    /* Some cameras supply the sizes on readback, others keep the proposal. */
    if (request == UVC_GET_MAX ||
        (request == UVC_GET_CUR && mode == MOCK_STILL_CAMERA_SIZES)) {
      static const unsigned char sizes[] = {0, 0x20, 0x1c, 0, 0, 0x0c, 0, 0};
      memcpy(data + 3, sizes, sizeof(sizes));
    }
    return length;
  }
  if (request == UVC_SET_CUR) {
    if (request_type != 0x21) {
      unexpected_call = 1;
      return LIBUSB_ERROR_INVALID_PARAM;
    }
    if (mode == MOCK_SET_ERROR)
      return LIBUSB_ERROR_PIPE;
    memcpy(sent, data, length);
    last_hint = data[0];
    proposed = DW_TO_UINT32(data + 22);
    last_format = data[2];
    last_frame = data[3];
    memcpy(last_interval, data + 4, sizeof(last_interval));
    return length;
  }
  if (request_type != 0xA1 ||
      (request != UVC_GET_MAX && request != UVC_GET_CUR)) {
    unexpected_call = 1;
    return LIBUSB_ERROR_INVALID_PARAM;
  }
  if (request == UVC_GET_CUR && mode == MOCK_GET_ERROR)
    return LIBUSB_ERROR_TIMEOUT;
  if (request == UVC_GET_CUR && answer == EMPTY)
    return 0;
  if (request == UVC_GET_CUR || request == UVC_GET_MAX) {
    data[2] = request == UVC_GET_CUR ? last_format : 0;
    data[3] = request == UVC_GET_CUR ? last_frame : 0;
    if (request == UVC_GET_CUR)
      memcpy(data + 4, last_interval, sizeof(last_interval));
    if (request == UVC_GET_MAX)
      data[0] = 0x1e; /* hint bits that a request must not repeat */
    INT_TO_DW((request == UVC_GET_CUR ? cur_payload : max_payload), data + 22);
    if (request == UVC_GET_CUR) {
      data[2] += answer == OTHER_FORMAT;
      data[3] += answer == OTHER_FRAME;
      if (answer == OTHER_INTERVAL || answer == ZERO_INTERVAL) {
        uint32_t interval = answer == OTHER_INTERVAL ? 400000 : 0;
        INT_TO_DW(interval, data + 4);
      }
    }
    int result = request == UVC_GET_MAX ? max_result : cur_result;
    if (length >= 34) {
      data[26] = 99; /* Never the VC header clock. */
      data[30] = 1;
      data[31] = 2;
      data[32] = 3;
      data[33] = 4;
    }
    if (result < length) {
      if (result >= 0)
        memset(data + result, 0, length - result);
      return result;
    }
    return length;
  }
  unexpected_call = 1;
  return LIBUSB_ERROR_INVALID_PARAM;
}

static void reset_mock(enum mock_mode selected_mode) {
  mode = selected_mode;
  call_count = 0;
  unexpected_call = 0;
  last_format = 0;
  last_frame = 0;
  memset(last_interval, 0, sizeof(last_interval));
  max_payload = cur_payload = 0;
  max_result = cur_result = 48;
  expected_length = 26;
  selector = UVC_VS_PROBE_CONTROL;
  memset(sent, 0xff, sizeof(sent));
  proposed = allocations = 0;
  last_hint = 0;
  detaches = claims = attaches = claim_result = 0;
  answer = ECHO;
  answer_ms = waited_ms = 0;
  unlimited = asked = 0;
}

static void make_graph(uvc_device_handle_t *devh, uvc_device_info_t *info,
                       uvc_streaming_interface_t *stream_if,
                       uvc_format_desc_t formats[2],
                       uvc_frame_desc_t frames[2]) {
  static const unsigned char guids[2][16] = {
    {'H','2','6','4',0,0,0x10,0,0x80,0,0,0xaa,0,0x38,0x9b,0x71},
    {'H','2','6','5',0,0,0x10,0,0x80,0,0,0xaa,0,0x38,0x9b,0x71}
  };
  static uint32_t intervals[2][2] = {{333333, 0}, {333333, 0}};
  int i;

  memset(devh, 0, sizeof(*devh));
  memset(info, 0, sizeof(*info));
  memset(stream_if, 0, sizeof(*stream_if));
  memset(formats, 0, sizeof(uvc_format_desc_t) * 2);
  memset(frames, 0, sizeof(uvc_frame_desc_t) * 2);
  devh->info = info;
  devh->claimed = 1U << 2;
  info->stream_ifs = stream_if;
  stream_if->parent = info;
  stream_if->bInterfaceNumber = 2;
  stream_if->format_descs = formats;
  formats[0].next = &formats[1];
  formats[0].prev = &formats[1];
  formats[1].next = NULL;
  formats[1].prev = &formats[0];
  for (i = 0; i < 2; ++i) {
    formats[i].parent = stream_if;
    formats[i].bFormatIndex = (uint8_t) (4 + i);
    memcpy(formats[i].guidFormat, guids[i], 16);
    formats[i].frame_descs = &frames[i];
    frames[i].parent = &formats[i];
    frames[i].bFrameIndex = 1;
    frames[i].wWidth = 1920;
    frames[i].wHeight = 1080;
    frames[i].intervals = intervals[i];
  }
}

static int check_still_interface(enum mock_mode sizes) {
  uvc_device_handle_t devh;
  uvc_device_info_t info;
  uvc_streaming_interface_t stream_if;
  uvc_format_desc_t formats[2];
  uvc_frame_desc_t frames[2];
  uvc_still_frame_res_t size = {.bResolutionIndex = 3, .wWidth = 1280, .wHeight = 720};
  uvc_still_frame_desc_t still = {.imageSizePatterns = &size};
  uvc_stream_ctrl_t ctrl = {.bInterfaceNumber = 2, .bFormatIndex = 4};
  uvc_still_ctrl_t request = {0};

  reset_mock(sizes);
  expected_length = 11;
  selector = UVC_VS_STILL_PROBE_CONTROL;
  make_graph(&devh, &info, &stream_if, formats, frames);
  stream_if.bStillCaptureMethod = 2;
  formats[0].still_frame_desc = &still;
  CHECK(uvc_get_still_ctrl_format_size(&devh, &ctrl, &request, 1280, 720) == UVC_SUCCESS);
  printf("committed frame=%u payload=%u\n", (unsigned) DW_TO_UINT32(sent + 3),
         (unsigned) DW_TO_UINT32(sent + 7));
  CHECK(DW_TO_UINT32(sent + 3) == 1280 * 720 * 2);
  CHECK(DW_TO_UINT32(sent + 7) == 3072);
  CHECK(sent[0] == 4 && sent[1] == 3);
  CHECK(!unexpected_call && call_count == 4 && request.bInterfaceNumber == 2);
  return EXIT_SUCCESS;
}

/* Every way to set up a stream or a still picture, on a camera that takes its time
 * for each answer. Up to 5 s changes nothing, as on Linux. One that never answers
 * fails the setup, and its release is told. */
static int check_answer_time(void) {
  static const unsigned times[] = {0, 4900, NEVER};
  static const char *const ways[] = {"rate", "interval", "probe", "still picture"};
  /* A stream's first request is the optional GET_MAX. Without an answer the camera is
   * asked, for half a second at most, whether it answers at all. If it had to miss the
   * next request as well, a program that gives a start 5 s to end would give up. */
  static const struct { int calls, asked; unsigned waited_ms; } silent[] = {
    {1, 1, 5500}, {1, 1, 5500}, {1, 0, 5000}, {2, 0, 10000}
  };
  uvc_still_frame_res_t size = {.bResolutionIndex = 3, .wWidth = 1280, .wHeight = 720};
  uvc_still_frame_desc_t still = {.imageSizePatterns = &size};
  int way;
  size_t i;

  for (way = 0; way < 4; ++way) {
    uvc_stream_ctrl_t fast;
    unsigned char fast_sent[sizeof(sent)];
    int fast_calls = 0;

    for (i = 0; i < sizeof(times) / sizeof(times[0]); ++i) {
      uvc_device_handle_t devh;
      uvc_device_info_t info;
      uvc_streaming_interface_t stream_if;
      uvc_format_desc_t formats[2];
      uvc_frame_desc_t frames[2];
      uvc_still_ctrl_t picture = {0};
      uvc_stream_ctrl_t ctrl;
      uvc_error_t result;

      memset(&ctrl, 0, sizeof(ctrl));
      ctrl.bInterfaceNumber = 2;
      ctrl.bFormatIndex = 4;
      ctrl.bFrameIndex = 1;
      ctrl.dwFrameInterval = 333333;
      reset_mock(way == 3 ? MOCK_STILL_CAMERA_SIZES : MOCK_SUCCESS);
      make_graph(&devh, &info, &stream_if, formats, frames);
      cur_payload = max_payload = 3072;
      answer_ms = times[i];
      if (way == 0) {
        result = uvc_get_stream_ctrl_format_size(&devh, &ctrl, UVC_FRAME_FORMAT_H264,
                                                 1920, 1080, 30);
      } else if (way == 1) {
        result = uvc_get_stream_ctrl_format_size_interval(&devh, &ctrl,
            UVC_FRAME_FORMAT_H264, 1920, 1080, 333333);
      } else if (way == 2) {
        result = uvc_probe_stream_ctrl(&devh, &ctrl);
      } else {
        expected_length = 11;
        selector = UVC_VS_STILL_PROBE_CONTROL;
        stream_if.bStillCaptureMethod = 2;
        formats[0].still_frame_desc = &still;
        result = uvc_get_still_ctrl_format_size(&devh, &ctrl, &picture, 1280, 720);
      }
      printf("%s, answers after %u ms: result=%d requests=%d waited=%u ms\n", ways[way],
             answer_ms, result, call_count, waited_ms);
      CHECK(!unexpected_call && !unlimited);
      if (answer_ms == NEVER) {
        CHECK(result == UVC_ERROR_TIMEOUT && call_count == silent[way].calls);
        CHECK(asked == silent[way].asked && waited_ms == silent[way].waited_ms);
        CHECK(devh.unanswered);
        continue;
      }
      CHECK(result == UVC_SUCCESS && !waited_ms && !asked && !devh.unanswered);
      if (i == 0) {
        fast = ctrl;
        memcpy(fast_sent, sent, sizeof(sent));
        fast_calls = call_count;
      }
      CHECK(call_count == fast_calls && !memcmp(sent, fast_sent, sizeof(sent)));
      CHECK(!memcmp(&ctrl, &fast, sizeof(ctrl)));
    }
  }

  /* One that ignores nothing but GET_MAX is set up all the same. */
  for (way = 0; way < 2; ++way) {
    uvc_device_handle_t devh;
    uvc_device_info_t info;
    uvc_streaming_interface_t stream_if;
    uvc_format_desc_t formats[2];
    uvc_frame_desc_t frames[2];
    uvc_stream_ctrl_t ctrl = {0};

    reset_mock(MOCK_IGNORES_MAX);
    make_graph(&devh, &info, &stream_if, formats, frames);
    cur_payload = 3072;
    CHECK((way ? uvc_get_stream_ctrl_format_size_interval(&devh, &ctrl,
                     UVC_FRAME_FORMAT_H264, 1920, 1080, 333333)
               : uvc_get_stream_ctrl_format_size(&devh, &ctrl, UVC_FRAME_FORMAT_H264,
                                                 1920, 1080, 30)) == UVC_SUCCESS);
    CHECK(!unexpected_call && !unlimited && call_count == 3 && asked == 1);
    CHECK(waited_ms == 5000 && !devh.unanswered);
    CHECK(ctrl.bFormatIndex == 4 && ctrl.dwMaxPayloadTransferSize == 3072);
  }

  /* One whose video part hangs is as silent as one that answers nothing. */
  for (way = 0; way < 2; ++way) {
    uvc_device_handle_t devh;
    uvc_device_info_t info;
    uvc_streaming_interface_t stream_if;
    uvc_format_desc_t formats[2];
    uvc_frame_desc_t frames[2];
    uvc_stream_ctrl_t ctrl = {0};
    uvc_error_t result;

    reset_mock(MOCK_NO_VIDEO);
    make_graph(&devh, &info, &stream_if, formats, frames);
    result = way ? uvc_get_stream_ctrl_format_size_interval(&devh, &ctrl,
                       UVC_FRAME_FORMAT_H264, 1920, 1080, 333333)
                 : uvc_get_stream_ctrl_format_size(&devh, &ctrl, UVC_FRAME_FORMAT_H264,
                                                   1920, 1080, 30);
    printf("%s, answers no video request: result=%d requests=%d waited=%u ms\n", ways[way],
           result, call_count, waited_ms);
    CHECK(!unexpected_call && !unlimited && result == UVC_ERROR_TIMEOUT);
    CHECK(call_count == silent[way].calls && asked == silent[way].asked);
    CHECK(waited_ms == silent[way].waited_ms && devh.unanswered);
  }
  return EXIT_SUCCESS;
}

static int check_explicit_empty(void) {
  uvc_device_info_t info = {0};
  uvc_device_handle_t devh = {.info = &info};
  uvc_stream_ctrl_t ctrl = {.bInterfaceNumber = 2, .bFormatIndex = 4,
      .bFrameIndex = 1, .dwFrameInterval = 333667, .dwMaxPayloadTransferSize = 3072};

  reset_mock(MOCK_SUCCESS);
  answer = EMPTY;
  CHECK(uvc_probe_stream_ctrl(&devh, &ctrl) == UVC_SUCCESS);
  CHECK(!unexpected_call && call_count == 2 && proposed == 3072);
  CHECK(ctrl.dwFrameInterval == 333667);
  CHECK(ctrl.dwMaxPayloadTransferSize == 3072);
  return EXIT_SUCCESS;
}

static int check_probe_lengths(void) {
  static const struct { uint16_t version, length; } rows[] = {
    {0x0100, 26}, {0x010a, 26}, {0x0110, 34}, {0x011a, 34}, {0x0150, 48}
  };
  uvc_device_info_t info = {0};
  uvc_device_handle_t devh = {.info = &info};

  for (size_t i = 0; i < sizeof(rows) / sizeof(rows[0]); ++i) {
    info.ctrl_if.bcdUVC = rows[i].version;
    for (int probe = 0; probe <= 1; ++probe) {
      uvc_stream_ctrl_t ctrl = {.bInterfaceNumber = 2, .bFormatIndex = 4,
          .dwClockFrequency = 0x12345678, .bmFramingInfo = 5, .bPreferredVersion = 6,
          .bMinVersion = 7, .bMaxVersion = 8};
      reset_mock(MOCK_SUCCESS);
      expected_length = rows[i].length;
      selector = probe ? UVC_VS_PROBE_CONTROL : UVC_VS_COMMIT_CONTROL;
      CHECK(uvc_query_stream_ctrl(&devh, &ctrl, probe, UVC_SET_CUR) == UVC_SUCCESS);
      CHECK(sent[2] == 4);
      if (expected_length >= 34) {
        const uint8_t fields[] = {0x78, 0x56, 0x34, 0x12, 5, 6, 7, 8};
        CHECK(!memcmp(sent + 26, fields, sizeof(fields)));
      }
      for (int j = 34; j < expected_length; ++j)
        CHECK(sent[j] == 0);
      CHECK(uvc_query_stream_ctrl(&devh, &ctrl, probe, UVC_GET_CUR) == UVC_SUCCESS);
      CHECK(!unexpected_call && call_count == 2);
    }
  }
  return EXIT_SUCCESS;
}

static int check_probe_answers(void) {
  static const struct { uint16_t version, length; int answer; } rows[] = {
    {0x0110, 34, 26}, {0x0110, 34, 33}, {0x0110, 34, 34},
    {0x0150, 48, 26}, {0x0150, 48, 33}, {0x0150, 48, 34}, {0x0150, 48, 48}
  };
  uvc_device_info_t info = {0};
  uvc_device_handle_t devh = {.info = &info};
  info.ctrl_if.dwClockFrequency = 48000000;
  for (size_t i = 0; i < sizeof(rows) / sizeof(rows[0]); ++i) {
    uvc_stream_ctrl_t ctrl = {.bInterfaceNumber = 2, .bmFramingInfo = 5,
        .bPreferredVersion = 6, .bMinVersion = 7, .bMaxVersion = 8};
    reset_mock(MOCK_SUCCESS);
    info.ctrl_if.bcdUVC = rows[i].version;
    expected_length = rows[i].length;
    cur_result = rows[i].answer;
    cur_payload = 6144;
    CHECK(uvc_query_stream_ctrl(&devh, &ctrl, 1, UVC_GET_CUR) == UVC_SUCCESS);
    CHECK(ctrl.dwMaxPayloadTransferSize == 6144 && ctrl.dwClockFrequency == 48000000);
    CHECK(ctrl.bmFramingInfo == (cur_result >= 34 ? 1 : 5));
    CHECK(ctrl.bPreferredVersion == (cur_result >= 34 ? 2 : 6));
    CHECK(ctrl.bMinVersion == (cur_result >= 34 ? 3 : 7));
    CHECK(ctrl.bMaxVersion == (cur_result >= 34 ? 4 : 8));
    CHECK(!unexpected_call && call_count == 1);
  }
  return EXIT_SUCCESS;
}

static int check_probe_short(void) {
  static const struct { uint16_t version, length; } requests[] = {
    {0x0100, 26}, {0x0110, 34}, {0x0150, 48}
  };
  const int lengths[] = {0, 20, 1, 2, 25};
  uvc_device_info_t info = {0};
  uvc_device_handle_t devh = {.info = &info};
  for (size_t v = 0; v < sizeof(requests) / sizeof(requests[0]); ++v) {
    for (size_t i = 0; i < sizeof(lengths) / sizeof(lengths[0]); ++i) {
      uvc_stream_ctrl_t ctrl, before;
      memset(&ctrl, 0x5a, sizeof(ctrl));
      ctrl.bInterfaceNumber = 2;
      memcpy(&before, &ctrl, sizeof(ctrl));
      reset_mock(MOCK_SUCCESS);
      info.ctrl_if.bcdUVC = requests[v].version;
      expected_length = requests[v].length;
      cur_result = lengths[i];
      CHECK(uvc_query_stream_ctrl(&devh, &ctrl, 1, UVC_GET_CUR) ==
            (cur_result ? UVC_ERROR_IO : UVC_SUCCESS));
      CHECK(!memcmp(&before, &ctrl, sizeof(ctrl)));
      CHECK(!unexpected_call && call_count == 1);
    }
  }
  return EXIT_SUCCESS;
}

static int check_probe_max(void) {
  uvc_device_handle_t devh;
  uvc_device_info_t info;
  uvc_streaming_interface_t stream_if;
  uvc_format_desc_t formats[2];
  uvc_frame_desc_t frames[2];
  uvc_stream_ctrl_t ctrl = {.dwMaxPayloadTransferSize = 944};

  make_graph(&devh, &info, &stream_if, formats, frames);
  info.ctrl_if.bcdUVC = 0x0150;
  reset_mock(MOCK_SUCCESS);
  expected_length = 48;
  max_result = 2;
  cur_payload = 6144;
  CHECK(uvc_get_stream_ctrl_format_size_interval(&devh, &ctrl, UVC_FRAME_FORMAT_H264,
                                                 1920, 1080, 333333) == UVC_SUCCESS);
  CHECK(!unexpected_call && call_count == 3 && !proposed);
  CHECK(ctrl.dwMaxPayloadTransferSize == 6144);
  return EXIT_SUCCESS;
}

static int check_payload_sizes(void) {
  static const struct { uint32_t max, cur, expected; } rows[] = {
    {944, 6144, 6144}, {384, 5120, 5120}, {800, 3072, 3072},
    {3072, 1024, 1024}, {0, 800, 800}, {3072, 0, 3072}, {800, 800, 800}
  };
  uvc_device_handle_t devh;
  uvc_device_info_t info;
  uvc_streaming_interface_t stream_if;
  uvc_format_desc_t formats[2];
  uvc_frame_desc_t frames[2];
  uvc_stream_ctrl_t ctrl = {0};

  make_graph(&devh, &info, &stream_if, formats, frames);
  for (size_t i = 0; i < sizeof(rows) / sizeof(rows[0]); ++i) {
    reset_mock(MOCK_SUCCESS);
    max_payload = rows[i].max;
    cur_payload = rows[i].cur;
    CHECK(uvc_get_stream_ctrl_format_size(&devh, &ctrl, UVC_FRAME_FORMAT_H264,
                                          1920, 1080, 30) == UVC_SUCCESS);
    CHECK(!unexpected_call && proposed == max_payload);
    CHECK(ctrl.dwMaxPayloadTransferSize == rows[i].expected);
  }
  for (answer = OTHER_FORMAT; answer <= OTHER_FRAME; ++answer)
    CHECK(uvc_get_stream_ctrl_format_size(&devh, &ctrl, UVC_FRAME_FORMAT_H264,
                                          1920, 1080, 30) == UVC_ERROR_INVALID_MODE);
  reset_mock(MOCK_SUCCESS);
  ctrl.dwMaxPayloadTransferSize = 3072;
  cur_payload = 3073;
  CHECK(uvc_probe_stream_ctrl(&devh, &ctrl) == UVC_ERROR_INVALID_MODE);
  CHECK(!unexpected_call && proposed == 3072 && ctrl.dwMaxPayloadTransferSize == 3073);
  return EXIT_SUCCESS;
}

static int check_unknown_max_at(uint16_t version, int length) {
  const int results[] = {LIBUSB_ERROR_PIPE, 0, 25};
  uvc_device_handle_t devh;
  uvc_device_info_t info;
  uvc_streaming_interface_t stream_if;
  uvc_format_desc_t formats[2];
  uvc_frame_desc_t frames[2];

  make_graph(&devh, &info, &stream_if, formats, frames);
  info.ctrl_if.bcdUVC = version;
  for (size_t i = 0; i < sizeof(results) / sizeof(results[0]); ++i) {
    for (int exact = 0; exact <= 1; ++exact) {
      uvc_stream_ctrl_t ctrl = {.dwMaxPayloadTransferSize = 384};
      reset_mock(MOCK_SUCCESS);
      expected_length = length;
      max_result = results[i];
      max_payload = 944;
      cur_payload = 6144;
      uvc_error_t result = exact
          ? uvc_get_stream_ctrl_format_size_interval(&devh, &ctrl, UVC_FRAME_FORMAT_H264,
                                                      1920, 1080, 333333)
          : uvc_get_stream_ctrl_format_size(&devh, &ctrl, UVC_FRAME_FORMAT_H264,
                                             1920, 1080, 30);
      CHECK(!unexpected_call && call_count == 3 && proposed == 0);
      CHECK(result == UVC_SUCCESS && ctrl.dwMaxPayloadTransferSize == 6144);
    }
  }
  return EXIT_SUCCESS;
}

static int check_unknown_max(void) {
  CHECK(check_unknown_max_at(0x0100, 26) == EXIT_SUCCESS);
  CHECK(check_unknown_max_at(0x0110, 34) == EXIT_SUCCESS);
  CHECK(check_unknown_max_at(0x0150, 48) == EXIT_SUCCESS);
  return EXIT_SUCCESS;
}

static int check_payload_start(void) {
  uvc_device_handle_t devh;
  uvc_device_info_t info;
  uvc_streaming_interface_t stream_if;
  uvc_format_desc_t formats[2];
  uvc_frame_desc_t frames[2];
  struct libusb_endpoint_descriptor ep = {.bEndpointAddress = 0x81, .wMaxPacketSize = 1024};
  struct libusb_interface_descriptor alts[] = {
    {.bInterfaceNumber = 2},
    {.bInterfaceNumber = 2, .bAlternateSetting = 1, .bNumEndpoints = 1, .endpoint = &ep}
  };
  struct libusb_interface iface = {.altsetting = alts, .num_altsetting = 2};
  struct libusb_config_descriptor config = {.bNumInterfaces = 1, .interface = &iface};
  uvc_stream_handle_t stream = {.devh = &devh, .stream_if = &stream_if};

  make_graph(&devh, &info, &stream_if, formats, frames);
  info.config = &config;
  stream_if.bEndpointAddress = 0x81;
  frames[0].dwMaxVideoFrameBufferSize = 8192;
  for (int large = 0; large <= 1; ++large) {
    reset_mock(MOCK_SUCCESS);
    max_payload = large ? 944 : 0;
    cur_payload = large ? 6144 : 0;
    CHECK(uvc_get_stream_ctrl_format_size(&devh, &stream.cur_ctrl, UVC_FRAME_FORMAT_H264,
                                          1920, 1080, 30) == UVC_SUCCESS);
    CHECK(!unexpected_call && stream.cur_ctrl.dwMaxPayloadTransferSize == cur_payload);
    CHECK(!pthread_mutex_init(&stream.cb_mutex, NULL));
    uvc_error_t result = uvc_stream_start(&stream, NULL, NULL, 0);
    CHECK(!pthread_mutex_destroy(&stream.cb_mutex));
    CHECK(result == UVC_ERROR_INVALID_MODE && !allocations);
  }
  return EXIT_SUCCESS;
}

static int check_selection(enum uvc_frame_format format, uint8_t expected_index) {
  uvc_device_handle_t devh;
  uvc_device_info_t info;
  uvc_streaming_interface_t stream_if;
  uvc_format_desc_t formats[2];
  uvc_frame_desc_t frames[2];
  uvc_stream_ctrl_t ctrl = {0};

  make_graph(&devh, &info, &stream_if, formats, frames);
  reset_mock(MOCK_SUCCESS);
  CHECK(uvc_get_stream_ctrl_format_size(&devh, &ctrl, format,
                                        1920, 1080, 30) == UVC_SUCCESS);
  CHECK(ctrl.bInterfaceNumber == 2);
  CHECK(ctrl.bFormatIndex == expected_index);
  CHECK(ctrl.bFrameIndex == 1);
  CHECK(ctrl.dwFrameInterval == 333333);
  CHECK(call_count == 3 && unexpected_call == 0);
  return EXIT_SUCCESS;
}

/* Interfaces 1 and 2 both have a format 4 with a frame 1. The camera reports
 * no size limit for interface 2, so only that interface's frame may set it. */
static int check_interface_fallback(void) {
  uvc_device_handle_t devh;
  uvc_device_info_t info;
  uvc_streaming_interface_t own, other;
  uvc_format_desc_t formats[2], other_formats[2];
  uvc_frame_desc_t frames[2], other_frames[2];
  int own_first;

  for (own_first = 0; own_first < 2; ++own_first) {
    uvc_stream_ctrl_t ctrl = {0};

    make_graph(&devh, &info, &other, other_formats, other_frames);
    make_graph(&devh, &info, &own, formats, frames);
    other.bInterfaceNumber = 1;
    other_frames[0].wWidth = 1280;
    other_frames[0].wHeight = 720;
    other_frames[0].dwMaxVideoFrameBufferSize = 1843200;
    other_frames[0].dwMaxBitRate = 5120;
    frames[0].dwMaxVideoFrameBufferSize = 4147200;
    frames[0].dwMaxBitRate = 3072;
    info.stream_ifs = NULL;
    DL_APPEND(info.stream_ifs, (own_first ? &own : &other));
    DL_APPEND(info.stream_ifs, (own_first ? &other : &own));

    /* A smaller payload than the maximum is a valid answer, not a gap. */
    reset_mock(MOCK_SUCCESS);
    max_payload = 3072;
    cur_payload = 1024;
    CHECK(uvc_get_stream_ctrl_format_size(&devh, &ctrl, UVC_FRAME_FORMAT_H264,
                                          1920, 1080, 30) == UVC_SUCCESS);
    CHECK(ctrl.bInterfaceNumber == 2 && ctrl.dwMaxPayloadTransferSize == 1024);
    printf("own_first=%d frame limit=%u\n", own_first, ctrl.dwMaxVideoFrameSize);
    CHECK(ctrl.dwMaxVideoFrameSize == 4147200);

    cur_payload = 0;
    ctrl.dwMaxPayloadTransferSize = 3072;
    CHECK(uvc_probe_stream_ctrl(&devh, &ctrl) == UVC_SUCCESS);
    CHECK(ctrl.dwMaxVideoFrameSize == 4147200);
    CHECK(ctrl.dwMaxPayloadTransferSize == 3072);
    /* The public lookup has no interface to go by: the first match wins. */
    CHECK(uvc_find_frame_desc(&devh, 4, 1) ==
          (own_first ? &frames[0] : &other_frames[0]));

    /* Without a frame, or an interface, of its own the limit stays unknown. */
    formats[0].frame_descs = NULL;
    CHECK(uvc_find_frame_desc(&devh, 4, 1) == &other_frames[0]);
    CHECK(uvc_probe_stream_ctrl(&devh, &ctrl) == UVC_SUCCESS);
    CHECK(!ctrl.dwMaxVideoFrameSize && !ctrl.dwMaxPayloadTransferSize);
    info.stream_ifs = NULL;
    CHECK(uvc_probe_stream_ctrl(&devh, &ctrl) == UVC_SUCCESS);
    CHECK(!ctrl.dwMaxVideoFrameSize && !ctrl.dwMaxPayloadTransferSize);
    CHECK(unexpected_call == 0);
  }
  return EXIT_SUCCESS;
}

static int check_near_match(void) {
  uvc_device_handle_t devh;
  uvc_device_info_t info;
  uvc_streaming_interface_t stream_if;
  uvc_format_desc_t formats[2];
  uvc_frame_desc_t frames[2];
  uvc_stream_ctrl_t ctrl = {0};

  make_graph(&devh, &info, &stream_if, formats, frames);
  formats[0].guidFormat[15] ^= 1;
  reset_mock(MOCK_SUCCESS);
  CHECK(uvc_get_stream_ctrl_format_size(&devh, &ctrl, UVC_FRAME_FORMAT_H264,
                                        1920, 1080, 30) ==
        UVC_ERROR_INVALID_MODE);
  CHECK(call_count == 0 && unexpected_call == 0);
  return EXIT_SUCCESS;
}

/* A format whose id is all zeros is none we know, so no request may select it,
 * not even one for a whole group of formats. Nothing is claimed or sent. */
static int check_null_format_id(void) {
  static const enum uvc_frame_format groups[] = {
    UVC_FRAME_FORMAT_ANY, UVC_FRAME_FORMAT_UNCOMPRESSED, UVC_FRAME_FORMAT_COMPRESSED
  };
  uvc_device_handle_t devh;
  uvc_device_info_t info;
  uvc_streaming_interface_t stream_if;
  uvc_format_desc_t formats[2];
  uvc_frame_desc_t frames[2];
  size_t i;

  make_graph(&devh, &info, &stream_if, formats, frames);
  devh.claimed = 0;
  memset(formats[0].guidFormat, 0, 16);
  memset(formats[1].guidFormat, 0, 16);
  for (i = 0; i < sizeof(groups) / sizeof(groups[0]); ++i) {
    uvc_stream_ctrl_t ctrl = {0};

    reset_mock(MOCK_SUCCESS);
    CHECK(uvc_get_stream_ctrl_format_size(&devh, &ctrl, groups[i], 1920, 1080, 30) ==
          UVC_ERROR_INVALID_MODE);
    CHECK(call_count == 0 && claims == 0 && devh.claimed == 0);
  }
  return EXIT_SUCCESS;
}

/* The public lookup from the id in a format descriptor to our format value. */
static int check_format_ids(void) {
  static const struct { char code[5]; enum uvc_frame_format format; } ids[] = {
    {"H264", UVC_FRAME_FORMAT_H264}, {"H265", UVC_FRAME_FORMAT_H265},
    {"YUY2", UVC_FRAME_FORMAT_YUYV}, {"NV12", UVC_FRAME_FORMAT_NV12},
    {"P010", UVC_FRAME_FORMAT_P010}, {"I420", UVC_FRAME_FORMAT_I420},
    {"NV21", UVC_FRAME_FORMAT_NV21}, {"Y800", UVC_FRAME_FORMAT_GRAY8},
    {"Y8  ", UVC_FRAME_FORMAT_GRAY8}, {"Y16 ", UVC_FRAME_FORMAT_GRAY16},
    {"Y8 X", UVC_FRAME_FORMAT_UNKNOWN}
  };
  uint8_t id[16] = {0, 0, 0, 0, 0, 0, 0x10, 0, 0x80, 0, 0, 0xaa, 0, 0x38, 0x9b, 0x71};
  uint8_t none[16] = {0};
  size_t i;

  for (i = 0; i < sizeof(ids) / sizeof(ids[0]); ++i) {
    memcpy(id, ids[i].code, 4);
    printf("%s: format %d\n", ids[i].code, uvc_frame_format_for_guid(id));
    CHECK(uvc_frame_format_for_guid(id) == ids[i].format);
  }
  CHECK(uvc_frame_format_for_guid(none) == UVC_FRAME_FORMAT_UNKNOWN);
  return EXIT_SUCCESS;
}

static int check_probe_error(enum mock_mode selected_mode,
                             uvc_error_t expected) {
  uvc_device_handle_t devh;
  uvc_device_info_t info;
  uvc_stream_ctrl_t ctrl = {0};

  memset(&devh, 0, sizeof(devh));
  memset(&info, 0, sizeof(info));
  devh.info = &info;
  ctrl.bInterfaceNumber = 2;
  ctrl.bFormatIndex = 4;
  ctrl.bFrameIndex = 1;
  reset_mock(selected_mode);
  {
    uvc_error_t result = uvc_probe_stream_ctrl(&devh, &ctrl);
    if (result != expected)
      fprintf(stderr, "observed=%d required=%d\n", result, expected);
    CHECK(result == expected);
  }
  CHECK(unexpected_call == 0);
  CHECK(call_count == (selected_mode == MOCK_SET_ERROR ? 1 : 2));
  return EXIT_SUCCESS;
}

/* The exact request passes a failed transfer on and keeps the interface. Once the
 * camera has taken the request, a failed read hands back no interval. */
static int check_exact_error(enum mock_mode selected_mode, uvc_error_t expected) {
  uvc_device_handle_t devh;
  uvc_device_info_t info;
  uvc_streaming_interface_t stream_if;
  uvc_format_desc_t formats[2];
  uvc_frame_desc_t frames[2];
  uvc_stream_ctrl_t ctrl = {0};
  int set_failed = selected_mode == MOCK_SET_ERROR;

  make_graph(&devh, &info, &stream_if, formats, frames);
  devh.claimed = 0;
  reset_mock(selected_mode);
  CHECK(uvc_get_stream_ctrl_format_size_interval(&devh, &ctrl, UVC_FRAME_FORMAT_H264,
                                                 1920, 1080, 333333) == expected);
  CHECK(unexpected_call == 0 && call_count == (set_failed ? 2 : 3));
  CHECK(claims == 1 && attaches == 0 && devh.claimed == 1U << 2);
  CHECK(ctrl.dwFrameInterval == (set_failed ? 333333 : 0));
  return EXIT_SUCCESS;
}

/* A second frame 2 like frame 1 except for this, listed after it. */
enum twin {
  ALONE, SAME, OTHER_RATES, CAPABILITIES, MIN_BIT_RATE, MAX_BIT_RATE, BUFFER,
  LINE, LOWER_MAX_BIT_RATE,
  INTERFACE, /* frame 1 again, on interface 1, listed first */
  INTERFACE_LAST
};

/* One request for an exact interval at 1920x1080 H.264. Every frame offers
 * list or, without one, the range {min, max, step}. Interface 2 is free. */
static const struct exact_row {
  const char *group, *name;
  uint32_t ask, list[4], range[3];
  uint32_t twin_list[4]; /* list when zero */
  enum twin twin;
  enum uvc_frame_format format; /* H.264 when zero */
  int width;                    /* 1920 when zero */
  int height;                   /* 1080 when zero */
  enum answer answer;
  uint32_t payload; /* GET_CUR's answer to a maximum of 3072 */
  int claim;        /* the claim's result */
  uvc_error_t result;
  uint32_t got; /* the interval handed back */
  int frame;    /* the frame selected, 0 if the camera is never asked */
  const char *ids[2]; /* of formats 4 and 5, H264 and H265 when NULL */
} exact_rows[] = {
  {"exact_interval", "listed_2997", .ask = 333667, .list = {333333, 340000, 333667}, .got = 333667, .frame = 1},
  {"exact_interval", "listed_30", .ask = 333333, .list = {333667, 333333}, .got = 333333, .frame = 1},
  {"exact_interval", "listed_5994", .ask = 166833, .list = {166666, 166833}, .got = 166833, .frame = 1},
  {"exact_interval", "stepped_2997", .ask = 333667, .range = {166833, 500501, 166834}, .got = 333667, .frame = 1},
  {"exact_interval", "stepped_5994", .ask = 166833, .range = {166833, 500501, 166834}, .got = 166833, .frame = 1},
  {"exact_interval", "stepped_max", .ask = 500501, .range = {166833, 500501, 166834}, .got = 500501, .frame = 1},
  {"exact_interval", "stepped_widest", .ask = UINT32_MAX, .range = {1, UINT32_MAX, 2}, .got = UINT32_MAX, .frame = 1},
  {"exact_interval", "single_no_step", .ask = 333667, .range = {333667, 333667, 0}, .got = 333667, .frame = 1},
  {"exact_interval", "smaller_payload", .ask = 333667, .list = {333667}, .payload = 1024, .got = 333667, .frame = 1},
  {"exact_interval", "after_placeholder", .ask = 333667, .list = {333333, 1, 333667}, .got = 333667, .frame = 1},
  {"exact_interval", "stepped_widest_step", .ask = 0x80000002, .range = {1, UINT32_MAX, 0x80000001}, .got = 0x80000002, .frame = 1},
  {"exact_interval", "no_step_min", .ask = 166833, .range = {166833, 500501, 0}, .got = 166833, .frame = 1},
  {"exact_interval", "high_min", .ask = 0x80000000, .range = {0x80000000, UINT32_MAX, 1}, .got = 0x80000000, .frame = 1},
  {"exact_interval", "second_codec", .ask = 333667, .list = {333667}, .format = UVC_FRAME_FORMAT_H265, .got = 333667, .frame = 1},

  {"exact_refusal", "zero", .ask = 0, .list = {333667}, .result = UVC_ERROR_INVALID_PARAM},
  {"exact_refusal", "placeholder", .ask = 1, .list = {1, 333667}, .result = UVC_ERROR_INVALID_PARAM},
  {"exact_refusal", "one_tick_off", .ask = 333667, .list = {333666, 333668}, .result = UVC_ERROR_INVALID_MODE},
  {"exact_refusal", "off_step", .ask = 333668, .range = {166833, 500501, 166834}, .result = UVC_ERROR_INVALID_MODE},
  {"exact_refusal", "below_min", .ask = 166832, .range = {166833, 500501, 1}, .result = UVC_ERROR_INVALID_MODE},
  {"exact_refusal", "above_max", .ask = 500502, .range = {166833, 500501, 1}, .result = UVC_ERROR_INVALID_MODE},
  {"exact_refusal", "swapped_bounds", .ask = 333667, .range = {500501, 166833, 1}, .result = UVC_ERROR_INVALID_MODE},
  {"exact_refusal", "zero_min", .ask = 333667, .range = {0, 500501, 1}, .result = UVC_ERROR_INVALID_MODE},
  {"exact_refusal", "below_high_min", .ask = 0x7fffffff, .range = {0x80000000, UINT32_MAX, 1}, .result = UVC_ERROR_INVALID_MODE},
  {"exact_refusal", "no_step", .ask = 333667, .range = {166833, 500501, 0}, .result = UVC_ERROR_INVALID_MODE},
  {"exact_refusal", "other_size", .ask = 333667, .list = {333667}, .width = 1280, .result = UVC_ERROR_INVALID_MODE},
  {"exact_refusal", "other_height", .ask = 333667, .list = {333667}, .height = 720, .result = UVC_ERROR_INVALID_MODE},
  {"exact_refusal", "other_codec", .ask = 333667, .list = {333667}, .format = UVC_FRAME_FORMAT_MJPEG, .result = UVC_ERROR_INVALID_MODE},
  {"exact_refusal", "busy_interface", .ask = 333667, .list = {333667}, .claim = LIBUSB_ERROR_BUSY, .result = UVC_ERROR_BUSY},
  {"exact_refusal", "unplugged", .ask = 333667, .list = {333667}, .claim = LIBUSB_ERROR_NO_DEVICE, .result = UVC_ERROR_NO_DEVICE},

  {"exact_competing", "same", .ask = 333667, .list = {333667}, .twin = SAME, .got = 333667, .frame = 1},
  {"exact_competing", "same_at_this_rate", .ask = 333667, .list = {333667}, .twin = OTHER_RATES, .twin_list = {166833, 333667}, .got = 333667, .frame = 1},
  {"exact_competing", "only_second", .ask = 333667, .list = {333333}, .twin = MAX_BIT_RATE, .twin_list = {333667}, .got = 333667, .frame = 2},
  {"exact_competing", "only_own_interface", .ask = 333667, .list = {333667}, .twin = INTERFACE, .twin_list = {333333}, .got = 333667, .frame = 1},
  {"exact_competing", "own_interface_first", .ask = 333667, .list = {333667}, .twin = INTERFACE_LAST, .twin_list = {333333}, .got = 333667, .frame = 1},
  {"exact_competing", "capabilities", .ask = 333667, .list = {333667}, .twin = CAPABILITIES, .result = UVC_ERROR_INVALID_MODE},
  {"exact_competing", "min_bit_rate", .ask = 333667, .list = {333667}, .twin = MIN_BIT_RATE, .result = UVC_ERROR_INVALID_MODE},
  {"exact_competing", "max_bit_rate", .ask = 333667, .list = {333667}, .twin = MAX_BIT_RATE, .result = UVC_ERROR_INVALID_MODE},
  {"exact_competing", "lower_max_bit_rate", .ask = 333667, .list = {333667}, .twin = LOWER_MAX_BIT_RATE, .result = UVC_ERROR_INVALID_MODE},
  {"exact_competing", "buffer", .ask = 333667, .list = {333667}, .twin = BUFFER, .result = UVC_ERROR_INVALID_MODE},
  {"exact_competing", "line", .ask = 333667, .list = {333667}, .twin = LINE, .result = UVC_ERROR_INVALID_MODE},
  {"exact_competing", "two_codecs", .ask = 333667, .list = {333667}, .format = UVC_FRAME_FORMAT_COMPRESSED, .result = UVC_ERROR_INVALID_MODE},
  {"exact_competing", "two_interfaces", .ask = 333667, .list = {333667}, .twin = INTERFACE, .result = UVC_ERROR_INVALID_MODE},
  /* Formats that upstream v0.0.10 taught the library. Before, only the first was known. */
  {"exact_competing", "yuy2_and_i420", .ask = 333667, .list = {333667}, .format = UVC_FRAME_FORMAT_UNCOMPRESSED, .ids = {"YUY2", "I420"}, .result = UVC_ERROR_INVALID_MODE},
  {"exact_competing", "yuy2_and_nv21", .ask = 333667, .list = {333667}, .format = UVC_FRAME_FORMAT_UNCOMPRESSED, .ids = {"YUY2", "NV21"}, .result = UVC_ERROR_INVALID_MODE},
  {"exact_competing", "y800_and_y8", .ask = 333667, .list = {333667}, .format = UVC_FRAME_FORMAT_GRAY8, .ids = {"Y800", "Y8  "}, .result = UVC_ERROR_INVALID_MODE},
  {"exact_competing", "yuy2_by_name", .ask = 333667, .list = {333667}, .format = UVC_FRAME_FORMAT_YUYV, .ids = {"YUY2", "I420"}, .got = 333667, .frame = 1},

  {"exact_readback", "changed_interval", .ask = 333667, .list = {333667}, .answer = OTHER_INTERVAL, .got = 400000, .frame = 1},
  {"exact_readback", "zero_interval", .ask = 333667, .list = {333667}, .answer = ZERO_INTERVAL, .got = 0, .frame = 1},
  {"exact_readback", "empty_answer", .ask = 333667, .list = {333667}, .answer = EMPTY, .got = 0, .frame = 1},
  {"exact_readback", "changed_format", .ask = 333667, .list = {333667}, .answer = OTHER_FORMAT, .result = UVC_ERROR_INVALID_MODE, .got = 333667, .frame = 1},
  {"exact_readback", "changed_frame", .ask = 333667, .list = {333667}, .answer = OTHER_FRAME, .result = UVC_ERROR_INVALID_MODE, .got = 333667, .frame = 1},
  /* The maximum can still be the one of a smaller mode that was set before. */
  {"exact_readback", "larger_payload", .ask = 333667, .list = {333667}, .payload = 3073, .got = 333667, .frame = 1},
};

static void offer(uvc_frame_desc_t *frame, const uint32_t list[4], const uint32_t range[3]) {
  frame->intervals = list[0] ? (uint32_t *) list : NULL;
  frame->dwMinFrameInterval = range[0];
  frame->dwMaxFrameInterval = range[1];
  frame->dwFrameIntervalStep = range[2];
}

static int check_exact(const struct exact_row *r) {
  uvc_device_handle_t devh;
  uvc_device_info_t info;
  uvc_streaming_interface_t own, other;
  uvc_format_desc_t formats[2], other_formats[2];
  uvc_frame_desc_t frames[2], other_frames[2], twin;
  uvc_stream_ctrl_t ctrl, before;
  const uint32_t *twin_list = r->twin_list[0] ? r->twin_list : r->list;
  uvc_error_t result;

  make_graph(&devh, &info, &other, other_formats, other_frames);
  make_graph(&devh, &info, &own, formats, frames);
  devh.claimed = 0;
  offer(&frames[0], r->list, r->range);
  offer(&frames[1], r->list, r->range);
  offer(&other_frames[0], twin_list, r->range);
  twin = frames[0];
  twin.bFrameIndex = 2;
  offer(&twin, twin_list, r->range);
  twin.bmCapabilities += r->twin == CAPABILITIES;
  twin.dwMinBitRate += r->twin == MIN_BIT_RATE;
  twin.dwMaxBitRate += r->twin == MAX_BIT_RATE;
  twin.dwMaxVideoFrameBufferSize += r->twin == BUFFER;
  twin.dwBytesPerLine += r->twin == LINE;
  frames[0].dwMaxBitRate += r->twin == LOWER_MAX_BIT_RATE;
  if (r->format == UVC_FRAME_FORMAT_H265) { /* listed second, also as format 4 */
    formats[0].bFormatIndex = 5;
    formats[1].bFormatIndex = 4;
  }
  if (r->ids[0]) {
    memcpy(formats[0].guidFormat, r->ids[0], 4);
    memcpy(formats[1].guidFormat, r->ids[1], 4);
  }
  other.bInterfaceNumber = 1;
  info.stream_ifs = NULL;
  if (r->twin == INTERFACE)
    DL_APPEND(info.stream_ifs, &other);
  DL_APPEND(info.stream_ifs, &own);
  if (r->twin == INTERFACE_LAST)
    DL_APPEND(info.stream_ifs, &other);
  formats[0].frame_descs = NULL;
  DL_APPEND(formats[0].frame_descs, &frames[0]);
  if (r->twin != ALONE && r->twin < INTERFACE)
    DL_APPEND(formats[0].frame_descs, &twin);

  reset_mock(MOCK_SUCCESS);
  answer = r->answer;
  claim_result = r->claim;
  max_payload = 3072;
  cur_payload = r->payload ? r->payload : 3072;
  memset(&ctrl, 0x5a, sizeof(ctrl));
  memcpy(&before, &ctrl, sizeof(ctrl));
  result = uvc_get_stream_ctrl_format_size_interval(&devh, &ctrl,
      r->format ? r->format : UVC_FRAME_FORMAT_H264, r->width ? r->width : 1920,
      r->height ? r->height : 1080, r->ask);
  printf("%s: asked %u, sent %u, result %d, handed back %u\n", r->name, r->ask,
         (unsigned) DW_TO_UINT32(last_interval), result, ctrl.dwFrameInterval);
  CHECK(result == r->result && unexpected_call == 0);
  if (!r->frame) {
    /* Refused before the camera is asked. Only a busy interface is tried, and
     * its driver is put back. */
    CHECK(call_count == 0 && devh.claimed == 0);
    CHECK(claims == (r->claim != 0) && detaches == claims && attaches == claims);
    CHECK(claims || !memcmp(&ctrl, &before, sizeof(ctrl)));
    return EXIT_SUCCESS;
  }
  CHECK(call_count == 3 && claims == 1 && attaches == 0 && devh.claimed == 1U << 2);
  CHECK(last_hint == 1 && last_format == 4 && last_frame == r->frame);
  CHECK((uint32_t) DW_TO_UINT32(last_interval) == r->ask);
  CHECK(ctrl.bInterfaceNumber == 2 && ctrl.dwFrameInterval == r->got);
  CHECK(result != UVC_SUCCESS || (ctrl.bFormatIndex == 4 && ctrl.bFrameIndex == r->frame));
  CHECK(r->answer == EMPTY || ctrl.dwMaxPayloadTransferSize == cur_payload);
  return EXIT_SUCCESS;
}

/* Runs a group, or one row by name. Returns the number of rows, or -1. */
static int check_exact_rows(const char *name) {
  int rows = 0, failed = 0;
  size_t i;

  for (i = 0; i < sizeof(exact_rows) / sizeof(exact_rows[0]); ++i) {
    if (strcmp(name, exact_rows[i].group) && strcmp(name, exact_rows[i].name))
      continue;
    ++rows;
    if (check_exact(&exact_rows[i]) != EXIT_SUCCESS) {
      fprintf(stderr, "row %s failed\n", exact_rows[i].name);
      failed = 1;
    }
  }
  return failed ? -1 : rows;
}

/* Whole rates keep their meaning: truncated division, first match, the camera's
 * answer, and the request itself when the camera sends no answer. */
static int check_integer_rates(void) {
  static const struct { int fps; uint32_t listed, stepped; } rates[] = {
    {25, 400000, 400000}, {30, 333333, 333333}, {50, 200000, 200000},
    {60, 166666, 166666}, {29, 333667, 344827}, {59, 166833, 169491}
  };
  static const uint32_t list[7] =
    {400000, 333667, 333333, 200000, 166833, 166666, 0};
  static const uint32_t range[3] = {166666, 400000, 1}, none[4] = {0};
  uvc_device_handle_t devh;
  uvc_device_info_t info;
  uvc_streaming_interface_t stream_if;
  uvc_format_desc_t formats[2];
  uvc_frame_desc_t frames[2];
  size_t i;
  int stepped;

  make_graph(&devh, &info, &stream_if, formats, frames);
  for (stepped = 0; stepped < 2; ++stepped) {
    offer(&frames[0], stepped ? none : list, range);
    for (i = 0; i < sizeof(rates) / sizeof(rates[0]); ++i) {
      uint32_t want = stepped ? rates[i].stepped : rates[i].listed;
      uvc_stream_ctrl_t ctrl = {0};
      enum answer a;

      for (a = ECHO; a <= EMPTY; a = a == ECHO ? OTHER_INTERVAL : a + 1) {
        reset_mock(MOCK_SUCCESS);
        answer = a;
        CHECK(uvc_get_stream_ctrl_format_size(&devh, &ctrl, UVC_FRAME_FORMAT_H264,
                                              1920, 1080, rates[i].fps) == UVC_SUCCESS);
        CHECK(call_count == 3 && unexpected_call == 0 && last_hint == 1);
        CHECK((uint32_t) DW_TO_UINT32(last_interval) == want);
        CHECK(ctrl.dwFrameInterval == (a == OTHER_INTERVAL ? 400000 :
                                       a == ZERO_INTERVAL ? 0 : want));
      }
      printf("%s fps=%d interval=%u\n", stepped ? "stepped" : "listed", rates[i].fps, want);
    }
  }
  return EXIT_SUCCESS;
}

/* Whole rates that a range cannot answer by dividing: rate 0, and a step of 0.
 * Requests that never needed the step, and rate 0 in a list, keep their answer.
 * Such a frame is passed over, so a second one of the same size can still serve.
 * A claim that fails ends the request with its error before the camera is asked. */
static const struct refusal_row {
  const char *name;
  int fps;
  uint32_t list[4], range[3];
  uint32_t next[4]; /* what frame 2 lists, if there is one */
  uvc_error_t result;
  uint32_t sent; /* the interval requested, 0 if none */
  int claim; /* the claim's result */
} refusals[] = {
  {"rate_no_step", 30, .range = {166666, 400000, 0}, .result = UVC_ERROR_INVALID_PARAM},
  {"rate_no_step_max", 25, .range = {166666, 400000, 0}, .result = UVC_ERROR_INVALID_PARAM},
  {"rate_no_step_min", 60, .range = {166666, 400000, 0}, .sent = 166666},
  {"rate_no_step_below", 120, .range = {166666, 400000, 0}, .result = UVC_ERROR_INVALID_MODE},
  {"rate_no_step_above", 24, .range = {166666, 400000, 0}, .result = UVC_ERROR_INVALID_MODE},
  {"rate_single", 30, .range = {333333, 333333, 0}, .sent = 333333},
  {"rate_single_other", 25, .range = {333333, 333333, 0}, .result = UVC_ERROR_INVALID_MODE},
  {"rate_zero_stepped", 0, .range = {166666, 400000, 1}, .result = UVC_ERROR_INVALID_PARAM},
  {"rate_zero_single", 0, .range = {333333, 333333, 0}, .result = UVC_ERROR_INVALID_PARAM},
  {"rate_zero_listed", 0, .list = {400000, 333333}, .sent = 400000},
  {"rate_busy_interface", 30, .list = {333333}, .claim = LIBUSB_ERROR_BUSY, .result = UVC_ERROR_BUSY},
  {"rate_unplugged", 30, .range = {166666, 400000, 1}, .claim = LIBUSB_ERROR_NO_DEVICE, .result = UVC_ERROR_NO_DEVICE},
  {"rate_negative_wide", -30, .range = {1, UINT32_MAX, 1}, .result = UVC_ERROR_INVALID_MODE},
  {"rate_negative_no_step", -30, .range = {1, UINT32_MAX, 0}, .result = UVC_ERROR_INVALID_MODE},
  {"rate_negative_zero_min", -30, .range = {0, 400000, 1}, .result = UVC_ERROR_INVALID_MODE},
  {"rate_no_step_then_listed", 30, .range = {166666, 400000, 0}, .next = {333333}, .sent = 333333},
  {"rate_no_step_then_other", 30, .range = {166666, 400000, 0}, .next = {400000}, .result = UVC_ERROR_INVALID_PARAM},
  {"rate_zero_then_listed", 0, .range = {166666, 400000, 1}, .next = {400000}, .sent = 400000},
  {"rate_negative_listed", -30, .list = {333333}, .result = UVC_ERROR_INVALID_MODE},
  {"rate_negative_stepped", -30, .range = {166666, 400000, 1}, .result = UVC_ERROR_INVALID_MODE},
  {"rate_high_max", 30, .range = {333333, 0x80000000, 1}, .sent = 333333},
  {"rate_high_min", 30, .range = {0x80000000, UINT32_MAX, 1}, .result = UVC_ERROR_INVALID_MODE},
};

static int check_refusal(const struct refusal_row *r) {
  uvc_device_handle_t devh;
  uvc_device_info_t info;
  uvc_streaming_interface_t stream_if;
  uvc_format_desc_t formats[2];
  uvc_frame_desc_t frames[2];
  uvc_frame_desc_t second;
  uvc_stream_ctrl_t ctrl, before;
  uvc_error_t result;

  make_graph(&devh, &info, &stream_if, formats, frames);
  devh.claimed = 0;
  offer(&frames[0], r->list, r->range);
  second = frames[0];
  second.bFrameIndex = 2;
  offer(&second, r->next, r->range);
  formats[0].frame_descs = NULL;
  DL_APPEND(formats[0].frame_descs, &frames[0]);
  if (r->next[0])
    DL_APPEND(formats[0].frame_descs, &second);
  reset_mock(MOCK_SUCCESS);
  claim_result = r->claim;
  memset(&ctrl, 0x5a, sizeof(ctrl));
  memcpy(&before, &ctrl, sizeof(ctrl));
  result = uvc_get_stream_ctrl_format_size(&devh, &ctrl, UVC_FRAME_FORMAT_H264,
                                           1920, 1080, r->fps);
  printf("%s: fps=%d result=%d sent=%u transfers=%d\n", r->name, r->fps, result,
         (unsigned) DW_TO_UINT32(last_interval), call_count);
  CHECK(result == r->result && unexpected_call == 0);
  CHECK((uint32_t) DW_TO_UINT32(last_interval) == r->sent);
  CHECK(last_frame == (!r->sent ? 0 : r->next[0] ? 2 : 1));
  /* Only frame 2 is ever claimed or asked when frame 1 is passed over. */
  if (result == UVC_ERROR_INVALID_PARAM && !r->next[0]) {
    CHECK(!call_count && !detaches && !claims && !devh.claimed);
    CHECK(!memcmp(&ctrl, &before, sizeof(ctrl)));
  } else if (r->claim) {
    /* The driver is given back and nothing is sent. */
    CHECK(!call_count && claims == 1 && detaches == 1 && attaches == 1 && !devh.claimed);
  } else {
    CHECK(call_count == (r->sent ? 3 : 1) && claims == 1 && devh.claimed == 1U << 2);
  }
  return EXIT_SUCCESS;
}

/* Runs the group, or one row by name. Returns the number of rows, or -1. */
static int check_refusal_rows(const char *name) {
  int rows = 0;
  size_t i;

  for (i = 0; i < sizeof(refusals) / sizeof(refusals[0]); ++i) {
    if (strcmp(name, "integer_refusal") && strcmp(name, refusals[i].name))
      continue;
    ++rows;
    if (check_refusal(&refusals[i]) != EXIT_SUCCESS)
      return -1;
  }
  return rows;
}

int main(int argc, char **argv) {
  int rows;

  CHECK(argc == 3 && strcmp(argv[1], "--case") == 0);
  if (!strcmp(argv[2], "answer_time"))
    return check_answer_time();
  if (!strcmp(argv[2], "probe_size_lengths"))
    return check_probe_lengths();
  if (!strcmp(argv[2], "probe_size_answers"))
    return check_probe_answers();
  if (!strcmp(argv[2], "probe_size_short"))
    return check_probe_short();
  if (!strcmp(argv[2], "probe_size_max"))
    return check_probe_max();
  if (!strcmp(argv[2], "payload_commit_explicit_empty"))
    return check_explicit_empty();
  if (!strcmp(argv[2], "payload_commit_sizes"))
    return check_payload_sizes();
  if (!strcmp(argv[2], "payload_commit_unknown_max"))
    return check_unknown_max();
  if (!strcmp(argv[2], "payload_commit_start"))
    return check_payload_start();
  if (strcmp(argv[2], "h264") == 0)
    return check_selection(UVC_FRAME_FORMAT_H264, 4);
  if (strcmp(argv[2], "h265") == 0)
    return check_selection(UVC_FRAME_FORMAT_H265, 5);
  if (strcmp(argv[2], "interface_fallback") == 0)
    return check_interface_fallback();
  if (strcmp(argv[2], "near_match") == 0)
    return check_near_match();
  if (strcmp(argv[2], "null_format_id") == 0)
    return check_null_format_id();
  if (strcmp(argv[2], "format_ids") == 0)
    return check_format_ids();
  if (strcmp(argv[2], "still_interface") == 0)
    return check_still_interface(MOCK_STILL_CAMERA_SIZES);
  if (strcmp(argv[2], "still_interface_host_sizes") == 0)
    return check_still_interface(MOCK_STILL_HOST_SIZES);
  if (strcmp(argv[2], "probe_set_error") == 0)
    return check_probe_error(MOCK_SET_ERROR, UVC_ERROR_PIPE);
  if (strcmp(argv[2], "probe_get_error") == 0)
    return check_probe_error(MOCK_GET_ERROR, UVC_ERROR_TIMEOUT);
  if (strcmp(argv[2], "exact_set_error") == 0)
    return check_exact_error(MOCK_SET_ERROR, UVC_ERROR_PIPE);
  if (strcmp(argv[2], "exact_get_error") == 0)
    return check_exact_error(MOCK_GET_ERROR, UVC_ERROR_TIMEOUT);
  if (strcmp(argv[2], "integer_rates") == 0)
    return check_integer_rates();
  if ((rows = check_exact_rows(argv[2])) != 0 || (rows = check_refusal_rows(argv[2])) != 0)
    return rows > 0 ? EXIT_SUCCESS : EXIT_FAILURE;
  fprintf(stderr, "unknown case: %s\n", argv[2]);
  return EXIT_FAILURE;
}
