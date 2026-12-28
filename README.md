<h1 align="center">Dragonfruit</h1>

<p align="center"><strong>macOS 27, running directly on a Radxa Dragon Q8B.</strong><br>
Qualcomm SC8280XP, Adreno 690, 4K over HDMI. No virtual machine, no Linux underneath.</p>

![The macOS desktop with Safari showing a test page: two icons and the words WebGL ok](docs/assets/q8b-desktop.png)

*The real screen of the board on 25 December 2026, made smaller. Safari draws a test page with the Adreno 690.*

Dragonfruit takes Apple's own build of macOS 27.2.1 (`26B131`), translates its kernel for the Q8B's processor and adds the
drivers Apple never made. It is a port of [Project Malum](https://github.com/Cam396/ProjectMalum), which does this on the
Raspberry Pi 5.

> [!WARNING]
> This is an experiment, tested on one board. Use a drive with nothing on it you need. Starting macOS this way weakens its
> security. There is no installer yet.

## The goal

A small computer next to the TV that is an **AirPlay receiver**, with sound over HDMI, using the receiver that is already
in macOS.

## What works

| | State | Notes |
|---|---|---|
| **Desktop** | Works | 3840x2160, drawn by the GPU. About 54 frames a second in our measurement |
| **Metal** | Partly | Through Vulkan, on Mesa's Turnip driver. [What is missing](#what-does-not-work-yet) |
| **Safari** | Partly | Pages, drawn by the GPU, and YouTube at 1080p60. WebGL 1 and 2, with antialiasing |
| **AirPlay** | Partly | Sound, and videos sent to the board. Mirroring has no picture |
| **HDMI sound** | Works | Through the audio DSP |
| **NVMe** | Works | As the system disk |
| **Ethernet** | Works | `malum-kext/tools/malum-share.cpp` can bridge the LAN ports to the USB-C network port: a Mac on the cable got its address from the router (one trial of 60 seconds). `malum-kext/tools/dragonlink/` is a menu bar item with a root service that shows the ports and switches the bridge and the board's own Wi-Fi; `install.sh` there installs it |
| **Bluetooth** | Partly | Keyboard and mouse. The mouse can drop out when Wi-Fi starts at the same time |
| **Wi-Fi** | Partly | macOS finds and joins WPA2 networks (`malum_q8b_wifi=2`), and WPA3 ones with `malum_wifi_wpa3=1`. With `malum_q8b_wifi_ht=4` TCP ran at about 245 Mbit/s from the board and 280 to it (802.11ax, 40 MHz), but [not with every firmware](malum-kext/README.md); 802.11be runs on one link (`malum_q8b_wifi_ht=5`) and 6 GHz with 160 MHz (`malum_q8b_wifi_6g=1`), both so far without being faster: the receive ring is too small |
| **USB network to a Mac** | Partly | USB 3 at 6.4 Gbit/s to the Mac and 6.1 Gbit/s from it (`malum_usb3=2 malum_usb_queue=8`); in some starts only USB 2 at 0.3 |
| **OpenGL 4.6, Vulkan 1.3** | Partly | On the GPU, for programs started with our libraries |

## What does not work yet

- **WebGL right after login:** a page opened before the Metal plug-in is in place gets no WebGL until its browser restarts.
- **Video is decoded by the processor.** 4K at 60 frames a second drops frames.
- **AirPlay mirroring** shows no picture, because macOS asks for Apple's video decoder.
- **Sleep** does not work. Shutting down has hung or restarted the board.
- **In Metal:** resolving multisampled depth; rendering into layers, or with depth and stencil in separate textures,
  together with four samples per pixel; reading the colour target while rendering into layers; 16-bit depth beside a
  separate stencil texture.
- **Protected video.** We do not work around copy protection.

## How it works

- **Boot.** A UEFI loader places the translated kernel and a small EL2 stub. macOS itself runs in EL1.
- **Drivers.** One kernel extension brings storage, network, USB, display, sound, temperature and GPU.
- **Graphics.** A Metal plug-in translates Apple's shader format and hands it to [Mesa's](https://www.mesa3d.org) Turnip, a
  Vulkan driver, which talks to our kernel driver.

| Folder | What is in it |
|---|---|
| [`malum-kext`](malum-kext) | Kernel drivers. Files with `q8b` in the name are for this board |
| [`malum-xlate`](malum-xlate) | Kernel translation, boot images, and the Q8B's loader in `q8b/` |
| [`malum-vk`](malum-vk) | Metal on Vulkan, and the Turnip build |
| [`malum-gl`](malum-gl) | OpenGL and Vulkan for programs |
| [`malum-metal`](malum-metal), [`malum-air2v3d`](malum-air2v3d) | Metal plug-in and shader translation |
| [`docs/research`](docs/research) | Notes and measurements, with dates |

Folders keep their names from Malum, so changes can move between the projects.

## Build it

You need an Apple silicon Mac, your own copy of the macOS 27.2.1 IPSW, a heatsink with a fan and a 3.3 V USB serial adapter.
**No software from Apple and no firmware from Qualcomm or Radxa is in this repository.**

Start with [the Q8B part of `malum-xlate`](malum-xlate/README.md#radxa-dragon-q8b-sc8280xp-experimental): it builds the image,
runs it in QEMU and describes the first steps on the board. The [design](docs/superpowers/specs/2026-12-16-radxa-dragon-q8b-port-design.md)
and the [hardware inventory](docs/research/2026-12-19-q8b-hardware-inventory.md) explain the rest. Some of these notes are
older than the table above.

**Have a Raspberry Pi 5?** Use [Project Malum](https://github.com/Cam396/ProjectMalum) itself.

## Credits

Dragonfruit stands on [Project Malum](https://github.com/Cam396/ProjectMalum) by cam396 and its contributors, on
[Pectin](https://github.com/Cosmo/pectin), on Mesa's Turnip and on code from UniXNU. Linux and Radxa's board support showed
how the hardware is driven.

[MIT license](LICENSE), with the exceptions in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) and `REUSE.toml`.
Not affiliated with Apple, Qualcomm, Radxa or Raspberry Pi.
