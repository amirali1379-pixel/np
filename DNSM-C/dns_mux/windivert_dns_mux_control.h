/*
 * windivert_dns_mux_control.h
 *
 * DnsMux Control Center Bridge — Capability registry, toggle, stats, logging.
 *
 * هر ۷۰ قابلیت DnsMux از اینجا کنترل میشه.
 */

#ifndef __WINDIVERT_DNS_MUX_CONTROL_H
#define __WINDIVERT_DNS_MUX_CONTROL_H

#include <windows.h>
#include "config/windivert_control_center.h"
#include "config/dns_mux/windivert_dns_mux_core.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ═══════════════════════════════════════════════════════════
 *  CAPABILITY ENTRY
 * ═══════════════════════════════════════════════════════════ */
typedef struct _DNSMUX_CAP_ENTRY {
    DNSMUX_CAP_ID    id;
    const char      *name;
    const char      *description;
    BOOL             default_on;
    volatile LONG    enabled;
    /* Stats */
    volatile LONG64  hits;
    volatile LONG64  misses;
    volatile LONG64  errors;
    volatile LONG64  dropped;
} DNSMUX_CAP_ENTRY;

/* ═══════════════════════════════════════════════════════════
 *  LIFECYCLE
 * ═══════════════════════════════════════════════════════════ */
BOOL DnsMuxControlInit(VOID);
VOID DnsMuxControlShutdown(VOID);

/* ═══════════════════════════════════════════════════════════
 *  REGISTRATION
 * ═══════════════════════════════════════════════════════════ */
VOID DnsMuxControlRegisterAll(VOID);
VOID DnsMuxControlRegister(DNSMUX_CAP_ID id, const char *name,
                            const char *desc, BOOL default_on);

/* ═══════════════════════════════════════════════════════════
 *  CAPABILITY API
 * ═══════════════════════════════════════════════════════════ */

/* بررسی فعال بودن */
BOOL DnsMuxCapIsEnabled(DNSMUX_CAP_ID id);

/* فعال/غیرفعال کردن */
VOID DnsMuxCapSetEnabled(DNSMUX_CAP_ID id, BOOL enabled);

/* بررسی + خروجی سریع برای کد داخلی */
BOOL DnsMuxCapCheckAndLog(DNSMUX_CAP_ID id);

/* اسم قابلیت */
const char *DnsMuxCapName(DNSMUX_CAP_ID id);
const char *DnsMuxCapDesc(DNSMUX_CAP_ID id);

/* ═══════════════════════════════════════════════════════════
 *  LOGGING (از داخل هر ماژول استفاده میشه)
 * ═══════════════════════════════════════════════════════════ */
VOID DnsMuxCapLog(DNSMUX_CAP_ID id, const char *fmt, ...);
VOID DnsMuxCapLogError(DNSMUX_CAP_ID id, const char *fmt, ...);

/* ═══════════════════════════════════════════════════════════
 *  STATS
 * ═══════════════════════════════════════════════════════════ */
VOID DnsMuxCapStats(DNSMUX_CAP_ID id, const char *metric, UINT64 value);
UINT64 DnsMuxCapGetStats(DNSMUX_CAP_ID id, const char *metric);
VOID DnsMuxCapReset(DNSMUX_CAP_ID id);

/* ═══════════════════════════════════════════════════════════
 *  REPORTING
 * ═══════════════════════════════════════════════════════════ */
VOID DnsMuxControlSummary(VOID);
VOID DnsMuxControlDumpCap(DNSMUX_CAP_ID id);
VOID DnsMuxControlDumpAll(VOID);
VOID DnsMuxControlReportToFile(const char *path);

/* ═══════════════════════════════════════════════════════════
 *  MACROS — برای استفاده راحت توی کد
 * ═══════════════════════════════════════════════════════════ */

/* فعال بودن قابلیت */
#define CAP_ON(id)          DnsMuxCapIsEnabled((id))

/* لاگ */
#define CAP_LOG(id, ...)    DnsMuxCapLog((id), __VA_ARGS__)
#define CAP_ERR(id, ...)    DnsMuxCapLogError((id), __VA_ARGS__)

/* آمار */
#define CAP_HIT(id)         DnsMuxCapStats((id), "hit",     1)
#define CAP_MISS(id)        DnsMuxCapStats((id), "miss",    1)
#define CAP_ERRSTAT(id)     DnsMuxCapStats((id), "error",   1)
#define CAP_DROP(id)        DnsMuxCapStats((id), "dropped", 1)

/* با ماکرو — اگه فعال بود اجرا کن */
#define CAP_IF(id, code)    do { if (CAP_ON(id)) { code; } } while(0)
#define CAP_IF_LOG(id, msg) do { if (CAP_ON(id)) CAP_LOG((id), msg); } while(0)

#ifdef __cplusplus
}
#endif
#endif /* __WINDIVERT_DNS_MUX_CONTROL_H */