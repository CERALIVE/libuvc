#include "libuvc/libuvc.h"
#include "libuvc/libuvc_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>

#define CHECK(expression) do { \
  if (!(expression)) { \
    fprintf(stderr, "CHECK failed at %s:%d: %s\n", \
            __FILE__, __LINE__, #expression); \
    return EXIT_FAILURE; \
  } \
} while (0)

static int calls;
static uint8_t sent_request;
static uint16_t sent_value;
static unsigned char sent; /* the first byte of a request that sets */
static unsigned char answer; /* every byte of the camera's reply */
static int transferred; /* what the transfer returns: a byte count or an error */
/* How long the camera takes to answer. */
#define NEVER 0xffffffffu
static unsigned answer_ms, waited_ms;
static int unlimited; /* requests that would wait for good */
/* A camera can hang and still answer what every USB device has to, at once. */
static int no_video;

int __wrap_libusb_control_transfer(libusb_device_handle *handle, uint8_t type,
    uint8_t request, uint16_t value, uint16_t index, unsigned char *data,
    uint16_t length, unsigned int timeout) {
  (void) handle;
  (void) index;
  ++calls;
  unlimited += !timeout;
  if (no_video ? type & LIBUSB_REQUEST_TYPE_CLASS
               : answer_ms == NEVER || (timeout && answer_ms >= timeout)) {
    waited_ms = timeout;
    return LIBUSB_ERROR_TIMEOUT;
  }
  sent_request = request;
  sent_value = value;
  if (type == 0x21)
    sent = data[0];
  else if (transferred > 0)
    memset(data, answer, transferred < length ? transferred : length);
  return transferred;
}

static uvc_input_terminal_t terminal = {.prev = &terminal, .bTerminalID = 1,
                                        .wTerminalType = UVC_ITT_CAMERA};
static uvc_device_info_t info = {.ctrl_if = {.input_term_descs = &terminal}};
static uvc_device_handle_t handle = {.info = &info};

/* The camera gets the modes of the specification, 0 and 1. Our constants keep the
 * values that built programs contain. Any other mode is refused before the camera
 * is asked. Reading returns the whole byte, with the flags in its upper half. */
static int check_power_mode(void) {
  static const struct { int mode, wire; } modes[] = {
    {0, 0}, {UVC_VC_VIDEO_POWER_MODE_FULL, 0},
    {1, 1}, {UVC_VC_VIDEO_POWER_MODE_DEVICE_DEPENDENT, 1},
    {2, -1}, {0x0a, -1}, {0x10, -1}, {0x11, -1}, {0xff, -1}, {0x100, -1}, {-1, -1}
  };
  enum uvc_device_power_mode mode = UVC_VC_VIDEO_POWER_MODE_FULL;
  uint8_t bitmap = 0x5a;
  size_t i;

  for (i = 0; i < sizeof(modes) / sizeof(modes[0]); ++i) {
    uvc_error_t result;

    calls = 0;
    transferred = 1;
    sent = 0xee;
    result = uvc_set_power_mode(&handle, (enum uvc_device_power_mode) modes[i].mode);
    printf("mode %#x: result=%d calls=%d sent=%#x\n", (unsigned) modes[i].mode, result, calls, sent);
    if (modes[i].wire < 0) {
      CHECK(result == UVC_ERROR_INVALID_PARAM && calls == 0);
    } else {
      CHECK(result == UVC_SUCCESS && calls == 1 && sent == modes[i].wire);
      CHECK(sent_request == UVC_SET_CUR &&
            sent_value == UVC_VC_VIDEO_POWER_MODE_CONTROL << 8);
    }
  }
  transferred = 0;
  CHECK(uvc_set_power_mode(&handle, UVC_VC_VIDEO_POWER_MODE_FULL) == UVC_ERROR_IO);

  /* An answer without a byte leaves the caller's value alone. */
  CHECK(uvc_get_power_mode(&handle, &mode, UVC_GET_CUR) == UVC_ERROR_IO);
  CHECK(uvc_get_power_mode_bitmap(&handle, &bitmap, UVC_GET_CUR) == UVC_ERROR_IO);
  CHECK(mode == UVC_VC_VIDEO_POWER_MODE_FULL && bitmap == 0x5a);

  answer = UVC_VC_VIDEO_POWER_SOURCE_AC | UVC_VC_VIDEO_POWER_MODE_DEVICE_DEPENDENT_SUPPORTED | 1;
  transferred = 1;
  CHECK(uvc_get_power_mode(&handle, &mode, UVC_GET_CUR) == UVC_SUCCESS);
  CHECK(uvc_get_power_mode_bitmap(&handle, &bitmap, UVC_GET_CUR) == UVC_SUCCESS);
  CHECK((int) mode == 0x91 && bitmap == 0x91);

  transferred = LIBUSB_ERROR_PIPE;
  CHECK(uvc_set_power_mode(&handle, UVC_VC_VIDEO_POWER_MODE_FULL) == UVC_ERROR_PIPE);
  CHECK(uvc_get_power_mode(&handle, &mode, UVC_GET_CUR) == UVC_ERROR_PIPE);
  return EXIT_SUCCESS;
}

/* A typed control moves a fixed number of bytes. Fewer is an error, not a positive
 * result that a caller looking for negative ones takes for success. */
static int check_short_transfer(void) {
  static const struct { int transferred; uvc_error_t result; } rows[] = {
    {0, UVC_ERROR_IO}, {4, UVC_ERROR_IO}, {7, UVC_ERROR_IO}, {8, UVC_SUCCESS},
    {LIBUSB_ERROR_PIPE, UVC_ERROR_PIPE}
  };
  size_t i;

  answer = 1;
  for (i = 0; i < sizeof(rows) / sizeof(rows[0]); ++i) {
    int32_t pan = 7, tilt = 7;
    int want = rows[i].result == UVC_SUCCESS ? 0x01010101 : 7;
    uvc_error_t get, set;

    transferred = rows[i].transferred;
    get = uvc_get_pantilt_abs(&handle, &pan, &tilt, UVC_GET_CUR);
    set = uvc_set_pantilt_abs(&handle, 1, 1);
    printf("%d of 8 bytes: get=%d set=%d\n", transferred, get, set);
    CHECK(get == rows[i].result && set == rows[i].result);
    CHECK(pan == want && tilt == want);
  }

  transferred = 1;
  CHECK(uvc_get_ctrl_len(&handle, 1, UVC_CT_ZOOM_ABSOLUTE_CONTROL) == UVC_ERROR_IO);
  transferred = 2;
  CHECK(uvc_get_ctrl_len(&handle, 1, UVC_CT_ZOOM_ABSOLUTE_CONTROL) == 0x0101);
  return EXIT_SUCCESS;
}

/* A program may ask for the range of a control before it starts a camera. One that
 * never answers must not hold it up for good. A slow one gets the 5 s that Linux
 * gives it. */
static int check_answer_time(void) {
  static const unsigned times[] = {0, 4900, NEVER};
  size_t i;

  answer = 1;
  transferred = 2;
  unlimited = 0;
  for (i = 0; i < sizeof(times) / sizeof(times[0]); ++i) {
    unsigned char data[2] = {7, 7};
    int length, read;

    answer_ms = times[i];
    length = uvc_get_ctrl_len(&handle, 1, UVC_CT_ZOOM_ABSOLUTE_CONTROL);
    read = uvc_get_ctrl(&handle, 1, UVC_CT_ZOOM_ABSOLUTE_CONTROL, data, 2, UVC_GET_MIN);
    printf("answer after %u ms: length=%d read=%d\n", answer_ms, length, read);
    CHECK(!unlimited);
    if (answer_ms == NEVER) {
      CHECK(length == UVC_ERROR_TIMEOUT && read == UVC_ERROR_TIMEOUT);
      CHECK(waited_ms == 5000 && data[0] == 7 && data[1] == 7);
    } else {
      CHECK(length == 0x0101 && read == 2 && data[0] == 1 && data[1] == 1);
    }
  }
  return EXIT_SUCCESS;
}

/* A program asks once whether the camera answers video requests, for as long as it
 * wants to wait. A refusal is an answer too, and so is one that is empty, too long, or
 * late but in time. */
static int check_response(void) {
  static const struct {
    unsigned answer_ms, limit;
    int transferred;
    uvc_error_t result;
    int no_video;
  } rows[] = {
    {0, 2000, 1, UVC_SUCCESS, 0}, {0, 2000, 0, UVC_SUCCESS, 0},
    {1999, 2000, 1, UVC_SUCCESS, 0}, {1999, 500, 1, UVC_ERROR_TIMEOUT, 0},
    {NEVER, 2000, 1, UVC_ERROR_TIMEOUT, 0}, {4900, 0, 1, UVC_SUCCESS, 0},
    {0, 2000, 1, UVC_ERROR_TIMEOUT, 1},
    {0, 2000, LIBUSB_ERROR_PIPE, UVC_SUCCESS, 0}, {0, 2000, LIBUSB_ERROR_OVERFLOW, UVC_SUCCESS, 0},
    {0, 2000, LIBUSB_ERROR_NO_DEVICE, UVC_ERROR_NO_DEVICE, 0},
    {0, 2000, LIBUSB_ERROR_IO, UVC_ERROR_IO, 0}
  };
  size_t i;

  for (i = 0; i < sizeof(rows) / sizeof(rows[0]); ++i) {
    uvc_error_t result;

    calls = unlimited = 0;
    waited_ms = 0;
    answer_ms = rows[i].answer_ms;
    transferred = rows[i].transferred;
    no_video = rows[i].no_video;
    result = uvc_check_response(&handle, rows[i].limit);
    printf("answer %d after %u ms%s, limit %u ms: result=%d\n", transferred, answer_ms,
           no_video ? ", but none to video requests" : "", rows[i].limit, result);
    CHECK(result == rows[i].result && calls == 1 && unlimited == !rows[i].limit);
    CHECK(waited_ms == (result == UVC_ERROR_TIMEOUT ? rows[i].limit : 0));
    CHECK(handle.unanswered == (result == UVC_ERROR_TIMEOUT)); /* only silence is */
  }
  return EXIT_SUCCESS;
}

int main(int argc, char **argv) {
  CHECK(argc == 3 && strcmp(argv[1], "--case") == 0);
  if (strcmp(argv[2], "power_mode") == 0)
    return check_power_mode();
  if (strcmp(argv[2], "short_transfer") == 0)
    return check_short_transfer();
  if (strcmp(argv[2], "answer_time") == 0)
    return check_answer_time();
  if (strcmp(argv[2], "response") == 0)
    return check_response();
  fprintf(stderr, "unknown case: %s\n", argv[2]);
  return EXIT_FAILURE;
}
