#include <libusb.h> /* first: libuvc.h needs its version to declare uvc_wrap() */

#include "libuvc/libuvc.h"
#include "libuvc/libuvc_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <time.h>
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

/* A bus with up to three devices. Unless plug_in() makes them cameras, their
 * configuration can be read but their device descriptor cannot. */
static libusb_device *bus[4];
static const struct libusb_device_descriptor *bus_descriptor;
static struct libusb_config_descriptor *bus_config;
static char usb_devices[3]; /* only their addresses are used */

/* Taken and not yet given back. */
static int live_blocks, live_configs, live_lists, live_refs, live_handles, live_claims;
static int live_transfers;
static int live_drivers; /* kernel drivers that are detached */

/* Memory runs out in our own allocations or, as LIBUSB_ERROR_NO_MEM, in libusb. */
enum owner { OURS, LIBUSBS };
static enum owner refused;
static int requests, fail_at; /* the request to refuse, from 1; 0 for none */

static int refuse(enum owner owner) {
  return owner == refused && ++requests == fail_at;
}

/* An open device's descriptor is in memory already, so only a search is refused. */
int __wrap_libusb_get_device_descriptor(
    libusb_device *device, struct libusb_device_descriptor *descriptor) {
  (void) device;
  if (!bus_descriptor)
    return LIBUSB_ERROR_NO_DEVICE;
  if (!live_handles && refuse(LIBUSBS))
    return LIBUSB_ERROR_NO_MEM;
  *descriptor = *bus_descriptor;
  return 0;
}

ssize_t __wrap_libusb_get_device_list(libusb_context *context,
                                      libusb_device ***list) {
  ssize_t count = 0;
  (void) context;
  if (refuse(LIBUSBS))
    return LIBUSB_ERROR_NO_MEM;
  while (bus[count])
    ++count;
  *list = bus;
  ++live_lists;
  live_refs += (int) count;
  return count;
}

void __wrap_libusb_free_device_list(libusb_device **list, int unref_devices) {
  --live_lists;
  while (unref_devices && *list++)
    --live_refs;
}

int __wrap_libusb_get_config_descriptor(libusb_device *device, uint8_t index,
    struct libusb_config_descriptor **config) {
  static struct libusb_config_descriptor empty;
  (void) device;
  (void) index;
  if (refuse(LIBUSBS))
    return LIBUSB_ERROR_NO_MEM;
  *config = bus_config ? bus_config : &empty;
  ++live_configs;
  return 0;
}

void __wrap_libusb_free_config_descriptor(struct libusb_config_descriptor *config) {
  (void) config;
  --live_configs;
}

libusb_device *__wrap_libusb_ref_device(libusb_device *device) {
  ++live_refs;
  return device;
}

void __wrap_libusb_unref_device(libusb_device *device) {
  (void) device;
  --live_refs;
}

/* A handle is the address of its device. */
int __wrap_libusb_open(libusb_device *device, libusb_device_handle **handle) {
  if (refuse(LIBUSBS))
    return LIBUSB_ERROR_NO_MEM;
  *handle = (libusb_device_handle *) device;
  ++live_handles;
  return 0;
}

int __wrap_libusb_wrap_sys_device(libusb_context *context, intptr_t sys_dev,
                                  libusb_device_handle **handle) {
  (void) context;
  (void) sys_dev;
  return __wrap_libusb_open(bus[0], handle);
}

libusb_device *__wrap_libusb_get_device(libusb_device_handle *handle) {
  return (libusb_device *) handle;
}

void __wrap_libusb_close(libusb_device_handle *handle) {
  (void) handle;
  --live_handles;
}

/* No USB bus or device has the number 0, so the reattach guard's helper could
 * not find one even if a failed case left it something to do. */
uint8_t __wrap_libusb_get_bus_number(libusb_device *device) {
  (void) device;
  return 0;
}

uint8_t __wrap_libusb_get_device_address(libusb_device *device) {
  (void) device;
  return 0;
}

static int names_read;

int __wrap_libusb_get_string_descriptor_ascii(libusb_device_handle *handle,
    uint8_t index, unsigned char *data, int length) {
  ++names_read;
  if (refuse(LIBUSBS))
    return LIBUSB_ERROR_NO_MEM;
  return snprintf((char *) data, (size_t) length, "string %d of %d", index,
                  (int) ((char *) handle - usb_devices));
}

int __wrap_libusb_set_auto_detach_kernel_driver(libusb_device_handle *handle, int enable) {
  (void) handle;
  (void) enable;
  return 0;
}

int __wrap_libusb_detach_kernel_driver(libusb_device_handle *handle, int number) {
  (void) handle;
  (void) number;
  ++live_drivers;
  return 0;
}

int __wrap_libusb_attach_kernel_driver(libusb_device_handle *handle, int number) {
  (void) handle;
  (void) number;
  --live_drivers;
  return 0;
}

int __wrap_libusb_claim_interface(libusb_device_handle *handle, int number) {
  (void) handle;
  (void) number;
  ++live_claims;
  return 0;
}

int __wrap_libusb_release_interface(libusb_device_handle *handle, int number) {
  (void) handle;
  (void) number;
  --live_claims;
  return 0;
}

int __wrap_libusb_set_interface_alt_setting(libusb_device_handle *handle, int number,
                                            int alternate_setting) {
  (void) handle;
  (void) number;
  (void) alternate_setting;
  return 0;
}

struct libusb_transfer *__real_libusb_alloc_transfer(int);
void __real_libusb_free_transfer(struct libusb_transfer *);

struct libusb_transfer *__wrap_libusb_alloc_transfer(int packets) {
  struct libusb_transfer *transfer =
      refuse(LIBUSBS) ? NULL : __real_libusb_alloc_transfer(packets);
  live_transfers += transfer != NULL;
  return transfer;
}

void __wrap_libusb_free_transfer(struct libusb_transfer *transfer) {
  live_transfers -= transfer != NULL;
  __real_libusb_free_transfer(transfer);
}

static struct libusb_transfer *in_flight;

int __wrap_libusb_submit_transfer(struct libusb_transfer *transfer) {
  if (refuse(LIBUSBS))
    return LIBUSB_ERROR_NO_MEM;
  in_flight = transfer;
  return 0;
}

int __wrap_libusb_cancel_transfer(struct libusb_transfer *transfer) {
  (void) transfer;
  return 0;
}

/* Where uvc_close() waits for the cancelled status transfer to come back. */
int __wrap_nanosleep(const struct timespec *wanted, struct timespec *left) {
  struct libusb_transfer *transfer = in_flight;
  (void) wanted;
  (void) left;
  in_flight = NULL;
  if (transfer) {
    transfer->status = LIBUSB_TRANSFER_CANCELLED;
    transfer->callback(transfer);
  }
  return 0;
}

/* The contexts here have no libusb context to handle events for. */
int __wrap_libusb_handle_events_timeout_completed(libusb_context *usb_ctx,
    struct timeval *limit, int *completed) {
  (void) usb_ctx;
  (void) limit;
  (void) completed;
  return 0;
}

void *__real_malloc(size_t);
void *__real_calloc(size_t, size_t);
void *__real_realloc(void *, size_t);
void __real_free(void *);

void *__wrap_malloc(size_t size) {
  void *block = refuse(OURS) ? NULL : __real_malloc(size);
  live_blocks += block != NULL;
  return block;
}

void *__wrap_calloc(size_t count, size_t size) {
  void *block = refuse(OURS) ? NULL : __real_calloc(count, size);
  live_blocks += block != NULL;
  return block;
}

void *__wrap_realloc(void *old, size_t size) {
  void *block = refuse(OURS) ? NULL : __real_realloc(old, size);
  live_blocks += !old && block;
  return block;
}

char *__wrap_strdup(const char *text) {
  size_t size = strlen(text) + 1;
  char *copy = __wrap_malloc(size);
  return copy ? memcpy(copy, text, size) : NULL;
}

void __wrap_free(void *block) {
  live_blocks -= block != NULL;
  __real_free(block);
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

/* What a program can print about a camera: every setting, or only its formats. */
static int read_listing(uvc_device_handle_t *handle, int formats_only, char *text, size_t size) {
  FILE *out = tmpfile();
  int saved;

  CHECK(out != NULL);
  if (formats_only) {
    fflush(stdout);
    saved = dup(STDOUT_FILENO);
    CHECK(saved >= 0 && dup2(fileno(out), STDOUT_FILENO) >= 0);
    uvc_print_frameformats(handle);
    fflush(stdout);
    CHECK(dup2(saved, STDOUT_FILENO) >= 0 && close(saved) == 0);
  } else {
    uvc_print_diag(handle, out);
  }
  rewind(out);
  memset(text, 0, size);
  CHECK(fread(text, 1, size - 1, out) > 0);
  fclose(out);
  return EXIT_SUCCESS;
}

/* MJPEG flags are stored in the byte where the other formats have their depth. */
static int check_depth(int formats_only) {
  uvc_format_desc_t formats[] = {
    {.bDescriptorSubtype = UVC_VS_FORMAT_MJPEG, .bFormatIndex = 1, .bmFlags = 1},
    {.bDescriptorSubtype = UVC_VS_FORMAT_UNCOMPRESSED, .bFormatIndex = 2, .bBitsPerPixel = 12},
    {.bDescriptorSubtype = UVC_VS_FORMAT_FRAME_BASED, .bFormatIndex = 3, .bBitsPerPixel = 24}
  };
  uvc_streaming_interface_t stream_if = {0};
  uvc_device_info_t info = {.stream_ifs = &stream_if, .ctrl_if.bcdUVC = 0x0110};
  uvc_device_handle_t handle = {.info = &info};
  char text[4096], *mjpeg, *raw;
  size_t i;

  for (i = 0; i < sizeof(formats) / sizeof(formats[0]); ++i)
    DL_APPEND(stream_if.format_descs, &formats[i]);
  CHECK(read_listing(&handle, formats_only, text, sizeof(text)) == EXIT_SUCCESS);
  mjpeg = strstr(text, "MJPEGFormat(1)\n");
  raw = strstr(text, "UncompressedFormat(2)\n");
  CHECK(mjpeg != NULL && raw != NULL && mjpeg < raw);
  raw[-1] = '\0';
  CHECK(strstr(mjpeg, "  flags: 01\n") != NULL && strstr(mjpeg, "bits per pixel") == NULL);
  CHECK(strstr(raw, "bits per pixel: 12\n") != NULL);
  CHECK(strstr(raw, "bits per pixel: 24\n") != NULL && strstr(raw, "  flags:") == NULL);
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
  char text[4096];

  DL_APPEND(format.frame_descs, &frames[0]);
  DL_APPEND(format.frame_descs, &frames[1]);
  info.ctrl_if.bcdUVC = 0x0110;
  CHECK(read_listing(&handle, formats_only, text, sizeof(text)) == EXIT_SUCCESS);
  CHECK(strstr(text, "default interval: 1/0\n") != NULL);
  CHECK(strstr(text, "min interval[0] = 1/0\n") != NULL);
  CHECK(strstr(text, "max interval[0] = 1/0\n") != NULL);
  CHECK(strstr(text, "default interval: 1/30\n") != NULL);
  CHECK(strstr(text, "min interval[166666] = 1/60\n") != NULL);
  CHECK(strstr(text, "max interval[2147483648] = 1/0\n") != NULL);
  CHECK(strstr(text, "interval step[100000] = 1/100\n") != NULL);
  return EXIT_SUCCESS;
}

/* A program that looks for a camera scans again and again while there is none. */
static int check_no_match(void) {
  uvc_context_t context = {0};
  uvc_device_t **found = NULL;
  int before = live_blocks;

  CHECK(uvc_find_devices(&context, &found, 0, 0, NULL) == UVC_ERROR_NO_DEVICE);
  CHECK(found == NULL);
  CHECK(live_blocks == before);
  return EXIT_SUCCESS;
}

static int check_unreadable_device(void) {
  uvc_context_t context = {0};
  uvc_device_t **list = NULL;

  bus[0] = (libusb_device *) &context; /* only its address is used */
  CHECK(uvc_get_device_list(&context, &list) == UVC_SUCCESS);
  CHECK(list != NULL && list[0] == NULL);
  uvc_free_device_list(list, 1);
  CHECK(live_configs == 0);
  return EXIT_SUCCESS;
}

/* A camera whose VideoControl interface has no such unit. The controls have no
 * unit to address, so nothing may be sent either: there is no USB handle. */
static int check_no_camera_terminal(void) {
  uvc_device_info_t info = {0};
  uvc_device_handle_t handle = {.info = &info};
  int32_t pan, tilt;
  int16_t brightness;

  CHECK(uvc_get_pantilt_abs(&handle, &pan, &tilt, UVC_GET_CUR) == UVC_ERROR_NOT_SUPPORTED);
  CHECK(uvc_set_pantilt_abs(&handle, 0, 0) == UVC_ERROR_NOT_SUPPORTED);
  CHECK(uvc_get_brightness(&handle, &brightness, UVC_GET_CUR) == UVC_ERROR_NOT_SUPPORTED);
  CHECK(uvc_set_brightness(&handle, 0) == UVC_ERROR_NOT_SUPPORTED);
  return EXIT_SUCCESS;
}

/* UVC 1.5 cameras can have an encoding unit. It is passed over: the camera
 * opens, and the terminal listed after the unit is still found. */
static int check_encoding_unit(void) {
  static const unsigned char control[] = {
    12, 0x24, UVC_VC_HEADER, 0x50, 0x01, 42, 0, 0, 0, 0, 0, 0,
    13, 0x24, UVC_VC_ENCODING_UNIT, 5, 2, 0, 3, 0, 0, 0, 0, 0, 0,
    17, 0x24, UVC_VC_INPUT_TERMINAL, 1, 0x01, 0x02, 0, 0, 0, 0, 0, 0, 0, 0, 2, 0, 0
  };
  struct libusb_interface_descriptor altsetting = {.bInterfaceClass = 14,
    .bInterfaceSubClass = 1, .extra = control, .extra_length = sizeof(control)};
  struct libusb_interface interface = {.altsetting = &altsetting, .num_altsetting = 1};
  struct libusb_config_descriptor config = {.bNumInterfaces = 1, .interface = &interface};
  uvc_device_info_t *info = calloc(1, sizeof(*info));
  uvc_device_t device = {0};
  uvc_device_handle_t handle = {.dev = &device, .info = info};
  const uvc_input_terminal_t *terminal;

  CHECK(info != NULL);
  info->config = &config;
  CHECK(uvc_scan_control(&handle, info) == UVC_SUCCESS);
  CHECK(uvc_get_spec_version(&handle) == 0x0150);
  terminal = uvc_get_camera_terminal(&handle);
  CHECK(terminal != NULL && terminal->bTerminalID == 1);
  info->config = NULL;
  uvc_free_device_info(info);
  return EXIT_SUCCESS;
}

/* Some cameras list the streaming descriptors after the endpoint, where libusb
 * keeps them with that endpoint. They count only if the interface, named here by
 * a number that is not its position, has none of its own. */
static int check_after_endpoint(void) {
  static const unsigned char control[] = {13, 0x24, UVC_VC_HEADER, 0x10, 0x01, 13, 0,
                                          0, 0, 0, 0, 1, 4};
  unsigned char late[13 + 28 + 30] = {13, 0x24, UVC_VS_INPUT_HEADER, 1, [6] = 0x82};
  unsigned char own[13] = {13, 0x24, UVC_VS_INPUT_HEADER, 0, [6] = 0x81};
  /* own_bytes: the interface has descriptors; endpoints: libusb has an array */
  static const struct { int own_bytes, endpoints; unsigned address; int format; } rows[] = {
    {0, 1, 0x82, 1}, {1, 1, 0x81, 0}, {0, 0, 0, 0}
  };
  size_t i;

  make_format(late + 13, h264_guid);
  make_frame(late + 13 + 28, 0, 333333);
  for (i = 0; i < sizeof(rows) / sizeof(rows[0]); ++i) {
    struct libusb_endpoint_descriptor endpoints[2] = {
      {.bEndpointAddress = 0x81},
      {.bEndpointAddress = 0x82, .extra = late, .extra_length = sizeof(late)}
    };
    struct libusb_interface_descriptor altsettings[2] = {
      {.bInterfaceClass = 14, .bInterfaceSubClass = 1,
       .extra = control, .extra_length = sizeof(control)},
      {.bInterfaceNumber = 4, .bInterfaceClass = 14, .bInterfaceSubClass = 2,
       .bNumEndpoints = 2, .endpoint = rows[i].endpoints ? endpoints : NULL,
       .extra = rows[i].own_bytes ? own : NULL,
       .extra_length = rows[i].own_bytes ? (int) sizeof(own) : 0}
    };
    struct libusb_interface interfaces[2] = {
      {.altsetting = &altsettings[0], .num_altsetting = 1},
      {.altsetting = &altsettings[1], .num_altsetting = 1}
    };
    struct libusb_config_descriptor config = {.bNumInterfaces = 2, .interface = interfaces};
    uvc_device_info_t *info = calloc(1, sizeof(*info));
    uvc_device_t device = {0};
    uvc_device_handle_t handle = {.dev = &device, .info = info};
    uvc_format_desc_t *format;

    CHECK(info != NULL);
    info->config = &config;
    CHECK(uvc_scan_control(&handle, info) == UVC_SUCCESS);
    CHECK(info->stream_ifs != NULL && info->stream_ifs->bInterfaceNumber == 4);
    format = info->stream_ifs->format_descs;
    printf("row %zu: endpoint=%02x format=%d\n", i, info->stream_ifs->bEndpointAddress,
           format != NULL);
    CHECK(info->stream_ifs->bEndpointAddress == rows[i].address);
    CHECK((format != NULL) == rows[i].format);
    if (format)
      CHECK(!memcmp(format->guidFormat, h264_guid, 16) && format->frame_descs != NULL &&
            format->frame_descs->wWidth == 1920);
    info->config = NULL;
    uvc_free_device_info(info);
  }
  return EXIT_SUCCESS;
}

/* Every block has a length, a type and a subtype. The scan loops refuse a
 * shorter one, so only a direct call reaches the parsers with it. */
static int check_parser_short_block(void) {
  static const unsigned char start[2] = {2, 0x24};
  int is_control, failed = 0;
  size_t size;

  for (is_control = 0; is_control < 2; ++is_control) {
    for (size = 0; size < 3; ++size) {
      uvc_device_info_t info = {0}, no_info = {0};
      uvc_streaming_interface_t stream_if = {0}, no_stream = {0};
      unsigned char *block = malloc(size); /* no slack, as in check_length() */
      uvc_error_t result;

      CHECK(block != NULL);
      memcpy(block, start, size);
      result = is_control ? uvc_parse_vc(NULL, &info, block, size)
                          : uvc_parse_vs(NULL, &info, &stream_if, block, size);
      free(block);
      printf("%s: %zu bytes: result=%d\n", is_control ? "control" : "streaming", size, result);
      failed |= result != UVC_ERROR_INVALID_DEVICE;
      CHECK(!memcmp(&info, &no_info, sizeof(info)));
      CHECK(!memcmp(&stream_if, &no_stream, sizeof(stream_if)));
    }
  }
  CHECK(!failed);
  return EXIT_SUCCESS;
}

/* What a format says about its frames, and the buffer size given to a frame that
 * declares none. MJPEG flags and bits per pixel share a byte of the format, and
 * the flags must not be read as a depth of one bit. */
static int check_format_fields(void) {
  static const struct {
    unsigned char subtype, frame_subtype, size, depth_at, depth;
    uint32_t buffer; /* for 640x480 */
    char id[5];
  } rows[] = {
    {UVC_VS_FORMAT_MJPEG, UVC_VS_FRAME_MJPEG, 11, 5, 1, 640 * 480 * 2, ""},
    {UVC_VS_FORMAT_MJPEG, UVC_VS_FRAME_MJPEG, 11, 5, 0, 640 * 480 * 2, ""},
    {UVC_VS_FORMAT_MJPEG, UVC_VS_FRAME_MJPEG, 11, 5, 12, 640 * 480 * 2, ""},
    {UVC_VS_FORMAT_MJPEG, UVC_VS_FRAME_MJPEG, 11, 5, 0xff, 640 * 480 * 2, ""},
    {UVC_VS_FORMAT_UNCOMPRESSED, UVC_VS_FRAME_UNCOMPRESSED, 27, 21, 12, 640 * 480 * 3 / 2, ""},
    {UVC_VS_FORMAT_UNCOMPRESSED, UVC_VS_FRAME_UNCOMPRESSED, 27, 21, 0, 640 * 480 * 2, ""},
    /* These declare no buffer size at all. A limit below the depth cut large pictures. */
    {UVC_VS_FORMAT_FRAME_BASED, UVC_VS_FRAME_FRAME_BASED, 28, 21, 24, 640 * 480 * 3, "H264"},
    {UVC_VS_FORMAT_FRAME_BASED, UVC_VS_FRAME_FRAME_BASED, 28, 21, 24, 640 * 480 * 3, "H265"},
    {UVC_VS_FORMAT_FRAME_BASED, UVC_VS_FRAME_FRAME_BASED, 28, 21, 24, 640 * 480 * 3, "P010"},
    {UVC_VS_FORMAT_FRAME_BASED, UVC_VS_FRAME_FRAME_BASED, 28, 21, 0, 640 * 480 * 2, "H264"},
  };
  size_t i;

  for (i = 0; i < sizeof(rows) / sizeof(rows[0]); ++i) {
    unsigned char format_block[28] = {rows[i].size, 0x24, rows[i].subtype, 1, 2};
    unsigned char frame_block[38] = {38, 0x24, rows[i].frame_subtype, 1, 0,
                                     0x80, 0x02, 0xe0, 0x01};
    uvc_device_info_t info = {0};
    uvc_streaming_interface_t stream_if = {0};
    uvc_format_desc_t *format;

    format_block[rows[i].depth_at] = rows[i].depth;
    if (rows[i].id[0])
      memcpy(format_block + 5, rows[i].id, 4);
    CHECK(uvc_parse_vs(NULL, &info, &stream_if, format_block, rows[i].size) == UVC_SUCCESS);
    CHECK(uvc_parse_vs(NULL, &info, &stream_if, frame_block, sizeof(frame_block)) == UVC_SUCCESS);
    format = stream_if.format_descs;
    printf("subtype %d %s: frames=%d depth or flags=%d buffer=%u\n", rows[i].subtype,
           rows[i].id, format->bNumFrameDescriptors, format->bmFlags,
           format->frame_descs->dwMaxVideoFrameBufferSize);
    CHECK(format->bNumFrameDescriptors == 2);
    CHECK(format->bmFlags == rows[i].depth && format->bBitsPerPixel == rows[i].depth);
    CHECK(format->frame_descs->dwMaxVideoFrameBufferSize == rows[i].buffer);
    release_stream(&stream_if);
  }
  return EXIT_SUCCESS;
}

/* libusb before 1.0.30 can report an endpoint without an array for it, if the
 * descriptors are cut short. The camera then has no status endpoint to use. */
static int check_null_endpoint_control(void) {
  static const unsigned char control[] = {12, 0x24, UVC_VC_HEADER, 0x10, 0x01, 12, 0,
                                          0, 0, 0, 0, 0};
  const struct libusb_endpoint_descriptor endpoint = {.bEndpointAddress = 0x83};
  int listed;

  for (listed = 0; listed < 2; ++listed) {
    struct libusb_interface_descriptor altsetting = {.bInterfaceClass = 14,
      .bInterfaceSubClass = 1, .bNumEndpoints = 1, .endpoint = listed ? &endpoint : NULL,
      .extra = control, .extra_length = sizeof(control)};
    struct libusb_interface interface = {.altsetting = &altsetting, .num_altsetting = 1};
    struct libusb_config_descriptor config = {.bNumInterfaces = 1, .interface = &interface};
    uvc_device_info_t info = {.config = &config};
    uvc_device_t device = {0};
    uvc_device_handle_t handle = {.dev = &device};

    CHECK(uvc_scan_control(&handle, &info) == UVC_SUCCESS);
    printf("listed=%d: endpoint=%02x\n", listed, info.ctrl_if.bEndpointAddress);
    CHECK(info.ctrl_if.bEndpointAddress == (listed ? 0x83 : 0));
  }
  return EXIT_SUCCESS;
}

/* A camera whose descriptors reach every parser that allocates. The frame-based
 * format and its frame are added by plug_in(). */
static const unsigned char camera_control[] = {
  13, 0x24, UVC_VC_HEADER, 0x10, 0x01, 70, 0, 0, 0, 0, 0, 1, 1,
  17, 0x24, UVC_VC_INPUT_TERMINAL, 1, 0x01, 0x02, 0, 0, 0, 0, 0, 0, 0, 0, 2, 0, 0,
  4, 0x24, UVC_VC_SELECTOR_UNIT, 4,
  10, 0x24, UVC_VC_PROCESSING_UNIT, 2, 1, 0, 0, 2, 0, 0,
  26, 0x24, UVC_VC_EXTENSION_UNIT, 3, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0, 0,
    0, 1, 2, 2, 0, 0
};
static unsigned char camera_streaming[138 + 28 + 30] = {
  13, 0x24, UVC_VS_INPUT_HEADER, 3, 0, 0, 0x81, 0, 3, 2, 0, 1, 0,
  27, 0x24, UVC_VS_FORMAT_UNCOMPRESSED, 1, 1, 'Y', 'U', 'Y', '2', 0, 0, 0x10, 0,
    0x80, 0, 0, 0xaa, 0, 0x38, 0x9b, 0x71, 16, 1, 0, 0, 0, 0,
  34, 0x24, UVC_VS_FRAME_UNCOMPRESSED, 1, 0, 0x80, 0x02, 0xe0, 0x01, 0, 0, 0, 0,
    0, 0, 0, 0, 0x00, 0x60, 0x09, 0x00, 0x15, 0x16, 0x05, 0x00, 2,
    0x15, 0x16, 0x05, 0x00, 0x2a, 0x2c, 0x0a, 0x00,
  15, 0x24, UVC_VS_STILL_IMAGE_FRAME, 0, 2, 0x80, 0x02, 0xe0, 0x01, 0x40, 0x01, 0xf0, 0x00,
    1, 5,
  11, 0x24, UVC_VS_FORMAT_MJPEG, 2, 1, 0, 1, 0, 0, 0, 0,
  38, 0x24, UVC_VS_FRAME_MJPEG, 1, 0, 0x80, 0x02, 0xe0, 0x01, 0, 0, 0, 0,
    0, 0, 0, 0, 0x00, 0x60, 0x09, 0x00, 0x15, 0x16, 0x05, 0x00, 0,
    0x15, 0x16, 0x05, 0x00, 0x2a, 0x2c, 0x0a, 0x00, 1, 0, 0, 0
};

static void plug_in(int cameras) {
  static const struct libusb_endpoint_descriptor status = {.bEndpointAddress = 0x83};
  static const struct libusb_interface_descriptor altsettings[2] = {
    {.bInterfaceClass = 14, .bInterfaceSubClass = 1, .bNumEndpoints = 1, .endpoint = &status,
     .extra = camera_control, .extra_length = sizeof(camera_control)},
    {.bInterfaceNumber = 1, .bInterfaceClass = 14, .bInterfaceSubClass = 2,
     .extra = camera_streaming, .extra_length = sizeof(camera_streaming)}
  };
  static const struct libusb_interface interfaces[2] = {
    {.altsetting = &altsettings[0], .num_altsetting = 1},
    {.altsetting = &altsettings[1], .num_altsetting = 1}
  };
  static struct libusb_config_descriptor config = {.bNumInterfaces = 2,
    .interface = interfaces};
  static const struct libusb_device_descriptor descriptor = {.idVendor = 0x1234,
    .idProduct = 0x5678, .iManufacturer = 1, .iProduct = 2, .iSerialNumber = 3};
  int i;

  make_format(camera_streaming + 138, h264_guid);
  make_frame(camera_streaming + 138 + 28, 0, 333333);
  bus_descriptor = &descriptor;
  bus_config = &config;
  for (i = 0; i < cameras; ++i)
    bus[i] = (libusb_device *) &usb_devices[i];
}

static int check_whole_camera(const uvc_device_info_t *info) {
  const uvc_streaming_interface_t *stream_if = info->stream_ifs;
  const uvc_format_desc_t *format;
  const uvc_still_frame_desc_t *still;
  int frames = 0;

  CHECK(info->ctrl_if.input_term_descs && info->ctrl_if.selector_unit_descs);
  CHECK(info->ctrl_if.processing_unit_descs && info->ctrl_if.extension_unit_descs);
  CHECK(info->ctrl_if.bEndpointAddress == 0x83);
  CHECK(stream_if && !stream_if->next && stream_if->bEndpointAddress == 0x81);
  DL_FOREACH(stream_if->format_descs, format) {
    CHECK(format->frame_descs && !format->frame_descs->next);
    CHECK(format->frame_descs->dwDefaultFrameInterval == 333333);
    ++frames;
  }
  CHECK(frames == 3);
  CHECK(stream_if->format_descs->frame_descs->intervals[1] == 666666);
  still = stream_if->format_descs->still_frame_desc;
  CHECK(still && still->imageSizePatterns && still->imageSizePatterns->next);
  CHECK(still->imageSizePatterns->next->wWidth == 320 && still->bCompression[0] == 5);
  return EXIT_SUCCESS;
}

static int check_nothing_left(int blocks) {
  if (live_blocks != blocks || live_configs || live_lists || live_refs || live_handles
      || live_claims || live_drivers || live_transfers)
    fprintf(stderr, "request %d refused: blocks=%d configs=%d lists=%d refs=%d "
            "handles=%d claims=%d drivers=%d transfers=%d left\n", fail_at,
            live_blocks - blocks, live_configs, live_lists, live_refs, live_handles,
            live_claims, live_drivers, live_transfers);
  CHECK(live_blocks == blocks && !live_configs && !live_lists && !live_refs);
  CHECK(!live_handles && !live_claims && !live_drivers && !live_transfers);
  return EXIT_SUCCESS;
}

/* Opens and closes the camera, then once more for each request for memory the open
 * made, with that one refused. Each time the open reports it and keeps nothing. Only
 * the reattach guard, our last allocation, may be missing from an open camera. */
static int check_sweep_open(enum owner owner, int wrapped) {
  uvc_context_t context = {0};
  uvc_device_t device = {.ctx = &context, .ref = 1, .usb_dev = (libusb_device *) usb_devices};
  int before = live_blocks, count = 0, guarded = 0;

  plug_in(1);
  refused = owner;
  for (fail_at = 0; fail_at <= count; ++fail_at) {
    uvc_device_handle_t *handle = NULL;
    uvc_error_t result;

    requests = 0;
    result = wrapped ? uvc_wrap(0, &context, &handle) : uvc_open(&device, &handle);
    if (fail_at && !(guarded && fail_at == count)) {
      if (result != UVC_ERROR_NO_MEM)
        fprintf(stderr, "request %d of %d refused: result=%d\n", fail_at, count, result);
      CHECK(result == UVC_ERROR_NO_MEM && handle == NULL);
    } else {
      CHECK(result == UVC_SUCCESS && handle != NULL);
      CHECK(check_whole_camera(handle->info) == EXIT_SUCCESS && live_transfers == 1);
      if (!fail_at) {
        count = requests;
        guarded = owner == OURS && handle->reattach_guard != NULL;
      } else {
        CHECK(handle->reattach_guard == NULL);
      }
      uvc_close(handle);
    }
    CHECK(context.open_devices == NULL && device.ref == 1);
    CHECK(check_nothing_left(before) == EXIT_SUCCESS);
  }
  printf("wrapped=%d libusb=%d: refused %d requests, guard=%d\n", wrapped, owner, count, guarded);
  /* Ours: the handle, and one or more for each descriptor. libusb's: its handle, the
   * configuration, the status transfer and its submission. */
  CHECK(count - guarded >= (owner == LIBUSBS ? 4 : wrapped ? 20 : 19));
  return EXIT_SUCCESS;
}

/* The system keeps a camera's descriptors in memory, but reading a name asks the camera,
 * and one that answers nothing would hold the open up for each. The numbers are enough
 * to know the cameras of The Imaging Source that don't mark their control interface as
 * video. */
static int check_open_reads_no_names(void) {
  static const struct { uint16_t vendor, product; uint8_t control_class; int opens; } cameras[] = {
    {0x1234, 0x5678, 14, 1}, {0x1234, 0x5678, 255, 0}, {0x199e, 0x8101, 255, 1},
    {0x199e, 0x8102, 255, 1}, {0x199e, 0x8103, 255, 0}, {0x1234, 0x8101, 255, 0}
  };
  uvc_context_t context = {0};
  uvc_device_t device = {.ctx = &context, .ref = 1, .usb_dev = (libusb_device *) usb_devices};
  static struct libusb_device_descriptor descriptor;
  static struct libusb_interface_descriptor control;
  static struct libusb_interface interfaces[2];
  static struct libusb_config_descriptor config;
  int before = live_blocks, wrapped;
  size_t i;

  plug_in(1);
  descriptor = *bus_descriptor;
  bus_descriptor = &descriptor;
  config = *bus_config;
  control = config.interface[0].altsetting[0];
  interfaces[0] = (struct libusb_interface) {&control, 1};
  interfaces[1] = config.interface[1];
  config.interface = interfaces;
  bus_config = &config;

  for (i = 0; i < sizeof(cameras) / sizeof(cameras[0]); ++i) {
    descriptor.idVendor = cameras[i].vendor;
    descriptor.idProduct = cameras[i].product;
    control.bInterfaceClass = cameras[i].control_class;
    for (wrapped = 0; wrapped < 2; ++wrapped) {
      uvc_device_handle_t *handle = NULL;
      uvc_error_t result = wrapped ? uvc_wrap(0, &context, &handle) : uvc_open(&device, &handle);

      printf("%04x:%04x, control class %d, wrapped=%d: result=%d names read=%d\n",
             cameras[i].vendor, cameras[i].product, cameras[i].control_class, wrapped,
             result, names_read);
      CHECK(result == (cameras[i].opens ? UVC_SUCCESS : UVC_ERROR_INVALID_DEVICE));
      CHECK(names_read == 0);
      if (handle) {
        CHECK(check_whole_camera(handle->info) == EXIT_SUCCESS);
        uvc_close(handle);
      }
      CHECK(device.ref == 1 && check_nothing_left(before) == EXIT_SUCCESS);
    }
  }
  return EXIT_SUCCESS;
}

/* Discovery sees the streaming interface, but the control header links none. */
static int check_no_linked_stream(int encoding_unit) {
  unsigned char extra[] = {
    12, 0x24, UVC_VC_HEADER, 0x50, 0x01, 12, 0, 0, 0, 0, 0, 0,
    13, 0x24, UVC_VC_ENCODING_UNIT, 2, 1, 0, 3, 1, 0, 0, 1, 0, 0
  };
  uvc_context_t context = {0};
  uvc_device_t **list = NULL;
  uvc_device_handle_t *handle = NULL;
  struct libusb_interface_descriptor control;
  struct libusb_interface interfaces[2];
  struct libusb_config_descriptor config;
  int before = live_blocks;

  plug_in(1);
  config = *bus_config;
  control = config.interface[0].altsetting[0];
  if (encoding_unit)
    extra[5] = sizeof(extra);
  control.extra = extra;
  control.extra_length = extra[5];
  interfaces[0] = (struct libusb_interface) {&control, 1};
  interfaces[1] = config.interface[1];
  config.interface = interfaces;
  bus_config = &config;

  CHECK(uvc_find_devices(&context, &list, 0x1234, 0, NULL) == UVC_SUCCESS);
  CHECK(list[0] != NULL && list[1] == NULL);
  CHECK(uvc_open(list[0], &handle) == UVC_SUCCESS);
  CHECK(uvc_get_format_descs(handle) == NULL);
  uvc_close(handle);
  uvc_free_device_list(list, 1);
  return check_nothing_left(before);
}

enum lookup { LIST_ALL, FIND_ALL, FIND_ONE };

/* The same for listing three cameras, finding all three, or finding the last one
 * by its serial number. A list that lacks a camera must not pass for a whole one. */
static int check_sweep_list(enum owner owner, enum lookup lookup) {
  uvc_context_t context = {0};
  int before = live_blocks, count = 0;

  plug_in(3);
  refused = owner;
  for (fail_at = 0; fail_at <= count; ++fail_at) {
    uvc_device_t **list = NULL, *one = NULL;
    uvc_error_t result;
    int i;

    requests = 0;
    if (lookup == LIST_ALL)
      result = uvc_get_device_list(&context, &list);
    else if (lookup == FIND_ALL)
      result = uvc_find_devices(&context, &list, 0x1234, 0, NULL);
    else
      result = uvc_find_device(&context, &one, 0, 0, "string 3 of 2");
    if (fail_at) {
      if (result != UVC_ERROR_NO_MEM)
        fprintf(stderr, "request %d of %d refused: result=%d\n", fail_at, count, result);
      CHECK(result == UVC_ERROR_NO_MEM && list == NULL && one == NULL);
    } else {
      count = requests;
      CHECK(result == UVC_SUCCESS);
      if (lookup == FIND_ONE) {
        CHECK(one != NULL && one->usb_dev == bus[2]);
        uvc_unref_device(one);
      } else {
        for (i = 0; i < 3; ++i)
          CHECK(list[i] != NULL && list[i]->usb_dev == bus[i]);
        CHECK(list[3] == NULL);
        uvc_free_device_list(list, 1);
      }
    }
    CHECK(check_nothing_left(before) == EXIT_SUCCESS);
  }
  printf("lookup=%d libusb=%d: refused %d requests\n", lookup, owner, count);
  /* The list and two for each camera, then what the search adds. */
  CHECK(count >= (lookup == LIST_ALL ? 7 : owner == LIBUSBS ? 22 : lookup == FIND_ALL ? 23 : 19));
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
  if (strcmp(argv[2], "diag_depth") == 0)
    return check_depth(0);
  if (strcmp(argv[2], "format_depth") == 0)
    return check_depth(1);
  if (strcmp(argv[2], "no_match") == 0)
    return check_no_match();
  if (strcmp(argv[2], "unreadable_device") == 0)
    return check_unreadable_device();
  if (strcmp(argv[2], "no_camera_terminal") == 0)
    return check_no_camera_terminal();
  if (strcmp(argv[2], "encoding_unit") == 0)
    return check_encoding_unit();
  if (strcmp(argv[2], "after_endpoint") == 0)
    return check_after_endpoint();
  if (strcmp(argv[2], "parser_short_block") == 0)
    return check_parser_short_block();
  if (strcmp(argv[2], "format_fields") == 0)
    return check_format_fields();
  if (strcmp(argv[2], "null_endpoint_control") == 0)
    return check_null_endpoint_control();
  if (strcmp(argv[2], "no_linked_stream") == 0)
    return check_no_linked_stream(0);
  if (strcmp(argv[2], "no_linked_stream_encoding_unit") == 0)
    return check_no_linked_stream(1);
  if (strcmp(argv[2], "alloc_sweep_open") == 0)
    return check_sweep_open(OURS, 0);
  if (strcmp(argv[2], "alloc_sweep_wrap") == 0)
    return check_sweep_open(OURS, 1);
  if (strcmp(argv[2], "open_reads_no_names") == 0)
    return check_open_reads_no_names();
  if (strcmp(argv[2], "alloc_sweep_list") == 0)
    return check_sweep_list(OURS, LIST_ALL);
  if (strcmp(argv[2], "alloc_sweep_find") == 0)
    return check_sweep_list(OURS, FIND_ALL) == EXIT_SUCCESS
        && check_sweep_list(OURS, FIND_ONE) == EXIT_SUCCESS ? EXIT_SUCCESS : EXIT_FAILURE;
  if (strcmp(argv[2], "libusb_no_mem_open") == 0)
    return check_sweep_open(LIBUSBS, 0) == EXIT_SUCCESS
        && check_sweep_open(LIBUSBS, 1) == EXIT_SUCCESS ? EXIT_SUCCESS : EXIT_FAILURE;
  if (strcmp(argv[2], "libusb_no_mem_list") == 0)
    return check_sweep_list(LIBUSBS, LIST_ALL);
  if (strcmp(argv[2], "libusb_no_mem_find") == 0)
    return check_sweep_list(LIBUSBS, FIND_ALL) == EXIT_SUCCESS
        && check_sweep_list(LIBUSBS, FIND_ONE) == EXIT_SUCCESS ? EXIT_SUCCESS : EXIT_FAILURE;
  if ((rows = check_rows(argv[2])) != 0)
    return rows > 0 ? EXIT_SUCCESS : EXIT_FAILURE;
  fprintf(stderr, "unknown case: %s\n", argv[2]);
  return EXIT_FAILURE;
}
