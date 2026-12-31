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
 * @defgroup device Device handling and enumeration
 * @brief Support for finding, inspecting and opening UVC devices
 */

#include "libuvc/libuvc.h"
#include "libuvc/libuvc_internal.h"

int uvc_already_open(uvc_context_t *ctx, struct libusb_device *usb_dev);
void uvc_free_devh(uvc_device_handle_t *devh);

uvc_error_t uvc_get_device_info(uvc_device_handle_t *devh, uvc_device_info_t **info);
void uvc_free_device_info(uvc_device_info_t *info);

uvc_error_t uvc_scan_control(uvc_device_handle_t *devh, uvc_device_info_t *info);
uvc_error_t uvc_parse_vc(uvc_device_t *dev,
			 uvc_device_info_t *info,
			 const unsigned char *block, size_t block_size);
uvc_error_t uvc_parse_vc_selector_unit(uvc_device_t *dev,
					uvc_device_info_t *info,
					const unsigned char *block, size_t block_size);
uvc_error_t uvc_parse_vc_extension_unit(uvc_device_t *dev,
					uvc_device_info_t *info,
					const unsigned char *block,
					size_t block_size);
uvc_error_t uvc_parse_vc_header(uvc_device_t *dev,
				uvc_device_info_t *info,
				const unsigned char *block, size_t block_size);
uvc_error_t uvc_parse_vc_input_terminal(uvc_device_t *dev,
					uvc_device_info_t *info,
					const unsigned char *block,
					size_t block_size);
uvc_error_t uvc_parse_vc_processing_unit(uvc_device_t *dev,
					 uvc_device_info_t *info,
					 const unsigned char *block,
					 size_t block_size);

uvc_error_t uvc_scan_streaming(uvc_device_t *dev,
			       uvc_device_info_t *info,
			       int interface_number);
uvc_error_t uvc_parse_vs(uvc_device_t *dev,
			 uvc_device_info_t *info,
			 uvc_streaming_interface_t *stream_if,
			 const unsigned char *block, size_t block_size);
uvc_error_t uvc_parse_vs_format_uncompressed(uvc_streaming_interface_t *stream_if,
					     const unsigned char *block,
					     size_t block_size);
uvc_error_t uvc_parse_vs_format_mjpeg(uvc_streaming_interface_t *stream_if,
					     const unsigned char *block,
					     size_t block_size);
uvc_error_t uvc_parse_vs_frame_uncompressed(uvc_streaming_interface_t *stream_if,
					    const unsigned char *block,
					    size_t block_size);
uvc_error_t uvc_parse_vs_frame_format(uvc_streaming_interface_t *stream_if,
					    const unsigned char *block,
					    size_t block_size);
uvc_error_t uvc_parse_vs_frame_frame(uvc_streaming_interface_t *stream_if,
					    const unsigned char *block,
					    size_t block_size);
uvc_error_t uvc_parse_vs_input_header(uvc_streaming_interface_t *stream_if,
				      const unsigned char *block,
				      size_t block_size);

void LIBUSB_CALL _uvc_status_callback(struct libusb_transfer *transfer);

/** @internal
 * @brief Test whether the specified USB device has been opened as a UVC device
 * @ingroup device
 *
 * @param ctx Context in which to search for the UVC device
 * @param usb_dev USB device to find
 * @return true if the device is open in this context
 */
int uvc_already_open(uvc_context_t *ctx, struct libusb_device *usb_dev) {
  uvc_device_handle_t *devh;

  DL_FOREACH(ctx->open_devices, devh) {
    if (usb_dev == devh->dev->usb_dev)
      return 1;
  }

  return 0;
}

/** @brief Finds a camera identified by vendor, product and/or serial number
 * @ingroup device
 *
 * @param[in] ctx UVC context in which to search for the camera
 * @param[out] dev Reference to the camera, or NULL if not found
 * @param[in] vid Vendor ID number, optional
 * @param[in] pid Product ID number, optional
 * @param[in] sn Serial number or NULL
 * @return Error finding device or UVC_SUCCESS
 */
uvc_error_t uvc_find_device(
    uvc_context_t *ctx, uvc_device_t **dev,
    int vid, int pid, const char *sn) {
  uvc_error_t ret = UVC_SUCCESS;

  uvc_device_t **list;
  uvc_device_t *test_dev;
  int dev_idx;
  int found_dev;

  UVC_ENTER();

  ret = uvc_get_device_list(ctx, &list);

  if (ret != UVC_SUCCESS) {
    UVC_EXIT(ret);
    return ret;
  }

  dev_idx = 0;
  found_dev = 0;

  while (!found_dev && (test_dev = list[dev_idx++]) != NULL) {
    uvc_device_descriptor_t *desc;

    ret = uvc_get_device_descriptor(test_dev, &desc);
    if (ret == UVC_ERROR_NO_MEM)
      break; /* This may be the camera, so "not found" would be wrong. */
    if (ret != UVC_SUCCESS)
      continue;

    if ((!vid || desc->idVendor == vid)
        && (!pid || desc->idProduct == pid)
        && (!sn || (desc->serialNumber && !strcmp(desc->serialNumber, sn))))
      found_dev = 1;

    uvc_free_device_descriptor(desc);
  }

  if (found_dev)
    uvc_ref_device(test_dev);

  uvc_free_device_list(list, 1);

  if (found_dev) {
    *dev = test_dev;
    UVC_EXIT(UVC_SUCCESS);
    return UVC_SUCCESS;
  } else {
    if (ret != UVC_ERROR_NO_MEM)
      ret = UVC_ERROR_NO_DEVICE;
    UVC_EXIT(ret);
    return ret;
  }
}

/** @brief Finds all cameras identified by vendor, product and/or serial number
 * @ingroup device
 *
 * @note On success, free the list with uvc_free_device_list(devs, 1) when
 * you're done: the list holds a reference to each device.
 *
 * @param[in] ctx UVC context in which to search for the camera
 * @param[out] devs List of matching cameras, set only on success
 * @param[in] vid Vendor ID number, optional
 * @param[in] pid Product ID number, optional
 * @param[in] sn Serial number or NULL
 * @return Error finding device or UVC_SUCCESS
 */
uvc_error_t uvc_find_devices(
    uvc_context_t *ctx, uvc_device_t ***devs,
    int vid, int pid, const char *sn) {
  uvc_error_t ret = UVC_SUCCESS;

  uvc_device_t **list;
  uvc_device_t *test_dev;
  int dev_idx;
  int found_dev;

  uvc_device_t **list_internal;
  int num_uvc_devices;

  UVC_ENTER();

  ret = uvc_get_device_list(ctx, &list);

  if (ret != UVC_SUCCESS) {
    UVC_EXIT(ret);
    return ret;
  }

  num_uvc_devices = 0;
  dev_idx = 0;
  found_dev = 0;

  list_internal = malloc(sizeof(*list_internal));
  if (list_internal == NULL) {
    uvc_free_device_list(list, 1);
    UVC_EXIT(UVC_ERROR_NO_MEM);
    return UVC_ERROR_NO_MEM;
  }
  *list_internal = NULL;

  while ((test_dev = list[dev_idx++]) != NULL) {
    uvc_device_descriptor_t *desc;

    ret = uvc_get_device_descriptor(test_dev, &desc);
    if (ret == UVC_ERROR_NO_MEM)
      break;
    if (ret != UVC_SUCCESS)
      continue;

    if ((!vid || desc->idVendor == vid)
        && (!pid || desc->idProduct == pid)
        && (!sn || (desc->serialNumber && !strcmp(desc->serialNumber, sn)))) {
      uvc_device_t **longer = realloc(list_internal, (num_uvc_devices + 2) * sizeof(*longer));

      if (longer == NULL) {
        uvc_free_device_descriptor(desc);
        ret = UVC_ERROR_NO_MEM;
        break;
      }
      list_internal = longer;

      found_dev = 1;
      uvc_ref_device(test_dev);

      num_uvc_devices++;
      list_internal[num_uvc_devices - 1] = test_dev;
      list_internal[num_uvc_devices] = NULL;
    }

    uvc_free_device_descriptor(desc);
  }

  uvc_free_device_list(list, 1);

  if (ret == UVC_ERROR_NO_MEM) {
    uvc_free_device_list(list_internal, 1);
    UVC_EXIT(ret);
    return ret;
  }

  if (found_dev) {
    *devs = list_internal;
    UVC_EXIT(UVC_SUCCESS);
    return UVC_SUCCESS;
  } else {
    free(list_internal);
    UVC_EXIT(UVC_ERROR_NO_DEVICE);
    return UVC_ERROR_NO_DEVICE;
  }
}

/** @brief Get the number of the bus to which the device is attached
 * @ingroup device
 */
uint8_t uvc_get_bus_number(uvc_device_t *dev) {
  return libusb_get_bus_number(dev->usb_dev);
}

/** @brief Get the number assigned to the device within its bus
 * @ingroup device
 */
uint8_t uvc_get_device_address(uvc_device_t *dev) {
  return libusb_get_device_address(dev->usb_dev);
}

static uvc_error_t uvc_open_internal(uvc_device_t *dev, struct libusb_device_handle *usb_devh, uvc_device_handle_t **devh);

#if LIBUSB_API_VERSION >= 0x01000107
/** @brief Wrap a platform-specific system device handle and obtain a UVC device handle.
 * The handle allows you to use libusb to perform I/O on the device in question.
 *
 * On Linux, the system device handle must be a valid file descriptor opened on the device node.
 *
 * The system device handle must remain open until uvc_close() is called. The system device handle will not be closed by uvc_close().
 * @ingroup device
 *
 * @param sys_dev the platform-specific system device handle
 * @param context UVC context to prepare the device
 * @param[out] devh Handle on opened device
 * @return Error opening device or SUCCESS
 */
uvc_error_t uvc_wrap(
    int sys_dev,
    uvc_context_t *context,
    uvc_device_handle_t **devh) {
  uvc_error_t ret;
  struct libusb_device_handle *usb_devh;

  UVC_ENTER();

  uvc_device_t *dev = NULL;
  int err = libusb_wrap_sys_device(context->usb_ctx, sys_dev, &usb_devh);
  UVC_DEBUG("libusb_wrap_sys_device() = %d", err);
  if (err != LIBUSB_SUCCESS) {
    UVC_EXIT(err);
    return err;
  }

#if LIBUVC_AUTO_DETACH_KERNEL_DRIVER
  /* Auto-detach any kernel driver (e.g. uvcvideo) when we claim interfaces.
   * Without this, uvc_open_internal will fail because the
   * kernel driver is still bound to the device UVC interfaces.
   *
   * CeraLive: this behavior is configurable via the
   * LIBUVC_AUTO_DETACH_KERNEL_DRIVER CMake option (default ON). Consumers
   * that manage kernel-driver detach themselves can build with
   * -DLIBUVC_AUTO_DETACH_KERNEL_DRIVER=OFF to disable it. */
  libusb_set_auto_detach_kernel_driver(usb_devh, 1);
#endif

  dev = calloc(1, sizeof(uvc_device_t));
  if (dev == NULL) {
    libusb_close(usb_devh);
    UVC_EXIT(UVC_ERROR_NO_MEM);
    return UVC_ERROR_NO_MEM;
  }
  dev->ctx = context;
  dev->usb_dev = libusb_get_device(usb_devh);

  ret = uvc_open_internal(dev, usb_devh, devh);
  UVC_EXIT(ret);
  return ret;
}
#endif

/** @brief Open a UVC device
 * @ingroup device
 *
 * @param dev Device to open
 * @param[out] devh Handle on opened device
 * @return Error opening device or SUCCESS
 */
uvc_error_t uvc_open(
    uvc_device_t *dev,
    uvc_device_handle_t **devh) {
  uvc_error_t ret;
  struct libusb_device_handle *usb_devh;

  UVC_ENTER();

  ret = libusb_open(dev->usb_dev, &usb_devh);
  UVC_DEBUG("libusb_open() = %d", ret);

  if (ret != UVC_SUCCESS) {
    UVC_EXIT(ret);
    return ret;
  }

  ret = uvc_open_internal(dev, usb_devh, devh);
  UVC_EXIT(ret);
  return ret;
}

static uvc_error_t uvc_open_internal(
    uvc_device_t *dev,
    struct libusb_device_handle *usb_devh,
    uvc_device_handle_t **devh) {
  uvc_error_t ret;
  uvc_device_handle_t *internal_devh;
  struct libusb_device_descriptor desc;
  int started_thread = 0;

  UVC_ENTER();

  uvc_ref_device(dev);

  internal_devh = calloc(1, sizeof(*internal_devh));
  if (internal_devh == NULL) {
    libusb_close(usb_devh);
    uvc_unref_device(dev);
    UVC_EXIT(UVC_ERROR_NO_MEM);
    return UVC_ERROR_NO_MEM;
  }
  internal_devh->dev = dev;
  internal_devh->usb_devh = usb_devh;
  pthread_mutex_init(&internal_devh->status_mutex, NULL);

  ret = uvc_get_device_info(internal_devh, &(internal_devh->info));

  if (ret != UVC_SUCCESS)
    goto fail;

  UVC_DEBUG("claiming control interface %d", internal_devh->info->ctrl_if.bInterfaceNumber);
  ret = uvc_claim_if(internal_devh, internal_devh->info->ctrl_if.bInterfaceNumber);
  if (ret != UVC_SUCCESS)
    goto fail;

  libusb_get_device_descriptor(dev->usb_dev, &desc);
  internal_devh->is_isight = (desc.idVendor == 0x05ac && desc.idProduct == 0x8501);

  if (dev->ctx->own_usb_ctx && dev->ctx->open_devices == NULL
      && !dev->ctx->has_quarantined_device) {
    /* Since this is our first device, we need to spawn the event handler thread.
     * context-lifetime hotfix (round 3): but NOT if this context has a
     * quarantined device -- open_devices was emptied when uvc_close() unlinked
     * that quarantined handle, yet its event handler thread was intentionally
     * never killed and is still looping on ctx->usb_ctx. Spawning here would run
     * a SECOND thread waiting for events on the same
     * libusb context (a reconnect after a dead-device disconnect hits exactly
     * this). The surviving first thread already services the whole context,
     * including this newly-opened device, so reopening needs no new thread.
     *
     * Before the status transfer is submitted: without the thread nothing would
     * ever hand a submitted transfer back, so a failure here could not free it. */
    ret = uvc_start_handler_thread(dev->ctx);
    if (ret != UVC_SUCCESS)
      goto fail;
    started_thread = 1;
  }

  if (internal_devh->info->ctrl_if.bEndpointAddress) {
    internal_devh->status_xfer = libusb_alloc_transfer(0);
    if (!internal_devh->status_xfer) {
      ret = UVC_ERROR_NO_MEM;
      goto fail;
    }

    libusb_fill_interrupt_transfer(internal_devh->status_xfer,
                                   usb_devh,
                                   internal_devh->info->ctrl_if.bEndpointAddress,
                                   internal_devh->status_buf,
                                   sizeof(internal_devh->status_buf),
                                   _uvc_status_callback,
                                   internal_devh,
                                   0);
    /* Marked in-flight BEFORE the submit, and under the mutex, because the
     * moment libusb accepts the transfer the event thread may run the callback
     * to completion -- including clearing this flag on a terminal status.
     * Setting it afterwards would overwrite that clear with a stale 1 and leave
     * a transfer libusb no longer owns looking permanently submitted. libusb
     * itself is entered under status_mutex here for the same reason
     * uvc_stop_status_xfer() does: one uniform lock order. */
    pthread_mutex_lock(&internal_devh->status_mutex);
    internal_devh->status_xfer_submitted = 1;
    ret = libusb_submit_transfer(internal_devh->status_xfer);
    UVC_DEBUG("libusb_submit_transfer() = %d", ret);
    if (ret)
      internal_devh->status_xfer_submitted = 0;
    pthread_mutex_unlock(&internal_devh->status_mutex);

    if (ret) {
      fprintf(stderr,
              "uvc: device has a status interrupt endpoint, but unable to read from it\n");
      goto fail;
    }
  }

  DL_APPEND(dev->ctx->open_devices, internal_devh);
  *devh = internal_devh;

  UVC_EXIT(ret);

  return ret;

 fail:
  if ( internal_devh->info ) {
    uvc_release_if(internal_devh, internal_devh->info->ctrl_if.bInterfaceNumber);
  }
  if (started_thread)
    uvc_stop_handler_thread(dev->ctx);
  libusb_close(usb_devh);
  uvc_unref_device(dev);
  uvc_free_devh(internal_devh);

  UVC_EXIT(ret);

  return ret;
}

/**
 * @internal
 * @brief Parses the complete device descriptor for a device
 * @ingroup device
 * @note Free *info with uvc_free_device_info when you're done
 *
 * @param dev Device to parse descriptor for
 * @param info Where to store a pointer to the new info struct
 */
uvc_error_t uvc_get_device_info(uvc_device_handle_t *devh,
				uvc_device_info_t **info) {
  uvc_error_t ret;
  uvc_device_info_t *internal_info;

  UVC_ENTER();

  internal_info = calloc(1, sizeof(*internal_info));
  if (!internal_info) {
    UVC_EXIT(UVC_ERROR_NO_MEM);
    return UVC_ERROR_NO_MEM;
  }

  ret = libusb_get_config_descriptor(devh->dev->usb_dev,
				     0,
				     &(internal_info->config));
  if (ret != UVC_SUCCESS) {
    free(internal_info);
    if (ret != UVC_ERROR_NO_MEM)
      ret = UVC_ERROR_IO;
    UVC_EXIT(ret);
    return ret;
  }

  ret = uvc_scan_control(devh, internal_info);
  if (ret != UVC_SUCCESS) {
    uvc_free_device_info(internal_info);
    UVC_EXIT(ret);
    return ret;
  }

  *info = internal_info;

  UVC_EXIT(ret);
  return ret;
}

/** @internal
 * @brief Frees a still image frame descriptor that is in no list
 */
static void uvc_free_still_frame_desc(uvc_still_frame_desc_t *still_frame) {
  uvc_still_frame_res_t *still_res, *still_res_tmp;

  DL_FOREACH_SAFE(still_frame->imageSizePatterns, still_res, still_res_tmp) {
    free(still_res);
  }

  free(still_frame->bCompression);
  free(still_frame);
}

/**
 * @internal
 * @brief Frees the device descriptor for a device
 * @ingroup device
 *
 * @param info Which device info block to free
 */
void uvc_free_device_info(uvc_device_info_t *info) {
  uvc_input_terminal_t *input_term, *input_term_tmp;
  uvc_selector_unit_t *selector_unit, *selector_unit_tmp;
  uvc_processing_unit_t *proc_unit, *proc_unit_tmp;
  uvc_extension_unit_t *ext_unit, *ext_unit_tmp;

  uvc_streaming_interface_t *stream_if, *stream_if_tmp;
  uvc_format_desc_t *format, *format_tmp;
  uvc_frame_desc_t *frame, *frame_tmp;
  uvc_still_frame_desc_t *still_frame, *still_frame_tmp;

  UVC_ENTER();

  DL_FOREACH_SAFE(info->ctrl_if.input_term_descs, input_term, input_term_tmp) {
    DL_DELETE(info->ctrl_if.input_term_descs, input_term);
    free(input_term);
  }

  DL_FOREACH_SAFE(info->ctrl_if.selector_unit_descs, selector_unit, selector_unit_tmp) {
    DL_DELETE(info->ctrl_if.selector_unit_descs, selector_unit);
    free(selector_unit);
  }

  DL_FOREACH_SAFE(info->ctrl_if.processing_unit_descs, proc_unit, proc_unit_tmp) {
    DL_DELETE(info->ctrl_if.processing_unit_descs, proc_unit);
    free(proc_unit);
  }

  DL_FOREACH_SAFE(info->ctrl_if.extension_unit_descs, ext_unit, ext_unit_tmp) {
    DL_DELETE(info->ctrl_if.extension_unit_descs, ext_unit);
    free(ext_unit);
  }

  DL_FOREACH_SAFE(info->stream_ifs, stream_if, stream_if_tmp) {
    DL_FOREACH_SAFE(stream_if->format_descs, format, format_tmp) {
      DL_FOREACH_SAFE(format->frame_descs, frame, frame_tmp) {
        if (frame->intervals)
          free(frame->intervals);

        DL_DELETE(format->frame_descs, frame);
        free(frame);
      }

      if(format->still_frame_desc) {
        DL_FOREACH_SAFE(format->still_frame_desc, still_frame, still_frame_tmp) {
          uvc_free_still_frame_desc(still_frame);
        }
      }

      DL_DELETE(stream_if->format_descs, format);
      free(format);
    }

    DL_DELETE(info->stream_ifs, stream_if);
    free(stream_if);
  }

  if (info->config)
    libusb_free_config_descriptor(info->config);

  free(info);

  UVC_EXIT_VOID();
}

/** @internal
 * @brief Read the strings that a device descriptor names
 *
 * A string that the device does not have, or does not answer for, stays NULL.
 */
static uvc_error_t get_device_strings(
        struct libusb_device_handle *usb_devh,
        const struct libusb_device_descriptor *usb_desc,
        uvc_device_descriptor_t *desc) {
  const struct {
    uint8_t index;
    const char **text;
  } strings[] = {
    {usb_desc->iSerialNumber, &desc->serialNumber},
    {usb_desc->iManufacturer, &desc->manufacturer},
    {usb_desc->iProduct, &desc->product}
  };
  unsigned char buf[64];
  size_t i;

  for (i = 0; i < sizeof(strings) / sizeof(strings[0]); ++i) {
    int bytes = libusb_get_string_descriptor_ascii(
        usb_devh, strings[i].index, buf, sizeof(buf));

    if (bytes == LIBUSB_ERROR_NO_MEM)
      return UVC_ERROR_NO_MEM;
    if (bytes <= 0)
      continue;

    *strings[i].text = strdup((const char*) buf);
    if (*strings[i].text == NULL)
      return UVC_ERROR_NO_MEM;
  }

  return UVC_SUCCESS;
}

/**
 * @brief Get a descriptor that contains the general information about
 * a device
 * @ingroup device
 *
 * Free *desc with uvc_free_device_descriptor when you're done.
 *
 * @param dev Device to fetch information about
 * @param[out] desc Descriptor structure
 * @return Error if unable to fetch information, else SUCCESS
 */
uvc_error_t uvc_get_device_descriptor(
    uvc_device_t *dev,
    uvc_device_descriptor_t **desc) {
  uvc_device_descriptor_t *desc_internal;
  struct libusb_device_descriptor usb_desc;
  struct libusb_device_handle *usb_devh;
  uvc_error_t ret;

  UVC_ENTER();

  ret = libusb_get_device_descriptor(dev->usb_dev, &usb_desc);

  if (ret != UVC_SUCCESS) {
    UVC_EXIT(ret);
    return ret;
  }

  desc_internal = calloc(1, sizeof(*desc_internal));
  if (desc_internal == NULL) {
    UVC_EXIT(UVC_ERROR_NO_MEM);
    return UVC_ERROR_NO_MEM;
  }
  desc_internal->idVendor = usb_desc.idVendor;
  desc_internal->idProduct = usb_desc.idProduct;

  ret = libusb_open(dev->usb_dev, &usb_devh);
  if (ret == UVC_SUCCESS) {
    ret = get_device_strings(usb_devh, &usb_desc, desc_internal);
    libusb_close(usb_devh);
  } else if (ret != UVC_ERROR_NO_MEM) {
    UVC_DEBUG("can't open device %04x:%04x, not fetching serial etc.",
	      usb_desc.idVendor, usb_desc.idProduct);
    ret = UVC_SUCCESS;
  }

  if (ret != UVC_SUCCESS) {
    uvc_free_device_descriptor(desc_internal);
    UVC_EXIT(ret);
    return ret;
  }

  *desc = desc_internal;

  UVC_EXIT(ret);
  return ret;
}

/**
 * @brief Frees a device descriptor created with uvc_get_device_descriptor
 * @ingroup device
 *
 * @param desc Descriptor to free
 */
void uvc_free_device_descriptor(
    uvc_device_descriptor_t *desc) {
  UVC_ENTER();

  if (desc->serialNumber)
    free((void*) desc->serialNumber);

  if (desc->manufacturer)
    free((void*) desc->manufacturer);

  if (desc->product)
    free((void*) desc->product);

  free(desc);

  UVC_EXIT_VOID();
}

/**
 * @brief Get a list of the UVC devices attached to the system
 * @ingroup device
 *
 * @note Free the list with uvc_free_device_list when you're done.
 *
 * @param ctx UVC context in which to list devices
 * @param list List of uvc_device structures
 * @return Error if unable to list devices, else SUCCESS
 */
uvc_error_t uvc_get_device_list(
    uvc_context_t *ctx,
    uvc_device_t ***list) {
  struct libusb_device **usb_dev_list;
  struct libusb_device *usb_dev;
  int num_usb_devices;

  uvc_device_t **list_internal;
  int num_uvc_devices;

  /* per device */
  int dev_idx;
  struct libusb_config_descriptor *config;
  struct libusb_device_descriptor desc;
  uint8_t got_interface;

  /* per interface */
  int interface_idx;
  const struct libusb_interface *interface;

  /* per altsetting */
  int altsetting_idx;
  const struct libusb_interface_descriptor *if_desc;

  UVC_ENTER();

  num_usb_devices = libusb_get_device_list(ctx->usb_ctx, &usb_dev_list);

  if (num_usb_devices < 0) {
    uvc_error_t ret = num_usb_devices == LIBUSB_ERROR_NO_MEM ? UVC_ERROR_NO_MEM : UVC_ERROR_IO;
    UVC_EXIT(ret);
    return ret;
  }

  list_internal = malloc(sizeof(*list_internal));
  if (list_internal == NULL) {
    libusb_free_device_list(usb_dev_list, 1);
    UVC_EXIT(UVC_ERROR_NO_MEM);
    return UVC_ERROR_NO_MEM;
  }
  *list_internal = NULL;

  num_uvc_devices = 0;
  dev_idx = -1;

  while ((usb_dev = usb_dev_list[++dev_idx]) != NULL) {
    got_interface = 0;

    int err = libusb_get_device_descriptor(usb_dev, &desc);
    if (err == LIBUSB_SUCCESS)
      err = libusb_get_config_descriptor(usb_dev, 0, &config);
    if (err == LIBUSB_ERROR_NO_MEM)
      goto no_mem; /* This may be a camera, so the list would lack it. */
    if (err != LIBUSB_SUCCESS)
      continue;

    for (interface_idx = 0;
	 !got_interface && interface_idx < config->bNumInterfaces;
	 ++interface_idx) {
      interface = &config->interface[interface_idx];

      for (altsetting_idx = 0;
	   !got_interface && altsetting_idx < interface->num_altsetting;
	   ++altsetting_idx) {
	if_desc = &interface->altsetting[altsetting_idx];

        // Skip TIS cameras that definitely aren't UVC even though they might
        // look that way

        if ( 0x199e == desc.idVendor && desc.idProduct  >= 0x8201 &&
            desc.idProduct <= 0x8208 ) {
          continue;
        }

        // Special case for Imaging Source cameras
	/* Video, Streaming */
        if ( 0x199e == desc.idVendor && ( 0x8101 == desc.idProduct ||
            0x8102 == desc.idProduct ) &&
            if_desc->bInterfaceClass == 255 &&
            if_desc->bInterfaceSubClass == 2 ) {
	  got_interface = 1;
	}

	/* Video, Streaming */
	if (if_desc->bInterfaceClass == 14 && if_desc->bInterfaceSubClass == 2) {
	  got_interface = 1;
	}
      }
    }

    libusb_free_config_descriptor(config);

    if (got_interface) {
      uvc_device_t **longer = realloc(list_internal, (num_uvc_devices + 2) * sizeof(*longer));
      if (longer == NULL)
        goto no_mem;
      list_internal = longer;

      uvc_device_t *uvc_dev = malloc(sizeof(*uvc_dev));
      if (uvc_dev == NULL)
        goto no_mem;
      uvc_dev->ctx = ctx;
      uvc_dev->ref = 0;
      uvc_dev->usb_dev = usb_dev;
      uvc_ref_device(uvc_dev);

      num_uvc_devices++;
      list_internal[num_uvc_devices - 1] = uvc_dev;
      list_internal[num_uvc_devices] = NULL;

      UVC_DEBUG("    UVC: %d", dev_idx);
    } else {
      UVC_DEBUG("non-UVC: %d", dev_idx);
    }
  }

  libusb_free_device_list(usb_dev_list, 1);

  *list = list_internal;

  UVC_EXIT(UVC_SUCCESS);
  return UVC_SUCCESS;

no_mem:
  uvc_free_device_list(list_internal, 1);
  libusb_free_device_list(usb_dev_list, 1);
  UVC_EXIT(UVC_ERROR_NO_MEM);
  return UVC_ERROR_NO_MEM;
}

/**
 * @brief Frees a list of device structures created with uvc_get_device_list.
 * @ingroup device
 *
 * @param list Device list to free
 * @param unref_devices Decrement the reference counter for each device
 * in the list, and destroy any entries that end up with zero references
 */
void uvc_free_device_list(uvc_device_t **list, uint8_t unref_devices) {
  uvc_device_t *dev;
  int dev_idx = 0;

  UVC_ENTER();

  if (unref_devices) {
    while ((dev = list[dev_idx++]) != NULL) {
      uvc_unref_device(dev);
    }
  }

  free(list);

  UVC_EXIT_VOID();
}

/**
 * @brief Get the uvc_device_t corresponding to an open device
 * @ingroup device
 *
 * @note Unref the uvc_device_t when you're done with it
 *
 * @param devh Device handle to an open UVC device
 */
uvc_device_t *uvc_get_device(uvc_device_handle_t *devh) {
  uvc_ref_device(devh->dev);
  return devh->dev;
}

/**
 * @brief Get the underlying libusb device handle for an open device
 * @ingroup device
 *
 * This can be used to access other interfaces on the same device, e.g.
 * a webcam microphone.
 *
 * @note The libusb device handle is only valid while the UVC device is open;
 * it will be invalidated upon calling uvc_close.
 *
 * @param devh UVC device handle to an open device
 */
libusb_device_handle *uvc_get_libusb_handle(uvc_device_handle_t *devh) {
  return devh->usb_devh;
}

/**
 * @brief Get camera terminal descriptor for the open device.
 *
 * @note Do not modify the returned structure.
 * @note The returned structure is part of a linked list, but iterating through
 * it will make it no longer the camera terminal
 *
 * @param devh Device handle to an open UVC device
 */
const uvc_input_terminal_t *uvc_get_camera_terminal(uvc_device_handle_t *devh) {
  const uvc_input_terminal_t *term = uvc_get_input_terminals(devh);
  while(term != NULL) {
    if (term->wTerminalType == UVC_ITT_CAMERA) {
      break;
    }
    else {
      term = term->next;
    }
  }
  return term;
}


/**
 * @brief Get input terminal descriptors for the open device.
 *
 * @note Do not modify the returned structure.
 * @note The returned structure is part of a linked list. Iterate through
 *       it by using the 'next' pointers.
 *
 * @param devh Device handle to an open UVC device
 */
const uvc_input_terminal_t *uvc_get_input_terminals(uvc_device_handle_t *devh) {
  return devh->info->ctrl_if.input_term_descs;
}

/**
 * @brief Get output terminal descriptors for the open device.
 *
 * @note Do not modify the returned structure.
 * @note The returned structure is part of a linked list. Iterate through
 *       it by using the 'next' pointers.
 *
 * @param devh Device handle to an open UVC device
 */
const uvc_output_terminal_t *uvc_get_output_terminals(uvc_device_handle_t *devh) {
  (void) devh;
  return NULL; /* @todo */
}

/**
 * @brief Get selector unit descriptors for the open device.
 *
 * @note Do not modify the returned structure.
 * @note The returned structure is part of a linked list. Iterate through
 *       it by using the 'next' pointers.
 *
 * @param devh Device handle to an open UVC device
 */
const uvc_selector_unit_t *uvc_get_selector_units(uvc_device_handle_t *devh) {
  return devh->info->ctrl_if.selector_unit_descs;
}

/**
 * @brief Get processing unit descriptors for the open device.
 *
 * @note Do not modify the returned structure.
 * @note The returned structure is part of a linked list. Iterate through
 *       it by using the 'next' pointers.
 *
 * @param devh Device handle to an open UVC device
 */
const uvc_processing_unit_t *uvc_get_processing_units(uvc_device_handle_t *devh) {
  return devh->info->ctrl_if.processing_unit_descs;
}

/**
 * @brief Get extension unit descriptors for the open device.
 *
 * @note Do not modify the returned structure.
 * @note The returned structure is part of a linked list. Iterate through
 *       it by using the 'next' pointers.
 *
 * @param devh Device handle to an open UVC device
 */
const uvc_extension_unit_t *uvc_get_extension_units(uvc_device_handle_t *devh) {
  return devh->info->ctrl_if.extension_unit_descs;
}

/**
 * @brief Get the UVC specification version this video function complies with.
 *
 * Per the spec, bcdUVC "identifies the release of the Video Device Class
 * Specification with which this video function and its descriptors are
 * compliant" -- it describes the video function of the open handle, not the
 * USB device, which may expose several.
 *
 * The value is the bcdUVC field of the VideoControl header, in BCD: 0x0100
 * for UVC 1.0, 0x010a for 1.0a, 0x0110 for 1.1, 0x0150 for 1.5.
 *
 * @param devh Device handle to an open UVC device
 */
uint16_t uvc_get_spec_version(uvc_device_handle_t *devh) {
  return devh->info->ctrl_if.bcdUVC;
}

/**
 * @brief Increment the reference count for a device
 * @ingroup device
 *
 * @param dev Device to reference
 */
void uvc_ref_device(uvc_device_t *dev) {
  UVC_ENTER();

  dev->ref++;
  libusb_ref_device(dev->usb_dev);

  UVC_EXIT_VOID();
}

/**
 * @brief Decrement the reference count for a device
 * @ingropu device
 * @note If the count reaches zero, the device will be discarded
 *
 * @param dev Device to unreference
 */
void uvc_unref_device(uvc_device_t *dev) {
  UVC_ENTER();

  libusb_unref_device(dev->usb_dev);
  dev->ref--;

  if (dev->ref == 0)
    free(dev);

  UVC_EXIT_VOID();
}

/** @internal
 * @brief Put an interface under the out-of-process reattach backstop.
 *
 * Armed BEFORE the detach, not after the claim. Whether a driver was there to
 * detach is not the question the backstop answers -- the question is whether
 * this process is the reason the interface is not bound, and that becomes true
 * the instant the detach ioctl lands, not when the claim returns. Arming an
 * interface that had no driver costs one ioctl the kernel answers with "nothing
 * to bind"; arming one this process turns out never to take is undone by the
 * disarm on every path out of uvc_claim_if() that does not end in a claim.
 *
 * The guard is created lazily by the first arm, so this is also where the
 * helper is forked -- now possibly for a claim that goes on to fail. The cost
 * of that is one forked process that wakes to an empty armed set and exits.
 */
static void uvc_arm_reattach_guard(uvc_device_handle_t *devh, int idx) {
  if (devh->reattach_guard == NULL) {
    struct libusb_device_descriptor desc;
    libusb_device *dev = devh->dev ? devh->dev->usb_dev : NULL;

    if (dev == NULL || libusb_get_device_descriptor(dev, &desc) != LIBUSB_SUCCESS)
      return;

    devh->reattach_guard = uvc_reattach_guard_create(
        libusb_get_bus_number(dev), libusb_get_device_address(dev),
        desc.idVendor, desc.idProduct, desc.bcdDevice);

    if (devh->reattach_guard == NULL) {
      UVC_DEBUG("no reattach guard for this device: an exit that skips "
                "uvc_close() will leave interface %d with no kernel driver", idx);
      return;
    }
  }

  uvc_reattach_guard_arm(devh->reattach_guard, idx);
}

/** @internal
 * Whether devh->claimed has a bit for this interface number: only 0 to 31 do.
 */
static int uvc_claim_has_bit(const uvc_device_handle_t *devh, int idx) {
  return idx >= 0 && idx < (int) (8 * sizeof(devh->claimed));
}

/** @internal
 * Claim a UVC interface, detaching the kernel driver if necessary.
 * @ingroup device
 *
 * @param devh UVC device handle
 * @param idx UVC interface index
 */
uvc_error_t uvc_claim_if(uvc_device_handle_t *devh, int idx) {
  int ret = UVC_SUCCESS;
  int reattach;

  UVC_ENTER();

  if (!uvc_claim_has_bit(devh, idx)) {
    UVC_EXIT(UVC_ERROR_INVALID_PARAM);
    return UVC_ERROR_INVALID_PARAM;
  }

  if ( devh->claimed & ( 1u << idx )) {
    UVC_DEBUG("attempt to claim already-claimed interface %d\n", idx );
    UVC_EXIT(ret);
    return ret;
  }

  /* Armed before anything is taken away, because from here until the claim
   * returns this process is what stands between the interface and its driver.
   * Arming after the claim -- what this used to do -- left the whole detach and
   * claim invisible to the backstop. */
  uvc_arm_reattach_guard(devh, idx);

  /* Tell libusb to detach any active kernel drivers. libusb will keep track of whether
   * it found a kernel driver for this interface. */
  ret = libusb_detach_kernel_driver(devh->usb_devh, idx);

  if (ret != UVC_SUCCESS && ret != LIBUSB_ERROR_NOT_FOUND
      && ret != LIBUSB_ERROR_NOT_SUPPORTED) {
    UVC_DEBUG("not claiming interface %d: unable to detach kernel driver (%s)",
              idx, uvc_strerror(ret));
    /* The driver is still exactly where it was. Unless an earlier call left it
     * detached, there is nothing to hand back and nothing for the helper to
     * repair. */
    if (!(devh->driver_owed & ( 1u << idx )))
      uvc_reattach_guard_disarm(devh->reattach_guard, idx);
    UVC_EXIT(ret);
    return ret;
  }
  if (ret == UVC_SUCCESS)
    devh->driver_owed |= ( 1u << idx );

  UVC_DEBUG("claiming interface %d", idx);
  ret = libusb_claim_interface(devh->usb_devh, idx);

  if (ret == UVC_SUCCESS) {
    devh->claimed |= ( 1u << idx );
    UVC_EXIT(ret);
    return ret;
  }

  if (!(devh->driver_owed & ( 1u << idx ))) {
    /* There was no driver to take, now or in an earlier call, so there is none to
     * hand back. libusb also answers NOT_FOUND while another process holds the
     * interface through usbfs, and neither this process nor the helper may
     * disturb that one. */
    UVC_DEBUG("interface %d not claimed (%s); it had no kernel driver to detach",
              idx, uvc_strerror(ret));
    uvc_reattach_guard_disarm(devh->reattach_guard, idx);
    UVC_EXIT(ret);
    return ret;
  }

  /* The detach landed and the claim did not -- a busy device, a kernel racing
   * the same interface -- so the interface is bound to nothing RIGHT NOW, in a
   * process that is alive and well. Nothing comes back for it either:
   * uvc_release_if() ignores an interface absent from devh->claimed, so without
   * this the driver stays off for the rest of the process's life. Undo our own
   * detach. */
  reattach = libusb_attach_kernel_driver(devh->usb_devh, idx);

  /* Disarmed only on the outcomes that mean the kernel has the interface back,
   * exactly as uvc_release_if() does; a hard failure keeps it armed so the
   * backstop retries once this process's usbfs handle is gone. The caller still
   * gets the CLAIM's error -- what happened to the driver afterwards is this
   * function's business, not the caller's. */
  if (reattach == UVC_SUCCESS || reattach == LIBUSB_ERROR_NOT_FOUND
      || reattach == LIBUSB_ERROR_NOT_SUPPORTED) {
    devh->driver_owed &= ~( 1u << idx );
    uvc_reattach_guard_disarm(devh->reattach_guard, idx);
    UVC_DEBUG("interface %d not claimed (%s); kernel driver handed back",
              idx, uvc_strerror(ret));
  } else {
    UVC_DEBUG("interface %d not claimed (%s) and the kernel driver could not be "
              "handed back (%s): left armed for the reattach backstop",
              idx, uvc_strerror(ret), uvc_strerror(reattach));
  }

  UVC_EXIT(ret);
  return ret;
}

/** @internal
 * Ask the camera for the error code of its last video request. That changes nothing in
 * it, and one without this control refuses. Not a request that every USB device has to
 * answer: a camera whose video part hangs can still answer those. Returns what libusb
 * does. One that is unplugged costs no time.
 */
static int get_error_code(uvc_device_handle_t *devh, unsigned int timeout_ms) {
  unsigned char code;

  return libusb_control_transfer(devh->usb_devh, 0xA1, UVC_GET_CUR,
      UVC_VC_REQUEST_ERROR_CODE_CONTROL << 8, devh->info->ctrl_if.bInterfaceNumber,
      &code, sizeof(code), timeout_ms);
}

/** @brief Ask the camera whether it answers video requests
 * @ingroup device
 *
 * Finds a camera that is plugged in but hangs, before your program sends it requests
 * that wait longer. The question changes nothing in the camera. After
 * UVC_ERROR_TIMEOUT, uvc_close() asks once more and leaves out the requests that would
 * wait five seconds each if there is still no answer.
 *
 * Don't call it while another thread sets up, starts, stops or closes this camera.
 *
 * @param devh UVC device handle
 * @param timeout_ms Longest wait for the answer in milliseconds, or 0 for no limit
 * @return UVC_SUCCESS if the camera answered, whatever it said or if it refused.
 *   UVC_ERROR_TIMEOUT if it didn't answer in time. Any other error of the request, such
 *   as UVC_ERROR_NO_DEVICE for a camera that was unplugged.
 */
uvc_error_t uvc_check_response(uvc_device_handle_t *devh, unsigned int timeout_ms) {
  int ret = get_error_code(devh, timeout_ms);

  devh->unanswered = ret == LIBUSB_ERROR_TIMEOUT;
  if (ret >= 0 || ret == LIBUSB_ERROR_PIPE || ret == LIBUSB_ERROR_OVERFLOW)
    return UVC_SUCCESS;
  return ret;
}

/** @internal
 * Whether the camera is plugged in but answers no video request.
 *
 * Check after an unanswered request or a stream stop: even a successful
 * endpoint clear says nothing about video. A refusal is an answer too.
 */
int uvc_camera_is_silent(uvc_device_handle_t *devh) {
  return (devh->unanswered || devh->stream_stopped)
      && get_error_code(devh, LIBUVC_ANSWER_TIMEOUT_MS) == LIBUSB_ERROR_TIMEOUT;
}

/** @internal
 * Release a UVC interface.
 * @ingroup device
 *
 * @param devh UVC device handle
 * @param idx UVC interface index
 */
uvc_error_t uvc_release_if(uvc_device_handle_t *devh, int idx) {
  int ret = UVC_SUCCESS;
  int silent, left_to_helper;

  UVC_ENTER();
  UVC_DEBUG("releasing interface %d", idx);
  if (!uvc_claim_has_bit(devh, idx)) {
    UVC_EXIT(UVC_ERROR_INVALID_PARAM);
    return UVC_ERROR_INVALID_PARAM;
  }
  if (!( devh->claimed & ( 1u << idx ))) {
    UVC_DEBUG("attempt to release unclaimed interface %d\n", idx );
    UVC_EXIT(ret);
    return ret;
  }

  /* libusb_release_interface *should* reset the alternate setting to the first available,
     but sometimes (e.g. on Darwin) it doesn't. Thus, we do it explicitly here.
     This is needed to de-initialize certain cameras. A camera that answers nothing
     can't do it, and the call takes no limit: Linux would wait 5 s. */
  silent = uvc_camera_is_silent(devh);
  if (!silent)
    libusb_set_interface_alt_setting(devh->usb_devh, idx, 0);

  /* A driver that gets such a camera back asks it several things, and handing it
   * back returns only once each of them has timed out. The helper makes the same call
   * as soon as the handle is closed, so leave it to that. libusb would do it during
   * the release for a camera from uvc_wrap(). Without a helper nobody else would. */
  left_to_helper = silent
      && uvc_reattach_guard_will_rebind(devh->reattach_guard, idx);
  if (left_to_helper)
    libusb_set_auto_detach_kernel_driver(devh->usb_devh, 0);
  ret = libusb_release_interface(devh->usb_devh, idx);

  if (UVC_SUCCESS == ret) {
    devh->claimed &= ~( 1u << idx );

    if (left_to_helper) {
      UVC_DEBUG("camera answers nothing: the reattach backstop hands the kernel "
                "driver of interface %d back", idx);
      devh->driver_owed |= ( 1u << idx );
      UVC_EXIT(ret);
      return ret;
    }

    /* Reattach any kernel drivers that were disabled when we claimed this interface */
    ret = libusb_attach_kernel_driver(devh->usb_devh, idx);

    if (ret == UVC_SUCCESS) {
      UVC_DEBUG("reattached kernel driver to interface %d", idx);
    } else if (ret == LIBUSB_ERROR_NOT_FOUND || ret == LIBUSB_ERROR_NOT_SUPPORTED) {
      ret = UVC_SUCCESS;  /* NOT_FOUND and NOT_SUPPORTED are OK: nothing to do */
    } else {
      UVC_DEBUG("error reattaching kernel driver to interface %d: %s",
                idx, uvc_strerror(ret));
    }

    /* Disarmed only on the outcomes that mean the kernel has the interface
     * back. A hard reattach failure leaves it armed, so the backstop retries it
     * once this process's usbfs handle -- and the claim the reattach lost to --
     * is gone. */
    if (ret == UVC_SUCCESS) {
      devh->driver_owed &= ~( 1u << idx );
      uvc_reattach_guard_disarm(devh->reattach_guard, idx);
    } else {
      devh->driver_owed |= ( 1u << idx );
    }
  }

  UVC_EXIT(ret);
  return ret;
}

/** @internal
 * Find a device's VideoControl interface and process its descriptor
 * @ingroup device
 *
 * @p devh may be NULL, in which case the device-specific quirk lookup is
 * skipped and only info->config is parsed. Nothing below this point uses the
 * handle for anything else: the uvc_device_t threaded through the parsers is
 * passed along but never dereferenced.
 */
uvc_error_t uvc_scan_control(uvc_device_handle_t *devh, uvc_device_info_t *info) {
  const struct libusb_interface_descriptor *if_desc;
  uvc_error_t parse_ret, ret = UVC_SUCCESS;
  int interface_idx;
  const unsigned char *buffer;
  size_t buffer_left, block_size;

  UVC_ENTER();

  if_desc = NULL;

  /* The system has this in memory. The names that uvc_get_device_descriptor() adds come
   * from the camera, and one that answers nothing takes a second for each. */
  struct libusb_device_descriptor dev_desc;
  int haveTISCamera = devh != NULL
      && libusb_get_device_descriptor(devh->dev->usb_dev, &dev_desc) == LIBUSB_SUCCESS
      && dev_desc.idVendor == 0x199e
      && ( dev_desc.idProduct == 0x8101 || dev_desc.idProduct == 0x8102 );

  for (interface_idx = 0; interface_idx < info->config->bNumInterfaces; ++interface_idx) {
    if (info->config->interface[interface_idx].num_altsetting < 1)
      continue;
    if_desc = &info->config->interface[interface_idx].altsetting[0];

    if ( haveTISCamera && if_desc->bInterfaceClass == 255 && if_desc->bInterfaceSubClass == 1) // Video, Control
      break;

    if (if_desc->bInterfaceClass == 14 && if_desc->bInterfaceSubClass == 1) // Video, Control
      break;

    if_desc = NULL;
  }

  if (if_desc == NULL) {
    UVC_EXIT(UVC_ERROR_INVALID_DEVICE);
    return UVC_ERROR_INVALID_DEVICE;
  }

  info->ctrl_if.bInterfaceNumber = if_desc->bInterfaceNumber;
  /* The array can be NULL all the same, see uvc_scan_streaming(). */
  if (if_desc->bNumEndpoints != 0 && if_desc->endpoint != NULL) {
    info->ctrl_if.bEndpointAddress = if_desc->endpoint[0].bEndpointAddress;
  }

  buffer = if_desc->extra;
  buffer_left = if_desc->extra_length;

  while (buffer_left > 0) {
    block_size = buffer[0];

    /* bLength is device-supplied. Zero would never advance the cursor, and a
       value past the end would underflow buffer_left, which is unsigned, and
       send the walk over whatever follows the buffer. */
    if (block_size < 3 || block_size > buffer_left) {
      ret = UVC_ERROR_INVALID_DEVICE;
      break;
    }

    parse_ret = uvc_parse_vc(devh ? devh->dev : NULL, info, buffer, block_size);

    if (parse_ret != UVC_SUCCESS) {
      ret = parse_ret;
      break;
    }

    buffer_left -= block_size;
    buffer += block_size;
  }

  UVC_EXIT(ret);
  return ret;
}

/** @internal
 * @brief Parse a VideoControl header.
 * @ingroup device
 */
uvc_error_t uvc_parse_vc_header(uvc_device_t *dev,
				uvc_device_info_t *info,
				const unsigned char *block, size_t block_size) {
  size_t i;
  uvc_error_t scan_ret, ret = UVC_SUCCESS;

  UVC_ENTER();

  /*
  int uvc_version;
  uvc_version = (block[4] >> 4) * 1000 + (block[4] & 0x0f) * 100
    + (block[3] >> 4) * 10 + (block[3] & 0x0f);
  */

  /* Fixed part is 12 bytes: bLength, bDescriptorType, bDescriptorSubtype,
     bcdUVC, wTotalLength, dwClockFrequency, bInCollection (UVC 1.5 Table
     3-3). baInterfaceNr[] follows. */
  if (block_size < 12) {
    UVC_EXIT(UVC_ERROR_INVALID_DEVICE);
    return UVC_ERROR_INVALID_DEVICE;
  }

  info->ctrl_if.bcdUVC = SW_TO_SHORT(&block[3]);

  switch (info->ctrl_if.bcdUVC) {
  case 0x0100:
    info->ctrl_if.dwClockFrequency = DW_TO_UINT32(block + 7);
    break;
  case 0x010a:
    info->ctrl_if.dwClockFrequency = DW_TO_UINT32(block + 7);
    break;
  case 0x0110:
    info->ctrl_if.dwClockFrequency = DW_TO_UINT32(block + 7);
    break;
  case 0x0150:
    info->ctrl_if.dwClockFrequency = DW_TO_UINT32(block + 7);
    break;
  default:
    UVC_EXIT(UVC_ERROR_NOT_SUPPORTED);
    return UVC_ERROR_NOT_SUPPORTED;
  }

  for (i = 12; i < block_size; ++i) {
    scan_ret = uvc_scan_streaming(dev, info, block[i]);
    if (scan_ret != UVC_SUCCESS) {
      ret = scan_ret;
      break;
    }
  }

  UVC_EXIT(ret);
  return ret;
}

/** @internal
 * @brief Parse a VideoControl input terminal.
 * @ingroup device
 */
uvc_error_t uvc_parse_vc_input_terminal(uvc_device_t *dev,
					uvc_device_info_t *info,
					const unsigned char *block, size_t block_size) {
  uvc_input_terminal_t *term;
  size_t i;

  (void) dev;
  UVC_ENTER();

  if (block_size < 6) {
    UVC_EXIT(UVC_ERROR_INVALID_DEVICE);
    return UVC_ERROR_INVALID_DEVICE;
  }

  /* only supporting camera-type input terminals */
  if (SW_TO_SHORT(&block[4]) != UVC_ITT_CAMERA) {
    UVC_EXIT(UVC_SUCCESS);
    return UVC_SUCCESS;
  }

  if (block_size < 15 || block_size < 15 + (size_t) block[14]) {
    UVC_EXIT(UVC_ERROR_INVALID_DEVICE);
    return UVC_ERROR_INVALID_DEVICE;
  }

  term = calloc(1, sizeof(*term));
  if (term == NULL) {
    UVC_EXIT(UVC_ERROR_NO_MEM);
    return UVC_ERROR_NO_MEM;
  }

  term->bTerminalID = block[3];
  term->wTerminalType = SW_TO_SHORT(&block[4]);
  term->wObjectiveFocalLengthMin = SW_TO_SHORT(&block[8]);
  term->wObjectiveFocalLengthMax = SW_TO_SHORT(&block[10]);
  term->wOcularFocalLength = SW_TO_SHORT(&block[12]);

  for (i = 14 + block[14]; i >= 15; --i)
    term->bmControls = block[i] + (term->bmControls << 8);

  DL_APPEND(info->ctrl_if.input_term_descs, term);

  UVC_EXIT(UVC_SUCCESS);
  return UVC_SUCCESS;
}

/** @internal
 * @brief Parse a VideoControl processing unit.
 * @ingroup device
 */
uvc_error_t uvc_parse_vc_processing_unit(uvc_device_t *dev,
					 uvc_device_info_t *info,
					 const unsigned char *block, size_t block_size) {
  uvc_processing_unit_t *unit;
  size_t i;

  (void) dev;
  UVC_ENTER();

  if (block_size < 8 || block_size < 8 + (size_t) block[7]) {
    UVC_EXIT(UVC_ERROR_INVALID_DEVICE);
    return UVC_ERROR_INVALID_DEVICE;
  }

  unit = calloc(1, sizeof(*unit));
  if (unit == NULL) {
    UVC_EXIT(UVC_ERROR_NO_MEM);
    return UVC_ERROR_NO_MEM;
  }
  unit->bUnitID = block[3];
  unit->bSourceID = block[4];

  for (i = 7 + block[7]; i >= 8; --i)
    unit->bmControls = block[i] + (unit->bmControls << 8);

  DL_APPEND(info->ctrl_if.processing_unit_descs, unit);

  UVC_EXIT(UVC_SUCCESS);
  return UVC_SUCCESS;
}

/** @internal
 * @brief Parse a VideoControl selector unit.
 * @ingroup device
 */
uvc_error_t uvc_parse_vc_selector_unit(uvc_device_t *dev,
					 uvc_device_info_t *info,
					 const unsigned char *block, size_t block_size) {
  uvc_selector_unit_t *unit;

  (void) dev;
  UVC_ENTER();

  /* bUnitID is at offset 3. */
  if (block_size < 4) {
    UVC_EXIT(UVC_ERROR_INVALID_DEVICE);
    return UVC_ERROR_INVALID_DEVICE;
  }

  unit = calloc(1, sizeof(*unit));
  if (unit == NULL) {
    UVC_EXIT(UVC_ERROR_NO_MEM);
    return UVC_ERROR_NO_MEM;
  }
  unit->bUnitID = block[3];

  DL_APPEND(info->ctrl_if.selector_unit_descs, unit);

  UVC_EXIT(UVC_SUCCESS);
  return UVC_SUCCESS;
}

/** @internal
 * @brief Parse a VideoControl extension unit.
 * @ingroup device
 */
uvc_error_t uvc_parse_vc_extension_unit(uvc_device_t *dev,
					uvc_device_info_t *info,
					const unsigned char *block, size_t block_size) {
  uvc_extension_unit_t *unit;
  const uint8_t *start_of_controls;
  int size_of_controls, num_in_pins;
  int i;

  (void) dev;
  UVC_ENTER();

  /* bControlSize, at 22 + bNrInPins, gives the length of the controls after it. */
  if (block_size < 23 || block_size < 23 + (size_t) block[21]
      || block_size < 23 + (size_t) block[21] + block[22 + block[21]]) {
    UVC_EXIT(UVC_ERROR_INVALID_DEVICE);
    return UVC_ERROR_INVALID_DEVICE;
  }

  unit = calloc(1, sizeof(*unit));
  if (unit == NULL) {
    UVC_EXIT(UVC_ERROR_NO_MEM);
    return UVC_ERROR_NO_MEM;
  }
  unit->bUnitID = block[3];
  memcpy(unit->guidExtensionCode, &block[4], 16);

  num_in_pins = block[21];
  size_of_controls = block[22 + num_in_pins];
  start_of_controls = &block[23 + num_in_pins];

  for (i = size_of_controls - 1; i >= 0; --i)
    unit->bmControls = start_of_controls[i] + (unit->bmControls << 8);

  DL_APPEND(info->ctrl_if.extension_unit_descs, unit);

  UVC_EXIT(UVC_SUCCESS);
  return UVC_SUCCESS;
}

/** @internal
 * Process a single VideoControl descriptor block
 * @ingroup device
 */
uvc_error_t uvc_parse_vc(
    uvc_device_t *dev,
    uvc_device_info_t *info,
    const unsigned char *block, size_t block_size) {
  int descriptor_subtype;
  uvc_error_t ret = UVC_SUCCESS;

  UVC_ENTER();

  /* The scan loops refuse a block without bLength, bDescriptorType and
     bDescriptorSubtype, but this is also called directly, by tests and fuzzers. */
  if (block_size < 3) {
    UVC_EXIT(UVC_ERROR_INVALID_DEVICE);
    return UVC_ERROR_INVALID_DEVICE;
  }

  if (block[1] != 36) { // not a CS_INTERFACE descriptor??
    UVC_EXIT(UVC_SUCCESS);
    return UVC_SUCCESS; // UVC_ERROR_INVALID_DEVICE;
  }

  descriptor_subtype = block[2];

  switch (descriptor_subtype) {
  case UVC_VC_HEADER:
    ret = uvc_parse_vc_header(dev, info, block, block_size);
    break;
  case UVC_VC_INPUT_TERMINAL:
    ret = uvc_parse_vc_input_terminal(dev, info, block, block_size);
    break;
  case UVC_VC_OUTPUT_TERMINAL:
    break;
  case UVC_VC_SELECTOR_UNIT:
    ret = uvc_parse_vc_selector_unit(dev, info, block, block_size);
    break;
  case UVC_VC_PROCESSING_UNIT:
    ret = uvc_parse_vc_processing_unit(dev, info, block, block_size);
    break;
  case UVC_VC_EXTENSION_UNIT:
    ret = uvc_parse_vc_extension_unit(dev, info, block, block_size);
    break;
  case UVC_VC_ENCODING_UNIT:
    /* UVC 1.5 encoding unit. Skip it rather than reject the whole device,
       so the formats that don't use it still work.
       TODO: parse it and expose its controls, see
       https://github.com/libuvc/libuvc/issues/359 */
    break;
  default:
    ret = UVC_ERROR_INVALID_DEVICE;
  }

  UVC_EXIT(ret);
  return ret;
}

/** @internal
 * Process a VideoStreaming interface
 * @ingroup device
 */
uvc_error_t uvc_scan_streaming(uvc_device_t *dev,
			       uvc_device_info_t *info,
			       int interface_number) {
  const struct libusb_interface_descriptor *if_desc;
  const unsigned char *buffer;
  size_t buffer_left, block_size;
  uvc_error_t ret, parse_ret;
  uvc_streaming_interface_t *stream_if;
  int i, ep;

  UVC_ENTER();

  ret = UVC_SUCCESS;

  /* CeraLive (CVE-2026-1991, libuvc issue #300): interface_number arrives straight
   * from an attacker-controlled VideoControl HEADER byte (baInterfaceNr, see
   * uvc_parse_vc_header) with no validation. Numbers can have gaps, so it is not
   * a position in interface[], and an interface can carry no altsetting. Refuse a
   * number that no interface with an altsetting has. */
  if_desc = NULL;
  for (i = 0; i < info->config->bNumInterfaces; ++i) {
    const struct libusb_interface *interface = &info->config->interface[i];
    if (interface->num_altsetting > 0
        && interface->altsetting[0].bInterfaceNumber == interface_number) {
      if_desc = &interface->altsetting[0];
      break;
    }
  }
  if (if_desc == NULL) {
    UVC_EXIT(UVC_ERROR_INVALID_DEVICE);
    return UVC_ERROR_INVALID_DEVICE;
  }

  buffer = if_desc->extra;
  buffer_left = if_desc->extra_length;

  /* Some cameras put the class-specific VideoStreaming descriptors after the
     endpoint descriptor instead of before it, so libusb attaches them to
     that endpoint's extra bytes and the interface's are empty. Take them
     from the first endpoint that has any.

     libusb before 1.0.30 can return a NULL endpoint array with a non-zero
     bNumEndpoints, if the descriptors are cut short before the endpoint. */
  if (if_desc->endpoint != NULL) {
    for (ep = 0; buffer_left == 0 && ep < if_desc->bNumEndpoints; ++ep) {
      buffer = if_desc->endpoint[ep].extra;
      buffer_left = if_desc->endpoint[ep].extra_length;
    }
  }

  stream_if = calloc(1, sizeof(*stream_if));
  if (stream_if == NULL) {
    UVC_EXIT(UVC_ERROR_NO_MEM);
    return UVC_ERROR_NO_MEM;
  }
  stream_if->parent = info;
  stream_if->bInterfaceNumber = if_desc->bInterfaceNumber;
  DL_APPEND(info->stream_ifs, stream_if);

  while (buffer_left > 0) {
    block_size = buffer[0];

    /* See uvc_scan_control(): a zero bLength never advances, and one larger
       than what remains underflows buffer_left. */
    if (block_size < 3 || block_size > buffer_left) {
      ret = UVC_ERROR_INVALID_DEVICE;
      break;
    }

    parse_ret = uvc_parse_vs(dev, info, stream_if, buffer, block_size);

    if (parse_ret != UVC_SUCCESS) {
      ret = parse_ret;
      break;
    }

    buffer_left -= block_size;
    buffer += block_size;
  }

  UVC_EXIT(ret);
  return ret;
}

/** @internal
 * @brief Parse a VideoStreaming header block.
 * @ingroup device
 */
uvc_error_t uvc_parse_vs_input_header(uvc_streaming_interface_t *stream_if,
				      const unsigned char *block,
				      size_t block_size) {
  UVC_ENTER();

  if (block_size < 10) {
    UVC_EXIT(UVC_ERROR_INVALID_DEVICE);
    return UVC_ERROR_INVALID_DEVICE;
  }

  stream_if->bEndpointAddress = block[6] & 0x8f;
  stream_if->bTerminalLink = block[8];
  stream_if->bStillCaptureMethod = block[9];

  UVC_EXIT(UVC_SUCCESS);
  return UVC_SUCCESS;
}

/** @internal
 * @brief Parse a VideoStreaming uncompressed format block.
 * @ingroup device
 */
uvc_error_t uvc_parse_vs_format_uncompressed(uvc_streaming_interface_t *stream_if,
					     const unsigned char *block,
					     size_t block_size) {
  UVC_ENTER();

  if (block_size < 27) {
    UVC_EXIT(UVC_ERROR_INVALID_DEVICE);
    return UVC_ERROR_INVALID_DEVICE;
  }

  uvc_format_desc_t *format = calloc(1, sizeof(*format));
  if (format == NULL) {
    UVC_EXIT(UVC_ERROR_NO_MEM);
    return UVC_ERROR_NO_MEM;
  }

  format->parent = stream_if;
  format->bDescriptorSubtype = block[2];
  format->bFormatIndex = block[3];
  format->bNumFrameDescriptors = block[4];
  memcpy(format->guidFormat, &block[5], 16);
  format->bBitsPerPixel = block[21];
  format->bDefaultFrameIndex = block[22];
  format->bAspectRatioX = block[23];
  format->bAspectRatioY = block[24];
  format->bmInterlaceFlags = block[25];
  format->bCopyProtect = block[26];

  DL_APPEND(stream_if->format_descs, format);

  UVC_EXIT(UVC_SUCCESS);
  return UVC_SUCCESS;
}

/** @internal
 * @brief Parse a VideoStreaming frame format block.
 * @ingroup device
 */
uvc_error_t uvc_parse_vs_frame_format(uvc_streaming_interface_t *stream_if,
					     const unsigned char *block,
					     size_t block_size) {
  UVC_ENTER();

  /* Despite the name this is a format descriptor: it reads through
     bVariableSize at offset 27. */
  if (block_size < 28) {
    UVC_EXIT(UVC_ERROR_INVALID_DEVICE);
    return UVC_ERROR_INVALID_DEVICE;
  }

  uvc_format_desc_t *format = calloc(1, sizeof(*format));
  if (format == NULL) {
    UVC_EXIT(UVC_ERROR_NO_MEM);
    return UVC_ERROR_NO_MEM;
  }

  format->parent = stream_if;
  format->bDescriptorSubtype = block[2];
  format->bFormatIndex = block[3];
  format->bNumFrameDescriptors = block[4];
  memcpy(format->guidFormat, &block[5], 16);
  format->bBitsPerPixel = block[21];
  format->bDefaultFrameIndex = block[22];
  format->bAspectRatioX = block[23];
  format->bAspectRatioY = block[24];
  format->bmInterlaceFlags = block[25];
  format->bCopyProtect = block[26];
  format->bVariableSize = block[27];

  DL_APPEND(stream_if->format_descs, format);

  UVC_EXIT(UVC_SUCCESS);
  return UVC_SUCCESS;
}

/** @internal
 * @brief Parse a VideoStreaming MJPEG format block.
 * @ingroup device
 */
uvc_error_t uvc_parse_vs_format_mjpeg(uvc_streaming_interface_t *stream_if,
					     const unsigned char *block,
					     size_t block_size) {
  UVC_ENTER();

  if (block_size < 11) {
    UVC_EXIT(UVC_ERROR_INVALID_DEVICE);
    return UVC_ERROR_INVALID_DEVICE;
  }

  uvc_format_desc_t *format = calloc(1, sizeof(*format));
  if (format == NULL) {
    UVC_EXIT(UVC_ERROR_NO_MEM);
    return UVC_ERROR_NO_MEM;
  }

  format->parent = stream_if;
  format->bDescriptorSubtype = block[2];
  format->bFormatIndex = block[3];
  format->bNumFrameDescriptors = block[4];
  memcpy(format->fourccFormat, "MJPG", 4);
  format->bmFlags = block[5];
  format->bDefaultFrameIndex = block[6];
  format->bAspectRatioX = block[7];
  format->bAspectRatioY = block[8];
  format->bmInterlaceFlags = block[9];
  format->bCopyProtect = block[10];

  DL_APPEND(stream_if->format_descs, format);

  UVC_EXIT(UVC_SUCCESS);
  return UVC_SUCCESS;
}

/** @internal
 * @brief Repair degenerate VideoStreaming frame descriptor fields in place.
 *
 * Some devices (notably DJI action cameras streaming frame-based H.264/H.265)
 * ship a bogus frame descriptor: a zero dwMaxVideoFrameBufferSize (the host
 * uses it to size capture buffers) and/or a dwDefaultFrameInterval that is 0 or
 * outside the advertised interval range. Only these degenerate values are
 * touched, so a valid descriptor is left byte-identical.
 *
 * Adapted from saki4510t/UVCCamera 328d14d, guarded strictly on the degenerate
 * cases (upstream rewrote dwMaxVideoFrameBufferSize unconditionally). The buffer
 * size mirrors the zero-frame-size fixup in uvc_query_stream_ctrl. MJPEG keeps
 * its bmFlags in the byte of bBitsPerPixel, so it gets w*h*2, like a format that
 * leaves its depth at 0. A frame-based format never declares a buffer size, and a
 * limit below its depth would cut large pictures, so its depth counts too.
 */
static void uvc_repair_frame_desc(uvc_format_desc_t *format,
                                  uvc_frame_desc_t *frame) {
  uint32_t min_interval, max_interval, repaired;

  if (frame->dwMaxVideoFrameBufferSize == 0 && frame->wWidth && frame->wHeight) {
    if (format->bDescriptorSubtype != UVC_VS_FORMAT_MJPEG && format->bBitsPerPixel)
      frame->dwMaxVideoFrameBufferSize =
        (uint32_t) format->bBitsPerPixel * frame->wWidth * frame->wHeight / 8;
    else
      frame->dwMaxVideoFrameBufferSize =
        (uint32_t) frame->wWidth * frame->wHeight * 2;

    UVC_DEBUG("repaired dwMaxVideoFrameBufferSize 0 -> %u for %ux%u frame",
              frame->dwMaxVideoFrameBufferSize, frame->wWidth, frame->wHeight);
  }

  if (frame->bFrameIntervalType == 0) {
    min_interval = frame->dwMinFrameInterval;
    max_interval = frame->dwMaxFrameInterval;
  } else {
    min_interval = frame->intervals[0];
    max_interval = frame->intervals[frame->bFrameIntervalType - 1];
  }

  if (min_interval && max_interval && min_interval <= max_interval &&
      (frame->dwDefaultFrameInterval == 0 ||
       frame->dwDefaultFrameInterval < min_interval ||
       frame->dwDefaultFrameInterval > max_interval)) {
    repaired = MIN(max_interval, MAX(min_interval, frame->dwDefaultFrameInterval));
    UVC_DEBUG("repaired dwDefaultFrameInterval %u -> %u (range [%u, %u])",
              frame->dwDefaultFrameInterval, repaired, min_interval, max_interval);
    frame->dwDefaultFrameInterval = repaired;
  }
}

/** @internal
 * @brief Parse a VideoStreaming frame-based frame block.
 * @ingroup device
 */
uvc_error_t uvc_parse_vs_frame_frame(uvc_streaming_interface_t *stream_if,
					    const unsigned char *block,
					    size_t block_size) {
  uvc_format_desc_t *format;
  uvc_frame_desc_t *frame;

  const unsigned char *p;
  int i;

  UVC_ENTER();

  if (block_size < 26 || !stream_if->format_descs) {
    UVC_EXIT(UVC_ERROR_INVALID_DEVICE);
    return UVC_ERROR_INVALID_DEVICE;
  }

  if ((block[21] == 0 && block_size < 38) ||
      (block[21] != 0 && block_size < 26 + 4 * (size_t) block[21])) {
    UVC_EXIT(UVC_ERROR_INVALID_DEVICE);
    return UVC_ERROR_INVALID_DEVICE;
  }

  format = stream_if->format_descs->prev;
  frame = calloc(1, sizeof(*frame));
  if (frame == NULL) {
    UVC_EXIT(UVC_ERROR_NO_MEM);
    return UVC_ERROR_NO_MEM;
  }

  frame->parent = format;

  frame->bDescriptorSubtype = block[2];
  frame->bFrameIndex = block[3];
  frame->bmCapabilities = block[4];
  frame->wWidth = block[5] + (block[6] << 8);
  frame->wHeight = block[7] + (block[8] << 8);
  frame->dwMinBitRate = DW_TO_UINT32(&block[9]);
  frame->dwMaxBitRate = DW_TO_UINT32(&block[13]);
  frame->dwDefaultFrameInterval = DW_TO_UINT32(&block[17]);
  frame->bFrameIntervalType = block[21];
  frame->dwBytesPerLine = DW_TO_UINT32(&block[22]);

  if (block[21] == 0) {
    frame->dwMinFrameInterval = DW_TO_UINT32(&block[26]);
    frame->dwMaxFrameInterval = DW_TO_UINT32(&block[30]);
    frame->dwFrameIntervalStep = DW_TO_UINT32(&block[34]);
  } else {
    uint32_t interval;
    frame->intervals = calloc(block[21] + 1, sizeof(frame->intervals[0]));
    if (frame->intervals == NULL) {
      free(frame);
      UVC_EXIT(UVC_ERROR_NO_MEM);
      return UVC_ERROR_NO_MEM;
    }
    p = &block[26];

    for (i = 0; i < block[21]; ++i) {
      interval = DW_TO_UINT32(p);
      frame->intervals[i] = interval ? interval : 1;
      p += 4;
    }
    frame->intervals[block[21]] = 0;
  }

  uvc_repair_frame_desc(format, frame);

  DL_APPEND(format->frame_descs, frame);

  UVC_EXIT(UVC_SUCCESS);
  return UVC_SUCCESS;
}

/** @internal
 * @brief Parse a VideoStreaming uncompressed frame block.
 * @ingroup device
 */
uvc_error_t uvc_parse_vs_frame_uncompressed(uvc_streaming_interface_t *stream_if,
					    const unsigned char *block,
					    size_t block_size) {
  uvc_format_desc_t *format;
  uvc_frame_desc_t *frame;

  const unsigned char *p;
  int i;

  UVC_ENTER();

  if (block_size < 26 || !stream_if->format_descs) {
    UVC_EXIT(UVC_ERROR_INVALID_DEVICE);
    return UVC_ERROR_INVALID_DEVICE;
  }

  if ((block[25] == 0 && block_size < 38) ||
      (block[25] != 0 && block_size < 26 + 4 * (size_t) block[25])) {
    UVC_EXIT(UVC_ERROR_INVALID_DEVICE);
    return UVC_ERROR_INVALID_DEVICE;
  }

  format = stream_if->format_descs->prev;
  frame = calloc(1, sizeof(*frame));
  if (frame == NULL) {
    UVC_EXIT(UVC_ERROR_NO_MEM);
    return UVC_ERROR_NO_MEM;
  }

  frame->parent = format;

  frame->bDescriptorSubtype = block[2];
  frame->bFrameIndex = block[3];
  frame->bmCapabilities = block[4];
  frame->wWidth = block[5] + (block[6] << 8);
  frame->wHeight = block[7] + (block[8] << 8);
  frame->dwMinBitRate = DW_TO_UINT32(&block[9]);
  frame->dwMaxBitRate = DW_TO_UINT32(&block[13]);
  frame->dwMaxVideoFrameBufferSize = DW_TO_UINT32(&block[17]);
  frame->dwDefaultFrameInterval = DW_TO_UINT32(&block[21]);
  frame->bFrameIntervalType = block[25];

  if (block[25] == 0) {
    frame->dwMinFrameInterval = DW_TO_UINT32(&block[26]);
    frame->dwMaxFrameInterval = DW_TO_UINT32(&block[30]);
    frame->dwFrameIntervalStep = DW_TO_UINT32(&block[34]);
  } else {
    uint32_t interval;
    frame->intervals = calloc(block[25] + 1, sizeof(frame->intervals[0]));
    if (frame->intervals == NULL) {
      free(frame);
      UVC_EXIT(UVC_ERROR_NO_MEM);
      return UVC_ERROR_NO_MEM;
    }
    p = &block[26];

    for (i = 0; i < block[25]; ++i) {
      interval = DW_TO_UINT32(p);
      frame->intervals[i] = interval ? interval : 1;
      p += 4;
    }
    frame->intervals[block[25]] = 0;
  }

  uvc_repair_frame_desc(format, frame);

  DL_APPEND(format->frame_descs, frame);

  UVC_EXIT(UVC_SUCCESS);
  return UVC_SUCCESS;
}

/** @internal
 * @brief Parse a VideoStreaming still iamge frame
 * @ingroup device
 */
uvc_error_t uvc_parse_vs_still_image_frame(uvc_streaming_interface_t *stream_if,
                        const unsigned char *block,
                        size_t block_size) {

  struct uvc_still_frame_desc* frame;
  uvc_format_desc_t *format;

  const unsigned char *p;
  int i;

  UVC_ENTER();

  /* Video does not need still images, so a broken description of them must not
   * refuse the camera. bNumCompressionPattern, after the sizes, gives the length
   * of the list that ends the descriptor. */
  if (!stream_if->format_descs || block_size < 6
      || block_size < 6 + 4 * (size_t) block[4]
      || block_size < 6 + 4 * (size_t) block[4] + block[5 + 4 * block[4]]) {
    UVC_DEBUG("ignoring malformed still image descriptor");
    UVC_EXIT(UVC_SUCCESS);
    return UVC_SUCCESS;
  }

  format = stream_if->format_descs->prev;
  frame = calloc(1, sizeof(*frame));
  if (frame == NULL) {
    UVC_EXIT(UVC_ERROR_NO_MEM);
    return UVC_ERROR_NO_MEM;
  }

  frame->parent = format;

  frame->bDescriptorSubtype = block[2];
  frame->bEndPointAddress   = block[3];
  uint8_t numImageSizePatterns = block[4];

  frame->imageSizePatterns = NULL;

  p = &block[5];

  for (i = 1; i <= numImageSizePatterns; ++i) {
    uvc_still_frame_res_t* res = calloc(1, sizeof(uvc_still_frame_res_t));
    if (res == NULL) {
      uvc_free_still_frame_desc(frame);
      UVC_EXIT(UVC_ERROR_NO_MEM);
      return UVC_ERROR_NO_MEM;
    }
    res->bResolutionIndex = i;
    res->wWidth = SW_TO_SHORT(p);
    p += 2;
    res->wHeight = SW_TO_SHORT(p);
    p += 2;

    DL_APPEND(frame->imageSizePatterns, res);
  }

  p = &block[5+4*numImageSizePatterns];
  frame->bNumCompressionPattern = *p;

  if(frame->bNumCompressionPattern)
  {
      frame->bCompression = calloc(frame->bNumCompressionPattern, sizeof(frame->bCompression[0]));
      if (frame->bCompression == NULL) {
        uvc_free_still_frame_desc(frame);
        UVC_EXIT(UVC_ERROR_NO_MEM);
        return UVC_ERROR_NO_MEM;
      }
      for(i = 0; i < frame->bNumCompressionPattern; ++i)
      {
          ++p;
          frame->bCompression[i] = *p;
      }
  }
  else
  {
      frame->bCompression = NULL;
  }

  DL_APPEND(format->still_frame_desc, frame);

  UVC_EXIT(UVC_SUCCESS);
  return UVC_SUCCESS;
}

/** @internal
 * Process a single VideoStreaming descriptor block
 * @ingroup device
 */
uvc_error_t uvc_parse_vs(
    uvc_device_t *dev,
    uvc_device_info_t *info,
    uvc_streaming_interface_t *stream_if,
    const unsigned char *block, size_t block_size) {
  uvc_error_t ret;
  int descriptor_subtype;

  (void) dev;
  (void) info;
  UVC_ENTER();

  ret = UVC_SUCCESS;

  /* As in uvc_parse_vc(). */
  if (block_size < 3) {
    UVC_EXIT(UVC_ERROR_INVALID_DEVICE);
    return UVC_ERROR_INVALID_DEVICE;
  }

  if (block[1] != 36) { // not a CS_INTERFACE descriptor, as in uvc_parse_vc()
    UVC_EXIT(ret);
    return ret;
  }

  descriptor_subtype = block[2];

  switch (descriptor_subtype) {
  case UVC_VS_INPUT_HEADER:
    ret = uvc_parse_vs_input_header(stream_if, block, block_size);
    break;
  case UVC_VS_OUTPUT_HEADER:
    UVC_DEBUG("unsupported descriptor subtype VS_OUTPUT_HEADER");
    break;
  case UVC_VS_STILL_IMAGE_FRAME:
    ret = uvc_parse_vs_still_image_frame(stream_if, block, block_size);
    break;
  case UVC_VS_FORMAT_UNCOMPRESSED:
    ret = uvc_parse_vs_format_uncompressed(stream_if, block, block_size);
    break;
  case UVC_VS_FORMAT_MJPEG:
    ret = uvc_parse_vs_format_mjpeg(stream_if, block, block_size);
    break;
  case UVC_VS_FRAME_UNCOMPRESSED:
  case UVC_VS_FRAME_MJPEG:
    ret = uvc_parse_vs_frame_uncompressed(stream_if, block, block_size);
    break;
  case UVC_VS_FORMAT_MPEG2TS:
    UVC_DEBUG("unsupported descriptor subtype VS_FORMAT_MPEG2TS");
    break;
  case UVC_VS_FORMAT_DV:
    UVC_DEBUG("unsupported descriptor subtype VS_FORMAT_DV");
    break;
  case UVC_VS_COLORFORMAT:
    UVC_DEBUG("unsupported descriptor subtype VS_COLORFORMAT");
    break;
  case UVC_VS_FORMAT_FRAME_BASED:
    ret = uvc_parse_vs_frame_format ( stream_if, block, block_size );
    break;
  case UVC_VS_FRAME_FRAME_BASED:
    ret = uvc_parse_vs_frame_frame ( stream_if, block, block_size );
    break;
  case UVC_VS_FORMAT_STREAM_BASED:
    UVC_DEBUG("unsupported descriptor subtype VS_FORMAT_STREAM_BASED");
    break;
  default:
    /** @todo handle JPEG and maybe still frames or even DV... */
    //UVC_DEBUG("unsupported descriptor subtype: %d",descriptor_subtype);
    break;
  }

  UVC_EXIT(ret);
  return ret;
}

/** @internal
 * @brief Free memory associated with a UVC device
 * @pre Streaming must be stopped, and threads must have died
 */
void uvc_free_devh(uvc_device_handle_t *devh) {
  int submitted;

  UVC_ENTER();

  if (devh->info)
    uvc_free_device_info(devh->info);

  /* libusb forbids freeing a transfer it still owns. status_xfer_submitted is
   * only still set on the quarantine path, which never reaches here -- but it is
   * read under status_mutex anyway, both because that is the flag's contract and
   * because the acquire is what orders the event thread's last write to
   * `status_xfer` before this free. */
  pthread_mutex_lock(&devh->status_mutex);
  submitted = devh->status_xfer_submitted;
  pthread_mutex_unlock(&devh->status_mutex);

  if (devh->status_xfer && !submitted)
    libusb_free_transfer(devh->status_xfer);

  pthread_mutex_destroy(&devh->status_mutex);

  /* The one place the handle is genuinely gone -- reached from uvc_close()'s
   * normal path and from uvc_open_internal()'s failure path, both of them after
   * libusb_close(), and from neither quarantine path. So the helper wakes with
   * this process's usbfs claims already dropped, and anything still armed is an
   * interface the teardown could not hand back. */
  uvc_reattach_guard_destroy(devh->reattach_guard);

  free(devh);

  UVC_EXIT_VOID();
}

/** @internal
 * @brief Stop the VideoControl status interrupt transfer and wait, bounded, for
 * libusb to hand it back.
 *
 * The status endpoint lives on the VideoControl interface, and
 * _uvc_status_callback() re-arms the URB after every completion -- including a
 * timeout -- for the whole life of the handle. uvc_close() used to release that
 * interface (and, via libusb_attach_kernel_driver(), hand it back to uvcvideo)
 * with the URB still in flight, so the next resubmission reached usbfs on an
 * interface the process no longer claimed. The kernel logs
 *
 *   usbfs: process N (...) did not claim interface 0 before use
 *
 * and re-claims the interface for usbfs, evicting the driver that had just been
 * reattached. The subsequent libusb_close() then drops that claim WITHOUT
 * rebinding anything, leaving the interface with no driver at all: the camera's
 * /dev/videoN never returns and only a USB unbind/bind recovers it.
 *
 * Only devices whose VideoControl interface carries the (optional) status
 * interrupt endpoint were affected, which is why it reproduced on one camera and
 * not another on the same board.
 *
 * Returning 1 is a memory-ordering claim as much as a state claim: uvc_close()
 * goes straight on to release interfaces, close the usbfs handle and free both
 * `status_xfer` and `devh`, so the caller needs everything the event thread did
 * inside _uvc_status_callback() to be ordered before that. Reading
 * status_xfer_submitted under status_mutex is what supplies it -- the unlock in
 * the callback and the lock here are a release/acquire pair. The flag was
 * previously polled bare (`volatile`), which orders nothing across threads.
 *
 * @return 1 when the transfer is confirmed no longer submitted, 0 on timeout.
 */
static int uvc_stop_status_xfer(uvc_device_handle_t *devh) {
  uvc_context_t *ctx = devh->dev->ctx;
  struct timeval no_wait = {0, 0};
  struct timespec poll;
  int waited_ms;
  int submitted;

  if (!devh->status_xfer)
    return 1;

  /* Taking the lock is what makes this safe: if the callback is mid-flight it
   * either has not reached its stopping check (and will see the flag set here)
   * or is already inside its submit (and this blocks until that submit is
   * recorded, so the cancel below applies to it). Either way no submission can
   * outlive this call. */
  pthread_mutex_lock(&devh->status_mutex);
  devh->status_xfer_stopping = 1;
  submitted = devh->status_xfer_submitted;
  if (submitted) {
    /* The return value is deliberately not used to shortcut the wait.
     * LIBUSB_ERROR_NOT_FOUND is documented as "not in progress, already
     * complete, OR ALREADY CANCELLED" -- and in that last case the completion
     * callback has not run yet. Treating NOT_FOUND as "done" (as this did) hands
     * uvc_close() a transfer whose cancellation is still pending, which libusb
     * documents as undefined behaviour to free, and lets the callback dereference
     * a devh that is already free()d. So _uvc_status_callback() is the only thing
     * that ever clears status_xfer_submitted, and the wait below is the only way
     * out; a callback that genuinely never arrives hits the bound and quarantines
     * the handle, which is the safe outcome either way. */
    libusb_cancel_transfer(devh->status_xfer);
  }
  pthread_mutex_unlock(&devh->status_mutex);

  /* The wait must NOT span the sleep holding status_mutex: the callback that
   * clears the flag takes the same mutex, so a held lock would block the very
   * completion this is waiting for and turn every cancellation into a timeout. */
  poll.tv_sec = 0;
  poll.tv_nsec = (long) LIBUVC_STATUS_STOP_POLL_MS * 1000000L;
  for (waited_ms = 0;
       submitted && waited_ms < LIBUVC_STATUS_STOP_TIMEOUT_MS;
       waited_ms += LIBUVC_STATUS_STOP_POLL_MS) {
    nanosleep(&poll, NULL);
    /* The program may not be handling its own context's events right now. Don't
     * wait here: other transfers would end the wait early and use up the limit. */
    if (!ctx->own_usb_ctx)
      libusb_handle_events_timeout_completed(ctx->usb_ctx, &no_wait, NULL);
    pthread_mutex_lock(&devh->status_mutex);
    submitted = devh->status_xfer_submitted;
    pthread_mutex_unlock(&devh->status_mutex);
  }

  return submitted ? 0 : 1;
}

/** @internal
 * @brief Release every interface this handle still claims, VideoControl LAST.
 *
 * uvc_close() used to release only the VideoControl interface, so a streaming
 * interface claimed by a negotiation that never reached uvc_stream_close() stayed
 * claimed until libusb_close() dropped the usbfs fd -- and dropping the fd does
 * NOT rebind a kernel driver, so the interface was left driverless.
 * uvc_get_stream_ctrl_format_size() claims the streaming interface before it
 * probes and returns UVC_ERROR_INVALID_MODE without releasing it, and
 * uvc_stream_open_ctrl()'s failure path frees the stream handle without
 * releasing it either, so any failed negotiation orphaned that interface.
 *
 * The order is load-bearing. Reattaching the driver to the VideoControl
 * interface is what makes uvcvideo probe the whole UVC function, and that probe
 * claims the VideoStreaming interfaces itself. Releasing control first makes the
 * probe run while the streaming interfaces are still held by usbfs, so it logs
 * "No streaming interface found for terminal N" and registers no video node.
 */
static void uvc_release_claimed_ifs(uvc_device_handle_t *devh) {
  const int ctrl_idx = devh->info ? (int) devh->info->ctrl_if.bInterfaceNumber : -1;
  const int max_idx = (int) (8 * sizeof(devh->claimed));
  int idx;

  for (idx = 0; idx < max_idx; idx++) {
    if (idx != ctrl_idx && (devh->claimed & (1u << idx)))
      uvc_release_if(devh, idx);
  }

  if (ctrl_idx >= 0)
    uvc_release_if(devh, ctrl_idx);
}

/** @brief Close a device
 *
 * @ingroup device
 *
 * Ends any stream that's in progress.
 *
 * The device handle and frame structures will be invalidated.
 *
 * @note If you passed your own USB context to uvc_init(), this may handle its
 * events, so callbacks of that context can run on the calling thread.
 */
void uvc_close(uvc_device_handle_t *devh) {
  UVC_ENTER();
  uvc_context_t *ctx = devh->dev->ctx;

  /* The status interrupt transfer rides the VideoControl interface's endpoint and
   * re-arms itself from _uvc_status_callback(), so it MUST be stopped before any
   * interface is released below -- see uvc_stop_status_xfer(). */
  if (!uvc_stop_status_xfer(devh))
    devh->has_quarantined_status_xfer = 1;

  /* Ending a stream releases its interface, except here: whether anything may be
   * released is only known once every stream has ended, see the quarantine below. */
  devh->closing = 1;
  if (devh->streams)
    uvc_stop_streaming(devh);

  /* devh-lifetime hotfix (round 2): if uvc_stop_streaming() -> uvc_stream_close()
   * had to quarantine any of this device's streams (a dead/unplugged device
   * whose cancelled transfers never completed within uvc_stream_stop()'s bounded
   * wait, so libusb still owns a pending transfer whose user_data -> strmh, with
   * strmh->devh -> THIS handle), a late _uvc_stream_callback() delivering
   * LIBUSB_TRANSFER_COMPLETED re-enters _uvc_process_payload() and reads
   * strmh->devh->is_isight before it checks strmh->running. Freeing devh here
   * (uvc_free_devh) would make that a use-after-free: the round-1 quarantine
   * keeps strmh alive but not the separate uvc_device_handle it points into.
   * Mirror the same "safety over leak" tradeoff -- intentionally leak devh and
   * everything it owns (the USB handle, the libusb device ref, the parsed device
   * info) rather than free memory a late callback can still touch. Skipping
   * libusb_close() additionally avoids closing a USB handle with a transfer still
   * outstanding and avoids joining a possibly-wedged event-handler thread, which
   * would reintroduce the very unbounded hang uvc_stream_stop()'s bounded wait
   * removed. Unlink devh from ctx->open_devices first: a late callback reaches
   * devh only via transfer->user_data -> strmh -> devh, never by walking
   * open_devices, so the unlink is safe and keeps uvc_exit()/a later uvc_close()
   * from re-visiting (double-freeing, or mis-detecting the "last device") this
   * quarantined handle. The same reasoning covers has_quarantined_status_xfer:
   * a status transfer libusb still owns has user_data -> THIS handle, so freeing
   * or closing here would be the same use-after-free one indirection shorter.
   *
   * This branch also cannot hand the kernel driver back, and that is a property
   * of the quarantine rather than an oversight. With a quarantined STATUS
   * transfer, libusb still owns a URB on the VideoControl status endpoint:
   * releasing that interface and reattaching the driver lets the next
   * resubmission reach usbfs on an interface this process no longer claims,
   * usbfs re-claims it and evicts the driver that was just handed back -- the
   * exact defect uvc_stop_status_xfer() exists to prevent. With a quarantined
   * STREAM, the in-flight URB rides a VideoStreaming interface, so that one
   * cannot be released either; releasing VideoControl on its own is worse than
   * doing nothing, because uvcvideo then probes the function while usbfs still
   * holds the streaming interfaces, finds no streaming interface for the
   * terminal and registers no video node at all.
   *
   * That holds for the streams that ended cleanly as well, so uvc_stream_close()
   * left their interfaces claimed and armed too (devh->closing).
   *
   * So the reattach has to happen after this process's usbfs handle is gone,
   * which is when there is no longer a transfer to race. devh->reattach_guard
   * is deliberately left armed and undestroyed here: the helper it forked wakes
   * on this process's death, whenever and however that comes, and rebinds then.
   * A quarantine is a leak bounded by the process lifetime, not a wedged
   * camera. */
  if (devh->has_quarantined_stream || devh->has_quarantined_status_xfer) {
    UVC_DEBUG("device handle %p has a quarantined %s (bounded stop wait timed out "
              "with a transfer still in flight); quarantining the device handle "
              "(intentional bounded leak) to avoid a use-after-free on a late "
              "transfer completion that dereferences devh", (void *) devh,
              devh->has_quarantined_stream ? "stream" : "status transfer");
    DL_DELETE(ctx->open_devices, devh);
    /* context-lifetime hotfix (round 3): this quarantine path returns WITHOUT
     * killing/joining the event handler thread (doing so could hang on a wedged
     * dead device), so _uvc_handle_events() may still be looping on ctx->usb_ctx.
     * Propagate the quarantine to the context so uvc_exit() will not
     * libusb_exit()/free() it out from under that thread, and so a reconnect's
     * uvc_open_internal() on this same context does not spawn a duplicate
     * handler thread. */
    ctx->has_quarantined_device = 1;
    UVC_EXIT_VOID();
    return;
  }

  uvc_release_claimed_ifs(devh);

  /* If we are managing the libusb context and this is the last open device,
   * then we need to cancel the handler thread. It is running: no device opens
   * without it.
   *
   * context-lifetime hotfix (round 4): but NOT if this context has ever
   * quarantined a device. Once has_quarantined_device is set, an earlier
   * uvc_close() intentionally kept the event handler thread alive (killing/
   * joining a wedged dead device would reintroduce the unbounded hang the
   * bounded stop wait removed) and left the flag set forever (a leaked
   * outstanding transfer may still reference ctx->usb_ctx). A later NORMAL
   * close of another device reopened on this same context (e.g. a reconnect
   * whose negotiation or stream-start failed before any streaming, so this
   * handle never quarantined) would otherwise stop the thread here -- it is the
   * only/last open device -- and kill+join that surviving handler thread. That
   * both risks joining a possibly-wedged thread and, worse, leaves
   * has_quarantined_device == 1 with the thread dead: uvc_open_internal()'s
   * spawn guard (also gated on !has_quarantined_device) then never starts a
   * replacement, silently killing all future event servicing on the context.
   * So once quarantined, uvc_close() must never again touch the shared handler
   * thread's lifetime -- release only THIS device's own USB handle. */
  if (ctx->own_usb_ctx && ctx->open_devices == devh && devh->next == NULL
      && !ctx->has_quarantined_device)
    uvc_stop_handler_thread(ctx);
  libusb_close(devh->usb_devh);

  DL_DELETE(ctx->open_devices, devh);

  uvc_unref_device(devh->dev);

  uvc_free_devh(devh);

  UVC_EXIT_VOID();
}

/** @internal
 * @brief Get number of open devices
 */
size_t uvc_num_devices(uvc_context_t *ctx) {
  size_t count = 0;

  uvc_device_handle_t *devh;

  UVC_ENTER();

  DL_FOREACH(ctx->open_devices, devh) {
    count++;
  }

  UVC_EXIT((int) count);
  return count;
}

void uvc_process_control_status(uvc_device_handle_t *devh, unsigned char *data, int len) {
  enum uvc_status_class status_class;
  uint8_t originator = 0, selector = 0, event = 0;
  enum uvc_status_attribute attribute = UVC_STATUS_ATTRIBUTE_UNKNOWN;
  void *content = NULL;
  size_t content_len = 0;
  int found_entity = 0;
  struct uvc_input_terminal *input_terminal;
  struct uvc_processing_unit *processing_unit;

  UVC_ENTER();

  if (len < 5) {
    UVC_DEBUG("Short read of VideoControl status update (%d bytes)", len);
    UVC_EXIT_VOID();
    return;
  }

  originator = data[1];
  event = data[2];
  selector = data[3];

  if (originator == 0) {
    UVC_DEBUG("Unhandled update from VC interface");
    UVC_EXIT_VOID();
    return;  /* @todo VideoControl virtual entity interface updates */
  }

  if (event != 0) {
    UVC_DEBUG("Unhandled VC event %d", (int) event);
    UVC_EXIT_VOID();
    return;
  }

  /* printf("bSelector: %d\n", selector); */

  DL_FOREACH(devh->info->ctrl_if.input_term_descs, input_terminal) {
    if (input_terminal->bTerminalID == originator) {
      status_class = UVC_STATUS_CLASS_CONTROL_CAMERA;
      found_entity = 1;
      break;
    }
  }

  if (!found_entity) {
    DL_FOREACH(devh->info->ctrl_if.processing_unit_descs, processing_unit) {
      if (processing_unit->bUnitID == originator) {
        status_class = UVC_STATUS_CLASS_CONTROL_PROCESSING;
        found_entity = 1;
        break;
      }
    }
  }

  if (!found_entity) {
    UVC_DEBUG("Got status update for unknown VideoControl entity %d",
  (int) originator);
    UVC_EXIT_VOID();
    return;
  }

  switch (data[4]) {
  case UVC_STATUS_ATTRIBUTE_VALUE_CHANGE:
  case UVC_STATUS_ATTRIBUTE_INFO_CHANGE:
  case UVC_STATUS_ATTRIBUTE_FAILURE_CHANGE:
  case UVC_STATUS_ATTRIBUTE_MIN_CHANGE:
  case UVC_STATUS_ATTRIBUTE_MAX_CHANGE:
    attribute = data[4];
    break;
  default:
    /* Reserved by UVC 1.5 section 2.4.2.2. */
    UVC_DEBUG("Reserved VC status attribute %d", (int) data[4]);
    attribute = UVC_STATUS_ATTRIBUTE_UNKNOWN;
    break;
  }
  content = data + 5;
  content_len = len - 5;

  UVC_DEBUG("Event: class=%d, event=%d, selector=%d, attribute=%d, content_len=%zd",
    status_class, event, selector, attribute, content_len);

  /* Take the pair together, but never run application code under the lock. */
  pthread_mutex_lock(&devh->status_mutex);
  uvc_status_callback_t *cb = devh->status_cb;
  void *user = devh->status_user_ptr;
  pthread_mutex_unlock(&devh->status_mutex);

  if (cb) {
    UVC_DEBUG("Running user-supplied status callback");
    cb(status_class, event, selector, attribute, content, content_len, user);
  }
  
  UVC_EXIT_VOID();
}

void uvc_process_streaming_status(uvc_device_handle_t *devh, unsigned char *data, int len) {
  
  UVC_ENTER();

  if (len < 3) {
    UVC_DEBUG("Invalid streaming status event received.\n");
    UVC_EXIT_VOID();
    return;
  }

  if (data[2] == 0) {
    if (len < 4) {
      UVC_DEBUG("Short read of status update (%d bytes)", len);
      UVC_EXIT_VOID();
      return;
    }
    UVC_DEBUG("Button (intf %u) %s len %d\n", data[1], data[3] ? "pressed" : "released", len);
    
    pthread_mutex_lock(&devh->status_mutex);
    uvc_button_callback_t *cb = devh->button_cb;
    void *user = devh->button_user_ptr;
    pthread_mutex_unlock(&devh->status_mutex);

    if (cb) {
      UVC_DEBUG("Running user-supplied button callback");
      cb(data[1], data[3], user);
    }
  } else {
    /* bValue is only present when the device sends it. */
    UVC_DEBUG("Stream %u error event %02x %02x len %d.\n", data[1], data[2],
              len >= 4 ? data[3] : 0, len);
  }

  UVC_EXIT_VOID();
}

void uvc_process_status_xfer(uvc_device_handle_t *devh, struct libusb_transfer *transfer) {
  
  UVC_ENTER();

  /* printf("Got transfer of aLen = %d\n", transfer->actual_length); */

  if (transfer->actual_length > 0) {
    switch (transfer->buffer[0] & 0x0f) {
    case 1: /* VideoControl interface */
      uvc_process_control_status(devh, transfer->buffer, transfer->actual_length);
      break;
    case 2:  /* VideoStreaming interface */
      uvc_process_streaming_status(devh, transfer->buffer, transfer->actual_length);
      break;
    }
  }

  UVC_EXIT_VOID();
}

/** @internal
 * @brief Process asynchronous status updates from the device.
 */
void LIBUSB_CALL _uvc_status_callback(struct libusb_transfer *transfer) {
  UVC_ENTER();

  uvc_device_handle_t *devh = (uvc_device_handle_t *) transfer->user_data;
  int ret;

  switch (transfer->status) {
  case LIBUSB_TRANSFER_ERROR:
  case LIBUSB_TRANSFER_CANCELLED:
  case LIBUSB_TRANSFER_NO_DEVICE:
    UVC_DEBUG("not processing/resubmitting, status = %d", transfer->status);
    /* This is the completion uvc_stop_status_xfer()'s bounded wait is watching
     * for -- a cancel lands here -- so the clear must go through status_mutex
     * like every other access. The unlock is what publishes this thread's last
     * touch of `transfer` and `devh` to the closing thread, which frees both as
     * soon as it observes the flag. */
    pthread_mutex_lock(&devh->status_mutex);
    devh->status_xfer_submitted = 0;
    pthread_mutex_unlock(&devh->status_mutex);
    UVC_EXIT_VOID();
    return;
  case LIBUSB_TRANSFER_COMPLETED:
    uvc_process_status_xfer(devh, transfer);
    break;
  case LIBUSB_TRANSFER_TIMED_OUT:
  case LIBUSB_TRANSFER_STALL:
  case LIBUSB_TRANSFER_OVERFLOW:
    UVC_DEBUG("retrying transfer, status = %d", transfer->status);
    break;
  }

  /* Teardown started: do NOT re-arm. Resubmitting here races uvc_close()'s
   * uvc_release_if() on the VideoControl interface this endpoint belongs to, and
   * a URB that lands after the release makes usbfs re-claim the interface out
   * from under the kernel driver it was just handed back to.
   *
   * The check and the submit MUST be one critical section with
   * uvc_stop_status_xfer(): testing the flag and then submitting outside the lock
   * lets the stop slip in between, so the resubmission still lands after the
   * release it was supposed to precede. */
  pthread_mutex_lock(&devh->status_mutex);
  if (devh->status_xfer_stopping) {
    devh->status_xfer_submitted = 0;
    pthread_mutex_unlock(&devh->status_mutex);
    UVC_EXIT_VOID();
    return;
  }

  ret = libusb_submit_transfer(transfer);
  UVC_DEBUG("libusb_submit_transfer() = %d", ret);
  if (ret != LIBUSB_SUCCESS)
    devh->status_xfer_submitted = 0;
  pthread_mutex_unlock(&devh->status_mutex);

  UVC_EXIT_VOID();
}

/** @brief Set a callback function to receive status updates
 *
 * Pass NULL to unregister. Changing the registration does not wait for an
 * event already in progress. Keep the old user_ptr valid until it finishes.
 *
 * @ingroup device
 */
void uvc_set_status_callback(uvc_device_handle_t *devh,
                             uvc_status_callback_t cb,
                             void *user_ptr) {
  UVC_ENTER();

  pthread_mutex_lock(&devh->status_mutex);
  devh->status_cb = cb;
  devh->status_user_ptr = user_ptr;
  pthread_mutex_unlock(&devh->status_mutex);

  UVC_EXIT_VOID();
}

/** @brief Set a callback function to receive button events
 *
 * Pass NULL to unregister. Changing the registration does not wait for an
 * event already in progress. Keep the old user_ptr valid until it finishes.
 *
 * @ingroup device
 */
void uvc_set_button_callback(uvc_device_handle_t *devh,
                             uvc_button_callback_t cb,
                             void *user_ptr) {
  UVC_ENTER();

  pthread_mutex_lock(&devh->status_mutex);
  devh->button_cb = cb;
  devh->button_user_ptr = user_ptr;
  pthread_mutex_unlock(&devh->status_mutex);

  UVC_EXIT_VOID();
}

/**
 * @brief Get format descriptions for the open device.
 * @return The first stream's formats, or NULL if there is no stream or format.
 *
 * @note Do not modify the returned structure.
 *
 * @param devh Device handle to an open UVC device
 */
const uvc_format_desc_t *uvc_get_format_descs(uvc_device_handle_t *devh) {
  const uvc_streaming_interface_t *stream_if = devh->info->stream_ifs;
  return stream_if ? stream_if->format_descs : NULL;
}

