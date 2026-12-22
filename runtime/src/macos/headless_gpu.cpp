#include "gcm.h"

// CPU-only host: there are no GPU caches to invalidate on guest unmap.
void rsx_discard(u32, u32) {}

