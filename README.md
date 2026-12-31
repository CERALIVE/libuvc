# libuvc, CeraLive fork

libuvc is a C library that lets a program find USB cameras, change their settings and
receive their video. It works with cameras that follow the USB Video Class (UVC)
standard, which covers most webcams and many action cameras and HDMI capture sticks, and
it talks to them through [libusb](https://libusb.info/).

This is the fork that CeraLive maintains for live streaming, mainly for its GStreamer
capture plugin [gstlibuvcsrc](https://github.com/CERALIVE/gstlibuvcsrc). It is based on
[upstream libuvc](https://github.com/libuvc/libuvc) v0.0.10.

## What this fork adds

- **H.265 cameras.** You can receive H.265 (HEVC) video as well as H.264, MJPEG and raw.
- **No knowingly damaged frames.** If the library sees that part of a frame was lost, it
  leaves that frame out.
- **A clear signal when video is lost.** Your program can be told that a stream keeps
  losing data, instead of waiting for frames that don't come.
- **Exact frame rates.** You can ask for 29.97 or 59.94 frames per second.
- **A stop that gives up on a dead camera.** Stopping a stream gives up after five one-second
  waits for USB run out. A callback that is stuck can still keep the stop from returning.
- **The camera goes back to the system.** After a close, and on Linux also after a crash,
  the library tries to return the camera to its normal driver. If video requests time out
  after a bulk or isochronous stream, or after a failed switch to an isochronous video
  setting, the [Linux helper](docs/usb-recovery.md) can do this after the close.

## How it compares with upstream

This compares the fork with upstream v0.0.10.

| Situation | Upstream | This fork | What you gain |
|---|---|---|---|
| Camera sends H.265 | Format not supported | Supported | You can use the camera's H.265 mode |
| Part of a frame is lost over USB | Delivers the frame with a gap in it | Drops the frame | No half-broken pictures from losses the library sees |
| Camera sends a larger compressed frame than it announced | Cuts it | Delivers it whole, up to a safety limit | Large key frames arrive complete |
| All USB requests of a stream have ended, as after an unplug | No error is reported | Polling returns an error, a callback can opt in | Your program gets a clear signal to reconnect |
| Camera runs at 29.97 fps | Whole numbers only | Exact interval | You ask for the rate you mean |
| Camera stops answering during a stop | Waits for USB without a limit | Gives up after five one-second USB waits run out | A dead camera alone doesn't block the stop for good |
| Program crashes with the camera open | The system driver stays detached | A helper tries to reattach it (Linux) | No replug needed if the kernel accepts the driver back ([limits](docs/usb-recovery.md#limits)) |

[Differences from upstream](docs/differences.md) covers more differences, their limits, and
what the CeraLive plugin uses today.

## Status

**No physical camera has been qualified with this version yet.** Two cameras have been tried on
one board: a DJI Osmo Pocket 3 in H.264, and a Sony FX30 in MJPEG and NV12 with a small test
program. The automated tests simulate USB. Try your own camera before you
depend on it. The [changelog](CHANGELOG.ceralive.md#cameras-still-unqualified) says what was
tested and what to check.

We build and test on Linux.

## Getting and building libuvc

You need a C compiler, CMake 3.21 or newer, pkg-config and libusb 1.0.21 or newer. libjpeg
is optional and adds MJPEG decoding. On Debian or Ubuntu:

```sh
sudo apt install build-essential cmake pkg-config libusb-1.0-0-dev libjpeg-dev
git clone https://github.com/CERALIVE/libuvc
cd libuvc
cmake -S . -B build
cmake --build build --parallel
sudo cmake --install build
sudo ldconfig
```

[Building](docs/building.md) explains the build options and how to use the library from
your own project. [Testing](docs/testing.md) has the test commands.

## Example

This program receives video from the first camera it finds for ten seconds. The camera must
offer MJPEG at 1280x720 and 30 frames per second. Change the format, size or rate if yours
doesn't.

```c
#include <libuvc/libuvc.h>
#include <stdio.h>
#include <unistd.h>

static void on_frame(uvc_frame_t *frame, void *user) {
  (void) user;
  printf("frame %u: %zu bytes\n", frame->sequence, frame->data_bytes);
}

int main(void) {
  uvc_context_t *ctx;
  uvc_device_t *dev;
  uvc_device_handle_t *camera;
  uvc_stream_ctrl_t mode;
  uvc_error_t res = uvc_init(&ctx, NULL);

  if (res < 0) {
    uvc_perror(res, "uvc_init");
    return 1;
  }
  res = uvc_find_device(ctx, &dev, 0, 0, NULL); /* any camera */
  if (res == UVC_SUCCESS) {
    res = uvc_open(dev, &camera);
    if (res == UVC_SUCCESS) {
      res = uvc_get_stream_ctrl_format_size(camera, &mode, UVC_FRAME_FORMAT_MJPEG,
                                            1280, 720, 30);
      if (res == UVC_SUCCESS)
        res = uvc_start_streaming(camera, &mode, on_frame, NULL, 0);
      if (res == UVC_SUCCESS)
        sleep(10);
      uvc_close(camera); /* also stops the stream */
    }
    uvc_unref_device(dev);
  }
  uvc_exit(ctx);
  if (res < 0)
    uvc_perror(res, "camera");
  return res < 0;
}
```

Save it as `camera.c` and build it with
`cc camera.c $(pkg-config --cflags --libs libuvc) -o camera`.
[`src/example.c`](src/example.c) is a longer version that prints what the camera offers.

## Documentation

| Page | What it covers |
|---|---|
| [Building](docs/building.md) | Requirements, build options, linking from your project, example programs |
| [Streaming](docs/streaming.md) | Choosing a mode and frame rate, starting, stopping, error codes |
| [Frames](docs/frames.md) | Which frames are delivered or dropped, lost streams, MJPEG decoding |
| [USB recovery](docs/usb-recovery.md) | Giving the camera back to the system, also after a crash |
| [Differences from upstream](docs/differences.md) | What changed, why it helps, what to watch when switching |
| [Testing](docs/testing.md) | Test suites, sanitizers, fuzzing |
| [Changelog](CHANGELOG.ceralive.md) | Changes in this fork, release by release |

The [API reference for upstream libuvc](https://libuvc.github.io/) covers the functions
that both versions share. When listing formats, check `uvc_get_format_descs()` for
NULL before reading the first format. A camera can open without a linked video stream.

## License and credit

libuvc is available under the [BSD 3-Clause license](LICENSE.txt), and so are CeraLive's
additions. Most of this library is the work of the
[upstream libuvc](https://github.com/libuvc/libuvc) authors and contributors. The changelog
[credits](CHANGELOG.ceralive.md#credits) the people whose work and reports this version
builds on.
