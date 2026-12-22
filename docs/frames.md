# Frames

[Back to the README](../README.md)

This page explains which frames your program receives, which ones are dropped, and how to
notice that a stream has stopped working.

## The short version

- A frame that the library knows is damaged is dropped. The next good one is delivered.
- `frame->sequence` counts dropped frames too, so a gap in the numbers shows a loss.
- If a stream keeps losing data, polling returns `UVC_ERROR_IO`. With a callback, you have
  to ask for that signal.
- A camera that simply sends nothing isn't reported. Use your own timeout for that.

## How a camera sends a frame

A camera splits each frame into payloads. Each payload starts with a small header that
carries a few flags:

- the **frame ID**, one bit that flips with every new frame
- the **end-of-frame** flag, set on the last payload of a frame
- an **error** flag, set when the camera had a problem

A **USB transfer** is something else: it's one request from the library to the USB system to fetch
data. The library keeps many of them waiting. A bulk transfer normally fetches one payload, but
after a transfer was cut short, the next ones may not line up with payloads. An isochronous
transfer fetches a group of packets, and each packet holds one payload.

Payloads travel in one of these two ways. **Bulk** transfers are repeated by USB if they fail, and
the camera waits until the computer is ready. **Isochronous** transfers have reserved
bandwidth, but lost data isn't sent again.

## Which frames are dropped

A frame is dropped if one of its payloads is lost or damaged. That is the case when:

- the camera sets the error flag
- the header is broken, or too short for the fields it announces
- a USB transfer is cut short, fails or reports an error

It can also be the case for a frame next to the loss, when the library can't tell which
frame the lost data belonged to.

Two more rules depend on the format:

| Format | Frame larger than the camera's stated maximum | Frame shorter than expected |
|---|---|---|
| Compressed (MJPEG, H.264, H.265) | Dropped as a whole | Delivered, because these frames vary in size |
| Raw (YUYV, NV12 and so on) | Cut at the maximum size | Delivered, filled up with zeros |

The library can't see every kind of damage. For example, it doesn't check that an H.264 or
H.265 frame can be decoded.

### Messages about unusual cameras

The library prints each of these to stderr once per stream handle:

- **Frames run past the camera's limit.** Some cameras state a maximum (`dwMaxVideoFrameSize`)
  that is too low. Every larger compressed frame is then lost, and those are often the key
  frames.
- **Headers are shorter than their flags declare.** A camera that sends all its headers like
  that delivers no frames. The message contains `bHeaderLength` and `bmHeaderInfo`. Note both
  values when you test a new camera.

### How many frames one loss can cost

- **Isochronous:** at most three frames for each lost packet.
- **Bulk:** usually two frames, the damaged one and the next. After a cut transfer, the
  library waits for a clear payload boundary before it reads on, and frames that end before
  that point are lost too.

Bulk transfers have a time limit of 5 seconds that starts when they are queued. With the
default of 100 transfers, a camera that sends fewer than about 20 payloads per second can run
into it, and that can cut a payload. [Use fewer transfers](streaming.md#number-of-usb-transfers)
for such a camera.

## Lost streams

The library reports a stream as lost in these cases:

| Case | Also prints a message |
|---|---|
| Data keeps arriving and is dropped, and the total reaches about eight frames of the maximum size | Yes |
| Eight compressed frames ran past the camera's limit since the last good one | Yes |
| Eight USB requests in a row ended in a stall, which is how a camera refuses a transfer | No |
| All USB transfers have ended, as after an unplug | No |

Compressed frames are often much smaller than the maximum, so many of them can be lost
before the first case applies. If you need to react sooner, use your own timeout.

A loss report isn't always final. If the camera recovers, frames continue. The exception is
the last case: once all transfers have ended, nothing more can arrive until you start the
stream again.

### If you poll

`uvc_stream_get_frame()` returns:

| Result | `*frame` | Meaning |
|---|---|---|
| `UVC_SUCCESS` | Set | A new frame |
| `UVC_SUCCESS` | `NULL` | No new frame, for example because the stream was stopped. Poll again if it's still running |
| `UVC_ERROR_TIMEOUT` | `NULL` | Nothing arrived in time |
| `UVC_ERROR_IO` | `NULL` | The stream is lost, or was lost since your last poll |
| `UVC_ERROR_INVALID_PARAM` | `NULL` | The stream isn't running |

A frame that you haven't read yet comes first, and the loss report after it. If the stream recovers
before you poll, you get the new frame and then `UVC_ERROR_IO` once for the loss that is already
over. So one `UVC_ERROR_IO` doesn't prove that the stream is still broken. If the next polls return
frames, you can go on.

While the stream is still lost, `UVC_ERROR_IO` comes back at once, without waiting. A loop that
ignores it uses a full CPU core.

### If you use a callback

By default the callback receives only frames, so a lost stream looks like silence. Pass
`UVC_STREAM_NOTIFY_LOSS` to be told. The callback then also runs with a `NULL` frame:

```c
static void on_frame(uvc_frame_t *frame, void *user) {
  struct app *app = user;

  if (!frame) {
    app_request_reopen(app); /* wake another thread */
    return;
  }
  /* Copies the bytes for another thread. */
  app_queue_copy(app, frame->data, frame->data_bytes);
}

/* later, when starting the stream: */
uvc_start_streaming(camera, &mode, on_frame, app, UVC_STREAM_NOTIFY_LOSS);
```

Several reports can arrive as one, and stopping the stream discards reports that haven't been
delivered yet.

**Don't call any libuvc function from the callback.** That includes the conversion functions and
`uvc_duplicate_frame()`. Copy the bytes with `memcpy()`, together with the fields you need, such as
`width`, `height`, `step`, `frame_format` and `sequence`. Then convert the picture or reopen the
stream in another thread. Keep the callback short, because a slow one makes you miss frames.

[`src/example.c`](../src/example.c) comes from upstream and converts frames inside its callback.
Don't copy that part.

### Recover

If frames don't come back, close the stream and open it again. That sets up the camera's video from the start. After an
unplug, close the camera too, then find and open it again.

## Working with a frame

The library reuses the frame it hands you. It is valid until the callback returns, or until
your next poll. To keep it longer, copy it. When you poll, you can use `uvc_duplicate_frame()`. In a
callback, copy the bytes yourself.

A successful `uvc_stream_ctrl()`, which changes the settings of a stopped stream, discards a
frame that you haven't read yet.

## Stop and start the same stream

After `uvc_stream_stop()` you can start the same stream handle again. Numbering starts again
at 1. Keep in mind that stopping the program's side doesn't stop the camera:

- **Isochronous:** the first frame after a restart is dropped, because its beginning may have
  been missed.
- **Bulk:** a frame that was interrupted by the stop is dropped.
- **Cameras that set neither a changing frame ID nor an end-of-frame flag:** these may
  deliver nothing after a restart. Close and open the stream instead.

A restart clears a reported loss. It keeps the count of dropped bytes and stalls that hasn't
led to a report yet.

Cameras that mark frames in neither way have a second limit: they can't deliver compressed
video at all, and a damaged raw frame leaves the stream without a new starting point until
you reopen it.

## Decoding MJPEG

`uvc_mjpeg2rgb()`, `uvc_mjpeg2bgr()` and `uvc_mjpeg2gray()` decode an MJPEG frame.
`uvc_any2rgb()` and `uvc_any2bgr()` also accept MJPEG. These need a library that was
[built with libjpeg](building.md#requirements).

| Result | Cause |
|---|---|
| `UVC_ERROR_OTHER` | The picture has a different size than the frame, can't be decoded, or ends early |
| `UVC_ERROR_NO_MEM` | The output doesn't fit |

After an error, don't use the output. Part of it may already have been written.

A complete picture that lacks only its end marker is usually still decoded.

> **Note:** three rare kinds of JPEG need the end marker: arithmetic-coded pictures, lossless pictures
> in several scans, and progressive pictures that stop before full precision.
