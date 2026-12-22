# libuvc

Parent: https://github.com/CERALIVE/ceralive/blob/master/AGENTS.md

<!-- workspace-hard-rules:begin -->
## Workspace hard rules (identical in every CeraLive AGENTS.md)
- Commits and PRs carry the human author only: no Co-authored-by, no AI attribution.
- Start from the updated canonical branch; rebase to update; never `reset --hard` or discard others' work.
- One focused PR per repo, opened against CERALIVE/<repo>; the root policy PR merges first.
- A repo is self-contained: no path above its root; consume @ceralive packages from the registry, never link:/file:.
- Never delete, skip or weaken a test; every behavior change ships with a test.
- A user-visible change updates docs.ceralive.tv in English and Spanish (es-419), and any ceralive.tv claim it touches, in the same release.
- AGENTS.md holds rules and routing only, within budget; contracts and history live in docs/agents/.
- Full canon: https://github.com/CERALIVE/ceralive/blob/master/AGENTS.md
<!-- workspace-hard-rules:end -->

## ROLE

CeraLive's libusb-based UVC library fork, maintained for
[`gstlibuvcsrc`](https://github.com/CERALIVE/gstlibuvcsrc).
Adds H.265 support, damaged-frame handling and Linux driver-reattach protection.
Forked from libuvc v0.0.7; upstream release tags are merged, last v0.0.10.

## STRUCTURE

- `src/` — library implementation and driver-reattach helper.
- `include/` — public headers and generated configuration template.
- `cmake/` — dependency discovery modules.
- `tests/` — our hardware-independent regression suite (C, `BUILD_TESTING`).
- `test/` — upstream's GoogleTest suite and fuzz targets (`LIBUVC_BUILD_GTEST`).
- `docs/` — one page per topic for users and contributors, linked from the README; `docs/evidence/` for test evidence; `docs/upstream/` has one ledger per merged upstream tag.
- `cameras/` — camera data.
- `.github/workflows/` — build, warnings, generated controls, regression, ThreadSanitizer, AddressSanitizer (with leaks), UndefinedBehaviorSanitizer and clang (upstream's suite, saved fuzz inputs) gates; nightly fuzzing.

## COMMANDS

Prerequisites: CMake 3.21, a C compiler, pkg-config, libusb 1.0.21 or newer, libjpeg and jq. The CTest suite also needs Bash, Python 3 and PyYAML.
Local builds do not require ccache. Run both shared-library auto-detach variants:

```bash
cmake -B build -DBUILD_SHARED_LIBS=ON -DBUILD_EXAMPLE=OFF -DBUILD_TEST=OFF -DBUILD_TESTING=OFF -DLIBUVC_AUTO_DETACH_KERNEL_DRIVER=ON
cmake --build build --parallel
cmake -B build-off -DBUILD_SHARED_LIBS=ON -DBUILD_EXAMPLE=OFF -DBUILD_TEST=OFF -DBUILD_TESTING=OFF -DLIBUVC_AUTO_DETACH_KERNEL_DRIVER=OFF
cmake --build build-off --parallel
test -f build/libuvc.so && test -f build/libuvc.a
```

Hardware-independent suite, guard-off rollback and JPEG-off build:

```bash
cmake -S . -B build/regression -DCMAKE_BUILD_TYPE=Debug -DCMAKE_BUILD_TARGET=Static -DBUILD_SHARED_LIBS=OFF -DBUILD_EXAMPLE=OFF -DBUILD_TEST=OFF -DBUILD_TESTING=ON
cmake --build build/regression --parallel
ctest --test-dir build/regression --show-only=json-v1 | jq -e '.tests | length == 189'
ctest --test-dir build/regression --output-on-failure --no-tests=error
cmake -S . -B build-noguard -DCMAKE_BUILD_TYPE=Debug -DCMAKE_BUILD_TARGET=Static -DBUILD_SHARED_LIBS=OFF -DBUILD_EXAMPLE=OFF -DBUILD_TEST=OFF -DBUILD_TESTING=ON -DLIBUVC_REATTACH_GUARD=OFF
cmake --build build-noguard --parallel
ctest --test-dir build-noguard --show-only=json-v1 | jq -e '(.tests | length == 174) and ([.tests[].name] | map(startswith("libuvc.reattach.")) | any | not)'
ctest --test-dir build-noguard --output-on-failure --no-tests=error
cmake -S . -B build-nojpeg -DCMAKE_BUILD_TYPE=Debug -DCMAKE_BUILD_TARGET=Static -DBUILD_SHARED_LIBS=OFF -DBUILD_EXAMPLE=OFF -DBUILD_TEST=OFF -DBUILD_TESTING=ON -DDISABLE_JPEG=ON
cmake --build build-nojpeg --parallel
ctest --test-dir build-nojpeg --show-only=json-v1 | jq -e '(.tests | length == 181) and ([.tests[].name] | map(startswith("libuvc.mjpeg.")) | any | not)'
ctest --test-dir build-nojpeg --output-on-failure --no-tests=error
```

ThreadSanitizer, AddressSanitizer and UndefinedBehaviorSanitizer: follow [sanitized builds](docs/testing.md#sanitized-builds)
and the exact commands in `.github/workflows/build.yml`; keep the thread job's scoped test filter.
Fix a reported leak; never suppress it or turn leak detection off.
Upstream's suite: [testing](docs/testing.md#upstreams-test-suite); it needs clang and GoogleTest.
`BUILD_TEST` is an interactive camera/display demo, not the automated suite.

## WHERE TO LOOK

| Task | Contract |
|------|----------|
| Fork scope and status | [README.md](README.md) |
| Build options | [docs/building.md](docs/building.md) |
| Mode selection, start, stop and frame delivery | [docs/streaming.md](docs/streaming.md), [docs/frames.md](docs/frames.md) |
| Comparison with upstream for users | [docs/differences.md](docs/differences.md) |
| What each upstream commit became, deliberate differences, next sync | [Upstream ledger](docs/upstream/ledger-v0.0.10.md) |
| USB teardown, quarantine and reattach | [Rules the close path must keep](docs/usb-recovery.md#for-contributors-rules-the-close-path-must-keep) |
| Regression scope | [Compatibility evidence](docs/evidence/uvc-camera-compat-stability.md) |
| Changes, changed test expectations, unqualified cameras | [CHANGELOG.ceralive.md](CHANGELOG.ceralive.md) |
| Shared-library version and build options | `CMakeLists.txt` |
| Exact test inventory and sanitizer gate | `.github/workflows/build.yml` |
| Fuzz targets, input format and saved inputs | [test/fuzz/README.md](test/fuzz/README.md) |

## HARD RULES

- Keep this BSD-3-Clause fork maintained for gstlibuvcsrc; CeraLive additions keep the same license.
- Source dependency only: no `.deb`, and not in device-image `REPOS`.
- Keep the libuvc SONAMEs; `CMakeLists.txt` derives shared-library SOVERSION from the existing major version.
- Sync upstream only by merging a release tag with a merge commit and a new ledger; never squash, rebase onto upstream, merge its `main` or keep an `upstream` remote.
- Never renumber `uvc_frame_format`: H.264 is 8, H.265 is 9, and new formats go after the last one.
- Preserve the five USB teardown rules in `docs/usb-recovery.md` and armed quarantine behavior.
