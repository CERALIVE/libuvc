# Streaming

[Back to the README](../README.md)

To receive video, you choose a mode (format, size and frame rate), start the stream and
stop it when you're done. This page covers those steps. [Frames](frames.md) explains what
arrives in between.

## Check that the camera answers

A camera can be plugged in and still hang, so that it answers no video request. Opening it works, but
each request that sets up a stream then waits five seconds. This step is optional, and finds such a camera
sooner:

```c
uvc_error_t res = uvc_check_response(camera, 2000); /* milliseconds */
if (res == UVC_ERROR_TIMEOUT) {
  /* It is plugged in but doesn't answer. Close it, and try again later. */
}
```

- Call it right after `uvc_open()`. It asks the camera for its last error code, which changes nothing in
  it. This is a video request on purpose: a camera whose video part hangs can still answer the requests
  that every USB device knows.
- You choose how long to wait. USB gives a device half a second to begin this answer, but a camera that
  is slower can still work, so leave it more. 0 waits without a limit.
- A camera that refuses the question has answered, so the result is `UVC_SUCCESS`. Only silence is
  `UVC_ERROR_TIMEOUT`. A camera that ignores just this request, instead of refusing it, would look
  silent too. None is known.
- If no answer came, `uvc_close()` asks once more, for half a second at most. If there is still none, it
  leaves out the requests that would wait five seconds each. See
  [USB recovery](usb-recovery.md#it-answers-nothing-but-its-transfers-end).
- Don't call it while another thread sets up, starts, stops or closes the same camera.

Upstream libuvc and older versions of this fork don't have this function.

## Choose a mode

`uvc_get_stream_ctrl_format_size()` takes a format, a size and a frame rate, looks for a
match in the list of modes that the camera publishes, and asks the camera for it:

```c
uvc_stream_ctrl_t mode;
uvc_error_t res = uvc_get_stream_ctrl_format_size(
    camera, &mode, UVC_FRAME_FORMAT_H265, 1920, 1080, 30);
```

| Result | Meaning |
|---|---|
| `UVC_SUCCESS` | The library saw no disagreement. `mode` holds the camera's answer, or your request if the answer was empty |
| `UVC_ERROR_INVALID_MODE` | No mode matches, or the camera answered with a different format or size |
| `UVC_ERROR_INVALID_PARAM` | The camera describes its rates in a way that can't serve this one |
| `UVC_ERROR_TIMEOUT` | The camera is plugged in but didn't answer in time |
| Another error, such as `UVC_ERROR_BUSY` | The camera couldn't be claimed, for example because another program holds it, or a USB request failed |

Success isn't a confirmation from the camera. If the camera sends an empty answer, the library keeps
what it proposed. It also asks for the camera's maximum values first, but that is optional, and a
failure there is ignored, unless the camera answers nothing at all.

Each of these requests waits five seconds at most, as on Linux. A camera that is slower than that can't be
set up.

A rate of 0 takes the first rate in the camera's list. If the camera gives a range of rates
instead of a list, 0 doesn't match it.

Ask for a specific format if you need one. `UVC_FRAME_FORMAT_UNCOMPRESSED` matches several
raw formats and takes the first in the camera's list, which may be one that the library
can't convert, such as I420.

## Exact frame rates

Whole numbers can't express rates such as 29.97 or 59.94 frames per second.
`uvc_get_stream_ctrl_format_size_interval()` takes the time between two frames instead, in
units of 100 nanoseconds:

| Frame rate | Interval |
|---|---|
| 29.97 | 333667 |
| 30 | 333333 |
| 59.94 | 166833 |
| 60 | 166666 or 166667, depending on the camera |

```c
res = uvc_get_stream_ctrl_format_size_interval(
    camera, &mode, UVC_FRAME_FORMAT_H264, 1920, 1080, 333667);
if (res == UVC_SUCCESS && mode.dwFrameInterval != 333667) {
  /* The camera chose something else. Decide whether to accept it. */
}
```

- The camera must offer exactly that interval at that format and size. Otherwise the call
  returns `UVC_ERROR_INVALID_MODE` and sends nothing to the camera.
- The same error is returned if two different streams match. A more specific format helps only if the
  two have different formats, for example `UVC_FRAME_FORMAT_YUYV` instead of
  `UVC_FRAME_FORMAT_UNCOMPRESSED`. If both have the same format, this function can't choose between
  them.
- An interval of 0 or 1 is refused with `UVC_ERROR_INVALID_PARAM`.
- **Success doesn't confirm the rate.** `mode.dwFrameInterval` holds the camera's answer,
  which can differ from your request.
- A value of 0 means that the camera didn't say. Put your interval back into
  `mode.dwFrameInterval` before you open the stream, or give up on the mode. If you leave the
  0, the camera may choose its own rate or refuse.

Upstream libuvc and older versions of this fork don't have this function. If your program
has to build with those too, test for it with a link check.

## Payload size

A payload is one chunk of video data as the camera sends it, and a frame is often split into many. It
isn't the same as a USB transfer, which is a request by the library to fetch data. The
camera and the library agree on the largest payload before the stream starts. Some cameras send larger
ones anyway. For compressed video the library
[joins them](frames.md#cameras-that-send-more-than-they-state).

- `uvc_get_stream_ctrl_format_size()` accepts a larger payload than the camera first
  offered, as long as the format and size match.
- `uvc_get_stream_ctrl_format_size_interval()` does the same. The camera's first offer can still
  belong to a smaller mode that was set before.
- `uvc_probe_stream_ctrl()` treats a payload size that isn't 0 as a limit, and refuses a larger
  answer.
- A camera that gives no payload size at all can't be started.

The length of the setup request depends on the camera's UVC version: 26 bytes before 1.1,
34 bytes from 1.1 and 48 bytes from 1.5. There is no second try with a shorter request, so a
UVC 1.5 camera that refuses 48 bytes can't be set up.

## Start

`uvc_start_streaming()` opens and starts the stream with a callback. To poll for frames
instead, use `uvc_stream_open_ctrl()`, `uvc_stream_start()` without a callback, and
`uvc_stream_get_frame()`.

If the system refuses the first USB request, the start fails and tells you why:

| Error | Usual cause |
|---|---|
| `UVC_ERROR_NO_DEVICE` | The camera was unplugged |
| `UVC_ERROR_NO_MEM` | Out of memory, or over the system's limit for USB buffers (`usbfs_memory_mb` on Linux) |
| `UVC_ERROR_BUSY` | Something else uses the camera |
| `UVC_ERROR_ACCESS` | No permission |
| `UVC_ERROR_IO` | A USB error |
| `UVC_ERROR_OTHER` | Any other cause |

Nothing is left running after such a failure, so you can try again. If the system accepts
only some of the requests, the stream starts with those.

A start can also return `UVC_ERROR_INVALID_MODE`. The reasons include too little USB
bandwidth for the agreed payload, a camera description that doesn't match the stream, and an
odd width or height with NV12, NV21, I420 or P010.

If you start a stopped bulk stream again without closing it, the library first sends the camera its
settings again. If that fails, the start returns the same error as `uvc_stream_ctrl()` would, for
example `UVC_ERROR_PIPE` if the camera refuses them, or `UVC_ERROR_TIMEOUT` if it doesn't answer within
five seconds. The next start tries again.

Treat every negative value as a failure.

## Number of USB transfers

The library keeps several USB transfers waiting so that video has somewhere to go while your
program is busy. The default is 100, or 20 on macOS. To change it, call this before the
stream starts:

```c
uvc_set_transfer_buffers(camera, 32);
```

Values are adjusted to between 2 and 100, and 0 restores the default. More transfers absorb
longer delays, and fewer use less memory. On macOS, at most 20 are used. The call returns `UVC_ERROR_BUSY` while a stream on
that camera is running.

## Stop and close

- `uvc_stop_streaming()` stops and closes all streams of a camera.
- `uvc_stream_stop()` stops one stream. You can start it again.
- `uvc_close()` stops the streams and gives the camera back to the system.

A stop cancels the waiting USB transfers and waits for them to end, one second at a time. Once five of
those waits have run out, it gives up and `uvc_stream_stop()` returns `UVC_ERROR_TIMEOUT`. This isn't a
fixed deadline of five seconds: a wait starts again whenever something wakes it, for example when
another transfer ends.

If the camera sends its video in bulk transfers, the stop then clears the halt state of the video
endpoint, as Linux and Windows do. This is meant for cameras that otherwise give no picture at the
next start. A camera that is still plugged in but doesn't answer this request can delay the stop by
up to half a second more. The library then gives up on clearing the halt. An unplugged one doesn't
delay the stop.

After a successful bulk or isochronous stop, closing the stream or camera checks for a video answer.
It also checks when all three attempts to select an isochronous video setting failed at start.
Each part gets half a second. A refusal counts as an answer. On timeout, the library
skips the reset and leaves the driver to the [helper process](usb-recovery.md#the-helper-process).
Without a helper, the close still waits for the driver. Linux can also spend up to five seconds
on [its own reset](usb-recovery.md#it-answers-nothing-but-its-transfers-end).

A stop also waits for a callback that is still running, **without a time limit**. A blocked callback
keeps the stop from returning.

After `UVC_ERROR_TIMEOUT`, closing keeps some memory until your program ends, because USB may
still write to it. The camera also stays with your program until then. See
[USB recovery](usb-recovery.md#its-transfers-dont-end).

Don't use a handle after closing it, and make sure that no thread still polls a stream when
you close it.
