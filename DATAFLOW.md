# Data Flow

How bytes actually move through the firmware: buffer ownership, pixel layouts,
handoff points, cache maintenance, timing, and backpressure.

For structure, tasks and boot order see [ARCHITECTURE.md](ARCHITECTURE.md).

---

## 1. End-to-end map

```mermaid
graph TD
    OV["IMX219 or OV5647<br/>RAW10 1920x1080 @30fps"]
    CSI["MIPI-CSI RX + ISP<br/>(esp_video)"]
    CAPBUF["capture buffers<br/>5 x 3 110 400 B<br/>packed YUV420, PSRAM"]
    PACE{"video_cap:<br/>on the 25 fps grid?"}
    CAPQ["cap_queue, len 1<br/>descriptors only"]
    DETQ["det_queue, len 1<br/>descriptors only"]
    SAMPLE["yuv420_sample_rgb565()<br/>CPU, core 1<br/>-> 240x270 RGB565"]
    DL["ESP-DL Pico s8 v1<br/>preproc -> infer -> NMS"]
    BSTORE["s_boxes[5] + s_box_count<br/>guarded by s_box_mutex"]
    OSDB["osd_draw_boxes_yuv420()<br/>corner marks, in place"]
    H264["H.264 HW encoder (m2m)<br/>one 2 MB bitstream buffer"]
    VRING["libpeer video ring<br/>300 KB, PSRAM"]
    LP["peer task<br/>RTP -> SRTP -> ICE"]
    NET["Ethernet / Wi-Fi -> browser"]

    MIC["ES8311<br/>left: microphone<br/>right: what it plays"]
    VOICE["voice_clean()<br/>echo, noise, level"]
    G711["g711a[160]<br/>A-law, 20 ms"]
    ARING["libpeer audio ring"]
    PLAY["playout ring<br/>PCM by RTP timestamp"]
    SPK["ES8311 DAC"]

    OV --> CSI --> CAPBUF --> PACE
    PACE -- "yes" --> OSDB --> CAPQ --> H264 --> VRING --> LP
    PACE -- "no: spare frame,<br/>if the detector is waiting" --> DETQ --> SAMPLE --> DL --> BSTORE
    BSTORE -- "x8, x4" --> OSDB
    MIC --> VOICE --> G711 --> ARING --> LP
    LP --> NET
    LP -- "PCMA from the browser" --> PLAY --> SPK
    SPK -. "reference" .-> MIC
```

One rule shapes this picture: **the hardware encoder is the bottleneck, so nothing is
allowed to make it wait.** It needs 39 of the 40 ms in every frame interval (§7). The
encode task therefore does nothing but encode and copy the result into a ring. Boxes are
drawn on the next frame while the encoder is still busy with the current one, and
detection lives on the frames the stream throws away.

---

## 2. Video path, frame by frame

### 2.1 Capture task

`video_capture_task` in [task_video.cpp](main/task/task_video.cpp) drains the camera as
fast as it delivers and decides, per frame, who gets it:

```
frame = VIDIOC_DQBUF                               ; blocks until the sensor finishes one
if not on the 25 fps grid, or the detector is starved:
    pace_drop++   -> spare frame
elif cap_queue is full:
    cap_drop++    -> spare frame                   ; the encoder is behind
else:
    draw the latest boxes, publish the rows drawn on
    cap++         -> encoder

spare frame: to the detector if it is waiting for one, else straight back to the driver
```

Only the descriptor travels through a queue. 3 MB of pixels never gets copied. The queue
is checked before drawing, so a frame the detector gets never has boxes on it.

`on_frame_grid()` advances a deadline by `VIDEO_FRAME_INTERVAL_US` per accepted frame, so
30 fps in gives an exact 25 fps out: one frame in six is dropped, every 200 ms.

### 2.2 Encode task

```mermaid
sequenceDiagram
    autonumber
    participant CAP as video_cap
    participant ENC as video_enc
    participant BST as s_boxes (mutex)
    participant HW as H.264 m2m device
    participant RB as libpeer video ring
    participant PT as peer task

    CAP->>BST: get_boxes() - snapshot of the latest result
    CAP->>CAP: osd_draw_boxes_yuv420() - corner marks, in place
    CAP->>CAP: hal_vcap_publish_rows() per dirtied band
    CAP->>ENC: cap_queue: descriptor
    ENC->>ENC: webrtc_take_keyframe_request()
    ENC->>HW: QBUF(OUTPUT, USERPTR = the capture buffer)
    ENC->>HW: DQBUF(CAPTURE) - this is what starts the encode, and blocks for all of it
    ENC->>HW: DQBUF(OUTPUT) - reclaim the input slot
    ENC->>CAP: hal_vcap_release() - before sending, so the driver gets it back early
    ENC->>RB: webrtc_send_video() - memcpy into the ring, lock-free
    ENC->>HW: QBUF(CAPTURE) - recycle the bitstream buffer
    PT->>RB: drained every 5 ms: packetise, encrypt, sendto()
```

The send stage is only a `memcpy`. RTP fragmentation, SRTP and the UDP transmit all
happen later, on the `peer` task.

### 2.3 Buffer ownership over one frame

| Stage | Owner of the capture buffer | Notes |
| --- | --- | --- |
| after `VIDIOC_QBUF` | camera DMA | driver writes ISP output |
| after `VIDIOC_DQBUF` | `video_cap` | draws the boxes if the frame is to be sent, then hands it to exactly one consumer |
| from `cap_queue` | `video_enc` | read by the encoder hardware |
| from `det_queue` | `detect` | read by the CPU for ~18 ms, never written |
| after `hal_vcap_release()` | camera DMA again | cycle repeats |

A frame has one owner at a time, so nothing here is reference-counted. The detector's
frames have never had boxes drawn on them, because the encoder never sees those frames.

The application can hold four buffers at once: one in the capture task, one queued, one
encoding, one with the detector. `CAP_BUF_COUNT` is one more than that. With fewer, the
CSI driver runs out and silently overwrites the buffer it just filled: no counter, no
log, just a lower `cap`.

There is one encoder input slot (`USERPTR`) and one bitstream buffer. The driver encodes
synchronously inside `VIDIOC_DQBUF`, so a second bitstream buffer would never be used.

---

## 3. Detection side branch

### 3.1 Where its frames come from

The detector **pulls**. When it is ready for another image it calls the `det_fill_fn` it
was given at start, which raises `det_wants_frame` and blocks on `det_queue`. The capture
task checks that flag whenever it has a frame the encoder is not getting:

| Source | When | Cost to the stream |
| --- | --- | --- |
| frame dropped by pacing | 5 a second at 25 of 30 fps | none |
| frame dropped because the encoder is behind | under overload | none, it was lost anyway |
| frame taken from the stream | only after `DET_MAX_WAIT_MS` (500 ms) without a spare | one frame |

The flag matters: without it a frame would sit in `det_queue` for the whole of an
inference, holding a capture buffer and going stale.

The last row is the backstop for a camera that delivers no more than `H264_TARGET_FPS`.
Pacing then drops nothing, and without the fallback detection would stop with nothing in
the log to say so.

### 3.2 Detector task

```mermaid
sequenceDiagram
    autonumber
    participant CAP as video_cap (core 0)
    participant DT as detect (core 1)
    participant DL as ESP-DL PedestrianDetect
    participant BST as s_boxes / s_box_mutex

    loop forever
        DT->>CAP: det_wants_frame = true, block on det_queue
        CAP-->>DT: a spare frame
        DT->>DT: yuv420_sample_rgb565() -> 240x270 RGB565
        DT->>CAP: hal_vcap_release()
        DT->>DL: s_detect->run(img)
        Note right of DL: resize to 224x224x3 in software<br/>Pico s8 v1 quantised inference<br/>score 0.5, NMS 0.5, top-k 10
        DL-->>DT: boxes in 240x270 coordinates
        DT->>BST: store_results() - up to 5, under the mutex
        DT->>DT: vTaskDelay(1) - keeps IDLE1 fed
    end

    Note over CAP,BST: asynchronously, on every frame that is sent
    CAP->>BST: get_boxes() - snapshot under the mutex
```

The box store is a **latest-value register**, not a queue. Every frame gets the most
recent completed result until the next one arrives, so at five detections
a second each result is drawn on about five frames, and is already ~120 ms old when it
first appears. There is no motion prediction or smoothing.

### 3.3 Coordinate mapping

```
detection space : 240 x 270   (DET_WIDTH x DET_HEIGHT)
frame space     : 1920 x 1080 (CAM_WIDTH x CAM_HEIGHT)

OSD_SCALE_X = 1920 / 240 = 8
OSD_SCALE_Y = 1080 / 270 = 4
```

Both factors must be exact, so boxes scale back by integers, and even, because the
sampler steps in whole pixel pairs and whole U/V row pairs. Both are `static_assert`ed.
The image is deliberately not 16:9: the model squashes whatever it gets to 224x224.

---

## 4. Pixel formats

### 4.1 Capture / encoder format: packed YUV420 (`O_UYY_E_VYY`)

The ESP32-P4 ISP output and the H.264 encoder input are **not** planar I420. Assuming
planar layout is the single most common source of corrupted OSD output on this chip.

```
stride = width + (width >> 1) = 1.5 * width        ; 2880 B for width = 1920
frame  = stride * height                            ; 3 110 400 B for 1920x1080

one row, repeated in 3-byte groups covering 2 luma pixels each:

  byte:   0     1     2     3     4     5     6     7     8   ...
        +-----+-----+-----+-----+-----+-----+-----+-----+-----+
row y   |  C  | Y0  | Y1  |  C  | Y2  | Y3  |  C  | Y4  | Y5  |
        +-----+-----+-----+-----+-----+-----+-----+-----+-----+
          ^ chroma byte: U when (y & 1) == 0, V when (y & 1) == 1
```

Address arithmetic (see [osd.c](main/core/osd.c)):

```c
int stride    = width + (width >> 1);
uint8_t *line = buf + (size_t)y * stride;
int group     = x >> 1;

line[group * 3 + 1 + (x & 1)] = Y;                  /* luma  */
line[group * 3]               = (y & 1) ? V : U;    /* chroma */
```

A U sample and a V sample together cover a 2x2 luma block (U from the even row, V from
the odd row) — 4:2:0 subsampling at 12 bits per pixel, hence the 1.5x stride.

### 4.2 Detector format: little-endian RGB565

`yuv420_sample_rgb565()` writes **standard little-endian** RGB565. esp-dl's default for
camera-direct input is `DL_IMAGE_CAP_RGB565_BIG_ENDIAN`, which would byte-swap and
scramble the colours, so the local `pedestrian_detect` component constructs its
`ImagePreprocessor` without that flag
([pedestrian_detect.cpp](components/pedestrian_detect/pedestrian_detect.cpp)).

### 4.3 The sampler

[yuv_sample.c](main/core/yuv_sample.c) visits every 8th column and every 4th row pair. At
each point it averages the 2x2 luma block, takes U from the even row and V from the odd
one, and converts with BT.601 limited-range coefficients, which is what the ISP emits.

It replaced the PPA, which did the same job with bilinear scaling. The reason is time:

| 1080p frame to a detector image | Idle system | Where it runs |
| --- | --- | --- |
| PPA, to 480x270 | 69 ms | blocked the encode loop |
| CPU sampler, to 480x270 | 31 ms | core 1 |
| **CPU sampler, to 240x270** | **18 ms** | core 1 |

The PPA has to read all 3 MB of the frame through the bus the encoder is competing for.
The sampler reads only the rows it needs.

Detection quality held up. Both paths were run on the board over the same twelve 1080p
frames: one street scene as it is, noisy, dark, mirrored, panned, and tiled four times at
half size.

| | PPA to 480x270 | CPU sampler to 240x270 |
| --- | --- | --- |
| people found | 43 | 43, the same ones |
| mean confidence | 0.824 | 0.812 |
| mean overlap of the boxes (IoU) | | 0.93 |

The cost shows at the edge of what the model can do: the two least certain of the half-size
people went from 0.63 to 0.55-0.56, closer to the 0.5 threshold.

---

## 5. Audio path

The codec records and plays on one clock, so one task does both: for each 10 ms block that
comes in, one goes out. That keeps playback a fixed 20 ms ahead of the loudspeaker without
anything having to measure it. If the task is ever held up for longer than that, it empties
both I2S rings and starts over, rather than staying behind.

### 5.1 Uplink (device -> browser or server)

```mermaid
sequenceDiagram
    autonumber
    participant ES as ES8311 + I2S0
    participant AU as audio task, core 1
    participant VO as voice task, core 0
    participant PT as peer task
    participant BR as far end

    loop every 10 ms (paced by the blocking read)
        ES-->>AU: 80 stereo frames: microphone, loudspeaker
    end
    AU->>VO: s_recordings - every second time, 160 samples of each
    VO->>VO: voice_clean(): echo canceller, noise suppressor, automatic level
    VO->>VO: G.711-A encode -> 160 B
    VO->>PT: webrtc_send_audio() - audio ring, drained before video on every pass
    PT->>BR: RTP PCMA (PT 8), 160 B payload
```

- 160 samples are exactly one `CONFIG_AUDIO_DURATION` (20 ms) RTP packet. Both sides derive
  from that one macro, so the payload can never disagree with the timestamp step libpeer
  applies.
- `cfg.audio_codec = CODEC_PCMA` in [task_webrtc.cpp](main/task/task_webrtc.cpp) is what
  makes the SDP advertise A-law; changing the encoder means changing that too.
- **The echo reference is exact.** The ES8311 sends back what its DAC is fed on the right
  channel, bit for bit and in step with the microphone, so no delay has to be found or kept.
- **The gain is applied last.** The codec amplifies by only 18 dB (`APP_AUDIO_MIC_GAIN`), so
  that the loudspeaker cannot overdrive the microphone: an echo that clips is beyond
  cancelling. The automatic level makes up for it, by up to 30 dB, once the echo is gone.
- The canceller only runs while something is being played, and for 160 ms after. A stream to a
  WHIP server never needs it.
- In the first two seconds of the far end's voice after a start the canceller is still
  learning, and lets nothing of the near end through meanwhile.
- The peer task drains audio before video. A 1080p IDR is dozens of packets, and draining
  video first put a whole burst between two audio drains until the audio ring overflowed.

### 5.2 Downlink (browser -> device)

```mermaid
sequenceDiagram
    autonumber
    participant BR as browser
    participant PT as peer task
    participant PO as playout ring
    participant AU as audio task
    participant ES as ES8311 DAC

    BR->>PT: RTP PCMA
    PT->>PT: SRTP decrypt, read the RTP header
    PT->>PO: playout_put(payload, timestamp) - decoded into the place the timestamp names
    loop every 10 ms
        AU->>PO: playout_get() - the next 80 samples, whatever the network did
        AU->>ES: esp_codec_dev_write()
    end
```

How far behind the network to play is decided by the packets themselves
([playout.c](main/core/playout.c)):

| What happens | What is done |
| --- | --- |
| nothing left to play | wait, and play what comes late instead of dropping it: the delay grows by just that much |
| for 2 s even the latest packet was more than 20 ms early | drop the surplus, a cycle of the voice at a time |
| a packet is lost | repeat the voice's last cycle, fading out over 60 ms |
| packets out of order, or twice | nothing: each sample has its place |
| nothing for 1 s | stop, and begin anew with the next packet |

### 5.3 What it does for a call

Measured on 2026-12-26 on the board, over Ethernet, from a peer behind a TURN server. The
round trip is that of the voice itself: from the peer through the network, the playout ring
and the codec, and all the way back. "Before" is the version with a 160 ms FIFO in place of the
playout ring. The bad network adds up to 30 ms of jitter, loses 3 % of the packets, doubles 2 %
and stops once for 300 ms:

| | Before | Now |
| --- | --- | --- |
| round trip, good network | 103-110 ms | 92-95 ms |
| round trip, bad network | 126 ms, rising to 170-230 | 95-130 ms, and back there 6 s after the stop |
| voice damaged, bad network | 20 % | 5 %, of which the lost packets are 3 |
| echo, against the voice at the microphone | 22 dB louder | gone: digital silence |

The echo in that last row was made in software, from what the codec really played and with a
room's reflections, because the board had no loudspeaker. The voice next to the microphone
arrived at -21 dBFS and a clarity of 0.89 (STOI) while both sides talked.

While the far end talks the clean-up costs the rest a little: the encoder 0.7 ms per frame,
which is one frame a second, and the detector 23 ms of the 55 it has to spare per frame. With
nobody talking back the stream holds its 25 fps.

---

## 6. Cache coherency

PSRAM buffers are shared between the CPU and DMA masters (ISP, H.264), so a handoff the
CPU took part in needs an `esp_cache_msync()` in the right direction:

| Owner | Buffer | Direction | Why |
| --- | --- | --- | --- |
| CSI driver, in its interrupt | whole capture buffer | `M2C`, before and after the DMA | so the detector's CPU reads see fresh pixels |
| [hal_video_capture.c](main/hal/hal_video_capture.c) | rows the OSD dirtied | `C2M \| UNALIGNED` | the CPU just drew on them; the encoder reads them next |
| esp_h264 driver | whole input frame, every encode | `C2M` | the driver does it for every caller, needed or not |

`hal_vcap_publish_rows()` is the reason `core/osd.c` reports row bands instead of doing
the flush itself: the OSD knows which pixels it wrote, the capture HAL knows the buffer
geometry, and neither needs the other's knowledge.

**Whole-frame syncs are cheap on this chip.** Syncing a clean 3.1 MB range takes 11 µs,
and 0.54 ms if the CPU has just written all of it, because the hardware only has to visit
the 256 KB the cache can hold. Earlier versions of this document blamed a full-frame
flush for the PPA's cost; measured on its own, the flush is not where the time goes.

---

## 7. Rates and timing budget

Except where it says otherwise, no radio was running for these numbers.

### Over Ethernet

What a viewer of the WHIP server received on 2026-12-26, for a minute, from the default
build: Raspberry Pi Camera V2, detector on, streaming over the cable with Wi-Fi on standby.

| | |
| --- | --- |
| frame rate at the viewer | 24.8 fps |
| video packets lost | 0 of 11,969 |
| audio | 49.8 packets a second of 50 |
| encode, per frame | 39.8 ms, 41.3 in the worst second |
| inference | 101-115 ms |
| least DMA-capable RAM free | 27.4 KB |

### With the real camera

Measured on the board on 2026-12-25 with a Raspberry Pi Camera V2 and the detector running.
The viewer is emulated: libpeer's own ring, packetiser and SRTP, then a UDP `sendto()` that
loops back inside lwIP.

| | Nobody watching | 2 Mbps to the viewer |
| --- | --- | --- |
| frame rate | 24.9 fps | 24.9 fps |
| encode loop per frame | 38.7 ms | 39.5 ms |
| detector runs | 5 a second | 5 a second |
| inference | 96 ms | 105 ms |
| least DMA-capable RAM ever free | 32.0 KB | 23.7 KB |

The run with a viewer lasted five and a half minutes: 9814 frames from the camera, 30 a
second, of which 8154 were encoded and 19 dropped because the encoder was still busy. No
second fell below 24 fps and nothing failed to encrypt.

PSRAM keeps up with the camera under that load. The CSI bridge holds 1024 words of finished
picture and holds up the ISP from 960. It never had more than 532, and the DMA fetches 512 at
a time.

### Over real Wi-Fi

Tried on 2026-12-25 with the ESP32-C6 freshly flashed (esp_hosted 2.12.6), detector on,
publishing to a WHIP server. The board keeps up, which it did not before the redesign:

| While streaming over Wi-Fi | 2026-08-22 | now (83 s in five runs) |
| --- | --- | --- |
| frame rate | 8-9 fps | 24.4-24.8 fps |
| encode, per frame | 90-120 ms | 39.6 ms, never above 42 |
| AES errors | not recorded | 0, at least 18.5 KB of DMA RAM free |

The radio link did not hold, camera or no camera, so there is no frame rate at a viewer to
report:

| Measured between the board and its router, camera off | |
| --- | --- |
| signal at the board | -37 to -42 dBm, channel 8 |
| router to board, 10 packets a second | none lost, at any time |
| board to router | fine for seconds, then silence for up to 30 s |
| board to PC, 1200-byte packets at 0.24 / 2.4 Mbps | 26-80 % / 87-100 % lost |
| the same with 802.11ax off | no better |
| transmit power 20 dBm, then 13 or less | silent 3 s of 36, then 32 s of 36 |

What it is not: the clock of the C6 (within 8 ppm of every router around), its temperature,
a duplicate address, stale RF calibration, the camera or the detector. What is left is
either end of the path from board to router. The room is crowded, 26 to 32 networks, and the
router sat on channel 8, overlapped from both sides by eight networks on 6 and eight on 11.
But at 5 dBm hardly any of the networks around answered the C6 any more, at distances where
a healthy transmitter has 40 dB to spare. That points at a weak transmitter on this board.

To tell the two apart: put the board next to the router, or next to a phone's hotspot. If the
stream is still poor there, it is the board.

### The encoder sets the frame rate, and PSRAM sets the encoder

This and the next section were measured on 2026-12-24, **with a synthetic camera**: 30 fps of
real 1080p content, with PSRAM written at the sensor's data rate, feeding the real encode, OSD,
detection and audio code.

| Camera writing | Detector running | H.264 hardware time per 1080p frame |
| --- | --- | --- |
| no | no | 32.7 ms |
| no | yes | 33.6 ms |
| yes | no | 37.2 ms |
| **yes** | **yes** | **39.2 ms** (25.5 fps at most) |

The encoder spends its time moving pixels, not computing, so every other user of PSRAM
slows it down. That is why `H264_TARGET_FPS` is 25 and not 30, and why going faster means
fewer pixels rather than more CPU.

### Per frame

With a 2 Mbps stream going to the emulated viewer and the detector running:

| Stage | Task | Time per frame |
| --- | --- | --- |
| H.264 hardware | | 39.7 ms |
| driver, rate control, cache syncs around it | `video_enc` | 0.4 ms |
| copy into the video ring | `video_enc` | 0.2 ms |
| **encode loop, total** | `video_enc` | **40.3 ms** -> 24-25 fps |
| draw boxes, publish the rows | `video_cap`, in parallel | 1.1 ms |
| packetise, encrypt, send | `peer` | 7.7 ms |

The encode task uses 2 % of core 0, and core 0 as a whole is more than half idle. There is
no CPU time left to save in this loop: what remains is the encoder itself.

The same camera and viewer on the firmware as it was before the redesign:

| | Before | Now |
| --- | --- | --- |
| frame rate, nobody watching | 11.8 fps | 24.7 fps |
| encode loop per frame, nobody watching | 65.9 ms | 39.8 ms |
| detector runs, nobody watching | 4.0 a second | 5.6 a second |
| frame rate, viewer attached | 4.6 fps | 24.0 fps |
| encode loop per frame, viewer attached | 237 ms | 40.3 ms |
| detector runs, viewer attached | 1.1 a second | 5.6 a second |
| least DMA-capable RAM ever free, viewer attached | 12 bytes | 20.8 KB |
| AES allocation failures in one 30 s run | 1655 | 0 |

With DMA RAM exhausted the old firmware failed to encrypt about nine packets in ten and
spent most of its time printing the errors, so its 4.6 fps says more about running out of
memory than about the pipeline. The rows without a viewer compare the two designs more
fairly: the old one was paced at 12 fps, and a 65.9 ms loop could not have passed 15.

The synthetic camera ran at 30.6 fps. A 30 fps sensor leaves five spare frames a second for
the detector, not 5.6.

### Other rates

| Stage | Rate |
| --- | --- |
| Sensor capture | 30 fps, paced to 25 |
| Detection | 5 a second, from paced-out frames |
| ESP-DL inference | 96-110 ms, plus 18 ms to sample the frame |
| Audio | 50 packets/s each way, 20 ms each, handled in blocks of 10 |
| `peer_connection_loop()` | every 1 ms while connecting, every 5 ms once connected |
| `peer_signaling_loop()` | every 10 ms |
| Stats log | 1 Hz |

libpeer clocks its ICE retransmissions by loop iterations, not by time, which is why the
peer loop must not be slowed down before the connection is up.

### RTP timestamps

Video packets are stamped from the clock: `patches/sepfy__libpeer.patch` sets the
timestamp once per frame from the current time. libpeer originally advanced it by a fixed
`90000 / fps` per frame, which declares a frame rate instead of measuring one. If only
60 % of the declared frames get through, that timeline runs at 0.6x real time, the
receiver's jitter buffer never drains, and it asks for keyframes without end. With clock
timestamps a shortfall is only a lower frame rate.

Audio still steps by `CONFIG_AUDIO_DURATION`, which is correct there: the codec's own
8 kHz clock paces it exactly.

The two count from unrelated origins. An RTCP sender report per track and second says which
moment a timestamp stands for, so that a receiver can line them up.

---

## 8. Backpressure and drop points

```mermaid
graph TD
    A["Sensor frame, 30 fps"] --> B{"on the 25 fps grid?"}
    B -- no --> S["pace_drop++<br/>spare frame"]
    B -- yes --> C{"cap_queue full?"}
    C -- yes --> D["cap_drop++<br/>spare frame"]
    C -- no --> E["draw boxes, H.264 encode"]
    S --> F{"detector waiting?"}
    D --> F
    F -- yes --> G["detector samples it"]
    F -- no --> H["back to the driver"]
    E --> I{"peer connected?"}
    I -- no --> J["discarded silently"]
    I -- yes --> K{"room in the video ring?"}
    K -- no --> L["send_fail++"]
    K -- yes --> M["send_ok++"]
```

| Drop point | Counter | Effect |
| --- | --- | --- |
| not on the pacing grid | `pace_drop` | expected: ~5.6/s at 25 fps |
| `cap_queue` full | `cap_drop` | the encoder is behind; a real loss of frame rate |
| peer not connected | *(none)* | encoded frame discarded before the ring |
| video ring full | `send_fail` | the network is not draining; the frame is lost |
| network queue full for 50 ms, or no network | `cannot send, dropping packets` in the log, once | packets are dropped until one gets through again |
| lost on the way | *(none)* | sent again when the receiver asks (NACK), if it is among the last 512 video packets |
| audio ring full | `no room to send` in the log, once | the microphone is dropped until there is |
| clean-up more than 80 ms behind | `clean-up too slow` in the log | 20 ms of the microphone are dropped |
| far end's packet lost or too late | `ms of the far end's voice lost` in the log | covered by repeating the voice, see [5.2](#52-downlink-browser---device) |

The 1 Hz stats line is the observability surface for all of this:

```
video: 1000ms: cap=25 pace_drop=6 cap_drop=0 enc=25 send_ok=25 send_fail=0 bitrate=1959kbps q_cap=1 dma_ram=23429/22016
video:   per frame: wait=0.8ms enc=40.1ms send=0.2ms busy=40.3ms (osd=1.1ms, in parallel)
```

How to read it:

- `busy` is the encode loop's time per frame. Above 40 ms it cannot hold 25 fps, and
  `cap_drop` starts climbing. `osd` is not in it: the capture task draws in parallel.
- `wait` is time blocked with nothing to encode. Large means the camera is the limit;
  near zero means the encoder is.
- `enc` is wall-clock. If it grows while a browser is attached, something is either taking
  PSRAM bandwidth or keeping core 0 from the encode task when the hardware finishes.
- `dma_ram` is free / largest block of the internal RAM that DMA can reach. SDIO, AES and
  SHA all need it, and fail quietly when it runs out.

---

## 9. Control plane

The only browser -> device control signal that reaches the media pipeline is the
keyframe request:

```mermaid
sequenceDiagram
    participant BR as browser
    participant LP as libpeer (peer task)
    participant CB as on_request_keyframe
    participant VE as video_enc
    participant HW as H.264 encoder

    BR->>LP: RTCP PLI / FIR
    LP->>CB: on_request_keyframe(user_data)
    CB->>CB: s_keyframe_requested = true (volatile bool)
    Note over VE: next loop iteration
    VE->>CB: webrtc_take_keyframe_request() - read-and-clear
    CB-->>VE: true
    VE->>HW: VIDIOC_S_EXT_CTRLS FORCE_KEY_FRAME = 1
    HW-->>VE: ESP_ERR_NOT_SUPPORTED - the driver has no such control
    Note over VE,HW: latched after the first attempt - the browser waits<br/>for the periodic IDR instead, every H264_I_PERIOD frames
```

**The PLI path does not actually reach the encoder.** esp_video's H.264 device
implements only four ext-controls (I_PERIOD, BITRATE, MIN_QP, MAX_QP) and rejects
`FORCE_KEY_FRAME`; it also reads `gop` only when it builds the encoder at STREAMON, so
the period cannot be shortened at runtime either. `hal_h264_force_idr()` therefore tries
once, logs the limitation, and latches off — a browser sends a PLI burst, and three
driver error lines per PLI would bury the rest of the log.

Recovery is left to the periodic IDR, which is why `H264_I_PERIOD` is pinned to
`H264_TARGET_FPS`: one IDR per second of wall clock, so a joining browser syncs in about
a second.

`webrtc_take_keyframe_request()` is a non-atomic read-then-clear on a `volatile bool`, so
a request arriving between the read and the clear is lost — immaterial, since the browser
retries and the periodic IDR is what serves it anyway.

The data channel (`DATA_CHANNEL_BINARY`) is negotiated and its open/close/message
callbacks are registered, but `on_dc_message()` only logs at `ESP_LOGD` level — no
commands are parsed and nothing is ever sent back over it. Its outgoing ring is sized
accordingly (`CONFIG_DATA_BUFFER_SIZE`, 1 KB).

---

## 10. Data-flow notes

1. **Two resizes per detection.** The sampler reduces 1920x1080 to 240x270, then esp-dl's
   `ImagePreprocessor` resizes that to the model's 224x224 in software.

2. **Bits per frame fell when the frame rate rose.** `H264_BITRATE` is still 2 Mbps, so at
   25 fps each frame gets half the bits it did at 12. If fast motion looks soft and the
   link has room, raise the bitrate before touching anything else.

3. **Stats counters are non-atomic across tasks.** `video_cap` and `video_enc` increment
   them, and `camera` reads and zeroes all of them without synchronisation. Fine for
   diagnostics; the numbers can be off by one.
