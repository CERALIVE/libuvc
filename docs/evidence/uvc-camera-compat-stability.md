# UVC camera compatibility and stability evidence

This document says what the tests show about cameras and what they don't. It also keeps
the result of the A1 to A14 audit. No camera or other USB hardware is used to run any
test here, so no result qualifies a camera.

## Regression gate

CMake registers the suite from the C files in `tests/`. `.github/workflows/build.yml`
compares the exact list of 241 names on Ubuntu 22.04 and 24.04 and requires every case to
pass. That file has the full list of names. [Testing](../testing.md#run-the-regression-tests)
has the commands. After a build, `ctest --test-dir build/regression -N` lists every case.

| Group | Cases | File in `tests/` | What it checks |
|---|---|---|---|
| generated | 3 | `check-controls.sh`, `controls-negative.sh` | The generated controls match their source |
| descriptor | 39 | `descriptor_assertions.c` | Descriptors, listings, searches and open, also without memory |
| negotiation | 27 | `negotiation_assertions.c` | Formats, rates, probe sizes, payload sizes, still image sizes, and cameras that are slow or don't answer |
| transfer | 3 | `transfer_assertions.c` | Which transfers are sent again |
| frame | 86 | `frame_assertions.c` | Frame delivery, loss reports, start, stop and polls |
| whole_picture | 34 | `whole_picture_assertions.c` | Cameras that send more than they state, and cameras that don't: every delivered frame is compared with what the camera sent |
| mjpeg | 8 | `mjpeg_assertions.c` | The MJPEG decoder |
| control | 4 | `control_assertions.c` | Power mode, short answers, cameras that are slow or don't answer, and the question whether one answers video requests |
| status | 2 | `status_assertions.c` | Status reports |
| teardown | 13 | `teardown_assertions.c` | The order of a close, how long it waits for a camera that answers nothing, and handles that must be kept |
| claim | 3 | `reattach_guard_assertions.c` | A driver that is still owed after a failed claim, or after the release of a camera that answers nothing |
| reattach | 13 | `reattach_guard_assertions.c` | The helper that tries to give the driver back |
| race | 3 | `status_race_assertions.c`, `registration_assertions.c` | Close against the status callback, and callbacks that change during events |
| event_thread | 3 | `event_thread_assertions.c` | Start and end of the event thread |

The same suite runs with these changes:

| Build | Cases |
|---|---|
| `LIBUVC_REATTACH_GUARD=OFF` | 225 |
| `DISABLE_JPEG=ON` | 233 |
| AddressSanitizer with leak detection | 242, with `libuvc.sanitizer.leak_is_reported` |
| UndefinedBehaviorSanitizer | 241 |
| ThreadSanitizer | Selected cases: the `teardown`, `race`, `reattach` and `event_thread` groups, and `frame.resize_poll`, `frame.mode_poll`, `frame.current_ctrl` and `whole_picture.callback_gets_both` |

Upstream's GoogleTest suite in `test/` runs with Clang and two sanitizers. That job also
replays the saved inputs of both fuzz targets, and `.github/workflows/fuzz.yml` fuzzes them
on a nightly schedule.

### Recorded red runs

Before the corresponding production guards were applied, retained red runs
showed `truncated_format` and `truncated_frame` failing because malformed
descriptor lengths were accepted, and `probe_set_error` and `probe_get_error`
failing because control-transfer errors were discarded. The fixes are the
length/order checks in `src/device.c` and error propagation in `src/stream.c`.
The suite had 19 cases then, and all of them passed with those fixes. This records a
red/green disposition, not a claim that those four defects belong to A1–A14.

## A1–A14 dispositions

| Item | Disposition | Durable repository evidence and limits |
|---|---|---|
| A1 | not covered | The start selects an altsetting up to three times (`3195bbc`, `src/stream.c`). No test lets the selection fail, and real USB timing is hardware scope. |
| A2 | covered in part | `libuvc.frame.start_cause_*` check that a start fails and cleans up if no request is sent. No test calls `uvc_set_transfer_buffers()`. Transfer-count API and zero-submit handling are in `001e8d3`, `include/libuvc/libuvc.h`, and `src/stream.c`. |
| A3 | covered | `uvc_stream_close()` frees the metadata (`3195bbc`). `libuvc.frame.metadata` runs in the AddressSanitizer job, where a leak fails it. Before that, teardown leak validation was historical sanitizer work. |
| A4 | covered | `libuvc.descriptor.degenerate_h26x` checks the repaired frame size and default interval (`5df5401`), `libuvc.descriptor.format_fields` the size for each kind of format. Actual DJI descriptors/capture remain hardware scope. |
| A5 | covered | `libuvc.frame.late_completion` checks the time limit of a stop and the stream that is kept after it. `libuvc.teardown.quarantined_*` check the device. The bounded stop and later quarantine hardening are recorded by `ab49e21`, `dfba86f`, `a1949ae`, `3ede00e`, `2dcca59`, and `71588db`. A dead physical camera is hardware scope. |
| A6 | not covered | Existing control-interface routing uses parsed interface state in `src/ctrl.c`; no new backport was required. No control case checks the interface number. Composite hardware remains manual scope. |
| A7 | replaced | The zero `GET_MAX` payload fallback came with `69c7da8`. The bit rate of the descriptor is no longer used as a payload size. `libuvc.negotiation.payload_commit_sizes` checks an answer of 0 to either request. |
| A8 | covered | The corrupt-payload superset in A9 subsumed this item in `69c7da8`. |
| A9 | covered | `libuvc.frame.header_fields`, `error_eof`, `error_fid`, `bounds` and the `oversize_*` cases check damaged and oversized payloads. The first payload bounds came with `69c7da8`, and the rules were rewritten since. Real packets remain outside the tests. |
| A10 | covered | `libuvc.descriptor.unreadable_device` checks a search that can't read a device descriptor, `libusb_no_mem_*` one that runs out of memory. Descriptor robustness was already backported in `eae7f49` in `src/device.c`. |
| A11 | hardware or plugin validation only | Auto-detach configuration is in `2f32812`, `CMakeLists.txt`, and `src/device.c`; CI builds both option values, but kernel-driver detach behavior requires hardware/system validation. |
| A12 | covered | `libuvc.negotiation.probe_size_answers` checks that the clock of the VideoControl header is kept (`9874f4c`). The value is not surfaced onto frames. |
| A13 | covered | `libuvc.descriptor.alloc_sweep_list` and `alloc_sweep_find` count the device references that are taken and given back. The audit disposition in `9874f4c` found the libuvc refcount path already correct and the Android-only path absent. |
| A14 | hardware or plugin validation only | The opt-in double-probe quirk belongs to the consuming plugin, not this repository; its device table and camera validation remain plugin/manual scope. |

CI and local CTest use synthetic descriptors and wrapped libusb calls. Passing
them establishes deterministic parser, negotiation, and transfer-callback
behavior only. It does not establish end-to-end camera compatibility.
