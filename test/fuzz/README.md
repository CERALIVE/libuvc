# Fuzzing libuvc

libuvc parses USB descriptors that come straight from the device, before any
of the data has been validated. A malicious or simply broken camera therefore
controls the input to every parser in `src/device.c`, which makes that code
the natural fuzzing target.

`fuzz_descriptor` drives those parsers with a synthetic USB configuration
whose class-specific descriptor bytes come from the fuzzer. It is the same
shape as the reproducer in [libuvc/libuvc#300][300]. `uvc_scan_streaming()`
now rejects the missing interface with `UVC_ERROR_INVALID_DEVICE`.

The entry point is `uvc_scan_control()` — the same function `uvc_open()`
calls once it has a configuration descriptor. It selects the VideoControl
interface, walks its class-specific blocks and dispatches each to the
parsers, so one call covers the whole path in the #300 report and the fuzzer
re-implements none of libuvc's descriptor walking.

It takes a `uvc_device_handle_t` only to look up a device-specific quirk and
tolerates `NULL`, which is what makes it reachable without a USB device.

`uvc_scan_streaming()` is driven separately. `uvc_scan_control()` only
reaches it through a VideoControl header that names a valid interface, so
calling it directly gets there in far fewer mutations.

`fuzz_payload` drives `_uvc_process_payload()` in `src/stream.c`, which reads
the header of every USB payload. After each payload it checks that no published
picture is longer than the camera's limit, and at the end that a compressed
picture that does not fit was not published at all. Every input gets a new stream
handle, so nothing carries over from the one before.

[300]: https://github.com/libuvc/libuvc/issues/300

## What is not fuzzed, and why

The pixel format converters in `src/frame.c` read the same untrusted bytes,
but fuzzing them adds nothing: they are branch-free arithmetic over the
payload, so the pixel values themselves never change the control flow. The
only thing that does is the relationship between the frame's declared
`width`/`height` and how many bytes it actually holds, and `test_frame.cc`
already enumerates that exhaustively across every converter and a range of
geometries. A fuzzer would explore a space the unit tests already cover.

`fuzz_payload` marks its stream as lost from the start, so the library never
reports the loss: that would print lines for input after input. Our suite in
`tests/` covers the report, for example `libuvc.frame.stream_lost`, `live_bulk`
and `live_iso`. It also covers payloads that a failed transfer cut short: this
target only feeds whole ones.

## Building

The fuzzers need clang, and are only useful with sanitizers on:

```sh
cmake -B build-fuzz \
  -DCMAKE_C_COMPILER=clang \
  -DCMAKE_CXX_COMPILER=clang++ \
  -DLIBUVC_BUILD_GTEST=ON \
  -DBUILD_FUZZERS=ON \
  -DLIBUVC_SANITIZE=address,undefined
cmake --build build-fuzz --target fuzz_descriptor fuzz_payload
```

`BUILD_FUZZERS` also builds the library with coverage instrumentation. Without
it libFuzzer cannot tell which inputs reach new code in the parsers.

## Running

```sh
mkdir -p corpus
./build-fuzz/test/fuzz_descriptor -max_total_time=60 corpus
```

libFuzzer generates nothing larger than 4096 bytes unless told to, which is
smaller than some real descriptors: the Logitech HD Pro 920 in `cameras/`
carries ~153 blocks totalling ~3.5 kB, so a longer list of blocks than that
is only reachable with

```sh
./build-fuzz/test/fuzz_descriptor -max_len=16384 -max_total_time=60 corpus
```

To keep fuzzing if a new input causes a crash and collect distinct crashes:

```sh
./build-fuzz/test/fuzz_descriptor -fork=4 -ignore_crashes=1 \
  -max_total_time=300 -artifact_prefix=./crashes/ corpus
```

Replay a single input:

```sh
./build-fuzz/test/fuzz_descriptor crashes/crash-<hash>
```

CI fuzzes each target for five minutes every night, see
`.github/workflows/fuzz.yml`. A run that finds something fails and keeps the
input as an artifact. Inputs that only reach new code are kept in a cache, and
the next night goes on from them. GitHub deletes a cache that nothing has read
for a week.

## Input format

`fuzz_descriptor`:

    byte 0    how many interfaces the configuration declares (1 to 8)
              + 0x40: number them 0, 2, 4, ... instead of 0, 1, 2, ...
              + 0x80: put the streaming descriptors after the endpoint
    byte 1    which interface number to scan (0 to 8)
    byte 2..  the interface's `extra` (class-specific) descriptor block

Keeping the first two out of the descriptor bytes matters for #300: that bug
needs an interface number the configuration does not actually have, so the
fuzzer has to vary the count and the number independently of the block.

Both entry points do their own bounds handling on the block, so the harness
imposes none of its own: whatever `bLength` says is what the library sees.

`fuzz_payload`:

    byte 0    0x01: the camera is an iSight; 0x04: the stream is compressed
    byte 1..  one payload, header included

The payload is fed 18 times, which is enough to exceed the metadata buffer, then
once more with the other frame ID, which starts the next picture. The limit of a
picture is 64 bytes, so a short input can exceed it.

## Regression corpus

`test/corpus/fuzz_descriptor/` and `test/corpus/fuzz_payload/` hold two kinds of
input, replayed as ordinary CTest cases (`fuzz_descriptor_corpus` and
`fuzz_payload_corpus`) with `-runs=0` so they are checked on every test run
without anyone having to fuzz:

- `crash-*` are inputs that crashed once. `crash-scan-streaming-oob` is #300 --
  four bytes, found from an empty corpus.
- `seed-*` give the fuzzer structure to mutate rather than making it rediscover
  the formats byte by byte. For the descriptors: a VC header with and without a
  streaming interface, a VS input header, a camera input terminal, one that is
  cut off after 3 of its 17 bytes, a streaming format cut off after 3 of its 27,
  an encoding unit, interface numbers with gaps and descriptors after the
  endpoint. For the payloads: compressed pictures that
  exceed the limit in one payload, in two, or after filling it exactly, one that
  only a new frame ID ends, one with more metadata than its buffer holds, and a
  raw picture over the limit, which is cut instead of dropped.

Add a new crash by copying the input libFuzzer wrote into that directory, and add
a case to our suite in `tests/` that fails without the fix.

## OSS-Fuzz

The build honours `$LIB_FUZZING_ENGINE` when it is set, and otherwise falls
back to `-fsanitize=fuzzer`, so the same target works under OSS-Fuzz's build
environment without a separate build file.
