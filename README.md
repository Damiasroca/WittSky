# WittSky

Replacement firmware for the Ecowitt HP10 / HP10X sky camera. It runs on the camera's own ESP32, keeps the stock 4 MB flash layout, and serves its own web UI, so the camera no longer depends on Ecowitt's cloud.

The current release is WittSky_1.0.11 (see `firmware/main/version.h`).

![Ecowitt HP10 camera board, front side with the OV2640 lens module](./media/HP10_CAM.jpg)

## Disclaimer

**Use at your own risk.** This is a hobby project, not an Ecowitt product. Flashing WittSky voids any warranty from Ecowitt and may permanently disable your camera if something goes wrong (bad flash, wrong image, brownout during OTA, unlucky reset, cosmic ray). If your camera stops booting, stops joining Wi-Fi, or otherwise turns into a paperweight, that is on you.

Recovery is possible in almost every case, but it means opening the camera and soldering to the ESP32 module. If you're not comfortable doing that, don't flash WittSky. See [Recovery: restoring stock firmware](#recovery-restoring-stock-firmware) below.

## What it does well

- Everything runs on the camera and no cloud account is needed. The ESP32 serves the web UI on port 80, with Overview, Camera, Network, Uploads, Overlay, Sky and System pages behind one login.
- Live MJPEG stream at `http://<camera>:81/stream`, and single stills at `http://<camera>/capture`.
- Scheduled uploads to Ecowitt.net, to any HTTP/HTTPS endpoint, or to an FTP server, every 5, 10, 15, 20 or 25 min. A custom URL or FTP can also upload every minute; Ecowitt.net won't take anything under 5 minutes. A custom upload is a plain `POST` of the JPEG (`Content-Type: image/jpeg`), plus an `X-Sky-Stats` JSON header when sky statistics are on.
- FTP uploads use plain FTP in passive mode (EPSV, falling back to PASV). The file path can be a fixed name, which replaces the picture each time, or contain `strftime` codes such as `sky/%Y%m%d/%H%M.jpg` to keep every picture; missing folders are created. By default the picture goes up as `name.part` and is then renamed, so a web page never shows a half-written file. Turn that off for accounts that can't rename. A server that refuses the upload, for example over a wrong password, shows its reply on the Overview and doesn't count toward a watchdog reboot; a server that can't be reached counts like any failed upload. The page never shows the saved password again, and the logs mask it. There is no FTPS: the password crosses the network unencrypted, and sky statistics aren't sent.
- You can log in with your Ecowitt account and register the camera from the Uploads page. Uploads then show up under your account the way they did with the stock firmware, and the page lists the other devices on the account.
- A weather overlay on stills and uploads. The live stream stays clean.
  - It reads from five sources: Ecowitt (local gateway or cloud API), Davis WeatherLink (WeatherLink Live on your network, or cloud v2), and Ambient Weather, Tempest and Weather Underground (cloud only). Only Ecowitt has been tested with a real station. The other four were written from each service's API documentation and should work, but nobody has tried them yet. If you use one, please report back.
  - You pick up to five readings out of 27 measurements: wind, gust, direction, outdoor and indoor temperature and humidity, feels like, dew point, relative and absolute pressure, rain rate and hourly/daily/weekly/monthly totals, UV, solar, lightning distance and count, PM2.5, PM10, CO₂, AQI, soil moisture and temperature, leaf wetness. Anything the chosen station can't report is grayed out.
  - It also draws a timestamp, a compass rose with a wind arrow coloured by speed (blue at 0 km/h up to red at 70 km/h), and a rain mark that only appears while the station reports rain.
  - You place each element by dragging it on a 4:3 preview, which stores an anchor and an offset for it.
  - Units are km/h, m/s, mph or kn; °C or °F; hPa, inHg or mmHg; mm or in.
  - Readings are cached between frames so cloud services don't rate-limit you, and Check station fetches once and shows what came back.
  - Ecowitt.net can get the original picture while stills, custom URL and FTP uploads keep the overlay.
- Manual exposure and gain, with automatic night/day switching. You set exposure, gain, gain ceiling, sensor clock and dummy lines by hand, save them as the night preset, and the camera switches between night and day on its own using scene EV thresholds. Day mode keeps the same image settings but turns auto exposure and auto gain back on. On the OV2640, dummy lines stretch a night exposure to almost 3 s at the normal sensor clock, which lets the gain stay below the 8× stage where horizontal stripes start. A washed-out frame (mean luma ≥ 200) counts as bright, so a long night preset still goes back to day after sunrise. Switching is off until you turn it on, and the camera refuses settings that would make a frame take longer than 3 s.
- White balance: Auto, the sensor's Sunny, Cloudy, Office and Home modes, and up to four presets of your own. Calibrate from sky matches auto white balance on the sky area and saves the result as a preset.
- The clock syncs over NTP and uses the full IANA time-zone list, so DST switches by itself. Sunrise and sunset come from the saved location.
- The `HP10-WIFIxxxx` access point can turn off 5 minutes after the camera joins your router, or stay off. It always comes back when the router link is down, so you can't lock yourself out.
- A watchdog reboots the camera after repeated camera failures, repeated upload failures, or when the web UI on port 80 stops answering for 2 minutes. After N reboots in an M-minute window it stops, so it doesn't boot-loop forever.
- OTA updates from the browser: check a version-info URL (by default this repository's `ota.json`) or flash a `.bin` from your PC. The camera also checks the URL once a day, and with Auto upgrade turned on (System page, off by default) it installs what it finds. It only ever installs a build newer than the one it's running.
- Bad updates roll back. Cameras installed through the OTA spoof keep Ecowitt's bootloader, which never rolls back, so WittSky checks itself: if a new image doesn't confirm within 3 boots, the camera returns to the last image that worked. It never falls back to the stock firmware.
- Settings survive a reboot. A camera converted from stock can arrive with NVS almost full of stock Wi-Fi data, which would make every save fail silently. WittSky frees that space at boot when it runs low, checks every write, and reports NVS usage in `/get_health`.
- mDNS at `http://camera.local`. The hostname is configurable and also appears at the top of every page.
- A WebSocket log stream for debugging at `ws://<camera>:82/ws/log`, with a selectable level. Passwords and URL query strings are stripped from it.
- It copes with the ESP32's very small internal RAM: Wi-Fi buffers live in PSRAM, long waits on the camera time out, and the reboot after an OTA still happens if a task can't be created.

## What it barely does

- Sky statistics. They're off by default. When you turn them on, the firmware decodes each JPEG to a small buffer and computes cloud fraction, saturation, luma, sharpness, exposure, gain, and a relative "light index" inside a sky rectangle you drag on the Sky page. They're useful for following daytime sky conditions, but they aren't calibrated: the cloud-vs-blue threshold is a fixed R/B ratio, the light index is relative rather than lux, and cloud numbers are withheld outside daylight or when the sky mask lands on a roof. Read them as trends, not measurements.

## What it does not do

- No SD card and no local image storage. Every capture is either streamed live or uploaded to Ecowitt.net, a custom URL or an FTP server.
- No PTZ and no motion detection.
- No HTTPS server on the camera itself. Only the OTA client, the Ecowitt.net and HTTPS custom uploads, and the weather clients use TLS.
- No FTPS or SFTP. FTP uploads are plain FTP.

## Screenshots

The web UI as it runs on a camera. Click a picture for the full page.

| | |
|:-:|:-:|
| [<img src="./media/screenshots/overview.png" width="420" alt="Overview page: Wi-Fi, camera, upload, station and watchdog health">](./media/screenshots/overview.png)<br>Overview | [<img src="./media/screenshots/capture.png" width="420" alt="Camera page: live view, picture, exposure and gain, night/day switching and white balance">](./media/screenshots/capture.png)<br>Camera |
| [<img src="./media/screenshots/sky.png" width="420" alt="Sky page: latest sky reading and the sky region on the frame">](./media/screenshots/sky.png)<br>Sky | [<img src="./media/screenshots/overlay.png" width="420" alt="Overlay page: weather station, units and placement of the readings on the frame">](./media/screenshots/overlay.png)<br>Overlay |
| [<img src="./media/screenshots/uploads.png" width="420" alt="Uploads page: destination, interval and Ecowitt account">](./media/screenshots/uploads.png)<br>Uploads | [<img src="./media/screenshots/network.png" width="420" alt="Network page: router Wi-Fi, hostname and access point">](./media/screenshots/network.png)<br>Network |
| [<img src="./media/screenshots/system.png" width="420" alt="System page: location and time, watchdog, logs, firmware, security and power">](./media/screenshots/system.png)<br>System | [<img src="./media/screenshots/login.png" width="420" alt="Login page">](./media/screenshots/login.png)<br>Login |

## Hardware

- ESP32-WROOM-32D, 4 MB flash, external PSRAM
- OV2640 camera sensor (parallel DVP)
- 2.4 GHz Wi-Fi only, transmit power capped at 15 dBm

WittSky uses the stock partition table unchanged (`firmware/partitions.csv`, dumped from a live camera): two 1792 KB app slots at `0x10000` and `0x1d0000`, and no factory partition.

## Installation

There are two ways to install it. Try option A first.

### Option A: OTA spoofing (no soldering)

Use this for the first install if your camera still runs the stock firmware and can join a Wi-Fi network.

You set up a small local network on your PC that pretends to be Ecowitt's OTA servers. The camera asks for a new version, is told WittSky is available, and downloads it into its inactive OTA slot the same way it would a stock update.

The full walkthrough is in [OTA_SPOOF/README.md](./OTA_SPOOF/README.md).

Point the spoof's `FW_PATH` at the release binary: `WittSky_1.0.11.bin` from the root of this repository or the [GitHub release](https://github.com/Damiasroca/WittSky/releases), or `firmware/build/WittSky_1.0.11.bin` if you built it yourself.

### Option B: Serial flash

You need the camera open and a USB-UART adapter wired to the ESP32 module. The pads are the same ones used for [recovery](#recovery-restoring-stock-firmware).

From an ESP-IDF 5.x exported shell, in `firmware/`:

```bash
idf.py set-target esp32
idf.py -p <PORT> flash monitor
```

Once WittSky is on the camera, later updates go through the System page.

## First-time configuration

After WittSky is running:

1. Join the open Wi-Fi network `HP10-WIFIxxxx` (`xxxx` is the last two bytes of the MAC) and open `http://192.168.4.1/`. Until you set a password, any login works.
2. On the Network page, scan for your 2.4 GHz router and join it. Once the page shows a station IP, `http://camera.local` works too. Give the camera a name under Hostname: it becomes `http://<name>.local` and appears at the top of every page (WITTSKY-CAM until you set one). You can also set the access point to turn itself off here.
3. On the System page, set latitude, longitude and your time zone, then wait for the clock to show the real time; sunrise and sunset fill in from it. Set a login and AP password (8 to 63 letters or numbers). The same password protects both the access point and the login, and saving it reboots the camera. You can also adjust the watchdog and turn on the log stream here.
4. On the Camera page, frame the shot and save. Reboot if you changed the resolution. Night/day switching and white balance are set up here too.
5. On the Uploads page, either log in with your Ecowitt account, register the camera and enable Ecowitt.net, set a custom URL, or fill in an FTP server. Then choose an interval.
6. Optionally, on the Overlay page, pick your station, enter its keys and press Check station. Then choose the readings and drag them into place.

Upload now on the Overview page is the quickest way to test the upload path without waiting for the first scheduled capture.

Restore default on the System page wipes every setting and reboots.

## Recovery: restoring stock firmware

If WittSky won't boot or join Wi-Fi, or you can't reach the camera at all, you can restore the stock Ecowitt firmware over serial. The image is in [`StockFirmwarev1.1.1/HP10_V1.1.1.bin`](./StockFirmwarev1.1.1/HP10_V1.1.1.bin).

### 1. Open the camera

Take the camera apart to reach the ESP32-WROOM-32D module. The pads you need are on the right edge and along the bottom of the board:

![HP10 UART pads and download-mode pins](./media/HP10.jpg)

| Pad | Purpose |
| --- | --- |
| TX | Serial data, device → PC |
| RX | Serial data, PC → device |
| GROUND | Signal ground (either of the two labeled pads works) |
| GPIO0 | Jumper briefly to GROUND to enter download mode |
| +5V | Power. This is the only supply pad on the board |

### 2. Wire a USB-UART adapter

These instructions use the [DFRobot Rainbow Link](https://wiki.dfrobot.com/tel0190/). Wire its TTL port and 5 V output to the board like this:

- Adapter TX to RX on the board
- Adapter RX to TX on the board
- Adapter GND to GROUND
- Adapter 5 V to +5V, which is how the board gets power

### 3. Put the ESP32 in download mode

The stock bootloader only waits for esptool when GPIO0 is low at reset:

1. Jumper GPIO0 to GROUND with a wire or tweezers.
2. Power the camera on, or press its reset button while you hold the jumper.
3. Remove the jumper.

The chip is now waiting for commands on the UART.

### 4. Flash stock firmware

The stock image is app-only (about 1.1 MB) and belongs in OTA slot 0, at `0x10000`. Writing it there isn't enough by itself. The boot selection (`otadata`, at `0xd000`) usually still points at slot 1, because the OTA spoof and every WittSky update install into whichever slot isn't running, so the camera would keep starting WittSky. Erasing `otadata` makes the bootloader fall back to slot 0.

Run both commands in this order. If either one can't find the chip, the module isn't in download mode: repeat step 3, holding the jumper a little longer, and run that command again.

```bash
python -m esptool --chip esp32 -p <PORT> -b 460800 erase_region 0xd000 0x2000
python -m esptool --chip esp32 -p <PORT> -b 460800 write_flash 0x10000 StockFirmwarev1.1.1/HP10_V1.1.1.bin
```

Or, if you have ESP-IDF exported:

```bash
esptool.py --chip esp32 -p <PORT> -b 460800 erase_region 0xd000 0x2000
esptool.py --chip esp32 -p <PORT> -b 460800 write_flash 0x10000 StockFirmwarev1.1.1/HP10_V1.1.1.bin
```

Then power-cycle the camera, or reset it without the GPIO0 jumper. It should come back as a stock HP10 with its original `HP10-WIFI` access point.

## Building from source

You need ESP-IDF 5.x (tested with 5.5). From an exported IDF shell, in `firmware/`:

```bash
idf.py set-target esp32
idf.py build
```

`idf.py set-target esp32` regenerates `firmware/sdkconfig` from `sdkconfig.defaults`. An existing `firmware/sdkconfig` takes priority over the defaults, so after pulling changes to `sdkconfig.defaults` (such as the setting that puts Wi-Fi and lwIP buffers in PSRAM to keep internal RAM free), run it again or delete `firmware/sdkconfig`.

The build writes `firmware/build/hp10_bringup.bin`, and a post-build step copies it to `firmware/build/WittSky_<version>.bin`, named after `HP10_VERSION` in `firmware/main/version.h`.

## Repository layout

```
firmware/              ESP-IDF project (main app + embedded web UI)
firmware/web/          Web UI source (HTML / CSS / JS embedded into the app)
OTA_SPOOF/             PC-side scripts to install WittSky without opening the camera
StockFirmwarev1.1.1/   Ecowitt HP10 V1.1.1 image for recovery
tools/                 Overlay-asset generator, overlay preview and overlay layout tests
media/                 README photos, web UI screenshots and overlay source images
WittSky_<version>.bin  Published release images, served to cameras by ota.json
ota.json               Manifest served to WittSky clients checking for updates
```
