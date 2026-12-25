// This module is loaded only by the local import worker for an RVZ file.
#include <emscripten.h>

EM_JS(int, read_chunk, (unsigned offset, unsigned char *dst, unsigned length), {
    return Module['readPickedFile'](offset >>> 0, HEAPU8.subarray(dst, dst + length));
});
int read_picked_file(unsigned offset, unsigned char *dst, unsigned length) {
    return read_chunk(offset, dst, length);
}
