#include "gpu.h"
#include <stddef.h>
#include "gfx.h"

static struct gpu *card;

bool gpu_add(struct gpu *g) {
    struct gpu *none = NULL;
    return __atomic_compare_exchange_n(&card, &none, g, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE);
}

void gpu_lost(struct gpu *g) {
    __atomic_store_n(&g->lost, true, __ATOMIC_RELEASE);
    gfx_card_lost(g);
}

struct gpu *gpu_get(void) {
    struct gpu *g = __atomic_load_n(&card, __ATOMIC_ACQUIRE);
    return g && !__atomic_load_n(&g->lost, __ATOMIC_ACQUIRE) ? g : NULL;
}
