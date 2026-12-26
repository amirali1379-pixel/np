#include "windivert_np_gamebubble_trainer_core.h"
#include <stdio.h>
#include <stdlib.h>
#include <time.h>

static int cancel_after_three(void *context)
{
    int *calls = (int *)context;
    return ++(*calls) >= 3;
}

static void print_db(const wdnp_gbt_database *db)
{
    size_t i, j;
    unsigned eligible = 0;
    unsigned long long samples = 0;
    for (i = 1; i < db->node_count; ++i) {
        if (db->nodes[i].flags & WDNP_GBT_FLAG_ELIGIBLE) ++eligible;
        samples += db->nodes[i].sample_count;
    }
    printf("nodes=%zu eligible=%u samples=%llu blocks=%u\n",
           db->node_count - 1, eligible, samples, db->training_block_count);
    for (i = 1; i < db->node_count; ++i) {
        const wdnp_gbt_node *n = &db->nodes[i];
        int first;
        if (!n->sample_count) continue;
        printf("%u,%u,%u,%llu,%llu,%llu,%llu,%llu,%llu,%llu,%u,%u,%u,",
            n->root_slot,n->depth,n->direction,
            (unsigned long long)n->sample_count,
            (unsigned long long)n->bursts,(unsigned long long)n->sessions,
            (unsigned long long)n->p10,(unsigned long long)n->p50,
            (unsigned long long)n->p90,(unsigned long long)n->mode2_us,
            n->mode2_permille,(unsigned)(n->flags&WDNP_GBT_FLAG_ELIGIBLE),
            n->suffix_link);
        first=1;
        for(j=0;j<n->depth;j++){printf("%s%u",first?"":".",n->edge[j]);first=0;}
        printf(",");
        first=1;
        for(j=0;j<n->gap_len;j++){printf("%s%llu:%llu",first?"":".",
            (unsigned long long)n->gap_values[j],
            (unsigned long long)n->gap_counts[j]);first=0;}
        printf(",");
        first=1;
        for(j=0;j<384;j++){uint32_t child=wdnp_gbt_child_get(n,(uint16_t)j);if(child){printf("%s%zu:%u",first?"":".",j,child);first=0;}}
        putchar('\n');
    }
}
int main(int argc,char **argv)
{
    wdnp_gbt_database old_db,new_db,merged;
    wdnp_gbt_config cfg={200000,5,2,500,NULL,NULL};
    const char *old_paths[1],*new_paths[2];
    if(argc!=4)return 2;
    old_paths[0]=argv[1];new_paths[0]=argv[2];new_paths[1]=argv[3];
    if(!wdnp_gbt_build_database(old_paths,1,&cfg,&old_db))return 3;
    if(!wdnp_gbt_build_database(new_paths,2,&cfg,&new_db)){wdnp_gbt_free_database(&old_db);return 4;}
    if(!wdnp_gbt_merge_databases(&old_db,&new_db,900,&merged)){
        wdnp_gbt_free_database(&old_db);wdnp_gbt_free_database(&new_db);return 5;
    }
    print_db(&merged);
    {
        wdnp_gbt_database cancelled_db;
        int calls = 0;
        clock_t start = clock();
        if (wdnp_gbt_merge_databases_ex(&old_db, &new_db, 900,
                cancel_after_three, &calls, &cancelled_db)) {
            wdnp_gbt_free_database(&cancelled_db);
            return 6;
        }
        if (calls < 3 || (clock() - start) >= CLOCKS_PER_SEC) return 7;
        fprintf(stderr,"PASS merge cancellation polls=%d elapsed_ms=%llu\n", calls,
            (unsigned long long)((clock() - start) * 1000 / CLOCKS_PER_SEC));
    }
    wdnp_gbt_free_database(&old_db);wdnp_gbt_free_database(&new_db);
    wdnp_gbt_free_database(&merged);
    return 0;
}
