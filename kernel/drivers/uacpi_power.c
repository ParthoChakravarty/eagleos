/*
 * EagleOS v0.22.0 uACPI Embedded Controller (PNP0C09) & Live Power Telemetry
 * - Discovers PNP0C09 _CRS I/O ports (data/cmd, defaulting to 0x62/0x66)
 * - Registers UACPI_ADDRESS_SPACE_EMBEDDED_CONTROLLER before namespace init
 * - Evaluates live PNP0C0A (_STA/_BIX/_BIF/_BST), ACPI0003 (_PSR), PNP0C0D (_LID)
 */
#include <eagleos/uacpi_glue.h>
#include <eagleos/acpi.h>
#include <eagleos/console.h>
#include <eagleos/sched.h>
#include <eagleos/serial.h>
#include <eagleos/timer.h>

#include <uacpi/kernel_api.h>
#include <uacpi/namespace.h>
#include <uacpi/opregion.h>
#include <uacpi/resources.h>
#include <uacpi/status.h>
#include <uacpi/types.h>
#include <uacpi/uacpi.h>
#include <uacpi/utilities.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define EC_STAT_OBF        0x01U
#define EC_STAT_IBF        0x02U
#define EC_CMD_READ        0x80U
#define EC_CMD_WRITE       0x81U
#define EC_WAIT_US_MAX     50000U
#define POWER_CACHE_TICKS  (2ULL * TIMER_HZ)

#define BST_DISCHARGING    0x01U
#define BST_CHARGING       0x02U
#define BST_CRITICAL       0x04U
#define ACPI_UNKNOWN_U32   0xFFFFFFFFULL

static bool     pwr_verbose = false;
static bool     ec_ready = false;
static uint16_t ec_data_port = 0x62U;
static uint16_t ec_cmd_port  = 0x66U;
static volatile uint32_t ec_busy = 0U;

static uacpi_namespace_node *ec_node  = NULL;
static uacpi_namespace_node *bat_node = NULL;
static uacpi_namespace_node *ac_node  = NULL;
static uacpi_namespace_node *lid_node = NULL;

static volatile uint32_t pwr_eval_busy = 0U;
static bool     pwr_cache_valid = false;
static uint64_t pwr_last_eval_tick = 0ULL;

static struct {
    bool     ac_online;
    bool     lid_open;
    bool     bat_present;
    bool     bat_charging;
    bool     bat_discharging;
    bool     bat_critical;
    int32_t  bat_pct;
    uint32_t rem_mwh;
    uint32_t full_mwh;
    uint32_t rate_mw;
    uint32_t voltage_mv;
} pwr_cache;

static void pwr_log(const char *msg)
{
    if (msg == NULL) { return; }
    serial_write(msg);
    if (pwr_verbose) { console_write(msg); }
}

static inline uint8_t ec_inb(uint16_t port)
{
    uint8_t v;
    __asm__ volatile ("inb %1, %0" : "=a"(v) : "Nd"(port) : "memory");
    return v;
}

static inline void ec_outb(uint16_t port, uint8_t v)
{
    __asm__ volatile ("outb %0, %1" : : "a"(v), "Nd"(port) : "memory");
}

static void lock_atomic(volatile uint32_t *flag)
{
    while (__atomic_exchange_n(flag, 1U, __ATOMIC_ACQUIRE) != 0U) {
        if (sched_is_initialized()) { sched_yield(); }
        else { __asm__ volatile ("pause" : : : "memory"); }
    }
}

static void unlock_atomic(volatile uint32_t *flag)
{
    __atomic_store_n(flag, 0U, __ATOMIC_RELEASE);
}

static bool ec_wait_ibf_clear(void)
{
    for (uint32_t elapsed = 0U; elapsed < EC_WAIT_US_MAX; elapsed += 10U) {
        if ((ec_inb(ec_cmd_port) & EC_STAT_IBF) == 0U) { return true; }
        uacpi_kernel_stall(10U);
    }
    return false;
}

static bool ec_wait_obf_set(void)
{
    for (uint32_t elapsed = 0U; elapsed < EC_WAIT_US_MAX; elapsed += 10U) {
        if ((ec_inb(ec_cmd_port) & EC_STAT_OBF) != 0U) { return true; }
        uacpi_kernel_stall(10U);
    }
    return false;
}

static bool ec_read_byte(uint8_t reg, uint8_t *out)
{
    lock_atomic(&ec_busy);
    /* Drain any stale output byte before issuing read command */
    for (uint32_t d = 0U; d < 8U && (ec_inb(ec_cmd_port) & EC_STAT_OBF) != 0U; d++) {
        (void)ec_inb(ec_data_port);
        uacpi_kernel_stall(5U);
    }

    bool ok = false;
    if (ec_wait_ibf_clear()) {
        ec_outb(ec_cmd_port, EC_CMD_READ);
        if (ec_wait_ibf_clear()) {
            ec_outb(ec_data_port, reg);
            if (ec_wait_obf_set()) {
                *out = ec_inb(ec_data_port);
                ok = true;
            }
        }
    }
    unlock_atomic(&ec_busy);
    return ok;
}

static bool ec_write_byte(uint8_t reg, uint8_t val)
{
    lock_atomic(&ec_busy);
    bool ok = false;
    if (ec_wait_ibf_clear()) {
        ec_outb(ec_cmd_port, EC_CMD_WRITE);
        if (ec_wait_ibf_clear()) {
            ec_outb(ec_data_port, reg);
            if (ec_wait_ibf_clear()) {
                ec_outb(ec_data_port, val);
                ok = ec_wait_ibf_clear();
            }
        }
    }
    unlock_atomic(&ec_busy);
    return ok;
}

static uacpi_status ec_opregion_handler(uacpi_region_op op, uacpi_handle op_data)
{
    switch (op) {
        case UACPI_REGION_OP_ATTACH:
        case UACPI_REGION_OP_DETACH:
            return UACPI_STATUS_OK;

        case UACPI_REGION_OP_READ: {
            uacpi_region_rw_data *rw = (uacpi_region_rw_data *)op_data;
            if (rw == NULL || rw->byte_width == 0U || rw->byte_width > 8U) {
                return UACPI_STATUS_INVALID_ARGUMENT;
            }
            uacpi_u64 val = 0ULL;
            for (uint32_t i = 0U; i < (uint32_t)rw->byte_width; i++) {
                uint8_t b = 0U;
                if (!ec_read_byte((uint8_t)((rw->offset + (uint64_t)i) & 0xFFULL), &b)) {
                    return UACPI_STATUS_TIMEOUT;
                }
                val |= ((uacpi_u64)b << (i * 8U));
            }
            rw->value = val;
            return UACPI_STATUS_OK;
        }

        case UACPI_REGION_OP_WRITE: {
            uacpi_region_rw_data *rw = (uacpi_region_rw_data *)op_data;
            if (rw == NULL || rw->byte_width == 0U || rw->byte_width > 8U) {
                return UACPI_STATUS_INVALID_ARGUMENT;
            }
            for (uint32_t i = 0U; i < (uint32_t)rw->byte_width; i++) {
                uint8_t b = (uint8_t)((rw->value >> (i * 8U)) & 0xFFU);
                if (!ec_write_byte((uint8_t)((rw->offset + (uint64_t)i) & 0xFFULL), b)) {
                    return UACPI_STATUS_TIMEOUT;
                }
            }
            return UACPI_STATUS_OK;
        }

        default:
            return UACPI_STATUS_UNIMPLEMENTED;
    }
}

struct ec_crs_ctx {
    uint16_t ports[2];
    size_t   count;
};

static uacpi_iteration_decision on_ec_resource(void *user, uacpi_resource *res)
{
    struct ec_crs_ctx *ctx = (struct ec_crs_ctx *)user;
    if (ctx->count >= 2U) { return UACPI_ITERATION_DECISION_BREAK; }

    if (res->type == UACPI_RESOURCE_TYPE_IO) {
        ctx->ports[ctx->count++] = (uint16_t)res->io.minimum;
    } else if (res->type == UACPI_RESOURCE_TYPE_FIXED_IO) {
        ctx->ports[ctx->count++] = (uint16_t)res->fixed_io.address;
    }
    return (ctx->count >= 2U) ? UACPI_ITERATION_DECISION_BREAK : UACPI_ITERATION_DECISION_CONTINUE;
}

static uacpi_iteration_decision capture_first_node(void *user, uacpi_namespace_node *node, uacpi_u32 depth)
{
    (void)depth;
    uacpi_namespace_node **slot = (uacpi_namespace_node **)user;
    if (*slot == NULL) {
        *slot = node;
        return UACPI_ITERATION_DECISION_BREAK;
    }
    return UACPI_ITERATION_DECISION_CONTINUE;
}

void uacpi_power_early_ec_init(bool verbose)
{
    pwr_verbose = verbose;
    ec_ready = false;
    ec_node = NULL;
    ec_data_port = 0x62U;
    ec_cmd_port  = 0x66U;

    /* Pick up ECDT ports if static ACPI parser found them */
    struct acpi_power_info pi;
    acpi_get_power_info(&pi);
    if (pi.ec_data_port != 0U && pi.ec_cmd_port != 0U) {
        ec_data_port = pi.ec_data_port;
        ec_cmd_port  = pi.ec_cmd_port;
    }

    (void)uacpi_find_devices("PNP0C09", capture_first_node, &ec_node);
    if (ec_node != NULL) {
        struct ec_crs_ctx crs = { .ports = { 0U, 0U }, .count = 0U };
        if (uacpi_for_each_device_resource(ec_node, "_CRS", on_ec_resource, &crs) == UACPI_STATUS_OK &&
            crs.count >= 2U && crs.ports[0] != 0U && crs.ports[1] != 0U) {
            /* ACPI Spec 12.11: first I/O resource is EC_DATA, second is EC_SC */
            ec_data_port = crs.ports[0];
            ec_cmd_port  = crs.ports[1];
        }

        uacpi_status st = uacpi_install_address_space_handler(
            ec_node, UACPI_ADDRESS_SPACE_EMBEDDED_CONTROLLER, ec_opregion_handler, NULL
        );
        if (st == UACPI_STATUS_OK) {
            ec_ready = true;
            pwr_log("  [uacpi] PNP0C09 Embedded Controller handler installed.\n");
            return;
        }
    }

    /* Fallback: if EC was advertised via ECDT/AML but not matched above, attach at root */
    if (pi.ec_present) {
        uacpi_status st = uacpi_install_address_space_handler(
            uacpi_namespace_root(), UACPI_ADDRESS_SPACE_EMBEDDED_CONTROLLER, ec_opregion_handler, NULL
        );
        if (st == UACPI_STATUS_OK) {
            ec_ready = true;
            pwr_log("  [uacpi] Embedded Controller fallback handler installed on root.\n");
        }
    }
}

static bool pkg_get_u64(const uacpi_object_array *arr, size_t idx, uint64_t *out)
{
    if (arr == NULL || idx >= arr->count || arr->objects[idx] == NULL) { return false; }
    uacpi_u64 v = 0ULL;
    if (uacpi_object_get_integer(arr->objects[idx], &v) != UACPI_STATUS_OK) { return false; }
    *out = (uint64_t)v;
    return true;
}

static void evaluate_power_now(void)
{
    bool ac_on = true;
    bool have_ac_eval = false;
    if (ac_node != NULL) {
        uacpi_u64 psr = 1ULL;
        if (uacpi_eval_simple_integer(ac_node, "_PSR", &psr) == UACPI_STATUS_OK) {
            ac_on = (psr != 0ULL);
            have_ac_eval = true;
        }
    }

    bool lid_open = true;
    if (lid_node != NULL) {
        uacpi_u64 lid = 1ULL;
        if (uacpi_eval_simple_integer(lid_node, "_LID", &lid) == UACPI_STATUS_OK) {
            lid_open = (lid != 0ULL);
        }
    }

    bool bat_present = false;
    bool bat_chg = false;
    bool bat_dis = false;
    bool bat_crit = false;
    int32_t bat_pct = -1;
    uint32_t rem_mwh = 0U;
    uint32_t full_mwh = 0U;
    uint32_t rate_mw = 0U;
    uint32_t volt_mv = 0U;

    if (bat_node != NULL) {
        uacpi_u32 sta = 0x1FU;
        (void)uacpi_eval_sta(bat_node, &sta);
        bat_present = ((sta & 0x10U) != 0U);

        if (bat_present) {
            uint64_t power_unit = 0ULL; /* 0 = mWh/mW, 1 = mAh/mA */
            uint64_t design_cap = 0ULL;
            uint64_t full_cap   = 0ULL;
            uint64_t design_mv  = 0ULL;
            bool got_info = false;

            uacpi_object *info_obj = NULL;
            if (uacpi_eval_simple_package(bat_node, "_BIX", &info_obj) == UACPI_STATUS_OK &&
                info_obj != NULL) {
                uacpi_object_array arr;
                if (uacpi_object_get_package(info_obj, &arr) == UACPI_STATUS_OK && arr.count >= 6U) {
                    (void)pkg_get_u64(&arr, 1U, &power_unit);
                    (void)pkg_get_u64(&arr, 2U, &design_cap);
                    (void)pkg_get_u64(&arr, 3U, &full_cap);
                    (void)pkg_get_u64(&arr, 5U, &design_mv);
                    got_info = true;
                }
                uacpi_object_unref(info_obj);
            }

            if (!got_info) {
                info_obj = NULL;
                if (uacpi_eval_simple_package(bat_node, "_BIF", &info_obj) == UACPI_STATUS_OK &&
                    info_obj != NULL) {
                    uacpi_object_array arr;
                    if (uacpi_object_get_package(info_obj, &arr) == UACPI_STATUS_OK && arr.count >= 5U) {
                        (void)pkg_get_u64(&arr, 0U, &power_unit);
                        (void)pkg_get_u64(&arr, 1U, &design_cap);
                        (void)pkg_get_u64(&arr, 2U, &full_cap);
                        (void)pkg_get_u64(&arr, 4U, &design_mv);
                        got_info = true;
                    }
                    uacpi_object_unref(info_obj);
                }
            }

            uacpi_object *bst_obj = NULL;
            if (uacpi_eval_simple_package(bat_node, "_BST", &bst_obj) == UACPI_STATUS_OK &&
                bst_obj != NULL) {
                uacpi_object_array arr;
                if (uacpi_object_get_package(bst_obj, &arr) == UACPI_STATUS_OK && arr.count >= 4U) {
                    uint64_t st_bits = 0ULL;
                    uint64_t rate    = ACPI_UNKNOWN_U32;
                    uint64_t rem     = ACPI_UNKNOWN_U32;
                    uint64_t mv      = ACPI_UNKNOWN_U32;
                    (void)pkg_get_u64(&arr, 0U, &st_bits);
                    (void)pkg_get_u64(&arr, 1U, &rate);
                    (void)pkg_get_u64(&arr, 2U, &rem);
                    (void)pkg_get_u64(&arr, 3U, &mv);

                    bat_dis  = ((st_bits & BST_DISCHARGING) != 0ULL);
                    bat_chg  = ((st_bits & BST_CHARGING) != 0ULL);
                    bat_crit = ((st_bits & BST_CRITICAL) != 0ULL);
                    if (!have_ac_eval) { ac_on = !bat_dis; }

                    uint64_t eff_mv = (mv != ACPI_UNKNOWN_U32 && mv > 0ULL) ? mv : design_mv;
                    if (eff_mv != ACPI_UNKNOWN_U32 && eff_mv <= 100000ULL) {
                        volt_mv = (uint32_t)eff_mv;
                    }

                    uint64_t denom = (full_cap != 0ULL && full_cap != ACPI_UNKNOWN_U32)
                                         ? full_cap : design_cap;
                    if (rem != ACPI_UNKNOWN_U32 && denom > 0ULL && denom != ACPI_UNKNOWN_U32) {
                        uint64_t pct = (rem * 100ULL + (denom / 2ULL)) / denom;
                        if (pct > 100ULL) { pct = 100ULL; }
                        bat_pct = (int32_t)pct;

                        if (power_unit == 1ULL && volt_mv > 0U) {
                            rem_mwh  = (uint32_t)((rem * (uint64_t)volt_mv) / 1000ULL);
                            full_mwh = (uint32_t)((denom * (uint64_t)volt_mv) / 1000ULL);
                            if (rate != ACPI_UNKNOWN_U32) {
                                rate_mw = (uint32_t)((rate * (uint64_t)volt_mv) / 1000ULL);
                            }
                        } else {
                            rem_mwh  = (uint32_t)rem;
                            full_mwh = (uint32_t)denom;
                            if (rate != ACPI_UNKNOWN_U32) {
                                rate_mw = (uint32_t)rate;
                            }
                        }
                    }
                }
                uacpi_object_unref(bst_obj);
            }
        }
    }

    pwr_cache.ac_online       = ac_on;
    pwr_cache.lid_open        = lid_open;
    pwr_cache.bat_present     = bat_present;
    pwr_cache.bat_charging    = bat_chg;
    pwr_cache.bat_discharging = bat_dis;
    pwr_cache.bat_critical    = bat_crit;
    pwr_cache.bat_pct         = bat_pct;
    pwr_cache.rem_mwh         = rem_mwh;
    pwr_cache.full_mwh        = full_mwh;
    pwr_cache.rate_mw         = rate_mw;
    pwr_cache.voltage_mv      = volt_mv;
    pwr_cache_valid           = true;
    pwr_last_eval_tick        = timer_get_ticks();
}

void uacpi_power_post_ns_init(bool verbose)
{
    pwr_verbose = verbose;
    bat_node = NULL;
    ac_node  = NULL;
    lid_node = NULL;

    (void)uacpi_find_devices("PNP0C0A", capture_first_node, &bat_node);
    (void)uacpi_find_devices("ACPI0003", capture_first_node, &ac_node);
    (void)uacpi_find_devices("PNP0C0D", capture_first_node, &lid_node);

    if (bat_node != NULL || ac_node != NULL || lid_node != NULL) {
        lock_atomic(&pwr_eval_busy);
        evaluate_power_now();
        unlock_atomic(&pwr_eval_busy);
        pwr_log("  [uacpi] Live AML power devices bound.\n");
    }
}

void uacpi_power_populate(struct acpi_power_info *info)
{
    if (info == NULL) { return; }
    info->aml_ready = uacpi_subsystem_is_ready();
    info->lid_open  = true;
    if (ec_ready) {
        info->ec_present   = true;
        info->ec_data_port = ec_data_port;
        info->ec_cmd_port  = ec_cmd_port;
    }
    if (!info->aml_ready || (bat_node == NULL && ac_node == NULL && lid_node == NULL)) {
        return;
    }

    uint64_t now = timer_get_ticks();
    if (!pwr_cache_valid || (now >= pwr_last_eval_tick && (now - pwr_last_eval_tick) >= POWER_CACHE_TICKS)) {
        lock_atomic(&pwr_eval_busy);
        now = timer_get_ticks();
        if (!pwr_cache_valid || (now >= pwr_last_eval_tick && (now - pwr_last_eval_tick) >= POWER_CACHE_TICKS)) {
            evaluate_power_now();
        }
        unlock_atomic(&pwr_eval_busy);
    }

    if (pwr_cache_valid) {
        info->ac_online           = pwr_cache.ac_online;
        info->lid_open            = pwr_cache.lid_open;
        if (bat_node != NULL) {
            info->battery_present     = pwr_cache.bat_present;
            info->battery_pct         = pwr_cache.bat_pct;
            info->battery_charging    = pwr_cache.bat_charging;
            info->battery_discharging = pwr_cache.bat_discharging;
            info->battery_critical    = pwr_cache.bat_critical;
            info->battery_rem_mwh     = pwr_cache.rem_mwh;
            info->battery_full_mwh    = pwr_cache.full_mwh;
            info->battery_rate_mw     = pwr_cache.rate_mw;
            info->battery_voltage_mv  = pwr_cache.voltage_mv;
        }
    }
}
