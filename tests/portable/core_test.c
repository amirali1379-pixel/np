#include "windivert_np_gamebubble_trainer_core.h"
#include <stdio.h>
#include <stdlib.h>

int main(int argc, char **argv)
{
    if (sizeof(wdnp_gbt_node) > 256u) { fprintf(stderr, "node size too large: %zu\\n", sizeof(wdnp_gbt_node)); return 14; }
    wdnp_gbt_database db;
    wdnp_gbt_config config = {200000, 5, 2, 500, NULL, NULL};
    const char *paths[3];
    size_t i, j;
    unsigned eligible = 0;
    unsigned long long samples = 0;

    if (argc != 4)
        return 2;

    paths[0] = argv[1];
    paths[1] = argv[2];
    paths[2] = argv[3];

    if (!wdnp_gbt_build_database(paths, 3, &config, &db)) {
        fprintf(stderr, "build failed\n");
        return 3;
    }

    for (i = 1; i < db.node_count; ++i) {
        if (db.nodes[i].flags & WDNP_GBT_FLAG_ELIGIBLE)
            ++eligible;
        samples += db.nodes[i].sample_count;
    }

    printf("nodes=%zu eligible=%u samples=%llu blocks=%u\n",
           db.node_count - 1, eligible, samples, db.training_block_count);

    for (i = 1; i < db.node_count; ++i) {
        wdnp_gbt_node *node = &db.nodes[i];
        int first;

        if (!node->sample_count)
            continue;

        printf("%u,%u,%u,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%u,%u,",
               node->root_slot, node->depth, node->direction,
               (unsigned long long)node->sample_count,
               (unsigned long long)node->bursts,
               (unsigned long long)node->sessions,
               (unsigned long long)node->p10,
               (unsigned long long)node->p50,
               (unsigned long long)node->p90,
               (unsigned long long)node->mode2_us,
               node->mode2_permille,
               (unsigned)(node->flags & WDNP_GBT_FLAG_ELIGIBLE));

        printf("%u,", node->suffix_link);

        first = 1;
        for (j = 0; j < node->depth; ++j) {
            printf("%s%u", first ? "" : ".", node->edge[j]);
            first = 0;
        }
        printf(",");

        first = 1;
        for (j = 0; j < node->gap_len; ++j) {
            printf("%s%llu:%llu", first ? "" : ".",
                   (unsigned long long)node->gap_values[j],
                   (unsigned long long)node->gap_counts[j]);
            first = 0;
        }
        printf(",");

        first = 1;
        for (j = 0; j < 384; ++j) {
            if (wdnp_gbt_child_get(node, (uint16_t)j)) {
                printf("%s%u:%u", first ? "" : ".",
                       (unsigned)j, wdnp_gbt_child_get(node, (uint16_t)j));
                first = 0;
            }
        }
        putchar('\n');
    }

    wdnp_gbt_free_database(&db);
    return 0;
}
