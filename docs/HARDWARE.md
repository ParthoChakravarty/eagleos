# Hardware profile

EagleOS is built for x86_64 UEFI systems and includes built-in kernel support
for the following initial targets:

| Device | Kernel support |
|---|---|
| Dell Latitude 7290 / Intel Core i5-8250U | x86_64, ACPI, Intel P-state |
| Intel UHD 620 | i915 DRM + simpledrm EFI framebuffer + i915 firmware |
| NVMe M.2 | NVMe block driver |
| SATA M.2 / SATA controller | AHCI + libata + SCSI disk |
| Laptop keyboard | i8042 / AT keyboard |
| USB keyboard and storage | xHCI, HID, USB storage, UAS |
| QEMU q35 | AHCI disk, VirtIO block/network, serial console, VirtIO GPU |
| Intel Ethernet | e1000e |
| Intel WLAN | iwlwifi/mac80211; Intel 8265 firmware selected by default |

## Important WLAN note

Latitude 7290 systems may have different WLAN cards depending on factory
configuration or later replacement. This build includes Intel 8265 firmware as
a likely default, but that is not a guarantee for every unit. Before expecting
Wi-Fi to work, check the exact adapter from Fedora with:

```sh
lspci -nnk | grep -A3 -i -E 'network|wireless'
```

If the card is not an Intel 8265, update the corresponding
`BR2_PACKAGE_LINUX_FIRMWARE_IWLWIFI_*` selection in
`configs/eagleos_defconfig`, or select the correct vendor firmware and kernel
driver. The first EagleOS release does not include a Wi-Fi manager or
`wpa_supplicant`; it is a minimal bootable shell, not yet a daily-driver
networking distro.

## Display behavior

This is a text-console OS. The kernel uses the EFI framebuffer/simpledrm path
for the initial screen and includes i915 for Intel graphics and VirtIO GPU
support for QEMU. It does not start Xorg, Wayland, a desktop environment or a
display manager.
