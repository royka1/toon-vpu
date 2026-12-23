# Installing on a Toon

This walks through dropping the prebuilt artifacts in `prebuilt/` onto a
rooted Toon and getting the doorbell display running. **Read the kernel
version section first — using the wrong module will crash the kernel.**

---

## ⚠️ Kernel version: this MUST match exactly

The prebuilt module in `prebuilt/mxc_vpu.ko` is compiled against, and only
ABI-compatible with, the Toon kernel:

```
Linux 2.6.36-R10-h28 #1 PREEMPT  armv5tejl
gcc 4.5.3 (CodeSourcery cross)
CONFIG_ARM_UNWIND=y     # critical — see below
```

### Why this matters

The Linux 2.6 module loader reads metadata at offsets inside `struct module`
when you `insmod` a `.ko`. The layout of that struct is determined by the
kernel's `.config`, not just its version string. On i.MX27 / ARM, the key
config is **`CONFIG_ARM_UNWIND`**:

| `CONFIG_ARM_UNWIND` | `sizeof(struct module)` | `.gnu.linkonce.this_module` |
|---------------------|-------------------------|------------------------------|
| `=n` (off)          | 0x124                   | 0x124                        |
| `=y` (on)           | 0x148                   | 0x148                        |

The Toon's 2.6.36-R10-h28 kernel has `CONFIG_ARM_UNWIND=y` → expects
**0x148**. A module built with `CONFIG_ARM_UNWIND` off ends up 36 bytes
too small, and on `insmod` the kernel writes module bookkeeping past the
end of the struct → silent corruption, `lsmod` Oops, garbage ioctl output.
This burned a lot of hours before being diagnosed (see `HANDOVER.md`).

### Verify before installing

**On the Toon — confirm the kernel:**

```sh
uname -srvm
# expected: Linux 2.6.36-R10-h28 #1 PREEMPT ... armv5tejl
```

If `uname -r` says anything other than `2.6.36-R10-h28`, **do not use the
prebuilt `.ko`**. Rebuild from `kernel/` against your exact kernel tree
(see [`README.md`](README.md#kernel-module)).

**On your build host — confirm the ABI marker in the .ko:**

```sh
arm-linux-gnueabi-objdump -h prebuilt/mxc_vpu.ko | grep this_module
#  14 .gnu.linkonce.this_module 00000148  ...     ← must be 00000148
```

If it says `00000124`, the toolchain didn't see `CONFIG_ARM_UNWIND=y`.
Regenerate the kernel's autoconf headers (`make ARCH=arm
CROSS_COMPILE=… silentoldconfig`) and rebuild the module.

### Verify the artifacts you're about to install

```sh
cd prebuilt && sha256sum -c SHA256SUMS
```

Expected:

```
f30d3a2069b59670c08f64e68363f36c1f32a1a222de3d7e018d6c036acad858  ./firmware/vpu_fw_imx27_TO1.bin
48861403fb5246e1f5dc48d01ea601a2e06b7857b10fcb8612ff9b470470786b  ./firmware/vpu_fw_imx27_TO2-2.2.2.bin
facb122c6e8b672ba603d948ef695bb49b0d0163acd68dd1c0d38c194353b4ea  ./firmware/vpu_fw_imx27_TO2.bin
98099e3587d6560a381915be23e3bc494271cd7a8e8b17a2308f09fd8e3f569c  ./libvpu.a
18033e8d9d581d09c99bdc8525746c8e1104c8238ea6f2c8eaa6742120d9fa54  ./mxc_vpu.ko
ca4f5998cf99300c13c8c156e0ab665f02191142a276b7d41897674e68657656  ./vpu_stream
```

---

## Install

All steps assume you can `ssh root@<toon>` and that the Toon is rooted.
`<toon>` is whatever address resolves for you (`toon`, an IP, ...).

### 1. VPU firmware (bundled in `prebuilt/firmware/`)

The VPU needs a Freescale firmware blob at `/lib/firmware/vpu/`. Both
silicon revisions are bundled here:

```
prebuilt/firmware/vpu_fw_imx27_TO1.bin     (65552 bytes — TO1 silicon)
prebuilt/firmware/vpu_fw_imx27_TO2.bin     (65552 bytes — TO2 silicon; the Toon)
```

> **Updating from v1.4 or older?** This is firmware **2.2.5**; before it was
> 2.2.2. Install the new `vpu_stream` (step 2) at the same time, as an older
> player freezes on 2.2.5. The other way around is fine: the new player also
> runs on 2.2.2. To check, look for `VPU firmware 2.2.5` in the player's log.
> The old one is kept as `prebuilt/firmware/vpu_fw_imx27_TO2-2.2.2.bin`.

See [`prebuilt/firmware/README.md`](prebuilt/firmware/README.md) for the
provenance and license (Freescale `firmware-imx` EULA — redistributable
for use on i.MX hardware).

> **A stock Toon has neither this directory nor the firmware** — Quby
> stripped the entire VPU stack (driver, firmware, headers) out of their
> BSP, so a factory device has no `/lib/firmware/vpu/` and no
> `mxc_vpu.ko`. You're putting both there now.

Copy the firmware onto the Toon:

```sh
ssh root@<toon> 'mkdir -p /lib/firmware/vpu'
scp prebuilt/firmware/vpu_fw_imx27_TO{1,2}.bin root@<toon>:/lib/firmware/vpu/
ssh root@<toon> 'ls -la /lib/firmware/vpu/'
# expect both .bin files, 65552 bytes each
```

### 2. Copy the prebuilt files onto the Toon

There is no existing `mxc_vpu.ko` on a stock Toon — Quby's BSP omits the
whole `drivers/mxc/vpu/` tree, so the kernel directory below probably
doesn't even exist yet:

```sh
# kernel module (mkdir -p because the target dir doesn't exist on stock)
ssh root@<toon> 'mkdir -p /lib/modules/2.6.36-R10-h28/kernel/drivers/mxc/vpu/'
scp prebuilt/mxc_vpu.ko \
    root@<toon>:/lib/modules/2.6.36-R10-h28/kernel/drivers/mxc/vpu/mxc_vpu.ko

# userspace
ssh root@<toon> 'mkdir -p /root/vpu'
scp prebuilt/vpu_stream root@<toon>:/root/vpu/

# helper scripts
scp scripts/toon-doorbell.sh root@<toon>:/root/vpu/doorbell.sh

ssh root@<toon> 'chmod +x /root/vpu/vpu_stream /root/vpu/doorbell.sh'
```

### 3. Load the module

The Toon's installer typically autoloads modules under `/lib/modules/$(uname -r)/`
once `depmod` knows about them:

```sh
ssh root@<toon> '
    /sbin/depmod -a
    # if it is not already loaded:
    grep -q mxc_vpu /proc/modules || /sbin/insmod \
        /lib/modules/2.6.36-R10-h28/kernel/drivers/mxc/vpu/mxc_vpu.ko \
        vpu_div=1 hclk_max=1 iram_size=0xb000
    dmesg | tail -15
'
```

> ⚠️ **Always pass `vpu_div=1`.** The Toon bootloader leaves the VPU *core*
> clock divider (PCDR0[15:10]) at ÷60, i.e. the Codadx6 runs at **10.3 MHz**
> instead of its rated ~133 MHz, and decode is 4–5× slower than it should be
> (D1 tops out around 11 fps instead of 35+). `vpu_div=1` sets the core clock
> to 124 MHz. `hclk_max=1` additionally raises the VPU's AHB bus clock
> 103→155 MHz.

In `dmesg` you should see lines like:

```
VPU registered as char major <NNN>
mxc_vpu: eMMA PrP ready
mxc_vpu: DMA pool reserved 12 MB
```

### 4. Create the device node (no udev on the Toon)

`toon-doorbell.sh` does this automatically, but to verify by hand:

```sh
ssh root@<toon> '
    major=$(awk "/mxc_vpu/{print \$1}" /proc/devices)
    echo "major=$major"
    [ -e /dev/mxc_vpu ] || mknod /dev/mxc_vpu c $major 0
    ls -l /dev/mxc_vpu
'
```

### 5. Run the doorbell pipeline

On the Toon:

```sh
ssh root@<toon> '/root/vpu/doorbell.sh'
```

You should see `Toon ready. Waiting for stream on tcp/5000...` and the
process stays foregrounded (it loops on `accept()` so it survives sender
reconnects).

On the sender (Orange Pi 5 or any Linux host with `ffmpeg`):

```sh
export RTSP_URL='rtsp://USER:PASS@CAMERA_IP:554/Streaming/Channels/101'
export TOON_HOST='<toon-ip>'
./scripts/orangepi-doorbell.sh
```

Within a few seconds the camera feed should appear on the Toon display.

---

## Reverting

The stock Toon doesn't have any VPU bits to revert to — just unload the
module, drop the device node, and remove the files you copied:

```sh
ssh root@<toon> '
    /sbin/rmmod mxc_vpu 2>/dev/null
    rm -f /dev/mxc_vpu
    rm -rf /lib/modules/2.6.36-R10-h28/kernel/drivers/mxc/vpu/
    rm -rf /lib/firmware/vpu/
    rm -rf /root/vpu/
    /sbin/depmod -a
'
```

---

## Troubleshooting

| Symptom | Likely cause |
|---------|-------------|
| `insmod: cannot insert ... -1 Invalid module format` | Wrong kernel version OR `.ko` was built with `CONFIG_ARM_UNWIND=n`. Re-check both. |
| `lsmod` Oops, garbage ioctl outputs | Same as above — `struct module` ABI mismatch. The 0x148 vs 0x124 check catches this. |
| `vpu_Init` fails with "firmware open failed" | Firmware blob missing at `/lib/firmware/vpu/vpu_fw_imx27_TO2.bin`. |
| `vpu_stream` aborts after a few minutes | You're using a stale `mxc_vpu.ko` from before the futex / share-mem fix. Reinstall from `prebuilt/`. |
| H.264 or MPEG-4 freezes after a few pictures | `vpu_stream` from v1.4 or older with firmware 2.2.5. Install the current `prebuilt/vpu_stream`. |
| Stream connects but the picture is wrong colors | Sender isn't doing `in_range=pc:out_range=tv` + `colormatrix=bt709:bt601` — use the scripts in `scripts/` as-is. |
| Picture is half-width and tinted weirdly after a reboot | `fb0` came back at 32bpp (the Toon's Qt-gui prefers it; vpu_stream's startup log will say `fb0: 800x480 32bpp …`). The current `prebuilt/vpu_stream` widens RGB565 → the panel's BGR666 layout in the blit and handles this. If you're seeing this, you're on an older binary — reinstall `prebuilt/vpu_stream`. |

---

For the full backstory on why each of these workarounds exists, see
[`HANDOVER.md`](HANDOVER.md).
