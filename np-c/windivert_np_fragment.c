/*
 * windivert_np_fragment.c
 */

#ifndef UNICODE
#define UNICODE
#endif

#include <winsock2.h>
#include <windows.h>
#include <stdio.h>

#include "windivert_np_fragment.h"
#include "config/windivert_control_center.h"

/* ============================================================ */
/* Static counters & Queue                                       */
/* ============================================================ */

static WDNP_FRAG_STATS g_frag_stats;
static INIT_ONCE g_frag_once = INIT_ONCE_STATIC_INIT;

#define WDNP_FRAG_QUEUE_MAX 64
static UINT8* g_frag_queue[WDNP_FRAG_QUEUE_MAX];
static UINT   g_frag_queue_len[WDNP_FRAG_QUEUE_MAX];
static UINT   g_frag_queue_head = 0;
static UINT   g_frag_queue_tail = 0;
static CRITICAL_SECTION g_frag_queue_lock;

static BOOL CALLBACK npfr_init_once(PINIT_ONCE once, PVOID parameter, PVOID *context)
{
    (VOID)once;
    (VOID)parameter;
    (VOID)context;
    WdnpZero(&g_frag_stats, sizeof(g_frag_stats));
    InitializeCriticalSection(&g_frag_queue_lock);
    return TRUE;
}

static VOID npfr_ensure_stats(VOID)
{
    (VOID)InitOnceExecuteOnce(&g_frag_once, npfr_init_once, NULL, NULL);
}

static UINT16 npfr_be16(const UINT8 *p)
{
    return (UINT16)(((UINT16)p[0] << 8) | (UINT16)p[1]);
}

/* ============================================================ */
/* IP Checksum Helper                                            */
/* ============================================================ */

static VOID npfr_recalc_ipv4_checksum(UINT8 *raw, UINT ihl)
{
    UINT32 sum = 0;
    UINT i;
    raw[10] = 0;
    raw[11] = 0;
    for (i = 0; i + 1 < ihl; i += 2) {
        sum += ((UINT32)raw[i] << 8) | (UINT32)raw[i + 1];
    }
    while (sum >> 16) sum = (sum & 0xFFFFu) + (sum >> 16);
    {
        UINT16 cs = (UINT16)(~sum);
        raw[10] = (UINT8)(cs >> 8);
        raw[11] = (UINT8)(cs);
    }
}

/* ============================================================ */
/* ★★ Fragment Splitting for Outbound UDP                      */
/* ============================================================ */

BOOL WdnpFragSplitIpv4Udp(UINT8 *raw, UINT len, UINT16 max_mtu)
{
    UINT ihl, total_len, ip_payload_len, max_frag_payload;
    UINT consumed = 0, frag_count = 0, i;
    UINT8 *frags[WDNP_FRAG_QUEUE_MAX - 1];
    UINT frag_lens[WDNP_FRAG_QUEUE_MAX - 1];
    UINT16 frag_field;

    if (!raw || len < 28 || max_mtu < 68) return FALSE;
    npfr_ensure_stats();
    if ((raw[0] >> 4) != 4 || raw[9] != 17) return FALSE;

    ihl = (UINT)(raw[0] & 0x0F) * 4u;
    /* This fragmenter does not yet implement IPv4 option copy-bit
     * semantics. Fail open for option-bearing headers rather than copying
     * non-copied options into every fragment. */
    if (ihl != 20 || ihl + 8u > len) return FALSE;
    total_len = npfr_be16(raw + 2);
    if (total_len < ihl + 8u || total_len > len || total_len <= max_mtu)
        return FALSE;
    if (max_mtu <= ihl + 8u + 7u) return FALSE;

    frag_field = npfr_be16(raw + 6);
    if (frag_field & (0x8000u | WDNP_FRAG_IPV4_DF |
                      WDNP_FRAG_IPV4_MF | WDNP_FRAG_IPV4_OFFSET_MASK))
        return FALSE;

    ip_payload_len = total_len - ihl; /* includes UDP header in first fragment */
    max_frag_payload = ((UINT)(max_mtu - ihl) / 8u) * 8u;
    if (max_frag_payload < 8u) return FALSE;

    WdnpZero(frags, sizeof(frags));
    WdnpZero(frag_lens, sizeof(frag_lens));

    while (consumed < ip_payload_len) {
        UINT remaining = ip_payload_len - consumed;
        UINT chunk = remaining > max_frag_payload ? max_frag_payload : remaining;
        UINT frag_total = ihl + chunk;
        UINT8 *frag;

        if (remaining > chunk && (chunk & 7u) != 0) goto fail;
        if (frag_count >= WDNP_FRAG_QUEUE_MAX - 1u ||
            consumed / 8u > WDNP_FRAG_IPV4_OFFSET_MASK)
            goto fail;

        frag = (UINT8 *)HeapAlloc(GetProcessHeap(), 0, frag_total);
        if (!frag) goto fail;
        WdnpCopy(frag, raw, ihl);
        WdnpCopy(frag + ihl, raw + ihl + consumed, chunk);

        WdnpWbe16(frag + 2, (UINT16)frag_total);
        {
            UINT16 flags_offset = (UINT16)(consumed / 8u);
            if (remaining > chunk) flags_offset |= WDNP_FRAG_IPV4_MF;
            WdnpWbe16(frag + 6, flags_offset);
        }
        npfr_recalc_ipv4_checksum(frag, ihl);

        frags[frag_count] = frag;
        frag_lens[frag_count] = frag_total;
        frag_count++;
        consumed += chunk;
    }

    if (frag_count < 2u) goto fail;

    /* Commit all fragments atomically. The original packet is untouched. */
    EnterCriticalSection(&g_frag_queue_lock);
    {
        UINT free_slots = (g_frag_queue_head + WDNP_FRAG_QUEUE_MAX -
                           g_frag_queue_tail - 1u) % WDNP_FRAG_QUEUE_MAX;
        if (free_slots < frag_count) {
            LeaveCriticalSection(&g_frag_queue_lock);
            goto fail;
        }
        for (i = 0; i < frag_count; i++) {
            g_frag_queue[g_frag_queue_tail] = frags[i];
            g_frag_queue_len[g_frag_queue_tail] = frag_lens[i];
            g_frag_queue_tail = (g_frag_queue_tail + 1u) % WDNP_FRAG_QUEUE_MAX;
            InterlockedIncrement64(&g_frag_stats.TotalSplitGenerated);
        }
    }
    LeaveCriticalSection(&g_frag_queue_lock);
    return TRUE;

fail:
    for (i = 0; i < frag_count; i++) {
        if (frags[i]) HeapFree(GetProcessHeap(), 0, frags[i]);
    }
    return FALSE;
}

BOOL WdnpFragQueuePop(UINT8 **out_pkt, UINT *out_len)
{
    if (!out_pkt || !out_len) return FALSE;
    npfr_ensure_stats();
    
    BOOL found = FALSE;
    EnterCriticalSection(&g_frag_queue_lock);
    if (g_frag_queue_head != g_frag_queue_tail) {
        *out_pkt = g_frag_queue[g_frag_queue_head];
        *out_len = g_frag_queue_len[g_frag_queue_head];
        g_frag_queue_head = (g_frag_queue_head + 1) % WDNP_FRAG_QUEUE_MAX;
        found = TRUE;
    }
    LeaveCriticalSection(&g_frag_queue_lock);
    return found;
}

VOID WdnpFragQueueReset(VOID)
{
    npfr_ensure_stats();
    EnterCriticalSection(&g_frag_queue_lock);
    while (g_frag_queue_head != g_frag_queue_tail) {
        UINT8 *pkt = g_frag_queue[g_frag_queue_head];
        g_frag_queue[g_frag_queue_head] = NULL;
        g_frag_queue_len[g_frag_queue_head] = 0;
        g_frag_queue_head = (g_frag_queue_head + 1u) % WDNP_FRAG_QUEUE_MAX;
        if (pkt) HeapFree(GetProcessHeap(), 0, pkt);
    }
    g_frag_queue_head = 0;
    g_frag_queue_tail = 0;
    LeaveCriticalSection(&g_frag_queue_lock);
}

/* ============================================================ */
/* IPv4 parse                                                    */
/* ============================================================ */

WDNP_FRAG_RESULT WdnpFragParseIpv4(const UINT8 *raw, UINT len, WDNP_FRAG_INFO *out)
{
    UINT ihl;
    UINT16 frag_field;
    UINT16 offset_units;
    BOOL mf;
    UINT8 proto;

    if (max_ipv6_ext_headers == 0 || max_ipv6_ext_headers > 64) max_ipv6_ext_headers = 64;
    if (!raw || !out) return WDNP_FRAG_ERR_MALFORMED;
    if (len < 20)     return WDNP_FRAG_ERR_SHORT;
    if ((raw[0] >> 4) != 4) return WDNP_FRAG_ERR_NOT_IP;

    npfr_ensure_stats();
    WdnpZero(out, sizeof(*out));

    ihl = (UINT)(raw[0] & 0x0F) * 4u;
    if (ihl < 20 || ihl > len) {
        InterlockedIncrement64(&g_frag_stats.TotalMalformed);
        return WDNP_FRAG_ERR_MALFORMED;
    }

    frag_field    = npfr_be16(raw + 6);
    mf            = (frag_field & WDNP_FRAG_IPV4_MF) != 0;
    offset_units  = frag_field & WDNP_FRAG_IPV4_OFFSET_MASK;
    proto = raw[9];

    out->FragmentId     = npfr_be16(raw + 4);
    out->HasMoreFragments = mf;
    out->FragmentOffset = offset_units;
    out->IsFirstFragment = (offset_units == 0);
    out->IsFragment = mf || (offset_units != 0);
    out->L4Offset   = ihl;
    out->L4Protocol = proto;

    if (!out->IsFragment) {
        out->IsSafeForFlowProcessing = TRUE;
        out->IsSafeForHeaderMod      = TRUE;
    } else if (out->IsFirstFragment) {
        out->IsSafeForFlowProcessing = TRUE;
        out->IsSafeForHeaderMod      = TRUE;
        InterlockedIncrement64(&g_frag_stats.TotalFirstFragments);
    } else {
        out->IsSafeForFlowProcessing = FALSE;
        out->IsSafeForHeaderMod      = FALSE;
        InterlockedIncrement64(&g_frag_stats.TotalNonFirstFragments);
    }
    if (out->IsFragment) InterlockedIncrement64(&g_frag_stats.TotalIpv4Fragments);
    return WDNP_FRAG_OK;
}

/* ============================================================ */
/* IPv6 ext header walk & parse                                  */
/* ============================================================ */

static BOOL npfr_is_ext_header(UINT8 next_header)
{
    switch (next_header) {
    case WDNP_IPV6_EXT_HOPOPT:
    case WDNP_IPV6_EXT_ROUTING:
    case WDNP_IPV6_EXT_DESTOPT:
    case WDNP_IPV6_EXT_FRAGMENT:
    case WDNP_IPV6_EXT_AH:
    case WDNP_IPV6_EXT_MOBILITY:
    case WDNP_IPV6_EXT_HIP:
    case WDNP_IPV6_EXT_SHIM6:
        return TRUE;
    default: return FALSE;
    }
}

WDNP_FRAG_RESULT WdnpFragParseIpv6(const UINT8 *raw, UINT len, UINT32 max_ipv6_ext_headers, WDNP_FRAG_INFO *out)
{
    UINT8  next_header;
    UINT   cursor;
    UINT   walk_count = 0;
    BOOL   seen_fragment = FALSE;
    UINT16 frag_offset_raw = 0;
    BOOL   frag_more = FALSE;
    UINT32 frag_id = 0;

    if (!raw || !out) return WDNP_FRAG_ERR_MALFORMED;
    if (len < 40)     return WDNP_FRAG_ERR_SHORT;
    if ((raw[0] >> 4) != 6) return WDNP_FRAG_ERR_NOT_IP;

    npfr_ensure_stats();
    WdnpZero(out, sizeof(*out));

    next_header = raw[6];
    cursor      = 40;

    while (npfr_is_ext_header(next_header) && walk_count < max_ipv6_ext_headers) {
        UINT8 cur_nh;
        UINT  ext_len;

        if (cursor + 2 > len) {
            InterlockedIncrement64(&g_frag_stats.TotalMalformed);
            return WDNP_FRAG_ERR_MALFORMED;
        }

        cur_nh = next_header;

        if (cur_nh == WDNP_IPV6_EXT_FRAGMENT) {
            if (cursor + 8 > len) {
                InterlockedIncrement64(&g_frag_stats.TotalMalformed);
                return WDNP_FRAG_ERR_MALFORMED;
            }
            {
                UINT16 off_m = npfr_be16(raw + cursor + 2);
                frag_offset_raw = off_m & 0xFFF8u;
                frag_more       = (off_m & 0x0001u) != 0;
                frag_id         = ((UINT32)raw[cursor+4] << 24) | ((UINT32)raw[cursor+5] << 16) | ((UINT32)raw[cursor+6] << 8) | raw[cursor+7];
            }
            seen_fragment = TRUE;
            next_header = raw[cursor];
            cursor += 8;
            walk_count++;
            InterlockedIncrement64(&g_frag_stats.TotalIpv6Fragments);
            continue;
        }

        if (cur_nh == WDNP_IPV6_EXT_AH) {
            if (cursor + 2 > len) {
                InterlockedIncrement64(&g_frag_stats.TotalMalformed);
                return WDNP_FRAG_ERR_MALFORMED;
            }
            ext_len = ((UINT)raw[cursor + 1] + 2u) * 4u;
            if (ext_len < 8u || cursor + ext_len > len) {
                InterlockedIncrement64(&g_frag_stats.TotalMalformed);
                return WDNP_FRAG_ERR_MALFORMED;
            }
            next_header = raw[cursor];
            cursor += ext_len;
            walk_count++;
            continue;
        }

        ext_len = ((UINT)raw[cursor + 1] + 1u) * 8u;
        if (ext_len < 8u || cursor + ext_len > len) {
            InterlockedIncrement64(&g_frag_stats.TotalMalformed);
            return WDNP_FRAG_ERR_MALFORMED;
        }
        next_header = raw[cursor];
        cursor += ext_len;
        walk_count++;
    }

    if (walk_count >= max_ipv6_ext_headers) {
        InterlockedIncrement64(&g_frag_stats.TotalIpv6ExtTooMany);
        return WDNP_FRAG_ERR_TOO_MANY;
    }

    out->IsFragment     = seen_fragment;
    out->FragmentId     = (UINT16)(frag_id & 0xFFFFu);
    out->FragmentOffset = frag_offset_raw;
    out->HasMoreFragments = frag_more;
    out->IsFirstFragment  = seen_fragment && (frag_offset_raw == 0);
    out->L4Offset   = cursor;
    out->L4Protocol = next_header;

    if (!seen_fragment) {
        out->IsSafeForFlowProcessing = TRUE;
        out->IsSafeForHeaderMod      = TRUE;
    } else if (out->IsFirstFragment) {
        out->IsSafeForFlowProcessing = TRUE;
        out->IsSafeForHeaderMod      = TRUE;
        InterlockedIncrement64(&g_frag_stats.TotalFirstFragments);
    } else {
        out->IsSafeForFlowProcessing = FALSE;
        out->IsSafeForHeaderMod      = FALSE;
        InterlockedIncrement64(&g_frag_stats.TotalNonFirstFragments);
    }
    return WDNP_FRAG_OK;
}

WDNP_FRAG_RESULT WdnpFragParse(const UINT8 *raw, UINT len, UINT32 max_ipv6_ext_headers, WDNP_FRAG_INFO *out)
{
    if (max_ipv6_ext_headers == 0 || max_ipv6_ext_headers > 64) max_ipv6_ext_headers = 64;
    if (!raw || len < 1 || !out) return WDNP_FRAG_ERR_MALFORMED;
    switch ((raw[0] >> 4) & 0x0F) {
    case 4: return WdnpFragParseIpv4(raw, len, out);
    case 6: return WdnpFragParseIpv6(raw, len, max_ipv6_ext_headers, out);
    default: return WDNP_FRAG_ERR_NOT_IP;
    }
}

BOOL WdnpFragIsFragment(const UINT8 *raw, UINT len)
{
    if (!raw || len < 20) return FALSE;
    switch ((raw[0] >> 4) & 0x0F) {
    case 4: {
        UINT16 frag_field = npfr_be16(raw + 6);
        return (frag_field & WDNP_FRAG_IPV4_MF) != 0 || (frag_field & WDNP_FRAG_IPV4_OFFSET_MASK) != 0;
    }
    default: return FALSE; // برای IPv6 فعلاً سریع رد میشیم
    }
}

BOOL WdnpFragReadL4Ports(const UINT8 *raw, UINT len, const WDNP_FRAG_INFO *info, UINT16 *out_src_port, UINT16 *out_dst_port)
{
    UINT off;
    if (!raw || !info || !info->IsSafeForFlowProcessing) return FALSE;
    off = info->L4Offset;
    if (info->L4Protocol != WDNP_IPPROTO_TCP && info->L4Protocol != WDNP_IPPROTO_UDP) return FALSE;
    if (off + 4 > len) return FALSE;
    if (out_src_port) *out_src_port = npfr_be16(raw + off);
    if (out_dst_port) *out_dst_port = npfr_be16(raw + off + 2);
    return TRUE;
}

/* ============================================================ */
/* Stats                                                         */
/* ============================================================ */

VOID WdnpFragGetStats(WDNP_FRAG_STATS *out)
{
    if (!out) return;
    npfr_ensure_stats();
    out->TotalIpv4Fragments     = InterlockedCompareExchange64(&g_frag_stats.TotalIpv4Fragments, 0, 0);
    out->TotalIpv6Fragments     = InterlockedCompareExchange64(&g_frag_stats.TotalIpv6Fragments, 0, 0);
    out->TotalFirstFragments    = InterlockedCompareExchange64(&g_frag_stats.TotalFirstFragments, 0, 0);
    out->TotalNonFirstFragments = InterlockedCompareExchange64(&g_frag_stats.TotalNonFirstFragments, 0, 0);
    out->TotalIpv6ExtWalked     = InterlockedCompareExchange64(&g_frag_stats.TotalIpv6ExtWalked, 0, 0);
    out->TotalIpv6ExtTooMany    = InterlockedCompareExchange64(&g_frag_stats.TotalIpv6ExtTooMany, 0, 0);
    out->TotalMalformed         = InterlockedCompareExchange64(&g_frag_stats.TotalMalformed, 0, 0);
    out->TotalSplitGenerated    = InterlockedCompareExchange64(&g_frag_stats.TotalSplitGenerated, 0, 0);
}

VOID WdnpFragResetStats(VOID)
{
    npfr_ensure_stats();
    InterlockedExchange64(&g_frag_stats.TotalIpv4Fragments, 0);
    InterlockedExchange64(&g_frag_stats.TotalIpv6Fragments, 0);
    InterlockedExchange64(&g_frag_stats.TotalFirstFragments, 0);
    InterlockedExchange64(&g_frag_stats.TotalNonFirstFragments, 0);
    InterlockedExchange64(&g_frag_stats.TotalIpv6ExtWalked, 0);
    InterlockedExchange64(&g_frag_stats.TotalIpv6ExtTooMany, 0);
    InterlockedExchange64(&g_frag_stats.TotalMalformed, 0);
    InterlockedExchange64(&g_frag_stats.TotalSplitGenerated, 0);
}
