/*
 * windivert_dns_mux_parse.h
 *
 * DnsMux Parser — DNS packet parsing, validation, CNAME, compression.
 */

#ifndef __WINDIVERT_DNS_MUX_PARSE_H
#define __WINDIVERT_DNS_MUX_PARSE_H

#include <windows.h>
#include "config/dns_mux/windivert_dns_mux_core.h"

#ifdef __cplusplus
extern "C" {
#endif

/* ═══════════════════════════════════════════════════════════
 *  LIMITS
 * ═══════════════════════════════════════════════════════════ */
#define DNSMUX_PARSE_MAX_NAME      256
#define DNSMUX_PARSE_MAX_CNAME     256
#define DNSMUX_PARSE_MAX_JUMPS     16
#define DNSMUX_PARSE_MIN_HDR       12
#define DNSMUX_PARSE_MAX_PKT       4096

/* ═══════════════════════════════════════════════════════════
 *  RECORD TYPES
 * ═══════════════════════════════════════════════════════════ */
#define DNSMUX_TYPE_A       1
#define DNSMUX_TYPE_NS      2
#define DNSMUX_TYPE_CNAME   5
#define DNSMUX_TYPE_SOA     6
#define DNSMUX_TYPE_PTR     12
#define DNSMUX_TYPE_MX      15
#define DNSMUX_TYPE_TXT     16
#define DNSMUX_TYPE_AAAA    28
#define DNSMUX_TYPE_SRV     33
#define DNSMUX_TYPE_OPT     41      /* EDNS0 */

/* ═══════════════════════════════════════════════════════════
 *  FLAGS
 * ═══════════════════════════════════════════════════════════ */
#define DNSMUX_FLAG_QR      0x8000
#define DNSMUX_FLAG_AA      0x0400
#define DNSMUX_FLAG_TC      0x0200
#define DNSMUX_FLAG_RD      0x0100
#define DNSMUX_FLAG_RA      0x0080
#define DNSMUX_FLAG_NXDOMAIN 0x0003
#define DNSMUX_FLAG_SERVFAIL 0x0002
#define DNSMUX_FLAG_REFUSED  0x0005

/* ═══════════════════════════════════════════════════════════
 *  LIFECYCLE
 * ═══════════════════════════════════════════════════════════ */
BOOL DnsMuxParseInit(VOID);
VOID DnsMuxParseShutdown(VOID);

/* ═══════════════════════════════════════════════════════════
 *  LOW-LEVEL READERS
 * ═══════════════════════════════════════════════════════════ */

/* ─── خواندن name با pointer compression ───
 * out: نام کامل lowercase با نقطه
 * return: offset بعد از name، یا 0 در خطا
 */
UINT DnsMuxParseName(const UINT8 *pkt, UINT pkt_len, UINT off,
                     char *out, UINT out_cap);

/* ─── خواندن سوال ───
 * domain_out: نام دامنه (lowercase)
 * return: offset بعد از سوال (شامل QTYPE/QCLASS)، یا 0 در خطا
 */
UINT DnsMuxParseQuestion(const UINT8 *pkt, UINT pkt_len,
                         char *domain_out, UINT domain_cap,
                         UINT16 *qtype_out, UINT16 *qclass_out);

/* ═══════════════════════════════════════════════════════════
 *  FULL RESPONSE PARSING
 * ═══════════════════════════════════════════════════════════ */

/* ─── پارس کامل پاسخ ─── */
BOOL DnsMuxParseResponse(const UINT8 *pkt, UINT pkt_len, DNSMUX_PARSED *out);

/* ─── پارس فقط سوال (query) ─── */
BOOL DnsMuxParseQuery(const UINT8 *pkt, UINT pkt_len,
                      char *domain_out, UINT domain_cap,
                      UINT16 *qtype_out);

/* ═══════════════════════════════════════════════════════════
 *  VALIDATION
 * ═══════════════════════════════════════════════════════════ */

/* ─── چک تطابق query و response ─── */
BOOL DnsMuxParseValidateMatch(const UINT8 *query, UINT query_len,
                               const UINT8 *response, UINT response_len);

/* ─── اعتبارسنجی pointerهای compression ─── */
BOOL DnsMuxParseValidateCompression(const UINT8 *pkt, UINT pkt_len);

/* ─── اعتبارسنجی پاسخ منفی (NXDOMAIN/NODATA) ─── */
BOOL DnsMuxParseValidateNegative(const UINT8 *pkt, UINT pkt_len);

/* ─── چک ساختار کلی DNS packet ─── */
BOOL DnsMuxParseValidate(const UINT8 *pkt, UINT pkt_len);

/* ═══════════════════════════════════════════════════════════
 *  CNAME HANDLING
 * ═══════════════════════════════════════════════════════════ */

/* ─── دنبال کردن CNAME chain تا A/AAAA ─── */
BOOL DnsMuxParseFollowCNAME(const UINT8 *pkt, UINT pkt_len,
                             DNSMUX_PARSED *out);

/* ═══════════════════════════════════════════════════════════
 *  DETECTION
 * ═══════════════════════════════════════════════════════════ */

/* ─── تشخیص fake IP ─── */
BOOL DnsMuxParseIsFakeIP(UINT32 ip_be);

/* ─── تشخیص poisoning ─── */
BOOL DnsMuxParseDetectPoisoning(const DNSMUX_PARSED *parsed);

/* ─── چک دامنه (case-insensitive) ─── */
BOOL DnsMuxParseDomainEq(const char *a, const char *b);

/* ─── پایین‌آوردن حروف ─── */
VOID DnsMuxParseDomainLower(char *s);

/* ═══════════════════════════════════════════════════════════
 *  EDNS0
 * ═══════════════════════════════════════════════════════════ */

/* ─── اضافه کردن EDNS0 OPT record به query ─── */
BOOL DnsMuxParseAddEDNS0(UINT8 *query, UINT *query_len, UINT max_cap,
                         UINT16 udp_size);

/* ─── پیدا کردن EDNS0 در پاسخ ─── */
BOOL DnsMuxParseHasEDNS0(const UINT8 *pkt, UINT pkt_len,
                         UINT16 *udp_size_out);

/* ═══════════════════════════════════════════════════════════
 *  ★ FIX — NXDOMAIN detection helpers
 *
 *  این helper‌ها به resolver اجازه می‌دن قبل از صدا زدن
 *  DnsMuxNoteFail() تشخیص بدن که آیا پاسخ یه failure واقعیه
 *  یا فقط یه NXDOMAIN/NODATA معتبره.
 *
 *  ریشه‌ی bug: وقتی سرور DNS یه NXDOMAIN برمی‌گردوند (یعنی
 *  دامنه وجود نداره)، resolver به اشتباه اون رو به عنوان نشانه
 *  خرابی سرور در نظر می‌گرفت و DnsMuxNoteFail رو صدا می‌زد.
 *  این کار باعث می‌شد سرورها به ترتیب BAD بشن و در نهایت
 *  وقتی همه سرورها در cooldown بودن، کوئری‌های DNS بعدی
 *  Drop بشن (NP L3 DROP).
 *
 *  این توابع روی RAW packet bytes کار می‌کنن و نیازی به تغییر
 *  struct DNSMUX_PARSED ندارن.
 * ═══════════════════════════════════════════════════════════ */

/* ─── آیا پاسخ NXDOMAIN است؟ (rcode=3) پاسخ معتبره، نه failure ─── */
BOOL DnsMuxParseIsNxDomainResponse(const UINT8 *pkt, UINT pkt_len);

/* ─── آیا پاسخ failure واقعی است؟ (SERVFAIL/NOTIMP/REFUSED) ─── */
BOOL DnsMuxParseIsServerFailure(const UINT8 *pkt, UINT pkt_len);

#ifdef __cplusplus
}
#endif
#endif /* __WINDIVERT_DNS_MUX_PARSE_H */