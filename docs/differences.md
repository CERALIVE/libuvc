# Differences from upstream

[Back to the README](../README.md)

This page describes the main differences between the fork and [upstream libuvc](https://github.com/libuvc/libuvc)
**v0.0.10**, the last upstream release that we merged. In December 2026 we also checked
upstream's development branch, and the differences below still applied.

The benefits follow from what the code does. Most haven't been measured with real cameras,
and no physical camera has been qualified with this version yet
([what was tested](../CHANGELOG.ceralive.md#cameras-still-unqualified)). The
[merge record](upstream/ledger-v0.0.10.md) has the smaller differences.

## Video formats and frame rates

### H.265

- **Upstream:** has no H.265 format. Starting an H.265 stream returns
  `UVC_ERROR_NOT_SUPPORTED`.
- **This fork:** adds `UVC_FRAME_FORMAT_H265`.
- **For live streaming:** you can use a camera's own H.265 encoder, which usually needs less
  bandwidth than H.264 for a similar picture.

### Exact frame rates

- **Upstream:** its mode selection takes whole frames per second.
- **This fork:** adds a function that takes the exact time between frames. See
  [Exact frame rates](streaming.md#exact-frame-rates).
- **For live streaming:** you can tell 29.97 from 30, and check what the camera answered.

## Damaged and lost video

### Damaged frames

- **Upstream:** skips a damaged payload and delivers the rest of the frame.
- **This fork:** drops the whole frame. See [Which frames are dropped](frames.md#which-frames-are-dropped).
- **For live streaming:** with MJPEG and raw video, viewers miss a frame instead of seeing a
  broken one. H.264 and H.265 frames build on each other, so later frames can still look wrong
  until the next key frame. The gap in `frame->sequence` tells your program that this happened.

### Compressed frames larger than the camera states

- **Upstream:** cuts the frame at the stated size and delivers the first part. The rest can follow
  as a second frame.
- **This fork:** delivers the whole frame, for any camera, up to a safety limit. If it can't tell
  whether a frame is whole, it drops it. See
  [Cameras that send more than they state](frames.md#cameras-that-send-more-than-they-state).
- **For live streaming:** large key frames arrive whole, so the picture doesn't break when a scene
  gets busy. This was tested with simulated USB, with recorded data and live with one camera, where
  clearly larger pictures were seen in one mode only.

### Cut-off MJPEG pictures

- **Upstream:** converts a picture whose data ends early, and the decoder makes up the missing
  part.
- **This fork:** returns an error.
- **For live streaming:** you can skip the picture instead of showing an invented area. This
  matters only if you use the library's MJPEG decoder.

### Lost streams

- **Upstream:** doesn't report a stream that stopped working. After an unplug, polling gives you
  no frame or a timeout, the same as when the camera is just slow.
- **This fork:** polling returns `UVC_ERROR_IO`, and a callback can ask to be told. See
  [Lost streams](frames.md#lost-streams).
- **For live streaming:** your program can start to reconnect on a clear signal. You still need
  a timeout for a camera that just goes silent.

## Starting and stopping

### Errors during setup

- **Upstream:** while choosing a mode, ignores a failed claim of the video stream and failed
  setup requests, and goes on.
- **This fork:** returns the error from the claim, such as `UVC_ERROR_BUSY`, and from the two
  requests that propose a mode and read the answer. The request for the camera's maximum values is
  optional, and its failure is ignored unless the camera answers nothing at all. An empty answer counts
  as no objection.
- **For live streaming:** your program can say that another program holds the camera, instead of
  failing later with a less useful error.

### Opening a camera that answers nothing

- **Upstream:** reads the camera's names while it opens it. A camera that is plugged in but hangs
  costs a second for each name, usually three seconds.
- **This fork:** doesn't read them, because opening a camera doesn't need them.
  `uvc_check_response()` asks an open camera whether it answers video requests, with a limit that you
  choose. See [Check that the camera answers](streaming.md#check-that-the-camera-answers).
- **For live streaming:** your program can give up on a camera that hangs after a second or two, before
  it asks anything that waits longer.

### A camera that doesn't answer its setup

- **Upstream:** waits for the answer to each setup request without a limit.
- **This fork:** waits five seconds at most for each, as Linux does, and returns
  `UVC_ERROR_TIMEOUT`. `uvc_get_ctrl()` and `uvc_get_ctrl_len()` have the same limit. The functions for a
  single camera control, such as `uvc_set_zoom_abs()`, have none.
- **For live streaming:** a start on a camera that hangs fails, so your program can go back to another
  camera or try again.

### Payload limit that you set

- **Upstream:** accepts a camera's answer that is larger than the payload size you asked for.
- **This fork:** `uvc_probe_stream_ctrl()` refuses it if the size you asked for isn't 0. A 0 means that the
  limit is unknown, and the answer is then not refused for its size. The functions that choose a mode by
  size and frame rate accept a larger answer. Starting the stream can still fail if there isn't enough USB
  bandwidth.
- **For live streaming:** you can limit the payload with `uvc_probe_stream_ctrl()` to save USB bandwidth,
  for example with several cameras on one USB controller. If the camera answers with more, you get an
  error before you start.

### Camera clock in UVC 1.1 and 1.5

- **Upstream:** doesn't read the clock frequency that these cameras publish in their description,
  and uses the one in the camera's setup answer.
- **This fork:** reads it from the description and keeps it, whatever the setup answer says.
- **For live streaming:** a camera that answers with 0 doesn't erase the value it published. After
  a complete answer, the library sends that value back when it sets the mode, and your program can read
  it in `mode.dwClockFrequency`.

### Selecting the video interface

- **Upstream:** tries once to switch an isochronous camera to its video setting.
- **This fork:** tries up to three times.
- **For live streaming:** a brief USB failure at that moment doesn't have to fail the start.

### Giving up on a stop

- **Upstream:** waits until all USB transfers have ended, without a limit.
- **This fork:** waits one second at a time and gives up once five of those waits have run out. A
  wait starts again whenever something wakes it, so this isn't a fixed deadline.
- **For live streaming:** a camera that dies during a broadcast doesn't block the stop for good.
  Some memory stays in use until the program ends. A callback that is stuck can still block the
  stop, because the library waits for it without a limit.

### Telling a bulk camera to stop

- **Upstream:** only cancels its own USB transfers (open upstream issue #257).
- **This fork:** then also clears the halt state of the video endpoint, as Linux and Windows do. It
  waits half a second at most for a camera that doesn't answer. The next start on the same stream
  handle sends the camera its settings again.
- **For live streaming:** helps cameras that give no picture at the next start. With a Sony FX30 on
  a ROCK 5B+, 4 of 4 starts after a stop gave no picture without this, and 24 of 24 gave a picture
  with it. Sending the settings again was tested with simulated USB only.

### Number of USB transfers

- **Upstream:** fixed when the library is built.
- **This fork:** can be set for each camera while the program runs, with
  `uvc_set_transfer_buffers()`.
- **For live streaming:** you can tune one camera without another build of the library.

## Giving the camera back

### After a close

- **Upstream:** releases the control interface and the interfaces of open streams. It doesn't
  stop the transfer that waits for camera messages first, and an interface left over from a
  failed setup isn't given back.
- **This fork:** stops that transfer first, then releases every interface in a safe order. If a bulk
  camera is plugged in but answers nothing any more, the close leaves out the requests that would wait
  five seconds each. The helper process then gives the camera back.
- **For live streaming:** other programs can use the camera again without a replug, if the kernel
  accepts the driver back. A bulk camera that answers nothing was closed in a second and a half instead of
  more than ten, with simulated USB.

### After a failed claim

- **Upstream:** leaves the system driver detached.
- **This fork:** asks the kernel to attach it again.
- **For live streaming:** after a failed attempt, the camera can go back to other programs, if the
  kernel accepts the driver.

### After a crash

- **Upstream:** leaves the system driver detached.
- **This fork:** a helper process tries to attach it again, on Linux.
- **For live streaming:** if the kernel accepts the driver, nobody has to replug the camera. This
  doesn't work in every case. See [its limits](usb-recovery.md#limits).

## Unusual cameras and low memory

| Situation | Upstream | This fork | For live streaming |
|---|---|---|---|
| Gaps within interface numbers 0 to 31 | Uses the number as a position, so the wrong interface can be read | Looks the interface up by its number. Higher numbers are refused | A gap in that range alone doesn't make the library refuse or misread the camera |
| Broken still image description | Refuses the camera | Ignores it | A fault in a photo feature doesn't cost you the video |
| Missing maximum frame size or default rate in the camera's description | Keeps the empty value | Works out a value from the other fields where it can | A camera that leaves out the frame size can still get a frame buffer |
| Out of memory while searching for or opening a camera | Often not checked, so it can crash | Returns `UVC_ERROR_NO_MEM` | Your program can handle the error and keep its other streams |
| One or two extra bytes after the camera's description | Ignores them | Refuses the camera | No benefit. A camera that opens with upstream may not open here |

## What the CeraLive plugin uses today

Everything above is what the library offers. The
[gstlibuvcsrc](https://github.com/CERALIVE/gstlibuvcsrc) plugin uses less of it. In December
2026 its main branch still builds an older revision of this fork, from before the merge of
v0.0.10.

| Feature | In the plugin today |
|---|---|
| H.265 | Used. The plugin handles H.264 and H.265 |
| Number of USB transfers | Used if the plugin's `transfer-buffers` property is set |
| Giving up on a stop | Used |
| Telling a bulk camera to stop | Not in the revision that the plugin builds |
| Up to three tries to select the video interface | Used |
| Release of every interface on close | Used |
| Driver back after a crash or a failed claim | Not in the revision that the plugin builds |
| Current rules for damaged and oversized frames | Not in that revision, which has an earlier and simpler check |
| Reports of a lost stream | Not used. The plugin has its own timeout |
| Exact frame rates | Not used. The plugin asks for whole numbers |
| MJPEG decoding | Not used |

If the plugin moves to this version, it gets the crash helper and the current frame rules
without changes to its capture code. Loss reports and exact rates also need changes in the plugin.

## Switching from upstream

Compile your program again with this fork's headers. **Don't swap only the library file.** Both
are called `libuvc.so.0`, but some constants differ:

- **Formats:** H.265 has the value 9, so later formats, from `UVC_FRAME_FORMAT_GRAY8` on, are one
  higher than upstream. H.264 is 8 in both.
- **Power modes:** the constants keep their older values. The library translates them for the
  camera.
- **Device descriptor:** the field `bcdUVC` keeps its name. The library doesn't fill it in, so use
  `uvc_get_spec_version()` instead.

Some build options differ as well. In this fork, `BUILD_TESTING` builds our own tests,
`LIBUVC_BUILD_GTEST` builds upstream's, and `LIBUVC_SANITIZE` turns on sanitizers. The number of
USB transfers isn't a build option here. The Android example isn't included.

## How we follow upstream

We merge upstream's releases and don't follow its development branch in between. The
[merge record for v0.0.10](upstream/ledger-v0.0.10.md) is written for maintainers. It lists every
upstream commit, all deliberate differences and the steps for the next merge.
