/** @file fuzz_payload.c
 * @brief Fuzz the isochronous/bulk payload header parser in src/stream.c.
 *
 * _uvc_process_payload() runs on every USB packet of every frame, so unlike
 * the descriptor parsers it is on the hot path rather than the setup path.
 * The payload header is device-supplied: a length byte, a flags byte, and
 * then optional PTS and SCR fields whose presence the flags announce.
 *
 * Nothing here needs USB. The function reads a handful of fields from the
 * stream handle -- the frame size it negotiated, the two output buffers and
 * the metadata buffer -- and calls _uvc_swap_buffers() on end-of-frame, which
 * only swaps pointers under a mutex. So a hand-built uvc_stream_handle_t is
 * enough, and the fuzzer drives the real function.
 *
 * Build: see test/fuzz/README.md.
 */
#include <stdint.h>
#include <stddef.h>
#include <stdio.h>
#include <stdlib.h>
#include <string.h>
#include <pthread.h>

#include "libuvc/libuvc.h"
#include "libuvc/libuvc_internal.h"

void _uvc_process_payload(uvc_stream_handle_t *strmh, uint8_t *payload,
                          size_t payload_len);

/* CeraLive: 64 instead of upstream's 4096, so that an input of a few dozen
   bytes fills a picture or overruns it. Most mutations of a 4 kB input only
   change image bytes, which nothing looks at. */
#define FUZZ_FRAME_BYTES 64
#define FUZZ_MAX_PAYLOAD 8192

/* CeraLive: enough payloads of one picture to fill the metadata buffer, exceed
   it, and then find it full. A header holds at most 253 bytes of metadata. */
#define FUZZ_REPEATS (LIBUVC_XFER_META_BUF_SIZE / 253 + 2)

/* CeraLive: feed one payload, then check that the picture on offer to the
   application respects the camera's limit. abort() rather than assert(), so
   that a Release build checks it too. */
static void process(uvc_stream_handle_t *strmh, uint8_t *payload, size_t size) {
  _uvc_process_payload(strmh, payload, size);
  if (strmh->hold_bytes > strmh->cur_ctrl.dwMaxVideoFrameSize) {
    fprintf(stderr, "published a picture of %zu bytes, the limit is %u\n",
            strmh->hold_bytes, strmh->cur_ctrl.dwMaxVideoFrameSize);
    abort();
  }
}

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  uvc_stream_handle_t strmh;
  uvc_device_handle_t devh;
  uint8_t *payload;
  int is_isight, is_compressed, i;

  if (size < 2 || size > FUZZ_MAX_PAYLOAD)
    return 0;

  /* Byte 0 selects the iSight quirk, which takes a different path through
     the header logic and is otherwise hard to reach. CeraLive: 0x04 makes the
     stream a compressed one. */
  is_isight = data[0] & 1;
  is_compressed = data[0] & 4;
  ++data;
  --size;

  memset(&devh, 0, sizeof(devh));
  devh.is_isight = is_isight;

  /* A new handle for every input: no frame ID, damage or loss count carries
     over, so a saved input always replays the same way. */
  memset(&strmh, 0, sizeof(strmh));
  strmh.devh = &devh;
  strmh.frame_format =
      is_compressed ? UVC_FRAME_FORMAT_H264 : UVC_FRAME_FORMAT_YUYV;
  strmh.cur_ctrl.dwMaxVideoFrameSize = FUZZ_FRAME_BYTES;
  strmh.cur_ctrl.dwMaxPayloadTransferSize = FUZZ_MAX_PAYLOAD;
  /* CeraLive: three warnings that a fuzzing run would print for input after
     input count as printed. A lost stream is not reported again until a picture
     is published, and an input that drops payloads publishes none. */
  strmh.short_header_logged = 1;
  strmh.oversize_logged = 1;
  strmh.lost = 1;
  strmh.outbuf = malloc(FUZZ_FRAME_BYTES);
  strmh.holdbuf = malloc(FUZZ_FRAME_BYTES);
  strmh.meta_outbuf = malloc(LIBUVC_XFER_META_BUF_SIZE);
  strmh.meta_holdbuf = malloc(LIBUVC_XFER_META_BUF_SIZE);

  if (!strmh.outbuf || !strmh.holdbuf ||
      !strmh.meta_outbuf || !strmh.meta_holdbuf)
    goto out;

  pthread_mutex_init(&strmh.cb_mutex, NULL);
  pthread_cond_init(&strmh.cb_cond, NULL);

  /* Copy the payload to its own exact-sized allocation, so a read past the
     end lands in a redzone rather than in the rest of the fuzzer's input. */
  payload = malloc(size);
  if (!payload) {
    pthread_cond_destroy(&strmh.cb_cond);
    pthread_mutex_destroy(&strmh.cb_mutex);
    goto out;
  }
  memcpy(payload, data, size);

  /* Repeatedly: the parser carries state between packets -- got_bytes, the
     frame ID used to detect a missing end-of-frame, the metadata offset -- and
     a single call would never exercise it. */
  for (i = 0; i < FUZZ_REPEATS; ++i)
    process(&strmh, payload, size);

  /* CeraLive: and once as the start of the next picture. The frame ID never
     changes above, so nothing yet closed a picture that has no end-of-frame. */
  if (size > 1) {
    payload[1] ^= UVC_STREAM_FID;
    process(&strmh, payload, size);
  }

  /* CeraLive: a compressed picture that does not fit has to be dropped, not cut.
     Without an end-of-frame, all repeats belong to one picture. */
  if (is_compressed && !is_isight && payload[0] >= 2 && size > payload[0]) {
    size_t picture = size - payload[0];

    if (!(payload[1] & UVC_STREAM_EOF))
      picture *= FUZZ_REPEATS;
    if (picture > FUZZ_FRAME_BYTES && strmh.hold_bytes != 0) {
      fprintf(stderr, "published %zu bytes of a compressed picture of %zu\n",
              strmh.hold_bytes, picture);
      abort();
    }
  }

  free(payload);
  pthread_cond_destroy(&strmh.cb_cond);
  pthread_mutex_destroy(&strmh.cb_mutex);

out:
  free(strmh.outbuf);
  free(strmh.holdbuf);
  free(strmh.meta_outbuf);
  free(strmh.meta_holdbuf);
  return 0;
}
