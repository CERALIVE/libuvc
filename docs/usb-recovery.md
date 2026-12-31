# USB recovery

[Back to the README](../README.md)

This page explains how the library gives a camera back to the system, and what happens after a
crash.

## Why this matters

On Linux, the kernel driver `uvcvideo` normally owns a USB camera and provides it as
`/dev/video0` or similar. libuvc needs the camera for itself, so it detaches that driver.

The driver doesn't come back by itself. Somebody has to ask the kernel to attach it again.
If nobody does, `/dev/video0` stays missing until the camera is plugged in again.

## What the library does

| What happened | What the library does |
|---|---|
| Your program calls `uvc_close()` | Stops everything, releases the camera and asks the kernel to attach the driver again |
| The library detached the driver but then couldn't claim the camera | Asks the kernel to attach the driver again right away. Your program gets the original error |
| Your program crashes or is killed | A helper process asks the kernel to attach the driver again (Linux only) |
| USB transfers don't end during a close | Leaves the driver detached for now. The helper tries later |
| A streaming camera stops answering video requests | After a short check, the library leaves the driver to the helper if one is running |

## The helper process

A program that is killed can't clean up after itself. So when the library first claims a part
of a camera, it starts a small helper process, one for each open camera.

The helper waits on a pipe whose other end your program holds open. It wakes when the last copy of
that end is closed:

- **When your program ends**, however it ended. The kernel closes the pipe.
- **When your program replaces itself** with another one through `exec`.
- **After a normal close.** The library closes the pipe when it frees the camera's handle.

The helper then looks for parts of the camera that still have to go back. After a normal close there
are usually none, and it exits. Otherwise, for example after a camera that answered nothing, it opens
the camera, checks that it's still the same model at
the same USB address, and asks the kernel to attach the driver again.

You may notice a second process with your program's name. That is the helper. Your program doesn't have
to wait for it. At its start, it closes the files that it inherited from your
program, up to the limit for open files and at most the first 65,536 file descriptors. A file with a
higher number stays open until the helper exits.

### Limits

The helper is a best effort. It can't return the camera if:

- **it is killed too.** For example, a service manager may stop every process that belongs to
  a service
- **it may not open the camera.** It needs access to the device file under `/dev/bus/usb`,
  even if your program received an open file and used `uvc_wrap()`
- **the camera stays busy.** The helper tries each part of the camera for about two seconds,
  then gives up on it
- **the pipe stays open.** If your program created a child process with `fork()` that is still running
  and hasn't called `exec`, the child holds a copy. The helper waits until the child ends too
- **the camera was plugged in again.** It then has a new address, and the kernel sets it up
  as a new device
- **it couldn't be started.** The library then continues without it

If the camera hasn't come back, unplug it and plug it in again.

### Turn it off

```sh
cmake -S . -B build -DLIBUVC_REATTACH_GUARD=OFF
```

The library still tries to give the camera back after a normal close and after a failed claim.

## When a camera stops answering

### It answers nothing, but its transfers end

After a bulk or isochronous stop, `uvc_stream_close()` and `uvc_close()` check video before releasing
each part of the camera. Each check waits up to half a second.
If no answer comes, the library skips its own interface reset. It does
the same if a camera of any kind didn't answer the last request of its setup, or the question of
[`uvc_check_response()`](streaming.md#check-that-the-camera-answers).
It also checks if all three attempts to select an isochronous video setting failed.
On Linux those attempts can still take about 15 seconds before the close begins.

The question asks for the camera's last error code, which is a video request. So a camera that hangs, but
still answers the requests that every USB device knows, counts as silent too. Only a timeout counts.
If the camera refuses the question, it gets the usual cleanup.

The kernel driver asks the camera several things when it gets it back, and it waits for each answer too.
The helper does that part, so your program doesn't wait for it. The [limits of the helper](#limits) apply
here too, although your program is still running.

Until the driver is done, the system lets nobody else open that camera. If it stays silent, that can take
half a minute. That wait comes before the two-second video check used by the capture plugin.
The usual 2.5 seconds for that check and close does not include it. A search can also wait for
**another** camera:
`uvc_find_device()`, `uvc_find_devices()` and `uvc_get_device_descriptor()` open cameras to read their
names and serial numbers. `uvc_get_device_list()` opens none. If you know the bus number and address of
the camera you want, pick it from that list.

If no helper is running, for example because it was killed, the library attaches the driver itself. The
close then takes as long as the driver does. Even with a helper, Linux can still reset an isochronous
interface when it releases it. In simulation, checking a silent camera's two interfaces
took one second in all. Linux can spend up to five more seconds on that reset, so allow
about six seconds with the helper. This isn't a measured time or a deadline. The old
estimate of 40 seconds without the checks was probably low: the driver can send several
requests and wait for each one.

### Its transfers don't end

`uvc_close()` waits for the USB transfers to end, but not without a limit. For each stream it gives up
after [five one-second waits have run out](streaming.md#stop-and-close). For the camera's status
messages it gives up after about half a second. It also waits for a callback that is still running, and
that wait has no limit.

If your program passed its own libusb context to `uvc_init()`, it has to handle that context's events. While
`uvc_close()` waits for the status messages to end, it handles them too, so the callbacks of that context can run
on the thread that closes the camera. It doesn't do this for open streams: keep handling events until they have
stopped.

If a transfer still hasn't ended, USB may write to its memory later. The library then:

- keeps that memory until your program ends, instead of freeing it
- keeps the camera claimed, so the driver isn't attached yet
- leaves the rest to the helper

If this happens often in a program that runs for a long time, restart the program now and then to free
the memory.

## For maintainers

[Rules for closing a camera](maintainers/usb-teardown.md) lists what the code has to keep so that the
steps above work.
