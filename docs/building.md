# Building

[Back to the README](../README.md)

## Requirements

| Needed for | What |
|---|---|
| The library | A C compiler, CMake 3.21 or newer, pkg-config, libusb 1.0.21 or newer |
| Decoding MJPEG (optional) | libjpeg |
| The tests | See [Testing](testing.md) |

If CMake can't find libjpeg, it prints a warning and builds the library without MJPEG
decoding. MJPEG frames are still delivered, but the library can't convert them.

We build and test on Linux. Some code for macOS and Android comes from upstream, and we
don't test it.

## Build and install

```sh
cmake -S . -B build
cmake --build build --parallel
sudo cmake --install build
```

This makes an optimized shared library and a static one, plus the `example` program. After
installing to the default location on Linux, run `sudo ldconfig` so that programs find the
new library.

To install somewhere else, set the location in the first command, for example
`cmake -S . -B build -DCMAKE_INSTALL_PREFIX=/opt/libuvc`. The pkg-config file records that path, so
don't change it only at the install step.

To change an option, pass it to the first command, for example
`cmake -S . -B build -DDISABLE_JPEG=ON`.

## Options

### What gets built

| Option | Default | Effect |
|---|---|---|
| `CMAKE_BUILD_TARGET` | `Both` | Which library to build: `Shared`, `Static` or `Both`. For `Static`, see [below](#build-only-the-static-library) |
| `LibUVC_STATIC` | not set | `ON` makes the example, and projects that include the source tree, use the static library |
| `CMAKE_BUILD_TYPE` | `Release` | The usual CMake build type |
| `DISABLE_JPEG` | `OFF` | `ON` leaves out MJPEG decoding and the need for libjpeg |
| `LIBUVC_INSTALL` | `ON` | Generates the install rules |
| `BUILD_EXAMPLE` | `ON` | Builds the `example` program |
| `BUILD_TEST` | `OFF` | Builds `uvc_test`, a camera viewer. This is not the test suite |

`BUILD_SHARED_LIBS` doesn't choose the kind of library here. Use `CMAKE_BUILD_TARGET`.

#### Build only the static library

The example program uses the shared library unless you say otherwise, so set both options:

```sh
cmake -S . -B build -DCMAKE_BUILD_TARGET=Static -DLibUVC_STATIC=ON
cmake --build build --parallel
```

If you don't need the example, `-DCMAKE_BUILD_TARGET=Static -DBUILD_EXAMPLE=OFF` works too.

### How the library behaves

| Option | Default | Effect |
|---|---|---|
| `LIBUVC_REATTACH_GUARD` | `ON` | Starts a helper that gives the camera back after a crash. Linux only. See [USB recovery](usb-recovery.md) |
| `LIBUVC_AUTO_DETACH_KERNEL_DRIVER` | `ON` | Turns on libusb's automatic driver detach for cameras opened with `uvc_wrap()` |
| `LIBUVC_PACKETS_PER_TRANSFER_MAX` | 32 | Largest number of packets in one isochronous USB transfer, from 1 to 32 |
| `ENABLE_UVC_DEBUGGING` | `OFF` | Prints debug messages |

If starting a stream fails with `submiturb failed, errno=12`, the system has run out of
memory for USB. Lower the packet limit, for example with
`-DLIBUVC_PACKETS_PER_TRANSFER_MAX=8`. You can also use fewer transfers, which you set
while the program runs. See [Streaming](streaming.md#number-of-usb-transfers).

Turning `LIBUVC_AUTO_DETACH_KERNEL_DRIVER` off doesn't stop the library from detaching the
system's camera driver. It still does that itself when it claims a part of the camera.

### For developers

| Option | Default | Effect |
|---|---|---|
| `ENABLE_WARNINGS` | `ON` | Builds with `-Wall -Wextra`, except with MSVC |
| `WARNINGS_AS_ERRORS` | `OFF` | Makes a warning stop the build |
| `BUILD_TESTING` | `OFF` | Builds our test suite |
| `LIBUVC_BUILD_GTEST` | `OFF` | Builds upstream's test suite |
| `BUILD_FUZZERS` | `OFF` | Builds the fuzzers. Needs clang and `LIBUVC_BUILD_GTEST=ON` |
| `LIBUVC_SANITIZE` | empty | `thread`, `address`, `undefined` or `address,undefined` |

[Testing](testing.md) shows how to use these.

To speed up repeated builds, you can use [ccache](https://ccache.dev/):

```sh
cmake -S . -B build -DCMAKE_C_COMPILER_LAUNCHER=ccache -DCMAKE_CXX_COMPILER_LAUNCHER=ccache
```

## Using libuvc in your project

### With pkg-config

```sh
cc app.c $(pkg-config --cflags --libs libuvc) -o app
```

### With CMake, after installing libuvc

```cmake
find_package(libuvc REQUIRED)
target_link_libraries(app PRIVATE LibUVC::UVCShared)
```

Use `LibUVC::UVCStatic` for the static library.

### With CMake, as part of your source tree

```cmake
add_subdirectory(libuvc)
target_link_libraries(app PRIVATE LibUVC::UVC)
```

`LibUVC::UVC` is the shared library. To build and use only the static one:

```cmake
set(CMAKE_BUILD_TARGET Static)
set(LibUVC_STATIC ON)
add_subdirectory(libuvc)
target_link_libraries(app PRIVATE LibUVC::UVC)
```

If your project also builds libusb itself and provides it as its own CMake target, set
`LIBUVC_INSTALL` to `OFF`. The installed CMake package couldn't refer to that target, and
CMake would refuse to generate the build.

## Example programs

- [`src/example.c`](../src/example.c) finds the first camera, prints what it offers and
  streams from it for 10 seconds. It is built as `build/example`.
- [`src/test.cxx`](../src/test.cxx) shows the camera in a window. Build it with
  `-DBUILD_TEST=ON`. It needs OpenCV, a camera and a display, and it doesn't work on macOS.
