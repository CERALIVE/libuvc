# CeraLive/libuvc

This is the **CeraLive** fork of `libuvc`, maintained for the
[`gstlibuvcsrc`](https://github.com/CERALIVE/gstlibuvcsrc) GStreamer
capture element (DJI action cameras and UVC H.264/H.265 devices).

**Forked from `libuvc/libuvc` at SHA `68d07a00e11d1944e27b7295ee69673239c00b4b`
(v0.0.7). Last merged upstream release: v0.0.10
(`0cdcd62f93e4f37bdce5ebd729cd7fcabc402f24`).** We merge upstream's release tags
with a merge commit and never rebase onto them. We do not follow upstream's `main`
between releases. `docs/upstream/ledger-v0.0.10.md` says what happened to every
upstream commit, where this fork differs on purpose, and how to merge the next tag.
See `CHANGELOG.ceralive.md` for the list of CeraLive changes.

CeraLive changes on top of upstream:

1. **UVC 1.5 clock** — `uvc_parse_vc_header()` also reads `dwClockFrequency` when
   `bcdUVC == 0x0150` (unconditional, additive).
2. **H.265/HEVC format support** — `UVC_FRAME_FORMAT_H265` enum, GUID
   registration, and frame handling (unconditional, additive).
3. **Configurable kernel-driver auto-detach** — `uvc_wrap()` calls
   `libusb_set_auto_detach_kernel_driver()`, gated by the CMake option
   **`LIBUVC_AUTO_DETACH_KERNEL_DRIVER` (default `ON`)**. The default
   preserves DJI/UVC capture behavior. To opt out (manage detach yourself):

       cmake .. -DLIBUVC_AUTO_DETACH_KERNEL_DRIVER=OFF

4. **Kernel-driver reattach that survives an uncatchable exit** — detaching a
   driver is undone by a userspace call in the release path, so a process killed
   with `SIGKILL`/`SIGSEGV`/`SIGABRT` never undoes it and leaves both UVC
   interfaces with `driver = NONE` for good. libuvc now forks a small helper
   when it first claims an interface; the helper's wakeup is the pipe EOF the
   kernel delivers on the arming process's death, whatever killed it, and it
   re-probes the interfaces that are still armed. That helper is created with a
   raw `clone(2)`, not `fork()`: glibc's `fork()` runs every `pthread_atfork()`
   handler registered anywhere in the process, so in a host that also links
   libsrt the child ran SRT's handler and blocked forever on an SRT mutex a
   now-vanished thread had held — never reaching the helper, and keeping every
   descriptor the fork had copied until something `SIGKILL`ed it. Gated by the
   CMake option
   **`LIBUVC_REATTACH_GUARD` (default `ON`, Linux only)**:

       cmake .. -DLIBUVC_REATTACH_GUARD=OFF

   See `include/libuvc/reattach_guard.h` for the mechanism and its fail-safe
   properties, and "Device teardown contract" below for how it relates to
   `uvc_close()`.

5. **Exact frame intervals** — `uvc_get_stream_ctrl_format_size_interval()`
   requests 29.97 or 59.94 frames per second by its descriptor interval
   (additive). See "Exact frame intervals" below.

6. **Frames with a detected loss are dropped**: a frame with a payload that the library
   sees was lost or damaged, and a compressed frame larger than the camera's own limit. A
   raw frame that is only short is still published, padded with zeros. A stream that keeps
   losing data is reported as lost. See "Frame delivery" below.

7. **MJPEG pictures whose data ends early are not converted**: upstream converts them
   and makes up the missing part. See "MJPEG conversion" below.

No physical camera has been qualified with this version yet. `CHANGELOG.ceralive.md`
says what to check.

The library remains **BSD-3-Clause**; see `LICENSE.txt`. CeraLive additions are
also BSD-3-Clause. No license change.

---

`libuvc` is a cross-platform library for USB video devices, built atop `libusb`.
It enables fine-grained control over USB video devices exporting the standard USB Video Class
(UVC) interface, enabling developers to write drivers for previously unsupported devices,
or just access UVC devices in a generic fashion.

## Getting and Building libuvc

Prerequisites: You will need `libusb` 1.0.21 or newer and [CMake](http://www.cmake.org/) 3.21 or newer installed.

To build, you can just run these shell commands:

    git clone https://github.com/CERALIVE/libuvc
    cd libuvc
    mkdir build
    cd build
    cmake ..
    make && sudo make install

and you're set! If you want to change the build configuration, you can edit `CMakeCache.txt`
in the build directory, or use a CMake GUI to make the desired changes.

`ENABLE_WARNINGS` enables `-Wall -Wextra` by default with GCC and Clang. Warnings are
non-fatal unless you set `-DWARNINGS_AS_ERRORS=ON`. CI uses that option with and
without JPEG, and checks the short-header warning with debug messages enabled.

Run `bash tests/check-controls.sh` from the repository root to compare the outputs of
`python3 src/ctrl-gen.py -i standard-units.yaml` (modes `def`, `decl` and `yaml`) with
`src/ctrl-gen.c`, the marked declarations in `include/libuvc/libuvc.h` and the YAML
itself. The check requires one ordered marker pair and writes only to temporary files.

`LIBUVC_INSTALL` (on by default) generates the install rules. A project that uses libuvc with
`add_subdirectory()` and builds libusb itself, providing it as a target of its own, has to turn
it off: libuvc's installed CMake package could not refer to that target.

`LIBUVC_PACKETS_PER_TRANSFER_MAX` (1 to 32, default 32) is the maximum number of isochronous
packets in one USB transfer. If starting a stream fails with `submiturb failed, errno=12`
(ENOMEM), lower it, e.g. `cmake .. -DLIBUVC_PACKETS_PER_TRANSFER_MAX=8`. The number of transfers
is set at run time instead, with `uvc_set_transfer_buffers()`.

`DISABLE_JPEG` (off by default) leaves out the MJPEG decoder and the libjpeg dependency.

`BUILD_EXAMPLE` enables the example program. `BUILD_TEST` enables `uvc_test`, an
interactive OpenCV demo that needs a real UVC camera and a display; it is not the
automated test suite. `BUILD_TESTING` enables the default-off, hardware-independent
Linux CTest suite. It also needs Bash, Python 3 and PyYAML (`python3-yaml` on Debian).
Configure, build, inspect, and run its static build with:

    cmake -S . -B build/regression \
      -DCMAKE_BUILD_TYPE=Debug \
      -DCMAKE_BUILD_TARGET=Static \
      -DBUILD_SHARED_LIBS=OFF \
      -DBUILD_EXAMPLE=OFF \
      -DBUILD_TEST=OFF \
      -DBUILD_TESTING=ON
    cmake --build build/regression --parallel
    ctest --test-dir build/regression --show-only=json-v1 \
      | jq -e '.tests | length == 189'
    ctest --test-dir build/regression --output-on-failure --no-tests=error

The 189 cases are grouped as generated (3: `current`, `stale`, `missing_marker`),
descriptor (36: `h264`, `h265`,
`truncated_format`, `truncated_frame`, `degenerate_h26x`,
`scanner_vc_header_short`, `scanner_vc_oversized`, `scanner_vc_zero`,
`scanner_vs_header_short`, `scanner_vs_oversized`, `scanner_vs_zero`,
`interface_numbers`, `missing_altsetting`, `descriptor_lengths`,
`missing_format`, `foreign_descriptor`, `high_values`, `diag_intervals`,
`format_intervals`, `no_match`, `unreadable_device`, `no_camera_terminal`,
`encoding_unit`, `after_endpoint`, `parser_short_block`, `format_fields`,
`diag_depth`, `format_depth`, `null_endpoint_control`, `alloc_sweep_open`,
`alloc_sweep_wrap`, `alloc_sweep_list`, `alloc_sweep_find`,
`libusb_no_mem_open`, `libusb_no_mem_list`, `libusb_no_mem_find`),
negotiation (24: `h264`, `h265`, `near_match`, `probe_set_error`,
`probe_size_lengths`, `probe_size_answers`, `probe_size_short`, `probe_size_max`,
`payload_commit_explicit_empty`, `payload_commit_sizes`, `payload_commit_start`,
`payload_commit_unknown_max`,
`probe_get_error`, `interface_fallback`, `exact_interval`, `exact_refusal`,
`exact_competing`, `exact_readback`, `exact_set_error`, `exact_get_error`,
`integer_rates`, `integer_refusal`, `null_format_id`, `format_ids`),
transfer (3: `terminal_statuses`, `retry_success`, `retry_failure`), frame (82:
`raw`, `compressed`, `metadata`, `image`,
`wait_image`, `meta_failure`, `callback`, `open_buffers`, `sync`, `transfer`,
`buffer`, `thread`, `submission`, `bounds`, `boundaries`, `wire_bounds`,
`oversize_bulk`, `oversize_iso`, `oversize_split`, `oversize_markerless`,
`oversize_loss`, `oversize_notify`, `oversize_loss_short`,
`oversize_notify_short`,
`error_eof`, `error_fid`, `iso_damage`, `iso_orders`, `bulk_orders`,
`damage_callback`, `delayed_callback`,
`damage_poll`, `damage_delayed`, `damage_stop`, `retry_regressions`,
`bulk_timeouts`, `iso_timeouts`, `restart`, `late_completion`, `bulk_rest`,
`spec_bulk`, `spec_iso`, `bulk_sync`, `header_fields`, `stream_lost`,
`restart_inside`, `header_warning`, `live_bulk`, `live_iso`,
`live_model`, `cost_bulk`, `cost_iso`, `stream_interface`,
`endpoint_budget`, `interface_lookup`, `claim_numbers`,
`transfers_gone_bulk`, `transfers_gone_iso`, `frame_source`, `empty_frame`,
`refused_growth`, `duplicate_metadata`, `duplicate_refused`, `odd_size_start`,
`resize_poll`, `mode_poll`, `current_ctrl`,
`start_cause_no_device`, `start_cause_no_mem`, `start_cause_busy`,
`start_cause_access`, `start_cause_io`, `start_cause_other`,
`thread_failure_first_open`, `thread_failure_reopen`,
`thread_failure_second_device`, `open_status_refused`,
`open_transfer_refused`, `companion_no_mem`, `init_no_mem`,
`null_endpoint_bulk`, `null_endpoint_iso`),
mjpeg (8: `pixels`, `geometry`, `broken_input`, `cut_off`, `odd_pictures`,
`output_size`, `decoder_errors`, `no_memory`),
control (2: `power_mode`, `short_transfer`), status (2: `short_error_packet`,
`reserved_attribute`), teardown (11:
`status_xfer_stops_before_control_release`,
`every_claimed_interface_released_control_last`,
`no_status_endpoint_unchanged`, `sparse_interfaces_control_released_last`,
`high_index_interfaces_released`, `cancel_not_found_still_drains`,
`undeliverable_status_xfer_quarantines`, `linked_stream_released_after_status`,
`quarantined_handle_stays_armed`, `quarantined_status_keeps_linked_stream`,
`quarantined_stream_keeps_other_stream`),
claim (2: `driver_owed_after_detach_error`, `driver_owed_after_missing_driver`),
reattach (12: `rebinds_after_sigkill`, `disarmed_interfaces_are_not_rebound`,
`busy_interface_is_retried`, `rebinds_despite_a_foreign_atfork_handler`,
`connect_ioctl_is_what_libusb_would_issue`,
`claiming_an_interface_arms_the_guard`, `claim_failure_after_detach_reattaches`,
`claim_failure_without_detach_not_found`,
`claim_failure_without_detach_not_supported`,
`claim_failure_without_detach_after_failed_reattach`,
`failed_reattach_after_failed_claim_stays_armed`,
`detach_failure_leaves_nothing_armed`), race
(1: `close_races_status_callback`), and event_thread
(3: `reopen_services_events`, `failed_open_stops_thread`,
`close_stops_thread`).

The fifteen guard cases exist only when `LIBUVC_REATTACH_GUARD` is `ON`; with
`-DLIBUVC_REATTACH_GUARD=OFF` the suite has 174 guard-independent cases, and CI
runs that configuration too so a rollback stays a real rollback. Four of the
reattach cases really do `SIGKILL` a forked victim process — that is the point,
since the defect is defined by cleanup code never running. One of those four
also registers a `pthread_atfork()` handler in the victim and holds its mutex
hostage on a second thread, which is what a host linking libsrt does to the
guard's own fork. The six claim-path cases need no kill at all: they cover a
claim that fails in a process that stays alive, which is a different defect with
the same symptom. What such a process still owes the kernel does not depend on the
guard, so the two `claim` cases run in both configurations.

The eight mjpeg cases exist only when the library can decode JPEG. With
`-DDISABLE_JPEG=ON` the other 181 remain, and CI runs that configuration too.

CI runs this suite without camera hardware on Ubuntu 22.04
and Ubuntu 24.04. It also builds the two projects in `tests/package/`: one links the
installed static library, the other embeds libuvc with `DISABLE_JPEG`. See
`docs/evidence/uvc-camera-compat-stability.md` for its exact scope.

### Upstream's test suite

`LIBUVC_BUILD_GTEST` builds upstream's GoogleTest suite in `test/`. It is separate from
`BUILD_TESTING`, so its cases never count towards the suite above. CI builds it with clang
and two sanitizers, together with the fuzz targets, whose saved inputs run as two more cases:

    cmake -S . -B build/clang \
      -DCMAKE_BUILD_TYPE=Debug \
      -DCMAKE_C_COMPILER=clang \
      -DCMAKE_CXX_COMPILER=clang++ \
      -DCMAKE_BUILD_TARGET=Static \
      -DBUILD_EXAMPLE=OFF \
      -DBUILD_TESTING=OFF \
      -DLIBUVC_BUILD_GTEST=ON \
      -DBUILD_FUZZERS=ON \
      -DLIBUVC_SANITIZE=address,undefined
    cmake --build build/clang --parallel
    ctest --test-dir build/clang --output-on-failure --no-tests=error

`BUILD_FUZZERS` needs clang. A nightly CI job does the fuzzing itself, see
[`test/fuzz/README.md`](test/fuzz/README.md).

### Exact frame intervals

`uvc_get_stream_ctrl_format_size()` takes whole frames per second, which cannot
name 29.97 or 59.94. `uvc_get_stream_ctrl_format_size_interval()` takes the same
arguments with the frame interval in the descriptors' 100 ns units instead:
333667 for 29.97, 166833 for 59.94. It requests that interval only if a frame
descriptor lists it, or if it lies a whole number of steps above the minimum of a
range and within its maximum. A range with a minimum of 0 offers nothing, and one
with a step of 0 offers only its minimum.

When several frame descriptors offer the interval at that format and size, the
first one is used if they differ only in index and in their other intervals. If
they belong to different formats or interfaces, or differ in capabilities, bit
rates, buffer size or line size, the request does not say which stream is meant
and the call returns `UVC_ERROR_INVALID_MODE`. A request refused by these rules
claims no interface and sends nothing to the camera.

Success does not confirm the interval. The control block returns the one the
camera answered with, which can differ from the request; 0 means that the camera
gave none. Compare it before relying on the rate. A stream opened with that 0
commits an interval of 0, and the camera may then choose its own rate or refuse:
put the requested interval back into `dwFrameInterval` first, or give the mode up.

With whole rates, 0 takes the first listed interval. A frame descriptor whose
range cannot answer is passed over: the rate is 0, or the range has a step of 0
and the rate is inside it but not its minimum. If no other descriptor of that size
serves the rate, the call returns `UVC_ERROR_INVALID_PARAM`. Older builds divided
by zero here, which ended the process on x86; on AArch64 they skipped the frame.
If the streaming interface cannot be claimed, for example because another
program holds it, the call returns the claim's error, such as `UVC_ERROR_BUSY`,
and sends nothing to the camera. Older builds sent the probe anyway. A negative
rate matches no frame, so the call returns `UVC_ERROR_INVALID_MODE`; older
builds divided by it and could request an interval of about seven minutes from
a wide range.

Upstream libuvc and older builds of this fork do not have the function. Detect it
with a link check, as for `uvc_set_transfer_buffers()`.

### Frame delivery

A frame is published only if every payload that belongs to it arrived
complete and valid. A header-only EOF closes buffered image data once. A
change of frame ID also closes the previous frame if the camera omitted EOF.
A damaged frame is discarded without replacing the last good image, metadata
or timestamp, and the next good frame is still delivered.

A compressed frame (MJPEG, H.264 or H.265) with more bytes than
`dwMaxVideoFrameSize`, the camera's own limit, is dropped whole. Nothing is
published for it, one sequence number is consumed, and the next good frame is
delivered. The first one is logged once per stream handle on stderr with the
limit, because a camera that reports its limit too low loses every larger
frame, usually the key frames. Only an EOF or a change of frame ID ends a
compressed frame, so one that fills the limit exactly is published at that end.
A raw frame ends at the maximum size, and what its last payload holds past that
is cut off.

A payload is lost when it carries the UVC error bit, when its header length is
under two bytes, longer than the payload or too short for the PTS (4 bytes)
and SCR (6 bytes) fields its flags declare, when a timeout cuts it short, when
a stall or overflow ends its transfer, when its transfer ends the slot, or
when its isochronous packet reports anything but success, empty or not.
Isochronous results are cleared before every submission, so a packet the
backend never reports counts as lost instead of repeating an earlier one. A
lost payload's bytes are never kept. The first payload dropped for a header
too short for its flags is logged once per stream handle on stderr with its
`bHeaderLength` and `bmHeaderInfo`, because a camera that always sends such
headers delivers no frames; record both values for each bench camera when it
is qualified. If a lost payload's header flags arrived, it fails the frame
they name, after any change of frame ID they show, and an EOF there ends that
frame. Otherwise it fails the frame in progress, or the next frame with
content or the next EOF when none is open. It also fails the frame that a
change of frame ID starts before any header shows the open frame continued,
because the lost payload may have been that frame's first one.

Probe and commit requests use 26 bytes before UVC 1.1, 34 bytes from 1.1
and 48 bytes from 1.5. The last 14 bytes of a 1.5 request are zero.
An empty reply leaves the query block untouched. A `GET_CUR` reply of
1 to 25 bytes returns `UVC_ERROR_IO` without changing the block. The
library reads the UVC 1.1 fields only if at least 34 bytes arrive and
takes the clock from the VideoControl header.

A bulk stream starts only if the first altsetting of its interface lists a
bulk IN endpoint at the stream's exact address, direction bit included;
otherwise `uvc_stream_start()` returns `UVC_ERROR_INVALID_MODE` before it
allocates a request. The negotiated payload size is a byte count.
`uvc_get_stream_ctrl_format_size()` accepts a larger payload for the same
format and frame. Start still requires enough isochronous bandwidth.
`uvc_probe_stream_ctrl()` and `uvc_get_stream_ctrl_format_size_interval()`
keep a nonzero proposal as a ceiling. A failed `GET_MAX` or a reply shorter
than 26 bytes leaves that ceiling unknown. A camera
that answers 0 for it to `GET_MAX` sets no limit on its `GET_CUR` answer, and
a 0 from `GET_CUR` keeps the size that was proposed; the frame descriptor's bit
rate is never used instead. A camera that answers 0 to both cannot start:
`uvc_stream_start()` returns `UVC_ERROR_INVALID_MODE`.

If the first request is refused, no frame can follow, so the start fails with
the cause: `UVC_ERROR_NO_DEVICE` after an unplug, `UVC_ERROR_NO_MEM` when the
kernel's limit for USB buffers (`usbfs_memory_mb` on Linux) is reached,
`UVC_ERROR_BUSY`, `UVC_ERROR_ACCESS` or `UVC_ERROR_IO`, and `UVC_ERROR_OTHER` for
anything else. Nothing is left running and no callback is called, so the same
stream can be started again. A stream that gets only some of its requests still
starts. The start also returns `UVC_ERROR_NO_MEM` if it runs out of memory while
it reads a SuperSpeed camera's packet size. `uvc_open()` returns
`UVC_ERROR_NO_MEM` if it cannot start the thread that handles USB events, and holds
nothing afterwards.

Each bulk request asks for the negotiated payload size, so a request that
starts on a payload carries exactly one. A bulk timeout that received nothing
loses nothing, and one that filled the whole request cut nothing off. After
any other bulk request that ended early with bytes, and after any overflow
(its reported length is unreliable), the library cannot tell where the next
payload starts: the camera may send the rest of the cut payload, put that rest
and its next payload in one request, or drop the rest. Until a completed
request ends short of the requested size, which ends a payload, nothing is
parsed. The open frame fails, and the rest of the cut payload is charged to
the next frame with image data, whether or not it arrives; an empty EOF does
not pay that charge.

A cut usually costs two frames: the one it cut and the next one. Until a
request ends short the library reads nothing, so every frame that ends by then
goes unread. Besides those, a cut loses at most four frames: the one before it,
if that had no EOF and the cut payload's header did not arrive; the one it cut;
the next one after the unread frames, if it has the same ID as the frame that
was open; and the charged one. Frames of several payloads whose last one is short leave one
or two unread. Frames of one payload that fills its request leave one unread
per request. An isochronous loss costs at most three frames per lost packet.
`cost_bulk` and `cost_iso` measure these limits.

Cuts are rare only above about 20 payloads per second with the default 100
requests. libusb starts each request's 5 s timeout when it is submitted, so
with a slower camera queued requests expire, and one that expires while a
payload arrives is a cut. Fewer requests (`uvc_set_transfer_buffers()`) lower
that rate in proportion.

No stream that delivers image bytes goes silent without a report. Once the
library drops bytes, it adds up the payloads that may hold image data since
the last frame it published. When they reach the size of eight maximum-size
frames, it reports the stream lost. One loss costs fewer frames than that, even
if some of them end in a full payload, which is legal and shows no payload
start. The limit is the same for every stream handle, whatever headers arrived:
it allows for headers of up to 255 bytes, or half a payload if that is less.
It is a limit, not proof. It bounds the time to the warning, not the bytes
dropped, and frames continue without a reopen if the stream recovers.
Compressed frames are far smaller than the maximum, so many can pass before
the report; a consumer that must react sooner needs its own timeout. A request
that expires part-filled counts only the bytes it received, an overflow counts
as a full request, and empty requests and header-only payloads count nothing.

The eighth compressed frame seen to run past `dwMaxVideoFrameSize` since the
stream started or last published a frame also reports the stream lost, whatever
its payload size and headers. Each counts once, when its first byte past the
limit arrives. Dropped frames that stay within the limit neither count nor start
the count again. The byte limit still applies and can come first, for example
when no frame ends, or after a restart, which keeps the count of bytes.

A running stream is also lost, whatever it received, when its last transfer
ends: each one failed, as after an unplug, or could not be submitted again. No
frame can follow, so this loss lasts until the stream is stopped and started,
or closed. It is not reported while another transfer can still deliver, or when
stopping or closing the stream ends the transfers. After an unplug, close the
device too and open it again. `transfers_gone_bulk` and `transfers_gone_iso`
cover this.

A stream is also lost when eight requests in a row end in a stall, as they do
from a halted endpoint, whether or not they carried bytes. A request that
completes, times out or overflows starts the count again; an empty request or a
timeout is not a stall. The library keeps resubmitting and does not clear the halt.

Only a loss that reaches the byte limit or the eighth oversized frame is also
reported as a warning on stderr. Until the next frame is published, or the
stream is restarted, `uvc_stream_get_frame()` returns `UVC_ERROR_IO` without
waiting, so a loop that ignores the error spins. A frame published before the
loss is still returned first, and a loss that a new frame ends before any poll
saw it is returned once after that frame. A call that is already waiting wakes
when the stream is lost and returns the error. While transfers end one by one,
it can first wake with success and no frame although others can still deliver:
poll again. Stop is not a loss. A call waiting at Stop returns success with no
frame, and one made after Stop returns `UVC_ERROR_INVALID_PARAM`. If the waiting
call runs only after a successful `uvc_stream_ctrl()`, a frame published before
Stop is gone too: it belongs to the old settings. `resize_poll` and `mode_poll`
cover this. Make sure no thread still polls before closing the handle.

By default a frame callback is only ever called with a frame, so a consumer
that uses one sees silence and needs its own timeout. Pass
`UVC_STREAM_NOTIFY_LOSS` as the flags of `uvc_start_streaming()` or
`uvc_stream_start()` to also have it called with a NULL frame, on its usual
thread, when a poll would report a loss. Check for NULL before reading the
frame. Reports not yet delivered can merge into one, and stopping or
restarting the stream drops them. Flags 0 and 1 (the reserved low bit) ask
for no reports, and without a callback the flag changes nothing.

To recover, close and reopen the stream; opening it commits the format again,
which starts the camera's stream. From a callback, ask another thread to do
it: the callback must not call libuvc. Stopping and starting the same handle
also ends a reported loss and clears its count, while a count of bytes or stalls
that has not reached a report is kept. The count of oversized frames always
starts again, because new settings can raise the limit. An unknown payload start
stays unknown either way.

An isochronous transfer that times out or fails also lost whatever the camera
sent after its last reported packet, so it fails the frame in progress or, with
none open, the next one: the library cannot tell whether the camera was idle.
`spec_bulk` and `spec_iso` each drive 10,000 seeded packet sequences, once as a
compressed and once as a raw stream, through an independent model of these
payload rules, with bulk requests where the camera resends, shares or drops the
rest of a cut payload at any byte, and check every parsed request and every
published frame against the generated truth. `live_bulk` and `live_iso` check
without that model that a camera which keeps sending good frames is seen again
after any single loss, or reported lost in time, and `live_model` holds the
payload model to the same rule on the same traces.

Header-only timing and metadata are dropped at a change of frame ID or an
empty EOF; with the same ID they lead the next frame. An undamaged raw frame
that reaches the negotiated maximum size is published at once, so a later error
with the same ID counts as a new dropped attempt. A damaged one waits for an
EOF or a change of frame ID instead: a loss longer than a frame can join two
frames with the same ID, so its size does not show where a frame ends. UVC
requires the ID to change. From a camera that sends neither, a damaged raw frame
never ends, and no compressed frame does: nothing more is published, even after
a single loss, and the stream is reported lost as described above. Reopen it to
get raw frames again. Sequence gaps count dropped attempts.

A restart of the same stream handle counts from sequence 1 with nothing held,
but stopping the host does not stop the camera. A bulk camera waits for
requests and goes on where it was: a frame the stop interrupted fails, an
unpaid loss still applies, and otherwise the next frame is delivered. This
holds even if the frame had only begun with a header-only payload: what
follows with its frame ID is dropped, and a new ID starts a new frame. An
empty EOF before the stop ends the frame, so the next payload starts a new
one, even with the same ID. An
isochronous camera keeps sending during the pause, so the first frame after a
restart is always dropped: it may have begun unseen. The same holds after a
start that failed once it had selected the streaming interface. A camera that
sends neither an EOF nor a changing frame ID delivers its next raw frame only
after a bulk stop between two frames. After a stop inside a frame it may go on
or begin again, and after any isochronous restart it may be anywhere, so nothing
shows where its frames end: none are published, and the stream is reported
lost. Reopen such a camera's stream instead of restarting it. Never reuse a
closed handle, even if a late transfer completes.

### MJPEG conversion

`uvc_mjpeg2rgb()`, `uvc_mjpeg2bgr()` and `uvc_mjpeg2gray()` decode a picture only if its
size is the frame's size. They return `UVC_ERROR_OTHER` for another size, for data that
libjpeg can't decode and for a picture whose data ends early, and `UVC_ERROR_NO_MEM` if
the output doesn't fit. `uvc_any2rgb()` and `uvc_any2bgr()` call the first two. After an
error, don't use the output: part of the picture may have been written.

A complete picture that lacks only its end marker converts, with three exceptions:
arithmetic-coded pictures, lossless pictures in several scans and progressive pictures
that stop before full precision. These are refused, because the decoder can't tell
whether something is missing. The `cut_off`,
`broken_input` and `odd_pictures` cases cover this, except for lossless pictures, which
no test covers.

### Sanitized builds

`LIBUVC_SANITIZE` builds the library **and** the tests with a sanitizer —
instrumenting only the test executable would miss the interesting code, since
the teardown races live in `src/device.c` and run on the libusb event thread:

    cmake -S . -B build/tsan \
      -DCMAKE_BUILD_TYPE=Debug \
      -DCMAKE_BUILD_TARGET=Static \
      -DBUILD_SHARED_LIBS=OFF \
      -DBUILD_EXAMPLE=OFF \
      -DBUILD_TEST=OFF \
      -DBUILD_TESTING=ON \
      -DLIBUVC_SANITIZE=thread
    cmake --build build/tsan --parallel
    ctest --test-dir build/tsan --output-on-failure \
      -R 'libuvc\.(teardown|race|reattach|event_thread)\.|^libuvc\.frame\.(resize_poll|mode_poll|current_ctrl)$'

`libuvc.race.close_races_status_callback` is the case this exists for: it drives
`uvc_close()` against a real libusb event thread, and only an instrumented run
can see a missing happens-before edge between them. `resize_poll`, `mode_poll` and
`current_ctrl` change the stream settings while another thread reads them. Keep the
`-R` filter: most other frame and transfer cases use one thread, and some share the
test's own unlocked globals with a callback thread, so a report can be about the
test rather than this code. A dedicated CI job runs exactly this.

`-DLIBUVC_SANITIZE=address` needs no filter: the wrapped allocators work in a gcc
build. Don't use clang here. It links its sanitizer runtime into the test
executables, where `--wrap` would redirect the runtime's own calls too. Another CI
job runs the whole suite with leak detection on, and any memory error or leak
fails the case. Configure and build it as above, with `build/asan`, then run:

    ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 \
      ctest --test-dir build/asan --output-on-failure

This build has one more case, `libuvc.sanitizer.leak_is_reported`. It loses streams
on purpose and passes only if LeakSanitizer reports them, so a run that cannot see
leaks fails. Fix a reported leak instead of suppressing it. When a test makes the
library quarantine a handle, it hands the handle back to the normal close once its
assertions have run.

`-DLIBUVC_SANITIZE=undefined` needs no filter: another CI job runs the whole suite
with it, and any report fails the case. It catches what an assertion cannot, such
as a shift into the sign bit that still gives the expected value.

### Device teardown contract

`uvc_close()` owns the whole USB teardown and must keep five invariants that are
not visible from the call site — all regression-locked by the
`libuvc.teardown.*`, `libuvc.reattach.*` and `libuvc.race.*` cases:

1. **The VideoControl status interrupt transfer is stopped before any interface
   is released.** It re-arms itself from `_uvc_status_callback()`, so a
   resubmission that lands after the release makes usbfs re-claim the interface
   from the kernel driver it was just handed back to; the final `libusb_close()`
   then leaves it bound to nothing and the camera's `/dev/videoN` never returns.
   `status_mutex` keeps the callback's stopping-check and its resubmission atomic
   against that stop. This includes the interface of a stream that is still open:
   `uvc_close()` ends the stream after the status transfer, and releases its
   interface with the others. `uvc_stream_close()` on its own releases it at once.
2. **Every interface in `devh->claimed` is released, VideoControl LAST.** A
   failed negotiation can leave the streaming interface claimed, and reattaching
   the driver to VideoControl is what triggers `uvcvideo`'s probe — a probe that
   claims the streaming interfaces itself, so it must run after they are free.
   The order is derived from `devh->claimed` and
   `info->ctrl_if.bInterfaceNumber`, never assumed: a UVC function may sit at any
   interface index and expose several VideoStreaming interfaces.
3. **`status_xfer_submitted` and `status_xfer_stopping` are read and written
   ONLY under `status_mutex`, on both threads.** They are shared between the
   closing thread and the libusb event thread. `volatile` (what they used to be)
   gives neither atomicity nor a happens-before edge, so the close could observe
   the transfer "done" and free it — and the handle — while the callback was
   still inside both. The mutex's unlock/lock pair is what orders the callback's
   last write before the free.
4. **A cancel reporting `LIBUSB_ERROR_NOT_FOUND` is still waited out.** libusb
   documents that code as *"not in progress, already complete, or already
   cancelled"*, and in the last of those the completion callback has not run yet;
   freeing the transfer there is undefined behaviour by libusb's own contract.
   `_uvc_status_callback()` is therefore the only thing that ever clears
   `status_xfer_submitted`, and the bounded drain is the only way out of the stop.
5. **Every interface libuvc claims is handed back, on every exit — including the
   ones where `uvc_close()` never runs.** Invariants 1–4 all assume the process
   lives long enough to execute them; `SIGKILL`, `SIGSEGV` and a watchdog's
   `SIGABRT` execute nothing at all, and the kernel does not re-probe an
   interface when usbfs's claim is dropped at fd-close. `uvc_claim_if()`
   therefore arms the interface with the reattach guard **before it detaches the
   driver**, and it is disarmed only where the driver is genuinely back — by
   `uvc_release_if()` on a normal teardown, or by `uvc_claim_if()` itself on a
   claim that never completed. The guard's forked helper does the rest from
   outside the process. `uvc_reattach_guard_destroy()` runs from
   `uvc_free_devh()` — the one place the handle is truly released, and reached
   from neither quarantine path.

   **A claim that fails after its detach succeeded undoes the detach on the
   spot.** The detach and the claim are two kernel calls and only the first can
   land: a busy device or a kernel racing the same interface fails the second,
   and the interface is then bound to nothing in a process that is alive and
   well. Nothing revisits it — `uvc_release_if()` skips any interface absent
   from `devh->claimed` — so `uvc_claim_if()` issues the
   `libusb_attach_kernel_driver()` itself and disarms only if that call reports
   the kernel has the interface back. This is the one reattach that is not the
   teardown's, and it is why arming happens at the detach rather than at the
   claim: between those two calls there is a real interval in which this process
   is the reason the interface has no driver.

   **The quarantine paths deliberately reattach nothing, and must stay that
   way.** With a quarantined status transfer libusb still owns a URB on the
   VideoControl status endpoint, so releasing that interface re-creates
   invariant 1's defect exactly; with a quarantined stream the in-flight URB
   rides a VideoStreaming interface, so releasing VideoControl alone would make
   `uvcvideo` probe while usbfs still holds the streaming interfaces and
   register no video node at all (invariant 2, in reverse). The interfaces of
   streams that ended cleanly stay claimed with the rest. Both leave the
   handle armed and let the helper repair the binding once this process — and
   the transfer it was racing — is gone. A quarantine is a leak bounded by the
   process lifetime, not a wedged camera.
   The `libuvc.teardown.quarantined_*` cases lock that down.

## Examples

Linux/macOS:
  - [`src/example.c`](src/example.c) finds the first UVC camera, prints its descriptors
    and streams from it for 10 seconds. Built by default
    (`BUILD_EXAMPLE`).
  - [`src/test.cxx`](src/test.cxx) shows the camera's frames in an OpenCV window (Linux
    only, broken on macOS). Built with `-DBUILD_TEST=ON`; needs OpenCV.

## Developing with libuvc

The documentation for `libuvc` can currently be found at https://libuvc.github.io/.

The GitHub Actions build check uses a bounded compiler cache for both CMake build
variants. It caches only the workspace-local `.ccache` directory, keyed by the
runner, compiler identity, and source/build workflow inputs; the `build/` and
`build-off/` directories are never cached. The AddressSanitizer job keeps a cache of
its own. Local builds do not require ccache, but
you can enable it with CMake's compiler launcher options:

    cmake -B build \
      -DCMAKE_C_COMPILER_LAUNCHER=ccache \
      -DCMAKE_CXX_COMPILER_LAUNCHER=ccache

Happy hacking!
