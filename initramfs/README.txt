EagleOS v0.4.0 Initramfs
========================
This archive was loaded into memory by Limine and unpacked into the
writable root RAMFS at boot time.

Try editing or creating files:
  mkdir /tmp
  write /tmp/hello.txt Hello from EagleOS VFS
  cat /tmp/hello.txt
  stat /tmp/hello.txt
  rm /tmp/hello.txt
