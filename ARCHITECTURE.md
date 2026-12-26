# Architecture

Structural reference for the ESP32-P4 IP camera firmware: hardware blocks, software
layers, tasks, and the boot / session sequences that wire them together.

For frame-by-frame buffer movement see [DATAFLOW.md](DATAFLOW.md).
For a short overview see [README.md](README.md).

---

## 1. What the system is

A single-binary ESP-IDF application on an ESP32-P4 that:

1. captures 1920x1080 YUV420 from a MIPI-CSI camera (Raspberry Pi Camera V2, or an OV5647)
   through the on-chip ISP,
2. paces it to 25 fps and runs an ESP-DL pedestrian detector on the frames that drops,
3. burns the detection boxes into the full-resolution frame (OSD),
4. encodes the result with the hardware H.264 encoder,
5. captures mono 8 kHz audio from an ES8311 codec, takes out noise and the loudspeaker's
   echo, and encodes it as G.711-A,
6. sends both over WebRTC (libpeer: ICE / DTLS-SRTP / RTP), in one of two ways chosen in
   the configuration: published to a WHIP server for as long as the board runs, or to a
   browser that connects through MQTT signaling,
7. plays the browser's audio back through the same codec.

There is no local UI, no storage, and no HTTP server: video and audio out, audio in, and
a data channel open for control traffic.

---

## 2. Hardware block diagram

```mermaid
graph LR
    subgraph SENSOR["Camera front-end"]
        OV["IMX219 (Pi Camera V2) or OV5647<br/>RAW10 1920x1080 @30fps"]
    end

    subgraph P4["ESP32-P4 SoC"]
        CSI["MIPI-CSI RX"]
        ISP["ISP<br/>RAW10 -> YUV420"]
        H264["H.264 encoder<br/>(hardware)"]
        CPU0["CPU core 0<br/>capture / encode / net / voice clean-up"]
        CPU1["CPU core 1<br/>sampling + ESP-DL inference, codec I/O"]
        I2S["I2S0"]
        I2C["I2C0 (shared)"]
        EMAC["EMAC<br/>RMII"]
        L2["L2 cache 256 KB<br/>line 128 B"]
    end

    subgraph EXT["Board peripherals"]
        PSRAM["PSRAM (HEX, 200 MHz)"]
        FLASH["SPI flash 16 MB (QIO)"]
        ES["ES8311 codec<br/>mic in / speaker out"]
        PHY["IP101 PHY<br/>addr 1, rst GPIO51"]
        C6["ESP32-C6 co-processor<br/>(esp_hosted firmware)"]
    end

    OV -- "MIPI D-PHY" --> CSI
    OV -- "SCCB @ I2C0 SCL8/SDA7 100 kHz" --- I2C
    CSI --> ISP
    ISP --> PSRAM
    PSRAM <--> H264
    PSRAM --> CPU1
    I2S -- "MCK13 BCK12 WS10 DO9 DI11" --> ES
    I2C -- "codec ctrl" --- ES
    CPU0 -- "PA enable GPIO53" --> ES
    EMAC -- "MDC31 / MDIO52" --> PHY
    P4 -.-> FLASH
    CPU0 -.-> L2
    CPU1 -.-> L2
    P4 -. "SDIO CLK18 CMD19 D0-3 14-17<br/>EN GPIO54, Wi-Fi" .-> C6
```

Notes:

- **I2C0 is shared** between the camera SCCB bus and the ES8311 control bus (both
  SCL=8, SDA=7). `esp_video_init()` creates the bus (`init_sccb = true`);
  `hal_audio_init()` then calls `i2c_master_get_bus_handle()` to join it. This is why
  `hal_video_init()` must run before `hal_audio_init()` in `app_main`.
- **Ethernet and Wi-Fi run side by side**, and the cable decides which of them carries the
  stream; see [section 6.3](#63-changing-networks-while-streaming). Builds with only one of
  the two exist as well (`CONFIG_APP_NETIF_AUTO`, `_ETH`, `_WIFI`).
- The P4 has no radio. Wi-Fi goes through `esp_wifi_remote` / `esp_hosted` to the
  ESP32-C6, which **must be running esp_hosted slave firmware** of the same 2.12 line. With
  a C6 that has none, the P4 logs `sdmmc_init_ocr: send_op_cond (1) returned 0x107` and
  carries on over the cable; a build with Wi-Fi alone reboots instead. Flashing it is
  described in the [README](README.md#wi-fi-needs-firmware-on-the-esp32-c6).
- PSRAM bandwidth, not CPU time, is what limits the frame rate; see
  [DATAFLOW.md section 7](DATAFLOW.md#7-rates-and-timing-budget).

---

## 3. Software layer diagram

`main/` is split into three layers. Nothing in `hal/` knows application policy,
nothing in `core/` owns a FreeRTOS task, and every task is created from `task/`.

```mermaid
graph TD
    subgraph TASK["task/ - everything that owns a FreeRTOS task"]
        TV["task_video.cpp<br/>capture, pacing, OSD, encode, 1 Hz stats"]
        TD["task_detect.cpp<br/>inference loop, box store"]
        TA["task_audio.cpp<br/>codec in, codec out, G.711-A"]
        TW["task_webrtc.cpp<br/>PeerConnection + signaling"]
    end

    subgraph CORE["core/ - app services, no tasks"]
        WAPI["webrtc_api.h<br/>send video/audio, keyframe request"]
        DET["detector.h<br/>detector_iface_t - the swap point"]
        OSD["osd.c<br/>YUV420 box rasteriser + dirty rows"]
        YS["yuv_sample.c<br/>YUV420 -> small RGB565"]
        G7["g711.c<br/>A-law both ways"]
        PO["playout.c<br/>far end's voice: order, gaps, delay"]
        VC["voice.c<br/>microphone: echo, noise, level"]
    end

    subgraph HAL["hal/ - thin wrappers, no policy"]
        HVC["hal_video_capture.c<br/>V4L2 MIPI-CSI"]
        HENC["hal_h264_encoder.c<br/>V4L2 m2m encoder"]
        HAUD["hal_audio.c<br/>I2S + ES8311"]
        HNET["hal_netif.c<br/>Ethernet and Wi-Fi, waits for IP"]
        HVI["hal_video_init.c<br/>esp_video_init + shared I2C bus"]
    end

    MAIN["app_main.cpp<br/>boot only"]
    CFG["app_config.h<br/>every tunable"]

    subgraph EXT["Components"]
        PD["components/pedestrian_detect<br/>Pico s8 v1 wrapper"]
        SPX["components/speexdsp<br/>echo, noise, level"]
        ESPVIDEO["esp_video - V4L2 devices"]
        ESPDL["esp-dl - quantised NN runtime"]
        CODECDEV["esp_codec_dev"]
        LIBPEER["libpeer + srtp + usrsctp"]
        IDF["ESP-IDF: I2S, I2C, esp_cache, lwIP, FreeRTOS"]
    end

    MAIN --> HNET & HVI & HAUD & TV & TA & TS & TW
    TV --> HVC & HENC & DET & OSD & YS & WAPI
    TD --> DET & PD
    TA --> HAUD & WAPI & G7 & PO & VC
    TW --> WAPI & PO & LIBPEER
    PO --> G7
    VC --> SPX
    TD -. "implements" .-> DET
    OSD --> DET
    PD --> ESPDL
    HAUD --> CODECDEV
    HVI --> ESPVIDEO
    HVC & HENC --> ESPVIDEO
    HNET & LIBPEER --> IDF
    CFG -.-> TASK & CORE & HAL
```

The two edges that matter most are the ones that are *absent*: `task_video` has no
route to libpeer except through `webrtc_api`, and no route to the detector except
through `detector_iface_t`.

### File responsibilities

| File | Responsibility |
| --- | --- |
| [main/app_main.cpp](main/app_main.cpp) | Boot only: network up, video + audio init, spawn tasks, return |
| [main/app_config.h](main/app_config.h) | Every tunable: resolutions, rate control, stacks, priorities, cores |
| **hal/** | |
| [hal_video_capture.c](main/hal/hal_video_capture.c) | V4L2 MIPI-CSI: format, buffer mapping, acquire/release, and publishing CPU edits to DMA readers |
| [hal_h264_encoder.c](main/hal/hal_h264_encoder.c) | V4L2 m2m: rate control, encode one frame |
| [hal_audio.c](main/hal/hal_audio.c) | I2S std-mode channels, ES8311 codec, volume / mic gain. The codec returns what it plays on the right channel |
| [hal_netif.c](main/hal/hal_netif.c) | Ethernet, Wi-Fi or both behind one call that blocks until DHCP; says which of them is in use |
| [hal_video_init.c](main/hal/hal_video_init.c) | `esp_video_init()` with SCCB pins; creates the shared I2C bus |
| **core/** | |
| [webrtc_api.h](main/core/webrtc_api.h) | The only route to the PeerConnection |
| [detector.h](main/core/detector.h) | `detector_iface_t`: start with a frame source, read boxes back |
| [osd.c](main/core/osd.c) | Corner-mark rasteriser for packed `O_UYY_E_VYY`; reports the rows it dirtied, and knows nothing about cache |
| [yuv_sample.c](main/core/yuv_sample.c) | Reduces a packed YUV420 frame to a small RGB565 image on the CPU |
| [g711.c](main/core/g711.c) | G.711 A-law encode and decode |
| [playout.c](main/core/playout.c) | The far end's voice between network and loudspeaker: order, gaps, and how far behind to play |
| [voice.c](main/core/voice.c) | The microphone's clean-up: echo canceller, noise suppressor, automatic level |
| [whip.c](main/core/whip.c) | WHIP: trade the SDP offer for an answer over HTTPS, and end the session |
| [libpeer_config.h](main/core/libpeer_config.h) | libpeer's ring sizes and audio packet length; force-included into that component |
| **task/** | |
| [task_video.cpp](main/task/task_video.cpp) | Capture + pacing, OSD, encode, send, who gets which frame, 1 Hz stats |
| [task_detect.cpp](main/task/task_detect.cpp) | Inference on core 1, box store; implements `detector_pedestrian` |
| [task_audio.cpp](main/task/task_audio.cpp) | Both directions of the audio, in step with the codec, and the power-on tone |
| [task_webrtc.cpp](main/task/task_webrtc.cpp) | PeerConnection lifecycle, ICE callbacks, peer loop, and signaling: publish to WHIP for ever, or wait for browsers |
| [components/pedestrian_detect](components/pedestrian_detect) | `PedestrianDetect`: Pico s8 v1 model, preprocessor, `PicoPostprocessor` |
| [components/imx219](components/imx219) | Driver and image tuning for the Raspberry Pi Camera V2; see [section 5.3](#53-the-camera) |
| [components/speexdsp](components/speexdsp) | The parts of SpeexDSP that `voice.c` uses, with one change; see [section 9](#9-dependencies-and-local-patches) |

---

## 4. Task model

Core 0 has the video, the network and the microphone's clean-up. Core 1 has the detector,
which is what keeps a ~100 ms inference from stalling anything else, and above it the one
task that must never be late: `audio`, a few hundred microseconds every 10 ms to keep the
codec fed.

Capture and encode come first, although their deadline is not the hardest, because of
what a delay costs. The encode task sleeps through 39 of every 40 ms waiting for the
hardware and needs the CPU for under 2 ms per frame, but it needs it at once: until it
runs, the encoder sits idle. Measured with an emulated browser attached:

| Video priority, against 6 for `peer` | Wake-up delay after the hardware finishes | Encode loop, per frame | Frame rate |
| --- | --- | --- | --- |
| 5 (below) | 3.4 ms | 48 ms | 20 fps |
| **7 (above)** | **0.06 ms** | **41 ms** | **24-25 fps** |

`peer` is next because it drives ICE, DTLS and the RTP drain; it outranks the signaling
loop, which only polls MQTT. `voice` comes after it: 3 ms of arithmetic per packet, but the
packet may wait for several more. Next to the detector the same work left that 11 ms to
spare of every 200; it has 31 now. All of it is declared in
[app_config.h](main/app_config.h).

| Task name | Entry point | Core | Prio | Stack | Created by |
| --- | --- | --- | --- | --- | --- |
| `main` | `app_main` | 0 | 1 | 3584 | IDF startup (returns once tasks are up) |
| `video_cap` | `video_capture_task` | 0 | 7 | 4096 | [task_video.cpp](main/task/task_video.cpp) |
| `video_enc` | `video_encode_task` | 0 | 7 | 4096 | [task_video.cpp](main/task/task_video.cpp) |
| `peer` | `peer_connection_task` | 0 | 6 | 8192 | [task_webrtc.cpp](main/task/task_webrtc.cpp) |
| `audio` | `task_audio` | **1** | 5 | 5120, PSRAM | [app_main.cpp](main/app_main.cpp) |
| `voice` | `voice_task` | 0 | 5 | 5120, PSRAM | [task_audio.cpp](main/task/task_audio.cpp) |
| `detect` | `detect_task` | **1** | 4 | 8192 | `detector_pedestrian.start()` |
| `camera` | `task_video` | 0 | 4 -> 1 | 4096, PSRAM | [app_main.cpp](main/app_main.cpp) |
| `webrtc` | `task_webrtc` | 0 | 3 | 5120 | [app_main.cpp](main/app_main.cpp) |

`camera` opens the V4L2 devices, starts the detector and the two video tasks, then drops
itself to 1: from there it only prints statistics once a second. With Wi-Fi in the build
esp_hosted adds its own tasks at priority 23, above everything here.

`audio`, `voice` and `camera` keep their stacks in PSRAM, which leaves internal RAM to DMA
and to the detector (section 8). Such a task must not write to flash, NVS included, because
its stack is out of reach while the cache is off.

### Task interaction graph

```mermaid
graph LR
    CAP["video_cap"] -- "cap_queue, len 1<br/>frames to send, boxes drawn" --> ENC["video_enc"]
    CAP -- "det_queue, len 1<br/>spare frames" --> DET["detect"]
    DET -. "det_wants_frame" .-> CAP
    DET -- "get_boxes()" --> CAP
    ENC -- "webrtc_send_video()<br/>video ring" --> PEER["peer"]
    AUD["audio"] -- "s_recordings, len 4<br/>microphone + loudspeaker" --> VOI["voice"]
    VOI -- "webrtc_send_audio()<br/>audio ring" --> PEER
    PEER -- "playout_put()<br/>ring by timestamp" --> AUD
    WRTC["webrtc"] -- "peer_signaling_loop()" --> PEER
    PEER -- "webrtc_take_keyframe_request()" --> ENC
    VT["camera (stats)"] -. "reads counters" .-> ENC
```

### Shared state

| Symbol | Written by | Read by | Protection |
| --- | --- | --- | --- |
| `s_pc`, `s_state` | `task_webrtc.cpp` | private; reached only through `webrtc_*()` | none needed: set before the senders start, state is one word |
| video and audio rings | `video_enc`; `voice` | `peer` | lock-free, one producer and one consumer each, with barriers in libpeer's `buffer.c` |
| playout ring | `peer` | `audio` | mutex in `playout.c`, held for microseconds |
| `det_wants_frame` | `detect` raises, `video_cap` clears | `video_cap` | `volatile`; the two sides strictly alternate |
| `s_boxes` / `s_box_count` | `detect` | `video_cap` via `get_boxes()` | `s_box_mutex` |
| `s_keyframe_requested` | libpeer callback | `video_enc` | `volatile bool`, read-and-clear |
| `s_ctx` stats | `video_cap` / `video_enc` | `camera` | none (stats only) |

---

## 5. Boot sequence

### 5.0 The constructor phase, before `app_main`

IDF runs `do_global_ctors()` during startup, and components can hook it. This phase
allocates from internal RAM while nothing has had a chance to configure anything, and a
failure there is a boot-time panic rather than a recoverable error.

- **esp_hosted** registers `esp_hosted_host_init()` as a `__attribute__((constructor))`.
  It runs whenever the component is linked, with no runtime gate, and takes two DMA
  mempools from internal RAM: `RX_Q + 11` blocks of 1536 B and `TX_Q + 5` of 1600 B, plus
  a 5 KB stack per task. On failure it `assert()`s. The dependency is conditional in
  [idf_component.yml](main/idf_component.yml), so Ethernet-only builds do not link it at
  all.
- **Only ~107 KB of internal RAM exists at this point.** The 256 KB region at
  `0x4FF40000` holds the startup stacks and joins the heap only once the scheduler is
  running. With esp_hosted's default queues of 20 that left **about 3 KB of slack**: any
  build that grew IRAM code or static data by more than that boot-looped with
  `assert failed: vApplicationGetTimerTaskMemory port_common.c:97`. That is why
  [sdkconfig.defaults](sdkconfig.defaults) sets both SDIO queues to 10, which returns
  31 KB.
- **The detector** must *not* join this phase. `s_detect` is a `PedestrianDetect *`
  built inside `detector_pedestrian.start()`, not a file-scope instance — a static
  instance would load the esp-dl model from a constructor and take the internal RAM
  that other components' constructors are about to ask for.

The rule: nothing in this project may claim significant internal RAM from a global
constructor.

### 5.1 `app_main`

```mermaid
sequenceDiagram
    autonumber
    participant IDF as IDF startup
    participant M as app_main
    participant NET as hal_netif
    participant EV as esp_event loop
    participant AV as hal_video_init
    participant AA as hal_audio
    participant T as spawned tasks

    IDF->>M: app_main()
    M->>NET: hal_netif_start_and_wait_ip()
    NET->>NET: esp_netif_init(), esp_event_loop_create_default()

    opt APP_NETIF_AUTO or _ETH
        NET->>NET: esp_eth_mac_new_esp32 + esp_eth_phy_new_ip101 + driver install
        NET->>NET: esp_netif_new(ESP_NETIF_DEFAULT_ETH) + netif glue + attach
        NET->>EV: register on_eth_event, on_got_ip(IP_EVENT_ETH_GOT_IP)
        NET->>NET: esp_eth_start()
    end
    opt APP_NETIF_AUTO or _WIFI
        NET->>NET: esp_netif_create_default_wifi_sta() + esp_wifi_init()
        NET->>EV: register on_wifi_event, on_got_ip(IP_EVENT_STA_GOT_IP)
        NET->>NET: set STA config (WPA2/WPA3) + esp_wifi_start() + esp_wifi_set_ps(NONE)
        EV-->>NET: WIFI_EVENT_STA_START -> esp_wifi_connect(), again after every failure
        Note over NET: AUTO: if the C6 does not answer, log it and go on with Ethernet
    end

    Note over NET: blocks in xEventGroupWaitBits(GOT_IP_BIT), whichever comes first
    EV-->>NET: IP_EVENT_*_GOT_IP -> on_got_ip -> set GOT_IP_BIT
    NET-->>M: ESP_OK

    M->>AV: hal_video_init()
    AV->>AV: esp_video_init(csi cfg) - creates shared I2C0 bus, probes OV5647, then IMX219
    Note right of AV: registers the CSI, ISP and H.264 m2m V4L2 devices

    M->>AA: hal_audio_init()
    AA->>AA: i2c_master_get_bus_handle(I2C0) - joins the bus esp_video created
    AA->>AA: i2s_new_channel(6 x 10 ms) + init_std_mode(16-bit stereo @8k) + enable tx/rx
    AA->>AA: es8311_codec_new + esp_codec_dev_open + volume + mic gain
    alt init OK
        M->>T: create "audio" (prio 5, core 1), which creates "voice" (prio 5, core 0)
    else init failed
        M->>M: log "running without audio", continue
    end

    M->>T: create "camera" -> task_video (prio 4, core 0)
    M->>T: create "webrtc" -> task_webrtc (prio 3, core 0)
    Note over M: returns - the main task ends and its stack is freed
```

### 5.2 `task_video` internal init

```mermaid
sequenceDiagram
    autonumber
    participant TV as task_video
    participant CAP as hal_video_capture
    participant ENC as hal_h264_encoder
    participant DET as detector_pedestrian
    participant SUB as sub-tasks

    TV->>TV: hal_video_init() (idempotent no-op, already done in app_main)
    TV->>CAP: hal_vcap_open(1920x1080)
    CAP->>CAP: S_FMT YUV420, REQBUFS 5 MMAP, mmap + QBUF each

    TV->>ENC: hal_h264_open(I period 25, 2 Mbps, QP 22-51)
    ENC->>ENC: S_EXT_CTRLS rate control
    ENC->>ENC: S_FMT OUTPUT YUV420 + REQBUFS 1 USERPTR
    ENC->>ENC: S_FMT CAPTURE H264, sizeimage 2 MB + REQBUFS 1 MMAP
    TV->>ENC: hal_h264_start() - STREAMON both queues
    TV->>CAP: hal_vcap_start() - STREAMON
    TV->>TV: create cap_queue and det_queue, one slot each

    TV->>DET: start(fill_detector_input)
    DET->>DET: allocate one 240x270 RGB565 image, PSRAM
    DET->>DET: new PedestrianDetect() - loads the esp-dl model here, not statically
    DET->>SUB: create "detect" (prio 4, core 1)
    Note over TV: a failure here is logged, not fatal - video keeps streaming

    TV->>SUB: create "video_cap" and "video_enc" (prio 7, core 0)
    TV->>TV: vTaskPrioritySet(NULL, TASK_PRIO_STATS) - drop to 1

    loop every 1 s
        TV->>TV: log the counters and per-stage times, then reset them
    end
```

### 5.3 The camera

`esp_video_init()` tries every sensor driver that is compiled in, each at its own I2C
address, and takes the first that answers. There are two, so either camera can be plugged
in without rebuilding:

| | OV5647 (Pi Camera V1 and clones) | IMX219 (Pi Camera V2) |
| --- | --- | --- |
| Driver | `esp_cam_sensor` | [components/imx219](components/imx219), ours |
| I2C address | 0x36 | 0x10 |
| 1080p30 is | the centre of the array | the centre of the array, 39 of the lens's 62 degrees across |
| Auto exposure | in the sensor | esp_video's ISP controller, tuned by [imx219.json](components/imx219/imx219.json) |

The OV5647 is tried first. With a Pi Camera V2 plugged in, its driver logs `Get sensor ID
failed` and `Failed to detect camera sensor with address=36` at every boot. That is normal.

The IMX219 driver writes the same registers as Linux's. Three things differ because of the P4:

- **ISP clock.** Unbinned, the sensor can only send at its full 912 Mbps per lane, so the
  pixels of a line arrive at 182 million per second. esp_video 2.2.0 clocks the ISP at
  80 MHz. The ISP then reports its input buffer full and stops for good within the first two
  frames, as it does at 120 MHz. At 160 MHz and at 240, 40 starts out of 40 worked.
  `patches/espressif__esp_video.patch` makes it 160 MHz, which is what esp_video itself uses
  since 2.3.0. **If the log says `no frame from the camera` every second, check that this patch
  is applied.**
- **Black level.** The sensor adds 64 to every 10-bit pixel. An ISP before chip revision 3
  cannot subtract it, and white balance would turn it into a colour cast in the shadows, so
  the driver has the sensor add 8 instead.
- **White balance in two steps.** Before revision 3, esp_video multiplies the automatic white
  balance into the colour matrix. Nothing after the matrix clips a burnt-out lamp back to
  white, so lamps came out pink. A fixed part (red x1.25, blue x1.55) is therefore applied
  earlier, by the lens shading table, where every channel stops at full scale.

[imx219.json](components/imx219/imx219.json) is generated by
[make_tuning.py](components/imx219/make_tuning.py), which explains its numbers. Colour and lens
shading are Raspberry Pi's calibration of this module, published with libcamera; the rest is
Espressif's SC2336 tuning for the same chip revision.

If 0x64 answers on the bus and 0x10 does not, the sensor is unpowered, disconnected or dead,
and nothing in the firmware can change that. 0x64 is the module's crypto chip, which runs
straight from 3.3 V. The sensor needs 1.8, 2.8 and 1.2 V from three regulators on the module,
switched on by pin 11 of the ribbon ([module schematic](https://datasheets.raspberrypi.com/camera/camera-module-2-schematics.pdf)).
The board only pulls that pin up, through R53; no GPIO reaches it. First press the small
connector between the lens block and the module's board. If that does not help, measure the
regulators, the module's three 5-legged chips: no voltage points to the ribbon, correct
voltages to that small connector or to the sensor.

---

## 6. WebRTC session sequence

`CONFIG_APP_WHIP_URL` decides who starts the session. With an address in it the board
publishes to that server; left empty, it waits for browsers. It is one or the other,
because there is one PeerConnection and one uplink to share.

### 6.1 Publishing to a WHIP server

```mermaid
sequenceDiagram
    autonumber
    participant WT as webrtc task
    participant PT as peer task (libpeer)
    participant SV as WHIP server (SRS)

    loop for as long as the board runs
        WT->>PT: peer_connection_create_offer()
        PT-->>WT: on_offer(): SDP with a host candidate only
        WT->>SV: HTTPS POST, the offer (server certificate checked)
        SV-->>WT: 201, SDP answer + Location of the session
        WT->>PT: peer_connection_set_remote_description()
        PT->>SV: ICE check, DTLS handshake -> COMPLETED
        par until 10 s pass without an answer from the server
            PT->>SV: H.264 (PT 102) + PCMA (PT 8), sender reports every second
        and
            PT->>SV: ICE check every 2.5 s, every 200 ms while an answer is overdue
        and
            SV-->>PT: NACK -> the packets go out again; PLI
        end
        WT->>SV: HTTPS DELETE, the session, repeated until it gets through
        Note over WT: wait 1, 2, 4, 8, then 10 s after each failure
    end
```

- No STUN or TURN: the server has a public address and learns ours from the ICE check.
- An ICE-lite server such as SRS answers checks but never sends any. The one every 2.5 s
  therefore serves both sides: SRS drops a publisher it has not heard from for 30 s, and
  the board starts over after 10 s without an answer.
- While a session exists, SRS refuses the same stream name with `409 StreamBusy`. That is
  why the DELETE comes before any new attempt. A reset loses the session's address, so
  after one it takes SRS's own timeout, 30 to 40 s, before the name is free again.
- The URL holds the stream's secret. It lives in `sdkconfig`, which git ignores, and is
  never logged.

Checked against SRS 8.0.12 on 2026-12-25, with this libpeer running on a PC and a 1080p,
2 Mbps clip in place of the camera, so that the network could be broken on purpose:

| Situation | What a viewer of the server gets |
| --- | --- |
| good network | 24.9 fps, 49.7 audio packets/s of 50, 1 packet in 9000 lost |
| 5 % of the video packets lost on the way | nothing lost, resent packets 26 ms late; 5.5 % lost without resending |
| 15 % lost | 0.2 % lost |
| no network for 14 s | picture back as soon as the network is |

On the board itself, over a radio link that kept failing: every session came back by
itself, free memory did not move over six reconnects, and the encoder never fell below
24 fps.

The server also offers the stream as FLV, with the audio converted to AAC. That depends on
the sender reports: without them it delivers nothing.

### 6.2 A browser that connects by itself

```mermaid
sequenceDiagram
    autonumber
    participant WT as webrtc task
    participant LP as libpeer
    participant SIG as MQTT broker
    participant BR as Browser peer
    participant PT as peer task
    participant VE as video_enc
    participant AU as voice

    WT->>WT: build PeerConfiguration<br/>ice_servers[0]=CONFIG_STUN_URL, [1]=TURN (if CONFIG_TURN)<br/>audio_codec=CODEC_PCMA, video_codec=CODEC_H264, datachannel=BINARY
    WT->>LP: peer_init()
    WT->>LP: peer_connection_create(&cfg) -> s_pc
    WT->>LP: register oniceconnectionstatechange / ondatachannel / onaudiotrack / on_request_keyframe
    WT->>SIG: peer_signaling_connect(CONFIG_SIGNALING_URL, token, s_pc)
    WT->>PT: create "peer" task (prio 6, core 0)

    par signaling loop (webrtc task)
        loop every 10 ms
            WT->>SIG: peer_signaling_loop()
        end
    and PC loop (peer task)
        loop every 1 ms while connecting, every 5 ms once COMPLETED
            PT->>LP: peer_connection_loop(s_pc) - ICE / DTLS / drain the rings / receive
        end
    end

    BR->>SIG: JSON-RPC "offer" request on /public/(id)/invoke
    SIG-->>WT: delivered via peer_signaling_loop()
    WT->>LP: create the SDP offer, gather candidates (STUN, TURN)
    LP->>BR: SDP offer on /public/(id)/result
    BR->>SIG: "answer" request carrying the browser's SDP
    WT->>LP: peer_connection_set_remote_description()
    LP->>BR: ICE connectivity checks (STUN, TURN relay if enabled)
    BR-->>LP: ICE responses, selected candidate pair
    LP->>BR: DTLS handshake (ECDSA cert)
    BR-->>LP: DTLS finished -> SRTP keys derived

    LP-->>WT: on_ice_state_change(PEER_CONNECTION_COMPLETED) -> s_state
    LP-->>WT: on_dc_open() -> s_datachannel_open = true

    Note over VE,AU: both senders do nothing until s_state == PEER_CONNECTION_COMPLETED

    loop per encoded frame
        VE->>LP: webrtc_send_video() - copy into the video ring, no lock
        PT->>LP: next pass: packetise, stamp from the clock, encrypt
        LP->>BR: RTP/SRTP H.264
    end

    loop every 20 ms
        AU->>LP: webrtc_send_audio() - copy into the audio ring, no lock
        LP->>BR: RTP/SRTP PCMA (PT 8)
    end

    loop when the browser talks
        BR->>LP: RTP/SRTP PCMA
        LP-->>PT: on_audio_track() -> playout_put()
    end

    BR-->>LP: PLI / FIR
    LP-->>WT: on_request_keyframe() -> s_keyframe_requested = true
    WT-->>VE: webrtc_take_keyframe_request() returns true
    VE->>VE: the driver has no force-IDR control - the next periodic IDR serves it

    BR-->>LP: ICE disconnected
    LP-->>WT: on_ice_state_change(!= COMPLETED) -> s_state, s_datachannel_open = false
    Note over VE,AU: senders stop pushing - libpeer re-negotiates on the next offer
```

Once the peer task is running, `task_webrtc` loops forever on `peer_signaling_loop()`. When
the broker hangs up, or cannot be reached, it tries again every 5 s; when the network
changes, at once. There is no teardown path for the PeerConnection.

### 6.3 Changing networks while streaming

With `APP_NETIF_AUTO` Wi-Fi stays connected while Ethernet carries the stream, so that it can
take over at once. Three things decide which way packets go, and each needs a nudge:

| Packets to | Go to | What the project does |
| --- | --- | --- |
| the Internet | the interface with an address and the highest route priority | gives Ethernet 110; Wi-Fi has 100, and Ethernet would have 50 |
| an address in the local network | the first interface in lwIP's list that is in that network | moves Ethernet to the front whenever an address arrives; otherwise, with cable and Wi-Fi on the same router, whichever started last wins |
| the DNS server | the one the last lease named | `ESP_NETIF_SET_DNS_PER_DEFAULT_NETIF`: the one of the interface in use. Also puts it back whenever either interface starts DHCP, because esp_netif then clears the servers of both, for good if nobody answers |

```mermaid
sequenceDiagram
    autonumber
    participant ETH as Ethernet driver
    participant WT as webrtc task
    participant PT as peer task (libpeer)
    participant SV as WHIP server

    Note over PT,SV: streaming over Ethernet
    ETH->>ETH: cable out, seen within 500 ms -> default route to Wi-Fi
    WT->>WT: hal_netif_active() differs, polled every 100 ms
    WT->>PT: peer_connection_network_changed()
    PT->>SV: ICE check from the new address, every 200 ms until answered
    SV-->>PT: answer; from now on the server listens to that address
    Note over PT,SV: same session, same keys, same RTP sequence
    alt nothing answered for 7.5 s
        PT-->>WT: CLOSED
        WT->>SV: a new session, section 6.1
    end
```

The socket is not bound to an interface, so the packets themselves change over with the
default route. The ICE check is what lets the server follow. Without it a server drops
media from an address it does not know until the next check comes along, up to 2.5 s later.

A browser follows in the same way if the packets reach it. Behind a NAT they do not, because
they come from an address it never sent anything to. The session then closes after 7.5 s and
the browser has to ask again. The connection to the MQTT broker is TCP and always has to be
made anew.

Tried on 2026-12-25 with detection on, publishing to SRS. The cable was "pulled" by powering
down the Ethernet PHY from software:

| Situation | Result |
| --- | --- |
| cable in while streaming over Wi-Fi | 25 fps from the first second on; Wi-Fi carried on during the 3.5 s that link and DHCP took |
| cable out | noticed after 0.3 to 0.6 s; from there on it is up to the radio, see [DATAFLOW.md section 7](DATAFLOW.md#over-real-wi-fi) |
| out and in 14 times within 70 s | one and the same session, encoder at 24-25 fps, no AES error |
| booted without a cable | publishes over Wi-Fi, moves over when the cable comes |
| cable into a network where nobody answers DHCP | stays on Wi-Fi, names still resolve |
| C6 does not answer | publishes over Ethernet; goes on after the cable was out and back in |
| both on one network (Ethernet given an address there by hand) | packets for the router leave by Ethernet; by Wi-Fi without the reordering |
| address changed in mid-stream, libpeer on a PC | 0 of 3912 packets lost, against 177 of 4283 without the ICE check |

Ethernet is used as soon as DHCP has given it an address. Whether the network behind it leads
anywhere is not checked.

---

## 7. Configuration surface

All project options live in [main/Kconfig.projbuild](main/Kconfig.projbuild) under five
menus, plus the model options in
[components/pedestrian_detect/Kconfig](components/pedestrian_detect/Kconfig). `sdkconfig`
is git-ignored, so the values below are the board's, not necessarily yours.

| Menu | Key options | Value on this board |
| --- | --- | --- |
| IPC Internet | `APP_NETIF_AUTO` / `_ETH` / `_WIFI` | `APP_NETIF_AUTO`: Ethernet while a cable is in, Wi-Fi otherwise |
| | `ESP_ETH_PHY_ADDR` / `_RST_GPIO` / `_MDC_GPIO` / `_MDIO_GPIO` | 1 / 51 / 31 / 52 |
| | `ESP_WIFI_SSID` / `_PASSWORD` | kept in `sdkconfig` even when Ethernet is selected |
| IPC Wertc | `APP_WHIP_URL` | set; empty means: wait for browsers, with the options below |
| | `SIGNALING_URL` | `mqtts://broker.emqx.io/public/striped-lazy-panda` |
| | `SIGNALING_TOKEN` | *(empty)* |
| | `STUN_URL` | `stun:stun-connect.fcam.vn:3478` |
| | `TURN` / `TURN_URL` / `_USERNAME` / `_CREDENTIAL` | enabled, `turn:turn-connect.fcam.vn:3478` |
| IPC Features | `APP_ENABLE_AI` | `y` by default |
| IPC Video | `APP_MIPI_CSI_SCCB_I2C_PORT` / `_SCL_PIN` / `_SDA_PIN` / `_FREQ` | 0 / 8 / 7 / 100000 |
| | `APP_MIPI_CSI_SENSOR_RESET_PIN` / `_PWDN_PIN` | -1 / -1 (unused) |
| IPC Audio | `APP_AUDIO_I2C_NUM` / `I2S_NUM` | 0 / 0 |
| | `APP_AUDIO_I2S_MCK/BCK/WS/DO/DI_IO`, `PA_IO` | 13 / 12 / 10 / 9 / 11, 53 |
| | `APP_AUDIO_SAMPLE_RATE` / `MCLK_MULTIPLE` | 8000 / 384 |
| | `APP_AUDIO_VOLUME` / `MIC_GAIN` / `WELCOME_TONE` | 100 / 18 / `y` |
| models: pedestrian_detect | `PEDESTRIAN_DETECT_PICO_S8_V1`, model location | `y`, flash rodata |

IDF options that performance depends on are set in
[sdkconfig.defaults](sdkconfig.defaults). **Defaults only apply to symbols your
`sdkconfig` does not already have**, so an existing one keeps its old values until you
change them in `menuconfig`:

| Option | Value | Why |
| --- | --- | --- |
| `SPIRAM_USE_MALLOC` | `y` | lets `malloc()` overflow into PSRAM; with `SPIRAM_USE_CAPS_ALLOC` it eats the RAM that DMA needs. Detection next to Wi-Fi does not compile without it |
| `SPIRAM_MALLOC_ALWAYSINTERNAL` | 1024 | anything larger goes to PSRAM first |
| `SPIRAM_MALLOC_RESERVE_INTERNAL` | 32768 | kept back for explicit DMA/internal requests |
| `ESP_HOSTED_SDIO_TX_Q_SIZE` / `RX_Q_SIZE` | 10 / 10 | builds with Wi-Fi; see section 5.0 |

Two options that look tempting were measured and left alone:

- `COMPILER_OPTIMIZATION_PERF` (-O2) changed nothing that matters: 23.7 against 23.6 fps,
  inference 104 against 105 ms. The pipeline waits on memory, not on instructions.
- `SPIRAM_XIP_FROM_PSRAM` makes the network code about a third cheaper, but slows
  inference from 105 to **528 ms**.

Everything that is **not** a Kconfig option lives in one file,
[main/app_config.h](main/app_config.h). Notable values:

| Constant | Value | Note |
| --- | --- | --- |
| `CAM_WIDTH` / `CAM_HEIGHT` | 1920 / 1080 | the only 1080p mode of either camera, at 30 fps |
| `VIDEO_QUEUE_LEN` / `CAP_BUF_COUNT` | 1 / 5 | buffer count derives from the queue: + 4 |
| `ENC_OUT_BUF_COUNT` / `H264_MAX_FRAME_BYTES` | 1 / 2 MB | the driver encodes synchronously, so a second buffer is useless; one frame that does not fit stops the video until a restart |
| `H264_TARGET_FPS` | 25 | the most the encoder sustains with the detector running |
| `H264_I_PERIOD` / `BITRATE` / `MIN_QP` / `MAX_QP` | = TARGET_FPS / 2000000 / 22 / 51 | the driver uses the I period as the frame rate too |
| `DET_WIDTH` / `DET_HEIGHT` / `DET_MAX_BOX` | 240 / 270 / 5 | 1/8 and 1/4 of the frame, exact and even |
| `DET_MAX_WAIT_MS` | 500 | the detector's guarantee when pacing leaves no spare frames |
| `OSD_Y/U/V`, `OSD_THICKNESS`, `OSD_CORNER_LEN` | 76/84/255, 4 px, 48 px | red corner marks |
| `AUDIO_BLOCK_MS` / `AUDIO_DMA_BLOCKS` / `AUDIO_LEAD_BLOCKS` | 10 / 6 / 2 | one turn of the audio task; the I2S ring; how much of it is filled ahead of the loudspeaker |
| `AUDIO_PLAYOUT_START_MS` / `MARGIN_MS` / `WINDOW_MS` | 40 / 10 / 2000 | how far behind the network the far end's voice is played |
| `AUDIO_ECHO_TAIL_PACKETS` / `SUPPRESS_DB` | 7 / -50 | 140 ms of echo; how far the rest is pushed down |
| `AUDIO_AGC_LEVEL` / `RISE_DB` | 11000 / 40 | voices end up around -20 dBFS |
| `WEBRTC_PEER_ICE_LOOP_MS` / `WEBRTC_PEER_LOOP_MS` | 1 / 5 | libpeer times ICE by loop count, so the first must stay 1 |

A second, smaller file holds libpeer's own settings,
[main/core/libpeer_config.h](main/core/libpeer_config.h). libpeer keeps its defaults
behind `#ifndef`, and `main/CMakeLists.txt` force-includes this header into that
component so these win:

| Constant | Value | Purpose |
| --- | --- | --- |
| `CONFIG_AUDIO_DURATION` | 20 ms | RTP audio timestamp step; also `AUDIO_SAMPLES_PER_PACKET` |
| `CONFIG_VIDEO_BUFFER_SIZE` | 300 KB | outgoing ring, must hold the largest IDR |
| `CONFIG_AUDIO_BUFFER_SIZE` | 4200 B | outgoing ring, 25 packets = 500 ms |
| `CONFIG_DATA_BUFFER_SIZE` | 1 KB | outgoing datachannel ring (the app never sends) |
| `CONFIG_MQTT_READ_TIMEOUT` | 200 ms | how long an offer can wait for the signaling task |

---

## 8. Memory layout

### Flash / partitions

[partitions.csv](partitions.csv):

| Name         | Type        | Offset  | Size           |
| ------------ | ----------- | ------- | -------------- |
| `nvs`      | data/nvs    | 0x9000  | 24 KB          |
| `phy_init` | data/phy    | 0xf000  | 4 KB           |
| `factory`  | app/factory | 0x10000 | **4 MB** |

The 4 MB app partition is oversized on purpose: `PEDESTRIAN_DETECT_MODEL_IN_FLASH_RODATA`
links the packed `.espdl` model into the binary.

### RAM

| Allocation | Where | Size | Notes |
| --- | --- | --- | --- |
| 5x capture buffers | V4L2 mmap, PSRAM | 5 x 3.1 MB | 1920x1080x1.5 packed YUV420 |
| 1x H.264 bitstream buffer | V4L2 mmap, PSRAM | 2 MB | one byte per pixel; 640 KB was too little for a start in the dark |
| encoder reference frame | esp_h264 driver, PSRAM | ~3.1 MB | |
| encoder reference window + deblocking lines | esp_h264 driver, **internal only** | 150 KB | the largest user of internal RAM; grows with the picture width |
| 1x detector input image | PSRAM | 127 KB | 240x270x2 RGB565 |
| ESP-DL model | PSRAM, with ~35 KB of small internal allocations | | |
| libpeer PeerConnection + rings | PSRAM | 25 KB + 305 KB | see section 9 |
| echo canceller, noise suppressor | PSRAM | 94 KB | none of it internal, see `components/speexdsp/config.h` |
| mbedTLS heap | `CONFIG_MBEDTLS_EXTERNAL_MEM_ALLOC=y` | PSRAM | keeps DTLS off internal RAM |
| esp_hosted mempools (Wi-Fi) | internal, DMA | 56 KB | 87 KB at the default queue length of 20 |
| Ethernet driver | internal, DMA | 16 KB | 10 + 6 buffers of 512 B, descriptors, a task |

Internal DMA-capable RAM is the scarce resource, and builds with Wi-Fi are the tight case
(section 5.0). The default one, with both networks and the detector, keeps about 27 KB of it
free while streaming, and 15.5 KB was the least seen in any run. The figure differs by up to
8 KB from one boot to the next, because small `malloc()`s and task stacks race for the last
ordinary internal RAM. That is harmless: `malloc()` then goes on to PSRAM and cannot touch
the 32 KB set aside for DMA. If a build fails to boot or to load the model, leave out the
network you do not need, shrink the SDIO queues further, or turn `APP_ENABLE_AI` off.

---

## 9. Dependencies and local patches

Declared in [main/idf_component.yml](main/idf_component.yml):

| Component                     | Version | Used for                                        |
| ----------------------------- | ------- | ----------------------------------------------- |
| `espressif/esp_video`       | 2.2.0   | V4L2 MIPI-CSI, ISP, H.264 m2m devices           |
| `espressif/esp-dl`          | ~3.1.0  | quantised NN runtime for the Pico detector      |
| `espressif/esp_codec_dev`   | ^1.5.10 | ES8311 driver + I2S data interface              |
| `sepfy/libpeer`             | ^0.0.3  | WebRTC (ICE / DTLS-SRTP / RTP / MQTT signaling) |
| `espressif/esp_wifi_remote` | 1.6.1   | Wi-Fi via`esp_hosted` co-processor            |

`esp_hosted` is pinned to 2.12.6 and pulled in only for builds with Wi-Fi. Its newer
releases are visible to the component manager all the same: since 3.1.0 (2026-11-05), the
manager's update check fails every such configure with `Missing required kconfig option
after retry`. The root [CMakeLists.txt](CMakeLists.txt) turns that check off with
`IDF_COMPONENT_CHECK_NEW_VERSION=0`.

[components/speexdsp](components/speexdsp) is a copy of the few files of SpeexDSP 1.2.1 that
cancel echo and suppress noise. It is in the tree because the component registry has none, and
because one function is written anew; its [README](components/speexdsp/README.md) says what and
why.

`managed_components/` is git-ignored and re-fetched by the component manager, so local
fixes live as patch files applied by `./patches/apply.sh` (idempotent):

- **`patches/sepfy__libpeer.patch`** — the substantive one:
  - `rtp.c` / `rtp.h`: video timestamps come from the clock instead of a fixed step per
    frame, so dropped frames cannot slow the receiver's timeline. Video goes out as payload
    type 102, the one the offer describes correctly; SRS accepts no other. The header of an
    incoming packet is read in full, and its timestamp handed on.
  - `buffer.c`: rings live in PSRAM and are safe lock-free between one producer and one
    consumer. Entries stay aligned after a wrap: they used not to, and about once an hour
    of streaming a size word was written across the end of the ring, into the heap.
  - `peer_connection.c`: drains audio before video, empties both rings every pass, lets
    the 25 KB PeerConnection live in PSRAM, resets the fingerprint on renegotiation, and
    frees the last DTLS session before the next (38 KB leaked with every reconnect).
    Resends video packets on NACK, out of a history of 512 (675 KB of PSRAM). Sends a lost
    handshake packet again after a second; it used to go out only once, so that a single loss
    cost the whole session. Gives up a peer that leaves in the middle of the handshake after
    10 s; it used to block the board for good. Drops packets that cannot be decrypted, such as
    duplicates; they used to go to the loudspeaker still encrypted, as bursts of noise. Takes
    in up to 16 packets per pass, because after a hole in the network they come all at once.
  - `rtcp.c`: sender reports, which tie the audio and video timelines together.
  - `agent.c`: waits a real second for each STUN reply and ignores replies of the wrong
    kind. Gathering uses one socket for every server, and taking the STUN server's answer
    for the TURN server's used to lose the relay candidate. Sends an ICE check every 2.5 s
    and counts the answers as signs of life; `peer_connection_network_changed()` asks at once.
  - `stun.c` / `stun.h`: every length in a received STUN message is bounded by how many bytes
    actually arrived before it is used, so an oversized or lying attribute can no longer read or
    write past `StunMessage`. A crafted 1300-byte packet used to overflow its 256-byte `buf` on
    the peer task's stack — remotely, from anyone who can send a UDP datagram to the media port,
    before any handshake, overwriting the return address; found by review and reproduced on the
    board (the device panicked with the attacker's bytes in `MEPC`/`RA`). `agent_recv()` drops a
    datagram larger than that buffer, and `peer_connection.c` hands each datagram to mbedTLS only
    once so an undecryptable one cannot be replayed into a stall. The reserved byte of a
    mapped-address attribute and the 0-3 padding bytes of every attribute are now zeroed, so a
    reply carries no uninitialised stack (pre-existing, found with valgrind while hardening this).
  - `socket.c`: waits up to 50 ms for room when the network queue is full, instead of
    dropping the rest of a keyframe; once that fails, drops at once until something gets
    through again.
  - `ice.c` / `config.h`: bounds checks on remote candidates, ECDSA DTLS, 4 KB SDP buffer.
  - `dtls_srtp.c`: certificate and fingerprint validation.
  - `ssl_transport.c`, `peer_signaling.c`: failed and lost broker connections are reported to
    the application, which can then connect again. A short MQTT read timeout of its own.
  - `ports.c`: offers the address of the interface that has the default route.
- **`patches/sepfy__srtp.patch`** — swaps libsrtp's software AES-ICM and HMAC-SHA1 for
  mbedTLS versions that run on the P4's AES and SHA peripherals.
- **`patches/espressif__esp_video.patch`** — clocks the ISP at 160 MHz instead of 80. Without
  it the IMX219 delivers no picture; see [section 5.3](#53-the-camera). Drop it when moving to
  esp_video 2.3.0 or later.

The root CMake file also forces `CMAKE_POLICY_VERSION_MINIMUM=3.5` (cache and env) so
CMake 4.x accepts the libpeer/srtp/usrsctp component files, and sets `MINIMAL_BUILD ON`.

---

## 10. Known gaps

| # | Item | Where |
| --- | --- | --- |
| 1 | **The frame rate a viewer gets over Wi-Fi is still unknown.** The board itself keeps up: 24.4 to 24.8 fps while streaming over Wi-Fi on 2026-12-25, against 8 to 9 before the redesign. But the radio of the one board tried did not carry the stream: the router stopped hearing it for up to 30 s at a time, although it stood close by (-38 dBm) and everything the router sent arrived. See [DATAFLOW.md section 7](DATAFLOW.md#over-real-wi-fi). | |
| 2 | **esp_hosted busy-waits at priority 23.** When the C6 has no free receive buffer, `sdio_is_write_buffer_available()` retries after 400 and then 800 us, and IDF's `usleep()` spins for anything under one tick. If core 0 is starved while streaming over Wi-Fi, look here first. | esp_hosted's `sdio_drv.c` |
| 3 | **On-demand IDR is impossible through esp_video.** Its H.264 device implements only I_PERIOD, BITRATE, MIN_QP and MAX_QP, and reads the GOP length only at STREAMON. A joining browser waits up to one GOP (a second) for its first decodable frame. | [hal_h264_encoder.c](main/hal/hal_h264_encoder.c) |
| 4 | **`I_PERIOD` doubles as the assumed frame rate** (`.gop = gop, .fps = gop`), so it also sets how the rate controller divides the bitrate across a second. `H264_TARGET_FPS` should stay near the rate the pipeline really sustains. | esp_video's `esp_video_h264_device.c` |
| 5 | Stack sizes are uniform rather than measured. Add `uxTaskGetStackHighWaterMark()` to the stats line while tuning, then size them in `app_config.h`. | [app_config.h](main/app_config.h) |
| 6 | Stats counters are updated from `video_cap`/`video_enc` and reset from `camera` without synchronisation. Harmless for diagnostics; the numbers can be off by one. | [task_video.cpp](main/task/task_video.cpp) |
| 7 | **Two-way audio has not been heard through a loudspeaker.** None was connected to the board at hand. The echo it was tested with was made in software from what the codec really played, reflections included; a real loudspeaker adds its own distortion. See [DATAFLOW.md section 5](DATAFLOW.md#5-audio-path). | [voice.c](main/core/voice.c) |
| 8 | **While the far end talks the stream drops to 24 fps.** The encoder has 0.5 ms to spare per frame, and the echo canceller's share of the PSRAM bandwidth costs it 0.7. | [voice.c](main/core/voice.c) |
| 9 | **Nothing restarts a stalled camera.** If the ISP ever stops (see [section 5.3](#53-the-camera)), `video_cap` logs `no frame from the camera` every second and the picture stays frozen until a reboot. Not seen since the ISP runs at 160 MHz. | [task_video.cpp](main/task/task_video.cpp) |
