// SPDX-License-Identifier: BSD-2-Clause-Patent
// Real bounded MMIO adapter for SM8750 QUPv3 GENI SE UART14 (0x00898000) on 24B156.
// No automatic startup; actual WCN power/reset authority is supplied by the
// separate shared radio owner (EldenWifi24B156 / WcnSharedPowerApi.h).
#include "UartBackend.h"
#include "UartPlatform.h"
#include "EldenBluetoothBoard.h"
#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOLib.h>
#include <stdint.h>

extern "C" {
__attribute__((weak)) volatile uint32_t sm8750_gcc_vote_owner;
__attribute__((weak)) int elden_wcn_power_lease_check(uint64_t, unsigned) { return EldenWcnUartAgain; }
__attribute__((weak)) uint32_t elden_wcn_power_parent_hz(uint64_t, unsigned) { return 0; }
__attribute__((weak_import)) IOReturn armcpu_spi_attach(uint32_t intid, bool edge, void (*handler)(void *), void *ctx, uint32_t *flags, uint64_t *router);
__attribute__((weak_import)) IOReturn armcpu_spi_mask(uint32_t intid, bool mask);
}

namespace {

volatile uint32_t gUartLease;
volatile uint32_t gIrqAttached;
volatile uint32_t gRxIrqCount;
void (*volatile gWakeCb)(void *);
void *volatile gWakeCtx;
constexpr uint32_t kGccOwner = 0x42545541u; /* "BTUA" */
constexpr uint32_t kBtSeIntid = ELDEN_BT_SE_SPI + 32u; /* GIC SPI 461 -> INTID 493 (level-high) */

void uartRxIsr(void *)
{
    /* Level-high GIC SPI 461 (INTID 493): mask immediately in primary IRQ context
     * (zero locks, zero SE MMIO). Worker thread clears PB_SE_S_IRQ_STATUS + drains FIFO
     * before re-arming. */
    if (armcpu_spi_mask) (void)armcpu_spi_mask(kBtSeIntid, true);
    __atomic_add_fetch(&gRxIrqCount, 1u, __ATOMIC_RELAXED);
    void (*cb)(void *) = __atomic_load_n(&gWakeCb, __ATOMIC_ACQUIRE);
    void *ctx = __atomic_load_n(&gWakeCtx, __ATOMIC_ACQUIRE);
    if (cb) cb(ctx);
}

struct Region {
    IOMemoryMap *keep;
    uintptr_t    va;
    uint32_t     bytes;

    bool map(uint64_t pa, uint32_t size) {
        IODeviceMemory *m = IODeviceMemory::withRange(pa, size);
        if (!m) return false;
        keep = m->map(kIOMapAnywhere | kIOMapInhibitCache);
        m->release();
        va = keep ? (uintptr_t)keep->getVirtualAddress() : 0;
        bytes = size;
        return va != 0;
    }

    void unmap() {
        if (keep) {
            keep->release();
            keep = nullptr;
        }
        va = 0;
        bytes = 0;
    }

    uint32_t read(uint32_t offset) const {
        if (!va || bytes < 4u || (offset & 3u) || offset > bytes - 4u) return 0xffffffffu;
        uint32_t value;
        uintptr_t p = va + offset;
        __asm__ volatile("ldr %w0, [%1]" : "=r"(value) : "r"(p) : "memory");
        return value;
    }

    void write(uint32_t offset, uint32_t value) const {
        if (!va || bytes < 4u || (offset & 3u) || offset > bytes - 4u) return;
        uintptr_t p = va + offset;
        __asm__ volatile("str %w0, [%1]\n\tdsb sy" :: "r"(value), "r"(p) : "memory");
    }
};

struct UartContext {
    Region       regions[3];
    EldenWcnUart uart;
    uint64_t     epoch;
};

UartContext *gActiveContext;

bool mapContext(UartContext *c)
{
    return c->regions[EldenWcnUartGcc].map(ELDEN_BT_GCC_BASE, ELDEN_BT_GCC_BYTES) &&
           c->regions[EldenWcnUartPins].map(ELDEN_BT_TLMM_BASE + (uint64_t)ELDEN_BT_PIN_CTS * ELDEN_BT_GPIO_STRIDE, 0x4000u) &&
           c->regions[EldenWcnUartSe].map(ELDEN_BT_SE_BASE, ELDEN_BT_SE_BYTES);
}

void disposeContext(UartContext *c)
{
    gActiveContext = nullptr;
    if (c) {
        for (unsigned i = 0; i < 3u; ++i) c->regions[i].unmap();
        IOFreeData(c, sizeof(*c));
    }
    __atomic_store_n(&gUartLease, 0u, __ATOMIC_RELEASE);
}

uint32_t mmioRead(void *p, EldenWcnUartSpace s, uint32_t r)
{
    return static_cast<UartContext *>(p)->regions[s].read(r);
}

void mmioWrite(void *p, EldenWcnUartSpace s, uint32_t r, uint32_t value)
{
    static_cast<UartContext *>(p)->regions[s].write(r, value);
}

uint64_t nowUs(void *)
{
    uint64_t ticks;
    __asm__ volatile("mrs %0, cntpct_el0" : "=r"(ticks));
    return (ticks / 96ull) * 5ull + ((ticks % 96ull) * 5ull) / 96ull; /* exact 19.2 MHz, no overflow */
}

uint64_t nowMs(void *p) { return nowUs(p) / 1000ull; }

void delayUs(void *, unsigned us)
{
    if (us >= 1000u) IOSleep((us + 999u) / 1000u);
    else IODelay(us);
}

void delayMs(void *, unsigned ms) { if (ms) IOSleep(ms); }

int admitCb(void *p, EldenWcnUartAdmission op)
{
    return elden_wcn_power_lease_check(static_cast<UartContext *>(p)->epoch, (unsigned)op);
}

uint32_t parentCb(void *p, unsigned source)
{
    return elden_wcn_power_parent_hz(static_cast<UartContext *>(p)->epoch, source);
}

int gccLockCb(void *, bool acquire)
{
    if (!acquire) {
        if (__atomic_load_n(&sm8750_gcc_vote_owner, __ATOMIC_ACQUIRE) != kGccOwner)
            return EldenWcnUartProtocol;
        __atomic_store_n(&sm8750_gcc_vote_owner, 0u, __ATOMIC_RELEASE);
        return 0;
    }
    for (unsigned n = 0; n < 100u; ++n) {
        uint32_t empty = 0u;
        if (__atomic_compare_exchange_n(&sm8750_gcc_vote_owner, &empty, kGccOwner,
                                        false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
            return 0;
        IODelay(1);
    }
    return EldenWcnUartBusy;
}

int sendCb(void *p, const uint8_t *data, size_t bytes, unsigned timeout)
{
    auto *c = static_cast<UartContext *>(p);
    int rc = elden_wcn_uart_write(&c->uart, data, bytes, timeout);
    if (rc) {
        printf("ELDEN-BT-UART: tx err=%d stage=%u q=%u\n", rc, c->uart.stage, (unsigned)c->uart.quarantined);
    }
    return rc;
}

size_t receiveCb(void *p, uint8_t *data, size_t capacity)
{
    auto *c = static_cast<UartContext *>(p);
    size_t bytes = 0;
    int rc = elden_wcn_uart_read(&c->uart, data, capacity, &bytes);
    if (rc) {
        printf("ELDEN-BT-UART: rx err=%d q=%u\n", rc, (unsigned)c->uart.quarantined);
        return capacity + 1u;
    }
    return bytes;
}

int flowCb(void *p, bool ready) { return elden_wcn_uart_flow(&static_cast<UartContext *>(p)->uart, ready); }
int baudCb(void *p, uint32_t value) { return elden_wcn_uart_baud(&static_cast<UartContext *>(p)->uart, value); }

void reportCb(void *p, unsigned stage, int error)
{
    if (error) {
        printf("ELDEN-BT-UART: proto stage=%u err=%d\n", stage, error);
    }
    auto *c = static_cast<UartContext *>(p);
    if (!error || !c->uart.acquired || c->uart.quarantined ||
        elden_wcn_power_lease_check(c->epoch, EldenWcnUartLive))
        return;
    /* Read only registers already used by this active owner; never pop FIFO. */
    const Region &se = c->regions[EldenWcnUartSe];
    printf("ELDEN-BT-UART: fail st=%08x fifo=%08x sirq=%08x rfr=%08x clk=%08x/%08x sel=%08x tx=%u rx=%u\n",
           se.read(PB_SE_STATUS), se.read(PB_SE_RX_FIFO_STATUS), se.read(PB_SE_S_IRQ_STATUS),
           se.read(PB_SE_UART_MANUAL_RFR), se.read(PB_SE_M_CLK_CFG), se.read(PB_SE_S_CLK_CFG),
           se.read(PB_SE_CLK_SEL), c->uart.tx_bytes, c->uart.rx_bytes);
}

} // namespace

extern "C" int elden_wcn_uart_backend_open(uint64_t epoch, EldenWcnStartupIo *out, void **handle)
{
    if (!epoch || !out || !handle) return EldenWcnUartArgument;
    int rc = elden_wcn_power_lease_check(epoch, EldenWcnUartAcquire);
    if (rc) return rc;
    uint32_t empty = 0u;
    if (!__atomic_compare_exchange_n(&gUartLease, &empty, 1u, false, __ATOMIC_ACQ_REL, __ATOMIC_ACQUIRE))
        return EldenWcnUartBusy;
    auto *c = static_cast<UartContext *>(IOMallocZeroData(sizeof(UartContext)));
    if (!c) {
        __atomic_store_n(&gUartLease, 0u, __ATOMIC_RELEASE);
        return -12;
    }
    gActiveContext = c;
    c->epoch = epoch;
    if (!mapContext(c)) {
        disposeContext(c);
        return -12;
    }
    c->uart.io = { c, mmioRead, mmioWrite, nowUs, delayUs, admitCb, parentCb, gccLockCb };
    rc = elden_wcn_uart_acquire(&c->uart);
    printf("ELDEN-BT-UART: acquire rc=%d stage=%u baud=%u pack=4x8\n", rc, c->uart.stage, c->uart.baud);
    if (rc) {
        if (!c->uart.clock_changed && !c->uart.engine_changed && !c->uart.pins_changed)
            disposeContext(c);
        else if (elden_wcn_uart_release(&c->uart) == 0)
            disposeContext(c);
        else
            *handle = c; /* lets the same owner close after a qualified physical reset */
        return rc;
    }
    *out = { c, sendCb, receiveCb, nowMs, delayMs, flowCb, baudCb, reportCb };
    *handle = c;
    return 0;
}

extern "C" int elden_wcn_uart_backend_irq_attach(void *handle, void (*wake_cb)(void *), void *wake_ctx)
{
    if (!handle || handle != gActiveContext || !wake_cb) return EldenWcnUartArgument;
    if (!armcpu_spi_attach || !armcpu_spi_mask) return -95;
    __atomic_store_n(&gWakeCtx, wake_ctx, __ATOMIC_RELEASE);
    __atomic_store_n(&gWakeCb, wake_cb, __ATOMIC_RELEASE);
    if (!__atomic_load_n(&gIrqAttached, __ATOMIC_ACQUIRE)) {
        uint32_t rb = 0;
        const IOReturn kr = armcpu_spi_attach(kBtSeIntid, false, uartRxIsr, nullptr, &rb, nullptr);
        if (kr != kIOReturnSuccess) {
            __atomic_store_n(&gWakeCb, nullptr, __ATOMIC_RELEASE);
            return (int)kr;
        }
        (void)armcpu_spi_mask(kBtSeIntid, true);
        if ((rb & 0xff07u) != 0xa003u) {
            printf("ELDEN-BT-UART: irq intid=%u bad rb=0x%x\n", kBtSeIntid, rb);
            __atomic_store_n(&gWakeCb, nullptr, __ATOMIC_RELEASE);
            return -5;
        }
        __atomic_store_n(&gIrqAttached, 1u, __ATOMIC_RELEASE);
        printf("ELDEN-BT-UART: irq intid=%u rb=0x%x\n", kBtSeIntid, rb);
    }
    return 0;
}

extern "C" int elden_wcn_uart_backend_irq_arm(void *handle, bool enable)
{
    if (!handle || handle != gActiveContext) return EldenWcnUartArgument;
    auto *c = static_cast<UartContext *>(handle);
    if (!__atomic_load_n(&gIrqAttached, __ATOMIC_ACQUIRE) || !armcpu_spi_mask)
        return enable ? -95 : 0;
    if (!enable) {
        (void)armcpu_spi_mask(kBtSeIntid, true);
        if (!c->uart.suspended) (void)elden_wcn_uart_rx_irq_enable(&c->uart, false);
        return 0;
    }
    const int rc = elden_wcn_uart_rx_irq_enable(&c->uart, true);
    if (rc != 0) return rc;
    const IOReturn mr = armcpu_spi_mask(kBtSeIntid, false);
    if (mr != kIOReturnSuccess) {
        (void)elden_wcn_uart_rx_irq_enable(&c->uart, false);
        return (int)mr;
    }
    const int pend = elden_wcn_uart_rx_pending(&c->uart);
    if (pend != 0) {
        (void)armcpu_spi_mask(kBtSeIntid, true);
        (void)elden_wcn_uart_rx_irq_enable(&c->uart, false);
        return pend;
    }
    return 0;
}

extern "C" int elden_wcn_uart_backend_sleep(void *handle, bool entering)
{
    if (!handle || handle != gActiveContext) return EldenWcnUartArgument;
    auto *c = static_cast<UartContext *>(handle);
    if (entering) {
        if (__atomic_load_n(&gIrqAttached, __ATOMIC_ACQUIRE) && armcpu_spi_mask)
            (void)armcpu_spi_mask(kBtSeIntid, true);
        return elden_wcn_uart_suspend(&c->uart);
    }
    return elden_wcn_uart_resume(&c->uart);
}

extern "C" int elden_wcn_uart_backend_close(void *handle)
{
    if (!handle || handle != gActiveContext) return EldenWcnUartArgument;
    auto *c = static_cast<UartContext *>(handle);
    if (__atomic_load_n(&gIrqAttached, __ATOMIC_ACQUIRE) && armcpu_spi_mask)
        (void)armcpu_spi_mask(kBtSeIntid, true);
    __atomic_store_n(&gWakeCb, nullptr, __ATOMIC_RELEASE);
    int rc = elden_wcn_uart_release(&c->uart);
    printf("ELDEN-BT-UART: release rc=%d tx=%u rx=%u drop=%u q=%u\n",
           rc, c->uart.tx_bytes, c->uart.rx_bytes, c->uart.discarded_rx, (unsigned)c->uart.quarantined);
    if (!rc) disposeContext(c);
    return rc;
}
