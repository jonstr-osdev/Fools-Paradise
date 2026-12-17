/*************************************************************************************//*
/
/ JON-STR 06-25-2026
/  - xHCI host controller driver
/  - 19-step init, command/event rings, NOOP proof
/
*//*************************************************************************************/

#include "xhci.h"
#include "usb.h"
#include "pci.h"
#include "../arch/io.h"
#include "../arch/idt.h"
#include "../arch/pit.h"
#include "../arch/asm.h"
#include "../mm/pmm.h"
#include "../stdlib/string.h"
#include "input.h"
#include "../task/task.h"
#include "../dbg.h"

/* ---- singleton controller ---- */

static xhci_controller_t xhci;
static task_t *xhci_hotplug_task;
static volatile bool xhci_op_busy;

static void xhci_op_lock(void)
{
    for (;;)
    {
        uint64_t flags = cpu_save_cli();
        bool acquired = !xhci_op_busy;
        if (acquired)
        {
            xhci_op_busy = true;
        }
        cpu_restore_flags(flags);
        if (acquired)
        {
            return;
        }
        if (!task_yield())
        {
            __asm__ volatile("pause");
        }
    }
}

static void xhci_op_unlock(void)
{
    uint64_t flags = cpu_save_cli();
    xhci_op_busy = false;
    cpu_restore_flags(flags);
}

/* ================================================================
 * T-R0-05: DMA buffer allocation helpers
 *
 * Three lifetime classes:
 *   1. Controller lifetime -- DCBAA, command ring, event ring, ERST,
 *      scratchpad. Allocated in xhci_init(), freed never.
 *   2. Device lifetime -- slot context, transfer rings. Allocated in
 *      enable_slot/address_device, freed on disconnect.
 *   3. Transfer lifetime -- per-transfer DMA buffers. Allocated by
 *      caller or pre-allocated and reused (HID mouse).
 * ================================================================ */

static void *xhci_dma_alloc(u32 pages)
{
    void *mem = pmm_alloc_pages(pages);
    if (!mem)
    {
        dbg_printf("xHCI DMA: alloc failed (%d pages)\r\n", pages);
        return (0);
    }
    memset(mem, 0, pages * 4096);
    dbg_printf("xHCI DMA: allocated %d pages at %p\r\n", pages, mem);
    return mem;
}

/* ---- MMIO helpers ---- */

static inline u32 xhci_cap_read32(u32 offset)
{
    return *(volatile u32 *)(xhci.mmio_base + offset);
}

static inline u32 xhci_op_read32(u32 offset)
{
    return *(volatile u32 *)(xhci.mmio_base + xhci.op_off + offset);
}

static inline void xhci_op_write32(u32 offset, u32 val)
{
    *(volatile u32 *)(xhci.mmio_base + xhci.op_off + offset) = val;
}

static inline u64 xhci_op_read64(u32 offset)
{
    u32 lo = *(volatile u32 *)(xhci.mmio_base + xhci.op_off + offset);
    u32 hi = *(volatile u32 *)(xhci.mmio_base + xhci.op_off + offset + 4);
    return ((u64)hi << 32) | lo;
}

static inline void xhci_op_write64(u32 offset, u64 val)
{
    *(volatile u32 *)(xhci.mmio_base + xhci.op_off + offset)     = (u32)val;
    *(volatile u32 *)(xhci.mmio_base + xhci.op_off + offset + 4) = (u32)(val >> 32);
}

/* interrupter 0 register access (runtime_base + 0x20) */
static inline u32 xhci_ir_read32(u32 offset)
{
    return *(volatile u32 *)(xhci.mmio_base + xhci.rt_off + 0x20 + offset);
}

static inline void xhci_ir_write32(u32 offset, u32 val)
{
    *(volatile u32 *)(xhci.mmio_base + xhci.rt_off + 0x20 + offset) = val;
}

static inline void xhci_ir_write64(u32 offset, u64 val)
{
    *(volatile u32 *)(xhci.mmio_base + xhci.rt_off + 0x20 + offset)     = (u32)val;
    *(volatile u32 *)(xhci.mmio_base + xhci.rt_off + 0x20 + offset + 4) = (u32)(val >> 32);
}

/* doorbell write */
static inline void xhci_db_write(u32 slot, u32 val)
{
    *(volatile u32 *)(xhci.mmio_base + xhci.db_off + slot * 4) = val;
}

/* ---- PORTSC helpers ---- */

static inline u32 xhci_portsc_read(u8 port)
{
    return xhci_op_read32(XHCI_OP_PORTSC_BASE + (u32)port * 0x10);
}

static inline void xhci_portsc_write(u8 port, u32 val)
{
    xhci_op_write32(XHCI_OP_PORTSC_BASE + (u32)port * 0x10, val);
}

/* write PORTSC preserving RW bits, masking out W1C change bits and RW1CS PED */
static inline void xhci_portsc_set(u8 port, u32 bits)
{
    u32 val = xhci_portsc_read(port);
    val &= ~(XHCI_PORTSC_CHANGE_MASK | XHCI_PORTSC_PED);
    val |= bits;
    xhci_portsc_write(port, val);
}

/* ================================================================
 * T-R0-04: Ring buffer operations
 * ================================================================ */

static void ring_init(xhci_ring_t *ring, volatile xhci_trb_t *trbs, u32 size)
{
    ring->trbs    = trbs;
    ring->size    = size;
    ring->enqueue = 0;
    ring->dequeue = 0;
    ring->cycle   = 1;
}

/* enqueue a TRB on a producer ring (command or transfer) */
static void ring_enqueue(xhci_ring_t *ring, u32 param_lo, u32 param_hi,
                          u32 status, u32 control)
{
    volatile xhci_trb_t *trb = &ring->trbs[ring->enqueue];

    trb->param_lo = param_lo;
    trb->param_hi = param_hi;
    trb->status   = status;

    /* set cycle bit -- must be written LAST (memory barrier) */
    if (ring->cycle)
    {
        control |= TRB_CYCLE;
    }
    else
    {
        control &= ~TRB_CYCLE;
    }

    __asm__ volatile("" ::: "memory");  /* compiler barrier */
    trb->control = control;

    ring->enqueue++;

    /* wrap: write Link TRB at the last slot, toggle cycle */
    if (ring->enqueue >= ring->size)
    {
        volatile xhci_trb_t *link = &ring->trbs[ring->size];
        link->param_lo = (u32)(u64)ring->trbs;
        link->param_hi = (u32)((u64)ring->trbs >> 32);
        link->status   = 0;

        u32 link_ctrl = TRB_TYPE(TRB_LINK) | (1u << 1); /* Toggle Cycle bit */
        if (ring->cycle)
        {
            link_ctrl |= TRB_CYCLE;
        }

        __asm__ volatile("" ::: "memory");
        link->control = link_ctrl;

        ring->cycle ^= 1;
        ring->enqueue = 0;
    }
}

/* dequeue an event from the event ring (consumer) */
static bool ring_dequeue_event(xhci_ring_t *ring, xhci_trb_t *out)
{
    volatile xhci_trb_t *trb = &ring->trbs[ring->dequeue];

    /* check if this TRB's cycle bit matches our expected CCS */
    u32 ctrl = trb->control;
    if ((ctrl & TRB_CYCLE) != ring->cycle)
    {
        return false;   /* no new event */
    }

    out->param_lo = trb->param_lo;
    out->param_hi = trb->param_hi;
    out->status   = trb->status;
    out->control  = ctrl;

    ring->dequeue++;
    if (ring->dequeue >= ring->size)
    {
        ring->dequeue = 0;
        ring->cycle ^= 1;
    }

    return true;
}

/* post a command TRB and ring doorbell 0 */
static void xhci_post_command(u32 param_lo, u32 param_hi, u32 status, u32 control)
{
    xhci.cmd_complete = false;
    xhci.cmd_submit_tick = pit_get_ticks();
    ring_enqueue(&xhci.cmd_ring, param_lo, param_hi, status, control);
    xhci_db_write(0, 0);
}

/* ---- Event ring drain -- single pass ----
 *
 * Shared by xhci_irq_handler (ISR context) and xhci_poll (task context).
 * Caller MUST ensure mutual exclusion -- either ISR context (naturally
 * single-threaded) or task context with IRQs disabled via cpu_save_cli.
 *
 * Clears EINT + IP, dequeues all pending events, dispatches them to the
 * appropriate handler (command completion, transfer event, port status),
 * and advances ERDP with EHB clear.  Returns the number of events
 * processed in this pass. */
static u32 xhci_drain_events(void)
{
    volatile xhci_trb_t *head = &xhci.evt_ring.trbs[xhci.evt_ring.dequeue];
    if ((head->control & TRB_CYCLE) != xhci.evt_ring.cycle)
    {
        return 0;
    }

    /* clear EINT (W1C) and IP (W1C), keep IE set */
    xhci_op_write32(XHCI_OP_USBSTS, XHCI_STS_EINT);
    xhci_ir_write32(XHCI_IR_IMAN, XHCI_IMAN_IP | XHCI_IMAN_IE);

    u32 drained = 0;
    xhci_trb_t evt;
    while (ring_dequeue_event(&xhci.evt_ring, &evt))
    {
        drained++;
        u32 type = TRB_GET_TYPE(evt.control);

        switch (type)
        {
        case EVT_CMD_COMPLETION:
        {
            u32 cmd_cc = EVT_GET_CC(evt.status);
            if (cmd_cc == CC_CMD_RING_STOPPED)
            {
                dbg_printf("xHCI: command ring stopped (abort complete)\r\n");
            }
            xhci.cmd_result.param_lo = evt.param_lo;
            xhci.cmd_result.param_hi = evt.param_hi;
            xhci.cmd_result.status   = evt.status;
            xhci.cmd_result.control  = evt.control;
            __asm__ volatile("" ::: "memory");
            xhci.cmd_complete = true;
            break;
        }

        case EVT_TRANSFER:
        {
            u8 evt_slot = EVT_GET_SLOT(evt.control);
            u8 evt_dci  = EVT_GET_EP_DCI(evt.control);

            if (evt_dci == 1)
            {
                /* EP0 control transfer completion -- synchronous wait */
                xhci.xfer_result.param_lo = evt.param_lo;
                xhci.xfer_result.param_hi = evt.param_hi;
                xhci.xfer_result.status   = evt.status;
                xhci.xfer_result.control  = evt.control;
                __asm__ volatile("" ::: "memory");
                xhci.xfer_complete = true;
            }
            else
            {
                /* interrupt/bulk endpoint -- CC dispatch + class driver */
                u32 cc  = EVT_GET_CC(evt.status);
                u16 rem = (u16)EVT_GET_XFER_LEN(evt.status);

                xhci_slot_t *s = (0);
                if (evt_slot >= 1 && evt_slot <= XHCI_MAX_SLOTS)
                {
                    s = &xhci.slots[evt_slot - 1];
                }

                if (!s)
                {
                    break;
                }

                /* CC dispatch -- handle recoverable errors before callback */
                switch (cc)
                {
                case CC_SUCCESS:
                case CC_SHORT_PACKET:
                    /* normal -- deliver to class driver */
                    if (s->xfer_callback)
                    {
                        s->xfer_callback(evt_slot, evt_dci, cc, rem);
                    }
                    /* clear stall counter on success */
                    if (evt_dci < 32)
                    {
                        s->stall_count[evt_dci] = 0;
                    }
                    break;

                case CC_STALL:
                    if (evt_dci < 32)
                    {
                        if (s->stall_count[evt_dci] < 255)
                        {
                            s->stall_count[evt_dci]++;
                        }
                        if (s->stall_count[evt_dci] == 4)
                        {
                            dbg_printf("xHCI: ep %d permanently failed after %d stalls\r\n",
                                       evt_dci, s->stall_count[evt_dci]);
                        }
                        else if (s->stall_count[evt_dci] <= 3)
                        {
                            dbg_printf("xHCI: stall on slot %d ep %d, resetting endpoint\r\n",
                                       evt_slot, evt_dci);
                        }
                    }
                    /* always notify class driver so synchronous waiters (MSC) wake immediately */
                    if (s->xfer_callback)
                    {
                        s->xfer_callback(evt_slot, evt_dci, cc, rem);
                    }
                    break;

                case CC_USB_TRANSACTION_ERR:
                case CC_BABBLE:
                    dbg_printf("xHCI: transfer error cc=%d on slot %d ep %d\r\n",
                               cc, evt_slot, evt_dci);
                    /* deliver to class driver for re-enqueue/retry logic */
                    if (s->xfer_callback)
                    {
                        s->xfer_callback(evt_slot, evt_dci, cc, rem);
                    }
                    break;

                case CC_STOPPED:
                case CC_STOPPED + 1: /* Stopped - Length Invalid */
                    /* expected from Stop Endpoint command -- no callback */
                    break;

                default:
                    dbg_printf("xHCI: unknown cc=0x%X on slot %d ep %d\r\n",
                               cc, evt_slot, evt_dci);
                    if (s->xfer_callback)
                    {
                        s->xfer_callback(evt_slot, evt_dci, cc, rem);
                    }
                    break;
                }
            }
            break;
        }

        case EVT_PORT_STATUS_CHANGE:
        {
            u8 raw_port = (u8)((evt.param_lo >> 24) & 0xFF);
            if (raw_port >= 1 && raw_port <= xhci.max_ports)
            {
                u8 psc_port = raw_port - 1;
                u32 portsc = xhci_portsc_read(psc_port);
                /* clear change bits without clobbering RW1CS PED */
                xhci_portsc_set(psc_port, portsc & XHCI_PORTSC_CHANGE_MASK);

                /* Reset completion is not a new attachment. Only queue
                 * connection changes or a port that lost its enable bit. */
                if (psc_port < 32 && ((portsc & XHCI_PORTSC_CSC) ||
                    ((portsc & XHCI_PORTSC_PEC) && !(portsc & XHCI_PORTSC_PED)
                     && xhci_find_slot_by_port(psc_port) > 0)))
                {
                    xhci.port_change_mask |= (1u << psc_port);
                    xhci.port_change_pending = true;
                    if (xhci_hotplug_task)
                    {
                        task_wake(xhci_hotplug_task);
                    }
                }
            }
            break;
        }

        default:
            dbg_printf("xHCI IRQ: unknown event type=%d\r\n", type);
            break;
        }
    }

    /* advance ERDP -- clear EHB (Event Handler Busy) */
    if (drained > 0)
    {
        u64 new_erdp = (u64)&xhci.evt_ring.trbs[xhci.evt_ring.dequeue];
        new_erdp |= XHCI_ERDP_EHB;
        xhci_ir_write64(XHCI_IR_ERDP, new_erdp);
    }

    return drained;
}

/* ---- T-R1-01: IRQ handler ---- */

static void xhci_irq_handler(registers_t *r)
{
    (void)r;

    u32 sts = xhci_op_read32(XHCI_OP_USBSTS);
    if (!(sts & XHCI_STS_EINT))
    {
        return;     /* not our interrupt (shared IRQ) */
    }

    /* check for Host System Error */
    if (sts & XHCI_STS_HSE)
    {
        dbg_printf("XHCI FATAL: Host System Error!\r\n");
        xhci.state = XHCI_STATE_DEAD;
        xhci.alive = false;
        input_notify_controller_dead();
        return;
    }

    /* Drain loop: acknowledge EINT + IMAN.IP on each pass and stop as soon
     * as the event ring is empty so a coalesced EINT never spins 128 passes. */
    u32 passes = 0;
    u32 total_drained = 0;
    while (passes < 128)
    {
        passes++;
        xhci_op_write32(XHCI_OP_USBSTS, XHCI_STS_EINT);
        xhci_ir_write32(XHCI_IR_IMAN, XHCI_IMAN_IP | XHCI_IMAN_IE);

        u32 drained = xhci_drain_events();
        total_drained += drained;
        if (drained == 0)
        {
            break;
        }
        if (!(xhci_op_read32(XHCI_OP_USBSTS) & XHCI_STS_EINT))
        {
            break;
        }
    }

    /* If EINT fired with an already-drained ring (e.g. raced with xhci_poll),
     * still clear EHB so the controller will continue asserting future IRQs. */
    if (total_drained == 0)
    {
        u64 cur_erdp = (u64)&xhci.evt_ring.trbs[xhci.evt_ring.dequeue];
        xhci_ir_write64(XHCI_IR_ERDP, cur_erdp | XHCI_ERDP_EHB);
    }

    /* EOI handled by idt.c irq_dispatch */
}

/* ---- Polled event ring drain for broken interrupt delivery ----
 *
 * Under QEMU with WHPX, xHCI pin-based interrupts stop firing after init
 * completes.  The xHC still posts events to the event ring, but no IRQ is
 * delivered.  This function is called periodically from task context
 * (compositor_run at ~50Hz) to drain events that the IRQ handler misses.
 *
 * Also called inline from xhci_wait_command / xhci_wait_transfer spin
 * loops so that init-time waits work even without interrupt delivery. */
void xhci_poll(void)
{
    if (!xhci.alive)
    {
        return;
    }
    volatile xhci_trb_t *trb = &xhci.evt_ring.trbs[xhci.evt_ring.dequeue];
    if ((trb->control & TRB_CYCLE) != xhci.evt_ring.cycle)
    {
        return;
    }
    uint64_t flags = cpu_save_cli();
    xhci_drain_events();
    cpu_restore_flags(flags);
}

/* wait for command completion, with timeout.
 * Drains the event ring inline so init works even without IRQ delivery. */
static bool xhci_wait_command(xhci_trb_t *out, u32 timeout_ms)
{
    unsigned long deadline = pit_get_ticks() + (timeout_ms * pit_get_hz()) / 1000;

    while (!xhci.cmd_complete)
    {
        if (pit_get_ticks() >= deadline)
        {
            return false;
        }
        uint64_t flags = cpu_save_cli();
        xhci_drain_events();
        cpu_restore_flags(flags);
        if (xhci.cmd_complete)
        {
            break;
        }
        if (!task_yield())
        {
            __asm__ volatile("pause");
        }
    }

    out->param_lo = xhci.cmd_result.param_lo;
    out->param_hi = xhci.cmd_result.param_hi;
    out->status   = xhci.cmd_result.status;
    out->control  = xhci.cmd_result.control;
    xhci.cmd_submit_tick = 0;
    return true;
}

/* ================================================================
 * T-R0-03: 19-step xHCI controller initialization
 * ================================================================ */

bool xhci_init(void)
{
    memset(&xhci, 0, sizeof(xhci));

    /* ---- Step 1: Find xHCI via PCI ---- */
    dbg_printf("xHCI: searching for controller...\r\n");
    pci_device_t *dev = pci_find_device(0x0C, 0x03, 0x30);
    if (!dev)
    {
        dbg_printf("xHCI: no controller found\r\n");
        return false;
    }
    xhci.pci_dev = dev;
    dbg_printf("xHCI: found at PCI %x:%x.%x\r\n", dev->bus, dev->dev, dev->func);

    /* ---- Step 2: Read BAR0 ---- */
    u64 bar0 = pci_read_bar(dev, 0);
    if (bar0 == 0)
    {
        dbg_printf("xHCI: BAR0 is zero\r\n");
        return false;
    }
    dbg_printf("xHCI: BAR0=%p\r\n", (void *)bar0);

    /* ---- Step 3: Validate BAR0 < 32 GB (CON:C5) ---- */
    if (bar0 >= 0x800000000ULL)
    {
        dbg_printf("xHCI: BAR0 outside 32 GB identity map\r\n");
        return false;
    }
    xhci.mmio_base = (volatile u8 *)(u64)bar0;

    /* ---- Step 4: Enable bus mastering + memory space ---- */
    pci_enable_bus_master(dev);
    dbg_printf("xHCI: bus master enabled\r\n");

    /* ---- Step 5: Read CAPLENGTH, compute base offsets ---- */
    u8 caplength = *(volatile u8 *)xhci.mmio_base;
    xhci.cap_off = 0;
    xhci.op_off  = caplength;
    xhci.db_off  = xhci_cap_read32(XHCI_CAP_DBOFF) & ~0x3u;
    xhci.rt_off  = xhci_cap_read32(XHCI_CAP_RTSOFF) & ~0x1Fu;
    xhci.hci_version = *(volatile u16 *)(xhci.mmio_base + XHCI_CAP_HCIVERSION);
    dbg_printf("xHCI: version=%x caplength=%d op=%x rt=%x db=%x\r\n",
               xhci.hci_version, caplength, xhci.op_off, xhci.rt_off, xhci.db_off);

    /* ---- Step 6: Read HCSPARAMS1 ---- */
    u32 hcs1 = xhci_cap_read32(XHCI_CAP_HCSPARAMS1);
    xhci.max_slots = (u8)(hcs1 & 0xFF);
    xhci.max_ports = (u8)((hcs1 >> 24) & 0xFF);
    dbg_printf("xHCI: max_slots=%d max_ports=%d\r\n", xhci.max_slots, xhci.max_ports);

    /* ---- Step 7: Read HCSPARAMS2 (scratchpad count) ---- */
    u32 hcs2 = xhci_cap_read32(XHCI_CAP_HCSPARAMS2);
    u32 scratch_hi = (hcs2 >> 21) & 0x1F;
    u32 scratch_lo = (hcs2 >> 27) & 0x1F;
    xhci.max_scratchpad = (scratch_hi << 5) | scratch_lo;
    dbg_printf("xHCI: scratchpad_bufs=%d\r\n", xhci.max_scratchpad);

    /* ---- Step 8: Read HCCPARAMS1 (context size + xECP) ---- */
    u32 hcc1 = xhci_cap_read32(XHCI_CAP_HCCPARAMS1);
    xhci.context_size = (hcc1 & (1u << 2)) ? 64 : 32;
    dbg_printf("xHCI: context_size=%d\r\n", xhci.context_size);

    /* ---- Step 8b: BIOS-to-OS xHCI ownership handoff (USBLEGSUP) ---- */
    {
        u32 xecp_off = ((hcc1 >> 16) & 0xFFFFu) << 2;
        while (xecp_off != 0)
        {
            u32 cap = *(volatile u32 *)(xhci.mmio_base + xecp_off);
            u8 cap_id = (u8)(cap & 0xFFu);
            if (cap_id == 1u)
            {
                if (cap & (1u << 16))
                {
                    dbg_printf("xHCI: requesting BIOS-to-OS handoff...\r\n");
                    *(volatile u32 *)(xhci.mmio_base + xecp_off) = cap | (1u << 24);
                    unsigned long deadline = pit_get_ticks() + pit_get_hz();
                    while ((*(volatile u32 *)(xhci.mmio_base + xecp_off) & (1u << 16)) &&
                           pit_get_ticks() < deadline)
                    {
                        __asm__ volatile("pause");
                    }
                    if (*(volatile u32 *)(xhci.mmio_base + xecp_off) & (1u << 16))
                    {
                        dbg_printf("xHCI: BIOS handoff timeout (forcing)\r\n");
                    }
                    else
                    {
                        dbg_printf("xHCI: BIOS handoff complete\r\n");
                    }
                }
                /* Disable legacy BIOS SMI enables in USBLEGCTLSTS */
                *(volatile u32 *)(xhci.mmio_base + xecp_off + 4u) = 0;
                break;
            }
            u8 next = (u8)((cap >> 8) & 0xFFu);
            if (next == 0)
            {
                break;
            }
            xecp_off += ((u32)next) << 2;
        }
    }

    /* ---- Step 9: Wait for CNR == 0 (controller ready) ---- */
    {
        unsigned long deadline = pit_get_ticks() + pit_get_hz(); /* 1 second */
        while (xhci_op_read32(XHCI_OP_USBSTS) & XHCI_STS_CNR)
        {
            if (pit_get_ticks() >= deadline)
            {
                dbg_printf("xHCI: timeout waiting for CNR clear\r\n");
                return false;
            }
            __asm__ volatile("pause");
        }
    }
    dbg_printf("xHCI: controller ready\r\n");

    /* ---- Step 10: Halt + Reset ---- */
    /* halt: clear RS, wait for HCH */
    {
        u32 cmd = xhci_op_read32(XHCI_OP_USBCMD);
        cmd &= ~XHCI_CMD_RS;
        xhci_op_write32(XHCI_OP_USBCMD, cmd);

        unsigned long deadline = pit_get_ticks() + pit_get_hz() / 10; /* 100ms */
        while (!(xhci_op_read32(XHCI_OP_USBSTS) & XHCI_STS_HCH))
        {
            if (pit_get_ticks() >= deadline)
            {
                dbg_printf("xHCI: halt timeout\r\n");
                return false;
            }
            __asm__ volatile("pause");
        }
    }
    dbg_printf("xHCI: halted\r\n");

    /* reset: set HCRST, wait for HCRST=0 and CNR=0 */
    {
        xhci_op_write32(XHCI_OP_USBCMD, XHCI_CMD_HCRST);

        unsigned long deadline = pit_get_ticks() + pit_get_hz(); /* 1 second */
        while (xhci_op_read32(XHCI_OP_USBCMD) & XHCI_CMD_HCRST)
        {
            if (pit_get_ticks() >= deadline)
            {
                dbg_printf("xHCI: reset timeout (HCRST stuck)\r\n");
                return false;
            }
            __asm__ volatile("pause");
        }
        while (xhci_op_read32(XHCI_OP_USBSTS) & XHCI_STS_CNR)
        {
            if (pit_get_ticks() >= deadline)
            {
                dbg_printf("xHCI: reset timeout (CNR stuck)\r\n");
                return false;
            }
            __asm__ volatile("pause");
        }
    }
    dbg_printf("xHCI: reset complete\r\n");

    /* ---- Step 11: Set CONFIG.MaxSlotsEn ---- */
    u8 max_slots_en = xhci.max_slots;
    if (max_slots_en > XHCI_MAX_SLOTS)
    {
        max_slots_en = XHCI_MAX_SLOTS;
    }
    xhci.max_slots = max_slots_en;
    xhci_op_write32(XHCI_OP_CONFIG, max_slots_en);
    dbg_printf("xHCI: MaxSlotsEn=%d\r\n", max_slots_en);

    /* ---- Step 12: Allocate DCBAA ---- */
    /* (MaxSlotsEn + 1) * 8 bytes, fits in one page */
    xhci.dcbaa = (volatile u64 *)xhci_dma_alloc(1);
    if (!xhci.dcbaa)
    {
        dbg_printf("xHCI: DCBAA alloc failed\r\n");
        return false;
    }
    xhci_op_write64(XHCI_OP_DCBAAP, (u64)xhci.dcbaa);
    dbg_printf("xHCI: DCBAA at %p\r\n", (void *)xhci.dcbaa);

    /* ---- Step 13: Allocate scratchpad buffers (if needed) ---- */
    if (xhci.max_scratchpad > 0)
    {
        /* allocate pointer array */
        xhci.scratchpad_array = (volatile u64 *)xhci_dma_alloc(1);
        if (!xhci.scratchpad_array)
        {
            dbg_printf("xHCI: scratchpad array alloc failed\r\n");
            return false;
        }

        /* allocate each scratchpad page */
        for (u32 i = 0; i < xhci.max_scratchpad; i++)
        {
            void *page = xhci_dma_alloc(1);
            if (!page)
            {
                dbg_printf("xHCI: scratchpad page %d alloc failed\r\n", i);
                return false;
            }
            xhci.scratchpad_array[i] = (u64)page;
        }

        xhci.dcbaa[0] = (u64)xhci.scratchpad_array;
        dbg_printf("xHCI: %d scratchpad buffers allocated\r\n", xhci.max_scratchpad);
    }

    /* ---- Step 14: Allocate Command Ring ---- */
    /* CMD_RING_SIZE TRBs + 1 Link TRB = (CMD_RING_SIZE+1)*16 bytes */
    {
        volatile xhci_trb_t *cmd_trbs = (volatile xhci_trb_t *)xhci_dma_alloc(1);
        if (!cmd_trbs)
        {
            dbg_printf("xHCI: cmd ring alloc failed\r\n");
            return false;
        }
        ring_init(&xhci.cmd_ring, cmd_trbs, CMD_RING_SIZE);

        /* write CRCR: ring base | RCS=1 */
        u64 crcr_val = (u64)cmd_trbs | 1;  /* RCS = 1 */
        xhci_op_write64(XHCI_OP_CRCR, crcr_val);
        dbg_printf("xHCI: cmd_ring at %p\r\n", (void *)cmd_trbs);
    }

    /* ---- Step 15: Allocate Event Ring ---- */
    {
        volatile xhci_trb_t *evt_trbs = (volatile xhci_trb_t *)xhci_dma_alloc(1);
        if (!evt_trbs)
        {
            dbg_printf("xHCI: evt ring alloc failed\r\n");
            return false;
        }
        ring_init(&xhci.evt_ring, evt_trbs, EVT_RING_SIZE);
        dbg_printf("xHCI: evt_ring at %p\r\n", (void *)evt_trbs);
    }

    /* ---- Step 16: Set up ERST (1 segment) ---- */
    {
        xhci.erst = (volatile xhci_erst_entry_t *)xhci_dma_alloc(1);
        if (!xhci.erst)
        {
            dbg_printf("xHCI: ERST alloc failed\r\n");
            return false;
        }

        xhci.erst[0].ring_base = (u64)xhci.evt_ring.trbs;
        xhci.erst[0].ring_size = EVT_RING_SIZE;
        xhci.erst[0].rsvd      = 0;

        /* set ERSTSZ first, then ERSTBA */
        xhci_ir_write32(XHCI_IR_ERSTSZ, 1);
        xhci_ir_write64(XHCI_IR_ERSTBA, (u64)xhci.erst);
        dbg_printf("xHCI: ERST at %p (1 segment, %d TRBs)\r\n",
                   (void *)xhci.erst, EVT_RING_SIZE);
    }

    /* ---- Step 17: Set ERDP to start of event ring ---- */
    xhci_ir_write64(XHCI_IR_ERDP, (u64)xhci.evt_ring.trbs);

    /* ---- Step 18: Enable interrupts ---- */
    {
        /* disable interrupt moderation -- immediate delivery */
        xhci_ir_write32(XHCI_IR_IMOD, 0);

        u32 iman = xhci_ir_read32(XHCI_IR_IMAN);
        iman |= XHCI_IMAN_IE;
        xhci_ir_write32(XHCI_IR_IMAN, iman);

        u32 cmd = xhci_op_read32(XHCI_OP_USBCMD);
        cmd |= XHCI_CMD_INTE;
        xhci_op_write32(XHCI_OP_USBCMD, cmd);

        dbg_printf("xHCI: interrupts enabled (IMOD=0)\r\n");
    }

    /* ---- Step 19: Start controller ---- */
    {
        u32 cmd = xhci_op_read32(XHCI_OP_USBCMD);
        cmd |= XHCI_CMD_RS;
        xhci_op_write32(XHCI_OP_USBCMD, cmd);

        unsigned long deadline = pit_get_ticks() + pit_get_hz() / 10; /* 100ms */
        while (xhci_op_read32(XHCI_OP_USBSTS) & XHCI_STS_HCH)
        {
            if (pit_get_ticks() >= deadline)
            {
                dbg_printf("xHCI: start timeout (HCH stuck)\r\n");
                return false;
            }
            __asm__ volatile("pause");
        }
    }
    dbg_printf("xHCI: controller started\r\n");

    /* ---- Install IRQ handler ---- */
    {
        u8 irq = dev->irq_line;
        dbg_printf("xHCI: installing IRQ handler on IRQ %d\r\n", irq);
        irq_install_and_unmask(irq, xhci_irq_handler);
    }

    /* ---- Power on all ports ---- */
    for (u8 p = 0; p < xhci.max_ports && p < XHCI_MAX_PORTS; p++)
    {
        u32 portsc = xhci_portsc_read(p);
        dbg_printf("xHCI: port %d PORTSC=%x\r\n", p, portsc);

        if (!(portsc & XHCI_PORTSC_PP))
        {
            xhci_portsc_set(p, XHCI_PORTSC_PP);
            dbg_printf("xHCI: port %d powered on\r\n", p);
        }
    }

    xhci.alive = true;
    xhci.state = XHCI_STATE_RUNNING;

    /* ---- T-R0-04: NOOP TRB proof (via interrupt-driven path) ---- */
    dbg_printf("xHCI: posting NOOP command\r\n");
    xhci_post_command(0, 0, 0, TRB_TYPE(TRB_NOOP_CMD));
    dbg_printf("xHCI: doorbell 0 rung\r\n");

    xhci_trb_t evt;
    if (xhci_wait_command(&evt, 5000))
    {
        u32 type = TRB_GET_TYPE(evt.control);
        u32 code = EVT_GET_CC(evt.status);
        u32 slot = EVT_GET_SLOT(evt.control);
        dbg_printf("xHCI: event ring: type=%d code=%d slot=%d\r\n", type, code, slot);

        if (type == EVT_CMD_COMPLETION && code == CC_SUCCESS)
        {
            dbg_printf("xHCI: NOOP completed successfully (code=%d)\r\n", code);
        }
        else
        {
            dbg_printf("xHCI: NOOP failed -- type=%d code=%d\r\n", type, code);
        }
    }
    else
    {
        dbg_printf("xHCI: command timeout (NOOP)\r\n");
    }

    dbg_printf("xHCI: init complete\r\n");
    return true;
}

/* ---- public API stubs (implemented in later prompts) ---- */

u8 xhci_port_count(void)
{
    return xhci.max_ports;
}

u32 xhci_port_status(u8 port)
{
    if (port >= xhci.max_ports)
    {
        return 0;
    }
    return xhci_portsc_read(port);
}

u8 xhci_port_speed(u8 port)
{
    u32 portsc = xhci_port_status(port);
    return (u8)((portsc & XHCI_PORTSC_SPEED_MASK) >> XHCI_PORTSC_SPEED_SHIFT);
}

bool xhci_port_reset(u8 port)
{
    if (port >= xhci.max_ports)
    {
        return false;
    }

    u32 init_sc = xhci_portsc_read(port);
    u8 init_spd = (u8)((init_sc & XHCI_PORTSC_SPEED_MASK) >> XHCI_PORTSC_SPEED_SHIFT);
    if (init_spd >= XHCI_SPEED_SUPER && (init_sc & XHCI_PORTSC_CCS) && (init_sc & XHCI_PORTSC_PED))
    {
        /* SuperSpeed port already trained to U0; clear any change flags. */
        xhci_portsc_set(port, XHCI_PORTSC_CHANGE_MASK);
        return true;
    }

    /* clear stale change bits, then initiate Port Reset (500ms timeout) */
    xhci_portsc_set(port, XHCI_PORTSC_CHANGE_MASK);
    xhci_portsc_set(port, XHCI_PORTSC_PR);

    unsigned long deadline = pit_get_ticks() + pit_get_hz() / 2;
    for (;;)
    {
        u32 sc = xhci_portsc_read(port);
        if ((sc & (XHCI_PORTSC_PRC | XHCI_PORTSC_WRC)) ||
            ((sc & XHCI_PORTSC_PED) && !(sc & XHCI_PORTSC_PR)))
        {
            break;
        }
        if (pit_get_ticks() >= deadline)
        {
            if (init_spd >= XHCI_SPEED_SUPER)
            {
                /* Retry with Warm Port Reset for SuperSpeed ports */
                xhci_portsc_set(port, XHCI_PORTSC_WPR);
                unsigned long wdeadline = pit_get_ticks() + pit_get_hz() / 2;
                for (;;)
                {
                    u32 wsc = xhci_portsc_read(port);
                    if ((wsc & (XHCI_PORTSC_PRC | XHCI_PORTSC_WRC)) ||
                        ((wsc & XHCI_PORTSC_PED) && !(wsc & XHCI_PORTSC_PR)))
                    {
                        break;
                    }
                    if (pit_get_ticks() >= wdeadline)
                    {
                        break;
                    }
                    if (!task_yield())
                    {
                        __asm__ volatile("pause");
                    }
                }
            }
            break;
        }
        if (!task_yield())
        {
            __asm__ volatile("pause");
        }
    }

    /* clear PRC/WRC/CSC/etc. by writing 1 */
    xhci_portsc_set(port, XHCI_PORTSC_CHANGE_MASK);

    /* verify port is enabled after reset */
    if (!(xhci_portsc_read(port) & XHCI_PORTSC_PED))
    {
        dbg_printf("xHCI: port %d not enabled after reset (PORTSC=%x)\r\n",
                   port, xhci_portsc_read(port));
        return false;
    }

    return true;
}

/* ---- T-R1-02: Port scan ---- */

static const char *xhci_speed_str(u8 speed)
{
    switch (speed)
    {
    case XHCI_SPEED_FULL:  return "Full";
    case XHCI_SPEED_LOW:   return "Low";
    case XHCI_SPEED_HIGH:  return "High";
    case XHCI_SPEED_SUPER: return "Super";
    default:               return "Unknown";
    }
}

void xhci_port_scan(void)
{
    bool any = false;
    u8 n = xhci.max_ports;
    if (n > XHCI_MAX_PORTS)
    {
        n = XHCI_MAX_PORTS;
    }

    for (u8 p = 0; p < n; p++)
    {
        u32 portsc = xhci_portsc_read(p);
        u32 ccs = (portsc & XHCI_PORTSC_CCS) ? 1 : 0;
        u32 ped = (portsc & XHCI_PORTSC_PED) ? 1 : 0;
        u32 spd = (portsc & XHCI_PORTSC_SPEED_MASK) >> XHCI_PORTSC_SPEED_SHIFT;
        dbg_printf("xHCI: port %d: CCS=%d PED=%d speed=%d\r\n", p, ccs, ped, spd);

        if (ccs)
        {
            any = true;
            dbg_printf("xHCI: port %d: device connected, resetting...\r\n", p);
            if (xhci_port_reset(p))
            {
                u8 speed = xhci_port_speed(p);
                dbg_printf("xHCI: port %d: reset complete, speed=%s\r\n",
                           p, xhci_speed_str(speed));
            }
        }
    }

    if (!any)
    {
        dbg_printf("xHCI: no devices connected on any port\r\n");
    }
}

/* ---- T-R1-03: Slot management ---- */

static void xhci_disable_slot(u8 slot_id)
{
    xhci_post_command(0, 0, 0, TRB_TYPE(TRB_DISABLE_SLOT) | ((u32)slot_id << 24));

    xhci_trb_t evt;
    if (xhci_wait_command(&evt, 2000))
    {
        u32 code = EVT_GET_CC(evt.status);
        if (code != CC_SUCCESS)
        {
            dbg_printf("USB: disable slot %d failed, code=%d\r\n", slot_id, code);
        }
    }

    xhci.dcbaa[slot_id] = 0;

    if (slot_id > 0 && slot_id <= XHCI_MAX_SLOTS)
    {
        xhci.slots[slot_id - 1].active = 0;
    }
}

static void xhci_release_slot_unlocked(u8 slot_id)
{
    if (!xhci.alive || slot_id == 0 || slot_id > xhci.max_slots || slot_id > XHCI_MAX_SLOTS)
    {
        return;
    }

    xhci_slot_t *s = &xhci.slots[slot_id - 1];

    /* stop all active endpoints (skip EP0=DCI1, start at DCI2) */
    for (u8 dci = 2; dci < 32; dci++)
    {
        if (s->transfer_rings[dci - 2])
        {
            xhci_post_command(0, 0, 0,
                TRB_TYPE(TRB_STOP_EP) | ((u32)slot_id << 24) | ((u32)dci << 16));
            xhci_trb_t evt;
            xhci_wait_command(&evt, 500);
        }
    }

    /* disable slot on the controller */
    xhci_disable_slot(slot_id);

    /* free DMA transfer rings */
    for (u8 dci = 2; dci < 32; dci++)
    {
        if (s->transfer_rings[dci - 2])
        {
            pmm_free((void *)s->transfer_rings[dci - 2]->trbs);
            pmm_free((void *)s->transfer_rings[dci - 2]);
            s->transfer_rings[dci - 2] = (0);
        }
    }

    /* free device context and input context */
    if (s->output_ctx)
    {
        pmm_free(s->output_ctx);
        s->output_ctx = (0);
    }
    if (s->input_ctx)
    {
        pmm_free(s->input_ctx);
        s->input_ctx = (0);
    }

    /* free EP0 ring */
    if (s->ep0_ring.trbs)
    {
        pmm_free((void *)s->ep0_ring.trbs);
        memset(&s->ep0_ring, 0, sizeof(xhci_ring_t));
    }

    s->xfer_callback = (0);
    s->active = 0;
    s->slot_id = 0;
    s->port = 0;
    s->speed = 0;
    s->reset_ep_mask = 0;
    memset(s->stall_count, 0, sizeof(s->stall_count));
}

void xhci_release_slot(u8 slot_id)
{
    xhci_op_lock();
    xhci_release_slot_unlocked(slot_id);
    xhci_op_unlock();
}

i32 xhci_enable_slot(void)
{
    if (!xhci.alive)
    {
        return -1;
    }

    xhci_op_lock();
    xhci_post_command(0, 0, 0, TRB_TYPE(TRB_ENABLE_SLOT));

    xhci_trb_t evt;
    if (!xhci_wait_command(&evt, 2000))
    {
        xhci_op_unlock();
        dbg_printf("USB: enable slot timeout\r\n");
        return -1;
    }

    u32 code = EVT_GET_CC(evt.status);
    if (code != CC_SUCCESS)
    {
        xhci_op_unlock();
        dbg_printf("USB: enable slot failed, code=%d\r\n", code);
        return -1;
    }

    i32 slot_id = (i32)EVT_GET_SLOT(evt.control);
    dbg_printf("USB: enable slot -> slot_id=%d\r\n", slot_id);

    if (slot_id < 1 || slot_id > (i32)xhci.max_slots || slot_id > XHCI_MAX_SLOTS)
    {
        xhci_op_unlock();
        dbg_printf("USB: invalid slot_id=%d\r\n", slot_id);
        return -1;
    }

    xhci_op_unlock();
    return slot_id;
}

bool xhci_address_device(u8 slot_id, u8 port, u8 speed)
{
    if (!xhci.alive || slot_id == 0 || slot_id > xhci.max_slots || slot_id > XHCI_MAX_SLOTS)
    {
        return false;
    }

    xhci_op_lock();
    xhci_slot_t *slot = &xhci.slots[slot_id - 1];
    memset(slot, 0, sizeof(*slot));
    u32 cs = xhci.context_size;
    u32 cdw = cs / sizeof(u32);

    /* allocate Output Device Context */
    void *output_ctx = xhci_dma_alloc(1);
    if (!output_ctx)
    {
        dbg_printf("USB: output ctx alloc failed for slot %d\r\n", slot_id);
        xhci_release_slot_unlocked(slot_id);
        xhci_op_unlock();
        return false;
    }
    slot->output_ctx = output_ctx;

    /* allocate Input Context */
    void *input_ctx = xhci_dma_alloc(1);
    if (!input_ctx)
    {
        dbg_printf("USB: input ctx alloc failed for slot %d\r\n", slot_id);
        xhci_release_slot_unlocked(slot_id);
        xhci_op_unlock();
        return false;
    }
    slot->input_ctx = input_ctx;

    /* allocate EP0 transfer ring */
    volatile xhci_trb_t *ep0_trbs = (volatile xhci_trb_t *)xhci_dma_alloc(1);
    if (!ep0_trbs)
    {
        dbg_printf("USB: EP0 ring alloc failed for slot %d\r\n", slot_id);
        xhci_release_slot_unlocked(slot_id);
        xhci_op_unlock();
        return false;
    }

    ring_init(&slot->ep0_ring, ep0_trbs, CMD_RING_SIZE);

    /* initialize Input Context */
    volatile u32 *ctx = (volatile u32 *)input_ctx;

    /* Input Control Context (offset 0): Add Slot + EP0 */
    ctx[1] = 0x3;

    /* Slot Context (offset 1 * cdw) */
    u32 max_pkt = (speed == XHCI_SPEED_LOW) ? 8 : (speed >= XHCI_SPEED_SUPER ? 512 : 64);
    ctx[cdw + 0] = ((u32)1 << 27) | ((u32)speed << 20);
    ctx[cdw + 1] = ((u32)(port + 1) << 16);

    /* EP0 Context (offset 2 * cdw) */
    u64 tr_ptr = (u64)ep0_trbs;
    ctx[2 * cdw + 1] = ((u32)max_pkt << 16) | (4u << 3) | (3u << 1);
    ctx[2 * cdw + 2] = ((u32)(tr_ptr & ~0xFULL)) | 1u;
    ctx[2 * cdw + 3] = (u32)(tr_ptr >> 32);
    ctx[2 * cdw + 4] = 8;

    /* set DCBAA entry */
    xhci.dcbaa[slot_id] = (u64)output_ctx;

    /* store state */
    slot->slot_id = slot_id;
    slot->port    = port;
    slot->speed   = speed;

    /* post Address Device command (BSR=0) */
    dbg_printf("USB: address device slot=%d port=%d speed=%d\r\n", slot_id, port, speed);
    xhci_post_command(
        (u32)(u64)input_ctx,
        (u32)((u64)input_ctx >> 32),
        0,
        TRB_TYPE(TRB_ADDRESS_DEVICE) | ((u32)slot_id << 24)
    );

    xhci_trb_t evt;
    if (!xhci_wait_command(&evt, 2000))
    {
        dbg_printf("USB: address device timeout for slot %d\r\n", slot_id);
        xhci_release_slot_unlocked(slot_id);
        xhci_op_unlock();
        return false;
    }

    u32 code = EVT_GET_CC(evt.status);
    if (code != CC_SUCCESS)
    {
        dbg_printf("USB: address device failed, slot=%d code=%d\r\n", slot_id, code);
        xhci_release_slot_unlocked(slot_id);
        xhci_op_unlock();
        return false;
    }

    slot->active = 1;
    xhci_op_unlock();
    dbg_printf("USB: device addressed successfully at slot %d\r\n", slot_id);
    return true;
}

/* ---- T-R1-04: Control transfer ---- */

static bool xhci_wait_transfer_impl(xhci_trb_t *out, u32 timeout_ms)
{
    unsigned long deadline = pit_get_ticks() + (timeout_ms * pit_get_hz()) / 1000;

    while (!xhci.xfer_complete)
    {
        if (pit_get_ticks() >= deadline)
        {
            return false;
        }
        uint64_t flags = cpu_save_cli();
        xhci_drain_events();
        cpu_restore_flags(flags);
        if (xhci.xfer_complete)
        {
            break;
        }
        if (!task_yield())
        {
            __asm__ volatile("pause");
        }
    }

    out->param_lo = xhci.xfer_result.param_lo;
    out->param_hi = xhci.xfer_result.param_hi;
    out->status   = xhci.xfer_result.status;
    out->control  = xhci.xfer_result.control;
    return true;
}

bool xhci_wait_transfer(xhci_trb_t *out, u32 timeout_ms)
{
    return xhci_wait_transfer_impl(out, timeout_ms);
}

bool xhci_control_transfer(u8 slot_id, void *setup, void *data, u16 len)
{
    if (!xhci.alive || slot_id == 0 || slot_id > xhci.max_slots || slot_id > XHCI_MAX_SLOTS)
    {
        return false;
    }

    xhci_op_lock();
    xhci_slot_t *slot = &xhci.slots[slot_id - 1];
    usb_setup_packet_t *pkt = (usb_setup_packet_t *)setup;

    /* determine transfer direction from bmRequestType bit 7 */
    bool dir_in = (pkt->bmRequestType & 0x80) != 0;
    bool has_data = (len > 0 && data != (0));

    /* reset transfer completion flag */
    xhci.xfer_complete = false;

    /* Setup Stage TRB (type 2): 8-byte setup packet as immediate data */
    u32 *sp = (u32 *)setup;
    u32 trt = TRB_TRT_NO_DATA;
    if (has_data)
    {
        trt = dir_in ? TRB_TRT_IN : TRB_TRT_OUT;
    }
    ring_enqueue(&slot->ep0_ring,
                 sp[0], sp[1],
                 8,     /* transfer length = 8 (setup packet) */
                 TRB_TYPE(TRB_SETUP) | TRB_IDT | trt);

    /* Data Stage TRB (type 3) -- if data phase present */
    if (has_data)
    {
        u32 dir_bit = dir_in ? TRB_DIR_IN : 0;
        ring_enqueue(&slot->ep0_ring,
                     (u32)(u64)data,
                     (u32)((u64)data >> 32),
                     len,
                     TRB_TYPE(TRB_DATA) | dir_bit);
    }

    /* Status Stage TRB (type 4): direction opposite to data, IOC=1 */
    u32 status_dir = 0;
    if (!has_data || !dir_in)
    {
        status_dir = TRB_DIR_IN;  /* status IN when no data or OUT data */
    }
    ring_enqueue(&slot->ep0_ring,
                 0, 0, 0,
                 TRB_TYPE(TRB_STATUS) | TRB_IOC | status_dir);

    /* ring doorbell for slot, EP0 (DCI=1) */
    xhci_db_write(slot_id, 1);

    /* wait for transfer event */
    xhci_trb_t evt;
    if (!xhci_wait_transfer_impl(&evt, 5000))
    {
        xhci_op_unlock();
        dbg_printf("USB: control transfer timeout slot=%d\r\n", slot_id);
        return false;
    }

    u32 cc = EVT_GET_CC(evt.status);
    if (cc == CC_STALL && slot->output_ctx)
    {
        /* Optional class requests (GET_MAX_LUN, SET_IDLE, SET_PROTOCOL) may STALL.
         * If the controller halted EP0, reset EP0 and advance TR Dequeue so EP0 stays usable. */
        u32 cdw = xhci.context_size / sizeof(u32);
        volatile u32 *out_ep0 = (volatile u32 *)slot->output_ctx + cdw; /* Slot=0, EP0=1 */
        if ((out_ep0[0] & 0x7u) == 2u) /* EP State == Halted */
        {
            xhci_trb_t revt;
            xhci_post_command(0, 0, 0,
                TRB_TYPE(TRB_RESET_EP) | ((u32)slot_id << 24) | (1u << 16));
            (void)xhci_wait_command(&revt, 1000);

            u64 deq = (u64)&slot->ep0_ring.trbs[slot->ep0_ring.enqueue] |
                      (u64)(slot->ep0_ring.cycle & 1u);
            xhci_post_command((u32)deq, (u32)(deq >> 32), 0,
                TRB_TYPE(TRB_SET_TR_DEQUEUE) | ((u32)slot_id << 24) | (1u << 16));
            (void)xhci_wait_command(&revt, 1000);
        }
    }

    xhci_op_unlock();
    if (cc != CC_SUCCESS && cc != CC_SHORT_PACKET)
    {
        dbg_printf("USB: control transfer failed slot=%d cc=%d\r\n", slot_id, cc);
        return false;
    }

    return true;
}

bool xhci_evaluate_ep0(u8 slot_id, u16 max_packet)
{
    if (!xhci.alive || slot_id == 0 || slot_id > xhci.max_slots ||
        slot_id > XHCI_MAX_SLOTS || max_packet == 0)
    {
        return false;
    }

    void *input_ctx = xhci_dma_alloc(1);
    if (!input_ctx)
    {
        return false;
    }

    u32 cdw = xhci.context_size / sizeof(u32);
    volatile u32 *ctx = (volatile u32 *)input_ctx;
    ctx[1] = (1u << 1); /* Add EP0 Context only */
    ctx[2 * cdw + 1] = ((u32)max_packet << 16) | (4u << 3) | (3u << 1);

    xhci_op_lock();
    xhci_post_command(
        (u32)(u64)input_ctx,
        (u32)((u64)input_ctx >> 32),
        0,
        TRB_TYPE(TRB_EVALUATE_CTX) | ((u32)slot_id << 24)
    );

    xhci_trb_t evt;
    bool ok = xhci_wait_command(&evt, 2000) && (EVT_GET_CC(evt.status) == CC_SUCCESS);
    xhci_op_unlock();
    pmm_free(input_ctx);
    if (!ok)
    {
        dbg_printf("USB: evaluate EP0 ctx failed slot=%d maxpkt=%d\r\n",
                   slot_id, max_packet);
    }
    return ok;
}

bool xhci_reset_endpoint(u8 slot_id, u8 dci)
{
    if (!xhci.alive || slot_id == 0 || slot_id > xhci.max_slots ||
        slot_id > XHCI_MAX_SLOTS || dci < 1 || dci > 31)
    {
        return false;
    }

    xhci_op_lock();
    xhci_slot_t *slot = &xhci.slots[slot_id - 1];
    if (!slot->active)
    {
        xhci_op_unlock();
        return false;
    }
    xhci_ring_t *ring = (dci == 1) ? &slot->ep0_ring : slot->transfer_rings[dci - 2];
    if (!ring || !ring->trbs)
    {
        xhci_op_unlock();
        return false;
    }
    xhci_trb_t evt;
    xhci_post_command(0, 0, 0,
        TRB_TYPE(TRB_RESET_EP) | ((u32)slot_id << 24) | ((u32)dci << 16));
    if (!xhci_wait_command(&evt, 1000))
    {
        xhci_op_unlock();
        return false;
    }

    u64 deq = (u64)&ring->trbs[ring->enqueue] | (u64)(ring->cycle & 1u);
    xhci_post_command((u32)deq, (u32)(deq >> 32), 0,
        TRB_TYPE(TRB_SET_TR_DEQUEUE) | ((u32)slot_id << 24) | ((u32)dci << 16));
    bool ok = xhci_wait_command(&evt, 1000) && (EVT_GET_CC(evt.status) == CC_SUCCESS);
    xhci_op_unlock();
    return ok;
}

void xhci_schedule_ep_reset(u8 slot_id, u8 dci)
{
    if (slot_id < 1 || slot_id > XHCI_MAX_SLOTS || dci < 2 || dci > 31)
    {
        return;
    }
    uint64_t flags = cpu_save_cli();
    if (xhci.slots[slot_id - 1].stall_count[dci] > 3)
    {
        cpu_restore_flags(flags);
        return;
    }
    xhci.slots[slot_id - 1].reset_ep_mask |= (1u << dci);
    xhci.ep_reset_pending = true;
    if (xhci_hotplug_task)
    {
        task_wake(xhci_hotplug_task);
    }
    cpu_restore_flags(flags);
}

bool xhci_take_ep_reset(u8 *slot_id, u8 *dci)
{
    uint64_t flags = cpu_save_cli();
    if (!xhci.ep_reset_pending)
    {
        cpu_restore_flags(flags);
        return false;
    }
    for (u8 i = 0; i < XHCI_MAX_SLOTS; i++)
    {
        u32 m = xhci.slots[i].reset_ep_mask;
        if (m != 0)
        {
            for (u8 ep = 2; ep < 32; ep++)
            {
                if (m & (1u << ep))
                {
                    xhci.slots[i].reset_ep_mask &= ~(1u << ep);
                    *slot_id = i + 1;
                    *dci = ep;
                    cpu_restore_flags(flags);
                    return true;
                }
            }
        }
    }
    xhci.ep_reset_pending = false;
    cpu_restore_flags(flags);
    return false;
}

/* ---- T-R1-04: Configure Endpoint command ---- */

bool xhci_configure_endpoint(u8 slot_id, void *input_ctx)
{
    if (!xhci.alive || slot_id == 0 || slot_id > xhci.max_slots || slot_id > XHCI_MAX_SLOTS)
    {
        return false;
    }

    xhci_op_lock();
    xhci_post_command(
        (u32)(u64)input_ctx,
        (u32)((u64)input_ctx >> 32),
        0,
        TRB_TYPE(TRB_CONFIGURE_EP) | ((u32)slot_id << 24)
    );

    xhci_trb_t evt;
    if (!xhci_wait_command(&evt, 5000))
    {
        xhci_op_unlock();
        dbg_printf("USB: configure endpoint timeout slot=%d\r\n", slot_id);
        return false;
    }

    xhci_op_unlock();
    u32 cc = EVT_GET_CC(evt.status);
    if (cc != CC_SUCCESS)
    {
        dbg_printf("USB: configure endpoint failed slot=%d cc=%d\r\n", slot_id, cc);
        return false;
    }

    return true;
}

/* ---- T-R1-06: Transfer ring enqueue + doorbell ---- */

void xhci_enqueue_transfer(u8 slot_id, u8 ep_index, void *buf, u16 len)
{
    if (!xhci.alive)
    {
        dbg_printf("USB: enqueue_transfer REJECTED -- controller dead\r\n");
        return;
    }
    if (slot_id == 0 || slot_id > xhci.max_slots)
    {
        dbg_printf("USB: enqueue_transfer REJECTED -- bad slot=%d\r\n", slot_id);
        return;
    }

    xhci_slot_t *slot = &xhci.slots[slot_id - 1];

    /* ep_index is the DCI; transfer_rings[0] is DCI 2, [1] is DCI 3, etc. */
    u8 ring_idx = ep_index - 2;
    if (ring_idx >= 31 || !slot->transfer_rings[ring_idx])
    {
        dbg_printf("USB: no transfer ring for slot=%d dci=%d\r\n", slot_id, ep_index);
        return;
    }

    xhci_ring_t *ring = slot->transfer_rings[ring_idx];
    ring_enqueue(ring,
                 (u32)(u64)buf,
                 (u32)((u64)buf >> 32),
                 len,
                 TRB_TYPE(TRB_NORMAL) | TRB_IOC);

    /* ring doorbell */
    xhci_db_write(slot_id, ep_index);
}

void xhci_ring_doorbell(u8 slot_id, u8 ep_index)
{
    xhci_db_write(slot_id, ep_index);
}

void xhci_set_transfer_callback(u8 slot_id, xhci_xfer_cb_t cb)
{
    if (slot_id >= 1 && slot_id <= XHCI_MAX_SLOTS)
    {
        xhci.slots[slot_id - 1].xfer_callback = cb;
    }
}

void xhci_install_transfer_ring(u8 slot_id, u8 dci, xhci_ring_t *ring)
{
    if (slot_id < 1 || slot_id > XHCI_MAX_SLOTS || dci < 2 || dci > 31)
    {
        return;
    }
    xhci.slots[slot_id - 1].transfer_rings[dci - 2] = ring;
}

u32 xhci_context_size(void)
{
    return xhci.context_size;
}

/* ---- T-R2-01: Timeout detection ---- */

void xhci_check_timeouts(void)
{
    if (!xhci.alive || xhci.state != XHCI_STATE_RUNNING)
    {
        return;
    }

    unsigned long now = pit_get_ticks();
    unsigned long hz  = pit_get_hz();
    unsigned long threshold = hz * 5;   /* 5 seconds */

    /* check pending command ring timeout */
    if (xhci.cmd_submit_tick != 0 && !xhci.cmd_complete)
    {
        unsigned long elapsed = now - xhci.cmd_submit_tick;
        if (elapsed > threshold)
        {
            dbg_printf("xHCI: command timeout after %d ms, aborting\r\n",
                       (u32)(elapsed * 1000 / hz));
            /* Write Command Abort (CA, bit 2) cleanly per xHCI 4.6.1.2. */
            xhci_op_write64(XHCI_OP_CRCR, (1ULL << 2));
            xhci.cmd_submit_tick = 0;
        }
    }
}

/* ---- T-R2-05: Query functions ---- */

bool xhci_is_alive(void)
{
    return xhci.alive;
}

u8 xhci_get_state(void)
{
    return xhci.state;
}

u8 xhci_max_port_count(void)
{
    return xhci.max_ports;
}

pci_device_t *xhci_get_pci_dev(void)
{
    return xhci.pci_dev;
}

u64 xhci_get_bar0(void)
{
    return (u64)xhci.mmio_base;
}

u8 xhci_get_max_slots(void)
{
    return xhci.max_slots;
}

/* ---- T-R2-03: Port disconnect handling ---- */

i32 xhci_find_slot_by_port(u8 port)
{
    u8 limit = xhci.max_slots;
    if (limit > XHCI_MAX_SLOTS)
    {
        limit = XHCI_MAX_SLOTS;
    }
    for (u8 i = 0; i < limit; i++)
    {
        if (xhci.slots[i].active && xhci.slots[i].port == port)
        {
            return (i32)xhci.slots[i].slot_id;
        }
    }
    return -1;
}

u32 xhci_take_port_changes(void)
{
    uint64_t flags = cpu_save_cli();
    u32 mask = xhci.port_change_mask;
    xhci.port_change_mask = 0;
    xhci.port_change_pending = false;
    cpu_restore_flags(flags);
    return mask;
}

void xhci_register_hotplug_task(void)
{
    uint64_t flags = cpu_save_cli();
    xhci_hotplug_task = task_current();
    cpu_restore_flags(flags);
}

void xhci_wait_port_change(void)
{
    uint64_t flags = cpu_save_cli();
    if (xhci.port_change_mask == 0 && !xhci.ep_reset_pending)
    {
        task_t *self = task_current();
        if (self)
        {
            self->state = TASK_SLEEPING;
            cpu_restore_flags(flags);
            task_yield();
            self->state = TASK_RUNNING;
            return;
        }
    }
    cpu_restore_flags(flags);
}

void xhci_disconnect_device(u8 port)
{
    i32 slot_id = xhci_find_slot_by_port(port);
    if (slot_id < 0)
    {
        return;
    }

    dbg_printf("xHCI: device disconnected on port %d (slot %d)\r\n", port, slot_id);
    xhci_release_slot((u8)slot_id);
    dbg_printf("xHCI: slot %d disabled, resources freed\r\n", slot_id);
    input_notify_usb_disconnect();
}


