#!/usr/bin/env bash
# Build and (with a port) flash the GC2145 bring-up sketch.
#   ./build.sh            build only
#   ./build.sh COM12      build, then flash over the board's USB-OTG port
# Needs arduino-cli with the esp32:esp32 core (2.0.17 tested) and esptool >= 4.8
# (pip install esptool): the watchdog reset is what gets the S3 out of the ROM
# bootloader over its built-in USB.
set -euo pipefail
cd "$(dirname "$0")"
ARDUINO_CLI=${ARDUINO_CLI:-arduino-cli}
FQBN=esp32:esp32:esp32s3:PSRAM=opi,FlashSize=16M,PartitionScheme=app3M_fat9M_16MB,USBMode=hwcdc,CDCOnBoot=cdc
"$ARDUINO_CLI" compile --fqbn "$FQBN" --output-dir build .
[ $# -ge 1 ] || exit 0
B=build/gc2145-esp32s3.ino
CORE=$("$ARDUINO_CLI" config get directories.data)/packages/esp32/hardware/esp32
BOOT_APP0=$(ls -d "$CORE"/*/ | tail -1)tools/partitions/boot_app0.bin
${ESPTOOL:-python -m esptool} --chip esp32s3 -p "$1" -b 921600 --after watchdog-reset write-flash -z \
  0x0 $B.bootloader.bin 0x8000 $B.partitions.bin 0xe000 "$BOOT_APP0" 0x10000 $B.bin
