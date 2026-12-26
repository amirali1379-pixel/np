#include "windivert_np_gamebubble_trainer_core.h"
#include <stdio.h>
#include <stdlib.h>
#include <string.h>

static int make_full_database(wdnp_gbt_database *db, unsigned first_slot,
                              unsigned hash_seed)
{
    unsigned direction, offset;
    size_t index = 1;
    memset(db, 0, sizeof(*db));
    db->gap_split_us = 200000;
    db->min_bursts = 5;
    db->min_sessions = 2;
    db->max_cv_permille = 500;
    db->training_session_count = 1;
    db->roots = (uint32_t *)calloc(WDNP_GBT_ROOT_COUNT, sizeof(uint32_t));
    db->nodes = (wdnp_gbt_node *)calloc(8193u, sizeof(wdnp_gbt_node));
    db->processed_trace_hashes = (uint8_t *)malloc(32u);
    if (!db->roots || !db->nodes || !db->processed_trace_hashes) return 0;
    db->node_capacity = 8193u;
    db->node_count = 8193u;
    for (offset = 0; offset < 32u; ++offset)
        db->processed_trace_hashes[offset] = (uint8_t)(hash_seed + offset * 17u);
    db->processed_trace_hash_count = 1u;

    for (direction = 0; direction < 2u; ++direction) {
        unsigned slot;
        for (slot = direction * 4096u + first_slot;
             slot < direction * 4096u + first_slot + 2048u; ++slot) {
            wdnp_gbt_node *root = &db->nodes[index];
            wdnp_gbt_node *child;
            uint16_t edge = (uint16_t)(slot % WDNP_GBT_SIZE_BUCKETS);
            size_t root_index = index++;
            size_t child_index = index++;
            root->root_slot = (uint16_t)slot;
            root->direction = (uint8_t)direction;
            root->flags = WDNP_GBT_FLAG_ELIGIBLE |
                (direction ? WDNP_GBT_FLAG_DIRECTION_IN : 0u);
            root->sample_count = 100u;
            root->bursts = 10u;
            root->sessions = 10u;
            root->p10 = root->p50 = root->p90 = 1000u;
            root->gap_values = (uint64_t *)malloc(sizeof(uint64_t));
            root->gap_counts = (uint64_t *)malloc(sizeof(uint64_t));
            if (!root->gap_values || !root->gap_counts) return 0;
            root->gap_values[0] = 1000u;
            root->gap_counts[0] = 100u;
            root->gap_len = root->gap_cap = 1u;
            db->roots[slot] = (uint32_t)root_index;

            child = &db->nodes[child_index];
            child->root_slot = (uint16_t)slot;
            child->direction = (uint8_t)direction;
            child->depth = 1u;
            child->edge[0] = edge;
            child->flags = root->flags;
            child->sample_count = 100u;
            child->bursts = 10u;
            child->sessions = 10u;
            child->p10 = child->p50 = child->p90 = 1000u;
            child->suffix_link = (uint32_t)root_index;
            child->gap_values = (uint64_t *)malloc(sizeof(uint64_t));
            child->gap_counts = (uint64_t *)malloc(sizeof(uint64_t));
            if (!child->gap_values || !child->gap_counts) return 0;
            child->gap_values[0] = 1000u;
            child->gap_counts[0] = 100u;
            child->gap_len = child->gap_cap = 1u;
            if (!wdnp_gbt_child_set(root, edge, (uint32_t)child_index))
                return 0;
        }
    }
    return index == db->node_count;
}

static unsigned eligible_nodes(const wdnp_gbt_database *db)
{
    size_t i;
    unsigned count = 0;
    for (i = 1; i < db->node_count; ++i)
        if (db->nodes[i].flags & WDNP_GBT_FLAG_ELIGIBLE) ++count;
    return count;
}

int main(int argc, char **argv)
{
    wdnp_gbt_database previous, incoming, merged, reloaded;
    unsigned round;
    if (argc != 2) return 2;
    if (!make_full_database(&previous, 0u, 1u)) return 3;

    for (round = 0; round < 3u; ++round) {
        char message[128];
        if (!make_full_database(&incoming, 2048u, 40u + round * 37u)) return 4;
        if (previous.node_count - 1u != 8192u ||
            incoming.node_count - 1u != 8192u) return 5;
        if (!wdnp_gbt_merge_databases(&previous, &incoming, 900u, &merged)) {
            fprintf(stderr, "full merge failed at round %u\n", round + 1u);
            return 6;
        }
        if (eligible_nodes(&merged) == 0u) return 7;
        if (!wdnp_gbt_save_database(&merged, argv[1])) return 8;
        wdnp_gbt_free_database(&previous);
        wdnp_gbt_free_database(&incoming);
        wdnp_gbt_free_database(&merged);
        if (!wdnp_gbt_load_database(argv[1], &reloaded)) return 9;
        if (reloaded.node_count - 1u != 8192u ||
            eligible_nodes(&reloaded) == 0u) return 10;
        previous = reloaded;
        snprintf(message, sizeof(message),
                 "FULL_MERGE_PASS round=%u nodes=%zu eligible=%u",
                 round + 1u, previous.node_count - 1u,
                 eligible_nodes(&previous));
        puts(message);
    }
    wdnp_gbt_free_database(&previous);
    return 0;
}
