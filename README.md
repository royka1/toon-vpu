# toon-vpu

Hardware-accelerated video decode on a rooted **Toon thermostat** (Quby/Eneco) —
the i.MX27 Codadx6 VPU brought back to life on a kernel it was never meant to
run on, then wired up as a live front-door camera display.

The i.MX27 SoC inside the Toon has a perfectly capable Chips&Media Codadx6
VPU and a Freescale eMMA pre-processor, but **Quby stripped the entire VPU
stack — driver, headers, firmware — out of their fork of the BSP**, so a
factory Toon can't use either block. This repo puts the hardware back in
service: it backports the Freescale 2.6.35 BSP Codadx6 driver onto the
Toon's 2.6.36-R10-h28 kernel, adds the kernel-side workarounds the
platform needs (no udev, no userspace peripheral access, no `vpu_clk`
binding on this board, no contiguous DMA at runtime), bundles the
Freescale firmware blobs the driver loads at init, and ships the
userspace pieces to actually display a stream.

End-to-end pipeline:

```
   ┌─────────────┐  RTSP/H.264   ┌─────────────────┐  MPEG-4 / TCP   ┌──────────┐
   │ doorbell IP │ ────────────▶ │ PC/SBC          │ ──────────────▶│  Toon    │
   │ camera      │               │ (transcode +    │                 │ (decode  │
   └─────────────┘               │  scale to 640p) │                 │  + show) │
                                 └─────────────────┘                 └──────────┘
```

The Orange Pi handles the things the Toon can't (RTSP, H.264, scaling) and
hands the Toon a small MPEG-4 Simple-Profile stream the i.MX27 VPU can
decode in hardware (over TCP, or UDP/RTP). The Toon's eMMA **PP**
(Post-Processor) does the YUV→RGB + resize/colour-correct in hardware and
**DMAs the result straight into the framebuffer — no CPU pixel copy**. Output
goes either to the BG plane (`/dev/fb0`, with a UI cutout) or, under freetoon,
to the dedicated FG plane (`/dev/fb1`) that the LCDC composites over the UI in
hardware. See [Display / rendering paths](#display--rendering-paths).

## Layout

| Path | What it is |
|------|------------|
| `kernel/`     | The modified VPU driver and its ioctl header — drop into `drivers/mxc/vpu/` and `arch/arm/plat-mxc/include/mach/` of a 2.6.36 i.MX27 kernel. |
| `lib/`        | Freescale `imx-lib/vpu` patched to talk to this driver (kernel-side register ioctls, no MX27 detection assumption, etc.). Builds `libvpu.a`. |
| `apps/`       | Two userspace players linked against `libvpu.a`, and the H.264 Main → Baseline recoder (`h264_recode.c`, `h264_feed.c`). |
| `scripts/`    | Run-on-the-Toon + run-on-the-sender helpers. |
| `prebuilt/`   | **Ready-to-install binaries for the Toon's exact kernel** (`2.6.36-R10-h28`, ARM `armv5tejl`): `mxc_vpu.ko`, `libvpu.a`, `vpu_stream`, and the Freescale VPU firmware (version **2.2.5** for the Toon, in `firmware/`), with `SHA256SUMS`. |
| `reference/`  | Original Freescale 2.6.35 BSP eMMA PrP code we ported into the driver. |
| `INSTALL.md`  | **Step-by-step Toon install using `prebuilt/`** — start here if you don't want to compile anything. |
| `HANDOFF.md`  | **Current** detailed technical notes — the PP/PrP wiring, fb0/fb1 paths, every gotcha and dead end, register addresses. Read this before changing the driver. (`HANDOVER.md` is the earlier write-up.) |

> ⚠️ **The prebuilt module is kernel-version-specific.** It only loads on
> `2.6.36-R10-h28` with `CONFIG_ARM_UNWIND=y` (`struct module` size `0x148`).
> Any other Toon kernel needs a rebuild from `kernel/`. See
> [`INSTALL.md`](INSTALL.md#%EF%B8%8F-kernel-version-this-must-match-exactly).

## What's in `kernel/mxc_vpu.c` that isn't in the stock driver

- Platform-bus init bypassed; the driver directly `ioremap`s `MX27_VPU_BASE_ADDR`,
  registers a misc char device, and requests IRQ 53 itself. The Toon doesn't
  have a platform device for the VPU and synthesizing one crashed
  `platform_device_add` on this kernel.
- `clk_get("vpu_clk")` is optional — this board exposes the gate via CCM
  bits directly (PCCR1 bits 6+16), driven from `vpu_clk_force_on()`.
- 12 MB contiguous DMA pool reserved at module load (3 × MAX_ORDER pages,
  bitmap allocator). The runtime page allocator can't give MB-scale
  contiguous blocks once the system has been up for a while.
- Kernel-side **register-access ioctls** (`VPU_IOC_REG_READ`/`_WRITE`) —
  userspace peripheral-bus accesses external-abort on this SoC config, so
  the library proxies every VPU register read/write through the driver.
- Kernel-side **eMMA PP (Post-Processor) YUV→RGB + resize** ioctl
  (`VPU_IOC_PP_CONVERT`, PP block at `0x10026000`) — the primary converter:
  planar YUV420 → RGB565 **or** RGB888/32bpp, hardware resize (including
  upscale, e.g. 640×360→800×450), and it can **overlap VPU decode** (convert
  frame N while the VPU decodes N+1). Runtime-tunable hardware CSC via
  `VPU_IOC_PP_SET_CSC`/`_GET_CSC` (luma/saturation/RGB gains read from
  `toonui.cfg`, reloadable with `kill -HUP` — no UI restart).
- `VPU_IOC_PP_CONVERT_PART`: the same for a part of a picture, with its own
  chroma addresses; `vpu_stream --zoom` needs it.
- Kernel-side **eMMA PrP YUV→RGB565 + resize** ioctl (`VPU_IOC_PRP_CONVERT`),
  the original path, now **opt-in** via the `allow_prp=1` module param (off by
  default): PrP can't share the AHB bus with VPU decode, so it's kept only as
  an explicit fallback. CSC (BT.601 studio range, Q1.7 coefficients),
  bilinear/average scaler, IRQ-driven completion.
- Module params: `vpu_div=1` (**the big one** — programs the VPU *core* clock
  divider PCDR0[15:10]; the Toon bootloader leaves it at ÷60 so the Codadx6
  core idles at **10.3 MHz**, and `vpu_div=1` raises it to **124 MHz** =
  2×mpll_main2/(1+4), a 4–5× decode speedup that makes real D1@30fps decode
  possible; `vpu_div=0` would give 155 MHz, above the 133 MHz spec),
  `hclk_max=1` (VPU AHB bus clock 103→155 MHz), `allow_prp=1` (enable the PrP
  fallback), `iram_size=` (expose i.MX27 IRAM to libvpu).
- `vmalloc_user` + `remap_vmalloc_range` for the library's
  PROCESS-SHARED pthread mutex (avoids `VM_IO` so futex GUP works — without
  this the streamer aborts after ~minutes).

## Build

### Kernel module

```sh
# from the kernel tree root (after dropping kernel/* into the right places)
make ARCH=arm CROSS_COMPILE=arm-linux-gnueabi- M=drivers/mxc/vpu modules
```

Toolchain used here: GCC 4.5.3. Newer kernels and newer GCCs need the usual
host-compiler workarounds (e.g. a `compiler-gcc14.h -> compiler-gcc4.h`
symlink to satisfy `prepare`).

### Userspace library and apps

```sh
# library
cd lib && make PLATFORM=IMX27ADS CROSS_COMPILE=arm-linux-gnueabi-

# streamer (link against the static lib + the kernel header from kernel/)
cd ../apps
arm-linux-gnueabi-gcc -static --sysroot=/path/to/toon-sysroot \
    -I../lib -L../lib \
    -O2 -std=gnu99 -o vpu_stream vpu_stream.c h264_feed.c h264_recode.c \
    -lvpu -lpthread
```

The static link + Toon glibc 2.21 sysroot is needed because the Toon's
runtime is older than anything a modern distro will give you.

## Deploy

```sh
# kernel module
scp kernel/mxc_vpu.ko root@toon:/lib/modules/$(uname -r -on -toon)/kernel/drivers/mxc/vpu/
ssh root@toon "/sbin/depmod -a && /sbin/insmod /lib/modules/.../mxc_vpu.ko"

# streamer + script
scp apps/vpu_stream                 root@toon:/root/vpu/vpu_stream
scp scripts/toon-doorbell.sh        root@toon:/root/vpu/doorbell.sh
ssh root@toon "chmod +x /root/vpu/*"
```

Module is `[permanent]` (it takes a self-reference via `class_create(THIS_MODULE,...)`),
so every driver change needs a reboot.

## Streaming a camera to your Toon

You transcode the camera on a "sender" box (anything with ffmpeg) into a
**MPEG-4 Simple-Profile** stream and send it over **TCP** to the Toon. The
senders output **720×480**; the i.MX27 VPU decodes it and the eMMA PP
**upscales to 800×480 at ~30 fps** on the Toon itself — keeping the encode and
the network light.

### 1. Toon-side setup (one-time)

- **Firmware** — copy the Freescale VPU blobs into **`/lib/firmware/vpu/`**
  (`vpu_fw_imx27_TO1.bin` + `vpu_fw_imx27_TO2.bin`, in [`prebuilt/firmware/`](prebuilt/firmware)).
  The driver loads them at `vpu_Init`.
  Since v1.5 this is firmware **2.2.5** instead of 2.2.2, and it needs the
  `vpu_stream` from v1.5 or later: **update both together**, an older player
  freezes on it. `vpu_stream` logs the version it runs, `VPU firmware 2.2.5`.
  More, and how to go back: [firmware README](prebuilt/firmware/README.md).
- **Auto-load the driver EARLY at boot** — add to **`/etc/modules`**:
  ```
  mxc_vpu vpu_div=1 hclk_max=1 iram_size=0xb000 allow_prp=1
  ```
  It *must* load early: at `insmod` it reserves a 12 MB contiguous DMA pool that
  only exists in the first ~minute after boot (later the running UI fragments
  RAM and `IOSystemInit()` fails with "Get work buffer address failed"). Run
  **`depmod -a`** once after installing the `.ko` so the boot-time `modprobe
  mxc_vpu` resolves it. Confirm after a reboot: `dmesg | grep vpu` →
  `reserved 3 x 4 MB = 12 MB total`.
- **Device node** (no udev): `mknod /dev/mxc_vpu c <major> 0`. On freetoon this
  is already done in `ui_launcher.sh`.
- **Open the RTP port** `5000/tcp` in the Toon's firewall. On freetoon
  `ui_launcher.sh` already does this.

### 2. Start the receiver on the Toon

```sh
# Running freetoon (toonui) in 16bpp — use the FG overlay plane, which the LCDC
# composites over the UI in hardware (no UI repaint, cleanest):
vpu_stream --overlay 5000 --rect 0 0 800 480

# Otherwise (no UI / quick test):
vpu_stream 5000 --rect 0 15 800 450
#   ^ works under the stock 32bpp qt-gui too, but qt-gui will redraw over the video
```

Under freetoon you don't normally launch this by hand — the camera tile and the
doorbell `/show`–`/hide` endpoints warm-manage `vpu_stream` for you. The manual
command above is for a quick test or a qt-gui Toon.

### 3. Send a camera (on any Linux machine with ffmpeg)

All senders except the first transcode to MPEG-4 SP 512×288 and target `rtp://<toon-ip>:5588`.
Pick the one that matches your setup:

| Script | For |
|--------|-----|
| [`scripts/ring-to-toon.py`](scripts/ring-to-toon.py) | **Ring** doorbell/cameras, shown when somebody rings or moves, **without transcoding**. Asks its own questions, nothing to edit. See [Ring on the doorbell or motion](#ring-on-the-doorbell-or-motion). |
| [`scripts/doorbell_mpeg4_sw.sh`](scripts/doorbell_mpeg4_sw.sh) | A plain **RTSP** camera → Toon, **pure software** ffmpeg. Edit `URL` + `TOON` at the top, run it. Auto-reconnects. |
| [`scripts/ring-doorbell-orangepi.py`](scripts/ring-doorbell-orangepi.py) | **Ring** doorbell/cameras via [`ring-mqtt`](https://github.com/tsightler/ring-mqtt), auto-stream on motion/ding. **Orange Pi 5** (Rockchip MPP/RGA hardware decode+scale, low CPU). |
| [`scripts/ring-doorbell-software.py`](scripts/ring-doorbell-software.py) | Same Ring automation, **pure software** — runs on any Linux box (x86, Pi, NAS…). |
| [`scripts/doorbell_mpeg4_orangepi.sh`](scripts/doorbell_mpeg4_orangepi.sh) | A plain **RTSP** camera → Toon, on an Orange Pi 5. |

The Ring scripts also call the Toon's **`/show`** and **`/hide`** HTTP endpoints
(port 8765, served by freetoon's `doorbell_daemon`) so the video pops up automatically on an
event and hides again after a cooldown. Edit the config block at the top of each
script (`TOON_IP`, camera IDs, MQTT host).

**Ring prerequisites** — the Ring scripts don't talk to Ring directly; they rely on
[`ring-mqtt`](https://github.com/tsightler/ring-mqtt) (logged in to your Ring account)
running alongside them. It provides both halves the scripts consume:

- **MQTT events** — motion/ding state on `ring/+/camera/+/{motion,ding}/state`,
  published to an MQTT broker. So you also need a broker (e.g. **mosquitto**) at
  `MQTT_HOST:MQTT_PORT` (default `127.0.0.1:1883`).
- **RTSP streams** — ring-mqtt's built-in **go2rtc** serves each camera at
  `rtsp://<RING_MQTT_HOST>:<RING_MQTT_PORT>/<device_id>_live` (default port `8554`),
  which is the input the script transcodes.

Also: `pip install paho-mqtt`, and `ffmpeg` on PATH. The easiest setup is to run
ring-mqtt + mosquitto on the same box as the script (all on `127.0.0.1`). The
camera IDs in the config block are the ring-mqtt device IDs (the MAC-like strings
in the MQTT topics).

### 4. Or: straight from the camera, without a transcoder

```sh
vpu_stream --codec h264 --overlay --rect 0 0 800 480 --rtsp rtsp://user:pass@camera/stream
```

Under freetoon, set `video_mode=2`, `video_codec=1` and `video_rtsp=<URL>` in
`toonui.cfg`; it then starts `vpu_stream` like this by itself.

The VPU only decodes H.264 *Baseline* profile up to 720 pixels wide. For
anything else `vpu_stream` recodes the stream on the CPU first (`--recode
auto`, the default; `camera_h264_recode=0` in `toonui.cfg` or `--recode off`
turns it off). Streams the VPU can take are left alone.

- **Main profile up to 720 wide**: the CABAC entropy coding is replaced by
  CAVLC. This is lossless.
- **Main profile up to 1280×720**: each picture is also cut into three
  overlapping strips of 480×720, which the VPU decodes one after another and
  the PP scales into place. The output must be at least 640 pixels wide, or
  exactly 320.
- When the Toon can't keep up it skips to the newest I picture, so the delay
  stays below about one keyframe interval.

Measured on a Toon, 1280×720 Main profile at 15 fps, full screen:

| Source | Bitrate | Shown | CPU |
|--------|---------|-------|-----|
| Ring doorbell through ring-mqtt, at night | 0.67 Mbit/s | 14.5 fps | 58% |
| OpenIPC camera, at night | 1.09 Mbit/s | 13 fps | 80% |
| Test clip: still scene, one moving part | 0.86 Mbit/s | 15 fps | 45% |

With `--warm`, the test clip took 3% while hidden.

**Zoom.** `--zoom N[,X,Y]` shows a part of the picture, enlarged N times (1 to
4). X,Y is the centre of that part in percent of the picture, 50,50 by default.
For example, to fill the screen with a part a little right of the middle, without
most of the dark edges of a doorbell's fisheye lens:

```sh
vpu_stream --codec h264 --overlay --rect 0 0 800 480 --zoom 1.5,62,45 --rtsp rtsp://user:pass@camera/stream
```

Or set `camera_zoom=1.5,62,45` in `toonui.cfg`. `--zoom 1` only cuts off what
doesn't fit the shape of the screen, instead of stretching the picture. The size
and place can differ a little from what you ask, to what the PP can scale; the
log says which part is shown. With the Ring doorbell by day, the CPU load was
61–71% at zoom 1 to 3, still at about 15 fps. H.264 only, and not together with
`--rotate`.

Zoom needs the `mxc_vpu.ko` from v1.5 or later. With an older module
`vpu_stream` says so and shows the whole picture.

Set the camera to:

| Setting | Value |
|---------|-------|
| Profile | **Main** (for 1280×720), Main or Baseline (up to 720 wide) |
| Frame rate | 15 fps at most for 1280×720; **10 fps** if it skips pictures or the UI gets slow |
| Bitrate | 1 Mbit/s or less, better 700 kbit/s; the CPU load goes with the bitrate |
| Keyframe interval | 1–2 s |
| B frames | none (they are left out) |
| Reference frames | 1 |

If the camera has a substream of at most 720 pixels wide, use that: it is far
lighter. *Not* possible: High profile with its 8×8 transform, interlaced video,
Baseline at 1280×720, H.265. `vpu_stream` says so in its log.

**Ring doorbells.** Ring has no RTSP of its own, so this needs
[ring-mqtt](https://github.com/tsightler/ring-mqtt) on some always-on computer
in the same network. It only passes the video on, without transcoding:

```sh
vpu_stream --codec h264 --overlay --rect 0 0 800 480 --rtsp rtsp://<ring-mqtt host>:8554/<camera id>_live
```

Not every model works. The doorbell tested sends 1280×720 Main profile, which is
fine; another Ring camera sends 1920×1080 High profile, which isn't. To check
yours: `ffprobe -rtsp_transport tcp rtsp://<ring-mqtt host>:8554/<camera id>_live`.

#### Ring on the doorbell or motion

[`scripts/ring-to-toon.py`](scripts/ring-to-toon.py) shows a Ring camera on the
Toon when somebody presses the doorbell or moves, and hides it again. It passes
the video on without transcoding, so a Raspberry Pi or NAS is enough. You need
ring-mqtt with its MQTT broker, a Toon with freetoon and `vpu_stream` v1.6, and:

```sh
sudo apt install python3-paho-mqtt ffmpeg
python3 ring-to-toon.py setup      # asks a few questions and finds your cameras by name
python3 ring-to-toon.py test       # shows a camera on the Toon right now
python3 ring-to-toon.py            # waits for the doorbell or motion
python3 ring-to-toon.py service    # how to start it automatically
```

On the Toon, go to Settings > Smart Home & Integrations > VPU Video, and set
Enable on, Mode to TCP and Codec to H.264.

Your settings, with any passwords, are in `~/.config/ring-to-toon.ini` and not in
the script. `setup` also looks at the video of each camera:

- **The Toon can play it** (H.264 Main profile up to 1280×720): it is sent as it is.
- **The Toon can't play it** (1920×1080 or High profile, for example): the script
  offers to convert it on your computer.
- **Fisheye correction** straightens the bent picture of a doorbell. It is off
  unless you ask for it, because the video then has to be converted too. The
  values are for a Ring doorbell with a 1280×720 picture; for another model,
  change `fisheye_lens` and `fisheye_view` in the settings. To only lose the dark
  edges, without converting anything, use the zoom option above.

The live view uses the battery of a battery-powered camera.

**OpenIPC cameras** (Majestic). On the camera:

```sh
cli -s .video0.codec h264
cli -s .video0.profile main
cli -s .video0.size 1280x720
cli -s .video0.fps 10
cli -s .video0.bitrate 1024
cli -s .video0.gopSize 1
cli -s .isp.slowShutter disabled
```

Then reboot it; the address is `rtsp://user:pass@camera/stream=0`. Without the
last setting the camera exposes longer in the dark: the one tested dropped to
under 4 fps at night, with `fps` set to 15.

## Hardware notes

- SoC: NXP/Freescale i.MX27 (ARM926EJ-S, ARMv5).
- VPU: Chips&Media Codadx6, MPEG-4 Simple Profile + H.264 Baseline. H.264 is
  limited to 45×N macroblocks (720 wide) and 1620 per picture by the on-chip
  memory layout of the firmware, not by a check that could be patched out.
- Real-world max on this board: ~720×480 @ ~30 fps MPEG-4 Simple Profile over TCP.
- Display: 800×480, two LCDC planes — `fb0` = BG (the UI), `fb1` = FG. The PP
  DMAs converted pixels **straight into the chosen plane (zero-copy)**: 16bpp
  **and** 32bpp framebuffers are both written directly (32bpp emitted natively
  by PP; if a particular mode can't, a hardware PrP RGB565→32bpp second pass
  covers it, with a CPU widen only as a last resort).
- The FG plane (`fb1`) is composited over the UI **in hardware** by the LCDC —
  no fbdev cutout, no per-frame UI repaint — but the i.MX27 FG fetch unit is
  **16bpp-only**, so this overlay path is usable only when the UI runs 16bpp
  (freetoon), not under the stock 32bpp qt-gui.

## Display / rendering paths

`vpu_stream` can put the decoded video on either LCDC plane; freetoon selects
the mode from its video settings in `toonui.cfg`.

| Mode | Plane | Flag | bpp | UI cooperation | Notes |
|------|-------|------|-----|----------------|-------|
| **Cutout** (BG) | `fb0` | `--rect X Y W H` | 16 **or** 32 | UI skips the rect (`fbdev_set_cutout`) | works under any UI, incl. 32bpp qt-gui; PP writes the rect directly |
| **Overlay** (FG) | `fb1` | `--overlay` | 16 only | none — LCDC composites in HW | freetoon-only; colour-keyed full-screen window, no per-frame UI repaint |

Either way the PP (or the opt-in PrP fallback) DMAs straight into the plane, so
the steady-state CPU cost in the pixel path is ~0 (`blit 0ms` in the fps logs);
the ~30 fps ceiling at 720×480 is **VPU-decode-bound, not display-bound**.

## Status

| Piece | State |
|-------|-------|
| Driver loads, ioctls work | ✅ |
| Contiguous DMA pool | ✅ |
| VPU MPEG-4 decode | ✅ |
| eMMA **PP** YUV→RGB + resize, overlaps decode | ✅ (primary) |
| eMMA PrP YUV→RGB565 fallback | ✅ (opt-in, `allow_prp=1`) |
| Runtime hardware CSC tuning (`kill -HUP`) | ✅ |
| Zero-copy PP→framebuffer, **16bpp & 32bpp** | ✅ |
| **FG-plane (`fb1`) hardware overlay** (freetoon, 16bpp) | ✅ |
| Live RTSP/RTP doorbell pipeline | ✅ |
| Stream stability (no futex abort) | ✅ |
| Auto-reconnect on either end | ✅ |
| Toon UI not overdrawing the video | ✅ (FG overlay, or BG cutout) |
| Boot autostart | ✅ (`/etc/inittab` + `/etc/modules`; `mknod` in `ui_launcher.sh`) |

See [`HANDOFF.md`](HANDOFF.md) for the full story.

## License

MIT for the project glue (this repo's scripts, the README, the apps).
The kernel driver in `kernel/` and the library in `lib/` derive from the
Freescale i.MX BSP and are GPLv2 / LGPLv2.1 respectively (see the headers
on individual files).
