# Reconciliation with upstream v0.0.10

This file says what happened to every upstream commit when `libuvc/libuvc` v0.0.10
was merged into this fork, and why. Every verdict is final. The next sync starts from it.

- Range: `68d07a00e11d1944e27b7295ee69673239c00b4b` (v0.0.7, our base) to
  `0cdcd62f93e4f37bdce5ebd729cd7fcabc402f24` (v0.0.10), 107 commits without merges.
- Line numbers in our code are at fork commit `3a5ecc2` unless noted otherwise.
- Merge: `89c1405c50432fa762d16cf2ed86a43604ba850b`. Review fixes:
  `0ecbbb630b768a793082d087889602a69eca95bf`.
- Pull request and issue numbers are those of `libuvc/libuvc`. "From" names the
  older pull request the commit was taken from.

| Verdict | Meaning | Commits |
|---|---|---|
| taken | Comes in as it is | 43 |
| taken and adapted | Comes in with changes, or only in part. Some changes came in the later steps named in their rows. | 34 |
| ours kept | Our code stays, for the reason given | 7 |
| dropped | Does not come in | 15 |
| already ours | We had the same fix before | 8 |

"Finished by" names the step that completed the item. All steps are merged:

| Step | Our pull request | What it did |
|---|---|---|
| 3 CI gate | CERALIVE/libuvc#20 | Leak check in CI, unused workflows removed |
| 5 merge | CERALIVE/libuvc#21 | The merge of v0.0.10 itself |
| 7 payload size | CERALIVE/libuvc#22 | Automatic selection accepts the camera's payload. Explicit requests keep their nonzero ceiling. |
| 8 probe size | CERALIVE/libuvc#23 | UVC 1.5 probe and commit use 48 bytes. Only complete fields of the reply are decoded. |
| 10 start errors | CERALIVE/libuvc#26 | A failed start returns its cause |
| 12 MJPEG | CERALIVE/libuvc#28 | MJPEG tests and hardening |
| 13 warnings | CERALIVE/libuvc#29 | Warnings as errors and a check of the generated code |
| 14 fuzzing | CERALIVE/libuvc#30 | Fuzz targets for descriptors and payloads |

Four more pull requests finish no upstream commit. "Intentionally different from
upstream" lists what they changed: CERALIVE/libuvc#24 (settings after stop),
CERALIVE/libuvc#25 (compressed pictures over the limit), CERALIVE/libuvc#27 (memory,
endpoints and claims) and CERALIVE/libuvc#31 (MJPEG pictures whose data ends early).

## Upstream commits

| Upstream | Subject | Author | Pull request | Verdict | Our commit or reason | Finished by |
|---|---|---|---|---|---|---|
| e001f04d | Make call to get_device_descriptor() in uvc_scan_control() more robust and kill off a compiler warning | James Fidell (@jamesfidell) | #266 | already ours | `eae7f49`, `src/device.c:1204-1210`. | 5 merge |
| 047920bc | fix(stream): Accept smaller Max payloads than required (#273) | Tomas Rezucha (@tore-espressif) | #273 | already ours | `f4af02a`, `src/stream.c:781-784`. `fd6faba` also accepts any payload when the camera gave no limit. | 5 merge |
| 34d564bf | cmake: Set minimum required version to 3.5 for CMake 4+ compatibility | Alper Ak (@alperak) | #294 | taken | Ours asks for 3.1 (`CMakeLists.txt:1`). `48bb9fb3` raises the result to 3.21. | 5 merge |
| accece77 | Add free(frame.metadata) in uvc_stream_close | yangsiyu (@yangyagami) | #275 | already ours | `3195bbc`, `src/stream.c:2241-2244`. Both copies merge without a conflict and free the buffer twice: remove upstream's. | 5 merge |
| 5ae4bb8b | replaced fprintf statement to UVC_DEBUG | Chake96 (@Chake96) | #308 (from #237) | ours kept | `src/device.c:409-412`. `UVC_DEBUG` prints nothing in a release build (`include/libuvc/libuvc_internal.h:76`), so this line is the only message that says why the open failed. Merges without a conflict: restore ours. | 5 merge |
| a6e73373 | device: Drop redundant newline from converted UVC_DEBUG call | Nicolas Boichat (@drinkcat) | #308 | ours kept | `src/device.c:410-411`. Only rewords the call that `5ae4bb8b` introduces. | 5 merge |
| f982541e | pkgconfig: fix libdir and includedir paths | Jari Vetoniemi (@Cloudef) | #269 | taken | Ours puts the prefix in front of a directory that can already be absolute (`libuvc.pc.in:1-2`). | 5 merge |
| cf5b46df | add basic UVC 1.50 support | Johannes Schlatow (@jschlatow) | #187 | taken and adapted | The 1.5 header was already accepted (`2f32812`). `uvc_query_stream_ctrl` now sends 48 bytes with a zeroed extension. Empty replies leave the block intact. Replies of 1 to 25 bytes fail `GET_CUR` but leave the optional `GET_MAX` ceiling unknown. Decode the 1.1 fields from 34 bytes and keep the VideoControl header clock. | 8 probe size |
| 8ec3dc0c | Cleanup payload handling and fix an issue in populating frame data | Jakub Księżniak (@jksiezni) | #202 | ours kept | Our payload code is a rewrite (`src/stream.c:1056-1192`). Frames already use the stream's own descriptor lookup (`81371e5`, `src/stream.c:1917-1918`). Two hunks came in: `UVC_STREAM_PTS` and `UVC_STREAM_SCR` replace the same bit values with named constants (`src/stream.c:1190` and `src/stream.c:1201` at `5dc9eb51`). | 5 merge |
| 9626c816 | Update utlist.h to version 2.0.2 | Jakub Księżniak (@jksiezni) | #202 | taken | The list macros we use keep their names and arguments. `DL_DELETE` now also asserts that the element has a previous link, which `DL_APPEND` always sets. | 5 merge |
| ba936dc2 | Add function to get current control block from a stream | Jakub Księżniak (@jksiezni) | #202 | taken and adapted | New function. Ours copies `cur_ctrl` under the polling lock, because another thread can read it while `uvc_stream_ctrl()` stores new settings. | 5 merge |
| 94a188c8 | new cmake option DISABLE_JPEG | Reini Urban (@rurban) | #306 (from #287) | taken and adapted | The default (OFF) keeps JPEG support on. Linking uses `LIBUVC_HAS_JPEG`, not `JPEG_FOUND`, which a parent project may have set. | 5 merge |
| 8370723a | fix test to use C++ | Reini Urban (@rurban) | #306 (from #287) | taken | Test program only, not built by default (`CMakeLists.txt:25`). Our `src/test.c` is unchanged from the base. | 5 merge |
| da6a5b43 | cmake: Only require a C++ compiler when building the test | Nicolas Boichat (@drinkcat) | #306 | taken | Keeps the C++ compiler optional for a normal build. | 5 merge |
| e388a7a8 | CMakeLists.txt: Downgrade WARNING to STATUS when JPEG disabled | Nicolas Boichat (@drinkcat) | #306 | taken | Message level only. | 5 merge |
| 53982ebb | ci: Replace Travis CI with GitHub Actions | Nicolas Boichat (@drinkcat) | #304 | dropped | Our own workflow stays (`.github/workflows/build.yml:1-14`). Step 3 deleted `.travis.yml` (`3a5ecc2`). | 3 CI gate, 5 merge |
| d067bcac | ci: Update pinned actions in website workflow | Nicolas Boichat (@drinkcat) | #304 | dropped | Step 3 deleted `.github/workflows/web.yml` (`3a5ecc2`). Upstream changed its action versions, so the merge reports a modify/delete conflict. Keep it deleted. | 3 CI gate, 5 merge |
| 77ec3494 | ci: Expand build matrix over library type and JPEG support | Nicolas Boichat (@drinkcat) | #304 | taken and adapted | The clang build became our `clang` job, and step 12 added the JPEG-off build. The rest of the matrix is not taken. | 5 merge, 12 MJPEG |
| d56f2366 | ci: Build on macOS | Nicolas Boichat (@drinkcat) | #304 | dropped | macOS is not a platform we ship. | 5 merge |
| 139114cb | ci: Build with CMake 4 | Nicolas Boichat (@drinkcat) | #304 | dropped | The 3.21 minimum removes the reason for the job. Our builds need `CMAKE_POLICY_VERSION_MINIMUM` only because of 3.1 (`.github/workflows/build.yml:67`). | 5 merge |
| e1b04b6b | ci: Cover DISABLE_JPEG | Nicolas Boichat (@drinkcat) | #304 | taken and adapted | Our JPEG-off build uses `DISABLE_JPEG`. | 12 MJPEG |
| 2ab164ab | test: Port to the OpenCV C++ API | Nicolas Boichat (@drinkcat) | #307 | taken | Test program only. | 5 merge |
| b367c5e6 | ci: Cover OpenCV 5 in the test program build | Nicolas Boichat (@drinkcat) | #307 | dropped | Upstream's workflow is not taken, and our CI does not build the OpenCV program (`.github/workflows/build.yml:70`). | 5 merge |
| 890319c6 | test: Fixups after review | Nicolas Boichat (@drinkcat) | #307 | taken | Test program only. | 5 merge |
| b09bc9a6 | task #235: Introduce mpeg to bgr image conversion | Damijan Skvarc (@damijans) | #318 (from #236) | taken | Our `src/frame-mjpeg.c` is unchanged from the base. Needs `061348cf`. | 5 merge, 12 MJPEG |
| 061348cf | frame-mjpeg: Chain the BGR colour space onto the existing else-if | Nicolas Boichat (@drinkcat) | #318 | taken | Without it, `b09bc9a6` makes `uvc_mjpeg2rgb()` fail for every frame. | 5 merge, 12 MJPEG |
| 53d753ad | frame-mjpeg: Compute frame sizes in size_t | Nicolas Boichat (@drinkcat) | #318 | taken and adapted | Ours multiplied in 32 bits (`src/frame-mjpeg.c:184`, `src/frame-mjpeg.c:209`). The product can still wrap, most easily where `size_t` has 32 bits, so ours checks it first. | 5 merge, 12 MJPEG |
| 98b8ef86 | ctrl-gen: fix script to run on Python 3 and PyYAML 6 | Nicolas Boichat (@drinkcat) | #305 | taken | Our copy still needs Python 2 (`src/ctrl-gen.py:276-277`). | 5 merge |
| 3a61c0d7 | ci: Check the generated control accessors are up to date | Nicolas Boichat (@drinkcat) | #305 | taken and adapted | Our own workflow runs the check, `tests/check-controls.sh`. | 13 warnings |
| 04ce1984 | ci: Guard the libuvc.h marker extraction | Nicolas Boichat (@drinkcat) | #305 | taken and adapted | The marker check came with `3a61c0d7`. Our header has one marker pair (`include/libuvc/libuvc.h:675`, `include/libuvc/libuvc.h:795`). | 13 warnings |
| 8b810b08 | example: Print data_bytes with %zu | Nicolas Boichat (@drinkcat) | #321 | taken | Example program only. | 5 merge |
| 47b19e7c | ci: Build for Android | Nicolas Boichat (@drinkcat) | #321 | dropped | Android is not a platform we ship. | 5 merge |
| 2dc815ec | Remove Check for dwMaxPayloadTransferSize in _uvc_stream_params_negotiated Function | soonwon jang (@soonwonjang) | #292 | taken and adapted | `_uvc_probe_exchange` refuses a larger payload only for a direct probe with a nonzero ceiling. Failed or sub-26-byte GET_MAX replies leave no stale ceiling. Format, frame and transfer errors still matter (`tests/negotiation_assertions.c`, `payload_commit_*`). Also reported in #282 by @fbzhong. | 7 payload size |
| 8ab29757 | Fix warnings reported by -Wall | Nicolas Boichat (@drinkcat) | #311 | taken and adapted | Takes the `src/diag.c` and `src/example.c` parts. Ours already compares with `UVC_SUCCESS` (`src/stream.c:1812`). | 5 merge |
| ca3e81db | cmake: Add options to enable warnings and warnings-as-errors | Nicolas Boichat (@drinkcat) | #311 | taken | Both options come in. Warnings stay non-fatal for users. | 5 merge |
| 5c7884e1 | ci: Build with -Wall -Werror | Nicolas Boichat (@drinkcat) | #311 | taken and adapted | Became our own `warnings` job. | 13 warnings |
| aa0c7891 | test: add bounds-checking tests for the frame converters | Nicolas Boichat (@drinkcat) | #309 | taken and adapted | `test/` is built only with the new `LIBUVC_BUILD_GTEST`, because `BUILD_TESTING` already builds our C suite (`CMakeLists.txt:26`). `ENABLE_SANITIZERS` is not taken: `LIBUVC_SANITIZE` does this (`CMakeLists.txt:35-55`). | 5 merge |
| 3f2d3275 | ci: Run the frame converter unit tests | Nicolas Boichat (@drinkcat) | #309 | taken and adapted | The tests run in our `clang` job. | 5 merge |
| 03239b2f | fix out-of-bounds access in uvc_yuyv2bgr() and uvc_yuyv2bgr() | r00t (@r00t-) | #309 (from #211) | taken | Our `src/frame.c` is unchanged from the base. | 5 merge |
| 399eb28c | frame: Harden the YUYV and UYVY converters | Nicolas Boichat (@drinkcat) | #309 | taken | Our `src/frame.c` is unchanged from the base. | 5 merge |
| d1d52956 | test: Drop the fork-per-case harness from the converter tests | Nicolas Boichat (@drinkcat) | #309 | taken | Test only. | 5 merge |
| eb3a50cc | frame: Log geometries that leave trailing pixels unconverted | Nicolas Boichat (@drinkcat) | #309 | taken | Debug message only. | 5 merge |
| 8e1307bf | task #240: Make libuvc to be aware of NV21 & I420 GUID | Damijan Skvarc (@damijans) | #314 (from #224) | taken and adapted | Added after our last value (`include/libuvc/libuvc.h:90`), so I420 is 20 and NV21 is 21. Upstream has 19 and 20. An exact-interval request for `UVC_FRAME_FORMAT_UNCOMPRESSED` now returns `UVC_ERROR_INVALID_MODE` if YUY2 and either I420 or NV21 match the same size and interval. | 5 merge |
| 77cf2d6e | task #239: Publish uvc_frame_format_for_guid() | Damijan Skvarc (@damijans) | #314 (from #224) | taken | Makes our static function public (`src/stream.c:179`). | 5 merge |
| 0937f152 | stream: Complete the I420 & NV21 format support | Nicolas Boichat (@drinkcat) | #314 | taken and adapted | The row length goes into our `_uvc_populate_frame()`, with the size and even-dimension checks NV12 already has (`src/stream.c:1951-1957`). Stream start refuses an odd width or height. | 5 merge |
| 9352b075 | Task #238: Missing information about compliance to UVC standard | Damijan Skvarc (@damijans) | #319 (from #224) | taken | New function only. | 5 merge |
| d4b7819d | device: Replace the never-populated bcdUVC field with reserved padding | Nicolas Boichat (@drinkcat) | #319 | ours kept | The field keeps the name `bcdUVC` (`include/libuvc/libuvc.h:443-444`), so programs that use it still compile. Its comment says that it is never filled. Merges without a conflict: restore ours, and remove the two new comments in `src/device.c` that call the field reserved. | 5 merge |
| b0598708 | device: Rename uvc_get_uvc_compliance() to uvc_get_spec_version() | Nicolas Boichat (@drinkcat) | #319 | taken and adapted | The new name is taken. Its comment on the `reserved` field is not, because `d4b7819d` is not. | 5 merge |
| 8f02b4fa | changelog: Add the 0.0.8 entry, bump the project version | Nicolas Boichat (@drinkcat) | #324 | taken | `changelog.txt` entry. The version ends at 0.0.10. | 5 merge |
| e7685680 | stream: Fail uvc_stream_start() if no transfer can be submitted | Nicolas Boichat (@drinkcat) | #328 | taken and adapted | Ours already fails such a start and cleans up (`src/stream.c:1818-1826`). It now returns the libusb cause instead of always `UVC_ERROR_IO`, translated by `start_error()`. Upstream's cleanup through `uvc_stream_stop()` is not taken. Reported in #299 by @ChienliWang and in #326 by @Jobians. | 10 start errors |
| eb48fdbf | stream: Make packets per isochronous transfer configurable | Nicolas Boichat (@drinkcat) | #327 | taken and adapted | `LIBUVC_PACKETS_PER_TRANSFER_MAX` replaces our fixed 32 (`src/stream.c:1720-1721`) and refuses values outside 1 to 32. Our rounding stays (`src/stream.c:1717`). The CMake variable for `LIBUVC_NUM_TRANSFER_BUFS` is not taken: storage is fixed (`include/libuvc/libuvc_internal.h:309`) and the count is set at run time (`src/stream.c:1551`). The merge also describes that variable in `README.md` without a conflict: remove that text. | 5 merge |
| 59550983 | test: add descriptor parser tests and a libFuzzer target | Nicolas Boichat (@drinkcat) | #316 | taken and adapted | Tests and fuzz target call our parser signatures (`src/device.c:1457-1460`, `src/device.c:1503-1505`). | 5 merge, 14 fuzzing |
| 98c61878 | device: Let uvc_scan_control() run without a device handle | Nicolas Boichat (@drinkcat) | #316 | taken and adapted | The missing-handle check comes in. Because `7a000a65` is not taken, the call at `src/device.c:1245` must also pass no device when there is no handle. The merged comment above `uvc_scan_control()` says that nothing below needs a device. That wording is from `7a000a65` and is untrue with our signatures: use the comment of this commit. | 5 merge |
| 7a000a65 | device: Drop the unused uvc_device_t parameter from the parsers | Nicolas Boichat (@drinkcat) | #316 | ours kept | The signatures stay (`src/device.c:1457-1460`, `src/device.c:1503-1505`). Our suite (`tests/descriptor_assertions.c:13-18`) and a regression test in gstlibuvcsrc call them. Most of this commit merges without a conflict: restore ours. | 5 merge |
| a66f6c3b | fuzz: Correct the input size limit and its rationale | Nicolas Boichat (@drinkcat) | #316 | taken | Fuzz target only. | 14 fuzzing |
| 35cfc93e | fuzz: Share one configuration between the two entry points | Nicolas Boichat (@drinkcat) | #316 | taken | Fuzz target only. | 14 fuzzing |
| 665ac2ad | device: Bounds-check the descriptor parsers | Nicolas Boichat (@drinkcat) | #316 | taken and adapted | Only the check for blocks shorter than 3 bytes in `uvc_parse_vc()` is new to us (`src/device.c:1466`). We add the same check to `uvc_parse_vs()` (`src/device.c:1965`), which upstream does not have. Our other length checks stay (`3d19246`, `ada082b`, `0179b3f`). "Intentionally different from upstream" lists where they differ. Upstream's moved allocation in `uvc_parse_vc_extension_unit()` merges without a conflict, with two checks we already have, and must be removed. Otherwise every extension unit is allocated twice and the first copy leaks (ours: `src/device.c:1429-1438`). | 5 merge |
| 3808d360 | ci: Fuzz nightly | Nicolas Boichat (@drinkcat) | #316 | taken and adapted | Upstream's file is not taken. Step 14 added our own nightly workflow, `.github/workflows/fuzz.yml`. | 14 fuzzing |
| 051eeb64 | stream: Bounds-check the payload header | Nicolas Boichat (@drinkcat) | #317 | taken and adapted | Takes the overflow-safe subtraction in the metadata limit (`src/stream.c:1167-1168`) and the fuzz target. The image limit (`src/stream.c:1177-1178`) compares with the space left instead, because a compressed picture that crosses it is dropped. A short header still fails the whole picture (`src/stream.c:1097-1116`). | 5 merge, 14 fuzzing |
| 45aa563d | device: Free the selector unit descriptors | Nicolas Boichat (@drinkcat) | #317 | already ours | `12f7bf4`, `src/device.c:519-522`. Both copies merge without a conflict and do not compile: remove one. | 5 merge |
| 97bbfb4e | ci: Make UndefinedBehaviorSanitizer actually fail the build | Nicolas Boichat (@drinkcat) | #317 | taken and adapted | Undefined behavior already fails our tests (`78b016e`, `CMakeLists.txt:46`). Step 3 enabled leak detection in our own job (`3a5ecc2`, `.github/workflows/build.yml:418`). | 3 CI gate |
| 15be22ca | test: check converter output against reference images | Nicolas Boichat (@drinkcat) | #323 | taken | Test only. | 5 merge |
| 554cdf96 | test: add MJPEG decoder tests | Nicolas Boichat (@drinkcat) | #323 | taken | Test only. Step 12 also covers these cases in our C suite. | 5 merge, 12 MJPEG |
| 4e48e690 | frame-mjpeg: Reject a JPEG that does not match the frame geometry | Nicolas Boichat (@drinkcat) | #323 | taken and adapted | Ours decoded as many rows as the JPEG has, whatever the frame size (`src/frame-mjpeg.c:157-163`). The check now comes before `jpeg_start_decompress()`, which reads all of a progressive picture into memory. | 5 merge, 12 MJPEG |
| 06cc37a2 | cmake: Only link liblog for UVC debugging on Android | Nicolas Boichat (@drinkcat) | #329 | taken and adapted | Ours looks for Android's log library everywhere (`CMakeLists.txt:159-173`). Our `warnings` job has the debug build. | 5 merge, 13 warnings |
| 17a8cc96 | Rename DW_TO_INT to DW_TO_UINT32 and fix signed shift UB | Nicolas Boichat (@drinkcat) | #331 | taken and adapted | The shift is already fixed (`fd6faba`, `include/libuvc/libuvc_internal.h:20`). The new name is taken, our own call sites are renamed, also in `tests/` (`tests/negotiation_assertions.c:446`), and the old name is removed. It also makes `SW_TO_SHORT` cast to an unsigned 16-bit value: take that too. Our callers pass unsigned bytes, so no value changes. | 5 merge |
| 56f42075 | ci: Install GoogleTest in the fuzz job | Nicolas Boichat (@drinkcat) | #331 | dropped | Upstream's fuzz workflow is not taken. Ours installs GoogleTest itself. | 5 merge |
| d8879f24 | stream: Fix spacing in the UVC 1.1 clock frequency calls | Nicolas Boichat (@drinkcat) | #331 | taken and adapted | Spacing only. Ours has one of the two lines (`src/stream.c:232`). | 5 merge |
| 7d41c81b | changelog: Add the 0.0.9 entry, bump the project version | Nicolas Boichat (@drinkcat) | #330 | taken | `changelog.txt` entry. The version ends at 0.0.10. | 5 merge |
| 2b4a5e56 | cmake: Add LIBUVC_INSTALL, to leave out the install rules | Nicolas Boichat (@drinkcat) | #334 | taken | On by default, so installs do not change. The option itself is in a conflict: take it, or nothing is installed. | 5 merge |
| 48bb9fb3 | cmake: Require CMake 3.21, to let a parent set the LIBUVC_* variables | Nicolas Boichat (@drinkcat) | #334 | taken | Ours asks for 3.1 (`CMakeLists.txt:1`). | 5 merge |
| 24c810ba | cmake: Do not warn when LibUSB::LibUSB already exists | Nicolas Boichat (@drinkcat) | #334 | taken | Ours warns that libusb is missing when a parent project already provides it (`cmake/FindLibUSB.cmake:49-51`). | 5 merge |
| 61786a7c | examples: Add an Android example app | Nicolas Boichat (@drinkcat) | #334 | dropped | Android example, not a platform we ship. It also adds a prebuilt `gradle-wrapper.jar`. Its `README.md` entry merges without a conflict: remove it. | 5 merge |
| 85b6aebf | ci: Build the Android example app | Nicolas Boichat (@drinkcat) | #334 | dropped | Android example, not a platform we ship. | 5 merge |
| 9acde2da | examples: Build libusb with libusb-cmake | Nicolas Boichat (@drinkcat) | #334 | dropped | Android example, not a platform we ship. | 5 merge |
| a5a21b12 | examples: Set LIBUVC_PACKETS_PER_TRANSFER_MAX as a plain variable | Nicolas Boichat (@drinkcat) | #334 | dropped | Android example, not a platform we ship. | 5 merge |
| c7441c63 | examples: Require Android 11, convert frames with libuvc | Nicolas Boichat (@drinkcat) | #334 | dropped | Android example, not a platform we ship. | 5 merge |
| 1276e17a | examples: Wrap the README's disclaimer, fix its typos | Nicolas Boichat (@drinkcat) | #334 | dropped | Android example, not a platform we ship. | 5 merge |
| 096480ba | examples: Simplify the mode labels | Nicolas Boichat (@drinkcat) | #334 | dropped | Android example, not a platform we ship. | 5 merge |
| 9d8ecce0 | examples: Say why libuvc's libusb context does not scan for devices | Nicolas Boichat (@drinkcat) | #334 | dropped | Android example, not a platform we ship. | 5 merge |
| 8e89bb09 | stream: Do not divide by zero picking from a range of frame intervals | Nicolas Boichat (@drinkcat) | #336 | ours kept | `d41bce4` and `03339a9`, `src/stream.c:547-559`. Ours skips a range it cannot answer exactly and returns `UVC_ERROR_INVALID_PARAM` (`tests/negotiation_assertions.c:544`). Upstream takes the shortest interval for rate 0 and allows any rate when the step is 0. Its extra test for a step of 0 merges without a conflict into our condition (`src/stream.c:588`): remove it. | 5 merge |
| 7e099215 | device: Free the list in uvc_find_devices when nothing matches | Nicolas Boichat (@drinkcat) | #339 | taken | Ours has the leak (`src/device.c:246-249`). Reported in #165 by @hunterkiller11. | 5 merge |
| 38a143fb | stream: Skip isochronous alt settings without bandwidth | Nicolas Boichat (@drinkcat) | #340 | ours kept | `81371e5`, `src/stream.c:1610-1611`. Ours refuses a payload of 0 before the search, so a setting without bandwidth can never match (`src/stream.c:1714`). Merges without a conflict: remove it. | 5 merge |
| 4f75959b | diag: Do not use the device descriptor when fetching it fails | Nicolas Boichat (@drinkcat) | #341 | taken | Ours ignores the failed read (`src/diag.c:158-165`). | 5 merge |
| bed9f0f6 | device: Do not leak the config descriptor when the device descriptor fails | Nicolas Boichat (@drinkcat) | #345 | taken | Ours has the leak (`src/device.c:761-765`). | 5 merge |
| c077d3d1 | device: Validate the bAttribute of VideoControl status packets | Nicolas Boichat (@drinkcat) | #346 | taken | Ours passes the raw byte on (`src/device.c:2373`). | 5 merge |
| ffc14fa5 | device: Do not read past short streaming error status packets | Nicolas Boichat (@drinkcat) | #346 | taken | Only the debug message reads the missing fourth byte (`src/device.c:2418`). The new `status.short_error_packet` test builds `src/device.c` with `UVC_DEBUGGING`. | 5 merge |
| 1e3d9ce9 | ctrl: Use the spec values for the device power mode | Nicolas Boichat (@drinkcat) | #347 | taken and adapted | The constants keep 0x0b and 0x1b (`include/libuvc/libuvc.h:243-244`), so built programs keep working. `uvc_set_power_mode()` sends 0 or 1 and refuses other values. The new constants, and a mask in `uvc_get_power_mode()`, merge without a conflict: restore ours. | 5 merge |
| 3f8902b4 | ctrl: Add uvc_get_power_mode_bitmap() for the read-only power flags | Nicolas Boichat (@drinkcat) | #347 | taken and adapted | The new function and flags come in. `uvc_get_power_mode()` still returns the whole byte (`src/ctrl.c:138-140`), but a short answer is now an error. | 5 merge |
| ea71a295 | README: List the examples | Nicolas Boichat (@drinkcat) | #349 | taken and adapted | Takes the text without the Android entry, which merges without a conflict: remove it. | 5 merge |
| fdb0d275 | cameras: Add Logitech C922, Brio 4K, MS LifeCam HD-3000 and Asus Zenbook dumps | erba (@ebachard) | #350 (from #104) | taken | Reference data only. | 5 merge |
| 91f8ae0c | frame: Let uvc_any2bgr() decode MJPEG | Nicolas Boichat (@drinkcat) | #351 | taken | Ours returns `UVC_ERROR_NOT_SUPPORTED` for MJPEG (`src/frame.c:464-474`). | 5 merge, 12 MJPEG |
| b0e9bc78 | stream: Set uvc_frame_t source to the device handle | Nicolas Boichat (@drinkcat) | #352 | taken and adapted | Ours never sets it. The line goes into our publication block (`src/stream.c:1992-2001`). Reported in #268 by @platinum78. | 5 merge |
| d8161bbd | stream: Accept "Y8  " as an alias GUID for GRAY8 | Nicolas Boichat (@drinkcat) | #353 | taken | Previously only `Y800` matched (`src/stream.c:119-120`). An exact-interval request for GRAY8 now returns `UVC_ERROR_INVALID_MODE` if both `Y800` and `Y8  ` match the same size and interval. | 5 merge |
| d3b3862c | stream: Mark ABS_FMT format table entries as abstract | Nicolas Boichat (@drinkcat) | #354 | taken | Ours has the same wrong flag (`src/stream.c:97`). | 5 merge |
| 1085c805 | device: Fix off-by-four size checks in frame-based frame parser | Nicolas Boichat (@drinkcat) | #356 | already ours | We already had the size checks (`3d19246`, `src/device.c:1756-1765`). We took the upstream regression test (`test/test_descriptor.cc:514-573` at `5dc9eb51`). | 5 merge |
| 22163661 | device: Set bNumFrameDescriptors for uncompressed and MJPEG formats | Nicolas Boichat (@drinkcat) | #355 | taken | Ours leaves the field at 0 (`src/device.c:1603-1608`, `src/device.c:1673-1677`). | 5 merge |
| 8c2a7624 | device: Stop clobbering MJPEG bmFlags | Nicolas Boichat (@drinkcat) | #355 | taken and adapted | Only MJPEG changes: its flags share storage with bits per pixel (`src/device.c:1711-1716`). Ignore that byte when repairing the size and print it as flags in both listings (`0ecbbb6`). | 5 merge |
| 4d8dce30 | device: Skip UVC 1.5 encoding units instead of rejecting the device | Nicolas Boichat (@drinkcat) | #358 | taken | Ours refuses the whole camera (`src/device.c:1491-1492`). | 5 merge |
| 708626f1 | init: Use DL_FOREACH_SAFE when closing open devices in uvc_exit | Nicolas Boichat (@drinkcat) | #363 | already ours | `71588db`, `src/init.c:151-153`. | 5 merge |
| 518e75a7 | frame: Free frame buffers in uvc_free_frame() regardless of size | Nicolas Boichat (@drinkcat) | #366 | taken | Ours skips buffers of size 0 (`src/frame.c:95-98`). | 5 merge |
| ac6e93ea | device: Map 0 discrete frame intervals to 1 | Nicolas Boichat (@drinkcat) | #367 | already ours | `5df5401`, `src/device.c:1793-1794` and `src/device.c:1860-1861`. | 5 merge |
| 426492d8 | ctrl-gen: Fail typed controls on short transfers and missing units | Nicolas Boichat (@drinkcat) | #368 | taken | Ours crashes when the unit is missing (`src/ctrl-gen.c:757`) and returns a short answer as a positive number (`src/ctrl-gen.c:767`). First reported in #85 by @avilleret. | 5 merge |
| 7c61c8f6 | ctrl: Fail uvc_get_ctrl_len() and uvc_set_power_mode() on short transfers | Nicolas Boichat (@drinkcat) | #368 | taken | Ours accepts a short answer (`src/ctrl.c:71-74`, `src/ctrl.c:159-162`). | 5 merge |
| 71ec3388 | device: Find VideoStreaming descriptors placed after the endpoint | Will Rouesnel (@wrouesnel) | #371 | taken and adapted | The fallback goes after our lookup by interface number (`src/device.c:1522-1537`). Its variable `ep` is declared in a conflict: keep it next to our `i`. | 5 merge |
| ca424694 | bug #227: After reopening the same uvc device streaming does not work any more | Damijan Skvarc (@damijans) | #370 (from #224) | already ours | `7ae3f8e` by Paul Golmann (@pjeweb), `src/init.c:186-191`. | 5 merge |
| 653f8be1 | changelog: Add the 0.0.10 entry, bump the project version | Nicolas Boichat (@drinkcat) | #374 | taken | `changelog.txt` entry and version 0.0.10. The library name stays `libuvc.so.0`. | 5 merge |

## Merged without a conflict, but wrong for us

A trial merge of `3a5ecc2` and v0.0.10 produced 46 text conflicts in six files
and a modify/delete conflict in a seventh, `.github/workflows/web.yml`.
Check the clean changes below by hand, including how they interact with conflict resolutions.

| File | What the merge does | What to do | Upstream |
|---|---|---|---|
| `src/stream.c` | `frame.metadata` is freed twice in `uvc_stream_close()` | Keep our copy inside `library_owns_data` | `accece77` |
| `src/stream.c` | UVC 1.5 cameras get a 48-byte request | The merge kept 34 bytes. Step 8 restored 48 with reply length checks and no retry. | `cf5b46df` |
| `src/stream.c` | Settings without bandwidth are skipped | Remove, ours refuses earlier | `38a143fb` |
| `src/stream.c` | A second test for a step of 0 joins our rate condition | Remove, ours skips that case earlier | `8e89bb09` |
| `src/device.c` | Extension units are allocated twice and the first copy leaks. It compiles without a warning | Keep our checks and one allocation | `665ac2ad` |
| `src/device.c` | Selector units are declared and freed twice, which does not compile | Keep one copy | `45aa563d` |
| `src/device.c` | `case 0x0150` appears twice, which does not compile | Keep ours, which reads the clock | `cf5b46df` |
| `src/device.c` | Most parsers and their callers lose the device parameter | Restore our signatures and calls | `7a000a65` |
| `src/device.c` | A comment says that nothing below `uvc_scan_control()` needs a device | Use the comment of `98c61878` | `7a000a65` |
| `src/device.c` | The fallback for late descriptors uses `ep`, which is declared in a conflict. With our side alone it does not compile | Declare `ep` too | `71ec3388` |
| `src/device.c`, `tests/` | Two of our lines, and six in our tests, keep the name `DW_TO_INT`, which does not compile | Rename them | `17a8cc96` |
| `src/device.c` | MJPEG flags reach our frame size repair | Ignore depth for MJPEG only | `8c2a7624` |
| `src/device.c` | The status endpoint message becomes debug only | Restore ours | `5ae4bb8b`, `a6e73373` |
| `include/libuvc/libuvc.h`, `src/device.c` | `bcdUVC` becomes `reserved`, and two comments call it reserved | Restore the name, remove the comments | `d4b7819d` |
| `include/libuvc/libuvc.h`, `src/ctrl.c` | Power mode constants become 0 and 1 | Restore ours and translate when sending | `1e3d9ce9`, `3f8902b4` |
| `src/ctrl.c` | `uvc_get_power_mode()` drops the upper four bits | Return the whole byte | `1e3d9ce9`, `3f8902b4` |
| `CMakeLists.txt` | `BUILD_TESTING` also builds `test/` | Use `LIBUVC_BUILD_GTEST` | `aa0c7891` |
| `CMakeLists.txt` | `LIBUVC_NUM_TRANSFER_BUFS` can be set from CMake | Keep only `LIBUVC_PACKETS_PER_TRANSFER_MAX` | `eb48fdbf` |
| `CMakeLists.txt` | The install rules depend on `LIBUVC_INSTALL`, which is declared in a conflict. Without it nothing is installed, and CMake reports no error | Take the option too | `2b4a5e56` |
| `CMakeLists.txt` | The minimum rises to 3.21 without a conflict. Keeping our side of the sanitizer conflict would retain a workaround for 3.1 (`CMakeLists.txt:48-53`) | Pass the sanitizer flags with `add_link_options()` instead of editing linker variables | `48bb9fb3`, `aa0c7891` |
| `README.md` | The `LIBUVC_INSTALL` and `LIBUVC_PACKETS_PER_TRANSFER_MAX` instructions land under “Device teardown contract” | Move both to the build section | `2b4a5e56`, `eb48fdbf` |
| `README.md` | Describes `LIBUVC_NUM_TRANSFER_BUFS` as a build option | Remove that text | `eb48fdbf` |
| `README.md` | Lists the Android example | Remove that entry | `61786a7c`, `ea71a295` |
| `test/fuzz/README.md` | Says `crash-scan-streaming-oob` still crashes. Our lookup rejects the missing interface (`src/device.c:1522-1534`) | Describe it as a past failure and keep the input in the regression corpus | `59550983` |
| `test/CMakeLists.txt`, `test/test_descriptor.cc`, `test/test_frame.cc`, `test/fuzz/README.md` | Build instructions name `BUILD_TESTING` and `ENABLE_SANITIZERS` | Use `LIBUVC_BUILD_GTEST=ON` and `LIBUVC_SANITIZE=address,undefined` for the upstream suite | `aa0c7891`, `59550983` |
| `.github/workflows/android.yml`, `.github/workflows/fuzz.yml`, `examples/android/` | Added | Delete them | `47b19e7c`, `3808d360`, `61786a7c` |

To check that a regression test fails with the old source, account for the new
interfaces in the comparison build only. Map `DW_TO_INT` to `DW_TO_UINT32`,
remove `static` from the old `uvc_frame_format_for_guid()` and supply stand-ins
for `uvc_get_spec_version()` and `uvc_get_power_mode_bitmap()` as needed.
A compile failure does not show that the test caught the regression.

## Upstream commits after v0.0.10

| Subject | Upstream | Author | Pull request | Decision |
|---|---|---|---|---|
| Build with -Wextra, and fix its warnings | 743a729f | Nicolas Boichat (@drinkcat) | #376 | Ported by step 13. |
| diag: no backslash before %s in the format descriptions | 2d8d63cb | Nicolas Boichat (@drinkcat) | #379 | Next tag. Ours has the same text (`src/diag.c:191`, `src/diag.c:314`). |
| Drop the unused ARRAYSIZE macro | 5dd10e2f | Nicolas Boichat (@drinkcat) | #379 | Next tag. Ours does not use the macro either (`include/libuvc/libuvc_internal.h:85`). |
| test_frame_mjpeg: a static kCanary, as its lambda uses it uncaptured | e49cb324 | Nicolas Boichat (@drinkcat) | #379 | Next tag. Test only. |
| ctrl: mask the power mode as an integer | a4e9bc83 | Nicolas Boichat (@drinkcat) | #379 | Next tag. Our setter differs, so check it by hand. |

## Open upstream pull requests

State on 2026-12-21. None is merged in this sync.

| Pull request | Title | Author | Decision |
|---|---|---|---|
| #46 | cast mjpeg data pointer to unsigned char | @Rhodanos | Changes the return type of `uvc_get_device_list()`. Our decoder already has the cast (`src/frame-mjpeg.c:158`). |
| #59 | Prevent blocking when calling uvc_stop_streaming | @hipersayanX | Ours limits the wait in `uvc_stream_stop()` (`src/stream.c:2137-2165`). |
| #60 | Feature/improved cmake | @nussetorten | Package files only. Not needed. |
| #68 | add windows support. | @mkassner | Windows. Not a platform we ship. |
| #97 | add make uninstall support | @ChristophTobler | Uninstall target. Not needed: we install from packages. |
| #212 | discard corrupt frame in previously unhandled error case | @r00t- | Ours is stricter: a damaged picture is never published and the last good one is kept (`src/stream.c:888-893`). Credit @r00t-. |
| #224 | Task #223: Check If kernel driver is active before detaching it | @damijans | Most of it arrived through #314, #318, #319 and #370. The rest checks for a driver before detaching it. Ours accepts "no driver found" instead (`src/device.c:1082-1085`). |
| #251 | Functionality to open UVC device without detachment of kernel drivers | @vshekhovtsov | Not taken. Ours always tries to detach the driver when it claims an interface (`src/device.c:1082`). |
| #253 | [code] add possibility to have custom log function | @pbodilis | Not needed. |
| #281 | stream: resize `dwMaxVideoFrameSize` when needed for still functionality | @leojrfs | Still images only. Not needed. |
| #285 | add windows and vcpkg support | @vipcxj | Windows. Not a platform we ship. |
| #291 | make number of buffers configurable | @pbodilis | Ours sets the count per device and limits it to 2 to 100 (`001e8d3`, `src/stream.c:1551-1571`). Credit @pbodilis. |
| #293 | Attempt to rerun libusb_set_interface_alt_setting if fails | @artyom-beilis | Ours has the same three attempts (`3195bbc`, `src/stream.c:1734-1744`). Credit @artyom-beilis. |
| #301 | Add support for composite devices | @pointcontrols | Rewrites 29 files and brings the Windows files of #68. Not taken. |
| #320 | Handle camera fails to set dwMaxPayloadTransferSize on UVC_GET_MAX (revive #277) | @drinkcat | A zero GET_MAX leaves the limit unknown. For a known frame, a zero GET_CUR payload falls back to the proposed count (`src/stream.c:816-823`). Credit @NoahDorfman00 for #277. |
| #335 | device: Stop the status transfer before releasing its interface | @drinkcat | Ours also stops the status transfer first, and limits the wait (`src/device.c:2090-2136`). |
| #372 | Build on Windows, with MinGW and with Visual Studio, in CI | @drinkcat | Windows. Not a platform we ship. |
| #373 | uvc_open, uvc_wrap: a device open already in its context is BUSY | @drinkcat | Take it when upstream merges it. Ours has `uvc_already_open()` but never calls it (`src/device.c:107`). |
| #375 | device: List a device once per video function | @drinkcat | Lists a camera once per video function. Wait for upstream. |
| #377 | device: Add uvc_wrap_function() to wrap one video function | @drinkcat | Builds on #375. Wait for upstream. |

## Our commits that upstream does not have

| What it adds | Our commits | Where | Offer upstream |
|---|---|---|---|
| H.265 format | `d460f97` | `include/libuvc/libuvc.h:76` | Yes, at the end of their list |
| Kernel driver auto-detach in `uvc_wrap()`, as a build option | `2f32812` | `src/device.c:299-309` | No |
| Transfer count set at run time, start fails when nothing was sent | `001e8d3` | `src/stream.c:1551-1571` | No |
| Three attempts to select the alternate setting | `3195bbc` | `src/stream.c:1734-1744` | No, #293 is open |
| Repair of empty frame sizes and default intervals | `5df5401` | `src/device.c:1706-1739` | No |
| Time-limited stop. What a dead camera still holds is kept, not freed | `ab49e21`, `dfba86f`, `a1949ae`, `3ede00e`, `2dcca59` | `src/stream.c:2107-2180`, `src/device.c:2233-2250` | Yes (#16, #53, #146, #152) |
| A stop clears the halt of a bulk video endpoint | In `ceralive-v0.0.10.1` | `uvc_stream_stop()` | Yes (#257), once a camera proves it |
| A restart of a bulk stream sends the settings again | In `ceralive-v0.0.10.2` | `uvc_stream_start()` | Yes, together with the row above |
| Damaged or incomplete pictures are never published | `69c7da8`, `81371e5`, `3c4c98d` | `src/stream.c:883-918`, `src/stream.c:1056-1192` | Yes (relates to #212) |
| A dead stream is reported | `844564f`, `fd6faba` | `src/stream.c:920-954`, `src/stream.c:2075-2078` | Yes (#141) |
| Clock taken from the VideoControl header | `9874f4c` | `src/stream.c:277-279` | No |
| Probe errors, claim errors and negative rates are returned | `3d19246`, `b4fe5d1`, `03339a9` | `src/stream.c:802-809`, `src/stream.c:563-565`, `src/stream.c:547-550` | Yes |
| Exact frame intervals | `488c770` | `src/stream.c:671-719` | Yes (#297) |
| The endpoint is matched before its packet size is read, interfaces are found by number | `2b64961`, `d41bce4`, `0179b3f` | `src/stream.c:1692-1712`, `src/stream.c:1443-1455`, `src/device.c:1522-1534` | Yes (#270) |
| Short non-camera input terminals and broken still image descriptors do not refuse the camera | `0179b3f` | `src/device.c:1327-1336`, `src/device.c:1891-1900` | The terminals: yes |
| Descriptor blocks that do not fit are refused, including a short tail | `ada082b` | `src/device.c:1239-1244`, `src/device.c:1544-1549` | No |
| Close stops the status transfer, then releases every claimed interface, including open streams, with VideoControl last. If the handle is kept, none are released | `f3eda76`, `4a18081`, `0ecbbb6` | `src/device.c:2090-2136`, `src/device.c:2156-2168`, `uvc_close()`, `uvc_stream_close()` | After #335 is settled |
| Stream start refuses odd widths or heights for NV12, NV21, I420 and P010 | `0ecbbb6` | `uvc_stream_start()` | Yes |
| A refused allocation preserves the output frame. Copying into a caller-owned frame leaks no metadata | `0ecbbb6` | `uvc_ensure_frame_size()`, `uvc_duplicate_frame()` | Yes |
| Honor `DISABLE_JPEG` when the parent uses libjpeg and find Threads for the installed static library | `0ecbbb6` | `CMakeLists.txt`, `libuvcConfig.cmake` | Yes |
| The kernel driver goes back when a claim fails | `4868e57` | `src/device.c:1104-1126` | No |
| Helper that gives the driver back after a crash | `b3be8d9`, `7a81419` | `src/reattach_guard.c` | No |
| No division by zero in the printed rates | `78b016e` | `src/diag.c:140-142` | No |

These have an upstream equivalent now: `f4af02a`, `eae7f49`, `71588db`, `7ae3f8e`,
`12f7bf4`, and the metadata fix in `3195bbc`.

These touch only tests, documentation or CI: `21bc89a`, `0d1d2a4`, `c8580c7`,
`6210f2f`, `016e514`, `7b37f90`, `322c3d3`, `57b2cd2`, `235397c`, `31ee92a`,
`6735daf`, `d309575`, `fd95ade`, `5ad8067`, `4821d2d`, `3a5ecc2`.

## Intentionally different from upstream

Git does not offer a dropped change again. Check every row here at the next sync.

| Topic | Ours | Upstream | Upstream commits |
|---|---|---|---|
| Frame format values | H.264 is 8, H.265 is 9, P010 is 19 (`include/libuvc/libuvc.h:75-90`). New upstream formats go after our last value. | No H.265, so every later value is one lower. | `8e1307bf` |
| `bcdUVC` field name | Kept (`include/libuvc/libuvc.h:444`). | Renamed to `reserved`. | `d4b7819d` |
| Power mode constants | 0x0b and 0x1b (`include/libuvc/libuvc.h:243-244`), translated when sent. The old getter returns the whole byte. | 0 and 1. The getter returns the low four bits. | `1e3d9ce9`, `3f8902b4` |
| Parser signatures | The device parameter stays (`src/device.c:1457-1460`). | Removed. | `7a000a65` |
| One or two bytes after the last descriptor block | Refused (`src/device.c:1239-1244`, `src/device.c:1544-1549`). | Ignored. | `665ac2ad` |
| Short input terminal that is not a camera | Accepted from 6 bytes (`src/device.c:1327-1336`). | Refused below 15 bytes. | `665ac2ad` |
| Broken still image descriptor | Ignored (`src/device.c:1891-1900`). | Refuses the camera. | `665ac2ad` |
| Streaming interface lookup | By number (`src/device.c:1522-1530`). | The number is used as a position. | `665ac2ad`, `71ec3388` |
| Frame size repair | Only MJPEG changes. For a missing size use width × height × 2 for MJPEG. All other formats still use their reported depth, including frame-based formats, with the same width × height × 2 fallback for zero depth (`src/device.c:1706-1739`). | None. | `8c2a7624` |
| MJPEG in both printed listings | Flags. | Bits per pixel. | `8c2a7624` |
| MJPEG picture of the wrong size | Refused before libjpeg starts on it. | Refused after that, when a progressive picture is already in memory for the size it claims. | `4e48e690` |
| MJPEG output size that does not fit in `size_t` | `UVC_ERROR_NO_MEM`. The decoder also compares the buffer with the rows. | The product wraps, and a buffer that is too small can pass. | `53d753ad` |
| MJPEG picture whose data ends early | `UVC_ERROR_OTHER` when a scan runs short, a component has no scan, or an end marker is missing and more could have followed. A complete picture that lacks only its end marker converts, with three exceptions that are refused: arithmetic coding, lossless in several scans, and a progressive picture that stops before full precision. | Converted, with the missing part made up. `TruncatedInputStaysInBounds` in `test/test_frame_mjpeg.cc` describes that but checks only the bounds. | none |
| The libjpeg decompressor | Belongs to `uvc_mjpeg_convert()`, which destroys it in one place. `uvc_mjpeg_decode()` calls `setjmp()`. | A local variable of the function that calls `setjmp()`, so it has no defined value after an error. | none |
| Rate 0, or a step of 0, on an interval range | Skip rate 0. With step 0 only the minimum interval matches. If a range was passed over and no other frame matches, return `UVC_ERROR_INVALID_PARAM` (`src/stream.c:547-559`, `src/stream.c:585-589`, `src/stream.c:603`). | Rate 0 takes the shortest interval. A step of 0 allows the whole range. | `8e89bb09` |
| Clock after a probe | Always from the VideoControl header (`src/stream.c:277-279`). | From the camera's probe answer. | `cf5b46df` |
| Larger committed payload | Automatic selection and exact intervals accept it for the same format and frame. Direct probes reject increases above a nonzero proposal. Start still checks isochronous capacity before allocating transfers. | Always accepted. | `2dc815ec` |
| Failed probe transfer | The error is returned (`src/stream.c:802-809`). | Ignored. | none |
| Short probe reply | `uvc_query_stream_ctrl()` refuses 1 to 25 bytes with `UVC_ERROR_IO` and leaves the settings as they were. With 26 to 33 bytes the UVC 1.1 fields keep their values. | Decoded whatever its length. Bytes that did not arrive read as 0. | `cf5b46df` |
| Stream settings after stop | On success, `uvc_stream_ctrl()` takes the polling lock before replacing buffers and storing the settings. It drops the unread frame even if the size stays the same. `uvc_stream_get_current_ctrl()` reads the settings under the same lock. | Stores and reads the settings without the polling lock. Does not replace buffers or drop the unread frame. | `ba936dc2` |
| Payload header that is short or reports an error | The whole picture is dropped (`src/stream.c:1097-1116`, `src/stream.c:1133-1138`). | Only that payload is dropped. | `051eeb64`, `8ec3dc0c` |
| Compressed picture larger than `dwMaxVideoFrameSize` | Delivered whole: the buffer grows, and a bulk payload that goes past `dwMaxPayloadTransferSize` is joined. Above the safety limit it is dropped as a whole, and the eighth since the start or the last published picture reports the stream lost. A picture ends at its EOF or the next frame ID. | Cut off at the limit and published there. The rest can follow as a second picture. | none |
| Payload size of 0 at start | Refused (`src/stream.c:1610-1611`). | The first setting with bandwidth is used. | `38a143fb` |
| Maximum still image sizes | Asked from the selected streaming interface. | Asked from the interface number already in the caller's block, which is 0 when the block is empty. | none |
| Start and stop | Our own start cleanup (`src/stream.c:1818-1846`) and a time limit on stop (`src/stream.c:2137-2165`). A failed start returns `UVC_ERROR_IO`, `_ACCESS`, `_NO_DEVICE`, `_BUSY` or `_NO_MEM` for that cause, and `UVC_ERROR_OTHER` for any other. | A failed start calls `uvc_stream_stop()` and returns the libusb number unchanged. Stopping a running stream waits without a limit. | `e7685680` |
| Event thread | `uvc_open()` starts it before the status transfer and returns `UVC_ERROR_NO_MEM` if it cannot start. An atomic flag and `libusb_interrupt_event_handler()` stop it, also after a failed open. One wait lasts at most a second. | Started last, and a failure to start it is ignored. A plain `int` that libusb reads too stops it, and `libusb_close()` wakes it. | `ca424694` |
| Wait for the status transfer on close | Half a second at most, then the handle is kept. The wait handles events only in a context that the program supplied. | After v0.0.10 (#335): no limit, and the wait always handles events. | `ebdab107` |
| Oldest libusb | 1.0.21, required by `cmake/FindLibUSB.cmake` and `libuvc.pc.in`. | Any 1.0. | none |
| Out of memory in `uvc_init()`, or while a start reads a SuperSpeed companion descriptor | `UVC_ERROR_NO_MEM`. | `uvc_init()` writes through a null pointer. The start uses the packet size of the endpoint alone. | none |
| Transfer count | Fixed storage, count set at run time (`src/stream.c:1551-1571`). | CMake variable. | `eb48fdbf` |
| Unreadable status endpoint | Message on standard error (`src/device.c:409-412`). | Debug builds only. | `5ae4bb8b`, `a6e73373` |
| Out of memory while listing, finding or opening a camera | `UVC_ERROR_NO_MEM`, and nothing is kept. A search passes over no camera and returns no partial list. | Most allocations are used unchecked. A lack of memory in libusb is ignored or becomes `UVC_ERROR_IO`. | none |
| Endpoint count without an endpoint array | Treated as no endpoints everywhere. | Checked only in the search for VideoStreaming descriptors. Open and stream start read the missing array. | `71ec3388` |
| Failed claim | `uvc_claim_if()` hands the kernel driver back if this process still owes it, and otherwise attaches nothing. | The driver stays detached. | none |
| Camera without a linked video stream | `uvc_get_format_descs()` returns `NULL`, and the example checks for it. | Reads through a null pointer. | none |
| Status and button callbacks | The callback and its pointer are set and read together under the status lock. The callback runs without the lock. | Set and read separately without a lock, so an event can bring the wrong pointer or call an empty callback. | none |
| Test and sanitizer options | `BUILD_TESTING` is our C suite, `LIBUVC_BUILD_GTEST` is upstream's, `LIBUVC_SANITIZE` selects the sanitizer. | `BUILD_TESTING` and `ENABLE_SANITIZERS`. | `aa0c7891` |
| Upstream tests we change | Parser calls pass a device. The stream fixture sets `frame.library_owns_data`, because ours does not grow a buffer it does not own (`src/stream.c:1966-1967`), and checks that `_uvc_populate_frame()` succeeds (`src/stream.c:1915`). A new case in `test/test_stream.cc` checks the clamp when data of a raw picture crosses the frame size. | As in `test/`. | `59550983`, `b0e9bc78`, `051eeb64` |
| Platforms and workflows | Linux only, our own workflows. | Also Android and macOS. | `61786a7c`, `47b19e7c`, `d56f2366`, `53982ebb` |

## Next upstream tag

1. Fetch the tag by URL, without adding a remote:
   `git fetch https://github.com/libuvc/libuvc refs/tags/<new>:refs/tags/upstream-<new>`
2. List the new commits:
   `git log --no-merges --oneline --abbrev=8 0cdcd62f93e4f37bdce5ebd729cd7fcabc402f24..upstream-<new>`
3. Add `docs/upstream/ledger-<new>.md` with one row per commit. Check each verdict
   against the code. Read "Intentionally different from upstream" and every "ours
   kept" and "dropped" row again.
4. Check that no commit is missing. This prints nothing when the table is complete:

   ```sh
   comm -3 \
     <(git rev-list --no-merges 0cdcd62f93e4f37bdce5ebd729cd7fcabc402f24..upstream-<new> | cut -c1-8 | sort) \
     <(grep -oE '^\| [0-9a-f]{8} ' docs/upstream/ledger-<new>.md | tr -d '| ' | sort)
   ```

5. Merge with `git merge --no-ff --no-commit upstream-<new>` and resolve by the
   table. Compare the result with both parents, also where Git reports no conflict.
6. Run all gates and land it as a merge commit. Never squash or rebase it.
