# Rules for closing a camera

[Back to USB recovery](../usb-recovery.md)

This page is for people who change the library's code.

`uvc_close()` in [`src/device.c`](../../src/device.c) depends on the five rules below. Breaking
one can leave a camera without a driver or make the program use freed memory, and you can't
see that from the calling code. The `libuvc.teardown`, `libuvc.reattach` and `libuvc.race`
[tests](../testing.md) cover them.

A few terms: a UVC camera has one **control interface** and one or more **streaming
interfaces**. The **status transfer** is a USB transfer on the control interface that waits for
messages from the camera, such as a button press. It submits itself again after each message.
The **event thread** is where libusb runs the library's transfer callbacks.

## 1. Stop the status transfer before releasing any interface

If the status transfer submits itself after its interface was released, the kernel claims the
interface for the program again and pushes the driver out. The final `libusb_close()` then
leaves the interface without a driver.

`status_mutex` makes the callback's check for "are we stopping?" and its next submission one
step, so a stop can't slip in between.

This rule includes the interfaces of open streams. `uvc_close()` ends the streams after the
status transfer and releases their interfaces together with the others. `uvc_stream_close()`
on its own releases its interface at once.

## 2. Release every claimed interface, the control interface last

A failed setup can leave a streaming interface claimed without an open stream, so the list to
release is `devh->claimed`, not the list of streams.

Attaching the driver to the control interface makes `uvcvideo` set up the whole camera, and
for that it has to claim the streaming interfaces. They must be free by then.

Take the interface numbers from `devh->claimed` and `info->ctrl_if.bInterfaceNumber`. Don't
assume them. A camera can use any numbers and can have several streaming interfaces.

## 3. Use the status flags only under `status_mutex`

The closing thread and the event thread share `status_xfer_submitted` and
`status_xfer_stopping`. Read and write both only while holding `status_mutex`, on both threads.
`volatile` isn't enough: the closing thread could see "done" and free the memory while the
callback still uses it.

## 4. After a cancel, wait for the callback

`libusb_cancel_transfer()` can return `LIBUSB_ERROR_NOT_FOUND` when the transfer was already
cancelled but its callback hasn't run yet. Freeing the transfer then is undefined behavior.

So only `_uvc_status_callback()` clears `status_xfer_submitted`, and the stop waits for that
with a time limit, whatever the cancel returned.

The callback runs only when someone handles libusb's events. If the program supplied the libusb
context, there may be no event thread, so the stop handles events itself between its short sleeps.

## 5. Plan for the driver's return before detaching it

Rules 1 to 4 need a program that is still alive. A killed program runs none of that code.

- `uvc_claim_if()` registers the interface with the helper **before** it detaches the driver.
- The interface is unregistered only when nothing is owed any more: after `uvc_release_if()`
  has given the driver back, or after a claim that failed and left the driver in place or put
  it back.
- If the detach worked but the claim failed, `uvc_claim_if()` attaches the driver again
  itself. Nothing else would, because `uvc_release_if()` skips interfaces that aren't in
  `devh->claimed`. If that attach fails, the interface stays registered.
- If the camera answers nothing, `uvc_release_if()` releases the interface but leaves it registered,
  and the helper attaches the driver once the handle is closed. Attaching it there would make the close
  wait for every request of the driver. libusb can attach it during the release as well, so that is
  turned off first. If no helper is running, `uvc_release_if()` attaches the driver itself. An interface
  stays registered when the helper is gone, so `uvc_reattach_guard_will_rebind()` checks the process too.
- After a bulk or isochronous stop, check video before each interface release.
  Only bulk streams clear the endpoint, and even a successful clear says nothing about video.
  A new setup replaces that stop result. During setup, ask only after a timeout.
  If selecting the video setting fails on all three attempts, check at release regardless
  of the error. No video transfer has been submitted for that start. Only a timeout of
  the fresh video check counts as silence. A refusal or unplug still gets the normal reset attempt.
- That question has to be a video request. A camera can hang and still answer the requests that every USB
  device knows. The driver that gets it back sends video requests, so attaching it would wait.
- `uvc_reattach_guard_destroy()` runs from `uvc_free_devh()`, the one place where the camera's
  handle is really freed.

## Keep a stuck handle claimed and registered

When a transfer doesn't end in time, the library keeps the whole handle, as described in
[When a camera stops answering](../usb-recovery.md#its-transfers-dont-end). The code calls this a
quarantine. **It must not release or reattach anything in that state:**

- With a stuck status transfer, releasing the control interface causes the problem in rule 1.
- With a stuck stream, its interface can't be released. Releasing only the control interface
  would make `uvcvideo` set up the camera without its streaming interface, and no video device
  would appear.
- Streams that ended normally keep their interfaces claimed too, for the same reason.

The handle stays registered with the helper, which tries again once the program is gone. The
`libuvc.teardown.quarantined_*` tests check this.

## Create the helper without `fork()`

The helper is created with a direct `clone` system call. The C library's `fork()` also runs
handlers that other libraries registered with `pthread_atfork()`, and one of those can block
the new process forever. See
[`include/libuvc/reattach_guard.h`](../../include/libuvc/reattach_guard.h) for the design.
