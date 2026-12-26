#include "windivert_np_gamebubble_trainer_core.h"
#include <stdio.h>
#include <stdlib.h>
#include <time.h>
#include <sys/resource.h>

static int cancel_after_three(void *context)
{
    int *calls = (int *)context;
    return ++(*calls) >= 3;
}

int main(int argc, char **argv)
{
    const char *paths[3];
    wdnp_gbt_config config = {200000u, 5u, 2u, 500u, NULL, NULL};
    wdnp_gbt_database db, cancelled;
    struct rusage usage;
    clock_t started;
    unsigned long long cancel_ms;
    size_t i, histogram_entries = 0;
    int calls = 0;
    if (argc != 4) return 2;
    paths[0] = argv[1]; paths[1] = argv[2]; paths[2] = argv[3];

    config.cancelled = cancel_after_three;
    config.cancel_context = &calls;
    started = clock();
    if (wdnp_gbt_build_database(paths, 3u, &config, &cancelled)) {
        wdnp_gbt_free_database(&cancelled);
        return 3;
    }
    cancel_ms = (unsigned long long)((clock() - started) * 1000 / CLOCKS_PER_SEC);
    if (calls < 3 || cancel_ms >= 1000u) return 4;

    config.cancelled = NULL;
    config.cancel_context = NULL;
    if (!wdnp_gbt_build_database(paths, 3u, &config, &db)) return 5;
    for (i = 1; i < db.node_count; ++i) histogram_entries += db.nodes[i].gap_len;
    if (db.node_count > 8193u || histogram_entries > WDNP_GBT_MAX_HISTOGRAM_ENTRIES)
        return 6;
    if (getrusage(RUSAGE_SELF, &usage) != 0) return 7;
    printf("PASS records=1500000 nodes=%zu histogram_entries=%zu peak_rss_kb=%ld cancel_ms=%llu\\n",
        db.node_count - 1u, histogram_entries, usage.ru_maxrss, cancel_ms);
    if (usage.ru_maxrss >= 256L * 1024L) return 8;
    wdnp_gbt_free_database(&db);
    return 0;
}
