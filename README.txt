EagleOS 0.2.0 QEMU read-only drive fix

Replace scripts/qemu-test.sh in your EagleOS project with the file in this
archive. The EagleOS image is opened with QEMU snapshot=on. This gives the
virtual machine a temporary writable overlay while leaving the original disk
image unchanged.

Apply from the EagleOS project root:
  unzip -o ~/Downloads/EagleOS-0.2.0-qemu-readonly-fix.zip
  ./run.sh

Shell syntax was checked. QEMU execution was not available for testing here.
