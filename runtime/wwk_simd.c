/* All SIMD helpers are static inline in wwk_simd.h (with ARM64 NEON fast paths).
 * Keep a non-empty translation unit so CMake/ar archives stay clean across toolchains.
 */
#include "wwk_simd.h"

int wwk_simd_neon_enabled(void) {
    return WWK_HAVE_NEON;
}
