# ESP32 SDR meter reader

Reads water, gas and electric meters over the air with an Airspy Mini plugged
into an ESP32-S31-Function-CoreBoard-1, and sends the readings to Home Assistant
over MQTT. No computer is involved once the board is flashed.

> **Status:** tested on the board with an Airspy Mini. It receives SCM, SCM+ and
> R900 meters without losing samples, and recovers when the board is reset or
> flashed while receiving.
> The web page, Wi-Fi, MQTT with Home Assistant, updates and the browser installer
> work too.
> **Not yet tested on the board:** IDM meters and an Ethernet connection.

## Will it work with my meters?

It decodes the four common North American 900 MHz broadcast formats:

| Format | Typical meters |
| --- | --- |
| SCM, SCM+ | Itron ERT gas and water modules, Itron Centron electric meters |
| IDM | Itron electric meters |
| R900 | Neptune water meters |

It cannot read meters that encrypt their data or use another system. That
includes most utility "smart grid" mesh electric meters, Sensus FlexNet, Badger
Orion, Landis+Gyr Gridstream and European wireless M-Bus. The quickest way to
find out is to flash the board and see whether your meter's ID shows up.

## What you need

- ESP32-S31-Function-CoreBoard-1 and an Airspy Mini
- An antenna for about 915 MHz (a plain 8 cm / 3.2 in whip is a good start)
- A 5 V USB-C supply of 2 A or more. The Airspy may draw up to 500 mA, which is
  also the limit of the board's USB-A port.
- An MQTT broker, such as the Mosquitto add-on in Home Assistant

| Board connector | Use |
| --- | --- |
| USB-A | Airspy Mini |
| USB-C (either) | Power, flashing and log output |
| Ethernet | Network (recommended; Wi-Fi also works) |

## Install

You need Chrome or Edge on a computer and a USB-C cable that carries data.

1. Open the installer page: **<https://kedube.github.io/esp32-sdr-meter/>**
2. Connect either USB-C port of the board, press **Install or update** and choose
   the board.
3. When the installation is complete, press **Next** and **Connect to Wi-Fi**, and
   choose your network. The board can only use 2.4 GHz networks. With an Ethernet
   cable, skip this.
4. Press **Visit Device**, or open <http://esp32-sdr-meter.local>.

### With the command line instead

The chip is new, so esptool must be recent: 5.1.0 does not know it, 5.7.0 does.

```sh
curl -LO https://kedube.github.io/esp32-sdr-meter/esp32-sdr-meter-full.bin
python3 -m pip install --upgrade esptool
ls /dev/cu.*        # find the port, e.g. /dev/cu.usbmodem1101 or /dev/cu.usbserial-110
esptool --chip esp32s31 -p PORT -b 460800 write-flash 0x0 esp32-sdr-meter-full.bin
```

`full.bin` erases saved settings. If it does not connect, hold **Boot**, press
**Reset**, release **Boot** and retry.

## Set up

1. Plug in the Airspy and its antenna.
2. Open the board's page. **Readings** lists what is left to do.
   If the board is not on your network yet, it opens a Wi-Fi network called
   `SDR-Meter-XXXX` after 25 seconds, or after 3 minutes if it knows a network
   but cannot join it. Phones that join it open the page by themselves; otherwise
   go to <http://192.168.4.1>. Its password is random. The page shows it under
   **Settings**, **Wi-Fi**: write it down. It is also printed in the USB log.
3. Under **Meters**, type what your meter shows right now. The page finds the
   meters whose reading fits, and sets the decimal point. Searching by the ID
   printed on the meter works too, but the number on older dial meters is often
   the serial number and not the ID it sends.
4. Under **Settings**, enter the address of your MQTT broker, press **Test
   connection**, then **Save**.

Each meter then appears in Home Assistant as a device of its own, and can be
selected in the Energy dashboard. Besides the reading, it has sensors for the
meter's radio ID and for when it was last seen. Water meters with an R900 radio
also have a *Leak warning*.

The board gets the time for *Last seen* from `pool.ntp.org`. If your network does
not let it out, *Last seen* stays unknown and everything else still works.

Names, units, meters and the gain change right away. Wi-Fi, MQTT and the bandwidth
need a restart, which **Save** does for you.

One electric meter may appear twice, as SCM and IDM, with different scales. Add
only one of them.

## Update

Download
[esp32-sdr-meter-app.bin](https://kedube.github.io/esp32-sdr-meter/esp32-sdr-meter-app.bin),
open **Settings**, **Software update** on the board's page, and choose the file.
Settings are kept. If the new version does not start,
the board goes back to the previous one by itself. The installer page can update
too, as long as you leave "Erase device" off.

Older versions and what changed in each are under
[Releases](https://github.com/kedube/esp32-sdr-meter/releases). You go back to one
the same way.

Updating from version 0.1.0 takes the installer page once, because 0.1.0 had no
room for a second copy.

Version 0.4.0 gives each meter its own device in Home Assistant. After updating to
it, restart Home Assistant or reload its MQTT integration once; until then, all
readings go by the name *SDR Meter Reader*. They keep their entity IDs and history.
The *leak* sensor of a water meter is replaced by *Leak warning*, so change
automations that use it.

## Look and health

**Settings**, **Appearance** switches between light, dark and automatic, which
follows your device. Each browser remembers its own choice.

**System** shows how busy the board is: both processors, memory, storage and the
temperature inside the chip, and why it last restarted. Problems also appear on
**Readings**. About 85% of the main memory in use is normal, because the radio
reserves most of it at the start.

Home Assistant gets the same values every minute, as diagnostic sensors of the
device *SDR Meter Reader*. For an alert, use the *Health problem* sensor: it turns
on when the board is too hot, almost out of memory, or restarted because of weak
power or a fault. Its `details` attribute says which. To hear about a board that
is off, watch for *unavailable*.

## Page password

Without one, anyone on your network can open the page and change the settings. Set
one under **Settings**. The connection is not encrypted, so do not reuse a password
from somewhere else. If you forget it, connect the board over USB, open **Logs &
Console** in the installer (or any serial terminal) and type `reset-password`.

## If something is wrong

| Symptom | Try |
| --- | --- |
| "Waiting for Airspy" | Reseat the dongle; use a stronger power supply |
| "Airspy is not responding" | Unplug the dongle and plug it in again. The board cannot switch its power off. |
| Less than 98% of samples received | Change the bandwidth from 6 MHz to 3 MHz |
| Clipping above 0.5% | Lower the gain |
| No meters at all | Raise the gain, move the antenna to a window, wait 15 minutes |
| Some meters missing | Try another center frequency between 905 and 925 MHz |
| Home Assistant gets no readings | Press **Test connection** under **Settings**; it says what is wrong |

Stored Wi-Fi, MQTT and page passwords are never shown on the page. The Wi-Fi and
MQTT passwords are kept unencrypted in the board's flash.

## MQTT topics

| Topic | Content |
| --- | --- |
| `esp32-sdr-meter/status` | `online` or `offline` |
| `esp32-sdr-meter/meter/<protocol>_<id>` | Latest reading as JSON, retained |
| `esp32-sdr-meter/receiver` | Receiver health, every minute |
| `esp32-sdr-meter/system` | Health of the board, every minute |

A reading is sent when it changes, and otherwise every 5 minutes while the meter is
heard. Its JSON is also in the attributes of the reading's sensor:

| Field | Content |
| --- | --- |
| `value`, `raw` | Reading in your unit, and the number the radio sent |
| `protocol`, `meter_id`, `endpoint_type` | What sent it |
| `last_seen` | When, in UTC; `null` until the board knows the time |
| `snr_db` | Signal quality |
| `tamper` | SCM and SCM+ only |
| `leak_now` | R900 only: leak in the last 24 hours. 0 none, 1 on and off, 2 continuous |
| `backflow` | R900 only: reverse flow in the last 35 days. 0 none, 1 a little, 2 a lot |
| `leak`, `no_use` | R900 only: days with a leak and days without use in the last 35, as the radio's code: 0 none, 1 for 1–2 days, 2 for 3–7, 3 for 8–14, 4 for 15–21, 5 for 22–34, 6 for all |

## Build

Needs [ESP-IDF v6.1.1](https://docs.espressif.com/projects/esp-idf/en/v6.1.1/esp32s31/get-started/index.html).

```sh
. ~/esp/esp-idf/export.sh
tools/make_image.sh      # writes dist/
```

`dist/` then holds the images and a complete installer page. To use it, run
`python3 -m http.server 8000 --directory dist` and open <http://localhost:8000>.
Opening the file directly does not work, because browsers only allow USB access on
`localhost` and `https://` pages.

The decoder in `components/amr_decoder` is plain C and is tested on a PC:

```sh
cmake -S test/host -B build-host && cmake --build build-host && ctest --test-dir build-host
```

`tools/iq_to_airspy.py` converts `.cu8` recordings so that
`build-host/decode_file` can decode them.

### Releases

GitHub builds and tests every push; the files are attached to each run under
[Actions](https://github.com/kedube/esp32-sdr-meter/actions). To release a version:

1. Put the new number in `version.txt` and commit it to `main`.
2. Tag that commit with the same number and push the tag, e.g.
   `git tag v0.4.1 && git push origin v0.4.1`. GitHub builds it and prepares a draft
   under **Releases**.
3. Install the draft's `esp32-sdr-meter-app.bin` on a board and check that it reads
   meters: GitHub cannot test that.
4. Describe the changes in the draft and press **Publish release**. The installer
   page then changes to the new version by itself.

To make the installer page offer an older version again, run **Publish installer**
under **Actions** with that version's tag.

## How it works

The Airspy sends 12 million 12-bit samples per second (18 MB/s) over USB High
Speed. All supported meters use on-off keying, so the decoder only needs the
signal's energy: it sums squared samples into a 250 kHz envelope, searches that
for the known preambles, slices the packet and checks its checksum. USB and
decoding run on one core, using about half of it, and networking on the other.

The USB-A port stays powered when the board resets, which can leave the Airspy in
a state where it locks up. The board therefore reboots the Airspy each time it is
attached (`main/airspy_attach.c`).

Meters hop between frequencies. The receiver watches one 6 MHz window, so it
catches some of each meter's transmissions, not all of them.

## License

Apache-2.0. See [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
