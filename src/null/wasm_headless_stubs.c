/* Headless WebAssembly must resolve this unused GX entry at link time. */
#include <dolphin.h>

void GXSetLineWidth(u8 width, GXTexOffset texOffsets)
{
    (void)width;
    (void)texOffsets;
}
