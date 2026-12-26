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
    const char *paths[4096];
    unsigned long long records = 0u;
    wdnp_gbt_config config = {200000u, 5u, 2u, 500u, NULL, NULL};
    wdnp_gbt_database db, cancelled;
    struct rusage usage;
    clock_t started;
    unsigned long long cancel_ms;
    size_t i, histogram_entries = 0;
    int calls = 0;
    if (argc < 2 || argc > 4097) return 2;
    for (i = 1; i < (size_t)argc; ++i) {
        FILE *fp = fopen(argv[i], "rb");
        long bytes;
        if (!fp || fseek(fp, 0, SEEK_END) != 0 ||
            (bytes = ftell(fp)) < 56L) { if (fp) fclose(fp); return 2; }
        fclose(fp);
        if (((unsigned long long)bytes - 56u) % 20u) return 2;
        records += ((unsigned long long)bytes - 56u) / 20u;
        paths[i - 1u] = argv[i];
    }

    config.cancelled = cancel_after_three;
    config.cancel_context = &calls;
    started = clock();
    if (wdnp_gbt_build_database(paths, (size_t)argc - 1u, &config, &cancelled)) {
        wdnp_gbt_free_database(&cancelled);
        return 3;
    }
    cancel_ms = (unsigned long long)((clock() - started) * 1000 / CLOCKS_PER_SEC);
    if (calls < 3 || cancel_ms >= 1000u) return 4;

    config.cancelled = NULL;
    config.cancel_context = NULL;
    if (!wdnp_gbt_build_database(paths, (size_t)argc - 1u, &config, &db)) return 5;
    for (i = 1; i < db.node_count; ++i) histogram_entries += db.nodes[i].gap_len;
    if (db.node_count > 8193u || histogram_entries > WDNP_GBT_MAX_HISTOGRAM_ENTRIES)
        return 6;
    if (getrusage(RUSAGE_SELF, &usage) != 0) return 7;
    printf("PASS records=%llu nodes=%zu histogram_entries=%zu peak_rss_kb=%ld cancel_ms=%llu\n",
        records, db.node_count - 1u, histogram_entries, usage.ru_maxrss, cancel_ms);
    if (usage.ru_maxrss >= 256L * 1024L) return 8;
    wdnp_gbt_free_database(&db);
    return 0;
}
