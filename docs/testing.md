# Testing

[Back to the README](../README.md)

None of the automated tests need a camera. They simulate USB, so they check the library's
logic and not how a real camera behaves.

There are two test suites and two fuzzers:

| What | Where | Build option |
|---|---|---|
| Our regression tests, in C | [`tests/`](../tests) | `BUILD_TESTING` |
| Upstream's tests, with GoogleTest | [`test/`](../test) | `LIBUVC_BUILD_GTEST` |
| Fuzzers | [`test/fuzz/`](../test/fuzz) | `BUILD_FUZZERS` |

`BUILD_TEST` is something else: a [viewer program](building.md#example-programs) that needs a
camera.

## Run the regression tests

These run on Linux with GCC or Clang. Besides the [build requirements](building.md#requirements)
you need Bash, Python 3 and PyYAML (`python3-yaml` on Debian and Ubuntu).

```sh
cmake -S . -B build/regression \
  -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_BUILD_TARGET=Static \
  -DBUILD_EXAMPLE=OFF \
  -DBUILD_TESTING=ON
cmake --build build/regression --parallel
ctest --test-dir build/regression --output-on-failure --no-tests=error
```

To run one group, filter by name:

```sh
ctest --test-dir build/regression --output-on-failure -R '^libuvc\.frame\.'
```

You can compare the number of tests in your build with the number in the workflow file. This is optional
and also needs `jq`. It applies to the default configuration, with MJPEG decoding and the recovery helper
turned on:

```sh
expected=$(grep -m1 -oE 'length == [0-9]+' .github/workflows/build.yml | grep -oE '[0-9]+')
ctest --test-dir build/regression --show-only=json-v1 \
  | jq -e --argjson expected "$expected" '.tests | length == $expected'
```

It prints `true` if the numbers match. That doesn't prove that the names match. CI compares those too.

| Group | What it checks |
|---|---|
| `libuvc.generated` | The generated camera controls match their source file |
| `libuvc.descriptor` | Reading the camera's description, also when it is broken |
| `libuvc.negotiation` | Choosing a mode |
| `libuvc.transfer` | Which USB transfers are sent again |
| `libuvc.frame` | Frame delivery, loss reports, start, stop and polling |
| `libuvc.whole_picture` | Every delivered frame is compared with what a simulated camera sent |
| `libuvc.mjpeg` | MJPEG decoding |
| `libuvc.control`, `libuvc.status` | Camera controls and status messages |
| `libuvc.teardown`, `libuvc.race`, `libuvc.event_thread` | Closing a camera or changing event callbacks while other threads are active |
| `libuvc.claim`, `libuvc.reattach` | Giving the system driver back |

The `whole_picture` cases use random pictures, and each one runs with ten seeds. After a change to
`src/stream.c`, run more. The numbers are the last and the first seed, so a single one can be repeated:

```sh
build/regression/uvc_whole_picture_assertions --case storm 1000
build/regression/uvc_whole_picture_assertions --case storm 174 174
```

Also run the suite with the optional parts turned off, as CI does:

- `-DLIBUVC_REATTACH_GUARD=OFF` leaves out the `reattach` tests and the
  `teardown.quarantined` ones.
- `-DDISABLE_JPEG=ON` leaves out the `mjpeg` tests.

### Add a test

CI compares the names of all tests with a list in
[`.github/workflows/build.yml`](../.github/workflows/build.yml), so that none can disappear
unnoticed. When you add a test, add its name there and update the totals in that file.

## Sanitized builds

Sanitizers are compiler features that find memory errors, data races and undefined behavior
while the tests run. `LIBUVC_SANITIZE` applies one to the library and the tests.

### Memory errors and leaks

```sh
cmake -S . -B build/asan \
  -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_BUILD_TARGET=Static \
  -DBUILD_EXAMPLE=OFF \
  -DBUILD_TESTING=ON \
  -DCMAKE_C_COMPILER=gcc \
  -DLIBUVC_SANITIZE=address
cmake --build build/asan --parallel
ASAN_OPTIONS=detect_leaks=1:halt_on_error=1 \
  ctest --test-dir build/asan --output-on-failure --no-tests=error
```

Use GCC for this one. Clang puts its sanitizer code into the test programs, where the tests'
replacements for functions such as `malloc` would affect it.

This build has one extra test, `libuvc.sanitizer.leak_is_reported`. It leaks on purpose, to prove
that leaks are found. If you get a real leak report, fix the leak instead of suppressing it.

### Data races

```sh
cmake -S . -B build/tsan \
  -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_BUILD_TARGET=Static \
  -DBUILD_EXAMPLE=OFF \
  -DBUILD_TESTING=ON \
  -DLIBUVC_SANITIZE=thread
cmake --build build/tsan --parallel
ctest --test-dir build/tsan --output-on-failure --no-tests=error \
  -R 'libuvc\.(teardown|race|reattach|event_thread)\.|^libuvc\.(frame\.(resize_poll|mode_poll|current_ctrl)|whole_picture\.callback_gets_both)$'
```

Keep the `-R` filter. It selects the tests in which threads share library data. Some of the others
share the test's own data without locks, so a report there can be about the test and not the
library.

### Undefined behavior

```sh
cmake -S . -B build/ubsan \
  -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_BUILD_TARGET=Static \
  -DBUILD_EXAMPLE=OFF \
  -DBUILD_TESTING=ON \
  -DLIBUVC_SANITIZE=undefined
cmake --build build/ubsan --parallel
ctest --test-dir build/ubsan --output-on-failure --no-tests=error
```

A report fails the test.

## Upstream's test suite

This needs clang and GoogleTest (`libgtest-dev` on Debian and Ubuntu). The command below also
builds the fuzzers and runs their saved inputs as tests:

```sh
cmake -S . -B build/clang \
  -DCMAKE_BUILD_TYPE=Debug \
  -DCMAKE_C_COMPILER=clang \
  -DCMAKE_CXX_COMPILER=clang++ \
  -DCMAKE_BUILD_TARGET=Static \
  -DBUILD_EXAMPLE=OFF \
  -DLIBUVC_BUILD_GTEST=ON \
  -DBUILD_FUZZERS=ON \
  -DLIBUVC_SANITIZE=address,undefined
cmake --build build/clang --parallel
ctest --test-dir build/clang --output-on-failure --no-tests=error
```

## Fuzzing

A fuzzer feeds the library random and broken input to find crashes. There is one for the camera's
description and one for video payloads, because both come straight from the device. CI runs them
every night. The [fuzzing guide](../test/fuzz/README.md) explains how to run them and how to keep
an input that caused a crash.

## Check the generated controls

The functions for camera controls, such as `uvc_set_brightness()`, are generated from
[`standard-units.yaml`](../standard-units.yaml) by [`src/ctrl-gen.py`](../src/ctrl-gen.py). After
changing either file, check that the generated code still matches:

```sh
bash tests/check-controls.sh
```

It compares `src/ctrl-gen.c`, the marked part of `include/libuvc/libuvc.h` and the YAML file with
the generator's output, and changes nothing in the repository.

## What CI runs

| Check | Notes |
|---|---|
| Regression tests | On Ubuntu 22.04 and 24.04, also without the crash helper and without JPEG |
| Sanitizers | The three builds above |
| Upstream's tests and saved fuzzer inputs | With clang |
| Compiler warnings | GCC and clang, with `WARNINGS_AS_ERRORS=ON` |
| Use from another project | Links the installed library, and includes the source tree in another build |
| Fuzzing | Every night |

[Compatibility evidence](evidence/uvc-camera-compat-stability.md) records in detail what the tests
do and don't show.
