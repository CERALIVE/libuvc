/* Status packets that a camera sends on its VideoControl interrupt endpoint.
 *
 * src/device.c is compiled into this program a second time with UVC_DEBUGGING, see
 * CMakeLists.txt: some of its reads of a packet only happen in a debug message. */
#include "libuvc/libuvc.h"
#include "libuvc/libuvc_internal.h"

#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <unistd.h>

void uvc_process_control_status(uvc_device_handle_t *, unsigned char *, int);
void uvc_process_streaming_status(uvc_device_handle_t *, unsigned char *, int);

#define CHECK(expression) do { \
  if (!(expression)) { \
    fprintf(stderr, "CHECK failed at %s:%d: %s\n", \
            __FILE__, __LINE__, #expression); \
    return EXIT_FAILURE; \
  } \
} while (0)

/* A stream error may stop after bEvent. The packet ends where readable memory
 * ends, so reading the missing bValue kills the program in every build. */
static int check_short_error_packet(void) {
  static const unsigned char packet[3] = {2, 1, 1};
  size_t page = (size_t) sysconf(_SC_PAGESIZE);
  unsigned char *memory = mmap(NULL, 2 * page, PROT_READ | PROT_WRITE,
                               MAP_PRIVATE | MAP_ANONYMOUS, -1, 0);
  uvc_device_handle_t handle = {0};

  CHECK(memory != MAP_FAILED);
  CHECK(mprotect(memory + page, page, PROT_NONE) == 0);
  memcpy(memory + page - sizeof(packet), packet, sizeof(packet));
  uvc_process_streaming_status(&handle, memory + page - sizeof(packet), sizeof(packet));
  CHECK(munmap(memory, 2 * page) == 0);
  return EXIT_SUCCESS;
}

static int reports;
static enum uvc_status_attribute reported;

static void on_status(enum uvc_status_class status_class, int event, int selector,
                      enum uvc_status_attribute attribute, void *data,
                      size_t data_length, void *user) {
  (void) status_class;
  (void) event;
  (void) selector;
  (void) data;
  (void) data_length;
  (void) user;
  ++reports;
  reported = attribute;
}

/* UVC 1.5 defines attributes 0 to 4. A program gets those as they are and any
 * other value as the unknown one. */
static int check_reserved_attribute(void) {
  uvc_input_terminal_t terminal = {.bTerminalID = 1};
  uvc_device_info_t info = {.ctrl_if = {.input_term_descs = &terminal}};
  uvc_device_handle_t handle = {.info = &info, .status_mutex = PTHREAD_MUTEX_INITIALIZER};
  int attribute;

  uvc_set_status_callback(&handle, on_status, NULL);
  for (attribute = 0; attribute < 256; ++attribute) {
    unsigned char packet[6] = {1, 1, 0, UVC_CT_ZOOM_ABSOLUTE_CONTROL,
                               (unsigned char) attribute, 0};

    reports = 0;
    uvc_process_control_status(&handle, packet, sizeof(packet));
    CHECK(reports == 1);
    CHECK(reported == (attribute <= UVC_STATUS_ATTRIBUTE_MAX_CHANGE ?
                       (enum uvc_status_attribute) attribute : UVC_STATUS_ATTRIBUTE_UNKNOWN));
  }
  CHECK(pthread_mutex_destroy(&handle.status_mutex) == 0);
  return EXIT_SUCCESS;
}

int main(int argc, char **argv) {
  CHECK(argc == 3 && strcmp(argv[1], "--case") == 0);
  if (strcmp(argv[2], "short_error_packet") == 0)
    return check_short_error_packet();
  if (strcmp(argv[2], "reserved_attribute") == 0)
    return check_reserved_attribute();
  fprintf(stderr, "unknown case: %s\n", argv[2]);
  return EXIT_FAILURE;
}
