#ifndef XHCI_H
#define XHCI_H

#include "../lang/lang.h"
#include "pci.h"
#include <stdbool.h>

/* ---- capability register offsets (from BAR) ---- */
#define XHCI_CAP_CAPLENGTH     0x00    /* u8: cap register length             */
#define XHCI_CAP_HCIVERSION    0x02    /* u16: xHCI version                   */
#define XHCI_CAP_HCSPARAMS1    0x04    /* u32: structural params 1            */
#define XHCI_CAP_HCSPARAMS2    0x08    /* u32: structural params 2            */
#define XHCI_CAP_HCSPARAMS3    0x0C    /* u32: structural params 3            */
#define XHCI_CAP_HCCPARAMS1    0x10    /* u32: capability params 1            */
#define XHCI_CAP_DBOFF         0x14    /* u32: doorbell offset                */
#define XHCI_CAP_RTSOFF        0x18    /* u32: runtime register offset        */

/* ---- operational register offsets (from op_base) ---- */
#define XHCI_OP_USBCMD         0x00
#define XHCI_OP_USBSTS         0x04
#define XHCI_OP_PAGESIZE       0x08
#define XHCI_OP_DNCTRL         0x14
#define XHCI_OP_CRCR           0x18    /* 64-bit */
#define XHCI_OP_DCBAAP         0x30    /* 64-bit */
#define XHCI_OP_CONFIG         0x38
#define XHCI_OP_PORTSC_BASE    0x400   /* per-port: +0x10 * port_index */

/* USBCMD bits */
#define XHCI_CMD_RS            (1u << 0)   /* Run/Stop                      */
#define XHCI_CMD_HCRST         (1u << 1)   /* Host Controller Reset         */
#define XHCI_CMD_INTE          (1u << 2)   /* Interrupter Enable            */
#define XHCI_CMD_HSEE          (1u << 3)   /* Host System Error Enable      */

/* USBSTS bits */
#define XHCI_STS_HCH           (1u << 0)   /* HCHalted                      */
#define XHCI_STS_HSE           (1u << 2)   /* Host System Error             */
#define XHCI_STS_EINT          (1u << 3)   /* Event Interrupt               */
#define XHCI_STS_PCD           (1u << 4)   /* Port Change Detect            */
#define XHCI_STS_CNR           (1u << 11)  /* Controller Not Ready          */

/* PORTSC bits */
#define XHCI_PORTSC_CCS        (1u << 0)   /* Current Connect Status        */
#define XHCI_PORTSC_PED        (1u << 1)   /* Port Enabled/Disabled         */
#define XHCI_PORTSC_OCA        (1u << 3)   /* Over-current Active           */
#define XHCI_PORTSC_PR         (1u << 4)   /* Port Reset                    */
#define XHCI_PORTSC_PLS_MASK   (0xFu << 5) /* Port Link State               */
#define XHCI_PORTSC_PP         (1u << 9)   /* Port Power                    */
#define XHCI_PORTSC_SPEED_MASK (0xFu << 10)/* Port Speed                    */
#define XHCI_PORTSC_SPEED_SHIFT 10
#define XHCI_PORTSC_LWS        (1u << 16)  /* Link Write Strobe             */
#define XHCI_PORTSC_CSC        (1u << 17)  /* Connect Status Change         */
#define XHCI_PORTSC_PEC        (1u << 18)  /* Port Enable Change            */
#define XHCI_PORTSC_WRC        (1u << 19)  /* Warm Port Reset Change        */
#define XHCI_PORTSC_OCC        (1u << 20)  /* Over-current Change           */
#define XHCI_PORTSC_PRC        (1u << 21)  /* Port Reset Change             */
#define XHCI_PORTSC_PLC        (1u << 22)  /* Port Link State Change        */
#define XHCI_PORTSC_CEC        (1u << 23)  /* Config Error Change           */
#define XHCI_PORTSC_WPR        (1u << 31)  /* Warm Port Reset (USB3)        */
/* write-1-to-clear change bits mask -- must preserve when writing PORTSC */
#define XHCI_PORTSC_CHANGE_MASK (XHCI_PORTSC_CSC | XHCI_PORTSC_PEC | \
    XHCI_PORTSC_WRC | XHCI_PORTSC_OCC | XHCI_PORTSC_PRC | \
    XHCI_PORTSC_PLC | XHCI_PORTSC_CEC)

/* port speeds */
#define XHCI_SPEED_FULL        1
#define XHCI_SPEED_LOW         2
#define XHCI_SPEED_HIGH        3
#define XHCI_SPEED_SUPER       4

/* ---- runtime interrupter offsets (from runtime_base + 0x20) ---- */
#define XHCI_IR_IMAN           0x00    /* u32: interrupt management           */
#define XHCI_IR_IMOD           0x04    /* u32: interrupt moderation           */
#define XHCI_IR_ERSTSZ         0x08    /* u32: event ring segment table size  */
#define XHCI_IR_ERSTBA         0x10    /* u64: ERST base address              */
#define XHCI_IR_ERDP           0x18    /* u64: event ring dequeue pointer     */

/* IMAN bits */
#define XHCI_IMAN_IP           (1u << 0)   /* Interrupt Pending             */
#define XHCI_IMAN_IE           (1u << 1)   /* Interrupt Enable              */

/* ERDP bits */
#define XHCI_ERDP_EHB          (1u << 3)   /* Event Handler Busy            */

/* ---- TRB types (bits 15:10 of control word) ---- */
#define TRB_NORMAL             1
#define TRB_SETUP              2
#define TRB_DATA               3
#define TRB_STATUS             4
#define TRB_LINK               6
#define TRB_ENABLE_SLOT        9
#define TRB_DISABLE_SLOT       10
#define TRB_ADDRESS_DEVICE     11
#define TRB_CONFIGURE_EP       12
#define TRB_EVALUATE_CTX       13
#define TRB_NOOP_CMD           23
#define TRB_RESET_EP           14
#define TRB_STOP_EP            15
#define TRB_SET_TR_DEQUEUE     16

/* event TRB types */
#define EVT_TRANSFER           32
#define EVT_CMD_COMPLETION     33
#define EVT_PORT_STATUS_CHANGE 34

/* completion codes */
#define CC_INVALID             0
#define CC_SUCCESS             1
#define CC_DATA_BUFFER_ERROR   2
#define CC_BABBLE              3
#define CC_USB_TRANSACTION_ERR 4
#define CC_TRB_ERROR           5
#define CC_STALL               6
#define CC_SHORT_PACKET        13
#define CC_CMD_RING_STOPPED    24
#define CC_CMD_ABORTED         25
#define CC_STOPPED             26
#define CC_MISSED_SERVICE      27
#define CC_RING_OVERRUN        29
#define CC_RING_UNDERRUN       28
#define CC_EVENT_RING_FULL     30

/* controller state machine */
#define XHCI_STATE_RUNNING     0
#define XHCI_STATE_ERROR       1
#define XHCI_STATE_RECOVERING  2
#define XHCI_STATE_DEAD        3

/* TRB control field helpers */
#define TRB_TYPE(t)            (((u32)(t)) << 10)
#define TRB_GET_TYPE(ctrl)     (((ctrl) >> 10) & 0x3F)
#define TRB_CYCLE              (1u << 0)
#define TRB_IOC                (1u << 5)    /* Interrupt On Completion       */
#define TRB_IDT                (1u << 6)    /* Immediate Data               */
#define TRB_DIR_IN             (1u << 16)   /* Data Stage: direction IN      */
#define TRB_TRT_NO_DATA        (0u << 16)   /* Setup: no data stage          */
#define TRB_TRT_OUT            (2u << 16)   /* Setup: OUT data stage         */
#define TRB_TRT_IN             (3u << 16)   /* Setup: IN data stage          */

/* completion event extraction */
#define EVT_GET_CC(status)     (((status) >> 24) & 0xFF)
#define EVT_GET_SLOT(ctrl)     (((ctrl) >> 24) & 0xFF)
#define EVT_GET_EP_DCI(ctrl)   (((ctrl) >> 16) & 0x1F)
#define EVT_GET_XFER_LEN(status) ((status) & 0xFFFFFF)

/* ring sizes (TRB count, must be power-of-2-friendly) */
#define CMD_RING_SIZE          64
#define EVT_RING_SIZE          64

/* ---- structures ---- */

typedef struct __attribute__((packed)) {
    u32 param_lo;
    u32 param_hi;
    u32 status;
    u32 control;
} xhci_trb_t;

typedef struct {
    volatile xhci_trb_t *trbs;
    u32 size;               /* number of TRBs (not counting Link) */
    u32 enqueue;            /* producer index                     */
    u32 dequeue;            /* consumer index                     */
    u32 cycle;              /* current cycle bit                  */
} xhci_ring_t;

typedef struct __attribute__((packed)) {
    u64 ring_base;          /* physical address of event ring segment  */
    u32 ring_size;          /* number of TRBs in this segment          */
    u32 rsvd;
} xhci_erst_entry_t;

/* transfer event callback -- called from IRQ context for non-EP0 transfers */
typedef void (*xhci_xfer_cb_t)(u8 slot_id, u8 ep_dci, u32 cc, u16 remainder);

typedef struct {
    u8  slot_id;
    u8  port;
    u8  speed;
    u8  active;
    void *output_ctx;       /* Output Device Context pointer           */
    void *input_ctx;        /* Input Context pointer                   */
    xhci_ring_t ep0_ring;   /* default control pipe ring state         */
    xhci_ring_t transfer_rings[31]; /* embedded per-EP rings (EP1..EP15 IN+OUT) */
    xhci_xfer_cb_t xfer_callback;   /* IRQ callback for non-EP0 xfers  */
    u8   stall_count[32];            /* per-endpoint stall retry counter */
    volatile u32 reset_ep_mask;      /* deferred task-context EP resets  */
} xhci_slot_t;

#define XHCI_MAX_SLOTS         32
#define XHCI_MAX_PORTS         32

typedef struct {
    /* PCI */
    pci_device_t *pci_dev;

    /* MMIO */
    volatile u8  *mmio_base;
    u32           cap_off;      /* always 0 */
    u32           op_off;       /* CAPLENGTH */
    u32           rt_off;       /* RTSOFF */
    u32           db_off;       /* DBOFF */

    /* capabilities */
    u8  max_ports;
    u8  max_slots;
    u8  context_size;           /* 32 or 64 */
    u16 hci_version;
    u32 max_scratchpad;

    /* DMA structures (controller lifetime) */
    volatile u64         *dcbaa;
    xhci_ring_t           cmd_ring;
    xhci_ring_t           evt_ring;
    volatile xhci_erst_entry_t *erst;

    /* scratchpad */
    volatile u64         *scratchpad_array;

    /* per-slot state */
    xhci_slot_t           slots[XHCI_MAX_SLOTS];

    /* command completion synchronization (ISR -> main thread) */
    volatile bool cmd_complete;
    xhci_trb_t   cmd_result;

    /* transfer completion synchronization (EP0 control xfers) */
    volatile bool xfer_complete;
    xhci_trb_t   xfer_result;

    /* deferred port change & endpoint stall reset handling */
    volatile u32  port_change_mask;
    volatile bool port_change_pending;
    volatile bool ep_reset_pending;

    /* controller state */
    u8 state;
    bool alive;

    /* timeout tracking (T-R2-01) */
    unsigned long cmd_submit_tick;               /* 0 = no pending command */
} xhci_controller_t;

/* ---- public API ---- */
bool xhci_init(void);
void xhci_poll(void);
void xhci_ring_init(xhci_ring_t *ring, volatile xhci_trb_t *trbs, u32 size);
i32  xhci_enable_slot(void);
bool xhci_address_device(u8 slot_id, u8 port, u8 speed);
bool xhci_evaluate_ep0(u8 slot_id, u16 max_packet);
bool xhci_configure_endpoint(u8 slot_id, void *input_ctx);
bool xhci_reset_endpoint(u8 slot_id, u8 dci);
void xhci_schedule_ep_reset(u8 slot_id, u8 dci);
bool xhci_take_ep_reset(u8 *slot_id, u8 *dci);
bool xhci_control_transfer(u8 slot_id, void *setup, void *data, u16 len);
bool xhci_wait_transfer(xhci_trb_t *out, u32 timeout_ms);
void xhci_enqueue_transfer(u8 slot_id, u8 ep_index, void *buf, u16 len);
void xhci_ring_doorbell(u8 slot_id, u8 ep_index);
void xhci_set_transfer_callback(u8 slot_id, xhci_xfer_cb_t cb);
void xhci_install_transfer_ring(u8 slot_id, u8 dci, xhci_ring_t *ring);
u8   xhci_port_count(void);
u32  xhci_port_status(u8 port);
bool xhci_port_reset(u8 port);
u8   xhci_port_speed(u8 port);
void xhci_port_scan(void);
u32  xhci_context_size(void);
bool xhci_is_alive(void);
u8   xhci_get_state(void);
void xhci_check_timeouts(void);
void xhci_disconnect_device(u8 port);
void xhci_release_slot(u8 slot_id);
i32  xhci_find_slot_by_port(u8 port);
u32  xhci_take_port_changes(void);
void xhci_register_hotplug_task(void);
void xhci_wait_port_change(void);
u8   xhci_max_port_count(void);
pci_device_t *xhci_get_pci_dev(void);
u64  xhci_get_bar0(void);
u8   xhci_get_max_slots(void);

#endif /* XHCI_H */
