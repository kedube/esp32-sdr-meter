#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# Build the firmware and write the images and the browser installer to dist/.
# Needs ESP-IDF v6.1.1 to be active (". $IDF_PATH/export.sh").
set -eu
cd "$(dirname "$0")/.."
build=${BUILD_DIR:-build}
idf.py -B "$build" -D SDKCONFIG="$build/sdkconfig" build
idf.py -B "$build" merge-bin -o esp32-sdr-meter-full.bin

rm -rf dist
mkdir -p dist/parts
cp "$build/esp32-sdr-meter-full.bin" dist/
cp "$build/esp32-sdr-meter.bin" dist/esp32-sdr-meter-app.bin
cp "$build/bootloader/bootloader.bin" "$build/partition_table/partition-table.bin" "$build/ota_data_initial.bin" dist/parts/
cp -R installer/. dist/
cp LICENSE THIRD_PARTY_NOTICES.md dist/

# The offsets are those in partitions.csv. "name" and "version" have to match
# what main/console.c reports, or the installer does not recognize the board.
cat > dist/manifest.json <<EOF
{
  "name": "SDR Meter Reader",
  "version": "$(cat version.txt)",
  "new_install_prompt_erase": true,
  "builds": [
    {
      "chipFamily": "ESP32-S31",
      "parts": [
        { "path": "parts/bootloader.bin", "offset": $((0x2000)) },
        { "path": "parts/partition-table.bin", "offset": $((0x8000)) },
        { "path": "parts/ota_data_initial.bin", "offset": $((0x1a000)) },
        { "path": "esp32-sdr-meter-app.bin", "offset": $((0x20000)) }
      ]
    }
  ]
}
EOF
(cd dist && shasum -a 256 *.bin parts/*.bin > SHA256SUMS)
ls -l dist dist/parts
