# UVC camera compatibility and stability evidence

This document says what the tests show about cameras and what they don't. It also keeps
the result of the A1 to A14 audit. No camera or other USB hardware is used to run any
test here, so no result qualifies a camera.

## Regression gate

CMake registers the suite from the C files in `tests/`. `.github/workflows/build.yml`
compares the exact list of 189 names on Ubuntu 22.04 and 24.04 and requires every case to
pass. [README](../../README.md#getting-and-building-libuvc) has the commands and names
every case.

| Group | Cases | File in `tests/` | What it checks |
|---|---|---|---|
| generated | 3 | `check-controls.sh`, `controls-negative.sh` | The generated controls match their source |
| descriptor | 36 | `descriptor_assertions.c` | Descriptors, listings, searches and open, also without memory |
| negotiation | 24 | `negotiation_assertions.c` | Formats, rates, probe sizes and payload sizes |
| transfer | 3 | `transfer_assertions.c` | Which transfers are sent again |
| frame | 82 | `frame_assertions.c` | Frame delivery, loss reports, start, stop and polls |
| mjpeg | 8 | `mjpeg_assertions.c` | The MJPEG decoder |
| control | 2 | `control_assertions.c` | Power mode and short answers |
| status | 2 | `status_assertions.c` | Status reports |
| teardown | 11 | `teardown_assertions.c` | The order of a close, and handles that must be kept |
| claim | 2 | `reattach_guard_assertions.c` | A driver that is still owed after a failed claim |
| reattach | 12 | `reattach_guard_assertions.c` | The helper that gives the driver back |
| race | 1 | `status_race_assertions.c` | Close against the status callback |
| event_thread | 3 | `event_thread_assertions.c` | Start and end of the event thread |

The same suite runs with these changes:

| Build | Cases |
|---|---|
| `LIBUVC_REATTACH_GUARD=OFF` | 174 |
| `DISABLE_JPEG=ON` | 181 |
| AddressSanitizer with leak detection | 190, with `libuvc.sanitizer.leak_is_reported` |
| UndefinedBehaviorSanitizer | 189 |
| ThreadSanitizer | The cases that use more than one thread, by name filter |

Upstream's GoogleTest suite in `test/` runs with Clang and two sanitizers. That job also
replays the saved inputs of both fuzz targets, and `.github/workflows/fuzz.yml` fuzzes them
every night.

## A1–A14 dispositions

| Item | Disposition | Durable repository evidence and limits |
|---|---|---|
| A1 | not covered | The start selects an altsetting up to three times (`3195bbc`, `src/stream.c`). No test lets the selection fail, and real USB timing is hardware scope. |
| A2 | covered in part | `libuvc.frame.start_cause_*` check that a start fails and cleans up if no request is sent. No test calls `uvc_set_transfer_buffers()` (`001e8d3`). |
| A3 | covered | `uvc_stream_close()` frees the metadata (`3195bbc`). `libuvc.frame.metadata` runs in the AddressSanitizer job, where a leak fails it. |
| A4 | covered | `libuvc.descriptor.degenerate_h26x` checks the repaired frame size and default interval (`5df5401`), `libuvc.descriptor.format_fields` the size for each kind of format. Real DJI descriptors are hardware scope. |
| A5 | covered | `libuvc.frame.late_completion` checks the time limit of a stop and the stream that is kept after it. `libuvc.teardown.quarantined_*` check the device. A dead physical camera is hardware scope. |
| A6 | not covered | Controls go to the parsed control interface (`src/ctrl.c`). No control case checks the interface number, and composite hardware is manual scope. |
| A7 | replaced | The bit rate of the descriptor is no longer used as a payload size. `libuvc.negotiation.payload_commit_sizes` checks an answer of 0 to either request. |
| A8 | covered | Part of A9. |
| A9 | covered | `libuvc.frame.header_fields`, `error_eof`, `error_fid`, `bounds` and the `oversize_*` cases check damaged and oversized payloads. The payload rules were rewritten since `69c7da8`. |
| A10 | covered | `libuvc.descriptor.unreadable_device` checks a search that can't read a device descriptor, `libusb_no_mem_*` one that runs out of memory. |
| A11 | hardware or plugin validation only | CI builds `LIBUVC_AUTO_DETACH_KERNEL_DRIVER` with both values. What the kernel does with its driver needs a real system. |
| A12 | covered | `libuvc.negotiation.probe_size_answers` checks that the clock of the VideoControl header is kept (`9874f4c`). |
| A13 | covered | `libuvc.descriptor.alloc_sweep_list` and `alloc_sweep_find` count the device references that are taken and given back. |
| A14 | hardware or plugin validation only | The double probe belongs to the capture plugin, not to this repository. |

CI and local CTest use synthetic descriptors and wrapped libusb calls. Passing
them establishes deterministic parser, negotiation, and transfer-callback
behavior only. It does not establish end-to-end camera compatibility.
