# supercamera — Linux V4L2 driver for "Geek szitman supercamera" USB endoscopes

An out-of-tree kernel module that makes the cheap USB endoscopes sold as
*"Geek szitman supercamera"* (usually paired with the Android/iOS apps *Usee Plus*,
*USeePlus*, *ViewPlus*, …) show up as a regular webcam on Linux:

```
$ ffplay -f v4l2 -input_format mjpeg -video_size 640x480 /dev/video2
```

These cameras are **not UVC**. They expose two vendor-specific USB interfaces and
only work with the vendor's phone app, so `uvcvideo` ignores them (or logs
`No valid video chain found`). This driver speaks the vendor protocol in the
kernel and exposes a standard V4L2 capture node (`MJPEG`, 640×480), usable from
ffmpeg, VLC, OBS, Cheese, Firefox, `v4l2-ctl`, …

## Supported hardware

| USB ID      | Name                      | Status                                  |
|-------------|---------------------------|-----------------------------------------|
| `0329:2022` | Geek szitman supercamera  | **Tested** (firmware 1.00, kernel 6.12) |
| `2ce3:3828` | Geek szitman supercamera  | Same protocol per other projects; **untested** with this driver |

Check yours with `lsusb`. If you have another device speaking the same
protocol, please open an issue with your `lsusb -v` output.

## Features and limitations

- V4L2 capture node, `V4L2_PIX_FMT_MJPEG`, 640×480, `mmap` / `read` / `dmabuf`.
- Camera button reported as an input event (`KEY_CAMERA`) — implemented, **not tested**.
- **Resolution is fixed at 640×480** and the frame rate is about 12 fps. This is
  the hardware, not the driver: the vendor app sees the same thing, and the
  resolution-switch command found in the app is ignored by the firmware
  (see the notes in the projects credited below). The advertised higher
  resolutions on product pages are not real.
- Camera switching (long button press on dual-camera models) is done by the
  firmware; the driver just delivers whatever frames arrive.
- No controls (brightness, LEDs, …): none are known for this device.

## Requirements

- Linux kernel headers for your running kernel, `gcc`, `make`.
- Kernel with `CONFIG_VIDEO_DEV`, `CONFIG_VIDEOBUF2_VMALLOC` (standard on
  distribution kernels). Developed and tested on Debian 13 (6.12).
- For DKMS install: `dkms`.

## Build and try it

```sh
make
sudo insmod ./supercamera.ko      # fails under Secure Boot unless signed, see below
```

Plug the camera in. The kernel log shows `supercamera registered as video2`
(the number varies); you can also run `v4l2-ctl --list-devices`.

`load.sh` is a convenience wrapper for development: it rebuilds, signs the
module with the DKMS MOK key (see Secure Boot) and (re)loads it.

```sh
sudo ./load.sh
```

## Install permanently with DKMS

```sh
sudo ./install-dkms.sh
```

This copies the sources to `/usr/src/supercamera-0.1`, builds and installs the
module with DKMS (rebuilt automatically for each new kernel), and loads it. The
module declares the camera's USB IDs, so it is loaded automatically when the
camera is plugged in. To also load it at boot:

```sh
echo supercamera | sudo tee /etc/modules-load.d/supercamera.conf
```

Your user must be in the `video` group to open `/dev/videoN`.

### Secure Boot

With Secure Boot enabled the kernel refuses unsigned modules
(`insmod: ERROR: could not insert module: Key was rejected by service`).
DKMS signs modules with the machine key in `/var/lib/dkms/mok.key` /
`mok.pub`; if that key is enrolled (`mokutil --list-enrolled | grep DKMS`) the
DKMS install just works. Otherwise enroll one first
(`sudo mokutil --import /var/lib/dkms/mok.pub`, then reboot and confirm in the
MOK manager), or disable Secure Boot.

## How it works

Protocol ("com.useeplus.protocol"), as reverse-engineered by
[hbens](https://github.com/hbens/geek-szitman-supercamera) and confirmed on the
wire by [Tibiaworx](https://github.com/Tibiaworx/usee-plus-camera):

- Interface 0: bulk `EP2 OUT` takes a magic init command.
- Interface 1, alternate setting 1: bulk `EP1 OUT` (commands) and `EP1 IN` (video).
- Start: select alt 1 on interface 1, write `FF 55 FF 55 EE 10` to `EP2 OUT`,
  then `BB AA 05 00 00` to `EP1 OUT`. Video flows ~150 ms later.
- Each bulk transfer on `EP1 IN` is one packet:

  ```
  AA BB <cam id> <len:le16>                  5 bytes; len excludes this header
  <frame id> <cam num> <flags> <gsensor:le32>  7 bytes; flags bit1 = button
  <JPEG fragment>
  ```

  A change of frame id marks the end of the previous JPEG. (The magic is the
  little-endian `u16 0xBBAA`, so it appears on the wire as `AA BB`, while the
  start command is sent as `BB AA`.)

The driver binds to interface 0, claims interface 1, and on `STREAMON` starts
four bulk IN URBs. The completion handler reassembles fragments into
`videobuf2` buffers and only delivers frames that begin with a JPEG SOI marker.
It is a plain `usb_driver` + `video_device` + `vb2_queue` driver (about 650
lines), see [`supercamera.c`](supercamera.c).

## Troubleshooting

- **No `/dev/video*` for the camera:** check `lsusb` for `0329:2022` / `2ce3:3828`
  and `lsmod | grep supercamera`. Other video nodes belong to your other webcams.
- **Stream opens but no frames:** unplug and replug the camera, then retry.
  During development, killing a capture with `SIGKILL` once left the camera in
  a state where it stopped sending until it was replugged.
- **`Key was rejected by service`:** Secure Boot, see above.
- **Kernel log:** `dmesg` / `journalctl -k` (may need root or the `adm` group).

## Credits and license

The USB protocol knowledge comes from other people's reverse-engineering work:

- [hbens/geek-szitman-supercamera](https://github.com/hbens/geek-szitman-supercamera) (CC0) — the original proof of concept this driver follows.
- [Tibiaworx/usee-plus-camera](https://github.com/Tibiaworx/usee-plus-camera) — APK analysis and wire captures (frame counter, init sequence, frame rate, resolution switch).
- [Revise-Robotics/supercamera-endoscope](https://github.com/Revise-Robotics/supercamera-endoscope) and [rogerxaic/endoscope](https://github.com/rogerxaic/endoscope) — independent implementations confirming the 640×480 limit.

This driver is licensed under **GPL-2.0** (see [`LICENSE`](LICENSE)), as required
for Linux kernel modules. It is not affiliated with the camera vendors.
