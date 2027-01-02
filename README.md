![An electric, a gas and a water meter next to the board's web page, which shows the same readings](docs/images/hero.webp)

# ESP32 SDR Meter Reader

Many utility meters broadcast their reading by radio. This firmware turns an
ESP32-S31-Function-CoreBoard-1 and an Airspy Mini or an RTL-SDR into a receiver for them,
and sends your water, gas and electric readings to Home Assistant over MQTT.

**[Install it from your browser](https://kedube.github.io/esp32-sdr-meter/)** ·
[Cards for Home Assistant](#show-your-meters-in-home-assistant) ·
[Releases](https://github.com/kedube/esp32-sdr-meter/releases)

- **Nothing to wire up.** It only listens, and needs no computer, cloud service or
  account with your utility.
- **Finds your meter by its reading.** Type the number your meter shows, and the
  page picks it out of all the meters it hears.
- **Made for Home Assistant.** Each meter becomes a device of its own, ready for the
  Energy dashboard.
- **Tunes itself.** It finds the frequency and gain where your meters are heard best,
  and helps you find the best place for the antenna.
- **Everything in the browser:** installing, setting up, updating with one click and
  checking the board's health.
- **Shows what it hears.** If a meter does not work, record the raw packets around it
  and [report it with the file](#if-a-meter-is-not-read).

> **Status:** tested on the board with an Airspy Mini and SCM, SCM+, IDM and R900
> meters. **Not yet tested on the board:** an RTL-SDR and an Ethernet connection. What
> an RTL-SDR sends was only tried on a computer, with recordings. If you have one, please
> [tell how it went](https://github.com/kedube/esp32-sdr-meter/issues), also if it works.
>
> **Beta, testers wanted:** [wireless M-Bus meters in Europe](#europe-beta) and
> [Badger ORION water meters](#badger-orion-water-meters-beta). Nobody has tried them
> with the board and a real meter yet, so please tell about these, too.

## Screenshots

The board's own page, on a computer or a phone, in light or dark. The meters and
readings in all pictures here are made up.

<picture><source media="(prefers-color-scheme: dark)" srcset="docs/images/readings-dark.webp"><img src="docs/images/readings-light.webp" width="860" alt="Readings page: four meters with the reading, a drawing, the use of the last 24 hours with its peak and a chart per hour, and a notice about a leak"></picture>

| Find your meter | Packets, antenna and tuning |
| --- | --- |
| <picture><source media="(prefers-color-scheme: dark)" srcset="docs/images/meters-dark.webp"><img src="docs/images/meters-light.webp" width="420" alt="Meters page: typing 84213 finds the water meter that shows 84,213.5 gallons"></picture> | <picture><source media="(prefers-color-scheme: dark)" srcset="docs/images/radio-dark.webp"><img src="docs/images/radio-light.webp" width="420" alt="Radio page: a live chart of the packets that come in and how many are of each type, how often each meter is heard at this spot of the antenna, and the result of the automatic tuning"></picture> |
| **Settings** | **System health** |
| <picture><source media="(prefers-color-scheme: dark)" srcset="docs/images/settings-dark.webp"><img src="docs/images/settings-light.webp" width="420" alt="Settings page: Home Assistant, Wi-Fi and IP address on the left, appearance, board, login, HTTPS, backup and update on the right"></picture> | <picture><source media="(prefers-color-scheme: dark)" srcset="docs/images/system-dark.webp"><img src="docs/images/system-light.webp" width="420" alt="System page: processors, memory, storage and temperature on the left, the state of the radio and the network on the right"></picture> |

## Will it work with my meters?

Under **Meters**, **Find a meter**, choose where your meters are. The board listens to
one region at a time.

### North America

It decodes the four common 900 MHz broadcast formats, and one more as a beta:

| Format | Typical meters |
| --- | --- |
| SCM, SCM+ | Itron ERT gas and water modules, Itron Centron electric meters |
| IDM, NetIDM | Itron electric meters. NetIDM is for homes that also feed power back. |
| R900 | Neptune water meters |
| ORION (beta) | Badger water meters. See [below](#badger-orion-water-meters-beta). |

The IDs of these formats are plain numbers. If the number on your meter contains
letters, look for another one on its radio module. If there is none, the meter
probably uses another system.

It cannot read meters that encrypt their data or use another system. That includes
most utility "smart grid" mesh electric meters, Sensus FlexNet and Landis+Gyr
Gridstream. The quickest way to find out is to flash the board and see whether your
meter's ID shows up. If it does not, see
[If a meter is not read](#if-a-meter-is-not-read).

### Badger ORION water meters (beta)

Turn on **Also listen to Badger ORION water meters** under **Meters**, **Find a
meter**. There are two kinds:

- **ORION**, the older one, always sends on 916.45 MHz. The board only hears it with a
  center frequency near that, such as 915.5 MHz. The page offers to change it.
- **ORION Endpoint** changes its frequency all the time, over a wider range than the
  board can hear at once. It catches some of the messages, so readings may arrive less
  often.

An older ORION does not send its whole serial number, so its ID may differ from the
number on it. Search for what the meter shows instead. Cellular ORION endpoints cannot be
read.

### Europe (beta)

The board reads **wireless M-Bus** meters that broadcast on 868.95 MHz (modes T1 and
C1): many water, heat and gas meters, heat cost allocators on radiators, and a few
electric meters. Most European electric meters report over the power line or the mobile
network instead.

| Can be read | |
| --- | --- |
| Meters that follow the standard (OMS), of any maker | Encrypted ones with their key |
| Kamstrup | With the key |
| Techem, Diehl (also Hydrometer and Sappel, IZAR radio), Apator, Qundis, Zenner | The makers' own formats of common models |

It cannot read meters in modes S1 or N, or meters that use LoRaWAN, Sigfox, NB-IoT or
wired M-Bus.

1. Under **Meters**, **Find a meter**, choose **Europe (beta)** and press **Save**.
2. Type at least three digits of the number that is printed on the meter, often below a
   bar code, and press **Add**. The list shows the maker, what the meter measures, and
   whether the board can read it.
3. If it says *Encrypted, needs a key*, enter the meter's key and press **Save**. It has
   32 digits, 0 to 9 and A to F. Ask the company that reads the meter, or your landlord.
   The board tries it at once with the latest message, and says if it does not fit.

Good to know:

- **Give it time.** Some meters only send during the day or on working days, to save
  their battery.
- **Your neighbors' readings stay private.** The board shows which meters it hears, but
  readings only of those that you have added. Add only your own: in some countries you
  may not receive messages that are not meant for you.
- A meter keeps its key when you change other things. The key is never shown again, and
  a [backup](#restore-everything-from-a-backup) has an empty field for it. Like the
  passwords, it is stored unencrypted in the board's flash.
- Use an antenna for 868 MHz.

**Warnings.** If a meter reports a problem, its card says so, and Home Assistant gets a
sensor for it: a low battery, a leak, a burst pipe, no water in the meter, water running
backwards, tampering, or a fault. A low battery and a fault are part of the standard. The
others are known for common models of Kamstrup, Diehl (IZAR), Apator, Engelmann, Zenner
and a few more. *No leak* on a card means that this meter would tell.

**Your last bill.** Many meters also send the reading of the last billing date or of the
end of a month. The card shows it with its date and what you have used since. Some
allocators on radiators send the temperature of the room as well.

### Meters that the board cannot read

[wmbusmeters](https://github.com/wmbusmeters/wmbusmeters) knows many more meters. It runs
on a computer or as an add-on in Home Assistant, and the board can be its receiver:

1. Add the meter under **Meters**, although it says *Unknown format*.
2. Under **Settings**, **Home Assistant**, turn on **Also pass on the raw messages of your
   meters** and press **Save**.
3. Let wmbusmeters listen to them, with the address and login of your MQTT broker:

   ```
   device=hex:CMD(/usr/bin/mosquitto_sub -h 192.168.1.10 -u USER -P PASSWORD -t esp32-sdr-meter/raw/#)
   ```

Encrypted messages stay encrypted, so wmbusmeters needs the meter's key too. The board only
passes on meters that you have added, never those of your neighbors. The messages have the
form that wmbusmeters describes, but nobody has tried the two together yet.

### Homes with solar panels

In North America, a meter that counts in both directions sends two readings under one ID. **Find a
meter** lists them as *power used* and *power fed back*. Add both, and choose them in
the Energy dashboard as grid consumption and return to grid.

This follows what others have found out about such meters and has not been tested with
one yet. If your numbers do not fit, please
[report it](https://github.com/kedube/esp32-sdr-meter/issues).

In Europe, such a meter has one entry, and an additional sensor *Energy returned*.

## What you need

- ESP32-S31-Function-CoreBoard-1
- A radio:
  - An Airspy Mini, or
  - an RTL-SDR Blog V3 or V4L. The V4, and others with an R820T, R820T2 or R860 tuner,
    should work, too. See [Airspy or RTL-SDR](#airspy-or-rtl-sdr).
- An antenna for about 915 MHz, or 868 MHz in Europe (a plain whip of 8 cm / 3.2 in is
  a good start for both)
- A 5 V USB-C supply of 2 A or more. An Airspy may draw up to 500 mA, which is
  also the limit of the board's USB-A port. An RTL-SDR draws about 300 mA.
- An MQTT broker, such as the Mosquitto add-on in Home Assistant

| Board connector | Use |
| --- | --- |
| USB-A | Airspy or RTL-SDR |
| USB-C (either) | Power, flashing and log output |
| Ethernet | Network (recommended; Wi-Fi also works) |

### Airspy or RTL-SDR

The board uses whichever is plugged in, and there is nothing to set. To swap them, unplug one
and plug in the other, then run **Automatic tuning** under **Radio**, as the best gain is
a different one.

- **An RTL-SDR hears 2.4 MHz at a time**, an Airspy up to 6 MHz. Most meters in North
  America change their frequency with every message, so an RTL-SDR hears fewer of them. As
  they send often, that should still be enough if the signal is good. Meters in Europe stay
  on one frequency, so there it makes no difference.
- **Bias tee**: *Power an external amplifier* also works with the RTL-SDR Blog V3 and V4L.
  Leave it off unless you have an amplifier that needs it, as it puts 4.5 V on the antenna
  socket.
- **RTL-SDR Blog V4L**: the board knows it by the maker and product names that are stored in
  it. If you changed them with `rtl_eeprom`, set them back to `RTLSDRBlog` and `Blog V4L`, or
  it hears nothing. The serial number does not matter.
- **Airspy Mini**: the firmware that it comes with works. There is also a
  [more robust one](#airspy-mini-firmware-optional).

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

1. Plug the Airspy or RTL-SDR with its antenna into the USB-A port.
2. Open the board's page. **Readings** lists what is left to do.
   If the board is not on your network yet, it opens a Wi-Fi network called
   `SDR-Meter-XXXX` after 25 seconds, or after 3 minutes if it knows a network
   but cannot join it. Phones that join it open the page by themselves; otherwise
   go to <http://192.168.4.1>. Its password is random. The page shows it under
   **Settings**, **Wi-Fi**: write it down. It is also printed in the USB log.
3. Under **Meters**, type what your meter shows right now. The page finds the
   meters whose reading fits, and sets the decimal point. Searching by the ID
   printed on the meter works too, but the number on older dial meters is often
   the serial number and not the ID it sends. In Europe, it is
   [a little different](#europe-beta).
4. Under **Settings**, enter the address of your MQTT broker, press **Test
   connection**, then **Save**.

Each meter then appears in Home Assistant as a device of its own, and can be
selected in the Energy dashboard. Besides the reading, it has sensors for the
meter's radio ID and for when it was last seen. Water meters with an R900 or ORION
Endpoint radio also have a *Leak warning*. European meters have sensors for whatever else
they send, such as warnings, the reading of the last bill, power, flow and temperatures.

To change the order of your meters, press **Edit** on one of them under **Meters**, then
**Move up** or **Move down**.

Names, units, meters, their keys and the gain change right away. The network, MQTT,
HTTPS, the board's name, the time server, the bandwidth and where your meters are need a
restart, which **Save** does for you.

One electric meter may appear twice, as SCM and IDM, with different scales. Add
only one of them.

## Get the best reception

All of this is on the **Radio** page. Add your meters first, so that it knows which
ones matter.

**Packet statistics** shows live how many packets the board reads, also from your
neighbors' meters: a chart of the last five minutes, and how many are of each type.
Changes of the antenna or the gain show within seconds.

**Antenna placement** counts how often each of your meters is heard. Move the antenna, press
**New spot** and wait about two minutes. The page then says whether this spot is
better than the best one before. The more often a meter is heard, the fresher its
reading in Home Assistant; once a minute is plenty.

**Automatic tuning** listens on different frequencies and gains and keeps the best.
It takes about 40 minutes, or an hour with 3 MHz bandwidth or an RTL-SDR, and works without the
page being open. In Europe, where the frequency is fixed, it only tries gains and takes
about half an hour. Readings may arrive less often meanwhile. Nothing changes if you
stop it or if nothing is clearly better, and one button goes back to the settings
from before.

## Other settings

All of these are on the **Settings** page. Press a line to open it.

- **Board, Name** changes the address of the page and the name in Home Assistant:
  *Garage reader* is at `http://garage-reader.local`. If you have two boards, give
  each its own name and, under **Home Assistant**, **Advanced**, its own base topic.
- **Board, Time server** is where the board gets the time for *Last seen* from,
  normally `pool.ntp.org`. If your network blocks that, enter one that works, often
  your router. Without the time, *Last seen* stays unknown and everything else works.
- **IP address** gives the board a fixed address. See [Fixed IP address](#fixed-ip-address).
- **HTTPS** encrypts the connection to the page. See [HTTPS](#https).
- **Home Assistant, Advanced, Certificate** is for brokers that encrypt with a
  certificate of your own. Start the broker's address with `mqtts://` and paste the
  certificate that signed the broker's, often called `ca.crt`, or the broker's own if
  it is self-signed. The broker's certificate must name the address that you enter.
  **System**, **Radio and network** then shows that the connection is encrypted.
- **Backup** saves everything but the passwords to a file, and loads it again, on
  this board or another one. The file contains your meter IDs and your network's name.
  See [Restore everything from a backup](#restore-everything-from-a-backup).

### Fixed IP address

Normally the router gives the board its address, and `esp32-sdr-meter.local` always
leads to it. If that name does not work in your network, or you want an address that
never changes, choose **Fixed** under **Settings**, **IP address**. The page fills in
what the board uses now.

- The router must not give the address to another device. Reserve it in the router, or
  take one outside the range that it gives out. The board refuses an address that
  another device uses at that moment.
- It is for Wi-Fi or for the Ethernet cable, whichever you choose. The other one stays
  automatic.
- After saving, open the page at the new address within 5 minutes. Otherwise the board
  goes back to an automatic address, so that a wrong entry cannot lock you out.
- When you move the board to another Wi-Fi network over USB, it uses an automatic
  address again.

If you cannot reach the board any more, for example with a new router, connect it over
USB, open **Logs & Console** in the installer and type `reset-address`.

### Restore everything from a backup

The backup has an empty field for each password. To set up a board completely from the
file, open it in a text editor and type them between the quotes:

```json
"wifi_ssid": "Home",
"wifi_pass": "your Wi-Fi password",
"mqtt_uri": "mqtt://192.168.1.10",
"mqtt_user": "meters",
"mqtt_pass": "your MQTT password",
"page_user": "",
"page_pass": "your password for the board's page",
```

Then choose the file under **Settings**, **Backup**, **Load from a file** and press
**Save**. Leave a field empty to enter that password on the page instead, or to keep
the one that the board has. Write `\"` for a quote in a password and `\\` for a
backslash. The charts of the last 24 hours are not in the backup.

If the page uses [your own certificate](#https), the file also has a field `https_key`.
Paste the private key there just as it is in its file.

A fixed IP address is in the backup, too. If you load it on a second board, give that
one another address.

An encrypted meter has an empty field `key`, for its key.

Anyone who can read the edited file knows your passwords and keys, so keep it in a safe place or
empty the fields again.

## Show your meters in Home Assistant

The readings work with any card. For a drawing of the meter itself, with your
reading on its display, use the utility meter cards from
**[Animated Appliances](https://github.com/kedube/ha-animated-appliances)**:

<picture><source media="(prefers-color-scheme: dark)" srcset="docs/images/cards-dark.webp"><img src="docs/images/cards-light.webp" alt="Electric, gas and water meter cards with today, yesterday, the reading, the meter ID and a chart of the last 14 days"></picture>

| Card | Draws |
| --- | --- |
| `custom:revelo-meter-card` | Landis+Gyr Revelo electric meter |
| `custom:ac250-gas-meter-card` | Sensus R-275 or American Meter AC-250 gas meter |
| `custom:neptune-water-meter-card` | Neptune E-Coder water meter, with its leak and reverse-flow checks |

1. [Install the cards](https://github.com/kedube/ha-animated-appliances#install),
   version 1.30 or newer.
2. Add one to a dashboard. It finds your meter by itself:

   ```yaml
   type: custom:neptune-water-meter-card
   ```

If you have two meters of the same kind, choose one in the card's `device` setting.
The use right now is an estimate from the last few readings. More under
[Meters read by radio](https://github.com/kedube/ha-animated-appliances#meters-read-by-radio).

## Get an alert

Three examples for Home Assistant. Replace the entity IDs with yours. To get the
message on your phone, replace `persistent_notification.create` with the action of your
phone, such as `notify.mobile_app_my_phone`.

To add an automation, open **Settings**, **Automations & scenes**, create an empty
automation, choose **Edit in YAML** in its menu, and paste the example.

### Water used at night

If the reading rises while everybody sleeps, something may be leaking. This compares
it at 2 and at 5 o'clock. Allow for what is normal, such as an ice maker or a water
softener: here, up to 1 gallon.

```yaml
alias: Water used at night
triggers:
  - trigger: time
    at: "02:00:00"
conditions:
  - "{{ has_value('sensor.water_meter') }}"
actions:
  - variables:
      before: "{{ states('sensor.water_meter') | float }}"
  - delay: "03:00:00"
  - condition: "{{ has_value('sensor.water_meter') }}"
  - variables:
      used: "{{ (states('sensor.water_meter') | float - before) | round(1) }}"
  - condition: "{{ used > 1 }}"
  - action: persistent_notification.create
    data:
      title: Water used at night
      message: "{{ used }} gallons between 2 and 5 o'clock"
```

### Water running for hours

Add this to `configuration.yaml` and restart Home Assistant. It creates the sensor
*Water running*, which turns off when the reading has not changed for 20 minutes:

```yaml
template:
  - triggers:
      - trigger: state
        entity_id: sensor.water_meter
        not_from: [unknown, unavailable]
        not_to: [unknown, unavailable]
    binary_sensor:
      - name: Water running
        device_class: running
        state: "on"
        auto_off: "00:20:00"
```

Then add the automation:

```yaml
alias: Water running for hours
triggers:
  - trigger: state
    entity_id: binary_sensor.water_running
    to: "on"
    for: "02:00:00"
actions:
  - action: persistent_notification.create
    data:
      title: Water has been running for 2 hours
      message: Look for an open tap, a running toilet or a broken pipe.
```

A Neptune water meter looks for leaks by itself. Use its *Leak warning* sensor, too.

### The board needs attention

This tells you when the board has a problem or no longer hears one of your meters, and
when it is off:

```yaml
alias: Meter reader needs attention
triggers:
  - trigger: state
    entity_id: binary_sensor.sdr_meter_reader_health_problem
    to: ["on", unavailable]
    for: "00:10:00"
actions:
  - action: persistent_notification.create
    data:
      title: The meter reader needs attention
      message: >-
        {{ state_attr('binary_sensor.sdr_meter_reader_health_problem', 'details')
           or 'It is off or not connected.' }}
```

## Update

When there is a new version, the board's page says so. Press **Install version …**
under **Settings**, **Software update**. Settings are kept. If the new version does not
start, the board goes back to the previous one by itself.

Your browser asks the installer page for the newest version, at most twice a day, also
while the page stays open. The board itself never does. Without internet, or to go
back to an older version, download `esp32-sdr-meter-app.bin` from
[Releases](https://github.com/kedube/esp32-sdr-meter/releases), which also say what
changed, and choose it under **Install from a file**.

Versions before 0.5.0 have no install button, so choose the file once to get to 0.5.0.
The installer page can update too, as long as you leave "Erase device" off.

Updating from version 0.1.0 takes the installer page once, because 0.1.0 had no
room for a second copy.

Version 0.4.0 gives each meter its own device in Home Assistant. After updating to
it, restart Home Assistant or reload its MQTT integration once; until then, all
readings go by the name *SDR Meter Reader*. They keep their entity IDs and history.
The *leak* sensor of a water meter is replaced by *Leak warning*, so change
automations that use it.

## Look and health

**Readings** shows each meter with its use during the last 24, 12 or 6 hours. Point at
a bar of the chart, or touch it, to see the use of that hour in place of the total. The
board keeps these 24 hours when it restarts; Home Assistant keeps the long history. The
small bars at the top of each meter show how strong its signal is. A weak one is fine as
long as the meter is heard often.

The two buttons at the top switch between cards and a list. A phone starts with the
list, because it shows all meters at once. Press a meter there to open its chart. If a
water meter with an R900 radio reports a leak, a notice appears at the top. Press it to
see which meter and what to look for.

The moon or sun at the top switches between dark and light. **Settings**,
**Appearance** can also follow your device. Each browser remembers its own choices.

**System** shows how busy the board is: both processors, memory, storage and the
temperature inside the chip. It also shows the state of the radio, the network and the
connection to Home Assistant with its encryption, and why the board last restarted. Problems also appear on
**Readings**. About 85% of the main memory in use is normal, because the radio
reserves most of it at the start. You can also restart the board there.

Home Assistant gets the same values every minute, as diagnostic sensors of the
device *SDR Meter Reader*. For [an alert](#the-board-needs-attention), use the *Health
problem* sensor. It turns on when:

- the board is too hot, almost out of memory, or restarted because of weak power or a
  fault
- the radio does not receive, or no longer hears any meters
- one of your meters has not been heard for 3 hours, or longer if it is rarely heard

Its `details` attribute says which. To hear about a board that is off, watch for
*unavailable*.

If the radio suddenly hears nothing at all for 10 minutes, the board restarts it by
itself, before it reports a problem.

## Airspy Mini firmware (optional)

In Airspy's official firmware, a failed USB transfer can hang the dongle until you
unplug it. The board works around this by restarting the dongle each time it
connects, so you do not have to change anything.

[Pull request #27](https://github.com/airspy/airspyone_firmware/pull/27) by Bertold
Van den Bergh fixes the cause and adds a watchdog that restarts a stuck dongle. It
was tested here with the board's workaround turned off: the dongle recovered from
all 40 resets and reflashes of the board, and heard the meters as well as before.

> **At your own risk:** Airspy has not accepted this change yet. If writing it goes
> wrong, you have to open the dongle and move a jumper to recover it.

Plug the dongle into a computer. You need `arm-none-eabi-gcc`, Python with
`GitPython`, and `airspy_spiflash` from
[Airspy's host tools](https://github.com/airspy/airspyone_host). Build the tested
version and write it:

```sh
git clone https://github.com/airspy/airspyone_firmware.git
cd airspyone_firmware
git fetch origin pull/27/head
git checkout c0da065
make -C libopencm3 lib && make
airspy_spiflash -w airspy_rom_to_ram/airspy_rom_to_ram.bin
```

Then plug the dongle back into the board. **System**, **Radio and network** shows the
firmware it runs. To go back, write the `airspy_rom_to_ram.bin` of an
[official release](https://github.com/airspy/airspyone_firmware/releases) the same
way. Airspy describes
[writing and recovery](https://github.com/airspy/airspyone_firmware/wiki/Linux-how-to-flash-airspy-firmware)
in more detail.

### A newer alternative

The author of that pull request now also develops
[lpc4370sdr](https://github.com/BertoldVdb/lpc4370sdr), a separate firmware for the
Airspy Mini with further USB fixes. In a direct comparison here it heard the meters
just as well, and it works with the board without any changes. It has been tested
less than the pull request, and there are no finished releases yet. The same risk
applies.

It needs GNU make 4.2 or later; the one that comes with macOS is too old.
`DEBUG_REQUESTS=0` leaves out commands that let a connected computer run code on the
dongle.

```sh
git clone https://github.com/BertoldVdb/lpc4370sdr.git
cd lpc4370sdr
git checkout 27c2ff7
make -C fw DEBUG_REQUESTS=0
airspy_spiflash -w fw/fw_bin/lpc4370sdr_fw.bin
```

Its 10 and 12 MHz bandwidths do not help here: at 12 MHz the decoder read fewer than
half as many messages as at 6 MHz.

## Login

Without a password, anyone on your network can open the page, change the settings and
install other firmware. Set one under **Settings**, **Login**, with a user name if you
like. Without [HTTPS](#https), others on your network could read the password, so do not
reuse one from somewhere else. Never make the board reachable from the internet.

Without a password, the page only opens under the board's IP address and under names
that exist only in home networks, such as `esp32-sdr-meter.local`. This keeps out web
sites that try to reach the board through your browser. To use another name, for
example behind a reverse proxy, set a password first.

Updates are checked for damage, but they are not signed. Install only files from this
project or ones that you have built yourself.

If you change the address of the MQTT broker or its user name, enter the MQTT password
again. The board does not send a saved password to another broker.

If you forget the login, connect the board over USB, open **Logs & Console** in the
installer (or any serial terminal) and type `reset-password`. This removes the user
name and the password.

## HTTPS

HTTPS encrypts the connection to the board's page, so that nobody else on your network
can read your password or the settings. It is off at first. Turn it on under
**Settings**, **HTTPS**:

- **On** uses a certificate that the board makes itself. Browsers do not know it and
  warn that the connection is not private. It is encrypted all the same: choose to
  continue, often under *Advanced*. The board makes a new certificate every two years
  or so, and when its name or fixed address changes; your browser then warns again.
- **My certificate** is for browsers that trust the authority that signed it, for example
  your own one or Let's Encrypt. Paste the certificate, then any intermediate ones, and
  the private key without a password. The certificate must name the address that you
  open. The board does not renew it, but its page tells you two weeks before it expires.
  Use an EC key if you can: with an RSA key of 4096 bits, each connection takes about
  2 seconds to open instead of less than half a second.

HTTPS does not replace the [login](#login): without a password, anyone on your network
can still open the page. The old `http://` address leads to the encrypted page. Programs
that use the board directly, such as a script that reads `/api/status`, must use
`https://` themselves. The board's own Wi-Fi network for the first set-up stays without
HTTPS, because phones do not open such a page there.

If the encrypted page does not open any more, connect the board over USB, open **Logs &
Console** in the installer and type `reset-https`. This turns HTTPS off. `help` lists all
commands.

## If something is wrong

| Symptom | Try |
| --- | --- |
| "Waiting for a radio" | Reseat the Airspy or RTL-SDR; use a stronger power supply |
| "The radio is not responding" | Unplug it and plug it in again. The board cannot switch its power off. If it keeps happening with an Airspy, see [Airspy Mini firmware](#airspy-mini-firmware-optional). |
| "RTL-SDR with a tuner that is not supported" | Unplug it and plug it in again. If that does not help, it has another tuner, such as an E4000 or FC0012, and cannot be used. |
| An RTL-SDR Blog V4L hears nothing | See [Airspy or RTL-SDR](#airspy-or-rtl-sdr) |
| Less than 98% of samples received | With an Airspy, change the bandwidth from 6 MHz to 3 MHz |
| Clipping above 0.5% | Lower the gain |
| No meters at all | Raise the gain, move the antenna to a window, wait 15 minutes |
| Some meters missing or heard rarely | Run **Automatic tuning** under **Radio** |
| *The key does not fit* | Check the digits, and that the key belongs to this meter: each one has its own |
| One meter never shows up, or has wrong readings | [Record what the board hears](#if-a-meter-is-not-read) |
| *Last seen* is unknown | Enter another time server under **Settings**, **Board** |
| The board is not at its fixed address | Nobody opened the page there within 5 minutes, or the router has changed: see [Fixed IP address](#fixed-ip-address) |
| The browser warns about the connection | Expected with the board's own certificate: see [HTTPS](#https) |
| Home Assistant gets no readings | Press **Test connection** under **Settings**; it says what is wrong |

Stored passwords, the keys of meters and the private key of your certificate are never
shown on the page. The Wi-Fi and MQTT passwords and all keys are kept unencrypted in the
board's flash.

## If a meter is not read

**Packet capture** on the **Radio** page records everything that the radio hears, also
what the board cannot read. Your meters are read as usual meanwhile.

1. Open **Packet capture**, hold the antenna near the meter, press **Start** and wait a
   few minutes. Many meters send only every few minutes, and not always where the
   receiver listens. Recording stops by itself after an hour.
2. Look for the meter:

   | What you see | What it means |
   | --- | --- |
   | Its ID, not marked as damaged | The board reads it. Add it under **Meters**. |
   | Only damaged packets, whenever you are near it | A weak signal, or a variant that the board does not know |
   | A strong unknown signal, whenever you are near it | Probably a meter of another type. Pulses of about 30.5 µs are typical of the supported ones. |
   | Nothing | It sends too rarely, on another frequency, or in a way that this receiver cannot read |

3. To ask for help, download the capture and attach it to an
   [issue](https://github.com/kedube/esp32-sdr-meter/issues), with the make and model
   of the meter and what its display showed at the time.

In Europe, the board only records complete wireless M-Bus messages, no unknown signals.
If your meter is in the list but cannot be read, **add it to your meters first**: raw
data is only recorded for those, and other meters appear without a reading.

**Issues are public**, and the file holds IDs and readings of the meters nearby, also
your neighbors'. It only contains the packets that the list shows, so enter your
meter's ID under **Find** first. It never contains passwords, keys, or the name of your
network. **Never post the key of a meter.** With it, anyone who receives the messages can
read them.

The board keeps the latest 4000 packets and the 64 strongest unknown signals until it
restarts. The file is JSON, with one packet or signal on each line:

- `raw` of a packet is hexadecimal: the whole packet with its preamble for SCM, SCM+
  and IDM, the 21 symbols after the preamble, one per byte, for R900, and the message
  after the preamble for ORION and wireless M-Bus, the latter without its checksums and
  still encrypted if the meter does so. If `ok` is `false`, the checksum was wrong, so do not trust the ID and the reading.
- `envelope` of a signal is its strength over time: Base64 of one byte for every 4 µs,
  where 255 is the strongest. `pulse_us` is the estimated length of its shortest pulses.

## MQTT topics

| Topic | Content |
| --- | --- |
| `esp32-sdr-meter/status` | `online` or `offline` |
| `esp32-sdr-meter/meter/<protocol>_<id>` | Latest reading as JSON, retained |
| `esp32-sdr-meter/raw/<protocol>_<id>` | Europe only, if turned on: each message of your meters in hexadecimal, without its checksums, not retained |
| `esp32-sdr-meter/receiver` | Receiver health, every minute |
| `esp32-sdr-meter/system` | Health of the board, every minute |

`<protocol>` is `scm`, `scmplus`, `idm`, `r900`, `netidm_used`, `netidm_returned`,
`orion` or `orion_endpoint`. European meters have the maker's three letters, the number,
the version and the type instead, such as `mbus_lug_12345678_04_04`.

A reading is sent when it changes, and otherwise every 5 minutes while the meter is
heard. After a lost connection, the latest one is sent again. Its JSON is also in the
attributes of the reading's sensor:

| Field | Content |
| --- | --- |
| `value`, `raw` | Reading in your unit, and the number the radio sent |
| `protocol`, `meter_id`, `endpoint_type` | What sent it |
| `last_seen` | When it was heard, in UTC; `null` until the board knows the time |
| `snr_db` | Signal quality |
| `tamper` | SCM and SCM+ only |
| `leak_now` | R900: leak in the last 24 hours. 0 none, 1 on and off, 2 continuous. ORION Endpoint: 0 or 1 |
| `backflow` | R900 only: reverse flow in the last 35 days. 0 none, 1 a little, 2 a lot |
| `leak`, `no_use` | R900 only: days with a leak and days without use in the last 35, as the radio's code: 0 none, 1 for 1–2 days, 2 for 3–7, 3 for 8–14, 4 for 15–21, 5 for 22–34, 6 for all |
| `maker` | Europe only |
| `battery_low`, `leak_now`, `burst`, `dry`, `reverse_flow`, `tampered`, `fault` | Europe only: `true` or `false`, only the warnings that the meter can give |
| `billing_reading`, `billing_date` | Europe only: reading of the last billing date or end of a month, in your unit, and that date if the meter sends it |
| `energy_kwh`, `energy_back_kwh`, `volume_m3`, `heat_units`, `power_w`, `flow_m3h`, `flow_temperature_c`, `return_temperature_c`, `room_temperature_c` | Europe only: what the meter sends besides its reading |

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

The decoders in `components` and some parts of `main` are plain C and are tested on a
PC:

```sh
cmake -S test/host -B build-host && cmake --build build-host && ctest --test-dir build-host
```

`build-host/decode_file` decodes recordings of SCM, SCM+, IDM and R900 meters: raw data of an
Airspy, or `.cu8` files that an RTL-SDR made at 2.4 MS/s. `tools/iq_to_airspy.py` converts
`.cu8` files with other rates.

### Releases

GitHub builds and tests every push; the files are attached to each run under
[Actions](https://github.com/kedube/esp32-sdr-meter/actions).

To release a version, open **Actions**, **Release**, press **Run workflow** and choose
what kind of version it is, counted from the newest one:

| | For | Example |
| --- | --- | --- |
| **patch** | Fixes | 1.2.3 → 1.2.4 |
| **minor** | New features | 1.2.3 → 1.3.0 |
| **major** | Changes that users have to act on | 1.2.3 → 2.0.0 |

GitHub builds and tests `main`. If that works, it sets `version.txt`, adds the tag,
publishes the release and updates the installer page. The notes list the titles of the
commits since the last version; you can edit them afterwards.

GitHub cannot test whether a board still reads meters. To try the version on a board
first, tick **Only prepare a draft**, install the draft's `esp32-sdr-meter-app.bin`,
then press **Publish release** in the draft.

For any other number, put it in `version.txt`, commit, and push a tag with the same
number, e.g. `git tag 1.0.0 && git push origin 1.0.0`.

To make the installer page offer an older version again, run **Publish installer**
under **Actions** with that version's tag.

## How it works

The Airspy sends 12 million 12-bit samples per second (18 MB/s) over USB High
Speed. SCM, SCM+, IDM and R900 meters use on-off keying, so the decoder only needs the
signal's energy: it sums squared samples into a 250 kHz envelope, searches that
for the known preambles, slices the packet and checks its checksum. USB and
decoding run on one core, using about half of it, and networking on the other.

An RTL-SDR sends 2.4 million pairs of 8-bit samples per second (4.8 MB/s), I and Q. They go
into the same envelope. Its tuner and converter are set up by `main/rtlsdr.c`.

The USB-A port stays powered when the board resets, which can leave the Airspy in
a state where it locks up. The board therefore reboots the Airspy each time it is
attached (`main/airspy_attach.c`).

Meters in North America hop between frequencies. The receiver watches one window of 6 MHz,
or 2.4 MHz with an RTL-SDR, so it catches some of each meter's transmissions, not all of them.

Wireless M-Bus and ORION meters shift the frequency instead (FSK). For Europe,
`components/fsk_decoder` filters out the one channel and `components/wmbus` decrypts the
messages and finds the readings in them. For ORION, the energy only says when something
was sent: the board keeps the last fraction of a second, looks for the channel of each
burst and decodes it on the other core.

The formats of the makers were worked out by others over many years, above all in
[wmbusmeters](https://github.com/wmbusmeters/wmbusmeters) and
[rtl_433](https://github.com/merbanan/rtl_433). This project shares no code with them, but
was checked against them.

## License

Apache-2.0. See [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md).
