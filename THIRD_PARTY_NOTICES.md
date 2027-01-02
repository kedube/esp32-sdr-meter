# Third-party notices

The code in this repository is licensed under Apache-2.0 (see `LICENSE`).

## libairspy

The vendor request numbers and the "linearity" gain table in `main/airspy.c`
come from [libairspy](https://github.com/airspy/airspyone_host):

> Copyright (c) 2013, Michael Ossmann <mike@ossmann.com>
> Copyright (c) 2012, Jared Boone <jared@sharebrained.com>
> Copyright (c) 2014, Youssef Touil <youssef@airspy.com>
> Copyright (c) 2014, Benjamin Vernoux <bvernoux@airspy.com>
> Copyright (c) 2015, Ian Gilmour <ian@sdrsharp.com>
>
> All rights reserved.
>
> Redistribution and use in source and binary forms, with or without modification, are permitted provided that the following conditions are met:
>
> Redistributions of source code must retain the above copyright notice, this list of conditions and the following disclaimer.
> Redistributions in binary form must reproduce the above copyright notice, this list of conditions and the following disclaimer in the documentation and/or other materials provided with the distribution.
> Neither the name of AirSpy nor the names of its contributors may be used to endorse or promote products derived from this software without specific prior written permission.
>
> THIS SOFTWARE IS PROVIDED BY THE COPYRIGHT HOLDERS AND CONTRIBUTORS "AS IS" AND ANY EXPRESS OR IMPLIED WARRANTIES, INCLUDING, BUT NOT LIMITED TO, THE IMPLIED WARRANTIES OF MERCHANTABILITY AND FITNESS FOR A PARTICULAR PURPOSE ARE DISCLAIMED. IN NO EVENT SHALL THE COPYRIGHT HOLDER OR CONTRIBUTORS BE LIABLE FOR ANY DIRECT, INDIRECT, INCIDENTAL, SPECIAL, EXEMPLARY, OR CONSEQUENTIAL DAMAGES (INCLUDING, BUT NOT LIMITED TO, PROCUREMENT OF SUBSTITUTE GOODS OR SERVICES; LOSS OF USE, DATA, OR PROFITS; OR BUSINESS INTERRUPTION) HOWEVER CAUSED AND ON ANY THEORY OF LIABILITY, WHETHER IN CONTRACT, STRICT LIABILITY, OR TORT (INCLUDING NEGLIGENCE OR OTHERWISE) ARISING IN ANY WAY OUT OF THE USE OF THIS SOFTWARE, EVEN IF ADVISED OF THE POSSIBILITY OF SUCH DAMAGE.

## webrtlsdr

`main/rtlsdr.c`, which sets up RTL-SDR radios, is a translation to C of parts of
[webrtlsdr](https://github.com/jtarrio/webrtlsdr) 3.0.7, with changes that are listed at its
top. It is licensed under Apache-2.0 (see `LICENSE`):

> Copyright 2013 Google Inc.
> Copyright 2024 Jacobo Tarrio Barreiro

How the RTL-SDR Blog V4L differs from the V3 was taken from
[librtlsdr](https://osmocom.org/projects/rtl-sdr/wiki), which is under the GNU GPL. None of its
code is included.

## Browser installer

`installer/esp-web-tools` is an unmodified copy of the browser build of
[ESP Web Tools](https://github.com/esphome/esp-web-tools) 10.5.2 (Apache-2.0, see
the `LICENSE` file there). It bundles esptool-js, the Improv Wi-Fi serial SDK and
Material Web (Apache-2.0), Lit (BSD-3-Clause), pako (MIT and Zlib) and tslib (0BSD).

## Meter drawings

The drawings of meters in `main/index.html` are simplified from
[Animated Appliances](https://github.com/kedube/ha-animated-appliances) by the same
author, and are licensed under Apache-2.0 here.

## Meter protocols

The decoder was written for this project from public descriptions of the
protocols. The packet layouts were documented by the
[rtlamr](https://github.com/bemasher/rtlamr) and
[rtl_433](https://github.com/merbanan/rtl_433) projects. Neither project's code
is included.

## Firmware image

Built images also contain ESP-IDF (Apache-2.0 and others) and the components
listed in `main/idf_component.yml`, each under its own license.
