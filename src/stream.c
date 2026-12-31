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
 * @defgroup streaming Streaming control functions
 * @brief Tools for creating, managing and consuming video streams
 */

#include "libuvc/libuvc.h"
#include "libuvc/libuvc_internal.h"
#include "errno.h"
#include <limits.h>

#ifdef _MSC_VER

#define DELTA_EPOCH_IN_MICROSECS  116444736000000000Ui64

// gettimeofday - get time of day for Windows;
// A gettimeofday implementation for Microsoft Windows;
// Public domain code, author "ponnada";
int gettimeofday(struct timeval *tv, struct timezone *tz)
{
    FILETIME ft;
    unsigned __int64 tmpres = 0;
    static int tzflag = 0;
    if (NULL != tv)
    {
        GetSystemTimeAsFileTime(&ft);
        tmpres |= ft.dwHighDateTime;
        tmpres <<= 32;
        tmpres |= ft.dwLowDateTime;
        tmpres /= 10;
        tmpres -= DELTA_EPOCH_IN_MICROSECS;
        tv->tv_sec = (long)(tmpres / 1000000UL);
        tv->tv_usec = (long)(tmpres % 1000000UL);
    }
    return 0;
}
#endif // _MSC_VER
uvc_frame_desc_t *uvc_find_frame_desc_stream(uvc_stream_handle_t *strmh,
    uint16_t format_id, uint16_t frame_id);
uvc_frame_desc_t *uvc_find_frame_desc(uvc_device_handle_t *devh,
    uint16_t format_id, uint16_t frame_id);
void *_uvc_user_caller(void *arg);
uvc_error_t _uvc_populate_frame(uvc_stream_handle_t *strmh);

static uvc_streaming_interface_t *_uvc_get_stream_if(uvc_device_handle_t *devh, int interface_idx);
static uvc_stream_handle_t *_uvc_get_stream_by_interface(uvc_device_handle_t *devh, int interface_idx);
static uvc_frame_desc_t *_uvc_find_frame_desc_stream_if(uvc_streaming_interface_t *stream_if,
    uint16_t format_id, uint16_t frame_id);
enum probe_policy { PROBE_AUTOMATIC, PROBE_EXPLICIT, PROBE_EXACT_INTERVAL };
static uvc_error_t _uvc_probe_exchange(uvc_device_handle_t *devh, uvc_stream_ctrl_t *ctrl,
    enum probe_policy policy);

struct format_table_entry {
  enum uvc_frame_format format;
  uint8_t abstract_fmt;
  uint8_t guid[16];
  int children_count;
  enum uvc_frame_format *children;
  /* Alternative GUID some devices report for the same format, or NULL */
  const uint8_t *alt_guid;
};

struct format_table_entry *_get_format_entry(enum uvc_frame_format format) {
  #define ABS_FMT(_fmt, _num, ...) \
    case _fmt: { \
    static enum uvc_frame_format _fmt##_children[] = __VA_ARGS__; \
    static struct format_table_entry _fmt##_entry = { \
      _fmt, 1, {0,0,0,0,0,0,0,0,0,0,0,0,0,0,0,0}, _num, _fmt##_children, NULL }; \
    return &_fmt##_entry; }

  #define FMT(_fmt, ...) \
    case _fmt: { \
    static struct format_table_entry _fmt##_entry = { \
      _fmt, 0, __VA_ARGS__, 0, NULL, NULL }; \
    return &_fmt##_entry; }

  /* Format also known under an alternative GUID. Both GUIDs are wrapped in
   * parentheses so their commas do not split the macro arguments. */
  #define UNPAREN(...) __VA_ARGS__
  #define FMT_ALT(_fmt, _guid, _alt) \
    case _fmt: { \
    static const uint8_t _fmt##_alt_guid[16] = UNPAREN _alt; \
    static struct format_table_entry _fmt##_entry = { \
      _fmt, 0, UNPAREN _guid, 0, NULL, _fmt##_alt_guid }; \
    return &_fmt##_entry; }

  switch(format) {
    /* Define new formats here */
    ABS_FMT(UVC_FRAME_FORMAT_ANY, 2,
      {UVC_FRAME_FORMAT_UNCOMPRESSED, UVC_FRAME_FORMAT_COMPRESSED})

    ABS_FMT(UVC_FRAME_FORMAT_UNCOMPRESSED, 10,
      {UVC_FRAME_FORMAT_YUYV, UVC_FRAME_FORMAT_UYVY, UVC_FRAME_FORMAT_GRAY8,
       UVC_FRAME_FORMAT_GRAY16, UVC_FRAME_FORMAT_NV12, UVC_FRAME_FORMAT_P010,
       UVC_FRAME_FORMAT_BGR, UVC_FRAME_FORMAT_RGB,
       UVC_FRAME_FORMAT_I420, UVC_FRAME_FORMAT_NV21})
    FMT(UVC_FRAME_FORMAT_YUYV,
      {'Y',  'U',  'Y',  '2', 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71})
    FMT(UVC_FRAME_FORMAT_UYVY,
      {'U',  'Y',  'V',  'Y', 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71})
    /* Y800 is the canonical FourCC, but many devices report "Y8  " instead */
    FMT_ALT(UVC_FRAME_FORMAT_GRAY8,
      ({'Y',  '8',  '0',  '0', 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}),
      ({'Y',  '8',  ' ',  ' ', 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71}))
    FMT(UVC_FRAME_FORMAT_GRAY16,
      {'Y',  '1',  '6',  ' ', 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71})
    FMT(UVC_FRAME_FORMAT_NV12,
      {'N',  'V',  '1',  '2', 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71})
    FMT(UVC_FRAME_FORMAT_P010,
      {'P',  '0',  '1',  '0', 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71})
    FMT(UVC_FRAME_FORMAT_I420,
      {'I',  '4',  '2',  '0', 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71})
    FMT(UVC_FRAME_FORMAT_NV21,
      {'N',  'V',  '2',  '1', 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71})
    FMT(UVC_FRAME_FORMAT_BGR,
      {0x7d, 0xeb, 0x36, 0xe4, 0x4f, 0x52, 0xce, 0x11, 0x9f, 0x53, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70})
    FMT(UVC_FRAME_FORMAT_RGB,
        {0x7e, 0xeb, 0x36, 0xe4, 0x4f, 0x52, 0xce, 0x11, 0x9f, 0x53, 0x00, 0x20, 0xaf, 0x0b, 0xa7, 0x70})
    FMT(UVC_FRAME_FORMAT_BY8,
      {'B',  'Y',  '8',  ' ', 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71})
    FMT(UVC_FRAME_FORMAT_BA81,
      {'B',  'A',  '8',  '1', 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71})
    FMT(UVC_FRAME_FORMAT_SGRBG8,
      {'G',  'R',  'B',  'G', 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71})
    FMT(UVC_FRAME_FORMAT_SGBRG8,
      {'G',  'B',  'R',  'G', 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71})
    FMT(UVC_FRAME_FORMAT_SRGGB8,
      {'R',  'G',  'G',  'B', 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71})
    FMT(UVC_FRAME_FORMAT_SBGGR8,
      {'B',  'G',  'G',  'R', 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71})
    ABS_FMT(UVC_FRAME_FORMAT_COMPRESSED, 3,
      {UVC_FRAME_FORMAT_MJPEG, UVC_FRAME_FORMAT_H264, UVC_FRAME_FORMAT_H265})
    FMT(UVC_FRAME_FORMAT_MJPEG,
      {'M',  'J',  'P',  'G'})
    FMT(UVC_FRAME_FORMAT_H264,
      {'H',  '2',  '6',  '4', 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71})
    FMT(UVC_FRAME_FORMAT_H265,
      {'H',  '2',  '6',  '5', 0x00, 0x00, 0x10, 0x00, 0x80, 0x00, 0x00, 0xaa, 0x00, 0x38, 0x9b, 0x71})

    default:
      return NULL;
  }

  #undef ABS_FMT
  #undef FMT
  #undef FMT_ALT
  #undef UNPAREN
}

static int _uvc_format_entry_has_guid(const struct format_table_entry *format,
                                      const uint8_t guid[16]) {
  if (format->abstract_fmt)
    return 0;
  if (!memcmp(guid, format->guid, 16))
    return 1;
  return format->alt_guid && !memcmp(guid, format->alt_guid, 16);
}

static uint8_t _uvc_frame_format_matches_guid(enum uvc_frame_format fmt, uint8_t guid[16]) {
  struct format_table_entry *format;
  int child_idx;

  format = _get_format_entry(fmt);
  if (!format)
    return 0;

  if (_uvc_format_entry_has_guid(format, guid))
    return 1;

  for (child_idx = 0; child_idx < format->children_count; child_idx++) {
    if (_uvc_frame_format_matches_guid(format->children[child_idx], guid))
      return 1;
  }

  return 0;
}

/** Look up the frame format matching a UVC format GUID.
 * @ingroup streaming
 *
 * @param guid 16-byte format GUID, as found in a format descriptor
 * @return The matching frame format, or UVC_FRAME_FORMAT_UNKNOWN if the GUID
 * is not one libuvc knows about
 */
enum uvc_frame_format uvc_frame_format_for_guid(uint8_t guid[16]) {
  struct format_table_entry *format;
  enum uvc_frame_format fmt;

  for (fmt = 0; fmt < UVC_FRAME_FORMAT_COUNT; ++fmt) {
    format = _get_format_entry(fmt);
    if (format && _uvc_format_entry_has_guid(format, guid))
      return format->format;
  }

  return UVC_FRAME_FORMAT_UNKNOWN;
}

/** @internal
 * Send one request that sets up a stream or a still picture. A camera that doesn't
 * answer in time is asked by its release whether it answers at all.
 *
 * @return Number of bytes moved, or a libusb error
 */
static int _uvc_setup_transfer(uvc_device_handle_t *devh, enum uvc_req_code req,
    int selector, uint8_t interface_number, uint8_t *data, size_t len) {
  int ret = libusb_control_transfer(devh->usb_devh, req == UVC_SET_CUR ? 0x21 : 0xA1,
      req, selector << 8, interface_number, data, len, LIBUVC_SETUP_TIMEOUT_MS);

  devh->unanswered = ret == LIBUSB_ERROR_TIMEOUT;
  devh->stream_stopped = 0;
  return ret;
}

/** @internal
 * Run a streaming control query
 * @param[in] devh UVC device
 * @param[in,out] ctrl Control block
 * @param[in] probe Whether this is a probe query or a commit query
 * @param[in] req Query type
 */
uvc_error_t uvc_query_stream_ctrl(
    uvc_device_handle_t *devh,
    uvc_stream_ctrl_t *ctrl,
    uint8_t probe,
    enum uvc_req_code req) {
  uint8_t buf[48] = {0};
  size_t len;
  int transferred;

  if (devh->info->ctrl_if.bcdUVC >= 0x0150)
    len = 48;
  else if (devh->info->ctrl_if.bcdUVC >= 0x0110)
    len = 34;
  else
    len = 26;

  /* prepare for a SET transfer */
  if (req == UVC_SET_CUR) {
    SHORT_TO_SW(ctrl->bmHint, buf);
    buf[2] = ctrl->bFormatIndex;
    buf[3] = ctrl->bFrameIndex;
    INT_TO_DW(ctrl->dwFrameInterval, buf + 4);
    SHORT_TO_SW(ctrl->wKeyFrameRate, buf + 8);
    SHORT_TO_SW(ctrl->wPFrameRate, buf + 10);
    SHORT_TO_SW(ctrl->wCompQuality, buf + 12);
    SHORT_TO_SW(ctrl->wCompWindowSize, buf + 14);
    SHORT_TO_SW(ctrl->wDelay, buf + 16);
    INT_TO_DW(ctrl->dwMaxVideoFrameSize, buf + 18);
    INT_TO_DW(ctrl->dwMaxPayloadTransferSize, buf + 22);

    if (len >= 34) {
      INT_TO_DW(ctrl->dwClockFrequency, buf + 26);
      buf[30] = ctrl->bmFramingInfo;
      buf[31] = ctrl->bPreferredVersion;
      buf[32] = ctrl->bMinVersion;
      buf[33] = ctrl->bMaxVersion;
      /* The UVC 1.5 extension stays zero. */
    }
  }

  /* do the transfer */
  transferred = _uvc_setup_transfer(devh, req,
      probe ? UVC_VS_PROBE_CONTROL : UVC_VS_COMMIT_CONTROL,
      ctrl->bInterfaceNumber, buf, len);

  if (transferred <= 0)
    return transferred;

  /* now decode following a GET transfer */
  if (req != UVC_SET_CUR) {
    /* An empty answer leaves the proposal intact. A partial base block
     * must not overwrite even the fields that did arrive. */
    if (transferred < 26)
      return UVC_ERROR_IO;
    ctrl->bmHint = SW_TO_SHORT(buf);
    ctrl->bFormatIndex = buf[2];
    ctrl->bFrameIndex = buf[3];
    ctrl->dwFrameInterval = DW_TO_UINT32(buf + 4);
    ctrl->wKeyFrameRate = SW_TO_SHORT(buf + 8);
    ctrl->wPFrameRate = SW_TO_SHORT(buf + 10);
    ctrl->wCompQuality = SW_TO_SHORT(buf + 12);
    ctrl->wCompWindowSize = SW_TO_SHORT(buf + 14);
    ctrl->wDelay = SW_TO_SHORT(buf + 16);
    ctrl->dwMaxVideoFrameSize = DW_TO_UINT32(buf + 18);
    ctrl->dwMaxPayloadTransferSize = DW_TO_UINT32(buf + 22);

    if (transferred >= 34) {
      ctrl->bmFramingInfo = buf[30];
      ctrl->bPreferredVersion = buf[31];
      ctrl->bMinVersion = buf[32];
      ctrl->bMaxVersion = buf[33];
    }

    /* Always use the VC-header dwClockFrequency, not the buf+26 probe response:
     * a zero there must not erase the enumerated value (pupil-labs 92d2f82). */
    ctrl->dwClockFrequency = devh->info->ctrl_if.dwClockFrequency;
    UVC_DEBUG("ctrl->dwClockFrequency = %d", ctrl->dwClockFrequency);

    /* Fix up the frame size for cameras that fail to set it.
     * Another interface may use the same indices for a different frame. */
    uvc_streaming_interface_t *stream_if = _uvc_get_stream_if(devh, ctrl->bInterfaceNumber);
    uvc_frame_desc_t *frame = stream_if ? _uvc_find_frame_desc_stream_if(stream_if,
        ctrl->bFormatIndex, ctrl->bFrameIndex) : NULL;

    if (frame && ctrl->dwMaxVideoFrameSize == 0)
      ctrl->dwMaxVideoFrameSize = frame->dwMaxVideoFrameBufferSize;
  }

  return UVC_SUCCESS;
}

/* GET_MAX is optional. Never resend an earlier attempt's payload. A camera that answers
 * nothing at all fails here, so that it doesn't get the time for another request. */
static uvc_error_t _uvc_get_stream_max(uvc_device_handle_t *devh, uvc_stream_ctrl_t *ctrl) {
  *ctrl = (uvc_stream_ctrl_t){.bInterfaceNumber = ctrl->bInterfaceNumber};
  uvc_query_stream_ctrl(devh, ctrl, 1, UVC_GET_MAX);
  return uvc_camera_is_silent(devh) ? UVC_ERROR_TIMEOUT : UVC_SUCCESS;
}

/** @internal
 * Run a streaming control query
 * @param[in] devh UVC device
 * @param[in,out] ctrl Control block
 * @param[in] probe Whether this is a probe query or a commit query
 * @param[in] req Query type
 */
uvc_error_t uvc_query_still_ctrl(
  uvc_device_handle_t *devh,
  uvc_still_ctrl_t *still_ctrl,
  uint8_t probe,
  enum uvc_req_code req) {

  uint8_t buf[11];
  const size_t len = 11;
  uvc_error_t err;

  memset(buf, 0, sizeof(buf));

  if (req == UVC_SET_CUR) {
    /* prepare for a SET transfer */
    buf[0] = still_ctrl->bFormatIndex;
    buf[1] = still_ctrl->bFrameIndex;
    buf[2] = still_ctrl->bCompressionIndex;
    INT_TO_DW(still_ctrl->dwMaxVideoFrameSize, buf + 3);
    INT_TO_DW(still_ctrl->dwMaxPayloadTransferSize, buf + 7);
  }

  /* do the transfer */
  err = _uvc_setup_transfer(devh, req,
      probe ? UVC_VS_STILL_PROBE_CONTROL : UVC_VS_STILL_COMMIT_CONTROL,
      still_ctrl->bInterfaceNumber, buf, len);

  if (err <= 0) {
    return err;
  }

  /* now decode following a GET transfer */
  if (req != UVC_SET_CUR) {
    still_ctrl->bFormatIndex = buf[0];
    still_ctrl->bFrameIndex = buf[1];
    still_ctrl->bCompressionIndex = buf[2];
    still_ctrl->dwMaxVideoFrameSize = DW_TO_UINT32(buf + 3);
    still_ctrl->dwMaxPayloadTransferSize = DW_TO_UINT32(buf + 7);
  }

  return UVC_SUCCESS;
}

/** Initiate a method 2 (in stream) still capture
 * @ingroup streaming
 *
 * @param[in] devh Device handle
 * @param[in] still_ctrl Still capture control block
 */
uvc_error_t uvc_trigger_still(
    uvc_device_handle_t *devh,
    uvc_still_ctrl_t *still_ctrl) {
  uvc_stream_handle_t* stream;
  uvc_streaming_interface_t* stream_if;
  uint8_t buf;
  uvc_error_t err;

  /* Stream must be running for method 2 to work */
  stream = _uvc_get_stream_by_interface(devh, still_ctrl->bInterfaceNumber);
  if (!stream || !stream->running)
    return UVC_ERROR_NOT_SUPPORTED;

  /* Only method 2 is supported */
  stream_if = _uvc_get_stream_if(devh, still_ctrl->bInterfaceNumber);
  if(!stream_if || stream_if->bStillCaptureMethod != 2)
      return UVC_ERROR_NOT_SUPPORTED;

  /* prepare for a SET transfer */
  buf = 1;

  /* do the transfer */
  err = libusb_control_transfer(
      devh->usb_devh,
      0x21, //type set
      UVC_SET_CUR,
      (UVC_VS_STILL_IMAGE_TRIGGER_CONTROL << 8),
      still_ctrl->bInterfaceNumber,
      &buf, 1, 0);

  if (err <= 0) {
    return err;
  }

  return UVC_SUCCESS;
}

/* A timed-out stop can leave slots owned by the USB event thread. */
static int stream_has_transfers(uvc_stream_handle_t *strmh) {
  int i;
  pthread_mutex_lock(&strmh->cb_mutex);
  for (i = 0; i < LIBUVC_NUM_TRANSFER_BUFS; ++i)
    if (strmh->transfers[i])
      break;
  pthread_mutex_unlock(&strmh->cb_mutex);
  return i != LIBUVC_NUM_TRANSFER_BUFS;
}

/* Forgets which headers this camera has used. */
static void forget_headers(uvc_stream_handle_t *strmh) {
  memset(strmh->header_lengths, 0, sizeof(strmh->header_lengths));
  strmh->odd_flags = strmh->maybe_length = 0;
}

/** @brief Reconfigure stream with a new stream format.
 * @ingroup streaming
 *
 * Only a stopped, drained stream may change its buffer bounds. On success, a
 * frame that no poll has returned yet is dropped.
 *
 * @param[in] strmh Stream handle
 * @param[in] ctrl Control block, processed using {uvc_probe_stream_ctrl} or
 *             {uvc_get_stream_ctrl_format_size}
 */
uvc_error_t uvc_stream_ctrl(uvc_stream_handle_t *strmh, uvc_stream_ctrl_t *ctrl) {
  uvc_error_t ret;

  if (strmh->stream_if->bInterfaceNumber != ctrl->bInterfaceNumber)
    return UVC_ERROR_INVALID_PARAM;

  if (strmh->running || stream_has_transfers(strmh))
    return UVC_ERROR_BUSY;

  size_t size = ctrl->dwMaxVideoFrameSize;
  uint8_t *out = NULL, *hold = NULL;
  if (!size)
    return UVC_ERROR_INVALID_MODE;
  if (size != strmh->cur_ctrl.dwMaxVideoFrameSize) {
    out = malloc(size);
    hold = malloc(size);
    if (!out || !hold) {
      free(out);
      free(hold);
      return UVC_ERROR_NO_MEM;
    }
  }
  ret = uvc_query_stream_ctrl(strmh->devh, ctrl, 0, UVC_SET_CUR);
  if (ret != UVC_SUCCESS) {
    free(out);
    free(hold);
    return ret;
  }

  /* A poll that the stop woke may still be copying the held frame. If it gets
   * the lock only after this, it must find nothing new: the held frame belongs
   * to the old control, even if the buffers are large enough for the new one. */
  pthread_mutex_lock(&strmh->cb_mutex);
  if (out) {
    free(strmh->outbuf);
    free(strmh->holdbuf);
    strmh->outbuf = out;
    strmh->holdbuf = hold;
    strmh->out_size = strmh->hold_size = 0;
    strmh->got_bytes = strmh->meta_got_bytes = 0;
  }
  strmh->hold_bytes = strmh->meta_hold_bytes = 0;
  strmh->hold_seq = strmh->last_polled_seq = 0;
  strmh->queued.used = 0;
  /* What this camera does is unknown again in a new mode. One that states the same
   * size for a payload and a picture sends each picture as one payload, so it can't
   * mean that size as a place to split them. */
  forget_headers(strmh);
  strmh->open_length = strmh->fid_toggles = strmh->splits = strmh->split_signs = 0;
  strmh->open_flags = UVC_STREAM_EOH; /* As in every valid header. */
  strmh->overruns = ctrl->dwMaxPayloadTransferSize == size ? UVC_ONE_SIZE : UVC_TWO_SIZES;
  strmh->cur_ctrl = *ctrl;
  strmh->commit_next = 0;
  pthread_mutex_unlock(&strmh->cb_mutex);
  return UVC_SUCCESS;
}

/** @brief Gets current stream control block
 * @ingroup streaming
 *
 * This may be executed whether or not the stream is running, on any thread, but
 * not from a frame callback: a callback must never call libuvc.
 *
 * @param[in] strmh Stream handle
 * @param[out] ctrl Current control block
 */
uvc_error_t uvc_stream_get_current_ctrl(uvc_stream_handle_t *strmh, uvc_stream_ctrl_t *ctrl) {
  pthread_mutex_lock(&strmh->cb_mutex);
  *ctrl = strmh->cur_ctrl;
  pthread_mutex_unlock(&strmh->cb_mutex);
  return UVC_SUCCESS;
}

/** @internal
 * @brief Find the descriptor for a specific frame configuration
 * @param stream_if Stream interface
 * @param format_id Index of format class descriptor
 * @param frame_id Index of frame descriptor
 */
static uvc_frame_desc_t *_uvc_find_frame_desc_stream_if(uvc_streaming_interface_t *stream_if,
    uint16_t format_id, uint16_t frame_id) {
 
  uvc_format_desc_t *format = NULL;
  uvc_frame_desc_t *frame = NULL;

  DL_FOREACH(stream_if->format_descs, format) {
    if (format->bFormatIndex == format_id) {
      DL_FOREACH(format->frame_descs, frame) {
        if (frame->bFrameIndex == frame_id)
          return frame;
      }
    }
  }

  return NULL;
}

uvc_frame_desc_t *uvc_find_frame_desc_stream(uvc_stream_handle_t *strmh,
    uint16_t format_id, uint16_t frame_id) {
  return _uvc_find_frame_desc_stream_if(strmh->stream_if, format_id, frame_id);
}

/** @internal
 * @brief Find the descriptor for a specific frame configuration
 * @param devh UVC device
 * @param format_id Index of format class descriptor
 * @param frame_id Index of frame descriptor
 */
uvc_frame_desc_t *uvc_find_frame_desc(uvc_device_handle_t *devh,
    uint16_t format_id, uint16_t frame_id) {
 
  uvc_streaming_interface_t *stream_if;
  uvc_frame_desc_t *frame;

  DL_FOREACH(devh->info->stream_ifs, stream_if) {
    frame = _uvc_find_frame_desc_stream_if(stream_if, format_id, frame_id);
    if (frame)
      return frame;
  }

  return NULL;
}

/** Get a negotiated streaming control block for some common parameters.
 * @ingroup streaming
 *
 * @param[in] devh Device handle
 * @param[in,out] ctrl Control block
 * @param[in] format_class Type of streaming format
 * @param[in] width Desired frame width
 * @param[in] height Desired frame height
 * @param[in] fps Frame rate, frames per second. 0 takes the first listed rate.
 *   A negative rate matches no frame: UVC_ERROR_INVALID_MODE.
 * @return UVC_ERROR_INVALID_PARAM if no frame serves the rate and one was passed
 *   over: it has an interval range, and the rate is 0, or the range has a step of
 *   0 and the rate is inside it but not its minimum interval. Nothing is claimed
 *   or sent for a frame that is passed over.
 *   The claim's error, such as UVC_ERROR_BUSY, if the streaming interface cannot
 *   be claimed. Nothing is sent then.
 */
uvc_error_t uvc_get_stream_ctrl_format_size(
    uvc_device_handle_t *devh,
    uvc_stream_ctrl_t *ctrl,
    enum uvc_frame_format cf,
    int width, int height,
    int fps) {
  uvc_streaming_interface_t *stream_if;
  int passed_over = 0;

  /* find a matching frame descriptor and interval */
  DL_FOREACH(devh->info->stream_ifs, stream_if) {
    uvc_format_desc_t *format;

    DL_FOREACH(stream_if->format_descs, format) {
      uvc_frame_desc_t *frame;

      if (!_uvc_frame_format_matches_guid(cf, format->guidFormat))
        continue;

      DL_FOREACH(format->frame_descs, frame) {
        if (frame->wWidth != width || frame->wHeight != height)
          continue;

        uint32_t *interval;
        uint32_t interval_100ns = 0;

        if (!frame->intervals) {
          /* Only a positive rate names an interval; a negative one would wrap. */
          if (fps > 0)
            interval_100ns = 10000000 / fps;
          /* A range has no first rate and, without a step, offers nothing above
           * its minimum. Another frame of this size may still serve the rate. */
          if (fps == 0 || (!frame->dwFrameIntervalStep
                           && interval_100ns > frame->dwMinFrameInterval
                           && interval_100ns <= frame->dwMaxFrameInterval)) {
            passed_over = 1;
            continue;
          }
        }

        ctrl->bInterfaceNumber = stream_if->bInterfaceNumber;
        UVC_DEBUG("claiming streaming interface %d", stream_if->bInterfaceNumber );
        uvc_error_t ready = uvc_claim_if(devh, ctrl->bInterfaceNumber);
        if (ready == UVC_SUCCESS)
          ready = _uvc_get_stream_max(devh, ctrl);
        if (ready != UVC_SUCCESS)
          return ready;

        if (frame->intervals) {
          for (interval = frame->intervals; *interval; ++interval) {
            // allow a fps rate of zero to mean "accept first rate available"
            if (10000000 / *interval == (unsigned int) fps || fps == 0) {

              ctrl->bmHint = (1 << 0); /* don't negotiate interval */
              ctrl->bFormatIndex = format->bFormatIndex;
              ctrl->bFrameIndex = frame->bFrameIndex;
              ctrl->dwFrameInterval = *interval;

              goto found;
            }
          }
        } else {
          uint32_t interval_offset = interval_100ns - frame->dwMinFrameInterval;

          if (fps > 0
              && interval_100ns >= frame->dwMinFrameInterval
              && interval_100ns <= frame->dwMaxFrameInterval
              && !(interval_offset
                   && (interval_offset % frame->dwFrameIntervalStep))) {

            ctrl->bmHint = (1 << 0);
            ctrl->bFormatIndex = format->bFormatIndex;
            ctrl->bFrameIndex = frame->bFrameIndex;
            ctrl->dwFrameInterval = interval_100ns;

            goto found;
          }
        }
      }
    }
  }

  return passed_over ? UVC_ERROR_INVALID_PARAM : UVC_ERROR_INVALID_MODE;

found:
  return _uvc_probe_exchange(devh, ctrl, PROBE_AUTOMATIC);
}

/** @internal
 * Whether a frame descriptor offers exactly this interval. A range offers its
 * minimum and every whole step above it, up to its maximum.
 */
static int _uvc_frame_offers_interval(const uvc_frame_desc_t *frame,
    uint32_t interval_100ns) {
  const uint32_t *interval;
  uint64_t offset;

  if (frame->intervals) {
    for (interval = frame->intervals; *interval; ++interval)
      if (*interval == interval_100ns)
        return 1;
    return 0;
  }

  if (!frame->dwMinFrameInterval || interval_100ns < frame->dwMinFrameInterval
      || interval_100ns > frame->dwMaxFrameInterval)
    return 0;
  offset = (uint64_t) interval_100ns - frame->dwMinFrameInterval;
  return !offset || (frame->dwFrameIntervalStep
                     && offset % frame->dwFrameIntervalStep == 0);
}

/** @internal
 * Whether two frames with the same size and interval name the same stream.
 * Their indices and the other intervals they offer do not matter.
 */
static int _uvc_same_stream(const uvc_frame_desc_t *a, const uvc_frame_desc_t *b) {
  return a->parent == b->parent
      && a->bmCapabilities == b->bmCapabilities
      && a->dwMinBitRate == b->dwMinBitRate
      && a->dwMaxBitRate == b->dwMaxBitRate
      && a->dwMaxVideoFrameBufferSize == b->dwMaxVideoFrameBufferSize
      && a->dwBytesPerLine == b->dwBytesPerLine;
}

/** Get a negotiated streaming control block for one exact frame interval.
 * @ingroup streaming
 *
 * CeraLive addition. {uvc_get_stream_ctrl_format_size} takes whole frames per
 * second, which cannot name 29.97 (333667) or 59.94 (166833).
 *
 * The interval must be one the descriptors offer, and only one stream may offer
 * it at this format and size. Otherwise nothing is claimed or sent, and @p ctrl
 * is unchanged.
 *
 * UVC_SUCCESS does not mean that the camera accepted the interval.
 * ctrl->dwFrameInterval is the camera's answer: it can differ from the request,
 * and 0 means that the camera gave none. The caller decides what to accept.
 *
 * @param[in] devh Device handle
 * @param[in,out] ctrl Control block
 * @param[in] cf Type of streaming format
 * @param[in] width Desired frame width
 * @param[in] height Desired frame height
 * @param[in] interval_100ns Desired frame interval, in the descriptors' 100 ns units
 * @return UVC_ERROR_INVALID_PARAM for an interval of 0 or 1.
 *   UVC_ERROR_INVALID_MODE if no stream or more than one offers the interval, or
 *   if the camera answers with another format or frame.
 *   Otherwise the result of the interface claim or of the probe transfers.
 */
uvc_error_t uvc_get_stream_ctrl_format_size_interval(
    uvc_device_handle_t *devh,
    uvc_stream_ctrl_t *ctrl,
    enum uvc_frame_format cf,
    int width, int height,
    uint32_t interval_100ns) {
  uvc_streaming_interface_t *stream_if;
  uvc_format_desc_t *format;
  uvc_frame_desc_t *frame, *found = NULL;
  uvc_error_t result;

  /* The parser stores 1 for a listed interval that the camera left at 0. */
  if (interval_100ns <= 1)
    return UVC_ERROR_INVALID_PARAM;

  DL_FOREACH(devh->info->stream_ifs, stream_if) {
    DL_FOREACH(stream_if->format_descs, format) {
      if (!_uvc_frame_format_matches_guid(cf, format->guidFormat))
        continue;

      DL_FOREACH(format->frame_descs, frame) {
        if (frame->wWidth != width || frame->wHeight != height
            || !_uvc_frame_offers_interval(frame, interval_100ns))
          continue;
        if (!found)
          found = frame;
        else if (!_uvc_same_stream(found, frame))
          return UVC_ERROR_INVALID_MODE;
      }
    }
  }
  if (!found)
    return UVC_ERROR_INVALID_MODE;

  ctrl->bInterfaceNumber = found->parent->parent->bInterfaceNumber;
  result = uvc_claim_if(devh, ctrl->bInterfaceNumber);
  if (result == UVC_SUCCESS)
    result = _uvc_get_stream_max(devh, ctrl);
  if (result != UVC_SUCCESS)
    return result;

  ctrl->bmHint = (1 << 0); /* don't negotiate interval */
  ctrl->bFormatIndex = found->parent->bFormatIndex;
  ctrl->bFrameIndex = found->bFrameIndex;
  ctrl->dwFrameInterval = interval_100ns;

  return _uvc_probe_exchange(devh, ctrl, PROBE_EXACT_INTERVAL);
}

/** Get a negotiated still control block for some common parameters.
 * @ingroup streaming
 *
 * @param[in] devh Device handle
 * @param[in] ctrl Control block
 * @param[in, out] still_ctrl Still capture control block
 * @param[in] width Desired frame width
 * @param[in] height Desired frame height
 */
uvc_error_t uvc_get_still_ctrl_format_size(
    uvc_device_handle_t *devh,
    uvc_stream_ctrl_t *ctrl,
    uvc_still_ctrl_t *still_ctrl,
    int width, int height) {
  uvc_streaming_interface_t *stream_if;
  uvc_still_frame_desc_t *still;
  uvc_format_desc_t *format;
  uvc_still_frame_res_t *sizePattern;

  stream_if = _uvc_get_stream_if(devh, ctrl->bInterfaceNumber);

  /* Only method 2 is supported */
  if(!stream_if || stream_if->bStillCaptureMethod != 2)
    return UVC_ERROR_NOT_SUPPORTED;

  DL_FOREACH(stream_if->format_descs, format) {

    if (ctrl->bFormatIndex != format->bFormatIndex)
      continue;

    /* GET_MAX uses the same streaming interface as the probe and commit. */
    still_ctrl->bInterfaceNumber = ctrl->bInterfaceNumber;
    uvc_query_still_ctrl(devh, still_ctrl, 1, UVC_GET_MAX);

    //look for still format
    DL_FOREACH(format->still_frame_desc, still) {
      DL_FOREACH(still->imageSizePatterns, sizePattern) {

        if (sizePattern->wWidth != width || sizePattern->wHeight != height)
          continue;

        still_ctrl->bFormatIndex = format->bFormatIndex;
        still_ctrl->bFrameIndex = sizePattern->bResolutionIndex;
        still_ctrl->bCompressionIndex = 0; //TODO support compression index
        goto found;
      }
    }
  }

  return UVC_ERROR_INVALID_MODE;

  found:
    return uvc_probe_still_ctrl(devh, still_ctrl);
}

/** @internal
 * Negotiate streaming parameters with the device
 *
 * @param[in] devh UVC device
 * @param[in,out] ctrl Control block
 * @param[in] policy PROBE_EXPLICIT refuses a payload above the caller's. The
 *   others start from GET_MAX, which may describe the mode that was set before.
 */
static uvc_error_t _uvc_probe_exchange(
    uvc_device_handle_t *devh,
    uvc_stream_ctrl_t *ctrl,
    enum probe_policy policy) {
  uvc_stream_ctrl_t required_ctrl = *ctrl;
  uvc_error_t result;

  result = uvc_query_stream_ctrl(devh, ctrl, 1, UVC_SET_CUR);
  if (result != UVC_SUCCESS)
    return result;

  if (policy == PROBE_EXACT_INTERVAL)
    ctrl->dwFrameInterval = 0; /* Report an unanswered interval to the caller. */
  result = uvc_query_stream_ctrl(devh, ctrl, 1, UVC_GET_CUR);
  if (result != UVC_SUCCESS)
    return result;

  if (required_ctrl.bFormatIndex != ctrl->bFormatIndex ||
      required_ctrl.bFrameIndex != ctrl->bFrameIndex ||
      (policy == PROBE_EXPLICIT && required_ctrl.dwMaxPayloadTransferSize &&
       ctrl->dwMaxPayloadTransferSize > required_ctrl.dwMaxPayloadTransferSize)) {
    UVC_DEBUG("Unable to negotiate streaming format");
    return UVC_ERROR_INVALID_MODE;
  }

  /* A zero GET_MAX leaves the ceiling unknown. For a known frame with a
   * zero GET_CUR payload, keep the proposed byte count, never bits/second. */
  if (!ctrl->dwMaxPayloadTransferSize) {
    uvc_streaming_interface_t *stream_if = _uvc_get_stream_if(devh, ctrl->bInterfaceNumber);
    if (stream_if && _uvc_find_frame_desc_stream_if(stream_if, ctrl->bFormatIndex,
                                                   ctrl->bFrameIndex))
      ctrl->dwMaxPayloadTransferSize = required_ctrl.dwMaxPayloadTransferSize;
  }

  return UVC_SUCCESS;
}

/** @internal
 * Negotiate streaming parameters with the device
 *
 * @param[in] devh UVC device
 * @param[in,out] ctrl Control block
 */
uvc_error_t uvc_probe_stream_ctrl(
    uvc_device_handle_t *devh,
    uvc_stream_ctrl_t *ctrl) {
  return _uvc_probe_exchange(devh, ctrl, PROBE_EXPLICIT);
}

/** @internal
 * Negotiate still parameters with the device
 *
 * @param[in] devh UVC device
 * @param[in,out] still_ctrl Still capture control block
 */
uvc_error_t uvc_probe_still_ctrl(
    uvc_device_handle_t *devh,
    uvc_still_ctrl_t *still_ctrl) {

  int res = uvc_query_still_ctrl(
    devh, still_ctrl, 1, UVC_SET_CUR
  );

  if(res == UVC_SUCCESS) {
    res = uvc_query_still_ctrl(
      devh, still_ctrl, 1, UVC_GET_CUR
    );

    if(res == UVC_SUCCESS) {
      res = uvc_query_still_ctrl(
        devh, still_ctrl, 0, UVC_SET_CUR
      );
    }
  }

  return res;
}

static void reset_assembly(uvc_stream_handle_t *strmh) {
  strmh->got_bytes = 0;
  strmh->meta_got_bytes = 0;
  strmh->last_scr = 0;
  strmh->pts = 0;
  strmh->frame_had_errors = 0;
  strmh->fid_valid = 0;
  strmh->image_seen = 0;
  strmh->oversized = 0;
  strmh->split_unproven = 0;
}

/* A compressed picture has no fixed size, so only an EOF or a changed FID
 * ends it. An iSight's pictures are raw, whatever its format says. */
static int is_compressed(const uvc_stream_handle_t *strmh) {
  return !strmh->devh->is_isight &&
      (strmh->frame_format == UVC_FRAME_FORMAT_MJPEG ||
       strmh->frame_format == UVC_FRAME_FORMAT_H264 ||
       strmh->frame_format == UVC_FRAME_FORMAT_H265);
}

/* One bulk request can finish two pictures: it shows that the one before it was
 * whole, and ends the next. The client had no chance to read the first, so the
 * second waits behind it. Later requests replace both, as they always did.
 * Returns 0 if the second has to replace the first. Called under cb_mutex. */
static int queue_picture(uvc_stream_handle_t *strmh) {
  struct uvc_queued_picture *queued = &strmh->queued;
  uint8_t *image = queued->image, *meta = queued->meta;
  size_t image_size = queued->image_size;

  if (!strmh->requests || strmh->hold_request != strmh->requests || strmh->hold_taken ||
      !is_compressed(strmh))
    return 0;
  /* It becomes outbuf, which must hold a picture of the stated size. */
  if (image_size < strmh->cur_ctrl.dwMaxVideoFrameSize) {
    image_size = strmh->cur_ctrl.dwMaxVideoFrameSize;
    image = realloc(image, image_size);
    if (!image)
      return 0;
    queued->image = image;
    queued->image_size = image_size;
  }
  if (!meta && !(meta = malloc(LIBUVC_XFER_META_BUF_SIZE)))
    return 0;

  queued->image = strmh->outbuf;
  queued->image_size = strmh->out_size;
  queued->image_bytes = strmh->got_bytes;
  queued->meta = strmh->meta_outbuf;
  queued->meta_bytes = strmh->meta_got_bytes;
  queued->seq = strmh->seq;
  queued->pts = strmh->pts;
  queued->last_scr = strmh->last_scr;
  (void)clock_gettime(CLOCK_MONOTONIC, &queued->finished);
  queued->used = 1;
  strmh->outbuf = image;
  strmh->out_size = image_size;
  strmh->meta_outbuf = meta;
  return 1;
}

/* The client has read the held picture: the one behind it is next. Called
 * under cb_mutex. */
static void take_picture(uvc_stream_handle_t *strmh) {
  struct uvc_queued_picture *queued = &strmh->queued;
  uint8_t *image = strmh->holdbuf, *meta = strmh->meta_holdbuf;
  size_t image_size = strmh->hold_size;

  strmh->hold_taken = 1;
  if (!queued->used)
    return;
  strmh->holdbuf = queued->image;
  strmh->hold_size = queued->image_size;
  strmh->hold_bytes = queued->image_bytes;
  strmh->meta_holdbuf = queued->meta;
  strmh->meta_hold_bytes = queued->meta_bytes;
  strmh->hold_seq = queued->seq;
  strmh->hold_pts = queued->pts;
  strmh->hold_last_scr = queued->last_scr;
  strmh->capture_time_finished = queued->finished;
  strmh->hold_taken = 0;
  queued->image = image;
  queued->image_size = image_size;
  queued->meta = meta;
  queued->used = 0;
}

/* A damaged attempt consumes a sequence number, not the last good hold.
 * Pollers and spurious wakeups can see a swap even without a broadcast.
 * Both outcomes take cb_mutex, which orders the caller's running check
 * after a stop that holds it. */
void _uvc_swap_buffers(uvc_stream_handle_t *strmh) {
  uint8_t *tmp_buf;
  size_t tmp_size;

  pthread_mutex_lock(&strmh->cb_mutex);

  if (strmh->frame_had_errors) {
    pthread_mutex_unlock(&strmh->cb_mutex);
    strmh->seq++;
    reset_assembly(strmh);
    return;
  }

  if (!queue_picture(strmh)) {
    (void)clock_gettime(CLOCK_MONOTONIC, &strmh->capture_time_finished);

    /* swap the buffers */
    tmp_buf = strmh->holdbuf;
    strmh->hold_bytes = strmh->got_bytes;
    strmh->holdbuf = strmh->outbuf;
    strmh->outbuf = tmp_buf;
    tmp_size = strmh->hold_size;
    strmh->hold_size = strmh->out_size;
    strmh->out_size = tmp_size;
    strmh->hold_last_scr = strmh->last_scr;
    strmh->hold_pts = strmh->pts;
    strmh->hold_seq = strmh->seq;

    /* swap metadata buffer */
    tmp_buf = strmh->meta_holdbuf;
    strmh->meta_holdbuf = strmh->meta_outbuf;
    strmh->meta_outbuf = tmp_buf;
    strmh->meta_hold_bytes = strmh->meta_got_bytes;

    strmh->hold_request = strmh->requests;
    strmh->hold_taken = strmh->queued.used = 0;
  }

  strmh->silent_bytes = strmh->lost = 0; /* Only a published picture ends a loss. */
  strmh->oversized_pictures = 0;
  pthread_cond_broadcast(&strmh->cb_cond);
  pthread_mutex_unlock(&strmh->cb_mutex);

  strmh->seq++;
  reset_assembly(strmh);
}

/* Called under cb_mutex. A picture clears lost, not an unread report. */
static void report_loss(uvc_stream_handle_t *strmh) {
  if (strmh->running && !strmh->lost) {
    strmh->lost = strmh->loss_unpolled = 1;
    pthread_cond_broadcast(&strmh->cb_cond);
  }
}

/* Bytes are being dropped: the next payload start is unknown, or a picture
 * failed and may never end, or losses keep coming. Report the stream lost,
 * once, when too many that may hold image data came since the last published
 * picture. Good payloads count too, but alone they never report. A loss can cost several pictures, and UVC lets any of them end
 * in a full payload, which shows no start, so allow for eight of the maximum
 * size. Allow for the longest header too, 255 bytes, but at most half a
 * payload: the headers seen so far don't bound the next ones. That is a
 * budget, not proof: the stream may still recover. Eight oversized pictures
 * report too: with short headers they stay below it. Pollers read both fields
 * under cb_mutex. lost lasts until a picture is published, and loss_unpolled
 * until a poll has returned it, so a loss that ends first is not missed. */
static void count_silence(uvc_stream_handle_t *strmh, size_t bytes) {
  uint64_t payload = strmh->cur_ctrl.dwMaxPayloadTransferSize;
  uint64_t header = payload < 510 ? payload / 2 : 255, image;
  uint64_t picture = strmh->cur_ctrl.dwMaxVideoFrameSize;

  if (picture < strmh->out_size)
    picture = strmh->out_size; /* The camera sends larger ones than it states. */

  if (header < 12)
    header = 12; /* with PTS and SCR */
  image = payload > header ? payload - header : 1;
  strmh->silent_bytes += bytes;
  if (strmh->lost || (strmh->oversized_pictures < 8 && strmh->silent_bytes <
      8 * payload * (1 + (picture - 1) / image)))
    return;
  fprintf(stderr, "libuvc: stream lost: %llu bytes without a whole picture; "
          "close and reopen the stream\n", (unsigned long long)strmh->silent_bytes);
  pthread_mutex_lock(&strmh->cb_mutex);
  report_loss(strmh);
  pthread_mutex_unlock(&strmh->cb_mutex);
}

static void finish_assembly(uvc_stream_handle_t *strmh) {
  strmh->frame_had_errors |= strmh->split_unproven;
  if (strmh->got_bytes || strmh->frame_had_errors)
    _uvc_swap_buffers(strmh);
  else
    reset_assembly(strmh); /* Don't carry an empty header's metadata forward. */
}

/* The picture gets its first image data, or its first payload that may have
 * held some. A loss charged to the next picture is paid here, so an empty
 * EOF never pays it. */
static void open_picture(uvc_stream_handle_t *strmh) {
  if (strmh->image_seen)
    return;
  strmh->image_seen = 1;
  strmh->frame_had_errors |= strmh->fail_next;
  strmh->fail_next = 0;
}

/* The first payload after a start goes on with the picture the last stop
 * interrupted, if any: its start is gone, so it fails. Its size shows no end
 * either: the camera may go on with it or begin again. */
static void resume_picture(uvc_stream_handle_t *strmh, int same_fid) {
  if (strmh->restarted && strmh->mid_picture && same_fid)
    strmh->frame_had_errors = strmh->fid_valid = 1;
  strmh->restarted = 0;
}

/* A readable header arrived. A changed FID closes an attempt that has image
 * data or a failed payload. Header-only packets and unnamed losses don't
 * open one: at a changed FID their timing and metadata are dropped, but such
 * a loss stays pending for the next picture with content. An unnamed loss
 * since the last readable header may also have been the first payload of
 * the picture this FID starts, so it fails that picture too. */
static void enter_fid(uvc_stream_handle_t *strmh, uint8_t header_info) {
  resume_picture(strmh, strmh->fid == (header_info & UVC_STREAM_FID));
  if (strmh->fid != (header_info & UVC_STREAM_FID)) {
    uint8_t pending = strmh->loss_unplaced;

    if (strmh->fid_valid || strmh->got_bytes) {
      finish_assembly(strmh);
    } else {
      pending |= strmh->frame_had_errors;
      reset_assembly(strmh);
    }
    strmh->frame_had_errors = pending;
  }
  strmh->fid = header_info & UVC_STREAM_FID;
  strmh->loss_unplaced = 0;
  strmh->mid_picture = !(header_info & UVC_STREAM_EOF);
}

/* A loss no header names: it fails the picture in progress, or the next one
 * when none is open, and the next one again if a FID change follows. */
static void lose_unnamed(uvc_stream_handle_t *strmh) {
  strmh->frame_had_errors = 1;
  strmh->loss_unplaced = 1;
}

/* The payload with these header flags failed: close the picture before it
 * at a changed FID, then fail the picture it names. An EOF ends that one.
 * has_image is 0 only if the payload is known to hold no image data. */
static void fail_payload(uvc_stream_handle_t *strmh, uint8_t header_info, int has_image) {
  enter_fid(strmh, header_info);
  if (has_image)
    open_picture(strmh);
  strmh->frame_had_errors = 1;
  strmh->fid_valid = 1;
  if (header_info & UVC_STREAM_EOF)
    finish_assembly(strmh);
}

/* A compressed picture ran past the ceiling, or past the camera's own limit and
 * there is no memory for more: its tail has no room, and a part of it must not
 * be published. It counts once. One that had failed before may be two pictures
 * joined by a loss, so it doesn't show how large they are, but it held as many
 * bytes without being published. */
static void overrun_picture(uvc_stream_handle_t *strmh) {
  if (!strmh->oversized && strmh->oversized_pictures < 8)
    ++strmh->oversized_pictures;
  strmh->oversized = 1;
  if (!strmh->frame_had_errors && !strmh->oversize_logged) {
    strmh->oversize_logged = 1;
    fprintf(stderr, "libuvc: dropping compressed frames that run past %zu bytes: "
            "dwMaxVideoFrameSize %u\n", strmh->picture_ceiling, strmh->cur_ctrl.dwMaxVideoFrameSize);
  }
  strmh->frame_had_errors = 1;
  count_silence(strmh, 0);
}

/* Makes outbuf large enough for the picture in progress, up to the ceiling. Only
 * the event thread uses outbuf while the stream runs, so this needs no lock. */
static int grow_picture(uvc_stream_handle_t *strmh, size_t bytes) {
  size_t size = bytes < strmh->picture_ceiling / 2 ? 2 * bytes : strmh->picture_ceiling;
  uint8_t *grown;

  if (bytes > strmh->picture_ceiling || !(grown = realloc(strmh->outbuf, size)))
    return 0;
  strmh->outbuf = grown;
  strmh->out_size = size;
  return 1;
}

/* Appends image data to the picture in progress. A camera can state too low a
 * limit for its compressed pictures, so their buffer grows with them. */
static void store_image(uvc_stream_handle_t *strmh, const uint8_t *data, size_t len) {
  size_t size = strmh->cur_ctrl.dwMaxVideoFrameSize;
  int compressed = is_compressed(strmh);

  if (compressed && size < strmh->out_size)
    size = strmh->out_size;
  if (len > size - strmh->got_bytes) {
    /* A failed picture needs no room: its bytes are never published. */
    if (compressed && !strmh->frame_had_errors &&
        grow_picture(strmh, strmh->got_bytes + len)) {
      size = strmh->out_size;
    } else {
      if (compressed)
        overrun_picture(strmh);
      len = size - strmh->got_bytes; /* Avoid overflow. */
    }
  }
  memcpy(strmh->outbuf + strmh->got_bytes, data, len);
  strmh->got_bytes += len;
}

/* Bytes of the optional PTS (4) and SCR (6, with the SOF counter) fields
 * the flags declare after the two required header bytes. */
static size_t header_fields(uint8_t header_info) {
  return (header_info & UVC_STREAM_PTS ? 4 : 0) + (header_info & UVC_STREAM_SCR ? 6 : 0);
}

/* How the transport delivered one unit: a bulk payload or an isochronous
 * packet. */
enum unit_arrival {
  UNIT_COMPLETE, /* received whole */
  UNIT_CUT,      /* cut short: at most its header flags can be read */
  UNIT_FAILED    /* failed, untrusted or never reported */
};

/** @internal
 * @brief Receive one unit: a bulk payload or one isochronous packet
 *
 * A picture is published only if every unit that belongs to it arrives
 * complete and valid. Any other unit is a loss and keeps none of its bytes.
 * The loss fails the picture its header flags name, after any FID change
 * they show, if those flags arrived. Otherwise it fails the picture in
 * progress or, when none is open, the next one with content or the next
 * EOF; it also fails the picture a FID change starts before any header
 * shows the open one continued. A loss never touches the held frame.
 *
 * @param payload Contents of the unit
 * @param payload_len Number of bytes that arrived
 * @param arrival How the transport delivered it
 */
static void receive_unit(uvc_stream_handle_t *strmh, uint8_t *payload,
                         size_t payload_len, enum unit_arrival arrival) {
  size_t header_len;
  uint8_t header_info;
  size_t data_len;
  int raw = 0;

  /* magic numbers for identifying header packets from some iSight cameras */
  static uint8_t isight_tag[] = {
    0x11, 0x22, 0x33, 0x44,
    0xde, 0xad, 0xbe, 0xef, 0xde, 0xad, 0xfa, 0xce
  };

  if (arrival == UNIT_FAILED) {
    lose_unnamed(strmh);
    count_silence(strmh, payload_len);
    return;
  }

  /* ignore empty payload transfers */
  if (payload_len == 0)
    return;

  /* Certain iSight cameras have strange behavior: They send header
   * information in a packet with no image data, and then the following
   * packets have only image data, with no more headers until the next frame.
   *
   * The iSight header: len(1), flags(1 or 2), 0x11223344(4),
   * 0xdeadbeefdeadface(8), ??(16)
   */

  if (strmh->devh->is_isight &&
      (payload_len < 14 || memcmp(isight_tag, payload + 2, sizeof(isight_tag))) &&
      (payload_len < 15 || memcmp(isight_tag, payload + 3, sizeof(isight_tag)))) {
    /* The payload transfer doesn't have any iSight magic, so it's all image data */
    raw = 1;
    header_len = 0;
  } else {
    header_len = payload[0];
  }

  if (arrival == UNIT_CUT || header_len > payload_len || (!raw && header_len < 2) ||
      (!strmh->devh->is_isight && header_len < 2 + header_fields(payload[1]))) {
    /* Cut short, or a header longer than the payload, shorter than its two
     * required bytes or too short for the PTS and SCR fields its flags
     * declare: once the flag byte arrived under a valid length it still
     * names the picture; anything else names none. */
    UVC_DEBUG("lost payload: actual_len=%zd, header_len=%zd", payload_len, header_len);
    if (arrival == UNIT_COMPLETE && header_len >= 2 && header_len <= payload_len &&
        !strmh->short_header_logged) {
      strmh->short_header_logged = 1;
      fprintf(stderr, "libuvc: dropping payloads whose header is shorter than its flags "
              "declare: bHeaderLength %zu, bmHeaderInfo 0x%02x\n", header_len, payload[1]);
    }
    if (header_len >= 2 && payload_len >= 2)
      fail_payload(strmh, payload[1], 1);
    else
      lose_unnamed(strmh);
    count_silence(strmh, payload_len);
    return;
  }

  if (raw) {
    resume_picture(strmh, 1);
    data_len = payload_len;
  } else if (strmh->devh->is_isight)
    data_len = 0;
  else
    data_len = payload_len - header_len;

  if (header_len < 2) {
    header_info = 0;
  } else {
    /** @todo we should be checking the end-of-header bit */
    size_t variable_offset = 2;

    header_info = payload[1];
    if (header_info & UVC_STREAM_ERR) {
      UVC_DEBUG("bad packet: error bit set");
      fail_payload(strmh, header_info, data_len > 0);
      count_silence(strmh, data_len > 0 ? payload_len : 0);
      return;
    }
    enter_fid(strmh, header_info);

    if (header_info & UVC_STREAM_PTS) {
      /* guard the 4-byte read: some cameras set the flag but truncate the header */
      if (variable_offset + 4 <= header_len) {
        strmh->pts = DW_TO_UINT32(payload + variable_offset);
      } else {
        UVC_DEBUG("bogus packet: PTS flag set but header too short");
        strmh->pts = 0;
      }
      variable_offset += 4;
    }

    if (header_info & UVC_STREAM_SCR) {
      /** @todo read the SOF token counter */
      /* guard the 4-byte SCR read (the field is 6 bytes: 4 SCR + 2 SOF) */
      if (variable_offset + 4 <= header_len) {
        strmh->last_scr = DW_TO_UINT32(payload + variable_offset);
      } else {
        UVC_DEBUG("bogus packet: SCR flag set but header too short");
        strmh->last_scr = 0;
      }
      variable_offset += 6;
    }

    if (header_len > variable_offset) {
        // Metadata is attached to header
        size_t meta_len = header_len - variable_offset;
        /* Clamp to the space left. Subtracting the other way round would
           underflow once meta_got_bytes reached the limit, since both are
           size_t. */
        if (strmh->meta_got_bytes >= LIBUVC_XFER_META_BUF_SIZE)
          meta_len = 0;
        else if (meta_len > LIBUVC_XFER_META_BUF_SIZE - strmh->meta_got_bytes)
          meta_len = LIBUVC_XFER_META_BUF_SIZE - strmh->meta_got_bytes;
        memcpy(strmh->meta_outbuf + strmh->meta_got_bytes, payload + variable_offset, meta_len);
        strmh->meta_got_bytes += meta_len;
    }
  }

  if (data_len > 0) {
    open_picture(strmh);
    strmh->silent_bytes += payload_len;
    store_image(strmh, payload + header_len, data_len);
  }
  /* An EOF ends the picture only once the payload has ended, see end_payload().
   * A raw picture of the maximum size is complete. A damaged one may be two
   * with the same FID, joined by a loss longer than a picture: its size shows
   * no end, so it waits for an EOF or a FID change. */
  if (strmh->payload_open != UVC_PAYLOAD_OPEN &&
      ((header_info & UVC_STREAM_EOF) || (!is_compressed(strmh) && !strmh->frame_had_errors &&
      strmh->got_bytes == strmh->cur_ctrl.dwMaxVideoFrameSize))) {
    finish_assembly(strmh);
    strmh->mid_picture = 0;
  }
  if (strmh->frame_had_errors)
    count_silence(strmh, 0);
}

void _uvc_process_payload(uvc_stream_handle_t *strmh, uint8_t *payload, size_t payload_len) {
  receive_unit(strmh, payload, payload_len, UNIT_COMPLETE);
}

/* The next bulk payload start is unknown: a request ended early after
 * receiving bytes, or overflowed, when its length can't be trusted. The open
 * picture fails. The rest of the cut payload is charged to the next picture,
 * whether or not it comes. */
static void lose_position(uvc_stream_handle_t *strmh) {
  if (strmh->fid_valid || strmh->got_bytes)
    strmh->frame_had_errors = 1;
  strmh->fail_next = 1;
  strmh->bulk_unaligned = 1;
  strmh->unproven_starts = 0; /* The next picture fails anyway. */
}

/* A header with room for the fields its flags declare. */
static int readable_header(const uint8_t *p, size_t len) {
  return len >= 2 && p[0] <= len && p[0] >= 2 + header_fields(p[1]);
}

/* This camera has used a header of this length. The last one counts even right after
 * forget_headers(): it is the one of the open payload. */
static int used_length(const uvc_stream_handle_t *strmh, const uint8_t *p) {
  return p[0] == strmh->open_length || strmh->header_lengths[p[0] / 8] >> p[0] % 8 & 1;
}

/* The usual length: just the declared fields, or one this camera has used. */
static int usual_length(const uvc_stream_handle_t *strmh, const uint8_t *p) {
  return p[0] == 2 + header_fields(p[1]) || used_length(strmh, p);
}

/* Flags that are the same in every header of a camera that follows the standard. */
#define UVC_STEADY_FLAGS (UVC_STREAM_EOH | UVC_STREAM_RES | UVC_STREAM_STI)

/* The camera uses this header: its length and the flags that differ from the last. */
static void remember_header(uvc_stream_handle_t *strmh, const uint8_t *p) {
  strmh->header_lengths[p[0] / 8] |= 1 << p[0] % 8;
  if (strmh->open_length)
    strmh->odd_flags |= (p[1] ^ strmh->open_flags) & UVC_STEADY_FLAGS;
}

/* Whether the data after a header of this length begins a compressed picture: with
 * FF D8 and the next marker's FF for MJPEG, else with a start code. -1 if it is
 * too short to tell: a start code of four bytes and the byte after it need five. */
static int begins_picture(const uvc_stream_handle_t *strmh, const uint8_t *p, size_t len,
                          size_t header) {
  size_t n = len > header ? len - header : 0, zeros = 0;

  if (n < 3)
    return -1;
  p += header;
  if (strmh->frame_format == UVC_FRAME_FORMAT_MJPEG) {
    if (p[0] == 0xff && p[1] == 0xd8 && p[2] == 0xff)
      return 1;
  } else {
    while (zeros < n && !p[zeros])
      ++zeros;
    if (zeros >= 2 && zeros < n && p[zeros] == 1)
      return 1;
  }
  return n < 5 ? -1 : 0;
}

/* A payload begins with this header, which is readable. Pictures can be missing right
 * after a loss, so then the same frame ID again says nothing. */
static void begin_payload(uvc_stream_handle_t *strmh, const uint8_t *p, size_t len, int after_loss) {
  uint8_t changed = p[1] ^ strmh->open_flags;

  remember_header(strmh, p);
  if (strmh->open_length && (changed & UVC_STREAM_FID))
    strmh->fid_toggles = 1;
  else if ((strmh->open_flags & UVC_STREAM_EOF) && !after_loss &&
           begins_picture(strmh, p, len, p[0]) == 1)
    strmh->fid_toggles = 0;
  if (len > p[0]) {
    strmh->open_length = p[0];
    strmh->open_flags = p[1];
  } else if (!after_loss || p[0] == strmh->open_length) {
    /* A header alone can be a shorter one. After a loss that may be a payload's rest. */
    strmh->open_flags ^= changed & (UVC_STREAM_FID | UVC_STREAM_EOF);
  }
}

/* The flags that differ from the last header's and shouldn't: all but the frame ID,
 * the EOF and those this camera has changed before. */
static uint8_t odd_changes(const uvc_stream_handle_t *strmh, const uint8_t *p) {
  return (p[1] ^ strmh->open_flags) & ~(UVC_STREAM_FID | UVC_STREAM_EOF | strmh->odd_flags);
}

/* A readable header of a usual length, with no steady flag that never changed before. */
static int usual_header(const uvc_stream_handle_t *strmh, const uint8_t *p) {
  return usual_length(strmh, p) && !(odd_changes(strmh, p) & UVC_STEADY_FLAGS);
}

/* A usual header, or an unusual one that comes for the second time. */
static int known_header(const uvc_stream_handle_t *strmh, const uint8_t *p) {
  return usual_header(strmh, p) ||
      (p[0] == strmh->maybe_length && (p[1] & UVC_STEADY_FLAGS) == strmh->maybe_flags);
}

/* Whether a new picture can begin with this readable header: with a picture's first bytes
 * behind it, and with the other frame ID unless this camera doesn't change it. */
static int next_picture(const uvc_stream_handle_t *strmh, const uint8_t *p, size_t len) {
  return begins_picture(strmh, p, len, p[0]) == 1 &&
      (((p[1] ^ strmh->open_flags) & UVC_STREAM_FID) || !strmh->fid_toggles);
}

enum boundary { PAYLOAD_ENDED, PAYLOAD_GOES_ON, PAYLOAD_UNCLEAR };

/* After a full request: what the next completed one shows. The rest of a payload
 * has no header, but its first bytes can look like one by chance. So the payload has
 * ended only if everything fits, and if only a part does, that is unclear.
 *
 * After an EOF or with the other frame ID only a new picture can follow, and that
 * shows its first bytes, whatever the camera. With the same frame ID the picture goes
 * on in a payload of its own, and only the header can show that. A camera that states
 * different sizes gets the benefit of the doubt for it, see count_split(), but not once
 * it went past its size. The same goes for a header with nothing behind it: the last bytes
 * of a payload that went on can look like that. */
static enum boundary find_boundary(const uvc_stream_handle_t *strmh, const uint8_t *p, size_t len) {
  if (!len)
    return PAYLOAD_ENDED;

  uint8_t odd = len > 1 ? odd_changes(strmh, p) : 0xff;
  if (!readable_header(p, len)) /* A camera can also send a broken header. */
    return begins_picture(strmh, p, len, strmh->open_length) == 1 ||
        (!strmh->overruns && !(odd & UVC_STEADY_FLAGS)) ? PAYLOAD_UNCLEAR : PAYLOAD_GOES_ON;

  int other_fid = (p[1] ^ strmh->open_flags) & UVC_STREAM_FID;
  int usual = usual_header(strmh, p);
  int steady = !(odd & UVC_STEADY_FLAGS);
  int begins = begins_picture(strmh, p, len, p[0]);

  if (other_fid || (strmh->open_flags & UVC_STREAM_EOF)) {
    int bare = len == p[0] && !odd;
    if (usual && (next_picture(strmh, p, len) ||
                  (begins < 0 && strmh->overruns <= (bare ? UVC_ONE_SIZE : UVC_TWO_SIZES))))
      return PAYLOAD_ENDED;
    if (begins == 1 || (begins < 0 && steady))
      return PAYLOAD_UNCLEAR;
    return usual && !odd && (other_fid || !strmh->fid_toggles) ? PAYLOAD_UNCLEAR : PAYLOAD_GOES_ON;
  }
  if (strmh->overruns)
    return begins == 1 || usual ? PAYLOAD_UNCLEAR : PAYLOAD_GOES_ON;
  if (known_header(strmh, p) || (steady && strmh->splits))
    return PAYLOAD_ENDED;
  return begins == 1 || steady || usual_length(strmh, p) ? PAYLOAD_UNCLEAR : PAYLOAD_GOES_ON;
}

/* A camera can leave out the empty packet after a payload of whole packets. Then the
 * next payload follows in the same request, and nothing but its header shows it: a new
 * picture's, or one that is only a header. A picture has many packets, and some hold a
 * start code near their beginning. So only a header that this camera uses counts, or one
 * just as the standard has it: a camera may change to that at any time. */
static int holds_next_payload(const uvc_stream_handle_t *strmh, const uint8_t *p, size_t len) {
  for (size_t at = strmh->packet_size; at && at < len; at += strmh->packet_size) {
    const uint8_t *next = p + at;
    size_t left = len - at;

    if (!readable_header(next, left))
      continue;

    uint8_t odd = odd_changes(strmh, next);
    int used = used_length(strmh, next) && !(odd & UVC_STEADY_FLAGS);
    int standard = next[0] == 2 + header_fields(next[1]) &&
        (next[1] & (UVC_STREAM_EOH | UVC_STREAM_RES | UVC_STREAM_ERR)) == UVC_STREAM_EOH;
    if (left == next[0] ? used && !odd : (used || standard) && next_picture(strmh, next, left))
      return 1;
  }
  return 0;
}

/* The open payload has ended, and with it a picture that had its EOF. */
static void end_payload(uvc_stream_handle_t *strmh) {
  if (strmh->payload_open == UVC_PAYLOAD_OPEN && (strmh->open_flags & UVC_STREAM_EOF)) {
    finish_assembly(strmh);
    strmh->mid_picture = 0;
  }
  strmh->payload_open = UVC_PAYLOAD_CLOSED;
}

/* Where the open payload ends can't be known any more: its picture fails. */
static void lose_payload(uvc_stream_handle_t *strmh) {
  strmh->frame_had_errors |= strmh->payload_open == UVC_PAYLOAD_OPEN;
  end_payload(strmh);
  lose_position(strmh);
}

/* A payload with this header goes on with the picture of the last one. */
static int same_picture(const uvc_stream_handle_t *strmh, const uint8_t *p) {
  return !(strmh->open_flags & UVC_STREAM_EOF) && !((p[1] ^ strmh->open_flags) & UVC_STREAM_FID);
}

/* The picture goes on in a payload with this header, or the header is a part of the
 * picture and only looks like one. That happens by chance, but not twice in a row, and
 * the time stamp of the picture isn't repeated by chance either. Until one of the two
 * has shown that this camera splits its pictures, the picture isn't published. */
static void count_split(uvc_stream_handle_t *strmh, const uint8_t *p) {
  if ((p[1] & strmh->open_flags & UVC_STREAM_PTS) && DW_TO_UINT32(p + 2) == strmh->pts)
    strmh->splits = 2;
  else if (strmh->splits < 2)
    strmh->splits += known_header(strmh, p);
  strmh->split_unproven = strmh->splits < 2;
}

/* This request may hold the start of another payload, and what of it belongs to which
 * picture can't be told: the open one fails. After the next short request a picture
 * has to show its start. */
static void leave_payload(uvc_stream_handle_t *strmh, int filled) {
  strmh->frame_had_errors |= strmh->payload_open == UVC_PAYLOAD_OPEN;
  end_payload(strmh);
  strmh->bulk_unaligned = filled;
  strmh->unproven_starts = 1;
}

/* The last request was full. Takes this one if it belongs to the same payload,
 * or shows only that it has ended. Otherwise it begins a payload. */
static int continue_payload(uvc_stream_handle_t *strmh, struct libusb_transfer *transfer) {
  const uint8_t *p = transfer->buffer;
  size_t len = transfer->actual_length;
  int filled = transfer->actual_length >= transfer->length;
  enum boundary boundary;

  if (transfer->status != LIBUSB_TRANSFER_COMPLETED) {
    if (transfer->status == LIBUSB_TRANSFER_CANCELLED && !len)
      return 1; /* A stop. The next start looks for the rest. */
    lose_payload(strmh); /* Without bytes too, see receive_bulk(). */
    count_silence(strmh, transfer->status == LIBUSB_TRANSFER_OVERFLOW ?
                  (size_t)transfer->length : len);
    return 1;
  }

  boundary = find_boundary(strmh, p, len);
  switch (boundary) {
  case PAYLOAD_GOES_ON:
    if (strmh->splits) {
      /* A picture had a header at the last such place. One of the two was no header. */
      strmh->splits = 0;
      break;
    }
    if (strmh->payload_open == UVC_PAYLOAD_OPEN) { /* A failed one may have been none. */
      if (!strmh->overruns) /* What looked like a header before may have been none too. */
        forget_headers(strmh);
      strmh->overruns = UVC_WENT_PAST;
      strmh->split_signs = 0;
    }
    if (holds_next_payload(strmh, p, len))
      break;
    if (strmh->payload_open == UVC_PAYLOAD_OPEN) {
      if (!strmh->join_logged) {
        strmh->join_logged = 1;
        fprintf(stderr, "libuvc: the camera sends more in one payload than it states, joining the "
                "pieces: dwMaxPayloadTransferSize %u\n", strmh->cur_ctrl.dwMaxPayloadTransferSize);
      }
      strmh->silent_bytes += len;
      store_image(strmh, p, len);
    } else {
      count_silence(strmh, len);
    }
    if (!filled)
      end_payload(strmh);
    return 1;

  case PAYLOAD_UNCLEAR:
    /* Asking for more proof each time would lose every picture of a camera that does
     * split them here. So look out for the same header next time. If the camera went
     * past its size, forget that after four pictures in a row that looked split. Where
     * a new picture has to begin, its own header proves nothing about itself. */
    if (!readable_header(p, len) || !same_picture(strmh, p))
      break;
    if (!strmh->overruns) {
      strmh->maybe_length = p[0];
      strmh->maybe_flags = p[1] & UVC_STEADY_FLAGS;
    } else if (usual_header(strmh, p) && ++strmh->split_signs == 4) {
      strmh->overruns = UVC_TWO_SIZES;
      strmh->split_signs = 0;
      strmh->splits = 2;
    }
    break;

  case PAYLOAD_ENDED:
    if (len && strmh->payload_open == UVC_PAYLOAD_OPEN && same_picture(strmh, p))
      count_split(strmh, p);
    end_payload(strmh);
    return !len;
  }
  leave_payload(strmh, filled);
  count_silence(strmh, len);
  return 1;
}

/* A camera may first send the rest of a payload that the last stop, or a program
 * that died, cut off. Its first bytes can look like a header, so after a start
 * a payload must also begin a picture. Data too short to tell counts as such behind
 * the declared fields and at most one byte more, with the flags of the last payload.
 *
 * If it doesn't begin one, it is that rest or the start came in the middle of a
 * picture. It is dropped, returning 0, up to the next short request, and with it a
 * picture that was open. The payload after that can be the end of the same picture,
 * so it must show a picture's first bytes. If it doesn't, but has a header that this
 * camera uses, the picture it names fails, and no more proof is asked. Any other can be
 * a rest too, and its flags would name a picture by chance, so it is dropped as well. */
static int prove_start(uvc_stream_handle_t *strmh, const struct libusb_transfer *transfer,
                       enum unit_arrival *arrival) {
  const uint8_t *p = transfer->buffer;
  size_t len = transfer->actual_length;
  int readable = readable_header(p, len);
  int begins = readable ? begins_picture(strmh, p, len, p[0]) : 0;
  int asked = strmh->unproven_starts;

  strmh->unproven_starts = 0;
  if (begins == 1 || (begins && asked == 2 && p[0] <= 3 + header_fields(p[1]) &&
                      (len == p[0] || !strmh->open_length || !odd_changes(strmh, p)))) {
    /* A new picture with the frame ID of the last one: whole ones between them are
     * gone, or the end of the last one if that is still open. */
    if (begins == 1 && !((p[1] ^ strmh->open_flags) & UVC_STREAM_FID)) {
      if (strmh->got_bytes && same_picture(strmh, p))
        strmh->frame_had_errors = 1;
      else if (strmh->fid_toggles && !strmh->restarted && !strmh->got_bytes)
        ++strmh->seq;
    }
    if (len == p[0] && p[0] != strmh->open_length)
      strmh->unproven_starts = 2; /* An unusual header alone settles nothing. */
    return 1;
  }
  if (len > 1 && p[0] > 1) { /* A camera can also send the same broken header each time. */
    if (asked == 1 && known_header(strmh, p)) {
      if (readable)
        *arrival = UNIT_CUT;
      return 1;
    }
    strmh->maybe_length = p[0];
    strmh->maybe_flags = p[1] & UVC_STEADY_FLAGS;
  }
  UVC_DEBUG("dropping the rest of an old payload: %zu bytes", len);
  strmh->unproven_starts = 1;
  strmh->bulk_unaligned = transfer->actual_length >= transfer->length;
  if (strmh->got_bytes || strmh->fid_valid)
    lose_unnamed(strmh);
  else if (!strmh->restarted)
    ++strmh->seq; /* Not at a start: the client missed this picture. */
  count_silence(strmh, len);
  return 0;
}

/* The next payload has to show a start, unless even stronger proof is due. */
static void doubt_start(uvc_stream_handle_t *strmh) {
  if (!strmh->unproven_starts)
    strmh->unproven_starts = 2;
}

/* Each bulk request asks for the negotiated payload size, and the device
 * ends a payload with a short packet or at that size, so a request that
 * completes short on a payload start carries exactly one payload. A timeout or
 * a cancellation that received bytes cut that payload: its flags still name
 * the picture. One that received nothing lost nothing. Stall and overflow data
 * are not trusted. Once the next payload start is unknown, the rest of the cut
 * payload may follow, may share a request with the next payload, or may never
 * come, so nothing is parsed until a completed request ends short: that ends a
 * payload whatever came before.
 *
 * A full request leaves a question, because some cameras send more in one payload
 * than they state. For compressed pictures the payload stays open until the next
 * request answers it, every time: what a camera did before proves nothing about
 * the payload that is open. Raw pictures have a known size, and keep to that size.
 *
 * A request that failed on a payload start and reported no bytes leaves one too. A
 * host controller may not count those of a packet that it was still receiving, so
 * the next request has to show a start.
 *
 * And a camera whose payloads all fill their requests never ends one short. With
 * compressed pictures, the header it last used with a picture's first bytes behind it
 * also shows a payload start. Any other header may be one by chance. */
static void receive_bulk(uvc_stream_handle_t *strmh, struct libusb_transfer *transfer) {
  size_t len = transfer->actual_length;
  int filled = transfer->actual_length >= transfer->length;
  int overflow = transfer->status == LIBUSB_TRANSFER_OVERFLOW;
  int completed = transfer->status == LIBUSB_TRANSFER_COMPLETED;
  int cut = transfer->status == LIBUSB_TRANSFER_TIMED_OUT ||
            transfer->status == LIBUSB_TRANSFER_CANCELLED;
  enum unit_arrival arrival = cut ? UNIT_CUT : UNIT_COMPLETE;

  if (strmh->bulk_unaligned && completed && filled && is_compressed(strmh) &&
      readable_header(transfer->buffer, len) && transfer->buffer[0] == strmh->open_length &&
      !odd_changes(strmh, transfer->buffer) &&
      begins_picture(strmh, transfer->buffer, len, transfer->buffer[0]) == 1)
    strmh->bulk_unaligned = 0;

  if (strmh->bulk_unaligned) {
    if (completed && !filled)
      strmh->bulk_unaligned = 0;
    count_silence(strmh, overflow ? (size_t)transfer->length : len);
  } else if (strmh->payload_open && continue_payload(strmh, transfer)) {
    return;
  } else if (completed || cut) {
    if (len && is_compressed(strmh)) {
      const uint8_t *p = transfer->buffer;
      int readable = readable_header(p, len);
      int after_loss = strmh->unproven_starts || strmh->fail_next;

      if (strmh->unproven_starts && !cut && !prove_start(strmh, transfer, &arrival))
        return;
      /* One that had to show a start and didn't may be the rest of an old one. A cut one
       * matters only if it filled the request. */
      if (readable && (cut ? filled : arrival == UNIT_COMPLETE))
        begin_payload(strmh, p, len, after_loss);
      if (completed && holds_next_payload(strmh, p, len)) {
        receive_unit(strmh, transfer->buffer, len, UNIT_CUT);
        leave_payload(strmh, filled);
        return;
      }
      if (filled)
        strmh->payload_open = readable && arrival == UNIT_COMPLETE && !(p[1] & UVC_STREAM_ERR) ?
            UVC_PAYLOAD_OPEN : UVC_PAYLOAD_SKIPPED;
    }
    receive_unit(strmh, transfer->buffer, len, arrival);
    if (cut && len && !filled)
      lose_position(strmh);
    else if (!completed && !len)
      doubt_start(strmh);
  } else if (len || overflow) {
    lose_position(strmh);
    count_silence(strmh, overflow ? (size_t)transfer->length : len);
  } else {
    receive_unit(strmh, NULL, 0, UNIT_FAILED);
    doubt_start(strmh);
  }
}

/* Each isochronous packet is one payload, received in wire order so that a
 * failure counts before a later packet can end the picture. Only a packet
 * reported complete is whole: a timed-out or cancelled one with bytes was
 * cut short, and any other status, empty or not, is a loss. The device does
 * not wait, so a transfer that ended early also lost what followed. */
static void receive_iso(uvc_stream_handle_t *strmh, struct libusb_transfer *transfer) {
  int packet_id;

  for (packet_id = 0; packet_id < transfer->num_iso_packets; ++packet_id) {
    struct libusb_iso_packet_descriptor *pkt = transfer->iso_packet_desc + packet_id;
    enum unit_arrival arrival = UNIT_FAILED;

    if (pkt->status == LIBUSB_TRANSFER_COMPLETED)
      arrival = UNIT_COMPLETE;
    else if (pkt->actual_length && (pkt->status == LIBUSB_TRANSFER_TIMED_OUT ||
                                    pkt->status == LIBUSB_TRANSFER_CANCELLED))
      arrival = UNIT_CUT;
    else {
      UVC_DEBUG("bad packet (isochronous transfer); status: %d", pkt->status);
    }
    receive_unit(strmh, libusb_get_iso_packet_buffer_simple(transfer, packet_id),
                 pkt->actual_length, arrival);
  }
  if (transfer->status != LIBUSB_TRANSFER_COMPLETED)
    receive_unit(strmh, NULL, 0, UNIT_FAILED);
}

/* Why a stream did not start: libusb's reason for refusing its first request.
 * UVC_ERROR_IO alone would hide an unplugged camera or a full usbfs. */
static uvc_error_t start_error(int refusal) {
  switch (refusal) {
  case LIBUSB_ERROR_IO:        return UVC_ERROR_IO;
  case LIBUSB_ERROR_ACCESS:    return UVC_ERROR_ACCESS;
  case LIBUSB_ERROR_NO_DEVICE: return UVC_ERROR_NO_DEVICE;
  case LIBUSB_ERROR_BUSY:      return UVC_ERROR_BUSY;
  case LIBUSB_ERROR_NO_MEM:    return UVC_ERROR_NO_MEM;
  default:                     return UVC_ERROR_OTHER;
  }
}

/* Isochronous results are cleared before every submission: a packet the
 * backend never reports must read as failed, not as an earlier payload. */
static int submit_stream_transfer(struct libusb_transfer *transfer) {
  int packet_id;

  for (packet_id = 0; packet_id < transfer->num_iso_packets; ++packet_id) {
    transfer->iso_packet_desc[packet_id].status = LIBUSB_TRANSFER_ERROR;
    transfer->iso_packet_desc[packet_id].actual_length = 0;
  }
  return libusb_submit_transfer(transfer);
}

/* Frees a transfer that won't be submitted again, and wakes whoever waits for
 * a picture or for the slots to drain. Once the last one is gone no picture
 * can follow, so a stream that still runs is lost until it is started again.
 * A stop clears running under cb_mutex before it cancels anything, so the end
 * of its transfers is no loss. */
static void retire_transfer(uvc_stream_handle_t *strmh, struct libusb_transfer *transfer) {
  int i, found = 0, live = 0;

  pthread_mutex_lock(&strmh->cb_mutex);
  for (i = 0; i < LIBUVC_NUM_TRANSFER_BUFS; i++) {
    if (strmh->transfers[i] == transfer) {
      strmh->transfers[i] = NULL;
      found = 1;
    } else if (strmh->transfers[i]) {
      live = 1;
    }
  }
  if (found) {
    UVC_DEBUG("Freeing transfer %p", (void *) transfer);
    free(transfer->buffer);
    libusb_free_transfer(transfer);
  } else {
    UVC_DEBUG("transfer %p not found; not freeing!", (void *) transfer);
  }
  if (strmh->running && !live && !strmh->lost)
    report_loss(strmh);
  else
    pthread_cond_broadcast(&strmh->cb_cond);
  pthread_mutex_unlock(&strmh->cb_mutex);
}

/** @internal
 * @brief Stream transfer callback
 *
 * Processes stream, places frames into buffer, signals listeners
 * (such as user callback thread and any polling thread) on new frame
 *
 * @param transfer Active transfer
 */
void LIBUSB_CALL _uvc_stream_callback(struct libusb_transfer *transfer) {
  uvc_stream_handle_t *strmh = transfer->user_data;

  switch (transfer->status) {
  case LIBUSB_TRANSFER_COMPLETED:
  case LIBUSB_TRANSFER_TIMED_OUT:
  case LIBUSB_TRANSFER_STALL:
  case LIBUSB_TRANSFER_OVERFLOW:
    if (transfer->status != LIBUSB_TRANSFER_COMPLETED)
      UVC_DEBUG("retrying transfer, status = %d", transfer->status);
    if (transfer->num_iso_packets == 0) {
      ++strmh->requests;
      receive_bulk(strmh, transfer);
    } else
      receive_iso(strmh, transfer);
    break;
  case LIBUSB_TRANSFER_CANCELLED: 
  case LIBUSB_TRANSFER_ERROR:
  case LIBUSB_TRANSFER_NO_DEVICE:
    UVC_DEBUG("not retrying transfer, status = %d", transfer->status);
    if (transfer->num_iso_packets)
      receive_unit(strmh, NULL, 0, UNIT_FAILED); /* Its packets go with the slot. */
    else
      receive_bulk(strmh, transfer);
    retire_transfer(strmh, transfer);
    return;
  }

  /* Stop either cancels this new submission or prevents it. The slot keeps
   * the stream alive until retirement, which takes the mutex separately. */
  pthread_mutex_lock(&strmh->cb_mutex);
  /* Empty stalls make no progress towards the byte budget. Keep retrying
   * transient stalls, but report a persistent halt even on an idle camera. */
  if (!strmh->running || transfer->status != LIBUSB_TRANSFER_STALL)
    strmh->consecutive_stalls = 0;
  else if (!strmh->lost && ++strmh->consecutive_stalls == 8)
    report_loss(strmh);
  int submitted = strmh->running && submit_stream_transfer(transfer) == 0;
  pthread_mutex_unlock(&strmh->cb_mutex);
  if (!submitted)
    retire_transfer(strmh, transfer);
}

/** Begin streaming video from the camera into the callback function.
 * @ingroup streaming
 *
 * @param devh UVC device
 * @param ctrl Control block, processed using {uvc_probe_stream_ctrl} or
 *             {uvc_get_stream_ctrl_format_size}
 * @param cb   User callback function. See {uvc_frame_callback_t} for restrictions.
 * @param flags Zero or UVC_STREAM_NOTIFY_LOSS. The low bit is reserved.
 */
uvc_error_t uvc_start_streaming(
    uvc_device_handle_t *devh,
    uvc_stream_ctrl_t *ctrl,
    uvc_frame_callback_t *cb,
    void *user_ptr,
    uint8_t flags
) {
  uvc_error_t ret;
  uvc_stream_handle_t *strmh;

  ret = uvc_stream_open_ctrl(devh, &strmh, ctrl);
  if (ret != UVC_SUCCESS)
    return ret;

  ret = uvc_stream_start(strmh, cb, user_ptr, flags);
  if (ret != UVC_SUCCESS) {
    uvc_stream_close(strmh);
    return ret;
  }

  return UVC_SUCCESS;
}

/** Begin streaming video from the camera into the callback function.
 * @ingroup streaming
 *
 * @deprecated The stream type (bulk vs. isochronous) will be determined by the
 * type of interface associated with the uvc_stream_ctrl_t parameter, regardless
 * of whether the caller requests isochronous streaming. Please switch to
 * uvc_start_streaming().
 *
 * @param devh UVC device
 * @param ctrl Control block, processed using {uvc_probe_stream_ctrl} or
 *             {uvc_get_stream_ctrl_format_size}
 * @param cb   User callback function. See {uvc_frame_callback_t} for restrictions.
 */
uvc_error_t uvc_start_iso_streaming(
    uvc_device_handle_t *devh,
    uvc_stream_ctrl_t *ctrl,
    uvc_frame_callback_t *cb,
    void *user_ptr
) {
  return uvc_start_streaming(devh, ctrl, cb, user_ptr, 0);
}

static uvc_stream_handle_t *_uvc_get_stream_by_interface(uvc_device_handle_t *devh, int interface_idx) {
  uvc_stream_handle_t *strmh;

  DL_FOREACH(devh->streams, strmh) {
    if (strmh->stream_if->bInterfaceNumber == interface_idx)
      return strmh;
  }

  return NULL;
}

static uvc_streaming_interface_t *_uvc_get_stream_if(uvc_device_handle_t *devh, int interface_idx) {
  uvc_streaming_interface_t *stream_if;

  DL_FOREACH(devh->info->stream_ifs, stream_if) {
    if (stream_if->bInterfaceNumber == interface_idx)
      return stream_if;
  }
  
  return NULL;
}

/** @internal
 * Find an interface in a configuration descriptor by its number. Numbers can have
 * gaps, so a number is not a position in the array.
 */
static const struct libusb_interface *_uvc_find_usb_interface(
    const struct libusb_config_descriptor *config, int number) {
  int i;

  for (i = 0; i < config->bNumInterfaces; ++i) {
    const struct libusb_interface *interface = &config->interface[i];
    if (interface->altsetting
        && interface->altsetting[0].bInterfaceNumber == number)
      return interface;
  }

  return NULL;
}

/** Open a new video stream.
 * @ingroup streaming
 *
 * @param devh UVC device
 * @param ctrl Control block, processed using {uvc_probe_stream_ctrl} or
 *             {uvc_get_stream_ctrl_format_size}
 */
uvc_error_t uvc_stream_open_ctrl(uvc_device_handle_t *devh, uvc_stream_handle_t **strmhp, uvc_stream_ctrl_t *ctrl) {
  /* Chosen frame and format descriptors */
  uvc_stream_handle_t *strmh = NULL;
  uvc_streaming_interface_t *stream_if;
  uvc_error_t ret;
  uint32_t previous_claims;

  UVC_ENTER();
  *strmhp = NULL;

  if (_uvc_get_stream_by_interface(devh, ctrl->bInterfaceNumber) != NULL) {
    ret = UVC_ERROR_BUSY; /* Stream is already opened */
    goto fail;
  }

  stream_if = _uvc_get_stream_if(devh, ctrl->bInterfaceNumber);
  if (!stream_if) {
    ret = UVC_ERROR_INVALID_PARAM;
    goto fail;
  }

  strmh = calloc(1, sizeof(*strmh));
  if (!strmh) {
    ret = UVC_ERROR_NO_MEM;
    goto fail;
  }
  strmh->devh = devh;
  strmh->stream_if = stream_if;
  strmh->frame.library_owns_data = 1;

  ret = UVC_ERROR_NO_MEM;
  strmh->meta_outbuf = malloc(LIBUVC_XFER_META_BUF_SIZE);
  strmh->meta_holdbuf = malloc(LIBUVC_XFER_META_BUF_SIZE);
  if (!strmh->meta_outbuf || !strmh->meta_holdbuf)
    goto fail;
  if (pthread_mutex_init(&strmh->cb_mutex, NULL))
    goto fail;
  if (pthread_cond_init(&strmh->cb_cond, NULL)) {
    pthread_mutex_destroy(&strmh->cb_mutex);
    goto fail;
  }

  previous_claims = devh->claimed;
  ret = uvc_claim_if(devh, stream_if->bInterfaceNumber);
  if (ret == UVC_SUCCESS) {
    ret = uvc_stream_ctrl(strmh, ctrl);
    if (ret != UVC_SUCCESS && devh->claimed != previous_claims)
      uvc_release_if(devh, stream_if->bInterfaceNumber);
  }
  if (ret != UVC_SUCCESS) {
    pthread_cond_destroy(&strmh->cb_cond);
    pthread_mutex_destroy(&strmh->cb_mutex);
    goto fail;
  }

  DL_APPEND(devh->streams, strmh);

  *strmhp = strmh;

  UVC_EXIT(0);
  return UVC_SUCCESS;

fail:
  if (strmh) {
    free(strmh->meta_outbuf);
    free(strmh->meta_holdbuf);
    free(strmh);
  }
  UVC_EXIT(ret);
  return ret;
}

/** @brief Override the number of USB transfer buffers used for streaming.
 * @ingroup streaming
 *
 * The chosen count is latched by the next uvc_start_streaming()/
 * uvc_stream_start() on this device handle. More buffers absorb host-side
 * scheduling jitter at the cost of RAM.
 *
 * @param devh  UVC device handle
 * @param count Desired count. 0 restores the library default
 *              (LIBUVC_NUM_TRANSFER_BUFS); any other value is clamped to [2, 100].
 *
 * @return UVC_SUCCESS on success; UVC_ERROR_INVALID_PARAM if @p devh is NULL;
 *         UVC_ERROR_BUSY if a stream on @p devh is already running (the count is
 *         consumed only at stream start and cannot change mid-stream).
 */
uvc_error_t uvc_set_transfer_buffers(uvc_device_handle_t *devh, uint8_t count) {
  uvc_stream_handle_t *strmh;

  if (devh == NULL)
    return UVC_ERROR_INVALID_PARAM;

  for (strmh = devh->streams; strmh != NULL; strmh = strmh->next) {
    if (strmh->running)
      return UVC_ERROR_BUSY;
  }

  if (count != 0) {
    if (count < 2)
      count = 2;
    else if (count > 100)
      count = 100;
  }

  devh->transfer_buffer_count = count;
  return UVC_SUCCESS;
}

/* Chroma of half the picture's width and height, so both must be even. */
static int halves_chroma(enum uvc_frame_format format) {
  return format == UVC_FRAME_FORMAT_NV12 || format == UVC_FRAME_FORMAT_NV21 ||
         format == UVC_FRAME_FORMAT_I420 || format == UVC_FRAME_FORMAT_P010;
}

/** Begin streaming video from the stream into the callback function.
 * @ingroup streaming
 *
 * @param strmh UVC stream
 * @param cb   User callback function. See {uvc_frame_callback_t} for restrictions.
 * @param flags Zero or UVC_STREAM_NOTIFY_LOSS. The low bit is reserved.
 * @return UVC_ERROR_INVALID_MODE if, among others, NV12, NV21, I420 or P010 has an
 *         odd width or height, which leaves no layout for its chroma.
 *         If the first USB request is refused: UVC_ERROR_NO_DEVICE,
 *         UVC_ERROR_NO_MEM, UVC_ERROR_BUSY, UVC_ERROR_ACCESS or UVC_ERROR_IO for
 *         that cause, UVC_ERROR_OTHER for any other. Nothing is left running, so
 *         the stream can be started again.
 *         A bulk stream that was stopped sends its settings to the camera again. If
 *         that fails, the error is the one {uvc_stream_ctrl} gives, for example
 *         UVC_ERROR_PIPE if the camera refuses them, and the next start tries again.
 */
uvc_error_t uvc_stream_start(
    uvc_stream_handle_t *strmh,
    uvc_frame_callback_t *cb,
    void *user_ptr,
    uint8_t flags
) {
  /* USB interface we'll be using */
  const struct libusb_interface *interface;
  int interface_id;
  int alt_selected = 0;
  size_t packets_per_transfer = 0, endpoint_bytes_per_packet = 0;
  unsigned int timeout_ms = 5000;
  uvc_frame_desc_t *frame_desc;
  uvc_format_desc_t *format_desc;
  uvc_stream_ctrl_t *ctrl;
  uvc_error_t ret;
  /* Total amount of data per transfer */
  size_t total_transfer_size = 0;
  struct libusb_transfer *transfer;
  int transfer_id;
  int num_transfer_bufs = LIBUVC_NUM_TRANSFER_BUFS;

  ctrl = &strmh->cur_ctrl;

  UVC_ENTER();

  if (strmh->running || strmh->quarantined || stream_has_transfers(strmh)) {
    UVC_EXIT(UVC_ERROR_BUSY);
    return UVC_ERROR_BUSY;
  }

  if (!ctrl->dwMaxPayloadTransferSize || ctrl->dwMaxPayloadTransferSize > INT_MAX)
    return UVC_ERROR_INVALID_MODE;

  /* Stopping the host does not stop the camera. A bulk camera waits for
   * requests and goes on where it was, so drop the unfinished picture's bytes
   * but keep the position in the stream and every loss not yet paid. */
  strmh->fail_next |= strmh->loss_unplaced ||
      (strmh->frame_had_errors && !strmh->fid_valid && !strmh->got_bytes);
  strmh->loss_unplaced = 0;
  strmh->restarted = 1;
  uint8_t image_seen = strmh->image_seen; /* of the unfinished picture */
  reset_assembly(strmh);
  strmh->image_seen = image_seen;
  strmh->seq = 1;
  pthread_mutex_lock(&strmh->cb_mutex); /* Pollers read the held frame under it. */
  /* New settings can raise the limit, so earlier pictures say nothing about it. */
  strmh->oversized_pictures = 0;
  /* Restart clears a reported loss, not progress towards one. */
  if (strmh->lost) {
    strmh->silent_bytes = 0;
    strmh->consecutive_stalls = 0;
  }
  strmh->hold_seq = strmh->last_polled_seq = 0;
  strmh->hold_bytes = strmh->meta_hold_bytes = 0;
  strmh->queued.used = 0;
  strmh->hold_pts = strmh->hold_last_scr = 0;
  strmh->capture_time_finished = (struct timespec){0};
  strmh->lost = strmh->loss_unpolled = 0; /* A restart ends the loss. */
  pthread_mutex_unlock(&strmh->cb_mutex);

  if (strmh->devh->transfer_buffer_count != 0) {
    num_transfer_bufs = strmh->devh->transfer_buffer_count;
    if (num_transfer_bufs < 2)
      num_transfer_bufs = 2;
    if (num_transfer_bufs > LIBUVC_NUM_TRANSFER_BUFS)
      num_transfer_bufs = LIBUVC_NUM_TRANSFER_BUFS;
  }

  frame_desc = uvc_find_frame_desc_stream(strmh, ctrl->bFormatIndex, ctrl->bFrameIndex);
  if (!frame_desc) {
    ret = UVC_ERROR_INVALID_PARAM;
    goto fail;
  }
  format_desc = frame_desc->parent;

  strmh->frame_format = uvc_frame_format_for_guid(format_desc->guidFormat);
  if (strmh->frame_format == UVC_FRAME_FORMAT_UNKNOWN) {
    ret = UVC_ERROR_NOT_SUPPORTED;
    goto fail;
  }
  if (halves_chroma(strmh->frame_format) && ((frame_desc->wWidth | frame_desc->wHeight) & 1)) {
    ret = UVC_ERROR_INVALID_MODE; /* _uvc_populate_frame() would refuse every picture. */
    goto fail;
  }

  /* Four bytes per pixel is twice raw 4:2:2 video. This is a safety stop for a
   * picture that never ends, not a size to expect. */
  uint64_t ceiling = (uint64_t)4 * frame_desc->wWidth * frame_desc->wHeight;
  if (ceiling > LIBUVC_PICTURE_CEILING)
    ceiling = LIBUVC_PICTURE_CEILING;
  if (ceiling < ctrl->dwMaxVideoFrameSize)
    ceiling = ctrl->dwMaxVideoFrameSize;
  strmh->picture_ceiling = (size_t)ceiling;

  // Get the interface that provides the chosen format and frame configuration
  interface_id = strmh->stream_if->bInterfaceNumber;
  interface = _uvc_find_usb_interface(strmh->devh->info->config, interface_id);
  if (!interface) {
    ret = UVC_ERROR_INVALID_PARAM;
    goto fail;
  }

  /* A VS interface uses isochronous transfers iff it has multiple altsettings.
   * (UVC 1.5: 2.4.3. VideoStreaming Interface) */
  if (interface->num_altsetting > 1) {
    /* For isochronous streaming, we choose an appropriate altsetting for the endpoint
     * and set up several transfers */
    const struct libusb_interface_descriptor *altsetting = 0;
    const struct libusb_endpoint_descriptor *endpoint = 0;
    /* The greatest number of bytes that the device might provide, per packet, in this
     * configuration */
    size_t config_bytes_per_packet;
    /* Index of the altsetting */
    int alt_idx, ep_idx;
    /* Number of attempts to select the altsetting */
    int attempts;
    
    config_bytes_per_packet = strmh->cur_ctrl.dwMaxPayloadTransferSize;

    /* Go through the altsettings and find one whose packets are at least
     * as big as our format's maximum per-packet usage. Assume that the
     * packet sizes are increasing. */
    for (alt_idx = 0; alt_idx < interface->num_altsetting; alt_idx++) {
      altsetting = interface->altsetting + alt_idx;
      endpoint_bytes_per_packet = 0;

      /* Only the endpoint with the number specified in the VS header may size
       * the packets: others have companions and packet sizes of their own. The
       * array can be NULL, see uvc_scan_streaming(). */
      for (ep_idx = 0; altsetting->endpoint && ep_idx < altsetting->bNumEndpoints; ep_idx++) {
        endpoint = altsetting->endpoint + ep_idx;
        if (endpoint->bEndpointAddress != format_desc->parent->bEndpointAddress)
          continue;

        struct libusb_ss_endpoint_companion_descriptor *ep_comp = 0;
        if (libusb_get_ss_endpoint_companion_descriptor(NULL, endpoint, &ep_comp) ==
            LIBUSB_ERROR_NO_MEM) {
          /* Not a missing one: the endpoint alone gives too small a packet. */
          ret = UVC_ERROR_NO_MEM;
          goto fail;
        }
        if (ep_comp)
        {
          endpoint_bytes_per_packet = ep_comp->wBytesPerInterval;
          libusb_free_ss_endpoint_companion_descriptor(ep_comp);
        }
        else
        {
          endpoint_bytes_per_packet = endpoint->wMaxPacketSize;
          // wMaxPacketSize: [unused:2 (multiplier-1):3 size:11]
          endpoint_bytes_per_packet = (endpoint_bytes_per_packet & 0x07ff) *
            (((endpoint_bytes_per_packet >> 11) & 3) + 1);
        }
        break;
      }

      if (endpoint_bytes_per_packet >= config_bytes_per_packet) {
        /* Transfers will be at most one frame long: Divide the maximum frame size
         * by the size of the endpoint and round up */
        packets_per_transfer = 1 + (ctrl->dwMaxVideoFrameSize - 1) / endpoint_bytes_per_packet;

        /* But keep a reasonable limit: Otherwise we start dropping data */
        if (packets_per_transfer > LIBUVC_PACKETS_PER_TRANSFER_MAX)
          packets_per_transfer = LIBUVC_PACKETS_PER_TRANSFER_MAX;
        
        total_transfer_size = packets_per_transfer * endpoint_bytes_per_packet;
        break;
      }
    }

    /* If we searched through all the altsettings and found nothing usable */
    if (alt_idx == interface->num_altsetting) {
      ret = UVC_ERROR_INVALID_MODE;
      goto fail;
    }

    /* Select the altsetting, retrying on transient failure (up to 3 attempts) */
    attempts = 0;
    do {
      attempts++;
      ret = libusb_set_interface_alt_setting(strmh->devh->usb_devh,
                                             altsetting->bInterfaceNumber,
                                             altsetting->bAlternateSetting);
      if (ret != UVC_SUCCESS && attempts < 3) {
        UVC_DEBUG("libusb_set_interface_alt_setting failed (attempt %d of 3), retrying", attempts);
      }
    } while (ret != UVC_SUCCESS && attempts < 3);
    if (ret != UVC_SUCCESS) {
      /* A silent camera can give OTHER, not TIMEOUT. Check video at release. */
      strmh->devh->unanswered = 1;
      UVC_DEBUG("libusb_set_interface_alt_setting failed");
      goto fail;
    }

    alt_selected = 1;
    /* An isochronous camera did not wait: the next picture may have begun
     * during the pause. It begins once the interface is selected, even if
     * the rest of this start fails. */
    strmh->fail_next |= strmh->streamed;
    strmh->streamed = 1;
    strmh->mid_picture = strmh->image_seen = 0;
  } else {
    const struct libusb_interface_descriptor *bulk = interface->altsetting;
    uint8_t address = strmh->stream_if->bEndpointAddress;
    int i, num_endpoints = bulk->endpoint ? bulk->bNumEndpoints : 0;
    for (i = 0; i < num_endpoints; ++i) {
      const struct libusb_endpoint_descriptor *ep = &bulk->endpoint[i];
      if (ep->bEndpointAddress == address && (address & LIBUSB_ENDPOINT_IN) &&
          (ep->bmAttributes & LIBUSB_TRANSFER_TYPE_MASK) == LIBUSB_TRANSFER_TYPE_BULK)
        break;
    }
    if (i == num_endpoints) {
      ret = UVC_ERROR_INVALID_MODE;
      goto fail;
    }
    /* Clearing the halt can end the stream on the camera's side too. Only a
     * commit starts it again. Linux's uvcvideo sends one at every start. */
    if (strmh->commit_next) {
      ret = uvc_query_stream_ctrl(strmh->devh, ctrl, 0, UVC_SET_CUR);
      if (ret != UVC_SUCCESS)
        goto fail;
      strmh->commit_next = 0;
    }
    total_transfer_size = ctrl->dwMaxPayloadTransferSize;

    if (is_compressed(strmh)) {
      /* A payload that goes on overflows a request that ends inside a packet. */
      size_t packet = strmh->packet_size = bulk->endpoint[i].wMaxPacketSize & 0x07ff;
      size_t past = packet ? total_transfer_size % packet : 0;
      if (past && total_transfer_size <= INT_MAX - (packet - past))
        total_transfer_size += packet - past;
      /* Its requests wait as long as the camera takes. The time limit counts from
       * the submission, so with many requests it would cut a slow camera's
       * payloads, and what a cancelled request had received can be lost. */
      timeout_ms = 0;
    }
    if (strmh->payload_open)
      strmh->unproven_starts = 3; /* Its rest may come first. */
    strmh->payload_open = UVC_PAYLOAD_CLOSED;
    /* A position known to be lost is found again in its own way. */
    if (!strmh->bulk_unaligned)
      doubt_start(strmh);
  }

  ret = UVC_ERROR_NO_MEM;
  for (transfer_id = 0; transfer_id < num_transfer_bufs; ++transfer_id) {
    transfer = libusb_alloc_transfer(packets_per_transfer);
    if (!transfer)
      goto fail;
    uint8_t *buffer = malloc(total_transfer_size);
    if (!buffer) {
      libusb_free_transfer(transfer);
      goto fail;
    }
    strmh->transfers[transfer_id] = transfer;
    if (packets_per_transfer) {
      libusb_fill_iso_transfer(transfer, strmh->devh->usb_devh,
          format_desc->parent->bEndpointAddress, buffer, total_transfer_size,
          packets_per_transfer, _uvc_stream_callback, strmh, timeout_ms);
      libusb_set_iso_packet_lengths(transfer, endpoint_bytes_per_packet);
    } else {
      libusb_fill_bulk_transfer(transfer, strmh->devh->usb_devh,
          format_desc->parent->bEndpointAddress, buffer, total_transfer_size,
          _uvc_stream_callback, strmh, timeout_ms);
    }
  }

  /* Do not let the user thread observe a start with no submitted transfer. */
  pthread_mutex_lock(&strmh->cb_mutex);
  if (cb && pthread_create(&strmh->cb_thread, NULL, _uvc_user_caller, strmh)) {
    pthread_mutex_unlock(&strmh->cb_mutex);
    ret = UVC_ERROR_OTHER;
    goto fail;
  }
  strmh->user_cb = cb;
  strmh->user_ptr = user_ptr;
  strmh->notify_loss = flags & UVC_STREAM_NOTIFY_LOSS;
  strmh->running = 1;

  for (transfer_id = 0; transfer_id < num_transfer_bufs;
      transfer_id++) {
    ret = submit_stream_transfer(strmh->transfers[transfer_id]);
    if (ret != UVC_SUCCESS) {
      UVC_DEBUG("libusb_submit_transfer failed: %d",ret);
      break;
    }
  }

  /* The submitted prefix belongs to completion, even on partial success. */
  if (transfer_id == 0) {
    strmh->running = 0;
    pthread_mutex_unlock(&strmh->cb_mutex);
    if (cb)
      pthread_join(strmh->cb_thread, NULL);
    ret = start_error(ret);
    goto fail;
  }
  ret = UVC_SUCCESS;
  goto release_unsubmitted;
fail:
  if (alt_selected)
    libusb_set_interface_alt_setting(strmh->devh->usb_devh, interface_id, 0);
  pthread_mutex_lock(&strmh->cb_mutex);
  strmh->user_cb = NULL;
  strmh->user_ptr = NULL;
  transfer_id = 0;
release_unsubmitted:
  /* cb_mutex is held: no completion may count an unsubmitted slot as live. */
  for (; transfer_id < num_transfer_bufs; ++transfer_id) {
    transfer = strmh->transfers[transfer_id];
    if (transfer) {
      free(transfer->buffer);
      libusb_free_transfer(transfer);
      strmh->transfers[transfer_id] = NULL;
    }
  }
  pthread_mutex_unlock(&strmh->cb_mutex);
  UVC_EXIT(ret);
  return ret;
}

/** Begin streaming video from the stream into the callback function.
 * @ingroup streaming
 *
 * @deprecated The stream type (bulk vs. isochronous) will be determined by the
 * type of interface associated with the uvc_stream_ctrl_t parameter, regardless
 * of whether the caller requests isochronous streaming. Please switch to
 * uvc_stream_start().
 *
 * @param strmh UVC stream
 * @param cb   User callback function. See {uvc_frame_callback_t} for restrictions.
 */
uvc_error_t uvc_stream_start_iso(
    uvc_stream_handle_t *strmh,
    uvc_frame_callback_t *cb,
    void *user_ptr
) {
  return uvc_stream_start(strmh, cb, user_ptr, 0);
}

/** @internal
 * @brief User callback runner thread
 * @note There should be at most one of these per currently streaming device
 * @param arg Device handle
 */
void *_uvc_user_caller(void *arg) {
  uvc_stream_handle_t *strmh = (uvc_stream_handle_t *) arg;

  uint32_t last_seq = 0;

  do {
    pthread_mutex_lock(&strmh->cb_mutex);

    while (strmh->running && last_seq == strmh->hold_seq &&
           !(strmh->notify_loss && strmh->loss_unpolled)) {
      pthread_cond_wait(&strmh->cb_cond, &strmh->cb_mutex);
    }

    if (!strmh->running) {
      pthread_mutex_unlock(&strmh->cb_mutex);
      break;
    }
    
    if (strmh->notify_loss && strmh->loss_unpolled) {
      strmh->loss_unpolled = 0;
      pthread_mutex_unlock(&strmh->cb_mutex);
      strmh->user_cb(NULL, strmh->user_ptr);
      continue;
    }
    last_seq = strmh->hold_seq;
    uvc_error_t result = _uvc_populate_frame(strmh);
    take_picture(strmh);

    pthread_mutex_unlock(&strmh->cb_mutex);
    
    if (result == UVC_SUCCESS)
      strmh->user_cb(&strmh->frame, strmh->user_ptr);
  } while(1);

  return NULL; // return value ignored
}

/** @internal
 * @brief Populate the fields of a frame to be handed to user code
 * must be called with stream cb lock held!
 */
uvc_error_t _uvc_populate_frame(uvc_stream_handle_t *strmh) {
  uvc_frame_t *frame = &strmh->frame;
  uvc_frame_desc_t *desc = uvc_find_frame_desc_stream(strmh,
      strmh->cur_ctrl.bFormatIndex, strmh->cur_ctrl.bFrameIndex);
  size_t bytes = strmh->hold_bytes, meta = strmh->meta_hold_bytes;
  size_t limit = strmh->cur_ctrl.dwMaxVideoFrameSize;
  if (limit < strmh->hold_size)
    limit = strmh->hold_size;
  if (!desc || bytes > limit ||
      meta > LIBUVC_XFER_META_BUF_SIZE)
    return UVC_ERROR_INVALID_MODE;

  size_t step;
  switch (strmh->frame_format) {
  case UVC_FRAME_FORMAT_RGB:
  case UVC_FRAME_FORMAT_BGR:
    step = desc->wWidth * 3u;
    break;
  case UVC_FRAME_FORMAT_YUYV:
  case UVC_FRAME_FORMAT_UYVY:
  case UVC_FRAME_FORMAT_GRAY16:
  case UVC_FRAME_FORMAT_P010:
    step = desc->wWidth * 2u;
    break;
  case UVC_FRAME_FORMAT_NV12:
  case UVC_FRAME_FORMAT_NV21:
  case UVC_FRAME_FORMAT_I420:
  case UVC_FRAME_FORMAT_GRAY8:
  case UVC_FRAME_FORMAT_BY8:
  case UVC_FRAME_FORMAT_BA81:
  case UVC_FRAME_FORMAT_SGRBG8:
  case UVC_FRAME_FORMAT_SGBRG8:
  case UVC_FRAME_FORMAT_SRGGB8:
  case UVC_FRAME_FORMAT_SBGGR8:
    step = desc->wWidth;
    break;
  default:
    step = 0; /* Compressed frames have no minimum byte count. */
    break;
  }

  uint64_t minimum = (uint64_t)step * desc->wHeight;
  if (halves_chroma(strmh->frame_format)) {
    if ((desc->wWidth | desc->wHeight) & 1)
      return UVC_ERROR_INVALID_MODE;
    minimum += minimum / 2; /* One interleaved chroma plane, or two half-size ones. */
  }
  if (minimum > SIZE_MAX)
    return UVC_ERROR_NO_MEM;
  size_t size = bytes < minimum ? (size_t)minimum : bytes;

  /* Published lengths are conservative lower bounds, not retained capacities.
   * If both buffers grow, keep the original image until metadata succeeds. */
  int grow_image = size > frame->data_bytes;
  int grow_meta = meta > frame->metadata_bytes;
  if (!frame->library_owns_data && (grow_image || grow_meta))
    return UVC_ERROR_NO_MEM;
  void *data = frame->data;
  void *metadata = frame->metadata;
  if (grow_image) {
    data = grow_meta ? malloc(size) : realloc(data, size);
    if (!data)
      return UVC_ERROR_NO_MEM;
  }
  if (grow_meta) {
    metadata = realloc(metadata, meta);
    if (!metadata) {
      if (grow_image)
        free(data);
      return UVC_ERROR_NO_MEM;
    }
    if (grow_image)
      free(frame->data);
  }
  if (bytes)
    memcpy(data, strmh->holdbuf, bytes);
  if (size > bytes)
    memset((uint8_t *)data + bytes, 0, size - bytes);
  if (meta)
    memcpy(metadata, strmh->meta_holdbuf, meta);

  frame->data = data;
  frame->metadata = metadata;
  frame->data_bytes = size;
  frame->metadata_bytes = meta;
  frame->frame_format = strmh->frame_format;
  frame->width = desc->wWidth;
  frame->height = desc->wHeight;
  frame->step = step;
  frame->source = strmh->devh;
  frame->sequence = strmh->hold_seq;
  frame->capture_time_finished = strmh->capture_time_finished;
  return UVC_SUCCESS;
}

/** Poll for a frame
 * @ingroup streaming
 *
 * @param devh UVC device
 * @param[out] frame Location to store pointer to captured frame (NULL on error)
 * @param timeout_us >0: Wait at most N microseconds; 0: Wait indefinitely; -1: return immediately
 * @return UVC_ERROR_IO without waiting if no new frame is held and the stream
 *         is lost, or was since the last poll: close and reopen it.
 */
uvc_error_t uvc_stream_get_frame(uvc_stream_handle_t *strmh,
			  uvc_frame_t **frame,
			  int32_t timeout_us) {
  time_t add_secs;
  time_t add_nsecs;
  struct timespec ts;
  uvc_error_t result = UVC_SUCCESS;

  *frame = NULL;
  pthread_mutex_lock(&strmh->cb_mutex);
  if (!strmh->running || strmh->user_cb) {
    result = strmh->running ? UVC_ERROR_CALLBACK_EXISTS : UVC_ERROR_INVALID_PARAM;
    pthread_mutex_unlock(&strmh->cb_mutex);
    return result;
  }

  /* Sequence zero follows UINT32_MAX. Only equality means no new frame. */
  if (strmh->last_polled_seq == strmh->hold_seq && !strmh->lost && !strmh->loss_unpolled &&
      timeout_us != -1) {
    if (timeout_us == 0) {
      pthread_cond_wait(&strmh->cb_cond, &strmh->cb_mutex);
    } else {
      add_secs = timeout_us / 1000000;
      add_nsecs = (timeout_us % 1000000) * 1000;
      ts.tv_sec = 0;
      ts.tv_nsec = 0;

#if _POSIX_TIMERS > 0
      clock_gettime(CLOCK_REALTIME, &ts);
#else
      struct timeval tv;
      gettimeofday(&tv, NULL);
      ts.tv_sec = tv.tv_sec;
      ts.tv_nsec = tv.tv_usec * 1000;
#endif

      ts.tv_sec += add_secs;
      ts.tv_nsec += add_nsecs;

      /* pthread_cond_timedwait FAILS with EINVAL if ts.tv_nsec > 1000000000 (1 billion)
       * Since we are just adding values to the timespec, we have to increment the seconds if nanoseconds is greater than 1 billion,
       * and then re-adjust the nanoseconds in the correct range.
       * */
      ts.tv_sec += ts.tv_nsec / 1000000000;
      ts.tv_nsec = ts.tv_nsec % 1000000000;

      int err = pthread_cond_timedwait(&strmh->cb_cond, &strmh->cb_mutex, &ts);

      //TODO: How should we handle EINVAL?
      if (err) {
        pthread_mutex_unlock(&strmh->cb_mutex);
        return err == ETIMEDOUT ? UVC_ERROR_TIMEOUT : UVC_ERROR_OTHER;
      }
    }
  }

  if (strmh->last_polled_seq != strmh->hold_seq) {
    result = _uvc_populate_frame(strmh);
    strmh->last_polled_seq = strmh->hold_seq;
    take_picture(strmh);
    if (result == UVC_SUCCESS)
      *frame = &strmh->frame;
  } else if (strmh->lost || strmh->loss_unpolled) {
    strmh->loss_unpolled = 0;
    result = UVC_ERROR_IO;
  }

  pthread_mutex_unlock(&strmh->cb_mutex);

  return result;
}

/** @brief Stop streaming video
 * @ingroup streaming
 *
 * Closes all streams, ends threads and cancels pollers
 *
 * @param devh UVC device
 */
void uvc_stop_streaming(uvc_device_handle_t *devh) {
  uvc_stream_handle_t *strmh, *strmh_tmp;

  DL_FOREACH_SAFE(devh->streams, strmh, strmh_tmp) {
    uvc_stream_close(strmh);
  }
}

/** @brief Stop stream.
 * @ingroup streaming
 *
 * Stops stream, ends threads and cancels pollers
 *
 * @note If you passed your own USB context to uvc_init(), this may handle its
 * events, so callbacks of that context can run on the calling thread.
 *
 * @param devh UVC device
 */
uvc_error_t uvc_stream_stop(uvc_stream_handle_t *strmh) {
  int i;
  uvc_error_t ret = UVC_SUCCESS;
  int timeout_attempts = 0;
  struct timespec ts;

  pthread_mutex_lock(&strmh->cb_mutex);
  if (!strmh->running) {
    pthread_mutex_unlock(&strmh->cb_mutex);
    return UVC_ERROR_INVALID_PARAM;
  }
  strmh->running = 0;

  /* Attempt to cancel any running transfers, we can't free them just yet because they aren't
   *   necessarily completed but they will be free'd in _uvc_stream_callback().
   */
  for(i=0; i < LIBUVC_NUM_TRANSFER_BUFS; i++) {
    if(strmh->transfers[i] != NULL)
      libusb_cancel_transfer(strmh->transfers[i]);
  }

  /* Wait for transfers to complete/cancel */
  do {
    for(i=0; i < LIBUVC_NUM_TRANSFER_BUFS; i++) {
      if(strmh->transfers[i] != NULL)
        break;
    }
    if(i == LIBUVC_NUM_TRANSFER_BUFS )
      break;

    /* Bounded wait (mirrors uvc_stream_get_frame's timedwait): a dead device's
     * cancelled transfers can fail to complete, so a plain pthread_cond_wait
     * here hangs the caller forever. Wait at most LIBUVC_STREAM_STOP_TIMEOUT_SECS
     * per iteration; give up after LIBUVC_STREAM_STOP_TIMEOUT_ATTEMPTS timeouts.
     * The stream is already marked stopped (running=0 above) so uvc_stream_close
     * can proceed, and in-flight transfers are still left for _uvc_stream_callback
     * to free (never freed here). */
    ts.tv_sec = 0;
    ts.tv_nsec = 0;

#if _POSIX_TIMERS > 0
    clock_gettime(CLOCK_REALTIME, &ts);
#else
    {
      struct timeval tv;
      gettimeofday(&tv, NULL);
      ts.tv_sec = tv.tv_sec;
      ts.tv_nsec = tv.tv_usec * 1000;
    }
#endif

    ts.tv_sec += LIBUVC_STREAM_STOP_TIMEOUT_SECS;

    if (pthread_cond_timedwait(&strmh->cb_cond, &strmh->cb_mutex, &ts) == ETIMEDOUT) {
      if (++timeout_attempts >= LIBUVC_STREAM_STOP_TIMEOUT_ATTEMPTS) {
        ret = UVC_ERROR_TIMEOUT;
        break;
      }
    }
  } while(1);
  // Kick the user thread awake
  pthread_cond_broadcast(&strmh->cb_cond);
  pthread_mutex_unlock(&strmh->cb_mutex);

  if (strmh->user_cb) {
    /* wait for the thread to stop (triggered by
     * LIBUSB_TRANSFER_CANCELLED transfer) */
    pthread_join(strmh->cb_thread, NULL);
  }

  /* UVC has no way to tell a bulk camera that its stream stopped. Clear the
   * endpoint's halt, as Linux's uvcvideo and Windows do. Without it, a camera was
   * seen to fail every request of the next start. libusb wants no transfer in
   * flight, so a stop that timed out leaves it out. The stream has ended either way, so a
   * camera that refuses the request or is gone doesn't fail the stop. It may
   * still be streaming and refuse a commit, so the next start sends none. An
   * isochronous camera is told by altsetting 0 when its interface is released. */
  if (ret == UVC_SUCCESS) {
    const struct libusb_interface *interface = _uvc_find_usb_interface(
        strmh->devh->info->config, strmh->stream_if->bInterfaceNumber);
    strmh->devh->stream_stopped = 1;
    if (interface && interface->num_altsetting == 1) {
      uint8_t endpoint = strmh->stream_if->bEndpointAddress;
      /* libusb_clear_halt() waits for the camera as long as the system does, 5 s on
       * Linux, and takes no limit. So the same request goes out with one first. The call
       * is still needed after it: it also resets the host's side of the endpoint. */
      int cleared = libusb_control_transfer(strmh->devh->usb_devh,
          LIBUSB_ENDPOINT_OUT | LIBUSB_REQUEST_TYPE_STANDARD | LIBUSB_RECIPIENT_ENDPOINT,
          LIBUSB_REQUEST_CLEAR_FEATURE, 0 /* ENDPOINT_HALT */, endpoint, NULL, 0,
          LIBUVC_ANSWER_TIMEOUT_MS);
      strmh->devh->unanswered = cleared == LIBUSB_ERROR_TIMEOUT;
      if (!strmh->devh->unanswered)
        cleared = libusb_clear_halt(strmh->devh->usb_devh, endpoint);
      if (cleared != LIBUSB_SUCCESS)
        UVC_DEBUG("clearing the endpoint's halt failed: %d", cleared);
      else
        strmh->commit_next = 1;
    }
  }

  return ret;
}

/** @brief Close stream.
 * @ingroup streaming
 *
 * Closes stream, frees handle and all streaming resources.
 *
 * @param strmh UVC stream handle
 */
void uvc_stream_close(uvc_stream_handle_t *strmh) {
  int transfers_pending;

  if (strmh->running)
    uvc_stream_stop(strmh);

  /* A5's bounded wait in uvc_stream_stop() can return while a cancelled transfer
   * never completed (a dead/unplugged device whose event thread is wedged): the
   * transfer slot stays non-NULL and libusb still holds this handle via the
   * pending transfer's user_data. Freeing strmh here would then let a late
   * _uvc_stream_callback() dereference freed memory, lock a destroyed cb_mutex,
   * broadcast a destroyed cb_cond and write into a freed transfers[] / buffers --
   * a use-after-free in the exact dead-device path A5 is meant to survive. Scan
   * the transfer slots under cb_mutex (so the check races cleanly with the
   * callback's own writes to those slots) to decide whether any late callback can
   * still reference this handle. */
  transfers_pending = stream_has_transfers(strmh);

  /* Unlink from the device's stream list in either case: _uvc_stream_callback()
   * reaches this handle only through transfer->user_data, never by walking
   * devh->streams, so removing the node is safe even while a late callback may
   * still fire -- and it keeps uvc_close()'s teardown (which re-runs
   * uvc_stop_streaming() over devh->streams) from re-visiting a quarantined
   * handle. */
  DL_DELETE(strmh->devh->streams, strmh);

  if (transfers_pending) {
    /* Quarantine instead of free: intentionally leak this handle rather than
     * risk the use-after-free above. This is a small, rare, bounded leak that
     * happens only on a genuinely dead device whose cancelled transfers never
     * completed; the alternative -- freeing memory libusb still references -- is
     * a security-class UAF. The leaked handle's mutex, cond and buffers stay
     * valid so a late completion lands on live memory.
     *
     * Keeping strmh alive is necessary but NOT sufficient. A late completion can
     * arrive as LIBUSB_TRANSFER_COMPLETED (real data still lands after
     * libusb_cancel_transfer -- cancellation is asynchronous), which re-enters
     * _uvc_process_payload() and dereferences strmh->devh->is_isight BEFORE it
     * checks strmh->running. strmh->devh is a SEPARATE object (uvc_device_handle)
     * that uvc_close() would still free via uvc_free_devh(). Flag the device
     * handle so uvc_close() quarantines it too and that late deref lands on live
     * memory. */
    strmh->quarantined = 1;
    strmh->devh->has_quarantined_stream = 1;
    UVC_DEBUG("stream stop timed out with transfers still in flight; "
              "quarantining stream handle %p (intentional bounded leak) to avoid "
              "a use-after-free on a late transfer completion", (void *) strmh);
    return;
  }

  if (!strmh->devh->closing)
    uvc_release_if(strmh->devh, strmh->stream_if->bInterfaceNumber);

  if (strmh->frame.library_owns_data) {
    free(strmh->frame.data);
    free(strmh->frame.metadata);
  }

  free(strmh->outbuf);
  free(strmh->holdbuf);
  free(strmh->queued.image);

  free(strmh->meta_outbuf);
  free(strmh->meta_holdbuf);
  free(strmh->queued.meta);

  pthread_cond_destroy(&strmh->cb_cond);
  pthread_mutex_destroy(&strmh->cb_mutex);

  free(strmh);
}
