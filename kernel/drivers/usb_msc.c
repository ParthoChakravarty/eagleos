/*
 * EagleOS v0.16.0 — USB Mass Storage (BOT + SCSI, Hot-Plug Ready)
 */
#include <eagleos/usb.h>
#include <eagleos/blkdev.h>
#include <eagleos/console.h>
#include <eagleos/errno.h>
#include <eagleos/part.h>
#include <eagleos/sched.h>
#include <eagleos/serial.h>
#include <eagleos/string.h>
#include <eagleos/vfs.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

#define BOT_CBW_SIGNATURE  0x43425355U
#define BOT_CSW_SIGNATURE  0x53425355U
#define BOT_FLAG_IN        0x80U
#define BOT_FLAG_OUT       0x00U
#define USB_MSC_MAX_CHUNK  32U

struct bot_cbw {
    uint32_t signature;
    uint32_t tag;
    uint32_t data_len;
    uint8_t  flags;
    uint8_t  lun;
    uint8_t  cb_len;
    uint8_t  cb[16];
} __attribute__((packed));

struct bot_csw {
    uint32_t signature;
    uint32_t tag;
    uint32_t data_residue;
    uint8_t  status;
} __attribute__((packed));

_Static_assert(sizeof(struct bot_cbw) == 31U, "BOT CBW must be 31 bytes");
_Static_assert(sizeof(struct bot_csw) == 13U, "BOT CSW must be 13 bytes");

struct usb_msc_drive {
    bool     present;
    uint8_t  slot_id;
    uint8_t  iface_num;
    uint8_t  bulk_in_dci;
    uint8_t  bulk_out_dci;
    uint32_t next_tag;
    volatile uint32_t busy;
    struct blkdev blk;
    struct usb_msc_drive_info info;
};

static struct usb_msc_drive msc_drives[USB_MSC_MAX_DRIVES];

static void msc_log(bool verbose, const char *s)
{
    if (verbose) { console_write(s); }
    else { serial_write(s); }
}

static void msc_delay_ms(uint32_t ms)
{
    if (sched_is_initialized()) {
        sched_sleep_ms(ms);
        return;
    }
    for (uint32_t m = 0U; m < ms; m++) {
        for (uint32_t u = 0U; u < 1000U; u++) {
            uint8_t dummy;
            __asm__ volatile ("inb $0x80, %0" : "=a"(dummy) : : "memory");
        }
    }
}

static void msc_lock(struct usb_msc_drive *d)
{
    while (__atomic_exchange_n(&d->busy, 1U, __ATOMIC_ACQUIRE) != 0U) {
        if (sched_is_initialized()) { sched_yield(); }
        else { __asm__ volatile ("pause" ::: "memory"); }
    }
}

static void msc_unlock(struct usb_msc_drive *d)
{
    __atomic_store_n(&d->busy, 0U, __ATOMIC_RELEASE);
}

static uint32_t rd_be32(const uint8_t *p)
{
    return ((uint32_t)p[0] << 24) |
           ((uint32_t)p[1] << 16) |
           ((uint32_t)p[2] << 8)  |
           (uint32_t)p[3];
}

static void bot_reset_recovery(struct usb_msc_drive *d)
{
    struct usb_setup_packet rst = { 0x21U, 0xFFU, 0U, d->iface_num, 0U };
    (void)xhci_control_xfer(d->slot_id, &rst, NULL, 0U);
    (void)xhci_clear_bulk_halt(d->slot_id, d->bulk_in_dci);
    (void)xhci_clear_bulk_halt(d->slot_id, d->bulk_out_dci);
}

static int bot_scsi_cmd_locked(struct usb_msc_drive *d, const uint8_t *cdb, uint8_t cdb_len,
                               void *data, uint32_t data_len, bool dir_in, uint8_t *csw_status_out)
{
    struct bot_cbw cbw;
    memset(&cbw, 0, sizeof(cbw));
    cbw.signature = BOT_CBW_SIGNATURE;
    cbw.tag       = ++d->next_tag;
    cbw.data_len  = data_len;
    cbw.flags     = dir_in ? BOT_FLAG_IN : BOT_FLAG_OUT;
    cbw.lun       = 0U;
    cbw.cb_len    = cdb_len;
    memcpy(cbw.cb, cdb, cdb_len);

    int rc = xhci_bulk_xfer(d->slot_id, d->bulk_out_dci, &cbw, sizeof(cbw), 2000U);
    if (rc == -EPIPE) {
        (void)xhci_clear_bulk_halt(d->slot_id, d->bulk_out_dci);
        rc = xhci_bulk_xfer(d->slot_id, d->bulk_out_dci, &cbw, sizeof(cbw), 2000U);
    }
    if (rc < (int)sizeof(cbw)) {
        bot_reset_recovery(d);
        return -EIO;
    }

    if (data_len > 0U && data != NULL) {
        uint8_t ep_dci = dir_in ? d->bulk_in_dci : d->bulk_out_dci;
        rc = xhci_bulk_xfer(d->slot_id, ep_dci, data, data_len, 4000U);
        if (rc == -EPIPE) {
            (void)xhci_clear_bulk_halt(d->slot_id, ep_dci);
        } else if (rc < 0) {
            bot_reset_recovery(d);
            return rc;
        }
    }

    struct bot_csw csw;
    memset(&csw, 0, sizeof(csw));
    rc = xhci_bulk_xfer(d->slot_id, d->bulk_in_dci, &csw, sizeof(csw), 2000U);
    if (rc == -EPIPE) {
        (void)xhci_clear_bulk_halt(d->slot_id, d->bulk_in_dci);
        rc = xhci_bulk_xfer(d->slot_id, d->bulk_in_dci, &csw, sizeof(csw), 2000U);
    }
    if (rc < (int)sizeof(csw) || csw.signature != BOT_CSW_SIGNATURE || csw.tag != cbw.tag) {
        bot_reset_recovery(d);
        return -EIO;
    }
    if (csw_status_out != NULL) { *csw_status_out = csw.status; }
    if (csw.status == 2U) {
        bot_reset_recovery(d);
        return -EIO;
    }
    return (csw.status == 0U) ? 0 : -EIO;
}

static void scsi_request_sense_locked(struct usb_msc_drive *d)
{
    uint8_t cdb[6] = { 0x03U, 0U, 0U, 0U, 18U, 0U };
    uint8_t sense[18];
    memset(sense, 0, sizeof(sense));
    (void)bot_scsi_cmd_locked(d, cdb, 6U, sense, sizeof(sense), true, NULL);
}

static void trim_ascii(const uint8_t *src, size_t len, char *dst, size_t cap)
{
    size_t n = (len + 1U < cap) ? len : (cap - 1U);
    for (size_t i = 0U; i < n; i++) {
        uint8_t c = src[i];
        dst[i] = (c >= 0x20U && c <= 0x7EU) ? (char)c : ' ';
    }
    while (n > 0U && dst[n - 1U] == ' ') { n--; }
    dst[n] = '\0';
}

static int usb_msc_read_sectors(struct blkdev *dev, uint64_t lba, size_t count, void *buf)
{
    if (dev == NULL || dev->driver_data == NULL || buf == NULL) { return -EINVAL; }
    if (count == 0U) { return 0; }
    if (lba > 0xFFFFFFFFULL) { return -EINVAL; }

    struct usb_msc_drive *d = (struct usb_msc_drive *)dev->driver_data;
    if (!d->present) { return -ENODEV; }
    msc_lock(d);
    if (!d->present) { msc_unlock(d); return -ENODEV; }

    uint8_t *dst = (uint8_t *)buf;
    size_t done = 0U;
    while (done < count) {
        size_t chunk = count - done;
        if (chunk > USB_MSC_MAX_CHUNK) { chunk = USB_MSC_MAX_CHUNK; }

        uint32_t cur_lba = (uint32_t)(lba + done);
        uint16_t cur_cnt = (uint16_t)chunk;
        uint8_t cdb[10] = {
            0x28U, 0U,
            (uint8_t)(cur_lba >> 24), (uint8_t)(cur_lba >> 16),
            (uint8_t)(cur_lba >> 8),  (uint8_t)(cur_lba & 0xFFU),
            0U,
            (uint8_t)(cur_cnt >> 8),  (uint8_t)(cur_cnt & 0xFFU),
            0U
        };

        int rc = bot_scsi_cmd_locked(d, cdb, 10U, dst + done * d->blk.sector_size,
                                     (uint32_t)(chunk * d->blk.sector_size), true, NULL);
        if (rc != 0) {
            scsi_request_sense_locked(d);
            rc = bot_scsi_cmd_locked(d, cdb, 10U, dst + done * d->blk.sector_size,
                                     (uint32_t)(chunk * d->blk.sector_size), true, NULL);
            if (rc != 0) {
                msc_unlock(d);
                return rc;
            }
        }
        d->info.reads += chunk;
        done += chunk;
    }

    msc_unlock(d);
    return 0;
}

static int usb_msc_write_sectors(struct blkdev *dev, uint64_t lba, size_t count, const void *buf)
{
    if (dev == NULL || dev->driver_data == NULL || buf == NULL) { return -EINVAL; }
    if (count == 0U) { return 0; }
    if (lba > 0xFFFFFFFFULL) { return -EINVAL; }

    struct usb_msc_drive *d = (struct usb_msc_drive *)dev->driver_data;
    if (!d->present) { return -ENODEV; }
    msc_lock(d);
    if (!d->present) { msc_unlock(d); return -ENODEV; }

    const uint8_t *src = (const uint8_t *)buf;
    size_t done = 0U;
    while (done < count) {
        size_t chunk = count - done;
        if (chunk > USB_MSC_MAX_CHUNK) { chunk = USB_MSC_MAX_CHUNK; }

        uint32_t cur_lba = (uint32_t)(lba + done);
        uint16_t cur_cnt = (uint16_t)chunk;
        uint8_t cdb[10] = {
            0x2AU, 0U,
            (uint8_t)(cur_lba >> 24), (uint8_t)(cur_lba >> 16),
            (uint8_t)(cur_lba >> 8),  (uint8_t)(cur_lba & 0xFFU),
            0U,
            (uint8_t)(cur_cnt >> 8),  (uint8_t)(cur_cnt & 0xFFU),
            0U
        };

        void *tx_ptr = (void *)(uintptr_t)(src + done * d->blk.sector_size);
        int rc = bot_scsi_cmd_locked(d, cdb, 10U, tx_ptr,
                                     (uint32_t)(chunk * d->blk.sector_size), false, NULL);
        if (rc != 0) {
            scsi_request_sense_locked(d);
            rc = bot_scsi_cmd_locked(d, cdb, 10U, tx_ptr,
                                     (uint32_t)(chunk * d->blk.sector_size), false, NULL);
            if (rc != 0) {
                msc_unlock(d);
                return rc;
            }
        }
        d->info.writes += chunk;
        done += chunk;
    }

    msc_unlock(d);
    return 0;
}

static const struct blkdev_ops usb_msc_ops = {
    .read_sectors  = usb_msc_read_sectors,
    .write_sectors = usb_msc_write_sectors
};

static bool find_bulk_eps(const struct usb_device_info *dev, uint8_t iface_num,
                          struct usb_endpoint_info *ep_in, struct usb_endpoint_info *ep_out)
{
    bool got_in = false, got_out = false;
    for (uint8_t i = 0U; i < dev->ep_count; i++) {
        const struct usb_endpoint_info *ep = &dev->eps[i];
        if (ep->iface_num != iface_num || (ep->attributes & 0x03U) != 2U) { continue; }
        if ((ep->address & 0x80U) != 0U && !got_in)  { *ep_in  = *ep; got_in  = true; }
        if ((ep->address & 0x80U) == 0U && !got_out) { *ep_out = *ep; got_out = true; }
    }
    return got_in && got_out;
}

struct blkdev *usb_msc_attach_slot(uint8_t slot_id, bool verbose)
{
    struct usb_device_info dev;
    if (!xhci_get_device_by_slot(slot_id, &dev)) { return NULL; }

    for (size_t s = 0U; s < USB_MSC_MAX_DRIVES; s++) {
        if (msc_drives[s].present && msc_drives[s].slot_id == slot_id) {
            return &msc_drives[s].blk;
        }
    }

    int free_idx = -1;
    for (size_t s = 0U; s < USB_MSC_MAX_DRIVES; s++) {
        if (!msc_drives[s].present) { free_idx = (int)s; break; }
    }
    if (free_idx < 0) { return NULL; }

    for (uint8_t k = 0U; k < dev.iface_count; k++) {
        const struct usb_interface_info *ifc = &dev.ifaces[k];
        if (ifc->class_code != USB_CLASS_MSC || ifc->protocol != 0x50U) { continue; }
        if (ifc->subclass != 0x06U && ifc->subclass != 0x05U) { continue; }

        struct usb_endpoint_info ep_in, ep_out;
        memset(&ep_in, 0, sizeof(ep_in));
        memset(&ep_out, 0, sizeof(ep_out));
        if (!find_bulk_eps(&dev, ifc->iface_num, &ep_in, &ep_out)) { continue; }
        if (xhci_set_configuration(dev.slot_id, dev.config_value) != 0) { continue; }

        int in_dci  = xhci_open_bulk(dev.slot_id, ep_in.address, ep_in.max_packet);
        int out_dci = xhci_open_bulk(dev.slot_id, ep_out.address, ep_out.max_packet);
        if (in_dci < 0 || out_dci < 0) { continue; }

        struct usb_msc_drive *d = &msc_drives[free_idx];
        memset(d, 0, sizeof(*d));
        d->slot_id      = dev.slot_id;
        d->iface_num    = ifc->iface_num;
        d->bulk_in_dci  = (uint8_t)in_dci;
        d->bulk_out_dci = (uint8_t)out_dci;

        uint8_t max_lun = 0U;
        struct usb_setup_packet glun = { 0xA1U, 0xFEU, 0U, ifc->iface_num, 1U };
        (void)xhci_control_xfer(dev.slot_id, &glun, &max_lun, 1U);

        uint8_t inq_cdb[6] = { 0x12U, 0U, 0U, 0U, 36U, 0U };
        uint8_t inq[36];
        memset(inq, 0, sizeof(inq));
        if (bot_scsi_cmd_locked(d, inq_cdb, 6U, inq, sizeof(inq), true, NULL) != 0) {
            continue;
        }
        trim_ascii(inq + 8U, 8U, d->info.vendor, sizeof(d->info.vendor));
        trim_ascii(inq + 16U, 16U, d->info.product, sizeof(d->info.product));

        uint8_t tur_cdb[6] = { 0x00U, 0U, 0U, 0U, 0U, 0U };
        bool ready = false;
        for (int tries = 0; tries < 6; tries++) {
            if (bot_scsi_cmd_locked(d, tur_cdb, 6U, NULL, 0U, false, NULL) == 0) {
                ready = true;
                break;
            }
            scsi_request_sense_locked(d);
            msc_delay_ms(40U);
        }
        if (!ready) { continue; }

        uint8_t cap_cdb[10] = { 0x25U, 0U, 0U, 0U, 0U, 0U, 0U, 0U, 0U, 0U };
        uint8_t cap[8];
        memset(cap, 0, sizeof(cap));
        if (bot_scsi_cmd_locked(d, cap_cdb, 10U, cap, sizeof(cap), true, NULL) != 0) {
            continue;
        }
        uint64_t sectors = (uint64_t)rd_be32(cap) + 1ULL;
        uint32_t blk_sz  = rd_be32(cap + 4U);
        if (blk_sz != 512U || sectors < 8ULL) { continue; }

        d->present = true;
        d->blk.name[0] = 'u'; d->blk.name[1] = 's'; d->blk.name[2] = 'b';
        d->blk.name[3] = (char)('0' + (char)free_idx);
        d->blk.name[4] = '\0';
        d->blk.sector_count = sectors;
        d->blk.sector_size  = blk_sz;
        d->blk.read_only    = false;
        d->blk.is_partition = false;
        d->blk.part_scanned = false;
        d->blk.removed      = false;
        d->blk.ops          = &usb_msc_ops;
        d->blk.driver_data  = d;

        strlcpy(d->info.blk_name, d->blk.name, sizeof(d->info.blk_name));
        d->info.present    = true;
        d->info.slot_id    = slot_id;
        d->info.sectors    = sectors;
        d->info.block_size = blk_sz;

        if (blkdev_register(&d->blk)) {
            msc_log(verbose, "  [usb-msc] Online /dev/"); msc_log(verbose, d->blk.name);
            msc_log(verbose, " ("); msc_log(verbose, d->info.vendor);
            msc_log(verbose, " "); msc_log(verbose, d->info.product);
            msc_log(verbose, ")\n");
            return &d->blk;
        }
        d->present = false;
    }
    return NULL;
}

bool usb_msc_detach_slot(uint8_t slot_id)
{
    for (size_t i = 0U; i < USB_MSC_MAX_DRIVES; i++) {
        struct usb_msc_drive *d = &msc_drives[i];
        if (!d->present || d->slot_id != slot_id) { continue; }

        char dev_prefix[32];
        strlcpy(dev_prefix, "/dev/", sizeof(dev_prefix));
        strlcpy(dev_prefix + 5, d->blk.name, sizeof(dev_prefix) - 5U);

        (void)vfs_umount_by_device_prefix(dev_prefix);
        (void)part_remove_children(&d->blk);
        (void)blkdev_unregister(&d->blk);

        msc_lock(d);
        d->present = false;
        d->info.present = false;
        msc_unlock(d);
        return true;
    }
    return false;
}

size_t usb_msc_init(bool verbose)
{
    memset(msc_drives, 0, sizeof(msc_drives));
    if (!xhci_is_online()) { return 0U; }

    size_t bound = 0U;
    size_t ndev = xhci_device_count();
    for (size_t i = 0U; i < ndev; i++) {
        struct usb_device_info dev;
        if (xhci_get_device(i, &dev)) {
            if (usb_msc_attach_slot(dev.slot_id, verbose) != NULL) {
                bound++;
            }
        }
    }
    return bound;
}

void usb_msc_get_summary(struct usb_msc_summary *out)
{
    if (out == NULL) { return; }
    memset(out, 0, sizeof(*out));
    for (size_t i = 0U; i < USB_MSC_MAX_DRIVES; i++) {
        if (msc_drives[i].present) {
            out->drives[out->drive_count++] = msc_drives[i].info;
        }
    }
}
