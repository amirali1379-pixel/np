/*
 * Shared support for staged, generated network modules.
 *
 * The generated modules are not integrated into the production Relay/NP
 * path. The configuration safety gate keeps them disabled. This header
 * provides their compatibility types and helper declarations; it does not
 * authorize packet interception, rewriting, injection, or a parallel path.
 */

#ifndef NM_COMMON_H
#define NM_COMMON_H

/* ------------------------------------------------------------------ */
/* 0. Platform shim                                                   */
/* ------------------------------------------------------------------ */

#ifdef _WIN32
    #ifndef WIN32_LEAN_AND_MEAN
    #define WIN32_LEAN_AND_MEAN
    #endif
    #include <windows.h>
    #include <winsock2.h>
#else
    #include "nm_compat.h"   /* Linux build shim for tests */
#endif

#include <stdint.h>
#include <stddef.h>
#include <string.h>

#ifdef __cplusplus
extern "C" {
#endif

/* ------------------------------------------------------------------ */
/* 1. Module versioning                                               */
/* ------------------------------------------------------------------ */

#define NM_VERSION_MAJOR    1
#define NM_VERSION_MINOR    0
#define NM_VERSION_PATCH    0
#define NM_VERSION_STRING   "1.0.0"

/* ------------------------------------------------------------------ */
/* 2. Status codes (mirror WQE_STATUS but standalone)                */
/* ------------------------------------------------------------------ */

typedef enum {
    NM_OK              = 0,
    NM_ERR_PARAM       = -1,
    NM_ERR_NOMEM       = -2,
    /* Not applicable / feature disabled */
    NM_ERR_DISABLED    = -3,
    /* Probe in flight, retry later */
    NM_ERR_INFLIGHT    = -4,
    NM_ERR_UNSUPPORTED = -5,
    NM_ERR_TIMEOUT     = -6,
    NM_ERR_NOT_FOUND   = -7,
    NM_ERR_PROTO       = -8,
    NM_ERR_STATE       = -9,
    NM_ERR_TRUNCATED   = -10,
} NM_STATUS;

/* ------------------------------------------------------------------ */
/* 3. Common time helper                                              */
/* ------------------------------------------------------------------ */

/*
 * Returns monotonic milliseconds. On Windows uses QueryPerformanceCounter.
 * On Linux build uses clock_gettime(CLOCK_MONOTONIC) for unit tests.
 */
uint64_t nm_now_ms(void);

/* ------------------------------------------------------------------ */
/* 4. Common atomic-like helpers (lock-free on Windows)               */
/* ------------------------------------------------------------------ */

/* Compare-then-set for 32-bit. Returns previous value. */
uint32_t nm_atomic_cas32(volatile uint32_t *dst, uint32_t expected,
                         uint32_t desired);

/* Atomic increment returning new value. */
uint32_t nm_atomic_inc32(volatile uint32_t *dst);

/* Atomic load. */
uint64_t nm_atomic_load64(volatile uint64_t *src);

/* ------------------------------------------------------------------ */
/* 5. Module lifecycle                                                 */
/* ------------------------------------------------------------------ */

typedef struct NM_CTX NM_CTX;

/*
 * Single global context for the new_modules package. All modules
 * share it; this avoids per-module singletons. The Relay must call
 * nm_init() before any per-packet hook, and nm_shutdown() on RelayStop.
 *
 *   config_path : absolute path to PacketConfig directory (NULL = use
 *                 default "PacketConfig" relative to DLL dir)
 *
 * Returns NM_OK on success.
 */
NM_STATUS nm_init(const char *config_path);
void      nm_shutdown(void);

/* True after nm_init() succeeds. */
int       nm_is_inited(void);

/* ------------------------------------------------------------------ */
/* 6. Stats / diagnostics                                              */
/* ------------------------------------------------------------------ */

typedef struct {
    uint64_t nat_probes_sent;
    uint64_t nat_probes_ok;
    uint64_t nat_types_detected[8];   /* indexed by NM_NAT_TYPE */
    uint64_t dpi_reassembly_hits;
    uint64_t dpi_ja4_computed;
    uint64_t udp_multipath_sends;
    uint64_t mtu_probes_sent;
    uint64_t mtu_probes_acked;
    uint64_t mtu_blackholes_detected;
    uint64_t route_failovers;
    uint64_t anti_censor_splits;
    uint64_t anti_censor_pads;
} NM_STATS;

void nm_get_stats(NM_STATS *out);
void nm_reset_stats(void);

/* Per-module context accessors (return NULL if module not inited).
 * We use opaque struct pointers here — the actual typedefs live in
 * the per-module headers (nm_nat.h, nm_dpi_ext.h, etc.) included
 * below. Callers that need to dereference must include those headers. */

struct NM_NAT;
struct NM_DPI_EXT;
struct NM_UDP_ENGINE;
struct NM_MTU_ACTIVATOR;
struct NM_SCHED_EXT;
struct NM_ROUTE_ENGINE;
struct NM_ANTI_CENSOR;
struct NM_CONFIG;

struct NM_NAT           *nm_ctx_nat(void);
struct NM_DPI_EXT       *nm_ctx_dpi_ext(void);
struct NM_UDP_ENGINE    *nm_ctx_udp_engine(void);
struct NM_MTU_ACTIVATOR *nm_ctx_mtu_activator(void);
struct NM_SCHED_EXT     *nm_ctx_sched_ext(void);
struct NM_ROUTE_ENGINE  *nm_ctx_route_engine(void);
struct NM_ANTI_CENSOR   *nm_ctx_anti_censor(void);
const struct NM_CONFIG  *nm_ctx_config(void);

/* Internal stat counters — called by per-module code. */
void nm_stat_inc_nat_probes_sent(uint64_t n);
void nm_stat_inc_nat_probes_ok(uint64_t n);
void nm_stat_inc_nat_type(int t, uint64_t n);
void nm_stat_inc_dpi_reasm(uint64_t n);
void nm_stat_inc_dpi_ja4(uint64_t n);
void nm_stat_inc_udp_mp(uint64_t n);
void nm_stat_inc_mtu_probe_sent(uint64_t n);
void nm_stat_inc_mtu_probe_acked(uint64_t n);
void nm_stat_inc_mtu_bh(uint64_t n);
void nm_stat_inc_route_failover(uint64_t n);
void nm_stat_inc_anti_censor_split(uint64_t n);
void nm_stat_inc_anti_censor_pad(uint64_t n);

/* ------------------------------------------------------------------ */
/* 7. Module forward declarations (defined in each module header)    */
/* ------------------------------------------------------------------ */

#include "wqe_nat.h"
#include "wqe_dpi_ext.h"
#include "../../np/windivert_np_udp_engine.h"
#include "../../np/windivert_np_mtu_activator.h"
#include "wqe_sched_ext.h"
#include "wqe_route.h"
#include "wqe_anti_censor.h"

#ifdef __cplusplus
}
#endif

#endif /* NM_COMMON_H */
