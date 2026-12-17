/*
 * EagleOS v0.22.1 uACPI Kernel OS Shim & Namespace Bring-up
 * Bridges freestanding uACPI to EagleOS VMM, heap, PCI, Port I/O,
 * spinlocks, counting semaphores, and LAPIC/PIT monotonic time.
 */
#include <eagleos/uacpi_glue.h>
#include <eagleos/acpi.h>
#include <eagleos/console.h>
#include <eagleos/heap.h>
#include <eagleos/pci.h>
#include <eagleos/sched.h>
#include <eagleos/serial.h>
#include <eagleos/spinlock.h>
#include <eagleos/timer.h>
#include <eagleos/vmm.h>

#include <uacpi/kernel_api.h>
#include <uacpi/status.h>
#include <uacpi/uacpi.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

static bool uacpi_verbose = false;
static bool uacpi_ready = false;
static spinlock_t uacpi_time_lock = SPINLOCK_INIT;
static uint64_t uacpi_last_ns = 0ULL;

static void shim_log(const char *msg)
{
    if (msg == NULL) { return; }
    serial_write(msg);
    if (uacpi_verbose) { console_write(msg); }
}

static inline uint8_t port_inb(uint16_t port)
{
    uint8_t v;
    __asm__ volatile ("inb %1, %0" : "=a"(v) : "Nd"(port) : "memory");
    return v;
}

static inline uint16_t port_inw(uint16_t port)
{
    uint16_t v;
    __asm__ volatile ("inw %1, %0" : "=a"(v) : "Nd"(port) : "memory");
    return v;
}

static inline uint32_t port_inl(uint16_t port)
{
    uint32_t v;
    __asm__ volatile ("inl %1, %0" : "=a"(v) : "Nd"(port) : "memory");
    return v;
}

static inline void port_outb(uint16_t port, uint8_t v)
{
    __asm__ volatile ("outb %0, %1" : : "a"(v), "Nd"(port) : "memory");
}

static inline void port_outw(uint16_t port, uint16_t v)
{
    __asm__ volatile ("outw %0, %1" : : "a"(v), "Nd"(port) : "memory");
}

static inline void port_outl(uint16_t port, uint32_t v)
{
    __asm__ volatile ("outl %0, %1" : : "a"(v), "Nd"(port) : "memory");
}

uacpi_status uacpi_kernel_get_rsdp(uacpi_phys_addr *out_rsdp_address)
{
    if (out_rsdp_address == NULL) { return UACPI_STATUS_INVALID_ARGUMENT; }
    uint64_t phys = acpi_get_rsdp_phys();
    if (phys == 0ULL) { return UACPI_STATUS_NOT_FOUND; }
    *out_rsdp_address = (uacpi_phys_addr)phys;
    return UACPI_STATUS_OK;
}

#define UACPI_MAP_CACHE_CAP 64U

struct uacpi_map_entry {
    bool     used;
    uint64_t phys_base;
    uint64_t virt_base;
    size_t   pages;
};

static spinlock_t uacpi_map_lock = SPINLOCK_INIT;
static struct uacpi_map_entry uacpi_map_cache[UACPI_MAP_CACHE_CAP];

void *uacpi_kernel_map(uacpi_phys_addr addr, uacpi_size len)
{
    if (len == 0U || !vmm_is_initialized()) { return UACPI_MAP_FAILED; }
    uint64_t phys = (uint64_t)addr;
    uint64_t off = phys & (VMM_PAGE_SIZE - 1ULL);
    uint64_t pbase = phys & ~(VMM_PAGE_SIZE - 1ULL);
    size_t span = (size_t)len + (size_t)off;
    size_t pages = (span + (size_t)(VMM_PAGE_SIZE - 1ULL)) / (size_t)VMM_PAGE_SIZE;

    uint64_t flags = spinlock_irq_save(&uacpi_map_lock);
    for (size_t i = 0U; i < UACPI_MAP_CACHE_CAP; i++) {
        if (uacpi_map_cache[i].used &&
            pbase >= uacpi_map_cache[i].phys_base &&
            (pbase + (uint64_t)pages * VMM_PAGE_SIZE) <=
                (uacpi_map_cache[i].phys_base + (uint64_t)uacpi_map_cache[i].pages * VMM_PAGE_SIZE)) {
            uint64_t delta = phys - uacpi_map_cache[i].phys_base;
            uint64_t v = uacpi_map_cache[i].virt_base + delta;
            spinlock_irq_restore(&uacpi_map_lock, flags);
            return (void *)(uintptr_t)v;
        }
    }
    spinlock_irq_restore(&uacpi_map_lock, flags);

    void *va = vmm_map_mmio(pbase, pages * (size_t)VMM_PAGE_SIZE);
    if (va == NULL) { return UACPI_MAP_FAILED; }

    uint64_t vbase = (uint64_t)(uintptr_t)va;
    flags = spinlock_irq_save(&uacpi_map_lock);
    for (size_t i = 0U; i < UACPI_MAP_CACHE_CAP; i++) {
        if (!uacpi_map_cache[i].used) {
            uacpi_map_cache[i].used = true;
            uacpi_map_cache[i].phys_base = pbase;
            uacpi_map_cache[i].virt_base = vbase;
            uacpi_map_cache[i].pages = pages;
            break;
        }
    }
    spinlock_irq_restore(&uacpi_map_lock, flags);
    return (void *)(uintptr_t)(vbase + off);
}

void uacpi_kernel_unmap(void *addr, uacpi_size len)
{
    if (addr == NULL || addr == UACPI_MAP_FAILED || len == 0U || !vmm_is_initialized()) {
        return;
    }
    uint64_t va = (uint64_t)(uintptr_t)addr;
    uint64_t flags = spinlock_irq_save(&uacpi_map_lock);
    for (size_t i = 0U; i < UACPI_MAP_CACHE_CAP; i++) {
        if (uacpi_map_cache[i].used &&
            va >= uacpi_map_cache[i].virt_base &&
            va < (uacpi_map_cache[i].virt_base + (uint64_t)uacpi_map_cache[i].pages * VMM_PAGE_SIZE)) {
            spinlock_irq_restore(&uacpi_map_lock, flags);
            return;
        }
    }
    spinlock_irq_restore(&uacpi_map_lock, flags);

    uint64_t off = va & (VMM_PAGE_SIZE - 1ULL);
    uint64_t base = va & ~(VMM_PAGE_SIZE - 1ULL);
    size_t span = (size_t)len + (size_t)off;
    size_t pages = (span + (size_t)(VMM_PAGE_SIZE - 1ULL)) / (size_t)VMM_PAGE_SIZE;
    for (size_t i = 0U; i < pages; i++) {
        (void)vmm_unmap_page(base + (uint64_t)i * VMM_PAGE_SIZE, NULL);
    }
}

void uacpi_kernel_log(uacpi_log_level level, const uacpi_char *msg)
{
    if (msg == NULL) { return; }
    if (level > UACPI_LOG_WARN) { return; }
    serial_write("[uacpi] ");
    serial_write(msg);
    if (uacpi_verbose && level <= UACPI_LOG_ERROR) {
        console_write("[uacpi] ");
        console_write(msg);
    }
}

uacpi_status uacpi_kernel_pci_device_open(uacpi_pci_address address, uacpi_handle *out_handle)
{
    if (out_handle == NULL) { return UACPI_STATUS_INVALID_ARGUMENT; }
    if (address.segment != 0U) { return UACPI_STATUS_NOT_FOUND; }

    uint16_t vid = pci_read_config16(address.bus, address.device, address.function, 0x00U);
    if (vid == 0xFFFFU) { return UACPI_STATUS_NOT_FOUND; }

    uint32_t packed = 0x80000000U |
                      ((uint32_t)address.bus << 16) |
                      ((uint32_t)address.device << 8) |
                      (uint32_t)address.function;
    *out_handle = (uacpi_handle)(uintptr_t)packed;
    return UACPI_STATUS_OK;
}

void uacpi_kernel_pci_device_close(uacpi_handle handle)
{
    (void)handle;
}

static void pci_unpack(uacpi_handle device, uint8_t *bus, uint8_t *slot, uint8_t *func)
{
    uint32_t packed = (uint32_t)(uintptr_t)device;
    *bus  = (uint8_t)((packed >> 16) & 0xFFU);
    *slot = (uint8_t)((packed >> 8) & 0xFFU);
    *func = (uint8_t)(packed & 0xFFU);
}

uacpi_status uacpi_kernel_pci_read8(uacpi_handle device, uacpi_size offset, uacpi_u8 *value)
{
    if (value == NULL) { return UACPI_STATUS_INVALID_ARGUMENT; }
    if (offset >= 256U) { *value = 0xFFU; return UACPI_STATUS_OK; }
    uint8_t bus, slot, func;
    pci_unpack(device, &bus, &slot, &func);
    uint32_t dw = pci_read_config32(bus, slot, func, (uint8_t)(offset & ~3U));
    *value = (uacpi_u8)((dw >> ((offset & 3U) * 8U)) & 0xFFU);
    return UACPI_STATUS_OK;
}

uacpi_status uacpi_kernel_pci_read16(uacpi_handle device, uacpi_size offset, uacpi_u16 *value)
{
    if (value == NULL) { return UACPI_STATUS_INVALID_ARGUMENT; }
    if (offset >= 256U || (offset & 1U) != 0U) { *value = 0xFFFFU; return UACPI_STATUS_OK; }
    uint8_t bus, slot, func;
    pci_unpack(device, &bus, &slot, &func);
    *value = (uacpi_u16)pci_read_config16(bus, slot, func, (uint8_t)offset);
    return UACPI_STATUS_OK;
}

uacpi_status uacpi_kernel_pci_read32(uacpi_handle device, uacpi_size offset, uacpi_u32 *value)
{
    if (value == NULL) { return UACPI_STATUS_INVALID_ARGUMENT; }
    if (offset >= 256U || (offset & 3U) != 0U) { *value = 0xFFFFFFFFU; return UACPI_STATUS_OK; }
    uint8_t bus, slot, func;
    pci_unpack(device, &bus, &slot, &func);
    *value = (uacpi_u32)pci_read_config32(bus, slot, func, (uint8_t)offset);
    return UACPI_STATUS_OK;
}

uacpi_status uacpi_kernel_pci_write8(uacpi_handle device, uacpi_size offset, uacpi_u8 value)
{
    if (offset >= 256U) { return UACPI_STATUS_OK; }
    uint8_t bus, slot, func;
    pci_unpack(device, &bus, &slot, &func);
    uint8_t aligned = (uint8_t)(offset & ~3U);
    uint32_t shift = (uint32_t)(offset & 3U) * 8U;
    uint32_t cur = pci_read_config32(bus, slot, func, aligned);
    cur = (cur & ~(0xFFU << shift)) | ((uint32_t)value << shift);
    pci_write_config32(bus, slot, func, aligned, cur);
    return UACPI_STATUS_OK;
}

uacpi_status uacpi_kernel_pci_write16(uacpi_handle device, uacpi_size offset, uacpi_u16 value)
{
    if (offset >= 256U || (offset & 1U) != 0U) { return UACPI_STATUS_OK; }
    uint8_t bus, slot, func;
    pci_unpack(device, &bus, &slot, &func);
    pci_write_config16(bus, slot, func, (uint8_t)offset, (uint16_t)value);
    return UACPI_STATUS_OK;
}

uacpi_status uacpi_kernel_pci_write32(uacpi_handle device, uacpi_size offset, uacpi_u32 value)
{
    if (offset >= 256U || (offset & 3U) != 0U) { return UACPI_STATUS_OK; }
    uint8_t bus, slot, func;
    pci_unpack(device, &bus, &slot, &func);
    pci_write_config32(bus, slot, func, (uint8_t)offset, (uint32_t)value);
    return UACPI_STATUS_OK;
}

uacpi_status uacpi_kernel_io_map(uacpi_io_addr base, uacpi_size len, uacpi_handle *out_handle)
{
    if (out_handle == NULL || len == 0U) { return UACPI_STATUS_INVALID_ARGUMENT; }
    if (base > 0xFFFFULL || (uint64_t)len > (0x10000ULL - (uint64_t)base)) {
        return UACPI_STATUS_INVALID_ARGUMENT;
    }
    *out_handle = (uacpi_handle)(uintptr_t)(base + 1ULL);
    return UACPI_STATUS_OK;
}

void uacpi_kernel_io_unmap(uacpi_handle handle)
{
    (void)handle;
}

static uint16_t io_port(uacpi_handle handle, uacpi_size offset)
{
    return (uint16_t)(((uintptr_t)handle - 1U) + (uintptr_t)offset);
}

uacpi_status uacpi_kernel_io_read8(uacpi_handle handle, uacpi_size offset, uacpi_u8 *out_value)
{
    if (out_value == NULL) { return UACPI_STATUS_INVALID_ARGUMENT; }
    *out_value = port_inb(io_port(handle, offset));
    return UACPI_STATUS_OK;
}

uacpi_status uacpi_kernel_io_read16(uacpi_handle handle, uacpi_size offset, uacpi_u16 *out_value)
{
    if (out_value == NULL) { return UACPI_STATUS_INVALID_ARGUMENT; }
    *out_value = port_inw(io_port(handle, offset));
    return UACPI_STATUS_OK;
}

uacpi_status uacpi_kernel_io_read32(uacpi_handle handle, uacpi_size offset, uacpi_u32 *out_value)
{
    if (out_value == NULL) { return UACPI_STATUS_INVALID_ARGUMENT; }
    *out_value = port_inl(io_port(handle, offset));
    return UACPI_STATUS_OK;
}

uacpi_status uacpi_kernel_io_write8(uacpi_handle handle, uacpi_size offset, uacpi_u8 in_value)
{
    port_outb(io_port(handle, offset), in_value);
    return UACPI_STATUS_OK;
}

uacpi_status uacpi_kernel_io_write16(uacpi_handle handle, uacpi_size offset, uacpi_u16 in_value)
{
    port_outw(io_port(handle, offset), in_value);
    return UACPI_STATUS_OK;
}

uacpi_status uacpi_kernel_io_write32(uacpi_handle handle, uacpi_size offset, uacpi_u32 in_value)
{
    port_outl(io_port(handle, offset), in_value);
    return UACPI_STATUS_OK;
}

void *uacpi_kernel_alloc(uacpi_size size)
{
    return kmalloc((size_t)(size > 0U ? size : 1U));
}

void uacpi_kernel_free(void *mem)
{
    if (mem != NULL) { kfree(mem); }
}

uacpi_u64 uacpi_kernel_get_nanoseconds_since_boot(void)
{
    uint64_t flags = spinlock_irq_save(&uacpi_time_lock);
    uint64_t now_ns = timer_get_ticks() * (1000000000ULL / TIMER_HZ);
    if (now_ns <= uacpi_last_ns) {
        now_ns = uacpi_last_ns + 1ULL;
    }
    uacpi_last_ns = now_ns;
    spinlock_irq_restore(&uacpi_time_lock, flags);
    return (uacpi_u64)now_ns;
}

void uacpi_kernel_stall(uacpi_u8 usec)
{
    for (uint32_t i = 0U; i < (uint32_t)usec; i++) {
        (void)port_inb(0x80U);
    }
}

void uacpi_kernel_sleep(uacpi_u64 msec)
{
    if (msec == 0ULL) { return; }
    if (sched_is_initialized() && timer_get_ticks() > 0ULL) {
        sched_sleep_ms((uint64_t)msec);
        return;
    }
    for (uint64_t m = 0ULL; m < (uint64_t)msec; m++) {
        for (uint32_t k = 0U; k < 4U; k++) {
            uacpi_kernel_stall(250U);
        }
    }
}

struct uacpi_sem {
    spinlock_t lock;
    uint32_t count;
};

uacpi_handle uacpi_kernel_create_semaphore(uacpi_u32 initial_units)
{
    struct uacpi_sem *s = (struct uacpi_sem *)kmalloc(sizeof(*s));
    if (s == NULL) { return UACPI_NULL; }
    spinlock_init(&s->lock);
    s->count = (uint32_t)initial_units;
    return (uacpi_handle)s;
}

void uacpi_kernel_free_semaphore(uacpi_handle handle)
{
    if (handle != UACPI_NULL) { kfree(handle); }
}

uacpi_thread_id uacpi_kernel_get_thread_id(void)
{
    uint32_t tid = sched_is_initialized() ? sched_current_tid() : 0U;
    return (uacpi_thread_id)(uintptr_t)(tid + 1U);
}

uacpi_interrupt_state uacpi_kernel_disable_interrupts(void)
{
    uint64_t rflags;
    __asm__ volatile ("pushfq\n\tpopq %0\n\tcli" : "=r"(rflags) : : "memory");
    return (uacpi_interrupt_state)rflags;
}

void uacpi_kernel_restore_interrupts(uacpi_interrupt_state state)
{
    if (((uint64_t)state & (1ULL << 9)) != 0ULL) {
        __asm__ volatile ("sti" : : : "memory");
    }
}

uacpi_status uacpi_kernel_wait_for_semaphore(uacpi_handle handle, uacpi_u16 timeout)
{
    struct uacpi_sem *s = (struct uacpi_sem *)handle;
    if (s == NULL) { return UACPI_STATUS_INVALID_ARGUMENT; }

    uint64_t start_ms = timer_get_ticks() * (1000ULL / TIMER_HZ);
    uint64_t spins = 0ULL;

    for (;;) {
        uint64_t flags = spinlock_irq_save(&s->lock);
        if (s->count > 0U) {
            s->count--;
            spinlock_irq_restore(&s->lock, flags);
            return UACPI_STATUS_OK;
        }
        spinlock_irq_restore(&s->lock, flags);

        if (timeout == 0U) {
            return UACPI_STATUS_TIMEOUT;
        }
        if (timeout != 0xFFFFU) {
            uint64_t now_ms = timer_get_ticks() * (1000ULL / TIMER_HZ);
            if ((now_ms >= start_ms && (now_ms - start_ms) >= (uint64_t)timeout) ||
                ++spins > ((uint64_t)timeout * 2000ULL + 10000ULL)) {
                return UACPI_STATUS_TIMEOUT;
            }
        }
        if (sched_is_initialized()) { sched_yield(); }
        else { __asm__ volatile ("pause" : : : "memory"); }
    }
}

void uacpi_kernel_signal_semaphore(uacpi_handle handle)
{
    struct uacpi_sem *s = (struct uacpi_sem *)handle;
    if (s == NULL) { return; }
    uint64_t flags = spinlock_irq_save(&s->lock);
    if (s->count < UINT32_MAX) { s->count++; }
    spinlock_irq_restore(&s->lock, flags);
}

uacpi_status uacpi_kernel_handle_firmware_request(uacpi_firmware_request *req)
{
    if (req != NULL && req->type == UACPI_FIRMWARE_REQUEST_TYPE_FATAL) {
        shim_log("  [uacpi] Firmware requested AML Fatal halt (ignored).\n");
    }
    return UACPI_STATUS_OK;
}

uacpi_status uacpi_kernel_install_interrupt_handler(
    uacpi_u32 irq, uacpi_interrupt_handler handler, uacpi_handle ctx,
    uacpi_handle *out_irq_handle)
{
    (void)irq; (void)handler; (void)ctx;
    if (out_irq_handle != NULL) { *out_irq_handle = (uacpi_handle)(uintptr_t)1U; }
    return UACPI_STATUS_OK;
}

uacpi_status uacpi_kernel_uninstall_interrupt_handler(
    uacpi_interrupt_handler handler, uacpi_handle irq_handle)
{
    (void)handler; (void)irq_handle;
    return UACPI_STATUS_OK;
}

uacpi_handle uacpi_kernel_create_spinlock(void)
{
    spinlock_t *lk = (spinlock_t *)kmalloc(sizeof(*lk));
    if (lk == NULL) { return UACPI_NULL; }
    spinlock_init(lk);
    return (uacpi_handle)lk;
}

void uacpi_kernel_free_spinlock(uacpi_handle handle)
{
    if (handle != UACPI_NULL) { kfree(handle); }
}

uacpi_cpu_flags uacpi_kernel_lock_spinlock(uacpi_handle handle)
{
    return (uacpi_cpu_flags)spinlock_irq_save((spinlock_t *)handle);
}

void uacpi_kernel_unlock_spinlock(uacpi_handle handle, uacpi_cpu_flags flags)
{
    spinlock_irq_restore((spinlock_t *)handle, (uint64_t)flags);
}

uacpi_handle uacpi_kernel_create_work_item(void)
{
    return (uacpi_handle)(uintptr_t)1U;
}

void uacpi_kernel_free_work_item(uacpi_handle handle)
{
    (void)handle;
}

void uacpi_kernel_schedule_work(
    uacpi_work_type type, uacpi_handle work_item, uacpi_work_handler handler,
    uacpi_handle ctx)
{
    (void)type; (void)work_item; (void)handler; (void)ctx;
}

uacpi_status uacpi_kernel_wait_for_work_completion(void)
{
    return UACPI_STATUS_OK;
}

bool uacpi_subsystem_init(bool verbose)
{
    uacpi_verbose = verbose;
    uacpi_ready = false;

    if (!acpi_is_initialized() || acpi_get_rsdp_phys() == 0ULL) {
        shim_log("  [uacpi] Skipped (no ACPI RSDP).\n");
        return false;
    }

    uacpi_status st = uacpi_initialize(0U);
    if (uacpi_unlikely_error(st)) {
        shim_log("  [uacpi] uacpi_initialize failed: ");
        shim_log(uacpi_status_to_string(st));
        shim_log("\n");
        return false;
    }

    st = uacpi_namespace_load();
    if (uacpi_unlikely_error(st)) {
        shim_log("  [uacpi] uacpi_namespace_load failed: ");
        shim_log(uacpi_status_to_string(st));
        shim_log("\n");
        return false;
    }

    /* Install PNP0C09 Embedded Controller handler BEFORE namespace_initialize so _REG(3,1) runs */
    uacpi_power_early_ec_init(verbose);

    st = uacpi_namespace_initialize();
    if (uacpi_unlikely_error(st)) {
        shim_log("  [uacpi] uacpi_namespace_initialize warning: ");
        shim_log(uacpi_status_to_string(st));
        shim_log("\n");
    }

    uacpi_ready = true;
    uacpi_power_post_ns_init(verbose);
    shim_log("  [uacpi] AML engine initialized & namespace ready.\n");
    return true;
}

bool uacpi_subsystem_is_ready(void)
{
    return uacpi_ready;
}
