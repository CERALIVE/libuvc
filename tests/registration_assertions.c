/* Replace and remove a callback while the event thread delivers packets. */
#include "libuvc/libuvc.h"
#include "libuvc/libuvc_internal.h"

#include <pthread.h>
#include <stdatomic.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

void uvc_process_status_xfer(uvc_device_handle_t *, struct libusb_transfer *);

#define CHECK(expression) do { \
  if (!(expression)) { \
    fprintf(stderr, "CHECK failed at %s:%d: %s\n", \
            __FILE__, __LINE__, #expression); \
    return EXIT_FAILURE; \
  } \
} while (0)

static uvc_input_terminal_t terminal = {.bTerminalID = 1};
static uvc_device_info_t info = {.ctrl_if = {.input_term_descs = &terminal}};
static uvc_device_handle_t handle = {.info = &info, .status_mutex = PTHREAD_MUTEX_INITIALIZER};
static int button, owners[2];
static atomic_int done;
/* Only the dispatching thread updates these counters. */
static int delivered, mismatched;

static void record(void *user, int owner) {
  ++delivered;
  if (user != &owners[owner])
    ++mismatched;
}

#define CALLBACKS(n) \
  static void status_##n(enum uvc_status_class cls, int event, int selector, \
                         enum uvc_status_attribute attr, void *data, \
                         size_t length, void *user) { \
    (void) cls; (void) event; (void) selector; \
    (void) attr; (void) data; (void) length; \
    record(user, n); \
    if (delivered % 1000 == 0) \
      uvc_set_status_callback(&handle, NULL, NULL); \
  } \
  static void button_##n(int number, int state, void *user) { \
    (void) number; (void) state; \
    record(user, n); \
    if (delivered % 1000 == 0) \
      uvc_set_button_callback(&handle, NULL, NULL); \
  }
CALLBACKS(0)
CALLBACKS(1)

static void *dispatch(void *arg) {
  unsigned char status[] = {1, 1, 0, UVC_CT_ZOOM_ABSOLUTE_CONTROL, 0, 0};
  unsigned char press[] = {2, 1, 0, 1};
  struct libusb_transfer transfer = {
    .buffer = button ? press : status,
    .actual_length = button ? sizeof(press) : sizeof(status)
  };
  (void) arg;

  while (delivered < 100000)
    uvc_process_status_xfer(&handle, &transfer);
  atomic_store(&done, 1);
  return NULL;
}

int main(int argc, char **argv) {
  pthread_t thread;
  CHECK(argc == 3 && strcmp(argv[1], "--case") == 0);
  button = strcmp(argv[2], "button_registration") == 0;
  CHECK(button || strcmp(argv[2], "status_registration") == 0);
  CHECK(pthread_create(&thread, NULL, dispatch, NULL) == 0);
  while (!atomic_load(&done)) {
    if (button) {
      uvc_set_button_callback(&handle, button_0, &owners[0]);
      uvc_set_button_callback(&handle, button_1, &owners[1]);
      uvc_set_button_callback(&handle, NULL, NULL);
    } else {
      uvc_set_status_callback(&handle, status_0, &owners[0]);
      uvc_set_status_callback(&handle, status_1, &owners[1]);
      uvc_set_status_callback(&handle, NULL, NULL);
    }
  }
  CHECK(pthread_join(thread, NULL) == 0);
  CHECK(pthread_mutex_destroy(&handle.status_mutex) == 0);
  fprintf(stderr, "%d of %d callbacks got the wrong context\n", mismatched, delivered);
  CHECK(mismatched == 0);
  return EXIT_SUCCESS;
}
