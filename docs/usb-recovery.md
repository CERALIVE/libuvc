# USB recovery

[Back to the README](../README.md)

This page explains how the library gives a camera back to the system, what happens after a
crash, and which rules the code has to keep.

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
| The camera stops answering during a close | Leaves the driver detached for now. The helper tries when your program ends |

## The helper process

A program that is killed can't clean up after itself. So when the library first claims a part
of a camera, it starts a small helper process, one for each open camera. The helper sleeps
until your program is gone, however it ended. It then opens the camera, checks that it's still
the same model at the same USB address, and asks the kernel to attach the driver again.

After a normal close there is nothing left to do, and the helper exits.

You may notice a second process with your program's name. That is the helper. It closes
its copies of your program's open files, and your program doesn't have to wait for it.

### Limits

The helper is a best effort. It can't return the camera if:

- **it is killed too.** For example, a service manager may stop every process that belongs to
  a service
- **it may not open the camera.** It needs access to the device file under `/dev/bus/usb`,
  even if your program received an open file and used `uvc_wrap()`
- **the camera stays busy.** The helper tries each part of the camera for about two seconds,
  then gives up on it
- **the camera was plugged in again.** It then has a new address, and the kernel sets it up
  as a new device
- **it couldn't be started.** The library then continues without it

In those cases, unplug the camera and plug it in again.

### Turn it off

```sh
cmake -S . -B build -DLIBUVC_REATTACH_GUARD=OFF
```

The library still gives the camera back after a normal close and after a failed claim.

## When a camera stops answering

`uvc_close()` waits for the USB transfers to end: about five seconds for each stream, and about
half a second for the camera's status messages. If a transfer still hasn't ended, USB may write
to its memory later. The library then:

- keeps that memory until your program ends, instead of freeing it
- keeps the camera claimed, so the driver isn't attached yet
- leaves the rest to the helper

If this happens often in a program that runs for a long time,
restart the program now and then to free the memory.

## For contributors: rules the close path must keep

`uvc_close()` in [`src/device.c`](../src/device.c) depends on the five rules below. Breaking
one can leave a camera without a driver or make the program use freed memory, and you can't
see that from the calling code. The `libuvc.teardown`, `libuvc.reattach` and `libuvc.race`
[tests](testing.md) cover them.

A few terms: a UVC camera has one **control interface** and one or more **streaming
interfaces**. The **status transfer** is a USB transfer on the control interface that waits for
messages from the camera, such as a button press. It submits itself again after each message.
The **event thread** is where libusb runs the library's transfer callbacks.

### 1. Stop the status transfer before releasing any interface

If the status transfer submits itself after its interface was released, the kernel claims the
interface for the program again and pushes the driver out. The final `libusb_close()` then
leaves the interface without a driver.

`status_mutex` makes the callback's check for "are we stopping?" and its next submission one
step, so a stop can't slip in between.

This rule includes the interfaces of open streams. `uvc_close()` ends the streams after the
status transfer and releases their interfaces together with the others. `uvc_stream_close()`
on its own releases its interface at once.

### 2. Release every claimed interface, the control interface last

A failed setup can leave a streaming interface claimed without an open stream, so the list to
release is `devh->claimed`, not the list of streams.

Attaching the driver to the control interface makes `uvcvideo` set up the whole camera, and
for that it has to claim the streaming interfaces. They must be free by then.

Take the interface numbers from `devh->claimed` and `info->ctrl_if.bInterfaceNumber`. Don't
assume them. A camera can use any numbers and can have several streaming interfaces.

### 3. Use the status flags only under `status_mutex`

The closing thread and the event thread share `status_xfer_submitted` and
`status_xfer_stopping`. Read and write both only while holding `status_mutex`, on both threads.
`volatile` isn't enough: the closing thread could see "done" and free the memory while the
callback still uses it.

### 4. After a cancel, wait for the callback

`libusb_cancel_transfer()` can return `LIBUSB_ERROR_NOT_FOUND` when the transfer was already
cancelled but its callback hasn't run yet. Freeing the transfer then is undefined behavior.

So only `_uvc_status_callback()` clears `status_xfer_submitted`, and the stop waits for that
with a time limit, whatever the cancel returned.

### 5. Plan for the driver's return before detaching it

Rules 1 to 4 need a program that is still alive. A killed program runs none of that code.

- `uvc_claim_if()` registers the interface with the helper **before** it detaches the driver.
- The interface is unregistered only when nothing is owed any more: after `uvc_release_if()`
  has given the driver back, or after a claim that failed and left the driver in place or put
  it back.
- If the detach worked but the claim failed, `uvc_claim_if()` attaches the driver again
  itself. Nothing else would, because `uvc_release_if()` skips interfaces that aren't in
  `devh->claimed`. If that attach fails, the interface stays registered.
- `uvc_reattach_guard_destroy()` runs from `uvc_free_devh()`, the one place where the camera's
  handle is really freed.

### Keep a stuck handle claimed and registered

When a transfer doesn't end in time, the library keeps the whole handle, as described in
[When a camera stops answering](#when-a-camera-stops-answering). The code calls this a
quarantine. **It must not release or reattach anything in that state:**

- With a stuck status transfer, releasing the control interface causes the problem in rule 1.
- With a stuck stream, its interface can't be released. Releasing only the control interface
  would make `uvcvideo` set up the camera without its streaming interface, and no video device
  would appear.
- Streams that ended normally keep their interfaces claimed too, for the same reason.

The handle stays registered with the helper, which tries again once the program is gone. The
`libuvc.teardown.quarantined_*` tests check this.

### Create the helper without `fork()`

The helper is created with a direct `clone` system call. The C library's `fork()` also runs
handlers that other libraries registered with `pthread_atfork()`, and one of those can block
the new process forever. See
[`include/libuvc/reattach_guard.h`](../include/libuvc/reattach_guard.h) for the design.
