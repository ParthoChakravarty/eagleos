/*
 * EagleOS v0.16.0 — USB Runtime Hot-Plug, Auto-Mount, & Unified Service Thread
 */
#include <eagleos/usb.h>
#include <eagleos/console.h>
#include <eagleos/ext2.h>
#include <eagleos/fat32.h>
#include <eagleos/part.h>
#include <eagleos/sched.h>
#include <eagleos/serial.h>
#include <eagleos/string.h>
#include <eagleos/timer.h>
#include <eagleos/vfs.h>

#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>

static struct usb_hotplug_stats g_hp_stats;
static bool g_hp_verbose = false;

static void hp_log(bool verbose, const char *s)
{
    if (verbose && !console_is_graphics_mode()) { console_write(s); }
    else { serial_write(s); }
}

static const char *pick_free_usb_mountpoint(bool prefer_mnt)
{
    if (prefer_mnt && !vfs_is_mounted("/mnt")) { return "/mnt"; }
    static const char *const candidates[] = { "/usb", "/usb2", "/usb3", "/usb4" };
    for (size_t i = 0U; i < sizeof(candidates) / sizeof(candidates[0]); i++) {
        if (!vfs_is_mounted(candidates[i])) { return candidates[i]; }
    }
    return NULL;
}

static bool try_mount_blkdev(struct blkdev *bdev, const char *mp, bool skip_eagle_esp, bool verbose)
{
    if (bdev == NULL || mp == NULL || !vfs_is_initialized()) { return false; }

    char devpath[32];
    strlcpy(devpath, "/dev/", sizeof(devpath));
    strlcpy(devpath + 5, bdev->name, sizeof(devpath) - 5U);

    struct vfs_node *ext2_root = ext2_mount(bdev);
    if (ext2_root != NULL) {
        (void)vfs_mkdir("/", mp, 0755U);
        if (vfs_mount(mp, ext2_root, "ext2", devpath) == 0) {
            hp_log(verbose, "[usb] Mounted ext2 at "); hp_log(verbose, mp);
            hp_log(verbose, " ("); hp_log(verbose, devpath); hp_log(verbose, ")\n");
            vfs_node_unref(ext2_root);
            return true;
        }
        vfs_node_unref(ext2_root);
    }

    char label[16];
    label[0] = '\0';
    if (fat32_probe_label(bdev, label, sizeof(label))) {
        if (skip_eagle_esp && strcmp(label, "EAGLE_ESP") == 0) { return false; }
        struct vfs_node *fat_root = fat32_mount(bdev);
        if (fat_root != NULL) {
            (void)vfs_mkdir("/", mp, 0755U);
            if (vfs_mount(mp, fat_root, "fat32", devpath) == 0) {
                hp_log(verbose, "[usb] Mounted fat32 at "); hp_log(verbose, mp);
                hp_log(verbose, " ("); hp_log(verbose, devpath);
                if (label[0] != '\0') { hp_log(verbose, ", "); hp_log(verbose, label); }
                hp_log(verbose, ")\n");
                vfs_node_unref(fat_root);
                return true;
            }
            vfs_node_unref(fat_root);
        }
    }
    return false;
}

static void auto_mount_new_usb_disk(struct blkdev *disk, bool verbose)
{
    if (disk == NULL || !vfs_is_initialized()) { return; }

    size_t pre_parts = blkdev_count();
    size_t nparts = part_scan_device(disk, verbose);

    if (nparts > 0U) {
        for (size_t i = pre_parts; i < blkdev_count(); i++) {
            struct blkdev *part = blkdev_get(i);
            const char *mp = pick_free_usb_mountpoint(false);
            if (mp != NULL) {
                (void)try_mount_blkdev(part, mp, false, verbose);
            }
        }
    } else {
        const char *mp = pick_free_usb_mountpoint(false);
        if (mp != NULL) {
            (void)try_mount_blkdev(disk, mp, false, verbose);
        }
    }
}

void usb_hotplug_mount_boot_storage(size_t pre_usb_blk, bool *mounted_mnt_ext2, bool verbose)
{
    if (!vfs_is_initialized()) { return; }

    bool mnt_done = (mounted_mnt_ext2 != NULL) ? *mounted_mnt_ext2 : vfs_is_mounted("/mnt");
    size_t used_fat_idx = (size_t)-1;

    for (size_t i = pre_usb_blk; i < blkdev_count(); i++) {
        struct blkdev *bdev = blkdev_get(i);
        if (bdev == NULL) { continue; }
        struct vfs_node *ext2_root = ext2_mount(bdev);
        if (ext2_root == NULL) { continue; }

        const char *mp = !mnt_done ? "/mnt" : pick_free_usb_mountpoint(false);
        if (mp == NULL) { vfs_node_unref(ext2_root); break; }

        char devpath[32];
        strlcpy(devpath, "/dev/", sizeof(devpath));
        strlcpy(devpath + 5, bdev->name, sizeof(devpath) - 5U);
        (void)vfs_mkdir("/", mp, 0755U);
        if (vfs_mount(mp, ext2_root, "ext2", devpath) == 0) {
            hp_log(verbose, "[OK] Persistent ext2 filesystem mounted at ");
            hp_log(verbose, mp); hp_log(verbose, " ("); hp_log(verbose, devpath); hp_log(verbose, ").\n");
            if (strcmp(mp, "/mnt") == 0) { mnt_done = true; }
        }
        vfs_node_unref(ext2_root);
    }
    if (mounted_mnt_ext2 != NULL) { *mounted_mnt_ext2 = mnt_done; }

    bool got_data_fat = false;
    for (size_t i = pre_usb_blk; i < blkdev_count(); i++) {
        struct blkdev *bdev = blkdev_get(i);
        if (bdev == NULL) { continue; }
        if (!fat32_probe_label(bdev, NULL, 0U)) { continue; }
        const char *mp = pick_free_usb_mountpoint(false);
        if (mp == NULL) { break; }
        if (try_mount_blkdev(bdev, mp, true, verbose)) {
            got_data_fat = true;
            used_fat_idx = i;
        }
    }

    for (size_t i = pre_usb_blk; i < blkdev_count(); i++) {
        if (i == used_fat_idx) { continue; }
        struct blkdev *bdev = blkdev_get(i);
        if (bdev == NULL) { continue; }
        char lbl[16];
        lbl[0] = '\0';
        if (!fat32_probe_label(bdev, lbl, sizeof(lbl)) || strcmp(lbl, "EAGLE_ESP") != 0) {
            continue;
        }
        const char *mp = got_data_fat ? "/esp" : pick_free_usb_mountpoint(false);
        if (mp != NULL && try_mount_blkdev(bdev, mp, false, verbose)) {
            break;
        }
    }
}

void usb_hotplug_on_device_attached(uint8_t slot_id, bool verbose, bool auto_mount)
{
    struct usb_device_info dev;
    if (!xhci_get_device_by_slot(slot_id, &dev)) { return; }

    g_hp_stats.attach_events++;
    hp_log(verbose, "[usb-hotplug] Attached ");
    hp_log(verbose, (dev.product[0] != '\0') ? dev.product : usb_class_name(dev.dev_class));
    hp_log(verbose, "\n");

    if (dev.dev_class == USB_CLASS_HUB) {
        (void)usb_hub_attach_slot(slot_id, verbose);
        return;
    }
    (void)usb_hid_attach_slot(slot_id, verbose);
    struct blkdev *disk = usb_msc_attach_slot(slot_id, verbose);
    if (disk != NULL && auto_mount) {
        auto_mount_new_usb_disk(disk, verbose);
    }
}

void usb_hotplug_on_device_detached(uint8_t slot_id, bool verbose)
{
    if (slot_id == 0U) { return; }
    struct usb_device_info dev;
    bool have_info = xhci_get_device_by_slot(slot_id, &dev);

    g_hp_stats.detach_events++;
    usb_hub_detach_slot(slot_id);
    usb_hid_detach_slot(slot_id);
    (void)usb_msc_detach_slot(slot_id);
    xhci_disable_slot(slot_id);

    hp_log(verbose, "[usb-hotplug] Detached ");
    hp_log(verbose, (have_info && dev.product[0] != '\0') ? dev.product : "USB device");
    hp_log(verbose, "\n");
}

static void check_root_hub_hotplug(bool verbose)
{
    struct xhci_controller_info ci;
    if (!xhci_get_controller_info(&ci)) { return; }

    uint64_t chg_mask = xhci_take_port_change_mask();
    for (uint8_t p = 1U; p <= ci.max_ports; p++) {
        bool csc = false;
        bool connected = xhci_root_port_connected(p, &csc);
        uint8_t cur_slot = xhci_find_root_port_slot(p);
        bool port_flagged = (p < 64U) && ((chg_mask & (1ULL << p)) != 0ULL);

        if (!connected && cur_slot != 0U) {
            xhci_clear_root_port_csc(p);
            usb_hotplug_on_device_detached(cur_slot, verbose);
        } else if (connected && cur_slot == 0U && (csc || port_flagged)) {
            sched_sleep_ms(50ULL);
            xhci_clear_root_port_csc(p);
            uint8_t new_slot = xhci_enumerate_root_port(p);
            if (new_slot != 0U) {
                usb_hotplug_on_device_attached(new_slot, verbose, true);
            }
        } else if (csc) {
            xhci_clear_root_port_csc(p);
        }
    }
}

static void usb_service_thread(void *arg)
{
    (void)arg;
    uint32_t hp_ticks = 0U;
    for (;;) {
        (void)xhci_poll_events();
        uint64_t now_ms = timer_get_ticks() * (1000ULL / TIMER_HZ);
        usb_hid_tick_repeat(now_ms);

        if (++hp_ticks >= 25U) {
            hp_ticks = 0U;
            check_root_hub_hotplug(g_hp_verbose);
            usb_hub_poll_hotplug(g_hp_verbose);
        }
        sched_sleep_ms(10ULL);
    }
}

bool usb_hotplug_start_thread(bool verbose)
{
    if (!xhci_is_online() || g_hp_stats.thread_online) { return false; }
    g_hp_verbose = verbose;
    int tid = kthread_create("usb-svc", usb_service_thread, NULL, false);
    if (tid > 0) {
        g_hp_stats.thread_online = true;
        return true;
    }
    return false;
}

void usb_hotplug_get_stats(struct usb_hotplug_stats *out)
{
    if (out != NULL) { *out = g_hp_stats; }
}
