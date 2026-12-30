/* SPDX-License-Identifier: GPL-2.0-only */
#include <net/page_pool/helpers.h>
#include <linux/hrtimer.h>
#define D847_IDM 1
#define IDM_CTRL		(0x08000U + 0x00U)
#define IDM_TX_BASE		(0x08000U + 0x04U)
#define IDM_RX_BASE		(0x08000U + 0x08U)
#define IDM_RING_NUM		(0x08000U + 0x0cU)
#define IDM_CFG10		(0x08000U + 0x10U)
#define IDM_CFG18		(0x08000U + 0x18U)
#define IDM_TIMEOUT		(0x08000U + 0x1cU)
#define IDM_INT_STAT		(0x08000U + 0x20U)
#define IDM_INT_MASK		(0x08000U + 0x24U)
#define IDM_TX_DOORBELL		(0x08000U + 0x40U)
#define IDM_TX_DONE		(0x08000U + 0x44U)
#define IDM_RX_DOORBELL		(0x08000U + 0x48U)
#define IDM_RX_READY		(0x08000U + 0x4cU)
#define IDM_INT_RX		BIT(0)
#define IDM_INT_TX		BIT(2)

#define ZX_IDM_WIFI_SLOTS	16
#ifdef D847_OEM_IDM
/* SK-D847 131G switch_idm_init, kernel1 V1.1.0, ring count 0x10001000. */
#define ZX_IDM_RX_RING_DEPTH	4096
#define ZX_IDM_TX_RING_DEPTH	4096
#define ZX_IDM_CFG10_VALUE	512U
#define ZX_IDM_CFG18_VALUE	512U
#define ZX_IDM_TIMEOUT_VALUE	40000U
#else
#define ZX_IDM_RX_RING_DEPTH	2048
#define ZX_IDM_TX_RING_DEPTH	1024
#define ZX_IDM_CFG10_VALUE	32U
#define ZX_IDM_CFG18_VALUE	128U
#define ZX_IDM_TIMEOUT_VALUE	20000U
#endif
#define ZX_IDM_BUF_SIZE		2048
#define ZX_IDM_HEADROOM		192
#define ZX_IDM_TX_MIN_LEN	33
#define ZX_IDM_TX_TIMER_NS	(1000 * NSEC_PER_USEC)
struct zx_idm_rx_desc {
	__le32 buf_pa;
	__le16 len;
	u8 ssid;
	u8 idm;
	__le32 rsvd[2];
} __packed;
struct zx_idm_tx_desc {
	__le32 buf_pa;
	__le32 info;
	__le32 rsvd[2];
} __packed;
