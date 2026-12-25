# ESP32-P4 IP Camera

ESP32-P4 IP camera firmware: streams 1080p H.264 at 25 fps and G.711-A audio over WebRTC,
continuously to a WHIP server or on demand to a browser, and detects pedestrians on-device
while it does. A browser connected directly can also talk back, without hearing its own echo.

Built on ESP-IDF v5.5.4 and [libpeer](https://github.com/sepfy/libpeer)
(`sepfy/libpeer`) for the WebRTC stack.

**Detailed docs:** [ARCHITECTURE.md](ARCHITECTURE.md) (blocks, tasks, boot and session
sequences, configuration) and [DATAFLOW.md](DATAFLOW.md) (buffers, pixel formats, timing,
drop points).

## Pipeline

```
camera (MIPI-CSI) --> ISP (YUV420) --> pacing, 30 -> 25 fps
                                          |            |
                               frames kept|            |frames dropped
                                          v            v
                                     OSD overlay   CPU sampling --> ESP-DL pedestrian detect
                                          |   ^                              |
                                          |   +------- detection boxes ------+
                                          v
                                   H.264 HW encoder
                                          |
                                          v
                               libpeer (RTP / SRTP / ICE) ---> WHIP server, or <--> browser
```

- **Capture** — Raspberry Pi Camera V2 (IMX219) or OV5647, found at boot. 1920x1080 packed
  YUV420 (`O_UYY_E_VYY`, not planar I420), 30 fps, five V4L2 buffers.
- **Encode** — V4L2 m2m hardware H.264, 25 fps, 2 Mbps, QP 22–51, one IDR a second. The
  encoder is the bottleneck, and PSRAM bandwidth is what limits it: 25 fps is as fast as
  1080p goes on this chip with detection running.
- **Detect** — the ESP-DL Pico s8 v1 model runs on core 1, five times a second, on the
  frames that pacing throws away, so it takes none from the stream.
- **Audio** — ES8311 over I2S, 8 kHz, G.711-A, both ways with a browser. The microphone's
  signal is freed from the loudspeaker's echo and from noise, and brought to an even level.
  The far end's voice is played 60 ms behind the network, or as much later as its jitter
  requires.
- **Transport** — WebRTC via libpeer, DTLS-SRTP. Either published to a WHIP server, with
  reconnects and resending of lost packets, or MQTT signaling and STUN/TURN ICE to a browser.
- **Network** — Ethernet while a cable is in, Wi-Fi otherwise, switched while streaming.

### How fast it is

Measured on 2026-12-25 with a Raspberry Pi Camera V2 and the detector running:

| | Frame rate |
| --- | --- |
| at a viewer of the WHIP server, board on Ethernet | 24.8 fps, 0 of 12,065 packets lost |
| made by the board while it streams over Wi-Fi | 24.4 to 24.8 fps; it was 8 to 9 before |

What reaches a viewer over Wi-Fi is another matter: the radio of the board at hand did not
carry the stream. See [DATAFLOW.md section 7](DATAFLOW.md#7-rates-and-timing-budget).

## Tasks

Core 0 has the video, the network and the microphone's clean-up; core 1 has the detector, and
the task that keeps the codec fed.

| Task | Core | Prio | Role |
| --- | --- | --- | --- |
| `video_cap` | 0 | 7 | V4L2 dequeue, pacing, OSD, decides who gets each frame |
| `video_enc` | 0 | 7 | H.264 encode, copy into the send ring |
| `peer` | 0 | 6 | `peer_connection_loop` (ICE / DTLS / RTP) |
| `audio` | 1 | 5 | codec in, codec out, every 10 ms |
| `voice` | 0 | 5 | microphone clean-up -> G.711-A -> send |
| `detect` | 1 | 4 | sample a frame, run the model, store the boxes |
| `camera` | 0 | 4→1 | device setup, then the 1 Hz stats line |
| `webrtc` | 0 | 3 | publish to WHIP and reconnect, or `peer_signaling_loop` (MQTT) |

Video outranks the network because the encode task spends almost all its time waiting for
hardware: letting it run the moment the encoder finishes costs the others next to nothing,
and making it wait costs whole frames.
All of it is declared in [main/app_config.h](main/app_config.h).

## Source layout

```
main/
  app_main.cpp     boot only: network up, video + audio init, spawn tasks
  app_config.h     every tunable: resolutions, rate control, stacks, priorities
  hal/             thin wrappers over IDF drivers — no app policy
  core/            app services: webrtc_api, detector interface, osd, yuv_sample, playout, voice, g711
  task/            everything that owns a FreeRTOS task
```

`core/webrtc_api.h` is the only route to the PeerConnection, and `core/detector.h`
the only route to the model — so swapping either never touches the other's code.

## Prerequisites

ESP-IDF **v5.5.4** (esp_video requires IDF >= 5.3). Source the environment
before any `idf.py` command:

```bash
export IDF_PATH=/home/binh/.espressif/v5.5.4/esp-idf
export IDF_PYTHON_ENV_PATH=/home/binh/.espressif/tools/python/v5.5.4/venv
export IDF_PYTHON_CHECK_CONSTRAINTS=no
. $IDF_PATH/export.sh
```

## Build & Flash

```bash
idf.py set-target esp32p4
idf.py reconfigure        # downloads managed_components/ from the registry
./patches/apply.sh        # re-apply local fixes to libpeer / srtp / esp_video
idf.py build
idf.py -p /dev/ttyACM0 flash monitor
```

### Choosing the network

`idf.py menuconfig` → **IPC Internet** → Network interface:

| Setting | What the board does |
| --- | --- |
| **Ethernet while a cable is in, Wi-Fi otherwise** (default) | Runs both and moves the stream when a cable goes in or out. Works without the ESP32-C6 as well, on the cable alone. |
| Ethernet | Leaves out the Wi-Fi driver, and with it 56 KB of its buffers in internal RAM. |
| Wi-Fi | Leaves out the Ethernet driver, 16 KB. |

Plugging a cable in costs no picture: Wi-Fi carries on until Ethernet has an address, about
3.5 s later. Pulling it out costs what it takes to notice, half a second, plus however long
Wi-Fi needs to get the first packet through. A WHIP server keeps the session throughout. A
browser behind a NAT usually loses it and has to connect again.

"In" means that Ethernet has an address. A cable that leads nowhere changes nothing, but a
network that hands out addresses without having Internet still wins.

The setting changes which components are fetched, so build with `idf.py reconfigure`, then
`./patches/apply.sh`, then `idf.py build`. `dependencies.lock` gains or loses `esp_hosted`,
`esp_wifi_remote` and their dependencies as a result. That is expected.

**`sdkconfig.defaults` does not update an existing `sdkconfig`.** If yours predates these
options, set them in `menuconfig` as well. Without the first one, detection next to Wi-Fi
runs out of internal RAM and the stream hangs, so that combination does not compile:

| Option (`Component config` → `ESP PSRAM`, `ESP-Hosted config`) | Value |
| --- | --- |
| `SPIRAM_USE_MALLOC` | `y` |
| `SPIRAM_MALLOC_ALWAYSINTERNAL` | 1024 |
| `SPIRAM_MALLOC_RESERVE_INTERNAL` | 32768 |
| `ESP_HOSTED_SDIO_TX_Q_SIZE`, `ESP_HOSTED_SDIO_RX_Q_SIZE` (with Wi-Fi) | 10 |

### Wi-Fi needs firmware on the ESP32-C6

The P4 has no radio; Wi-Fi goes through the board's ESP32-C6 over SDIO, which must be
running esp_hosted slave firmware from the same 2.12 line. Without it the P4 logs
`sdmmc_init_ocr: send_op_cond (1) returned 0x107` and stays on Ethernet, or, in a build with
Wi-Fi alone, reboots in a loop.

Build it from the `slave` project of the pinned `esp_hosted` version (`idf.py set-target
esp32c6`). There are two ways to get it onto the chip the first time. Both need `IO9` and
`GND` on the board's `C6_UART` connector bridged while the C6 comes out of reset:

- the P4 writes it over SDIO, with Espressif's
  [esp-serial-flasher](https://github.com/espressif/esp-serial-flasher) (used here);
- a USB-UART adapter on the same connector, with the P4 in download mode, per
  [Waveshare's FAQ](https://docs.waveshare.com/ESP32-P4-Module-DEV-KIT/FAQ).

After that, esp_hosted updates itself over SDIO (`esp_hosted_slave_ota_begin()` and
friends), without touching the board.

### Publishing to a WHIP server

Set **IPC Wertc → WHIP server URL**, and the board publishes camera and microphone there
from the moment it has an address, for as long as it runs:

```
https://HOST:443/rtc/v1/whip/?app=live&stream=NAME&token=SECRET
```

The secret stays in `sdkconfig`, which git ignores; keep it out of `sdkconfig.defaults`.
With the option empty the board waits for browsers on the signaling URL instead. Tested
against SRS 8.0.12; details in
[ARCHITECTURE.md section 6.1](ARCHITECTURE.md#61-publishing-to-a-whip-server).

## Runtime configuration

`idf.py menuconfig` — project options live in five menus:

| Menu | Contains |
| --- | --- |
| **IPC Internet** | Ethernet, Wi-Fi or both; PHY/MDC/MDIO GPIOs; Wi-Fi SSID/password |
| **IPC Wertc** | WHIP server URL; for browsers: signaling URL + token, STUN URL, TURN enable/URL/credentials |
| **IPC Features** | `APP_ENABLE_AI` — pedestrian detection on/off |
| **IPC Video** | MIPI-CSI SCCB I2C port/pins/frequency, sensor reset/pwdn pins |
| **IPC Audio** | I2C/I2S port + pins, PA pin, sample rate, volume, mic gain, power-on tone |

Everything else is in [main/app_config.h](main/app_config.h). Full tables:
[ARCHITECTURE.md section 7](ARCHITECTURE.md#7-configuration-surface).

## Measuring the stream

The firmware prints two lines a second; [DATAFLOW.md section 8](DATAFLOW.md#8-backpressure-and-drop-points)
explains how to read them. To see what a viewer actually receives, use the headless peer:

```bash
cd tests/peer-probe && npm install
node probe.js striped-lazy-panda 60      # a browser's place: device id, seconds
WHIP_URL='https://...' node whep.js 60   # what the WHIP server passes on
```

## Patched components

`managed_components/` is **git-ignored** and re-downloaded by the IDF component manager,
so edits made there do not survive a fresh clone or a re-fetch. The fixes this project
depends on live in [patches/](patches/) and are applied by `./patches/apply.sh`, which is
idempotent. If a patch fails to apply, either the registry version has changed, or the
component still carries an older version of the patch: delete its folder in
`managed_components/`, run `idf.py reconfigure`, and apply again.

What they do is described in
[ARCHITECTURE.md section 9](ARCHITECTURE.md#9-dependencies-and-local-patches).

### Regenerating a patch

After editing files under `managed_components/<component>/`, diff against the pristine
copy in the component-manager cache:

```bash
CACHE=~/.cache/Espressif/ComponentManager/service_*/    # pristine downloads
PRIS="$CACHE/sepfy__libpeer_0.0.3_<hash>"               # match dir for component
diff -u --label a/src/foo.c --label b/src/foo.c \
  "$PRIS/src/foo.c" managed_components/sepfy__libpeer/src/foo.c
```

and **replace** that file's section in the patch: two sections for one file do not apply.
Patches are `-p1` relative to the component root, and the pristine version must match the
one pinned in `dependencies.lock`.

## Known gaps

The frame rate a viewer gets over Wi-Fi is not known yet. That and the rest are listed in [ARCHITECTURE.md section 10](ARCHITECTURE.md#10-known-gaps).
