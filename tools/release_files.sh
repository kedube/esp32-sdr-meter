#!/bin/sh
# SPDX-License-Identifier: Apache-2.0
# Pack dist/ into the files of a GitHub release, in release/.
set -eu
cd "$(dirname "$0")/.."
rm -rf release
mkdir release
cp dist/esp32-sdr-meter-app.bin dist/esp32-sdr-meter-full.bin release/
(cd dist && zip -qrX ../release/esp32-sdr-meter-installer.zip . -x '*.DS_Store')
(cd release && shasum -a 256 esp32-* > SHA256SUMS)
ls -l release
