# Differences from upstream

[Back to the README](../README.md)

This page compares the fork with [upstream libuvc](https://github.com/libuvc/libuvc)
**v0.0.10**, the last upstream release that we merged. In December 2026 we also checked
upstream's development branch, and the differences below still applied.

The benefits follow from what the code does. They haven't been measured with real cameras:
no physical camera has been qualified with this version yet.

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

### Compressed frames over the camera's limit

- **Upstream:** cuts the frame at the limit and delivers the first part. The rest can follow
  as a second frame.
- **This fork:** drops the frame and prints a message that names the limit.
- **For live streaming:** decoders don't receive half a frame. The price is that a camera with
  a limit that is too low loses all its larger frames.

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
- **This fork:** returns the error, such as `UVC_ERROR_BUSY`.
- **For live streaming:** your program can say that another program holds the camera, instead of
  failing later with a less useful error.

### Time limit when stopping

- **Upstream:** waits until all USB transfers have ended, without a limit.
- **This fork:** gives up after about five seconds.
- **For live streaming:** a camera that dies during a broadcast doesn't block the program for
  good. Some memory stays in use until the program ends.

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
- **This fork:** stops that transfer first, then releases every interface in a safe order.
- **For live streaming:** the camera is more likely to be usable again without replugging it.

### After a failed claim

- **Upstream:** leaves the system driver detached.
- **This fork:** asks the kernel to attach it again.
- **For live streaming:** a failed attempt doesn't take the camera away from other programs.

### After a crash

- **Upstream:** leaves the system driver detached.
- **This fork:** a helper process tries to attach it again, on Linux. See
  [its limits](usb-recovery.md#limits).
- **For live streaming:** a restarted program, or another one, can often find the camera again
  without anyone touching the cable.

## Unusual cameras and low memory

| Situation | Upstream | This fork |
|---|---|---|
| Interface numbers with gaps | Uses the number as a position, so the wrong interface can be read | Looks the interface up by its number |
| Broken still image description | Refuses the camera | Ignores it. Video doesn't need it |
| Missing frame size or default rate in the camera's description | Keeps the empty value | Fills in a usable one |
| Out of memory while searching for or opening a camera | Often not checked, so it can crash | Returns `UVC_ERROR_NO_MEM` |
| Extra one or two bytes after the camera's description | Ignores them | Refuses the camera |

In the last row the fork is stricter, so a camera that opens with upstream may not open here.

## What the CeraLive plugin uses today

Everything above is what the library offers. The
[gstlibuvcsrc](https://github.com/CERALIVE/gstlibuvcsrc) plugin uses less of it. In December
2026 its main branch still builds an older revision of this fork, from before the merge of
v0.0.10.

| Feature | In the plugin today |
|---|---|
| H.265 | Used. The plugin handles H.264 and H.265 |
| Number of USB transfers | Used if the plugin's `transfer-buffers` property is set |
| Time limit when stopping | Used |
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
