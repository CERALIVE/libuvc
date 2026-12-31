# CeraLive/libuvc changelog

This file records changes made by CeraLive on top of upstream, and where a merged
upstream change behaves differently here. For the upstream history, see
`changelog.txt`.

## Fork base

- **Upstream:** `libuvc/libuvc`
- **Base SHA:** `68d07a00e11d1944e27b7295ee69673239c00b4b` (v0.0.7, 2023-03-31)
- **Last merged upstream release:** v0.0.10
  (`0cdcd62f93e4f37bdce5ebd729cd7fcabc402f24`)
- **Sync policy:** Upstream release tags are merged with a merge commit, never
  squashed and never rebased onto. Upstream's `main` is not followed between
  releases. `docs/upstream/ledger-v0.0.10.md` records what happened to every
  upstream commit and how to merge the next tag.
- **License:** BSD-3-Clause, preserved verbatim (`LICENSE.txt`). CeraLive
  additions are also BSD-3-Clause.

## Unreleased

- **A camera that is plugged in but no longer answers doesn't hold a stop up for five seconds
  more.** Since `ceralive-v0.0.10.1`, a stop clears the halt state of a bulk camera's video
  endpoint, and on Linux that call waits up to five seconds for an answer. The library now asks
  with a limit of half a second first, and leaves the call out if no answer comes.
- **A bulk camera can answer basic USB requests while its video controls hang.** Closing now
  checks video even when the endpoint clear worked. If the answer takes more than half a second,
  the library skips the reset and leaves the driver to the helper. A refusal gets normal cleanup.
  Without a helper, closing still waits for the driver.
- **Stopping and closing a fully silent bulk camera took about a second and a half with the helper in simulation.** Before, it
  took more than ten seconds, and longer if the system had a driver for the camera. The library now
  asks once more, for half a second at most for each part of the camera. If no answer comes, it leaves
  out the requests that wait five seconds each. The helper process gives the camera back to the
  system after the close. Until the system is done with it, opening that camera again waits. So can
  `uvc_find_device()` for another camera, because it opens the cameras it comes across. Picking a
  camera from `uvc_get_device_list()` by its bus number and address doesn't wait.
- A bulk camera that ignores only the endpoint clear still gets normal cleanup.
  A bulk camera that answers gets the same request twice at each stop.
- **Closing an isochronous camera now checks whether it still answers video requests.**
  If it stays silent, the library skips its own reset and leaves the driver to the helper
  when available. In simulation, two checks took one second in all. Linux can spend
  up to five more seconds resetting the interface during release. About six seconds
  with the helper is an estimate, not a hardware measurement. The earlier estimate of
  40 seconds before the fix was probably low because the driver can make several requests.
- **If an isochronous camera stops answering between setup and start, closing now checks
  video too.** Start still tries the video setting three times. If all three fail, the
  library checks before resetting the interface, whatever error USB returned. A camera
  that answers gets normal cleanup. This was tested with a simulated camera.
- **Setting up a stream on a camera that answers nothing now fails instead of waiting for good.** Each
  request that sets up a stream or a still picture waits five seconds at most, as on Linux. So do
  `uvc_get_ctrl()` and `uvc_get_ctrl_len()`. The error is `UVC_ERROR_TIMEOUT`. Closing the camera
  after a failed setup is as short as after a stop.
- The first request of a stream's setup, `GET_MAX`, is optional. If it gets no answer in time, the
  library asks the camera whether it answers at all, and gives up at once if not.
- **A camera that ignores both `GET_MAX` and that question can't be set up,** even if it answers
  everything else. The error is `UVC_ERROR_TIMEOUT`, after five and a half seconds. None is known. A
  camera that ignores only one of the two, or refuses them, can still be set up.
- A camera that needs more than five seconds for one of these answers can't be set up any more. None is
  known.
- Functions for a single camera control, such as `uvc_set_zoom_abs()`, still wait without a limit.
- **Opening a camera no longer reads its names.** `uvc_open()` and `uvc_wrap()` didn't use them, and a
  camera that is plugged in but answers nothing held them up for a second with each name.
- **New: `uvc_check_response()` asks an open camera whether it answers video requests.** Your program
  chooses how long to wait, and can give up before it sends anything that waits longer. Closing a camera
  that didn't answer then takes half a second. If no helper process is running, it takes as long as the
  system's driver needs.
- The question asks for the camera's last error code, which a camera can also refuse. A camera that hangs
  but still answers basic USB requests counts as silent too. The library asks the same question itself
  after a setup timeout or when releasing an interface after a stream stops.
- All of this was tested with simulated cameras only.

## ceralive-v0.0.10.2

- **Some bulk cameras now also stream again when a program stops a stream and starts it on the
  same open handle.** Since `ceralive-v0.0.10.1`, a stop clears the halt state of the video
  endpoint. A camera can then wait for its settings before it sends anything, so the next
  start sends them again, as Linux does. Closing and opening the stream always did that.
- If the camera refuses the settings, `uvc_stream_start()` returns the error, for example
  `UVC_ERROR_PIPE`. Nothing is left running, and the next start tries again.
- Isochronous cameras and cameras that refuse to have the halt cleared start as before.
- The missing settings were found with a simulated camera. With ceralive-v0.0.10.1's code, a
  Sony FX30 gave pictures at 8 of 8 starts on the same open handle. Sending the settings again
  has not been tried on a real camera.

## ceralive-v0.0.10.1

Everything since `ceralive-v0.0.7.9`, including the merge of upstream v0.0.10. The first
parts are a summary, and the details follow from "Merged upstream v0.0.10" on.

### What changes for camera users

- **Four things no longer make the library refuse a camera:** an encoding unit in a UVC
  1.5 camera, streaming descriptors listed after the endpoint, gaps in the interface
  numbers, and a larger payload than the camera first offered.
- **UVC 1.5 cameras get the longer setup request of their specification,** 48 bytes. There
  is no second try with 34 bytes, so a camera that refuses 48 can't be set up.
- **Damaged pictures are left out.** If the library sees that part of a picture was lost,
  it does not deliver that picture.
- **Compressed pictures arrive whole even if the camera states its sizes too low.** This works
  for any camera, without a list of models. If the library can't tell whether a picture is
  whole, it drops it. A picture above a safety limit of four bytes per pixel is dropped too.
- **A compressed camera that marks neither the end of a picture nor the start of the next
  one delivers nothing.** Its stream is reported lost once enough data has gone by.
- **A stop now also clears the halt state of a bulk camera's video endpoint,** as Linux and
  Windows do. On a ROCK 5B+ with a Sony FX30, 4 of 4 starts after a stop gave no picture before
  this change, and 24 of 24 gave a picture with it. A DJI Osmo Pocket 3 restarted 20 of 20 times
  with and without it.
- **A refused start can name its cause,** for example unplugged, busy or not permitted. A
  running stream that keeps losing data, keeps stalling or has lost its last transfer is
  reported as lost. A camera that just sends nothing is not.
- **On Linux, the library tries to give the system its camera driver back** after a normal
  close and after a failed claim. With the default build options, a helper also tries after
  the program was killed. This can fail: the helper needs to open the camera again, and it
  gives up on an interface that stays busy.

### What changes for the capture plugin and other programs

- The library is still `libuvc.so.0`, but the file is now `libuvc.so.0.0.10`. A package check
  that names 0.0.7 has to change. H.264 is still 8 and H.265 still 9.
- libusb 1.0.21 or newer is required, and CMake 3.21 or newer to build.
- `uvc_stream_start()` and `uvc_start_streaming()` return the cause of a refused first
  request: I/O error, no permission, unplugged, busy or out of memory. They return
  `UVC_ERROR_OTHER` for any other cause. It was always `UVC_ERROR_IO`. Treat every negative value as a failure.
- `uvc_open()`, `uvc_init()` and the camera searches can return `UVC_ERROR_NO_MEM`. A search
  that runs out of memory no longer looks like "no camera".
- A typed control returns `UVC_ERROR_NOT_SUPPORTED` if the camera lacks the unit or
  terminal, and `UVC_ERROR_IO` for an empty or short answer. Code that took an empty answer for success
  now sees an error.
- `uvc_get_stream_ctrl_format_size()` accepts a larger payload from the camera.
  `uvc_get_stream_ctrl_format_size_interval()` now does too, so changing from a small mode to a
  larger one no longer fails on the first try with some cameras (upstream #384).
  `uvc_probe_stream_ctrl()` still refuses one above the size it was given, unless that size
  is 0, which means that the limit is unknown.
- `uvc_get_stream_ctrl_format_size()` returns the claim's error if another program holds the
  camera. If no other frame can serve the rate, it returns `UVC_ERROR_INVALID_PARAM` for a
  rate of 0 with an interval range. It does the same if the range has a step of 0 and the
  rate's interval is above its minimum, up to its maximum. A rate outside the range still
  gives `UVC_ERROR_INVALID_MODE`.
- **A dropped picture shows as a gap in `frame->sequence`.** With H.264 and H.265, hold back
  pictures after a gap until the next key frame, because they build on the missing one.
- A frame can now be larger than `dwMaxVideoFrameSize`. Use `frame->data_bytes`, and don't
  size a buffer from the camera's number.
- By default, a frame callback still receives only frames. A program that wants to hear
  about a lost stream has to pass `UVC_STREAM_NOTIFY_LOSS` and then accept a NULL frame.
- The MJPEG converters return `UVC_ERROR_OTHER` for a picture that is cut off. A program
  that doesn't convert MJPEG is not affected.
- The internal parsers that tests call, such as `uvc_scan_streaming()`, keep their
  parameters.
- `uvc_get_format_descs()` returns NULL instead of crashing when the camera's
  control header links no video stream. The example reports the empty list.
- Changing or removing a status or button callback during delivery no longer
  mixes callbacks and contexts or calls a NULL pointer. An event already in
  progress can still reach the old callback, so keep its context alive.
- Still capture queries the selected streaming interface for maximum frame
  and payload sizes, even when the caller supplies an empty control block.
- `uvc_close()` no longer leaves the camera claimed if your program passed its own libusb context
  and has stopped handling its events. It handles them while it waits for the status messages to
  end, still for about half a second at most, so callbacks can run on the closing thread. Running
  streams still need your program to handle events. Based on upstream #335 by @drinkcat.

### Changed test expectations

Of the 19 cases in `ceralive-v0.0.7.9`, only the simulated camera of the negotiation cases
expects something else. The other rows change cases that were added after that tag.

| Test | Before | Now | Our pull request |
|---|---|---|---|
| Simulated camera of the `negotiation` cases | A probe of 26 or 34 bytes, whatever the UVC version | Exactly 26, 34 or 48 bytes, by UVC version | #23 |
| `teardown` cases that quarantine a handle | One interface is released when the handle is closed in the end | Every interface that it still holds is released | #21 |
| Allocator of the `frame` cases | No request for 0 bytes | Allowed while a 0x0 picture is converted | #21 |
| `frame.wire_bounds` | A compressed picture of 33 bytes with a limit of 32 is published as 32 | It is dropped | #25 |
| `frame.spec_bulk`, `frame.spec_iso` | Reaching the limit ends a compressed picture | Only an EOF or a new frame ID does | #25 |
| `frame.stream_lost`, rows l14 and l15 | The first compressed picture is published on size alone | It needs an EOF | #25 |
| `frame.restart_inside`, row p20 | A compressed camera that marks no picture end delivers full-size pictures | It delivers none and is reported lost | #25 |
| `frame.restart_inside`, row p19 | A refused start gives `UVC_ERROR_IO` for `LIBUSB_ERROR_IO` | It gives `UVC_ERROR_NO_MEM` for `LIBUSB_ERROR_NO_MEM` | #26 |
| `mjpeg.broken_input` | A picture cut in its data gives an error or success | It gives an error | #31 |
| `negotiation.exact_readback`, row `larger_payload` | An exact frame rate is refused if the camera needs a larger payload than its stated maximum | It is accepted, as in upstream. `uvc_probe_stream_ctrl()` still refuses it | #37 |

The rows of #25 still check the old result with raw pictures.

The change for cameras that state their sizes too low also touches older tests. They said that a full
request always ends a payload. For compressed pictures that is wrong: a recorded camera went on after a
full request. For raw pictures it is still right. So the old results are now checked with raw
pictures, and compressed ones are checked as well:

| Test | With compressed pictures | Why |
|---|---|---|
| `frame.spec_bulk` | Follows the old model up to the first full request, restart or doubtful start. After that, each picture is compared with what the camera sent | The model takes a full request for the end of a payload |
| `frame.live_bulk`, `live_model` | New `live_compressed` with the same 2,377 losses | A picture that ends in a full request comes out with the next one |
| `frame.cost_bulk` | New `cost_compressed`: a loss costs at most as many pictures as before | A start code can end a loss sooner |
| `frame.stream_lost` | The same rows, with an empty packet after a full picture. Rows l10 and l17 run with raw pictures only | Those two begin with one or two bytes behind a long header, which can't be a compressed picture |
| `frame.bulk_sync`, rows s2, s10 and m2 | New rows s12, s13, s14 and m3 with start codes. s14 loses the picture with two payloads if nothing has shown yet that the camera splits its pictures. m3 loses one picture more | In s14 the second payload could as well be the rest of the first, and then the old result is a damaged picture. The loss of m3 comes while a payload is open, so its end is unknown |
| `frame.oversize_markerless`, `oversize_loss`, and rows l19 and l20 of `stream_lost` | Same results. The camera shows its 13-byte header once before | Right after a full request, a header length that the camera never used is no proof |
| `frame.oversize_*`, `frame.spec_bulk`, `frame.spec_iso` | Same results. Pictures of five bytes or more begin with a start code, or with `FF D8 FF` for MJPEG | Real compressed pictures do, and the library now looks for it |

### Cameras still unqualified

All of them. Two cameras have been tried on a ROCK 5B+ board: a DJI Osmo Pocket 3, sending H.264,
and a Sony FX30, sending MJPEG and NV12.

The Pocket 3, on 25 December 2026, filming noise or a video on a screen:

- All 13 of its picture sizes and frame rates streamed.
- At 1280x720 and 25 frames per second, pictures larger than the camera states arrived whole.
  Pictures clearly above the stated size were not seen in the other modes.
- It was started and stopped 20 times with flat memory use. That was with a memory setting of the
  program that isn't the one it ships with.
- After being unplugged and plugged in again, its picture came back.
- In the recordings, the last picture before a size change or Stop was often cut off at the
  bottom. The test recorder did that, because it drops the last two seconds. In a later test
  with simulated cameras, the library did not cut it.

An earlier test at 1920x1080 and 30 frames per second ran for 10 minutes without stalling.

The FX30 was connected through a powered hub and tried with a small test program, not with the
capture plugin:

- MJPEG lost a few pictures in a one-minute run.
- The first NV12 pictures after a start were broken.
- Its starts after a stop are described [above](#what-changes-for-camera-users).

Not tested: other cameras and boards, two cameras at once, and killing the program. The fixes for
a larger payload with an exact frame rate and for closing with your own libusb context have not
been run on a camera.

Points to check on each one: the UVC version and the answer to a 48-byte request, the
largest compressed picture and payload against the stated sizes, payload headers that are too short
for their flags, the payload size that the camera commits, and its controls.

### Credits

Logins are those of GitHub. `docs/upstream/ledger-v0.0.10.md` has the commits and numbers.

- **Upstream work that came in with v0.0.10:** @drinkcat, who revived upstream and did most
  of it, @alperak, @Cloudef, @damijans, @ebachard, @jksiezni, @jschlatow, @r00t-, @rurban,
  @soonwonjang and @wrouesnel. @Chake96 wrote a change that is in the history, but whose
  result we don't keep.
- **Upstream fixes that this fork already had:** @jamesfidell, @tore-espressif and
  @yangyagami.
- **Upstream pull requests behind earlier changes of ours:** @artyom-beilis (#293),
  @NoahDorfman00 (#277), @pbodilis (#291) and @r00t- (#212).
- **Reports:** @avilleret, @ChienliWang, @fbzhong, @hunterkiller11, @Jobians and
  @platinum78.
- **In this fork:** Paul Golmann (@pjeweb) fixed event handling after a reopen.

### Merged upstream v0.0.10

The version is now 0.0.10. The library is still `libuvc.so.0`, and every value of
`uvc_frame_format` that existed keeps its number. `docs/upstream/ledger-v0.0.10.md`
names the author of every commit. The changes that a program or a camera notices:

- **More cameras open.** A UVC 1.5 camera with an encoding unit was refused; the
  unit is now passed over (upstream #358 by @drinkcat). Streaming descriptors that
  a camera lists after the endpoint are found (upstream #371 by @wrouesnel).
- **A control that the camera does not have returns `UVC_ERROR_NOT_SUPPORTED`.**
  The typed controls, such as `uvc_get_pantilt_abs()`, crashed when the camera had
  no camera terminal or processing unit. A short answer is now `UVC_ERROR_IO`; it
  was a positive byte count, or 0, which callers took for success. That includes
  `uvc_get_ctrl_len()` and the power mode functions (upstream #368 by @drinkcat,
  first reported in #85 by @avilleret).
- **Three leaks are closed:** `uvc_find_devices()` without a match (upstream #339,
  reported in #165 by @hunterkiller11), `uvc_get_device_list()` with a device whose
  descriptor cannot be read (upstream #345), and `uvc_free_frame()` for a frame of
  size 0 (upstream #366), all by @drinkcat.
- **Frames name their camera.** `uvc_frame_t.source` was always NULL (upstream #352
  by @drinkcat, reported in #268 by @platinum78).
- **MJPEG can be decoded to BGR** with `uvc_mjpeg2bgr()` or `uvc_any2bgr()`
  (upstream #318 by @damijans, #351 by @drinkcat). A JPEG whose size is not the
  frame's size is refused; before, a larger one was written past the end of the
  output (upstream #323 by @drinkcat).
- **New formats and lookups:** I420 (20) and NV21 (21), `uvc_frame_format_for_guid()`
  and `uvc_get_spec_version()` (upstream #314 and #319 by @damijans and @drinkcat),
  `uvc_stream_get_current_ctrl()` (upstream #202 by @jksiezni), and the id `Y8  ` for
  GRAY8 (upstream #353 by @drinkcat). An id of all zeros no longer matches a group of
  formats (upstream #354 by @drinkcat).
- **Whole-rate requests use the first match.** If a camera lists I420 before YUY2
  at the requested size and frame rate, `uvc_get_stream_ctrl_format_size()` with
  `UVC_FRAME_FORMAT_UNCOMPRESSED` can now select I420 instead of YUY2.
  `uvc_any2bgr()` cannot convert I420. Ask for `UVC_FRAME_FORMAT_YUYV` to get YUY2.
- **An exact-interval request can match two streams where it matched one.**
  `uvc_get_stream_ctrl_format_size_interval()` then returns `UVC_ERROR_INVALID_MODE`.
  This happens for `UVC_FRAME_FORMAT_UNCOMPRESSED` on a camera that offers the size and
  interval in YUY2 and also in I420 or NV21, and for GRAY8 on one that offers them as
  both `Y800` and `Y8  `. In the first case, ask for the format itself.
- **The printed listings show an MJPEG format's flags as `flags`.** They are kept now,
  and share a byte with the bits per pixel of the other formats.
- **Status reports:** the attributes 3 and 4 of UVC 1.5 have names, and a reserved
  value is reported as `UVC_STATUS_ATTRIBUTE_UNKNOWN` (upstream #346 by @drinkcat).
- **Build:** CMake 3.21 or newer is required. New options are `DISABLE_JPEG`,
  `ENABLE_WARNINGS`, `WARNINGS_AS_ERRORS`, `LIBUVC_INSTALL` and
  `LIBUVC_PACKETS_PER_TRANSFER_MAX`, which refuses values outside 1 to 32.

What stays different from upstream 0.0.10:

- **Power mode constants keep 0x0b and 0x1b,** because built programs contain them.
  Upstream renumbered them to 0 and 1. `uvc_set_power_mode()` now sends the camera
  the 0 or 1 of the specification for either spelling and refuses anything else with
  `UVC_ERROR_INVALID_PARAM`; before, it sent the value as it was, which names no mode.
  `uvc_get_power_mode()` still returns the whole byte. The new
  `uvc_get_power_mode_bitmap()` returns the same byte under its own type.
- **`uvc_device_descriptor_t.bcdUVC` keeps its name.** It has never been filled. Use
  `uvc_get_spec_version()`.
- **An MJPEG picture of the wrong size is refused before it is decoded.** Upstream
  refuses it afterwards. By then a progressive picture had been read into memory for
  the size it claims: 519 bytes that claim 4096x4096 took 49 MB.
- **An MJPEG frame whose output size does not fit in `size_t` is refused** with
  `UVC_ERROR_NO_MEM`. Upstream's size wraps to a small one. On a system with 32-bit
  sizes, the decoder then wrote past the end of the buffer.
- **An MJPEG picture whose data ends early is refused** with `UVC_ERROR_OTHER`.
  Upstream converts it and makes up the missing part. A complete picture that lacks only
  its end marker still converts, with three exceptions. These are refused because the
  decoder can't tell whether something is missing: arithmetic-coded pictures, lossless ones
  in several scans, and progressive ones that stop before full precision. The extra bytes,
  wrong restart numbers and odd headers in `mjpeg.odd_pictures` still convert.
- Upstream's tests are built with `LIBUVC_BUILD_GTEST`, not `BUILD_TESTING`, and
  sanitizers with `LIBUVC_SANITIZE`, not `ENABLE_SANITIZERS`. The number of transfers
  is set at run time, not by CMake. The Android example is left out.

Our suite now covers the MJPEG decoder too, and CI builds and tests the library
without JPEG. Damijan Skvarc (@damijans) wrote the BGR output (upstream #235, #236),
Reini Urban (@rurban) the option to leave JPEG out (upstream #287), and Nicolas
Boichat (@drinkcat) the size check and the tests that ours follow (upstream #323).

### Changed

- UVC 1.5 cameras now receive 48-byte probe and commit requests instead
  of 34 bytes. A nonempty `GET_CUR` reply shorter than 26 bytes now
  returns `UVC_ERROR_IO`. Based on libuvc/libuvc#187 by Johannes Schlatow
  (@jschlatow).

- Automatic negotiation accepts larger payloads without relaxing explicit
  limits or start-time bandwidth checks. Based on libuvc/libuvc#292 by
  soonwon jang (@soonwonjang); reported in #282 by @fbzhong.

- **A stream that stops delivering frames says so.** Once payloads are dropped,
  and the bytes of eight maximum-size frames pass without a published one, the
  library warns once on stderr, and `uvc_stream_get_frame()` returns
  `UVC_ERROR_IO` until a frame is published. Close and reopen the stream to
  recover. Frame callbacks receive only frames unless the stream was started
  with `UVC_STREAM_NOTIFY_LOSS` (see Added).
- **Polls report a running stream whose last transfer has ended.** After an
  unplug, or once libusb had refused to submit every request again,
  `uvc_stream_get_frame()` kept returning success without a frame, and a blocking
  call could wait forever. Once the last transfer ends, polls return any unread
  frame first, then `UVC_ERROR_IO`. While transfers end one by one, a waiting
  call can first return success with no frame. Stopping or closing the stream
  is not a loss, and a restart ends it.
- **Eight stalled requests in a row report a lost stream.** A halted endpoint
  ends every request with a stall, often with no data, so the byte limit
  counted nothing and polls kept returning success with no frame. The eighth
  consecutive stall now reports the loss as the byte limit does, without the
  stderr warning. A request that completes, times out or overflows starts the
  count again. The library still resubmits and does not clear the halt.
- **A restart keeps progress toward a loss report.** Stopping and starting the
  same stream handle cleared the count of dropped bytes, so a program that
  restarted it often enough never saw a report. A restart now clears the counts
  of bytes and stalls only after a loss was reported.
- **Compressed frames arrive whole even if the camera states its sizes too low.** An
  MJPEG, H.264 or H.265 frame that did not fit `dwMaxVideoFrameSize` was published cut
  off at that size, and the rest could follow as a second frame without a start. Now
  its buffer grows. A bulk payload that goes past `dwMaxPayloadTransferSize` is read on,
  request by request, until the camera ends it. This doesn't depend on the camera model.
  - Above four bytes per pixel, or 128 MiB, nothing of the frame is published, one sequence
    number is consumed, and stderr names the limit once per stream handle. The eighth such
    frame since the stream started or last published a frame reports a lost stream, as the
    byte limit does.
  - After a full request the library checks whether the next one begins a payload. If it
    can't tell, it drops the frame. This check never ends, whatever the camera did before. A
    frame that fills its request exactly, with no empty packet after it, is published with the
    next one, so a camera that fills every request gets each frame published one frame later.
  - A camera that splits its frames at the stated payload size has to show it: with two headers
    in a row, or with one that repeats the time stamp of the frame. Until then a split frame is
    dropped. This can cost one frame after a mode is set.
    `docs/frames.md` lists what can't be told apart.
  - If a camera leaves out the empty packet and two frames share a request, both are dropped.
    They were published as one before. That can still happen if the header of the second frame
    isn't standard, for example longer than its flags declare, and the camera has never used
    one like it.
  - If one request ends two frames, the client gets both.
  - After a loss, a camera that fills every request is found again at the start of a frame. The
    library waited for a request that ends short before, which such a camera never sends.
  - After a start, the rest of an old payload is no longer taken for a frame, and nothing in it
    is taken for the end of one. One exception: a rest of 3 to 17 bytes right after the stream
    was opened can still come out, as a frame of four bytes at most.
  - Compressed bulk requests ask for whole USB packets and have no time limit. The limit of
    5 seconds counted from the submission, so it could cut the payloads of a slow camera.
  - Isochronous payloads are read as before. Only the frame buffer grows. Raw formats are
    unchanged.
- **A compressed frame ends at its EOF or at the next change of frame ID,** no longer as soon
  as it reaches the stated size. A camera that sends neither gets no compressed frames and is
  reported lost.
- **A restart of the same stream handle never delivers the end of a frame whose
  start it missed.** Stopping the host does not stop the camera.
- **A payload size of 0 is no longer replaced by the descriptor's bit rate.**
  When the camera answered 0 for `dwMaxPayloadTransferSize`, the probe used the
  frame's `dwMaxBitRate`, which counts bits per second, as the payload size in
  bytes that sizes bulk requests and picks the isochronous altsetting. A 0 from
  `GET_MAX` now sets no limit on the camera's `GET_CUR` answer, and a 0 from
  `GET_CUR` keeps the size that was proposed. A camera that answers 0 to both
  now fails to start with `UVC_ERROR_INVALID_MODE`. This replaces the
  descriptor part of the A7 fallback in ceralive-v0.0.7.3.

### Added

- **CI treats warnings as errors** with GCC and Clang and checks the generated controls.
  The extra warnings and statement-safe debug macros are based on libuvc/libuvc#376 by
  Nicolas Boichat (@drinkcat), commit `743a729f`.

- **Opt-in loss reports for frame callbacks.** `libuvc.h` adds
  `UVC_STREAM_NOTIFY_LOSS` (0x02). Pass it as the flags of
  `uvc_start_streaming()` or `uvc_stream_start()`, and the frame callback is
  also called with a NULL frame, on its usual thread, when a poll would report
  a loss: the byte limit, eight oversized compressed frames, eight stalled
  requests or the end of the last transfer. Reports not yet delivered can merge
  into one, and stopping or restarting the stream drops them. Check for NULL
  before reading the frame, and ask another thread to reopen the stream: the
  callback must not call libuvc. Flags 0 and 1 (the reserved low bit) still
  deliver only frames, and nothing else in the ABI changes.

- **`uvc_get_stream_ctrl_format_size_interval()` requests one exact frame
  interval.** Whole frames per second cannot name 29.97 (333667) or 59.94
  (166833). The new function takes the descriptor interval, refuses one that the
  camera does not offer or that several different streams offer, and returns the
  interval the camera answered with, or 0 if it gave none.
  `uvc_get_stream_ctrl_format_size()`, the structures and the SONAME are unchanged.

- **CI fails on a memory leak.** A new job runs the whole suite with
  AddressSanitizer and LeakSanitizer. `libuvc.sanitizer.leak_is_reported` exists
  only in such builds: it leaks on purpose and passes only if the leak is
  reported. The library is unchanged.

- **CI runs saved inputs through the descriptor and payload parsers.** The clang
  job builds upstream's two fuzz targets and replays `test/corpus/`, and a nightly
  job fuzzes each target for five minutes, starting from the inputs that earlier
  nights found. The targets now also cover interface
  numbers with gaps, descriptors after the endpoint, compressed pictures over the
  camera's limit, pictures that only a new frame ID ends and more metadata than
  its buffer holds. They fail if a published picture is longer than its limit, or
  if a compressed one that does not fit is published at all. The library is
  unchanged.

- **A kernel-driver reattach that survives an exit running no user code.**
  Every earlier fix in this file hardens a path inside `uvc_close()`. A holder
  killed with `SIGKILL` — or `SIGSEGV`, or the systemd watchdog's `SIGABRT` —
  executes none of them, and the kernel does not re-probe a UVC interface when
  usbfs's claim is dropped at fd-close, so both interfaces stay at
  `driver = NONE` indefinitely and only a manual `uvcvideo/bind` or a USB
  unbind/bind recovers the camera. Measured on an RK3588 board with a DJI Osmo
  Pocket 3: 10 kills across three unrelated holder processes, 10 wedges, none
  self-recovering; the same processes stopped with `SIGTERM`, which lets
  `uvc_close()` run, recovered 3/3.

  Nothing inside the dying process can fix that, because the defining property
  of the failure is that the dying process runs nothing. So the reattach now
  happens outside it. `uvc_claim_if()` forks a helper on the first claim
  (double-forked, so it is reparented to init and the host is never handed a
  `SIGCHLD` it did not ask for) and keeps the write end of a pipe. The helper
  waits for that pipe's EOF — which the kernel delivers when the last write end
  closes, and the kernel closes a dying process's descriptors unconditionally —
  then reopens the device by its usbfs path, checks it is still the same device
  (bus addresses are reused), and issues the `USBDEVFS_CONNECT` that
  `libusb_attach_kernel_driver()` would have issued, retrying while the kernel
  answers `EBUSY` because the helper wakes while the dead process's descriptors
  are still being torn down.

  A normal teardown disarms each interface as it hands the driver back, so the
  helper wakes with nothing to do. The guard is a backstop, not a second
  teardown path.

  It is also what makes the quarantine paths whole. A quarantining `uvc_close()`
  cannot release anything — libusb still owns a URB on the interface, and
  releasing it either re-creates the usbfs-eviction defect below or makes
  `uvcvideo` probe with the streaming interfaces still held and register no
  video node. It therefore leaves the guard armed and undestroyed, which turns
  the quarantine from a permanently wedged camera into a leak bounded by the
  process lifetime.

  Fail-safe by construction: the helper holds no reference to the device while
  it waits, so a helper that dies leaves behaviour exactly as it was before this
  change, never worse. Linux-only, and configurable:

      cmake .. -DLIBUVC_REATTACH_GUARD=OFF

  Fifteen regression cases cover it, four of which really do `SIGKILL` a forked
  victim, since a test that calls a cleanup function proves nothing here. CI
  builds and tests the `OFF` variant too.

### Fixed

- **`uvc_close()` no longer gives a stream's interface back too early.** With a stream
  still open, it released that interface and handed its driver back before it had
  stopped the status transfer, and did so even when the transfer never ended and the
  handle had to be kept. The status transfer now stops first. If the handle is kept,
  because of that transfer or of any stream's, no interface is released and all stay
  armed for the reattach helper. `uvc_stream_close()` is unchanged.
- **NV12, NV21, I420 and P010 with an odd width or height are refused at start.**
  `uvc_stream_start()` returned success and no frame was ever delivered. It now returns
  `UVC_ERROR_INVALID_MODE`.
- **Running out of memory leaves an output frame as it was.** The converters lost its
  old image block, and `uvc_duplicate_frame()` crashed when the metadata did not fit.
  Both return `UVC_ERROR_NO_MEM` and the frame can be used again. The one exception is a
  picture of 0 bytes, which can free the old block.
- **`uvc_duplicate_frame()` leaks no metadata.** For an output that does not own its
  data, it allocated a block that nobody freed. It now copies the metadata only into a
  buffer of the caller that is large enough, and otherwise sets `metadata_bytes` to 0.
  A picture without metadata no longer keeps that of the one copied before.
- **`DISABLE_JPEG` also works in a project that uses libjpeg itself.** An embedded
  libuvc still linked it. The installed CMake package now finds the thread library that
  the static library needs.

- **A stream that cannot start says why.** When libusb refused the first
  request, `uvc_stream_start()` cleaned up but always returned `UVC_ERROR_IO`. It
  now returns the cause: `UVC_ERROR_NO_DEVICE`, `UVC_ERROR_NO_MEM`,
  `UVC_ERROR_BUSY`, `UVC_ERROR_ACCESS` or `UVC_ERROR_IO`, and `UVC_ERROR_OTHER` for
  anything else. Based on libuvc/libuvc#328 by Nicolas Boichat (@drinkcat).
  @ChienliWang (libuvc/libuvc#299) and @Jobians (libuvc/libuvc#326) reported it.

- **`uvc_open()` fails if its event thread cannot start.** The result of
  `pthread_create()` was ignored, so the camera opened and never delivered a
  frame, and closing it joined a thread that did not exist. The open now returns
  `UVC_ERROR_NO_MEM` and leaves no handle, claim, transfer or armed reattach guard.
  The thread starts before the status request is submitted, so nothing is in
  flight when it fails.

- **A SuperSpeed camera's packet size is not guessed when memory runs out.**
  `uvc_stream_start()` ignored that answer when it read the endpoint's companion
  descriptor, and took the smaller packet size of the endpoint itself. It now
  returns `UVC_ERROR_NO_MEM` before it selects the streaming interface.

- **Stopping the event thread no longer races with it.** Closing the last camera
  set a plain integer that the thread, and libusb, read at the same time. The
  flag is now atomic and private to libuvc, and an interrupt wakes the thread. It
  waits for events for one second at most, in case another thread that handles
  events takes that interrupt. This needs libusb 1.0.21 or newer; CMake and
  `libuvc.pc` now refuse an older one.

- **`uvc_init()` reports that it is out of memory.** It used its new context
  without checking the allocation, so a failed one crashed the caller. It now
  returns `UVC_ERROR_NO_MEM` without starting libusb.

- **Running out of memory while finding or opening a camera is an error, not a
  crash.** `uvc_get_device_list()`, `uvc_find_device()`, `uvc_find_devices()`,
  `uvc_get_device_descriptor()`, `uvc_open()` and `uvc_wrap()` used the result of
  most allocations unchecked. They now return `UVC_ERROR_NO_MEM`, leave the output
  unset and give back everything they had taken. That includes a lack of memory that
  libusb reports, which was ignored or became `UVC_ERROR_IO`. A search never passes
  over a camera that it had no memory to read, and never returns a partial list.

- **An endpoint count without endpoints no longer crashes.** libusb before 1.0.30
  can report a number of endpoints with no array, when a camera's descriptors are
  cut short. `uvc_open()` and `uvc_stream_start()` read the array anyway. Such a
  camera now opens without a status endpoint, and an altsetting without the array
  is passed over. If no other fits, the start returns `UVC_ERROR_INVALID_MODE`.

- **A failed claim hands back only a driver that libuvc took.** When an interface
  had no kernel driver, for example because another process held it through usbfs,
  a failed `uvc_claim_if()` still tried to attach one. The kernel refused, and the
  reattach guard stayed armed for an interface this process never had. Now nothing
  is attached and the guard is disarmed. A driver that an earlier claim or release
  could not return is still owed: the next failed claim tries again, with or without
  the guard, and the guard stays armed until the driver is back.

- **A negative whole rate is refused.** `uvc_get_stream_ctrl_format_size()`
  divided by the rate, so a negative one wrapped into an interval of about seven
  minutes, which a wide enough range accepted and sent to the camera. A
  negative rate now matches no frame, and the call returns
  `UVC_ERROR_INVALID_MODE`.

- **`uvc_get_stream_ctrl_format_size()` stops at a failed claim.** It ignored
  a streaming interface it could not claim, for example one another program
  held, and still sent the probe, so it could return success for an interface
  this process does not hold. It now returns the claim's error, such as
  `UVC_ERROR_BUSY` or `UVC_ERROR_NO_DEVICE`, and sends nothing, as
  `uvc_get_stream_ctrl_format_size_interval()` already did.

- **Stopping a stream leaves no request or poll behind.** A request that
  completed while `uvc_stream_stop()` ran could be submitted again after Stop
  had cancelled the others. An untimed `uvc_stream_get_frame()` could sleep
  forever if it checked the stream just before Stop, or while a start was
  failing. Resubmission and the poll's check now hold the lock under which
  Stop and start change the stream's state. A poll already waiting returns
  success with no frame when the stream stops, and a later one returns
  `UVC_ERROR_INVALID_PARAM`.

- **New stream settings no longer disturb a poll that is still running.** A thread
  waiting in `uvc_stream_get_frame()` when the stream stops can still be copying the
  last frame, or not have run yet, when `uvc_stream_ctrl()` sets a new control. A new
  frame size freed the buffer during such a copy, and a poll that ran after it could
  return an empty frame that the camera never sent. A new mode of the same size gave
  the last frame the new mode's width and height. `uvc_stream_ctrl()` now replaces the
  buffers and stores the control under the lock that polls hold. Every successful call,
  even with the same settings, drops a frame that no poll has returned yet, and the late
  poll returns success with no frame. `uvc_stream_get_current_ctrl()` now copies the
  control under the same lock, so another thread never reads half of a change.

- **Polls keep returning frames after the frame sequence wraps.** The 32-bit
  sequence number goes from 4294967295 to 0 after about 2.3 years at 60 frames
  per second, and `uvc_stream_get_frame()` compared it with less-than, so it
  stopped returning frames. It now only checks that the number changed.

- **A bulk stream starts only on a bulk IN endpoint of its interface.**
  `uvc_stream_start()` submitted requests to the stream's endpoint address even
  when the interface did not list it, or listed it as an OUT or interrupt
  endpoint. It now returns `UVC_ERROR_INVALID_MODE` before allocating a request.
  The address must match exactly, including its direction bit.

- **Unusual descriptors are refused instead of crashing the caller.**
  `uvc_get_stream_ctrl_format_size()` divided by zero when an interval range had a
  step of 0, or when a rate of 0 was requested from a range. On x86 that ended the
  process; on AArch64 the division gives 0 and the frame was skipped. Such a frame
  is now passed over on every processor, with nothing claimed or sent for it. If
  no other frame of that size serves the rate, the call returns
  `UVC_ERROR_INVALID_PARAM`. A range with a step of 0 still offers its minimum,
  and a rate of 0 still takes the first entry of a list. `uvc_stream_start()` used
  the interface number as a position in the configuration: a number past the end
  read out of bounds, and a gap in the numbering took the packet size of another
  interface. It now finds the interface by its number and returns
  `UVC_ERROR_INVALID_PARAM` if there is none. `uvc_claim_if()` and
  `uvc_release_if()` return the same error for an interface number above 31, which
  the 32-bit record of claims cannot hold.

- **Opening a camera reads its descriptors by number and within their length.**
  `uvc_open()` used an interface number as a position in the configuration. A
  camera whose numbers have a gap was refused or got another interface's formats,
  and its controls went to the wrong interface. An interface without altsettings
  listed before the control interface, or a frame descriptor before any format,
  crashed the caller, and most descriptor parsers read past a short descriptor.
  Interfaces are now found by number, and a descriptor too short for its fields
  makes the open return `UVC_ERROR_INVALID_DEVICE`. A broken still image
  descriptor is ignored, and so is one that is not class-specific.
  `uvc_print_diag()` divided by zero for an interval of 0; it now prints a rate
  of `1/0`, as it already did for intervals above one second. Closing a camera
  also frees its selector units, which were leaked.

- **A stream takes its limits and packet size from its own interface and
  endpoint.** A camera that reports no frame size or payload limit got the one of
  the first interface with the same format and frame index, which can belong to
  another stream. At start, any endpoint with a SuperSpeed companion set the
  packet size, so an unrelated one listed first could oversize every request or
  make the start fail with `UVC_ERROR_INVALID_MODE`. Now only the stream's own
  endpoint counts. Without it, or without room for the negotiated payload, the
  start is refused before an altsetting is selected or a transfer allocated.
  `uvc_find_frame_desc()` still returns the first match on any interface.

- **No frames after closing a camera and opening one again on the same context.**
  When libuvc owned the USB context, closing the last device left the stop
  flag set. The next event thread exited immediately, so streaming could
  start without delivering a frame. Upstream tracked this in libuvc/libuvc#227.
  Paul Golmann fixed it here using Damijan Skvarc's idea from libuvc/libuvc#224:
  clear the flag before starting a new thread. A quarantined device keeps its
  existing thread. `libuvc.event_thread.reopen_services_events` checks event
  handling across three starts and closes with synthetic handles on one context.

- **The reattach helper deadlocked at birth in any host that also registers a
  `pthread_atfork()` handler.** glibc's `fork()` runs every fork handler
  registered anywhere in the process, in the child, on every call — it does not
  matter which library called `fork()` or why. `cerastream` links libuvc next to
  libsrt, whose child handler (`srt::CUDTUnited::cleanupAtFork`) locks an SRT
  mutex; a `fork()` carries only the calling thread into the child, so whenever
  another SRT thread held that mutex at the instant of the guard's fork it was
  locked in the child with no thread left alive to release it.

  Captured by attaching gdb to a stuck child on an RK3588 board:
  `pthread_mutex_lock` ← `srt::CUDT::closeInternal` ← `CUDTUnited::cleanupAllSockets`
  ← `CUDTUnited::cleanupAtFork` ← `fork` ← `uvc_reattach_guard_create`, with
  `strace` showing an untimed `FUTEX_WAIT_PRIVATE`. `helper_main()` never ran, so
  nothing was reattached **and** nothing was closed: the child kept the ~99
  descriptors the fork had copied — the usbfs node, the ALSA capture device, the
  MPP encoder — and ignored every `SIGTERM`, so the next run found its audio
  device busy and its camera taken. systemd logged `Found left-over process …
  in control group while starting unit` on essentially every restart.

  `uvc_reattach_guard_create()` now creates both processes with a raw `clone(2)`
  system call. `fork(2)` is defined as `clone(2)` with flags of just `SIGCHLD`,
  and glibc's `__run_fork_handlers()` is reached only from the `fork()` wrapper,
  so this is the same process creation with none of the handlers. The double-fork
  topology, the `waitpid()` handshake and everything `helper_main()` does are
  unchanged. `libuvc.reattach.rebinds_despite_a_foreign_atfork_handler` locks it
  down by registering exactly such a handler in the victim and holding its mutex
  hostage on a second thread across the fork.

- **A failed interface claim left the interface with no kernel driver, in a
  process that was alive and well.** `uvc_claim_if()` detaches the kernel driver
  and claims the interface in two separate kernel calls, and rolled back
  neither. A detach that succeeded followed by a claim that failed — a busy
  device, a kernel racing the same interface — therefore left the interface
  bound to nothing, and nothing came back for it: `uvc_release_if()` skips any
  interface absent from `devh->claimed`, so the driver stayed off for the rest
  of the process's life. No kill and no crash were involved. Measured on an
  RK3588 board as a partial claim (`5-1:1.0=usbfs`, `5-1:1.1=NONE`) that
  persisted **83 seconds** with nothing killed, ending in the watchdog cycle
  that the reattach guard above exists to break.

  The window is wider in practice than the code suggests, because the claims are
  split across two moments: `uvc_open()` claims only the VideoControl interface,
  and the VideoStreaming interface is claimed later, at stream negotiation.

  `uvc_claim_if()` now undoes its own detach. A claim that fails is followed by
  the `libusb_attach_kernel_driver()` the release path would have made, so the
  interface is handed back immediately rather than at process exit. The caller
  still receives the claim's error — what happened to the driver afterwards is
  not the caller's business.

  The backstop's arming moved with it. An interface is armed **before** the
  detach instead of after a successful claim, because it is the detach, not the
  claim, that makes this process the reason the interface is unbound. It is
  disarmed again on every path out of `uvc_claim_if()` that does not end in a
  claim: a detach that failed took nothing, and a claim that failed is only
  disarmed once the driver is genuinely back — a hard reattach failure stays
  armed so the helper repairs it once this process is gone. Same rule
  `uvc_release_if()` already applied.

  Three new regression cases lock it down, all reproducing the defect first.
  With `LIBUVC_REATTACH_GUARD=OFF` the reattach on claim failure still runs; only
  the arm/disarm bookkeeping compiles out, so the `OFF` build gets the repair
  without the backstop.

- **`uvc_close()` left the camera's kernel driver detached, so `/dev/videoN`
  never came back.** Two independent teardown defects, both reproduced on a
  Rockchip RK3588 board with a DJI Osmo Pocket 3:

  1. **The VideoControl status interrupt transfer was never stopped.**
     `uvc_open_internal()` submits it when the VideoControl interface carries a
     status interrupt endpoint (optional in UVC, but present on most cameras),
     and `_uvc_status_callback()` re-arms it after every completion.
     `uvc_close()` never cancelled or freed it, so it kept re-arming while the
     close released that same interface and handed it back to `uvcvideo`. The
     resubmission then reached usbfs on an interface the process no longer
     claimed:

     ```
     usb 5-1: usbfs: process 104350 (...) did not claim interface 0 before use
     ```

     usbfs re-claims the interface on that path, evicting the driver that had
     just been reattached, and the following `libusb_close()` drops the claim
     without rebinding anything — leaving the interface with no driver at all.
     `uvc_close()` now cancels the transfer and waits, bounded
     (`LIBUVC_STATUS_STOP_TIMEOUT_MS`, default 500 ms), before touching any
     interface. A new `status_mutex` makes the callback's stopping-check and its
     resubmission one critical section with that stop, so a resubmission cannot
     slip between them. A drain that times out quarantines the handle exactly as
     a wedged stream already does, rather than freeing memory libusb still
     references.

  2. **Only the VideoControl interface was released.**
     `uvc_get_stream_ctrl_format_size()` claims the streaming interface before
     it probes and returns `UVC_ERROR_INVALID_MODE` without releasing it, and
     `uvc_stream_open_ctrl()`'s failure path frees the stream handle without
     releasing it either — so any failed negotiation orphaned that interface
     until `libusb_close()` dropped the usbfs fd, which does not rebind a kernel
     driver. `uvc_close()` now releases every interface still in `devh->claimed`,
     **VideoControl last**: reattaching the driver to VideoControl is what makes
     `uvcvideo` probe the whole function, and that probe claims the
     VideoStreaming interfaces itself, so releasing control first made it log
     `No streaming interface found for terminal N` and register no video node.

  Cameras whose VideoControl interface exposes no status endpoint (e.g. the RØDE
  HDMI-to-USB-C) never submitted the transfer and are unaffected by (1); their
  teardown is byte-identical.

  Covered by four new hardware-independent CTest cases
  (`libuvc.teardown.*`) that `--wrap` the libusb entry points into an ordered
  operation log and drive the real `uvc_close()`.

- **Data race and use-after-free in the teardown fix above.** The stop path was
  correct in shape but not actually synchronized, and both defects are on the
  same `uvc_close()` the entry above added:

  1. **`status_xfer_submitted` was shared across threads as bare `volatile`.**
     It is written by `_uvc_status_callback()` on the libusb event thread and
     read by `uvc_stop_status_xfer()` on the closing thread. Three of those
     accesses sat outside `status_mutex`: the callback's terminal-status clear,
     the closing thread's poll loop, and `uvc_free_devh()`'s check. `volatile`
     supplies neither atomicity nor any happens-before edge — C classifies the
     concurrent accesses as a data race outright, and on the weakly-ordered
     aarch64 this fork ships on, the closing thread can observe the flag clear
     while the callback's earlier stores are still invisible, then free both the
     transfer and the handle out from under it. Every read and write of
     `status_xfer_submitted` and `status_xfer_stopping` is now made holding
     `status_mutex`, and both lost their misleading `volatile`. The bounded drain
     takes and drops the mutex per iteration rather than spanning its sleep;
     holding it would block the very callback it waits for. The flag is also set
     BEFORE `libusb_submit_transfer()` in `uvc_open_internal()` instead of after,
     so a callback that completes while the opening thread is still between the
     two statements can no longer have its clear overwritten with a stale 1.

  2. **A cancel returning `LIBUSB_ERROR_NOT_FOUND` was treated as drained.**
     libusb documents that code as *"not in progress, already complete, **or
     already cancelled**"* — and in the last case the completion callback has not
     run yet. `uvc_stop_status_xfer()` returned success immediately, so
     `uvc_close()` went on to release the interface, free a transfer whose
     cancellation was still pending (undefined behaviour by libusb's own
     contract) and free the `devh` that the pending callback dereferences.
     `_uvc_status_callback()` is now the only thing that clears
     `status_xfer_submitted`, and the existing bounded wait plus quarantine is
     the only exit — so a callback that never arrives degrades to the safe,
     already-designed leak instead of a use-after-free.

  No deadlock is introduced. The lock order is uniform and one-way —
  `status_mutex` first, libusb entry points under it, never the reverse — and
  libusb invokes transfer callbacks from its event-handling thread with no
  internal transfer lock held, with cancellation documented as asynchronous, so
  there is no path back into `status_mutex` from inside libusb.

  Covered by a new `libuvc.race.close_races_status_callback` case that drives the
  real `uvc_close()` against a real libusb event thread over repeated iterations,
  by `libuvc.teardown.cancel_not_found_still_drains`, and by a new
  `LIBUVC_SANITIZE` CMake option with a CI job that fails on any ThreadSanitizer
  report. On the pre-fix code TSan reports data races in `_uvc_status_callback()`
  and `uvc_free_devh()`, a heap-use-after-free in `_uvc_status_callback()`, and a
  destroy-of-a-locked-mutex in `uvc_free_devh()`.

- **Teardown release order is now covered on a generic interface layout.** The
  original cases all used VideoControl at interface 0 with at most one
  VideoStreaming interface — the reproduction device's shape, which a release
  loop that merely special-cased index 0 would also have satisfied.
  `libuvc.teardown.sparse_interfaces_control_released_last` and
  `libuvc.teardown.high_index_interfaces_released` drive a nonzero VideoControl
  index with three scattered VideoStreaming interfaces, at low and high indices.
  No production change; the existing logic was already generic.

## ceralive-v0.0.7.9

### Fixed

- **Reject inconsistent UVC descriptor lengths before parser dispatch.** The
  VideoControl and VideoStreaming descriptor scanners now return
  `UVC_ERROR_INVALID_DEVICE` for a declared length below the three-byte header
  or beyond the remaining descriptor bytes. The hardware-independent CTest
  gate covers zero, short, and oversized synthetic descriptors for both paths.

## ceralive-v0.0.7.8

Security/correctness hotfix on top of `ceralive-v0.0.7.7`. Fixes a
use-after-free in `uvc_exit()`'s iteration over `ctx->open_devices`. Unlike
rounds 1–4 (which are specific to the stop-timeout quarantine feature), this is
a **pre-existing, general fork/upstream defect** — it reproduces on any context
with two or more devices open, with or without a quarantine — that was surfaced
by the round-3/round-4 review of this exact function. Off any single-device or
already-closed path: no behavior change.

### Fixed

- **Use-after-free iterating `ctx->open_devices` in `uvc_exit()`** (fork commit —
  see tag `ceralive-v0.0.7.8`). `uvc_exit()` walked the open-device list with a
  plain `DL_FOREACH`:

      DL_FOREACH(ctx->open_devices, devh) {
        uvc_close(devh);
      }

  `DL_FOREACH(head, el)` expands to `for(el=head; el; el=el->next)` — it reads
  `el->next` in the loop's **increment step, which runs after the body**.
  `uvc_close()`, on its NORMAL (non-quarantine) path, `DL_DELETE`s `devh` from
  `ctx->open_devices` and then `uvc_free_devh(devh)`s it. So once the body has
  freed the current node, the next iteration's `el->next` read dereferences freed
  memory — a genuine use-after-free, reproducible whenever `uvc_exit()` runs with
  two or more devices open on the same context. It also interacts with the
  quarantine feature: a context carrying one quarantined device (already unlinked
  and intentionally leaked) plus one other live, normally-open device hits exactly
  this UAF when the live device's normal close frees it and the loop then reads
  its `next`.

  The fix mirrors `uvc_stop_streaming()`'s existing `DL_FOREACH_SAFE` over
  `devh->streams` (where `uvc_stream_close()` frees `strmh` the same way):

      uvc_device_handle_t *devh, *devh_tmp;

      DL_FOREACH_SAFE(ctx->open_devices, devh, devh_tmp) {
        uvc_close(devh);
      }

  `DL_FOREACH_SAFE(head, el, tmp)` caches `el->next` in `tmp` **before** the body
  runs, so freeing `el` in the body is safe. Only the iteration macro changed; the
  round-3 quarantine guard (`if (ctx->has_quarantined_device) { …; return; }`)
  after the loop is unchanged in position and logic. An exhaustive sweep of every
  remaining `DL_FOREACH(` (non-`_SAFE`) call site in `src/*.c` confirmed this was
  the only one whose loop body frees or deletes the current element; the rest
  (`uvc_already_open`, `uvc_num_devices`, the diagnostic and descriptor-inventory
  walks) are read-only iterations that never mutate the list they traverse.

  Verified with the round-3/round-4 fork-level ASan/LSan harness extended with two
  scenarios: **T8** — quarantine device A (stop-timeout, so A is unlinked and the
  handler thread kept alive), reopen device B normally on the same context, then
  `uvc_exit()`; and **T9** — the fully-normal case, two devices open with no
  quarantine at all, then `uvc_exit()`. Both are clean on the fixed build (T9 is
  LSan-clean: both devices and the context are freed). A revert-check against
  `ceralive-v0.0.7.7` reproduces a `heap-use-after-free` at `init.c` in `uvc_exit`
  (freed by `uvc_free_devh`) in **both** scenarios — proving the tests are
  non-vacuous and that the defect is not quarantine-specific. T4–T7 pass
  identically on both trees, confirming the fix is surgical.

## ceralive-v0.0.7.7

Security/correctness hotfix on top of `ceralive-v0.0.7.6`. Completes the
quarantine philosophy established in rounds 1–3 — *once a context has been
quarantined, never touch its handler thread's lifetime again* — by closing the
one remaining `uvc_close()` path that still could. Off any healthy-device path:
byte-identical behavior for currently-working devices.

### Fixed

- **Surviving event-handler thread wrongly killed by a later normal close on a
  quarantined context** (fork commit — see tag `ceralive-v0.0.7.7`). The
  `ceralive-v0.0.7.6` fix quarantines the **UVC context** (`has_quarantined_device`)
  when `uvc_stream_stop()`'s bounded wait times out with libusb transfers still
  outstanding, deliberately leaving the per-context `_uvc_handle_events()` thread
  alive (joining a wedged dead device would reintroduce the unbounded hang the
  bounded wait removed) and never clearing the flag (a leaked outstanding transfer
  may still reference `ctx->usb_ctx`). But the **normal** (non-quarantine) path of
  `uvc_close()` still had its original last-device branch —

      if (ctx->own_usb_ctx && ctx->open_devices == devh && devh->next == NULL) {
        ctx->kill_handler_thread = 1;
        libusb_close(devh->usb_devh);
        pthread_join(ctx->handler_thread, NULL);
      }

  — **not** gated on `!ctx->has_quarantined_device`. After a quarantine on device
  A, a reconnect can reopen device B on the same context (round 3 correctly
  suppresses a duplicate handler thread, since A's survivor already services the
  whole libusb context). If B is then closed **normally** — e.g. negotiation or
  stream-start failed before any streaming, so `uvc_stream_stop()` never timed out
  for B and B carries no quarantined stream — `uvc_close(B)` sees B as the only /
  last open device (`open_devices == B && B->next == NULL`) and TRUE-branched into
  `kill_handler_thread = 1` + `pthread_join()`, **killing the surviving handler
  thread round 3 deliberately kept alive**. Because `has_quarantined_device` is
  never cleared, `uvc_open_internal()`'s spawn guard (`&& !has_quarantined_device`)
  then never starts a replacement thread on that context — so every subsequent
  transfer submitted on it never completes, silently breaking all future event
  servicing for the remaining lifetime of the context, with no error surfaced.

  This is reachable from the plugin's real reconnect path: `gst_libuvc_h264_src_
  reconnect()` reuses the element's `uvc_context` across retries, and a reopen
  after a quarantine event that fails negotiation or stream-start calls
  `uvc_close()` on exactly the only-open-device it just opened.

  The fix adds `&& !ctx->has_quarantined_device` to that last-device condition, so
  once a context has been quarantined `uvc_close()` never again sets
  `kill_handler_thread` or joins `ctx->handler_thread`; it takes the `else` branch,
  which still `libusb_close()`s the closing device's **own** USB handle (B's
  resources — USB handle, device ref, parsed info — are fully released as before)
  while sparing only the **shared** surviving handler thread. On a context that was
  never quarantined the branch is byte-identical to before: the last normal close
  still kills and joins the thread, and `uvc_exit()` still `libusb_exit()`s and
  `free()`s the context (no leak). This is the last `kill_handler_thread` /
  `pthread_join(ctx->handler_thread)` site in the library; every other reference to
  the handler thread is either the thread body reading the flag (`init.c:89`) or a
  spawn already gated on `!has_quarantined_device` (`device.c` call site) — so no
  ungated path to killing the shared thread remains. The bounded-wait guarantee is
  preserved (no new join of a possibly-wedged thread is introduced).

  Verified with the round-3 fork-level ASan/LSan harness extended with a new
  scenario (T7): quarantine device A on a context; reopen device B on the same
  context (asserting no duplicate handler thread, per round 3); close B **normally**
  (bounded, no timeout); assert the handler thread is still alive and still
  servicing events (`kill_handler_thread == 0`, a live-thread event-loop probe keeps
  advancing, and a third reopened device C still finds exactly one handler thread).
  A revert-check against `ceralive-v0.0.7.6` reproduces the defect in the same
  scenario — `kill_handler_thread == 1` after the normal close and the event-loop
  probe freezes (the surviving thread joined/killed) — proving the test is
  non-vacuous. Both builds are LSan-clean on the unaffected paths (T4/T5/T6).

## ceralive-v0.0.7.6

Security/correctness hotfix on top of `ceralive-v0.0.7.5`. Extends the round-1
stream-handle and round-2 device-handle quarantines up one more level — to the
**UVC context** and its libusb context / event-handler thread — off any
healthy-device path (byte-identical streaming behavior for currently-working
devices). Fixes a context/thread lifetime hazard the round-2 fix did not cover.

### Fixed

- **Use-after-free / race on the libusb context and duplicate event-handler
  thread after a quarantined close** (fork commit — see tag `ceralive-v0.0.7.6`).
  The `ceralive-v0.0.7.5` fix quarantines (intentionally leaks) the *device*
  handle `devh` when `uvc_stream_stop()`'s bounded wait times out with libusb
  transfers still outstanding. But that quarantine branch of `uvc_close()`
  returns **without** the normal "last device" `kill_handler_thread` +
  `pthread_join()` sequence (joining a wedged event thread would reintroduce the
  unbounded hang the bounded wait removed), so the per-context event thread
  `_uvc_handle_events()` is **still looping** on `ctx->usb_ctx` /
  `ctx->kill_handler_thread` afterward. Two hazards followed from that:

  1. **`uvc_exit()` (the plugin `stop()` path).** After the `DL_FOREACH` close
     loop, `uvc_exit()` unconditionally called `libusb_exit(ctx->usb_ctx)` then
     `free(ctx)` — tearing the libusb context and the `uvc_context_t` struct out
     from under the still-running handler thread. Every `_uvc_handle_events()`
     iteration dereferences both, so this is a use-after-free / race on the
     libusb context itself, reachable on every plugin `stop()` after a quarantine.
  2. **`uvc_open_internal()` (the plugin `reconnect()` path).** It spawns a
     handler thread whenever `ctx->own_usb_ctx && ctx->open_devices == NULL`. The
     quarantine unlinks the only device, emptying `open_devices`, so a reconnect
     reopening a device on the **same** context would start a **second**
     `_uvc_handle_events()` thread — two threads calling
     `libusb_handle_events_completed()` on one libusb context.

  A new `has_quarantined_device` flag on `struct uvc_context` closes both.
  `uvc_close()`'s quarantine branch sets it. `uvc_exit()` then checks it and, if
  set, **leaks the context** — skipping `libusb_exit()` and `free(ctx)` —
  mirroring the strmh/devh quarantine leaks so the running handler thread only
  ever reads live, never-freed memory. `uvc_open_internal()`'s handler-thread
  spawn gains `&& !dev->ctx->has_quarantined_device`, so a reconnect never starts
  a duplicate thread: the surviving first thread already services the whole
  libusb context — `_uvc_handle_events()` operates at the libusb-context level,
  not per-device — including any newly-opened device. The flag is never cleared:
  once any device on a context has been quarantined, a leaked outstanding
  transfer may still reference `usb_ctx`, so the context can never be safely torn
  down. The bounded-wait guarantee is preserved (`uvc_exit()` still returns
  immediately, never joining a wedged thread). The normal path is unchanged:
  `uvc_close()` fully frees `devh`, then `uvc_exit()` (`has_quarantined_device`
  clear) still `libusb_exit()`s and `free()`s the context — no leak.

  Full `ctx → dev → devh → strmh` object-graph reachability was re-traced: in the
  quarantine path nothing in that chain (nor `usb_ctx` / `usb_devh`) is freed once
  the context is leaked, so there is no further dangling chain a late callback or
  the lingering handler thread could dereference.

  Verified with a fork-level ASan/LSan harness driving the real `uvc_exit()` and
  the real handler thread (`_uvc_handle_events`) on a quarantined context:
  `uvc_exit()` returns promptly and does not free the context (the handler thread
  and a main-thread probe read live memory, ASan-clean); a reconnect spawns no
  duplicate handler thread (exactly one ever created); the normal path fully frees
  the context (LSan-clean). A revert-check against `ceralive-v0.0.7.5` reproduces
  the exact use-after-free — ASan `heap-use-after-free READ` in
  `_uvc_handle_events` (`init.c:89`), freed by `uvc_exit` (`init.c:148`) — proving
  the test is non-vacuous.

## ceralive-v0.0.7.5

Security/correctness hotfix on top of `ceralive-v0.0.7.4`. Extends the round-1
stream-handle quarantine to the **device handle**, off any healthy-device path —
byte-identical streaming behavior for currently-working devices. Fixes a second,
deeper use-after-free that the round-1 fix did not cover.

### Fixed

- **Use-after-free of the device handle on the stop-timeout / late-completion
  path** (fork commit — see tag `ceralive-v0.0.7.5`). The `ceralive-v0.0.7.4`
  fix quarantines (intentionally leaks) the *stream* handle `strmh` when
  `uvc_stream_stop()`'s bounded wait times out with libusb transfers still
  outstanding, so a late `_uvc_stream_callback()` lands on live memory. But
  `strmh->devh` — the `uvc_device_handle_t` — is a **separate** object, and
  `uvc_close()` still freed it via `uvc_free_devh()` after `uvc_stop_streaming()`
  returned, regardless of any quarantined stream. A late completion that arrives
  as `LIBUSB_TRANSFER_COMPLETED` (real data can still land after
  `libusb_cancel_transfer()` — cancellation is asynchronous) re-enters
  `_uvc_process_payload()`, which dereferences `strmh->devh->is_isight`
  (`stream.c:740`/`:754`) **before** it checks `strmh->running`. Freeing `devh`
  in `uvc_close()` therefore left that dereference reading freed memory — a
  use-after-free of the same severity class as the round-1 defect and
  CVE-2026-1991.

  `uvc_stream_close()` now sets a `has_quarantined_stream` flag on `strmh->devh`
  whenever it quarantines a stream. `uvc_close()`, after `uvc_stop_streaming()`
  returns, checks that flag: if set, it **quarantines the device handle too** —
  intentionally leaking `devh` and everything it owns (the USB handle, the libusb
  device reference, the parsed device info) instead of running
  `uvc_release_if()` / `libusb_close()` / `uvc_unref_device()` /
  `uvc_free_devh()`. The handle is still unlinked from `ctx->open_devices` first
  (safe: a late callback reaches `devh` only via `transfer->user_data -> strmh ->
  devh`, never by walking `open_devices`; the unlink keeps `uvc_exit()` / a later
  `uvc_close()` from re-visiting or double-freeing the quarantined handle).
  Skipping `libusb_close()` also avoids closing a USB handle with a transfer
  still outstanding and avoids joining a possibly-wedged event-handler thread —
  preserving the bounded-wait guarantee (never hang forever on a dead device).
  The common fast-cancel path still fully frees **both** `strmh` and `devh` (no
  leak). The quarantine is a small, rare, bounded leak that occurs only on a
  genuinely dead device whose cancelled transfers never completed.

  Verified with a fork-level ASan/LSan harness driving the real `uvc_close()` on
  a stuck-stream device: the round-1 stream quarantine still holds (bounded, late
  `CANCELLED` callback ASan-clean); the normal path fully frees both handles
  (LSan-clean); `uvc_close()` on a stuck-stream device does **not** free `devh`
  and a late `LIBUSB_TRANSFER_COMPLETED` callback dereferencing
  `strmh->devh->is_isight` afterward is ASan-clean; and a revert-check against
  the round-1-only code (`ceralive-v0.0.7.4`) reproduces the use-after-free at
  `_uvc_process_payload()` (`stream.c:740`), freed by `uvc_free_devh()`
  (non-vacuous — round 1 alone is insufficient).

## ceralive-v0.0.7.4

Security/correctness hotfix on top of `ceralive-v0.0.7.3`. One targeted fix in
`src/stream.c`, off any healthy-device path — byte-identical streaming behavior
for currently-working devices. Fixes a use-after-free introduced by the
interaction of the `ceralive-v0.0.7.3` bounded stream-stop (A5, `ab49e21`) with
`uvc_stream_close()`'s unconditional teardown.

### Fixed

- **Use-after-free in `uvc_stream_close()` on the A5 stop-timeout path**
  (fork commit — see tag `ceralive-v0.0.7.4`). A5 made `uvc_stream_stop()` return
  `UVC_ERROR_TIMEOUT` after a bounded wait instead of hanging when a
  dead/unplugged device's cancelled transfers never complete (a wedged libusb
  event thread). On that timeout the `strmh->transfers[i]` slots stay non-NULL
  and libusb still holds the handle via each pending transfer's `user_data`.
  `uvc_stream_close()` discarded the stop result and unconditionally freed
  `strmh`, destroyed its `cb_mutex`/`cb_cond`, and freed its buffers — so a late
  `_uvc_stream_callback()` firing for a still-live transfer dereferenced freed
  memory and locked a destroyed mutex (a use-after-free of the same severity
  class as CVE-2026-1991).

  `uvc_stream_close()` now scans the transfer slots under `cb_mutex` after
  `uvc_stream_stop()` returns. The handle is unconditionally unlinked from
  `devh->streams` (safe: `_uvc_stream_callback()` reaches the handle only via
  `transfer->user_data`, never by walking the list, and unlinking keeps
  `uvc_close()`'s `uvc_stop_streaming()` sweep from re-visiting it). If any
  transfer slot is still non-NULL, the handle is **quarantined** — intentionally
  leaked, with its mutex/cond/buffers left valid — so a late completion lands on
  live memory instead of freed memory; otherwise the original full free/destroy
  sequence runs unchanged. The quarantine is a small, rare, bounded leak that
  occurs only on a genuinely dead device whose cancelled transfers never
  completed; the common fast-cancel path still fully frees the handle (no leak).
  A5's bounded-wait guarantee (never hang forever on a dead device) is preserved.

  Verified with a fork-level ASan/LSan harness driving `uvc_stream_close()` on a
  stuck stream (never-completing cancel): close returns within A5's ~5 s bound,
  a late `_uvc_stream_callback()` fired afterward is ASan-clean, the fast-cancel
  path is LSan-clean, and a revert-check against the pre-fix code reproduces the
  use-after-free inside `_uvc_stream_callback()` (non-vacuous).

## ceralive-v0.0.7.3

Hardening release. Audited, individually-verified backports from upstream
`libuvc` PRs and the `pupil-labs` / `saki4510t` forks, each landed as a single,
fork-style-adapted commit on `hardening/v0.0.7.3` (branched from `eae7f49`, tag
`ceralive-v0.0.7.2`). Every change is either off-by-default or a pure robustness
guard — no negotiated default changes and byte-identical streaming behavior for
currently-working devices. Each entry cites its **fork-commit SHA** and upstream
provenance. Backlog IDs (A1–A14) and their durable evidence dispositions are
recorded in `docs/evidence/uvc-camera-compat-stability.md`. The focused
hardware-independent assertions live in `tests/` and are enforced by the
blocking regression gate in `.github/workflows/build.yml`.

### Added

- **Runtime-configurable USB transfer-buffer count** (A2 — fork `001e8d3`;
  upstream PR #291 by Pierre Bodilis (@pbodilis) `7620d2f`, with `a100ee7` by
  lguarda). New public API
  `uvc_set_transfer_buffers(uvc_device_handle_t *devh, uint8_t count)`
  (`include/libuvc/libuvc.h`, implemented in `src/stream.c`). The count is stored
  on the device handle and latched by the next `uvc_start_streaming()` /
  `uvc_stream_start()`, sizing the transfer allocation/submit loops. `count == 0`
  (the default, unset state) preserves the prior byte-identical behavior of
  allocating `LIBUVC_NUM_TRANSFER_BUFS` (100) buffers; a non-zero value is clamped
  to `[2, 100]`. Setting the count while a stream on the handle is already running
  is rejected with `UVC_ERROR_BUSY`. The API is pinned device-handle-level rather
  than the PR's global `uvc_stream_set_default_number_of_transport_buffers()`
  setter, and the static transfer arrays are retained (only the loop bounds are
  made configurable). No SONAME change; the existing `uvc_start_streaming()`
  signature is unchanged.

### Fixed

- **Retry USB alt-setting once on transient failure** (A1 — fork `3195bbc`;
  upstream PR #293 by Artyom Beilis (@artyom-beilis) `212b85d`).
  `uvc_stream_start()` now retries
  `libusb_set_interface_alt_setting()` (bounded loop, UVC_DEBUG-logged) before
  failing, so a stream start that loses a single alt-setting negotiation to a
  transient USB error recovers instead of aborting. A persistently failing call
  still propagates the original libusb error via the pre-existing `goto fail`.

- **Free frame-metadata buffer in `uvc_stream_close()`** (A3 — fork `3195bbc`;
  upstream PR #275 by yangsiyu (@yangyagami), and its later duplicate PR #295
  `ca65b0b`, which was the one picked). The per-frame metadata buffer
  (`strmh->frame.metadata` / `meta_outbuf`) was never freed on stream teardown,
  leaking on every open→start→stop→close cycle. It is now freed alongside
  `frame.data` in a guarded-free block.

- **Fail loudly on zero submitted transfers** (A2 — fork `001e8d3`; upstream
  PR #291). `uvc_stream_start()` previously treated `transfer_id >= 0` as success
  in its submit-failure path, so a device that accepted *no* transfers reported
  success and then delivered no frames. The test is now `transfer_id > 0`: when at
  least one transfer is submitted the un-submitted remainder is freed and
  streaming continues with fewer buffers, but when zero transfers are submitted
  the allocated transfers are freed and `UVC_ERROR_IO` is returned.

- **Repair degenerate frame descriptors** (A4 — fork `5df5401`; saki4510t
  `328d14d`). During frame-descriptor parsing in `src/device.c`, a
  `dwMaxVideoFrameBufferSize == 0` (seen on some DJI action cameras) is now
  repaired to a sane fallback, and a `dwDefaultFrameInterval` that is zero or
  outside `[dwMinFrameInterval, dwMaxFrameInterval]` is clamped into range;
  UVC_DEBUG-logged. The guard is strict on the degenerate cases only —
  already-sane descriptors are left byte-identical.

- **Bounded wait in `uvc_stream_stop()`; no more indefinite teardown hang**
  (A5 — fork `ab49e21`; pupil-labs `c534e3d`, upstream PR #59 / issue #152). The
  indefinite `pthread_cond_wait` on transfer cancellation is replaced with a
  bounded `pthread_cond_timedwait` (~1 s per iteration, ~5 s cap) that returns
  `UVC_ERROR_TIMEOUT` if cancellations never complete, while still marking the
  stream stopped so `uvc_stream_close()` can proceed. Transfers still in flight
  are not freed (the d3318ae invariant is preserved); the fast-cancel path is
  unchanged.

- **Zero `GET_MAX` payload fallback** (A7 — fork `69c7da8`; upstream PR #277
  and issue #276 by Noah Dorfman (@NoahDorfman00)). When a device's `GET_MAX` returns
  `dwMaxPayloadTransferSize == 0` during stream negotiation, the negotiated
  control now falls back to the `GET_CUR`/descriptor value instead of propagating
  a zero payload size. Composes with the existing `f4af02a` smaller-max-payload
  handling with no double-handling.

- **Corrupt / oversized payload guards** (A9, subsumes A8 — fork `69c7da8`;
  upstream PR #184 + PR #212 by r00t (@r00t-) + saki4510t `9e95b8a`). One coherent
  superset patch
  in the payload/frame path: (1) bounds-check PTS/SCR reads in
  `_uvc_process_payload` before dereferencing (`variable_offset + 4 <= header_len`,
  else zero); (2) grow/realloc guard in `_uvc_populate_frame` to
  `max(hold_bytes, height*step)` with an explicit `return` on allocation failure
  (the fork's `UVC_EXIT` is a no-op in non-debug builds), zero-filling any short
  tail and copying only `hold_bytes` — the DJI/compressed `step == 0` zero-size
  tolerance from A4 is preserved; (3) a `frame_had_errors` flag on
  `struct uvc_stream_handle` set on the payload error bit and on non-zero packet
  status, suppressing delivery of the whole corrupt frame to the callback. The
  three already-present guards (overflow clamp, per-payload error-bit skip,
  per-packet status skip) were kept, not duplicated.

- **Preserve VC-header `dwClockFrequency`** (A12 — fork `9874f4c`; pupil-labs
  `92d2f82`, `74e7a96`). `uvc_parse_vc_header()` now reads `dwClockFrequency`
  into the control-interface info for the `0x0110` and `0x0150` bcdUVC cases
  (previously left zeroed), and `uvc_query_stream_ctrl()` stops zeroing it during
  stream-control parsing. Plumbing only — the clock is not surfaced onto frames
  and there is no PTS behavior change (see the plugin's `scr-investigation.md`).

### Not backported (audit-confirmed already-equivalent)

The following backlog items were evaluated and deliberately **not** landed —
each is already covered by the fork's current state or is out of the fork's
scope. Verdicts are from the todo-1 equivalence audit, independently
re-verified against the branch HEAD.

- **A6 — Composite-device control interface routing** (pupil-labs `9004351`):
  the fork already routes unit control requests to the parsed VideoControl
  interface number (`info->ctrl_if.bInterfaceNumber`, set from the interface
  scan, not hard-coded to 0). The fork base is already at pupil-labs's
  post-fix state; re-picking would be a no-op.
- **A10 — `get_device_descriptor` robustness** (upstream `e001f04`): already
  present as commit `eae7f49` (its message records "+ backport e001f04"); the
  `uvc_scan_control` TIS-detection guard is byte-for-byte equivalent.
- **A11 — Detach only an active kernel driver** (upstream PR #224 by Damijan
  Skvarc, @damijans): covered by `uvc_claim_if()`, which tries to detach the driver
  and accepts the error codes that say none was active. This is what serves a camera
  opened with `uvc_open()`. The auto-detach set by fork commit `2f32812` applies only
  to a handle passed to `uvc_wrap()`. (Corrected with the v0.0.10 merge: this entry
  used to credit the auto-detach for both.)
- **A13 — `libusb_device` refcount leak** (saki4510t `2596242`): the
  libuvc-portion hunk is comment-only for `uvc_ref_device`/`uvc_unref_device`
  (already correct in the fork) and otherwise touches only the Android-JNI
  `uvc_get_device_with_fd`, which does not exist in this fork. The real leak fix
  lives in Android libusb, out of scope. A 1000× enumerate/free loop is
  ASan/LSan-clean, confirming no pre-existing leak.
- **A14 — Double-probe workaround** (upstream issue #242): implemented in the
  plugin (`gstlibuvch264src`) as an opt-in `QUIRK_DOUBLE_PROBE` vid:pid quirk
  seam that ships with an empty table — not a libuvc fork change.

## ceralive-v0.0.7.1

### Added

- **UVC 1.5 header acceptance.** `uvc_parse_vc_header()` (`src/device.c`) now
  accepts `bcdUVC == 0x0150` in addition to `0x0100`/`0x0110`. Newer UVC devices
  (including some DJI action cameras) report UVC 1.5 and were previously rejected
  with `UVC_ERROR_NOT_SUPPORTED`. Pure additive parser fix; applied
  unconditionally.

- **H.265/HEVC format support.** Added `UVC_FRAME_FORMAT_H265` to
  `enum uvc_frame_format` (`include/libuvc/libuvc.h`), included it in the
  `UVC_FRAME_FORMAT_COMPRESSED` group, registered the `H265` fourcc GUID in the
  format table, and handled it in `_uvc_populate_frame()` (`src/stream.c`).
  Required for H.265 UVC streams. Ported from upstream BELABOX; applied
  unconditionally.

### Changed

- **Kernel-driver auto-detach is now configurable.** `uvc_wrap()`
  (`src/device.c`) calls `libusb_set_auto_detach_kernel_driver(usb_devh, 1)` so
  libuvc can claim interfaces already bound to the `uvcvideo` kernel driver. This
  call is now gated by a build option:

  | Option | Default | Effect |
  |--------|---------|--------|
  | `LIBUVC_AUTO_DETACH_KERNEL_DRIVER` | `ON` | Auto-detach the kernel driver when claiming UVC interfaces (current DJI/UVC capture behavior). |
  | `LIBUVC_AUTO_DETACH_KERNEL_DRIVER=OFF` | — | Do not auto-detach; the consumer manages kernel-driver detach itself. |

  The default is `ON`, preserving prior behavior. The option is surfaced to
  `src/device.c` via the generated `libuvc_config.h`
  (`#cmakedefine01 LIBUVC_AUTO_DETACH_KERNEL_DRIVER`), so disabling it compiles
  the `libusb_set_auto_detach_kernel_driver()` call out entirely.

  ```sh
  # Opt out of auto-detach:
  cmake .. -DLIBUVC_AUTO_DETACH_KERNEL_DRIVER=OFF
  ```
