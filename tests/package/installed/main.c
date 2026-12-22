#include <libuvc/libuvc.h>

int main(void) {
  uvc_context_t *ctx;
  uvc_error_t result = uvc_init(&ctx, NULL);

  if (result == UVC_SUCCESS)
    uvc_exit(ctx);
  return 0;
}
