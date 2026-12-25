# Dragonfruit

Stock macOS 27.2.1, natively on a **Radxa Dragon Q8B** (Qualcomm SC8280XP, Adreno 690). No virtual machine, no Linux
underneath.

Dragonfruit is built on [Project Malum](https://github.com/Cam396/ProjectMalum) by cam396, which runs macOS on the
Raspberry Pi 5, and uses work from [Pectin](https://github.com/Cosmo/pectin). It adds the drivers, the boot path and a
Vulkan back end for Metal that the Q8B needs. The full history of both sides is kept here.

**This is an experiment.** Use a board and a drive with nothing on them you need. The changes to macOS's boot weaken its
security. There is no installer for the Q8B yet, and nothing here is a finished guide.

## What works on the board (25 December 2026)

One board has been tested.

| Part | State |
|---|---|
| Desktop | 3840x2160 over HDMI, drawn by the Adreno 690 through Metal |
| Metal | Plug-in with a Vulkan back end on Mesa's Turnip. Gaps are listed below |
| NVMe | System disk |
| Ethernet, Bluetooth | Work. The mouse can drop out when Wi-Fi and Bluetooth start together |
| HDMI sound | Through the audio DSP |
| AirPlay receiver | Sound, and video sent as a stream |
| Wi-Fi | Only with a helper program, not from the macOS menu |
| USB network to a Mac | USB 2 only |

## Known problems

- Videos in Safari can fail to start: macOS puts back a limit for real-time threads that our kext raises, and then
  audio with large buffers does not start.
- Some icons are missing in YouTube's player.
- AirPlay screen mirroring has no picture.
- Video is decoded by the processor. 4K at 60 frames a second drops frames.
- Sleep does not work, and shutting down has hung or restarted the board.
- Metal: multisampling, layered rendering and separate depth and stencil textures are not in this tree yet.
- Protected video is not supported, and there are no plans to work around copy protection.

## Where things are

| Path | What |
|---|---|
| `malum-kext/` | Kernel drivers. Files with `q8b` in the name are for this board |
| `malum-xlate/` | Kernel translation and boot images, with the Q8B's EFI loader in `q8b/` |
| `malum-vk/` | Vulkan back end for Metal, and the Turnip build |
| `malum-gl/` | OpenGL and Vulkan libraries for programs |
| `malum-metal/`, `malum-air2v3d/` | Metal plug-in and shader translation |
| `docs/research/` | Notes and measurements, with dates |

The names of folders and files stay as they are in Malum, so that changes can move between the two projects. The
Raspberry Pi 5 code is still here. For a Pi, use Project Malum itself.

## What you have to bring

No Apple software and no Qualcomm or Radxa firmware is in this repository. You need your own copies.

## License

[MIT](LICENSE), with the exceptions in [THIRD_PARTY_NOTICES.md](THIRD_PARTY_NOTICES.md) and `REUSE.toml`.

Not affiliated with Apple, Qualcomm, Radxa or Raspberry Pi.
