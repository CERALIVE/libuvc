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
data. The library keeps many of them waiting. A bulk transfer normally fetches one payload. Some
cameras send [more in one payload than they state](#cameras-that-send-more-than-they-state), and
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
| Compressed (MJPEG, H.264, H.265) | Delivered whole, up to a safety limit. Above that, dropped as a whole | Delivered, because these frames vary in size |
| Raw (YUYV, NV12 and so on) | Cut at the maximum size | Delivered, filled up with zeros |

The library can't see every kind of damage. For example, it doesn't check that an H.264 or
H.265 frame can be decoded.

### Cameras that send more than they state

A camera states two maximum sizes before the stream starts: one for a frame
(`dwMaxVideoFrameSize`) and one for a payload (`dwMaxPayloadTransferSize`). Some state too
little, and the frames that don't fit are often the key frames. For compressed video the library
handles this for any camera. It has no list of camera models and nothing to switch on:

- **Frame too large:** the memory for the frame grows with it.
- **Payload too large (bulk):** it arrives in several USB transfers. The library joins them until the
  camera ends the payload with a short or empty packet.

The safety limit is four bytes per pixel, but never more than 128 MiB, and never less than the size that
the camera states. It is about 3.7 MB at 1280x720 and 8.3 MB at 1920x1080. It only stops a frame that
never ends. A frame above it is dropped as a whole.

A completely full transfer doesn't show whether the payload is over. The library waits for the next
transfer and looks for a new header and, after the end of a frame, for the first bytes that every
compressed frame has. If it can't tell, it drops the frame. It does this every time, whatever the camera did
before. This has some effects:

- A frame that fills its transfer exactly and has no empty packet after it comes out with the next
  transfer. For a camera that fills every transfer, each frame arrives one frame later.
- One transfer can complete two frames. Your program gets both, one after the other.
- A camera whose header flags change in the middle of a frame can lose the first large frame after a mode is
  set. From then on the library knows its headers.
- A camera that splits its frames at the stated payload size can lose one frame after a mode is set: the first
  one that is split, if it has just two payloads and no time stamp in its headers. One header could be a
  look-alike, so the library waits for a second one.
- If a camera leaves out the empty packet, two frames can share a transfer. The library drops both. The
  exception is a header that it doesn't know, see below.

What the library can't tell apart:

- **Parts that look exactly like headers.** The next part of a large frame can look like a header by chance,
  about once in 4,000 parts of random data. That costs the frame, but doesn't damage one. A frame comes out
  damaged only if two parts in a row look like that before the library has joined a payload of the stream,
  or if a part looks like a whole new payload, with the first bytes of a new frame behind the header. Before
  the library has seen the camera go past its stated size, a header with less than five bytes behind it is
  enough too, and then the last bytes of the frame are missing. For random data each of these is less
  likely than one in a million.
- **A header that the library doesn't know.** If a camera leaves out the empty packet, only the header shows
  that a new frame begins inside a transfer. The library knows standard headers and those that the camera has
  used before. The first header that is longer than its flags declare, has the reserved flag set or lacks the
  end-of-header flag can make two frames come out as one. A first header of a new kind with nothing behind it
  can end up at the end of the frame before it. We know of no camera that does this.
- **Wrong flags.** If a camera sends a wrong frame ID or leaves out an end-of-frame flag, two frames can
  come out as one.
- **A short rest.** Right after a stream was opened, the camera may first send the rest of an old frame. If
  that rest has 3 to 17 bytes, its first bytes can look like a header by chance. Then what follows them, four
  bytes at most, comes out as a frame.

Raw video is not joined. Isochronous payloads are not joined either, because each packet has a header of
its own.

### Messages about unusual cameras

The library prints each of these to stderr once per stream handle:

- **The camera sends more in one payload than it states.** The frames are delivered. The message only names
  such a camera, with its `dwMaxPayloadTransferSize`.
- **Compressed frames run past the safety limit.** These frames are lost. The message names the limit
  and the camera's `dwMaxVideoFrameSize`.
- **Headers are shorter than their flags declare.** A camera that sends all its headers like
  that delivers no frames. The message contains `bHeaderLength` and `bmHeaderInfo`. Note both
  values when you test a new camera.

### How many frames one loss can cost

- **Isochronous:** at most three frames for each lost packet.
- **Bulk:** usually two frames, the damaged one and the next. After a cut transfer, the
  library waits for a clear payload boundary before it reads on, and frames that end before
  that point are lost too.

A gap in `frame->sequence` says that at least one frame is missing. It can be smaller than the number of
missing frames. H.264 and H.265 frames build on each other, so after a gap a program should hold back
what it decodes until the next key frame.

Bulk transfers for raw video have a time limit of 5 seconds that starts when they are queued. With the
default of 100 transfers, a camera that sends fewer than about 20 payloads per second can run
into it, and that can cut a payload. [Use fewer transfers](streaming.md#number-of-usb-transfers)
for such a camera. Bulk transfers for compressed video have no time limit.

## Lost streams

The library reports a stream as lost in these cases:

| Case | Also prints a message |
|---|---|
| Data keeps arriving and is dropped, and the total reaches about eight frames of the maximum size | Yes |
| Eight compressed frames ran past the safety limit since the last good one | Yes |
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
at 1. Keep in mind that stopping the program's side doesn't always stop the camera:

- **Isochronous:** the first frame after a restart is dropped, because its beginning may have
  been missed.
- **Bulk:** a frame that was interrupted by the stop is dropped. The camera may first send the rest of
  it, also after a program that crashed. For compressed video the first frame therefore has to begin
  the way every compressed frame does. This usually costs at most one frame.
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
