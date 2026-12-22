/*********************************************************************
* Software License Agreement (BSD License)
*
*  Copyright (C) 2010-2012 Ken Tossell
*  All rights reserved.
*
*  Redistribution and use in source and binary forms, with or without
*  modification, are permitted provided that the following conditions
*  are met:
*
*   * Redistributions of source code must retain the above copyright
*     notice, this list of conditions and the following disclaimer.
*   * Redistributions in binary form must reproduce the above
*     copyright notice, this list of conditions and the following
*     disclaimer in the documentation and/or other materials provided
*     with the distribution.
*   * Neither the name of the author nor other contributors may be
*     used to endorse or promote products derived from this software
*     without specific prior written permission.
*
*  THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS
*  "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT
*  LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS
*  FOR A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE
*  COPYRIGHT OWNER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT,
*  INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING,
*  BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES;
*  LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER
*  CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT
*  LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN
*  ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE
*  POSSIBILITY OF SUCH DAMAGE.
*********************************************************************/
/**
\mainpage libuvc: a cross-platform library for USB video devices

\b libuvc is a library that supports enumeration, control and streaming
for USB Video Class (UVC) devices, such as consumer webcams.

\section features Features
\li UVC device \ref device "discovery and management" API
\li \ref streaming "Video streaming" (device to host) with asynchronous/callback and synchronous/polling modes
\li Read/write access to standard \ref ctrl "device settings"
\li \ref frame "Conversion" between various formats: RGB, YUV, JPEG, etc.
\li Tested on Mac and Linux, portable to Windows and some BSDs

\section roadmap Roadmap
\li Bulk-mode image capture
\li One-shot image capture
\li Improved support for standard settings
\li Support for "extended" (vendor-defined) settings

\section misc Misc.
\p The source code can be found at https://github.com/libuvc/libuvc/. To build
the library, install <a href="https://libusb.info/">libusb</a> 1.0.21 or newer and run:

\code
$ git clone https://github.com/libuvc/libuvc.git
$ cd libuvc
$ mkdir build
$ cd build
$ cmake -DCMAKE_BUILD_TYPE=Release ..
$ make && make install
\endcode

\section Example
In this example, libuvc is used to acquire images in a 30 fps, 640x480
YUV stream from a UVC device such as a standard webcam.

\include example.c

*/

/**
 * @defgroup init Library initialization/deinitialization
 * @brief Setup routines used to construct UVC access contexts
 */
#include "libuvc/libuvc.h"
#include "libuvc/libuvc_internal.h"

/** @internal
 * @brief Event handler thread
 * There's one of these per UVC context.
 * @todo We shouldn't run this if we don't own the USB context
 */
void *_uvc_handle_events(void *arg) {
  uvc_context_t *ctx = (uvc_context_t *) arg;

  while (!__atomic_load_n(&ctx->kill_handler_thread, __ATOMIC_ACQUIRE)) {
    /* uvc_stop_handler_thread() interrupts this wait. Another thread handling
     * events on this context can take that interrupt, so never wait for longer. */
    struct timeval limit = {1, 0};
    libusb_handle_events_timeout_completed(ctx->usb_ctx, &limit, NULL);
  }
  return NULL;
}

/** @brief Initializes the UVC context
 * @ingroup init
 *
 * @note If you provide your own USB context, you must handle
 * libusb event processing using a function such as libusb_handle_events.
 *
 * @param[out] pctx The location where the context reference should be stored.
 * @param[in]  usb_ctx Optional USB context to use
 * @return Error opening context or UVC_SUCCESS
 */
uvc_error_t uvc_init(uvc_context_t **pctx, struct libusb_context *usb_ctx) {
  uvc_error_t ret = UVC_SUCCESS;
  uvc_context_t *ctx = calloc(1, sizeof(*ctx));

  if (ctx == NULL)
    return UVC_ERROR_NO_MEM;

  if (usb_ctx == NULL) {
    ret = libusb_init(&ctx->usb_ctx);
    ctx->own_usb_ctx = 1;
    if (ret != UVC_SUCCESS) {
      free(ctx);
      ctx = NULL;
    }
  } else {
    ctx->own_usb_ctx = 0;
    ctx->usb_ctx = usb_ctx;
  }

  if (ctx != NULL)
    *pctx = ctx;

  return ret;
}

/**
 * @brief Closes the UVC context, shutting down any active cameras.
 * @ingroup init
 *
 * @note This function invalides any existing references to the context's
 * cameras.
 *
 * If no USB context was provided to #uvc_init, the UVC-specific USB
 * context will be destroyed.
 *
 * @param ctx UVC context to shut down
 */
void uvc_exit(uvc_context_t *ctx) {
  uvc_device_handle_t *devh, *devh_tmp;

  /* lifetime hotfix (round 5): uvc_close(devh), on its NORMAL (non-quarantine)
   * path, DL_DELETEs devh from ctx->open_devices and then uvc_free_devh(devh)s
   * it. A plain DL_FOREACH reads el->next in its increment step AFTER the body
   * runs, so once uvc_close() has freed the current node the next iteration
   * dereferences freed memory -- a use-after-free reproducible whenever two or
   * more devices are open on the same context (e.g. one quarantined handle plus
   * one live normally-open device). Iterate with DL_FOREACH_SAFE, which caches
   * next in devh_tmp BEFORE the body runs, mirroring uvc_stop_streaming()'s
   * DL_FOREACH_SAFE over devh->streams (uvc_stream_close() frees strmh the same
   * way). */
  DL_FOREACH_SAFE(ctx->open_devices, devh, devh_tmp) {
    uvc_close(devh);
  }

  /* context-lifetime hotfix (round 3): a quarantined uvc_close() (a dead device
   * whose cancelled transfers never completed within the bounded stop wait)
   * returns without killing/joining the event handler thread, so
   * _uvc_handle_events() may still be looping on ctx->usb_ctx. Tearing the
   * context down here -- libusb_exit(usb_ctx) then free(ctx) -- would pull both
   * out from under that live thread: a use-after-free / race on the libusb
   * context. Intentionally leak ctx (and usb_ctx) instead, mirroring the
   * strmh/devh quarantine leaks. Bounded: uvc_exit() still returns immediately;
   * the leaked thread keeps servicing a valid, never-freed context. */
  if (ctx->has_quarantined_device) {
    UVC_DEBUG("context %p has a quarantined device handle; leaking the context "
              "(skipping libusb_exit + free) so the still-running event handler "
              "thread never dereferences a freed libusb context", (void *) ctx);
    return;
  }

  if (ctx->own_usb_ctx)
    libusb_exit(ctx->usb_ctx);

  free(ctx);
}

/**
 * @internal
 * @brief Spawns a handler thread for the context
 * @ingroup init
 *
 * uvc_open calls this if no devices are already open (and being handled),
 * before it submits a transfer: until then a failure has nothing to wait for.
 *
 * @return UVC_ERROR_NO_MEM if the system can't start another thread
 */
uvc_error_t uvc_start_handler_thread(uvc_context_t *ctx) {
  if (ctx->own_usb_ctx) {
    /* Still set if a thread on this context was stopped before: a new one would
     * return at once. */
    ctx->kill_handler_thread = 0;
    if (pthread_create(&ctx->handler_thread, NULL, _uvc_handle_events, (void*) ctx))
      return UVC_ERROR_NO_MEM;
  }
  return UVC_SUCCESS;
}

/**
 * @internal
 * @brief Stops the context's handler thread and waits until it has ended
 * @ingroup init
 *
 * libusb keeps an interrupt until a thread handles events, so it also reaches
 * one that has read the flag but is not waiting yet. libusb_close() would only
 * wake a thread that already waits.
 *
 * @pre The thread was started, and no transfer is in flight
 */
void uvc_stop_handler_thread(uvc_context_t *ctx) {
  __atomic_store_n(&ctx->kill_handler_thread, 1, __ATOMIC_RELEASE);
  libusb_interrupt_event_handler(ctx->usb_ctx);
  pthread_join(ctx->handler_thread, NULL);
}

