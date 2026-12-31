#include <assert.h>
#include <stdio.h>
#include "surface.h"
int main(void)
{
   struct gw_surface s, o;
   _Static_assert(sizeof(s) == 40, "ABI");
   assert(gs_describe(&s, 2712, 1220, 87, 1) && s.pitch == 11008 && s.bytes == 13434880 && !(s.bytes % GS_BYTES_ALIGN) && s.flags == (GW_PRIMARY | GW_CACHED));
   assert(gs_valid(&s, sizeof(s), &o) && !memcmp(&s, &o, sizeof(s)));
   assert(gs_describe(&s, 1, 1, 65, 0) && s.pitch == 256 && s.bytes == GS_BYTES_ALIGN);
   assert(!gs_describe(&s, 0, 4, 87, 0) && !gs_describe(&s, 4, 16385, 87, 0) && !gs_describe(&s, 4, 4, 40, 0) && !gs_describe(&s, 4, 4, 103, 0));
   /* Everything we create must open, for every format and awkward size. */
   for (uint32_t f = 0; f < 200; f++)
      for (uint32_t w = 1; w <= 16384; w = w * 3 + 1)
         for (uint32_t h = 1; h <= 16384; h = h * 2 + 1)
            if (gs_describe(&s, w, h, f, 0))
               assert(gs_valid(&s, sizeof(s), &o) == (s.bytes <= GW_VA_END / 2));
   assert(gs_describe(&s, 64, 64, 28, 0));
#define BAD(field, value) do { o = s; o.field = (value); struct gw_surface t; assert(!gs_valid(&o, sizeof(o), &t)); } while (0)
   BAD(magic, GW_MAGIC); BAD(flags, 4); BAD(modifier, 1); BAD(reserved, 1); BAD(width, 0); BAD(width, 65); BAD(height, 257); /* 64 to 256 rows fit in the 64 KiB */ BAD(height, 0xffffffff);
   BAD(pitch, 252); BAD(pitch, 260); BAD(pitch, 0); BAD(pitch, 0xffffffc0); BAD(bytes, 0); BAD(bytes, 64 * 256 - 4096);
   BAD(bytes, s.bytes + 1); BAD(bytes, ~0ull << 12); BAD(format, 40); BAD(format, 0);
   assert(!gs_valid(&s, sizeof(s) - 1, &o) && !gs_valid(&s, sizeof(struct gw_alloc), &o) && !gs_valid(NULL, sizeof(s), &o));
   puts("surface PASS");
}
