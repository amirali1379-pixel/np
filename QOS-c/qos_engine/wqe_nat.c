/*
 * Generated NAT behavior analyzer — out-of-band STUN diagnostics.
 *
 * This module does not repair CGNAT, bypass ISP filtering, or prove that NAT
 * causes game rubberbanding. It can observe a UDP mapped endpoint using STUN.
 * Mapping classification is conservative and filtering remains UNKNOWN.
 * Active probes use one socket on the OS default route and are disabled by
 * the config safety gate; there is no game-idle gate or per-interface bind.
 */

#include "wqe_nm_common.h"
#include "wqe_nat.h"
#include "wqe_nm_config.h"
#include <stdlib.h>
#include <string.h>
#include <stdio.h>

/* STUN message types */
#define STUN_BINDING_REQUEST     0x0001
#define STUN_BINDING_RESPONSE    0x0101
#define STUN_BINDING_ERROR       0x0111
#define STUN_MAGIC_COOKIE        0x2112A442u

/* STUN attributes */
#define STUN_ATTR_MAPPED_ADDRESS      0x0001
#define STUN_ATTR_XOR_MAPPED_ADDRESS  0x0020
#define STUN_ATTR_CHANGE_REQUEST      0x0003
#define STUN_ATTR_RESPONSE_ADDRESS    0x000F
#define STUN_ATTR_OTHER_ADDRESS       0x802C

#define STUN_HEADER_LEN   20
#define STUN_TXN_ID_LEN   12

/* ------------------------------------------------------------------ */
/* Module state                                                       */
/* ------------------------------------------------------------------ */

struct NM_NAT {
    NM_NAT_CONFIG    cfg;
    CRITICAL_SECTION lock;
    NM_NAT_RESULT    results[NM_NAT_MAX_LINES];

    /* Probe in-flight tracking */
    volatile LONG    probe_inflight[NM_NAT_MAX_LINES];
    uint64_t         last_probe_started_ms[NM_NAT_MAX_LINES];

    /* Worker thread (Windows) or pthread (Linux) */
#ifdef _WIN32
    HANDLE           worker_thread;
    HANDLE           wake_event;
    volatile LONG    stopping;
#else
    pthread_t        worker_thread;
    int              worker_started;
    volatile int     stopping;
    pthread_cond_t   wake_cond;
    pthread_mutex_t  wake_mutex;
#endif

    /* Pending probe requests (line_id, deadline_ms) */
    volatile LONG    probe_request[NM_NAT_MAX_LINES];
#ifdef _WIN32
    /* One socket per probe worker: keeps the same local UDP mapping while
     * comparing multiple STUN destinations in a single probe batch. */
    SOCKET           probe_socket;
#endif
    uint64_t         probe_deadline[NM_NAT_MAX_LINES];
};

/* ------------------------------------------------------------------ */
/* STUN message construction (RFC 5389)                               */
/* ------------------------------------------------------------------ */

static void stun_build_binding_request(uint8_t *out, uint32_t out_cap,
                                        uint8_t txn_id[STUN_TXN_ID_LEN],
                                        uint32_t change_flags) {
    /* Header */
    out[0] = (STUN_BINDING_REQUEST >> 8) & 0xFF;
    out[1] = STUN_BINDING_REQUEST & 0xFF;
    /* Length: 0 attributes initially = 0; we add a CHANGE-REQUEST (8 bytes) */
    uint16_t attr_len = 0;
    if (change_flags) attr_len = 4 + 8;  /* TLV header + 4-byte value */
    out[2] = (attr_len >> 8) & 0xFF;
    out[3] = attr_len & 0xFF;
    /* Magic cookie */
    out[4] = (STUN_MAGIC_COOKIE >> 24) & 0xFF;
    out[5] = (STUN_MAGIC_COOKIE >> 16) & 0xFF;
    out[6] = (STUN_MAGIC_COOKIE >> 8)  & 0xFF;
    out[7] = (STUN_MAGIC_COOKIE)       & 0xFF;
    /* Transaction ID (random) */
    memcpy(out + 8, txn_id, STUN_TXN_ID_LEN);
    (void)out_cap;  /* caller ensures >= STUN_HEADER_LEN + 12 */

    if (change_flags) {
        uint8_t *attr = out + STUN_HEADER_LEN;
        attr[0] = (STUN_ATTR_CHANGE_REQUEST >> 8) & 0xFF;
        attr[1] = STUN_ATTR_CHANGE_REQUEST & 0xFF;
        attr[2] = 0; attr[3] = 4;  /* length */
        attr[4] = 0; attr[5] = 0; attr[6] = 0;
        attr[7] = (uint8_t)(change_flags & 0xFF);
    }
}

/* ------------------------------------------------------------------ */
/* STUN response parsing                                              */
/* ------------------------------------------------------------------ */

static int stun_parse_xor_mapped_address(const uint8_t *msg, uint32_t msg_len,
                                          uint32_t *out_ip, uint16_t *out_port) {
    if (msg_len < STUN_HEADER_LEN) return 0;
    uint32_t cookie = ((uint32_t)msg[4] << 24) | ((uint32_t)msg[5] << 16) |
                      ((uint32_t)msg[6] << 8) | (uint32_t)msg[7];
    if (cookie != STUN_MAGIC_COOKIE) return 0;

    uint16_t declared_len = ((uint16_t)msg[2] << 8) | msg[3];
    if ((declared_len & 3u) != 0 ||
        (uint32_t)declared_len > msg_len - STUN_HEADER_LEN)
        return 0;

    uint32_t end = STUN_HEADER_LEN + (uint32_t)declared_len;
    uint32_t off = STUN_HEADER_LEN;
    while (off + 4 <= end) {
        uint16_t attr_type = ((uint16_t)msg[off] << 8) | msg[off + 1];
        uint16_t attr_len  = ((uint16_t)msg[off + 2] << 8) | msg[off + 3];
        uint32_t padded_len = ((uint32_t)attr_len + 3u) & ~3u;
        if (off + 4u + padded_len > end) return 0;

        if (attr_type == STUN_ATTR_XOR_MAPPED_ADDRESS && attr_len >= 8) {
            const uint8_t *v = msg + off + 4;
            /* v[0] = reserved, v[1] = family (0x01 = IPv4) */
            if (v[1] != 0x01) { off += 4u + padded_len; continue; }
            uint16_t xport = ((uint16_t)v[2] << 8) | v[3];
            uint32_t xip = ((uint32_t)v[4] << 24) | ((uint32_t)v[5] << 16) |
                           ((uint32_t)v[6] << 8) | v[7];
            *out_port = xport ^ (uint16_t)(STUN_MAGIC_COOKIE >> 16);
            *out_ip   = xip   ^ STUN_MAGIC_COOKIE;
            return 1;
        }
        if (attr_type == STUN_ATTR_MAPPED_ADDRESS && attr_len >= 8) {
            const uint8_t *v = msg + off + 4;
            if (v[1] != 0x01) { off += 4u + padded_len; continue; }
            *out_port = ((uint16_t)v[2] << 8) | v[3];
            *out_ip   = ((uint32_t)v[4] << 24) | ((uint32_t)v[5] << 16) |
                        ((uint32_t)v[6] << 8) | v[7];
            return 1;
        }
        off += 4 + ((attr_len + 3) & ~3u);
    }
    return 0;
}

/* ------------------------------------------------------------------ */
/* Worker thread                                                      */
/* ------------------------------------------------------------------ */

#ifdef _WIN32
static DWORD WINAPI nat_worker(LPVOID arg);
#else
static void *nat_worker(void *arg);
#endif

/* ------------------------------------------------------------------ */
/* Public API                                                         */
/* ------------------------------------------------------------------ */

NM_STATUS nm_nat_init(NM_NAT **out, const char *config_path) {
    if (!out) return NM_ERR_PARAM;
    NM_NAT *nat = (NM_NAT *)calloc(1, sizeof(*nat));
    if (!nat) return NM_ERR_NOMEM;
    InitializeCriticalSection(&nat->lock);

    /* Load config */
    NM_CONFIG full;
    if (nm_config_load(config_path, &full) == NM_OK) {
        nat->cfg = full.nat;
    }
    if (!nat->cfg.enabled) {
        *out = nat;
        return NM_OK;
    }

    nat->stopping = 0;
#ifdef _WIN32
    nat->wake_event = CreateEvent(NULL, FALSE, FALSE, NULL);
    if (!nat->wake_event) {
        DeleteCriticalSection(&nat->lock);
        free(nat);
        return NM_ERR_STATE;
    }
    nat->worker_thread = CreateThread(NULL, 0, nat_worker, nat, 0, NULL);
    if (!nat->worker_thread) {
        CloseHandle(nat->wake_event);
        DeleteCriticalSection(&nat->lock);
        free(nat);
        return NM_ERR_STATE;
    }
#else
    if (pthread_mutex_init(&nat->wake_mutex, NULL) != 0) {
        DeleteCriticalSection(&nat->lock);
        free(nat);
        return NM_ERR_STATE;
    }
    if (pthread_cond_init(&nat->wake_cond, NULL) != 0) {
        pthread_mutex_destroy(&nat->wake_mutex);
        DeleteCriticalSection(&nat->lock);
        free(nat);
        return NM_ERR_STATE;
    }
    if (pthread_create(&nat->worker_thread, NULL, nat_worker, nat) != 0) {
        pthread_cond_destroy(&nat->wake_cond);
        pthread_mutex_destroy(&nat->wake_mutex);
        DeleteCriticalSection(&nat->lock);
        free(nat);
        return NM_ERR_STATE;
    }
    nat->worker_started = 1;
#endif

    *out = nat;
    return NM_OK;
}

void nm_nat_shutdown(NM_NAT *nat) {
    if (!nat) return;
    if (nat->cfg.enabled) {
        nat->stopping = 1;
#ifdef _WIN32
        if (nat->wake_event) SetEvent(nat->wake_event);
        if (nat->worker_thread) {
            /* Never free the context while the worker can still use it. */
            WaitForSingleObject(nat->worker_thread, INFINITE);
            CloseHandle(nat->worker_thread);
        }
        if (nat->wake_event) CloseHandle(nat->wake_event);
#else
        if (nat->worker_started) {
            pthread_mutex_lock(&nat->wake_mutex);
            pthread_cond_signal(&nat->wake_cond);
            pthread_mutex_unlock(&nat->wake_mutex);
            pthread_join(nat->worker_thread, NULL);
            nat->worker_started = 0;
        }
        pthread_cond_destroy(&nat->wake_cond);
        pthread_mutex_destroy(&nat->wake_mutex);
#endif
    }
    DeleteCriticalSection(&nat->lock);
    free(nat);
}

NM_STATUS nm_nat_probe_now(NM_NAT *nat, uint32_t line_id) {
    if (!nat || line_id >= NM_NAT_MAX_LINES) return NM_ERR_PARAM;
    if (!nat->cfg.enabled || nat->cfg.use_passive_only) return NM_ERR_DISABLED;
    /* Active probing currently uses the OS default route. Do not pretend
     * that line IDs 1..N are separately bound to different WAN interfaces. */
    if (line_id != 0) return NM_ERR_UNSUPPORTED;

    if (InterlockedCompareExchange(&nat->probe_inflight[line_id], 1, 0) != 0) {
        return NM_ERR_INFLIGHT;
    }
    EnterCriticalSection(&nat->lock);
    nat->probe_request[line_id] = 1;
    nat->probe_deadline[line_id] = nm_now_ms() + nat->cfg.probe_timeout_ms;
    LeaveCriticalSection(&nat->lock);

#ifdef _WIN32
    if (!nat->wake_event || !SetEvent(nat->wake_event)) {
        EnterCriticalSection(&nat->lock);
        nat->probe_request[line_id] = 0;
        LeaveCriticalSection(&nat->lock);
        InterlockedExchange(&nat->probe_inflight[line_id], 0);
        return NM_ERR_STATE;
    }
#else
    pthread_mutex_lock(&nat->wake_mutex);
    int signal_rc = pthread_cond_signal(&nat->wake_cond);
    pthread_mutex_unlock(&nat->wake_mutex);
    if (signal_rc != 0) {
        EnterCriticalSection(&nat->lock);
        nat->probe_request[line_id] = 0;
        LeaveCriticalSection(&nat->lock);
        InterlockedExchange(&nat->probe_inflight[line_id], 0);
        return NM_ERR_STATE;
    }
#endif
    return NM_OK;
}

NM_STATUS nm_nat_get(const NM_NAT *nat, uint32_t line_id, NM_NAT_RESULT *out) {
    if (!nat || !out || line_id >= NM_NAT_MAX_LINES) return NM_ERR_PARAM;
    EnterCriticalSection((CRITICAL_SECTION *)&nat->lock);
    *out = nat->results[line_id];
    LeaveCriticalSection((CRITICAL_SECTION *)&nat->lock);
    return out->valid ? NM_OK : NM_ERR_NOT_FOUND;
}

NM_STATUS nm_nat_observe_stun(NM_NAT *nat, uint16_t stun_method,
                                const uint8_t *stun_payload, uint32_t payload_len,
                                uint32_t line_id) {
    if (!nat || !stun_payload || line_id >= NM_NAT_MAX_LINES) return NM_ERR_PARAM;
    if (stun_method != STUN_BINDING_RESPONSE) return NM_OK;
    if (payload_len < STUN_HEADER_LEN) return NM_OK;

    uint32_t reflexive_ip = 0;
    uint16_t reflexive_port = 0;
    if (!stun_parse_xor_mapped_address(stun_payload, payload_len,
                                        &reflexive_ip, &reflexive_port)) {
        return NM_OK;
    }

    EnterCriticalSection(&nat->lock);
    NM_NAT_RESULT *r = &nat->results[line_id];
    /* Passive observation: we know the reflexive endpoint, but we
     * can't determine mapping/filtering behavior from a single
     * response. We mark the result as valid with NAT type UNKNOWN
     * (or NO_NAT if reflexive == local — but we don't know local
     * IP here, so leave as UNKNOWN). */
    if (!r->valid) {
        r->valid = 1;
        r->nat_type = NM_NAT_TYPE_UNKNOWN;
        r->mapping = NM_MAP_BEHAVIOR_UNKNOWN;
        r->filtering = NM_FILT_BEHAVIOR_UNKNOWN;
        r->reflexive_ip = reflexive_ip;
        r->reflexive_port = reflexive_port;
        r->detected_at_ms = nm_now_ms();
    } else {
        /* Passive observations do not carry enough information to infer
         * mapping behavior: the remote endpoint and socket identity may
         * differ between observations. Never label this as symmetric NAT. */
        if (r->reflexive_ip != reflexive_ip ||
            r->reflexive_port != reflexive_port) {
            r->mapping = NM_MAP_BEHAVIOR_UNKNOWN;
            r->filtering = NM_FILT_BEHAVIOR_UNKNOWN;
            r->nat_type = NM_NAT_TYPE_UNKNOWN;
        }
        r->reflexive_ip = reflexive_ip;
        r->reflexive_port = reflexive_port;
        r->detected_at_ms = nm_now_ms();
    }
    LeaveCriticalSection(&nat->lock);
    return NM_OK;
}

void nm_nat_tick(NM_NAT *nat, uint64_t now_ms) {
    if (!nat || !nat->cfg.enabled) return;
    /* Trigger re-probe if result is stale */
    for (uint32_t i = 0; i < 1; i++) {
        NM_NAT_RESULT r;
        EnterCriticalSection(&nat->lock);
        r = nat->results[i];
        LeaveCriticalSection(&nat->lock);
        if (!r.valid || (now_ms - r.detected_at_ms) > (uint64_t)nat->cfg.probe_interval_ms) {
            nm_nat_probe_now(nat, i);
        }
    }
}

/* ------------------------------------------------------------------ */
/* Worker — actual probe logic                                        */
/* ------------------------------------------------------------------ */

/*
 * The worker sends STUN Binding Requests to up to three configured
 * destinations over one socket per probe batch. A stable mapped endpoint
 * across distinct remote endpoints is evidence consistent with EIM.
 *
 * This is deliberately conservative: a changed endpoint is not enough
 * to distinguish ADM from APDM, and no filtering behavior is inferred.
 * RFC 5780 CHANGE-REQUEST / OTHER-ADDRESS tests are not implemented.
 */

typedef struct {
    uint32_t ip;
    uint16_t port;
    uint32_t remote_ip;
    uint16_t remote_port;
    int      valid;
} ReflexiveEndpoint;

static int send_stun_and_recv(uintptr_t socket_handle,
                               const char *host, uint16_t port,
                               uint32_t change_flags,
                               ReflexiveEndpoint *out,
                               uint32_t timeout_ms);

#ifdef _WIN32
static DWORD WINAPI nat_worker(LPVOID arg)
#else
static void *nat_worker(void *arg)
#endif
{
    NM_NAT *nat = (NM_NAT *)arg;
    uintptr_t probe_socket_handle = 0;
#ifdef _WIN32
    int wsa_started = 0;
    {
        WSADATA wsa;
        if (WSAStartup(MAKEWORD(2, 2), &wsa) == 0) {
            wsa_started = 1;
            SOCKET s = socket(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
            if (s != INVALID_SOCKET)
                probe_socket_handle = (uintptr_t)s;
        }
    }
#endif
    while (!nat->stopping) {
        uint64_t now = nm_now_ms();
        int did_work = 0;

        for (uint32_t line = 0; line < NM_NAT_MAX_LINES; line++) {
            int req;
            EnterCriticalSection(&nat->lock);
            req = nat->probe_request[line];
            nat->probe_request[line] = 0;
            LeaveCriticalSection(&nat->lock);
            if (!req) continue;

            did_work = 1;
            nat->last_probe_started_ms[line] = now;

            ReflexiveEndpoint ep[3] = {0};
            int valid_indices[3];
            int got = 0;
            for (int i = 0; i < 3; i++) {
                if (nat->cfg.servers[i].host[0] == 0) continue;
                if (send_stun_and_recv(probe_socket_handle,
                                        nat->cfg.servers[i].host,
                                        nat->cfg.servers[i].port,
                                        0, &ep[i],
                                        (uint32_t)nat->cfg.probe_timeout_ms)) {
                    valid_indices[got++] = i;
                }
            }

            NM_NAT_RESULT result = {0};
            if (got == 0) {
                /* No STUN response is not proof that NAT itself is blocked. */
                result.valid = 1;
                result.nat_type = NM_NAT_TYPE_BLOCKED;
            } else if (got == 1) {
                int first = valid_indices[0];
                result.valid = 1;
                result.nat_type = NM_NAT_TYPE_UNKNOWN;
                result.mapping = NM_MAP_BEHAVIOR_UNKNOWN;
                result.filtering = NM_FILT_BEHAVIOR_UNKNOWN;
                result.reflexive_ip = ep[first].ip;
                result.reflexive_port = ep[first].port;
            } else {
                /* Compare only successful responses; failed server slots
                 * must not be mistaken for valid endpoint observations. */
                int first = valid_indices[0];
                int all_same = 1;
                int distinct_remote = 0;
                for (int k = 1; k < got; k++) {
                    int idx = valid_indices[k];
                    if (ep[idx].remote_ip != ep[first].remote_ip ||
                        ep[idx].remote_port != ep[first].remote_port)
                        distinct_remote = 1;
                    if (ep[idx].ip != ep[first].ip ||
                        ep[idx].port != ep[first].port) {
                        all_same = 0;
                    }
                }
                result.valid = 1;
                result.reflexive_ip = ep[first].ip;
                result.reflexive_port = ep[first].port;
                if (all_same && distinct_remote) {
                    /* Same mapped endpoint across distinct STUN servers
                     * is evidence consistent with endpoint-independent
                     * mapping. It does NOT prove filtering behavior, so
                     * Full-Cone/Restricted-Cone labels are not justified. */
                    result.mapping = NM_MAP_EIM;
                    result.filtering = NM_FILT_BEHAVIOR_UNKNOWN;
                    result.nat_type = NM_NAT_TYPE_UNKNOWN;
                } else {
                    /* Different remote server addresses can indicate
                     * endpoint-dependent mapping, but this test cannot
                     * distinguish ADM from APDM. Do not call it symmetric. */
                    result.mapping = NM_MAP_BEHAVIOR_UNKNOWN;
                    result.filtering = NM_FILT_BEHAVIOR_UNKNOWN;
                    result.nat_type = NM_NAT_TYPE_UNKNOWN;
                }
            }
            result.detected_at_ms = nm_now_ms();

            EnterCriticalSection(&nat->lock);
            result.probe_attempts = nat->results[line].probe_attempts + 1;
            result.probe_failures = nat->results[line].probe_failures +
                                    ((got == 0) ? 1u : 0u);
            nat->results[line] = result;
            LeaveCriticalSection(&nat->lock);
            InterlockedExchange(&nat->probe_inflight[line], 0);
        }

        if (!did_work) {
            /* Sleep until woken or until next probe interval */
#ifdef _WIN32
            WaitForSingleObject(nat->wake_event, 1000);
#else
            struct timespec ts;
            clock_gettime(CLOCK_REALTIME, &ts);
            ts.tv_sec += 1;
            pthread_mutex_lock(&nat->wake_mutex);
            pthread_cond_timedwait(&nat->wake_cond, &nat->wake_mutex, &ts);
            pthread_mutex_unlock(&nat->wake_mutex);
#endif
        }
    }
#ifdef _WIN32
    if (probe_socket_handle != 0)
        closesocket((SOCKET)probe_socket_handle);
    if (wsa_started)
        WSACleanup();
    return 0;
#else
    return NULL;
#endif
}

/* ------------------------------------------------------------------ */
/* send_stun_and_recv — Winsock implementation                        */
/* ------------------------------------------------------------------ */

static int send_stun_and_recv(uintptr_t socket_handle,
                               const char *host, uint16_t port,
                               uint32_t change_flags,
                               ReflexiveEndpoint *out,
                               uint32_t timeout_ms) {
#ifdef _WIN32
    SOCKET s = (SOCKET)socket_handle;
    if (socket_handle == 0 || s == INVALID_SOCKET || !host || !out) return 0;

    /* Resolve the destination. The worker owns this socket exclusively. */
    struct hostent *he = gethostbyname(host);
    if (!he || he->h_addrtype != AF_INET || !he->h_addr_list[0]) return 0;
    uint32_t dst_ip = *(uint32_t *)he->h_addr_list[0];

    DWORD to = timeout_ms;
    if (setsockopt(s, SOL_SOCKET, SO_RCVTIMEO,
                   (const char *)&to, sizeof(to)) != 0) return 0;

    uint8_t pkt[64];
    uint8_t txn_id[STUN_TXN_ID_LEN];
    for (int i = 0; i < STUN_TXN_ID_LEN; i++)
        txn_id[i] = (uint8_t)(rand() & 0xFF);
    stun_build_binding_request(pkt, sizeof(pkt), txn_id, change_flags);
    size_t pkt_len = STUN_HEADER_LEN + (change_flags ? 8 : 0);

    struct sockaddr_in dst;
    memset(&dst, 0, sizeof(dst));
    dst.sin_family = AF_INET;
    dst.sin_port = htons(port);
    dst.sin_addr.s_addr = dst_ip;

    if (sendto(s, (const char *)pkt, (int)pkt_len, 0,
               (struct sockaddr *)&dst, sizeof(dst)) != (int)pkt_len)
        return 0;

    /* Discard stale/unrelated datagrams until a matching STUN response
     * arrives or the socket receive timeout expires. */
    for (int attempt = 0; attempt < 4; attempt++) {
        uint8_t resp[2048];
        struct sockaddr_in from;
        int fromlen = sizeof(from);
        memset(&from, 0, sizeof(from));
        int n = recvfrom(s, (char *)resp, sizeof(resp), 0,
                         (struct sockaddr *)&from, &fromlen);
        if (n < STUN_HEADER_LEN) return 0;

        uint16_t msg_type = ((uint16_t)resp[0] << 8) | resp[1];
        uint16_t msg_len = ((uint16_t)resp[2] << 8) | resp[3];
        uint32_t cookie = ((uint32_t)resp[4] << 24) |
                          ((uint32_t)resp[5] << 16) |
                          ((uint32_t)resp[6] << 8) | resp[7];
        if (from.sin_addr.s_addr != dst_ip ||
            from.sin_port != htons(port) ||
            msg_type != STUN_BINDING_RESPONSE ||
            cookie != STUN_MAGIC_COOKIE ||
            memcmp(resp + 8, txn_id, STUN_TXN_ID_LEN) != 0 ||
            (msg_len & 3u) != 0 ||
            (uint32_t)msg_len > (uint32_t)n - STUN_HEADER_LEN) {
            continue;
        }

        uint32_t rip = 0;
        uint16_t rport = 0;
        if (!stun_parse_xor_mapped_address(resp, (uint32_t)n, &rip, &rport))
            return 0;

        out->ip = rip;
        out->port = rport;
        out->remote_ip = dst_ip;
        out->remote_port = port;
        out->valid = 1;
        return 1;
    }
    return 0;
#else
    (void)socket_handle; (void)host; (void)port;
    (void)change_flags; (void)out; (void)timeout_ms;
    return 0;
#endif
}

/* ------------------------------------------------------------------ */
/* JSON                                                                */
/* ------------------------------------------------------------------ */

char *nm_nat_stats_json(const NM_NAT *nat) {
    if (!nat) return NULL;
    /* Static buffer is OK for diagnostics. */
    static char buf[2048];
    int off = 0;
    off += snprintf(buf + off, sizeof(buf) - off,
                     "{\"nat_analyzer\":{\"enabled\":%d,\"lines\":[",
                     nat->cfg.enabled);
    for (uint32_t i = 0; i < NM_NAT_MAX_LINES; i++) {
        NM_NAT_RESULT r;
        EnterCriticalSection((CRITICAL_SECTION *)&nat->lock);
        r = nat->results[i];
        LeaveCriticalSection((CRITICAL_SECTION *)&nat->lock);
        off += snprintf(buf + off, sizeof(buf) - off,
                         "%s{\"line\":%u,\"valid\":%d,\"nat_type\":%d,"
                         "\"mapping\":%d,\"filtering\":%d,"
                         "\"reflexive_ip\":\"%u.%u.%u.%u\","
                         "\"reflexive_port\":%u,\"attempts\":%llu,"
                         "\"failures\":%llu}",
                         i ? "," : "",
                         i, r.valid, r.nat_type, r.mapping, r.filtering,
                         (r.reflexive_ip >> 24) & 0xFF,
                         (r.reflexive_ip >> 16) & 0xFF,
                         (r.reflexive_ip >> 8) & 0xFF,
                         r.reflexive_ip & 0xFF,
                         r.reflexive_port,
                         (unsigned long long)r.probe_attempts,
                         (unsigned long long)r.probe_failures);
    }
    off += snprintf(buf + off, sizeof(buf) - off, "]}}");
    return buf;
}
