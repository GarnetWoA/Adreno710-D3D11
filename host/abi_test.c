/* surface.h against the kernel driver's own check (garnet-wddm/display.c). */
#undef NDEBUG
#include <assert.h>
#include <stdio.h>
#include "surface.h"
#include <stdlib.h>
#include "display.h"
#include "mmu.h"
/* display.c links against these; not under test. */
int mmu_fill(uint32_t **p, uint32_t *space, uint64_t va, uint64_t bytes, uint32_t pattern, uint32_t *done) { abort(); }
int mmu_copy(uint32_t **p, uint32_t *space, uint64_t to, uint64_t from, uint64_t bytes, uint32_t *done) { abort(); }
int main(void)
{
   const struct dp_fb screen = {0, 1220, 2712, 4880};
   struct gw_surface s, o;
   /* The miniport includes surface.h itself; on top of it only primaries have a rule of their own. */
   assert(gs_describe(&s, 1220, 2712, 87, 1) && gs_valid(&s, sizeof(s), &o) && dp_primary_ok(&s, &screen));
   assert(gs_describe(&s, 640, 480, 87, 1) && !dp_primary_ok(&s, &screen)); /* why the driver needs the NO_SCANOUT way */
   /* A shared primary as standard_surface() of vidpn.c describes it. */
   s = (struct gw_surface){GW_SURFACE_MAGIC, GW_CACHED | GW_PRIMARY, gs_align(5120ull * 2712, 4096), 1220, 2712, 5120, 88, 0, 0};
   assert(dp_primary_ok(&s, &screen) && gs_valid(&s, sizeof(s), &o));
   puts("abi PASS");
}
