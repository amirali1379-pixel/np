#ifndef WDNP_GAMEBUBBLE_TRAINER_CORE_H
#define WDNP_GAMEBUBBLE_TRAINER_CORE_H
#include <stddef.h>
#include <stdint.h>
#define WDNP_GBT_GAP_BUCKETS 24u
#define WDNP_GBT_SIZE_BUCKETS 16u
#define WDNP_GBT_MAX_DEPTH 8u
#define WDNP_GBT_ROOT_COUNT (2u*256u*16u)
#define WDNP_GBT_MAX_NODES_PER_DIRECTION 4096u
#define WDNP_GBT_BUILD_CANDIDATES_PER_DIRECTION 16384u
#define WDNP_GBT_MAX_TOTAL_RECORDS 1500000u
#define WDNP_GBT_MAX_HISTOGRAM_ENTRIES 2000000u
#define WDNP_GBT_FLAG_ELIGIBLE 1u
#define WDNP_GBT_FLAG_DIRECTION_IN (1u<<16)
typedef struct { uint64_t timestamp_us; uint32_t flow_id, packet_size, session_index; uint8_t direction, protocol; } wdnp_gbt_record;
typedef struct { uint16_t edge; uint16_t reserved; uint32_t node_index; } wdnp_gbt_child;
typedef struct { uint16_t edge[WDNP_GBT_MAX_DEPTH]; uint8_t depth, direction; uint16_t root_slot; uint64_t sample_count, bursts, sessions; uint64_t p10,p50,p90,mode2_us; uint32_t mode2_permille; uint32_t suffix_link; wdnp_gbt_child *children; uint16_t child_count,child_capacity; uint64_t last_burst_id,last_block_index; uint32_t last_session; uint32_t flags; uint64_t *gap_values; uint64_t *gap_counts; size_t gap_len,gap_cap; } wdnp_gbt_node;
typedef struct { uint32_t gap_split_us,min_bursts,min_sessions,max_cv_permille; uint32_t training_block_count; uint32_t training_session_count; uint8_t *raw_records; size_t raw_record_count; uint8_t *processed_trace_hashes; size_t processed_trace_hash_count; uint32_t *roots; wdnp_gbt_node *nodes; size_t node_count,node_capacity; size_t *index_slots,index_capacity,index_tombstone_count; } wdnp_gbt_database;
typedef int (*wdnp_gbt_cancel_fn)(void *context);
typedef struct { uint32_t gap_split_us,min_bursts,min_sessions,max_cv_permille; wdnp_gbt_cancel_fn cancelled; void *cancel_context; } wdnp_gbt_config;
int wdnp_gbt_iter_trace(const char *path, wdnp_gbt_record **records, size_t *count, int *recovered);
int wdnp_gbt_trace_drop_stats(const char *path, uint64_t *complete_records, uint64_t *dropped_records);
int wdnp_gbt_build_database(const char *const *paths,size_t path_count,const wdnp_gbt_config *config,wdnp_gbt_database *out);
int wdnp_gbt_merge_databases(const wdnp_gbt_database *previous, const wdnp_gbt_database *incoming, uint32_t decay_permille, wdnp_gbt_database *out);
int wdnp_gbt_merge_databases_ex(const wdnp_gbt_database *previous, const wdnp_gbt_database *incoming, uint32_t decay_permille, wdnp_gbt_cancel_fn cancelled, void *cancel_context, wdnp_gbt_database *out);
int wdnp_gbt_save_database(const wdnp_gbt_database *db, const char *path);
int wdnp_gbt_load_database(const char *path, wdnp_gbt_database *out);
void wdnp_gbt_free_database(wdnp_gbt_database *db);
uint32_t wdnp_gbt_child_get(const wdnp_gbt_node *node, uint16_t edge);
int wdnp_gbt_child_set(wdnp_gbt_node *node, uint16_t edge, uint32_t child_index);
uint32_t wdnp_gbt_size_bucket(uint32_t size);
uint32_t wdnp_gbt_gap_bucket(uint64_t gap);
#endif
