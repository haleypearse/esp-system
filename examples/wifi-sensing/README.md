# Two-board Wi-Fi motion monitor

Flash **the same firmware** onto two Seeed Studio XIAO ESP32C6 boards. Put one
in transmit mode and use the other as the receiver. No home router, internet,
computer or serial connection is needed during sensing. Power both continuously
over USB for the first test.

## Bring up the link

1. Build from a complete checkout of this repository. In PlatformIO open
   `examples/wifi-sensing`. Connect one board at a time, upload, then open a
   115200 baud serial monitor. From the repository root the equivalent is

   ```sh
   pio run -d examples/wifi-sensing -e xiao_c6 -t upload
   pio device monitor -b 115200
   ```

   The first build downloads the pinned pioarduino platform and compiles
   Arduino 4.0.0 with ESP-IDF 6.1.1. Use PlatformIO Core 6.2 or later.
   The normal 4 MiB layout has two 1,920 KiB OTA slots. The banner reports
   the flash size. An 8 MiB board can use the same layout.
2. Tap **BOOT** briefly or send `?` to print the board name, Wi-Fi key, IP
   and OTA information again. Save the receiver's key. Fresh boards start as
   receivers. One short LED flash per cycle means RX.
3. On **just one** board, while the app is running, hold BOOT for at least
   two seconds until the user LED stays on. Release it. The board restarts
   as TX, with two quick flashes per cycle. Repeat to reverse roles. The role
   and passwords survive power loss. Holding BOOT during reset enters the
   ROM downloader instead. A continuous rapid blink means startup failed.
4. Join **CSI-RX-xxxxxx** using the receiver's Wi-Fi key. Stay connected if
   the phone reports no internet. Open [the live monitor](http://192.168.4.1/).
   The two access points use the same address on separate networks. Joining
   CSI-TX instead shows the sender's submissions and errors.
5. Fix the boards at waist or chest height, 2–4 m apart, across an opening.
   Keep them clear of metal. Leave the phone or computer still. Expect close
   to 50 probes/s and 50 usable CSI frames per second. Once clear of the link,
   press **Learn quiet** and give it about nine seconds. Learning also starts
   automatically on a fresh boot as soon as enough valid frames arrive.
6. Walk across, pause for several seconds and return. Then try walking parallel
   to the link, or opening the door without crossing. Move one board 5–10 cm
   and relearn if the first geometry is insensitive. Lower the margin for
   weaker motion, raise it for fewer triggers. Try unplugging TX to see the
   explicit missing-link state.

## What to look for

- **Motion energy** is the RMS temporal variation of the normalized channel
  shape over the last second, scaled by 100. It can rise with little change
  in mean RSSI. Uniform changes in receiver gain mostly cancel.
- **Shift from quiet** measures the distance between the one-second mean shape
  and the original quiet shape. If a person stops moving or a door stays open,
  energy can fall while shift remains high. Neither is a probability.
- **The coloured strip** shows 45 seconds of individual bin changes from
  quiet. Teal and amber mark decreases and increases. Each column uses a
  single browser snapshot, nominally 5 Hz. The live **Amplitude** view
  compares the latest normalized shape to quiet. **Raw I/Q** shows signed
  complex components of the latest frame in driver order.
- **History** opens ESP System's viewer on port 8080. A RAM store retains the
  last 240 five-second intervals, about 20 minutes. The series are peak
  energy, peak shift, mean RSSI, minimum usable frame count and decision
  coverage. Intervals without decisions have missing levels. All times are
  relative to this boot. Reboot clears history, calibration and sensitivity.
- **Record raw CSV** captures for up to 60 seconds. Stop and save before
  recording again. Keep the tab in the foreground. Recording transfers
  batches from the 100-frame RAM buffer. Watch skipped frames, sequence gaps
  and queue drops. These diagnose different parts of the data path.
  Raw data and telemetry are never written to flash.

## Interfaces

| Path | Purpose |
| --- | --- |
| `GET /api/live` | State, rates, counters, last raw CSI bytes, 44-bin profile, baseline and last ESP-NOW probe metadata |
| `GET /api/raw.csv` | Most recent 100 length-accepted CSI frames, about two seconds |
| `GET /api/raw.csv?after=N` | Up to 24 retained frames with capture ID above N, header on every page |
| `POST /api/control` | Form data `action=learn` or `action=threshold&value=1.5`, with header `X-CSI-Control: 1`. Range 0.25–4, default 1 |
| `:8080/telemetry` | Shared viewer and CSV export on RX |
| `:8080/` | ESP System management, status and authenticated OTA on either board |

On the board's private AP the readouts and detector controls are available to
connected clients. OTA uses separate credentials. New boards generate an
`admin` password. Existing ESP System credentials are reused if present.
Use only the application `firmware.bin` for future browser uploads on this
partition layout. Boot confirmation checks local radio startup, so the other
board may be off during an update. The station interface is deliberately
unassociated, so `wifi_connected` on the system API remains false.

The CSV lists capture ID, receiver boot ID, receiver uptime in milliseconds,
Wi-Fi receive time in microseconds, RSSI, first-word flag, byte count, driver
RX sequence, optional TX boot/sequence/time, then signed `im0,re0,im1,re1,…`
columns. The driver timestamps and TX timer are distinct wrapping 32-bit
clocks. When the first word is invalid, discard pairs 0 and 1. Blank trailing
columns are padding. Optional TX fields are populated only when the CSI
callback exposes the tagged probe payload. In the live API the most recent
ESP-NOW probe and most recent CSI callback are independent snapshots.

## Radio and detector details

- Fixed 2.4 GHz channel 6, HT20, MCS0 long guard interval. The transmitter
  sends a 16-byte ESP-NOW broadcast every 20 ms from its station interface.
  The packet contains four little-endian uint32 values, a CSI1 tag, random
  boot ID, sequence and transmit scheduling time. Broadcast is unencrypted
  and unacknowledged. A successful submission does not guarantee delivery.
- The receiver locks onto the first matching sender MAC until reboot.
  This is discovery for one test pair, without authentication. The receiver
  enables promiscuous reception for CSI and records only the selected
  station on the test channel. The management APs have different MACs.
  Power saving is disabled. A 32-frame queue isolates the Wi-Fi task from
  analysis, HTTP and CSV formatting.
- Only HT20 CSI acquisition is enabled. For 128- and 256-byte returns the
  detector uses the first 64 complex pairs, selecting driver indices 5–26
  and 37–58 to stay clear of the centre, guard bins and invalid first word.
  It keeps the complete accepted buffer in the raw capture. Other lengths
  increment the rejected counter. Bin numbers are buffer positions.
- Each packet's selected amplitudes are scaled to unit RMS. At 5 Hz the
  detector computes population variance within each bin and takes the square
  root of their mean. The first 40 valid windows establish a fixed quiet
  shape, median energy and a margin equal to the largest of 0.55 percentage
  points, 30% of the median or six median absolute deviations. The trigger
  is the median plus the adjustable margin. Two consecutive high evaluations
  enter motion. Three below the median plus 55% of the margin clear it.
  These are starting values for the first walk test.
- At least 30 usable frames in the last second and both a fresh probe and
  valid CSI within 300 ms are required. **No probes** suggests checking the
  sender role, channel and peer MAC. **No CSI** with a healthy probe rate
  points to the radio configuration, CSI length or unusable amplitudes.
  **Sparse CSI** indicates insufficient recent observations. Increasing
  queue drops suggest reducing HTTP load or closing extra tabs.

## Further experiments

Keep the powered receiver as a reference. Compare hard crossings with still
periods and fan or door movement using the raw CSV. The first useful extension
is frequency analysis of the full-rate amplitudes using the RX timestamps.
The 5 Hz plots are too slow for that. Multiple transmitters would need
per-peer windows and time slots. The probe sequence and clocks provide
inputs for that work. Synchronized sleep, bidirectional links, localization
and occupancy classification are outside this first build.

The host tests run with the repository's normal CMake and CTest targets.
They exercise synthetic channel changes, gain changes, missing data,
timer wrap and telemetry pagination. A hardware walk test is still needed.

[Seeed XIAO C6 pinout](https://wiki.seeedstudio.com/xiao_esp32c6_getting_started/)
· [Espressif's peer CSI examples](https://github.com/espressif/esp-csi/tree/master/examples/get-started)
· [Wi-Fi CSI guide](https://docs.espressif.com/projects/esp-idf/en/stable/esp32c6/api-guides/wifi.html#wi-fi-channel-state-information)
