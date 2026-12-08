EagleOS v0.7.0 — Persistent Storage & Hardware Acceleration
===========================================================
Key features active right now:
  • PCI bus enumeration (pci / lspci) + VirtIO-blk block driver (/dev/vda)
  • VFS mount table: / (ramfs), /dev (devfs: tty, null, zero), /mnt (ext2)
  • Full read/write ext2 filesystem with POSIX hardlinks (/bin/ln)
  • RAM shadow framebuffer backbuffer (zero slow VRAM reads when scrolling)
  • Fixed piped ls (-1 auto-mode) and child SIGINT Ctrl+C delivery

Try persistent storage across reboots:
  echo "Persisted on ext2!" > /mnt/note.txt
  ln /mnt/note.txt /mnt/note_hardlink.txt
  stat /mnt/note.txt
  reboot
  (after reboot: cat /mnt/note_hardlink.txt)
