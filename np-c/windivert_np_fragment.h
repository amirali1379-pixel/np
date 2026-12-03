/*
 * windivert_np_fragment.h
 */

#ifndef __WINDIVERT_NP_FRAGMENT_H
#define __WINDIVERT_NP_FRAGMENT_H

#include "windivert_np.h"
#include "windivert_np_config.h"

#ifdef __cplusplus
extern "C" {
#endif

#define WDNP_FRAG_IPV4_MF           0x2000u   
#define WDNP_FRAG_IPV4_DF           0x4000u   
#define WDNP_FRAG_IPV4_OFFSET_MASK  0x1FFFu   

#define WDNP_IPV6_EXT_HOPOPT       0u    
#define WDNP_IPV6_EXT_ROUTING      43u   
#define WDNP_IPV6_EXT_FRAGMENT     44u   
#define WDNP_IPV6_EXT_DESTOPT      60u   
#define WDNP_IPV6_EXT_AH           51u   
#define WDNP_IPV6_EXT_ESP          50u   
#define WDNP_IPV6_EXT_NONE         59u   
#define WDNP_IPV6_EXT_MOBILITY     135u  
#define WDNP_IPV6_EXT_HIP          139u  
#define WDNP_IPV6_EXT_SHIM6        140u  

typedef struct {
    BOOL    IsFragment;              
    BOOL    IsFirstFragment;         
    BOOL    HasMoreFragments;        
    UINT16  FragmentOffset;          
    UINT16  FragmentId;              
    UINT    L4Offset;                
    UINT8   L4Protocol;              
    BOOL    IsSafeForFlowProcessing; 
    BOOL    IsSafeForHeaderMod;      
} WDNP_FRAG_INFO;

typedef enum {
    WDNP_FRAG_OK             = 0,   
    WDNP_FRAG_ERR_SHORT      = 1,   
    WDNP_FRAG_ERR_MALFORMED  = 2,   
    WDNP_FRAG_ERR_TOO_MANY   = 3,   
    WDNP_FRAG_ERR_NOT_IP     = 4,   
} WDNP_FRAG_RESULT;

WDNP_FRAG_RESULT WdnpFragParseIpv4(const UINT8 *raw, UINT len, WDNP_FRAG_INFO *out);
WDNP_FRAG_RESULT WdnpFragParseIpv6(const UINT8 *raw, UINT len, UINT32 max_ipv6_ext_headers, WDNP_FRAG_INFO *out);
WDNP_FRAG_RESULT WdnpFragParse(const UINT8 *raw, UINT len, UINT32 max_ipv6_ext_headers, WDNP_FRAG_INFO *out);
BOOL WdnpFragIsFragment(const UINT8 *raw, UINT len);
BOOL WdnpFragReadL4Ports(const UINT8 *raw, UINT len, const WDNP_FRAG_INFO *info, UINT16 *out_src_port, UINT16 *out_dst_port);

/* ★★ توابع جدید برای تکه‌تکه کردن پکت‌های خروجی ★★ */
BOOL WdnpFragSplitIpv4Udp(UINT8 *raw, UINT len, UINT16 max_mtu);
BOOL WdnpFragQueuePop(UINT8 **out_pkt, UINT *out_len);
VOID WdnpFragQueueReset(VOID);

typedef struct {
    volatile LONG64 TotalIpv4Fragments;
    volatile LONG64 TotalIpv6Fragments;
    volatile LONG64 TotalFirstFragments;
    volatile LONG64 TotalNonFirstFragments;
    volatile LONG64 TotalIpv6ExtWalked;
    volatile LONG64 TotalIpv6ExtTooMany;
    volatile LONG64 TotalMalformed;
    volatile LONG64 TotalSplitGenerated; /* آمار جدید */
} WDNP_FRAG_STATS;

VOID WdnpFragGetStats(WDNP_FRAG_STATS *out);
VOID WdnpFragResetStats(VOID);

#ifdef __cplusplus
}
#endif
#endif

