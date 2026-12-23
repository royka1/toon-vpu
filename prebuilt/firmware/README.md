# VPU firmware blobs (Freescale / NXP)

The files in this directory are the i.MX27 Codadx6 VPU firmware images
required by the in-kernel driver:

| File | Version | Size | SHA256 | Used on |
|------|---------|------|--------|---------|
| `vpu_fw_imx27_TO1.bin` | not checked | 65 552 B | `f30d3a20…cad858` | i.MX27 TO1 silicon |
| `vpu_fw_imx27_TO2.bin` | **2.2.5** (since v1.5) | 65 552 B | `facb122c…3b4ea` | i.MX27 TO2 silicon (**the Toon**) |
| `vpu_fw_imx27_TO2-2.2.2.bin` | 2.2.2 (up to v1.4) | 65 552 B | `48861403…0786b` | the same, only to go back |

## Version 2.2.5

**It needs `vpu_stream` from v1.5 or later.** An older player stops after a few
pictures on it, because it doesn't release them in the way 2.2.5 wants. The new
player works with both versions, and logs which one runs: `VPU firmware 2.2.5`.

It is the version the mainline Linux `coda` driver lists for this chip. We hope it
prevents the rare case where every H.264 picture gets striped until a reboot, but
that isn't proven. Speed and picture are the same as with 2.2.2. See `HANDOFF.md`.

To go back to 2.2.2, keep the new `vpu_stream` and do this:

```sh
scp prebuilt/firmware/vpu_fw_imx27_TO2-2.2.2.bin root@<toon>:/lib/firmware/vpu/vpu_fw_imx27_TO2.bin
ssh root@<toon> 'killall vpu_stream'      # toonui starts it again
```

The file was made from `v4l-codadx6-imx27.bin`, which the mainline driver loads
(SHA256 `fca0b59f…4f31f`). It has the same code, with the 16-bit halves of each
32-bit word swapped and this library's header in front:

```python
d = open("v4l-codadx6-imx27.bin", "rb").read()
w = b"".join(d[i+2:i+4] + d[i:i+2] for i in range(0, len(d), 4))
open("vpu_fw_imx27_TO2.bin", "wb").write(
    b"MX27TO2\0" + bytes(4) + (len(d) // 2).to_bytes(4, "little") + w)
```

Each file starts with an 8-byte `MX27TOx\0` magic followed by the VPU's
internal ARM microcode (loaded by the kernel driver into the bitwork
buffer at VPU init time).

## Provenance

These blobs originate from the **Freescale / NXP `firmware-imx`** package
(the i.MX BSP firmware bundle). They have been redistributed essentially
unchanged for over a decade by:

- The official Yocto / OpenEmbedded `meta-freescale` layer
  (`recipes-bsp/firmware-imx/`).
- Various i.MX27 community projects and downstream distributions.

> **They are NOT shipped on a stock Toon.** Quby cut the entire VPU
> stack — driver, headers, firmware — out of their fork of the BSP, so a
> factory Toon has neither these blobs nor any way for the kernel to use
> them. They are reinstated here only because this project re-enables the
> hardware.

## License

The firmware is proprietary to Freescale / NXP and is distributed under
the **Freescale Semiconductor Software License Agreement** that ships
with `firmware-imx` (look for `EULA` / `EULA.txt` in any
`firmware-imx-*` tarball, e.g.
<https://www.nxp.com/lgfiles/NMG/MAD/YOCTO/firmware-imx-8.27.bin>).

In short, the EULA grants a royalty-free, non-exclusive license to use
and redistribute the firmware **solely in connection with NXP / Freescale
i.MX hardware**. Bundling it here for use on the i.MX27-based Toon falls
squarely inside that grant.

No source code is available — this is a binary microcode image, the same
way Linux's own `linux-firmware` tree ships hundreds of vendor blobs.

If you object to the inclusion of a proprietary binary in this repo,
delete this directory after cloning and pull the same files from any
i.MX27 BSP yourself; the SHA256s above let you verify you got the right
bytes.
