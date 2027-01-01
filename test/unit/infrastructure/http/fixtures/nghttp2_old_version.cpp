#include <nghttp2/nghttp2.h>

extern "C" nghttp2_info* nghttp2_version(int) {
    static nghttp2_info info = {1, 0x012000, "1.32.0", "h2"};
    return &info;
}
