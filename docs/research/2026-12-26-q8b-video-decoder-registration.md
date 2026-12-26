# Can macOS use a video decoder of ours on the Q8B?

VideoToolbox accepts one, and Safari on the board asks it for VP9. No decoder has been written yet.

VideoToolbox has no public call for this, but it exports `VTRegisterVideoDecoder` and `VTRegisterVideoDecoderWithInfo`.
WebKit registers its own software VP9 decoder with the first (`WebKitVP9Decoder.cpp`, WebKit `956f84cfdc69`). Pectin
registers its HEVC decoder for the Pi 5 with the second, from the Metal plug-in (`media/hevc/src/provider.c`,
Pectin `8faf196`).

## Measured on a Mac

macOS 27.4 on Apple silicon, one process. A decoder that refuses every stream was registered as hardware with rating
1000; then a session was created and calls to that decoder were counted.

| Codec | Calls made | `VTIsHardwareDecodeSupported` | Our decoder asked |
|---|---|---|---|
| `zz01`, an invented code | `VTRegisterVideoDecoderWithInfo` | 0 before, 1 after | yes |
| `avc1`, `av01`, `vp08` | the same | 1 after | yes |
| `vp09` | the same | 0 | no |
| `vp09` | the same and `VTRegisterSupplementalVideoDecoderIfAvailable`, in either order | 1 | yes |

This Mac decodes H.264, VP9 and AV1 in hardware, so for those codecs only the last column says something about our decoder.

WebKit makes the supplemental call for VP9 in its GPU process (`GPUProcess::updateGPUProcessPreferences`). The board's
Metal plug-in loads in that process, so a decoder can be registered from there.

## Measured on the board

Q8B, macOS 27.2.1, the same program in a process of its own. Before any call every codec below reported 0.

| Codec | Calls made | `VTIsHardwareDecodeSupported` | Our decoder asked |
|---|---|---|---|
| `vp09` | `VTRegisterVideoDecoderWithInfo` only | 0 | no |
| `vp09` | supplemental call only | 0 | no |
| `vp09` | both, in either order | 1 | yes |
| `vp09` | supplemental call and `VTRegisterVideoDecoder` | 0 | yes |
| `av01`, `vp08` | `VTRegisterVideoDecoderWithInfo` only | 1 | yes |

The plain call does not claim hardware, so it suits a first proof in software.

## Safari on the board

A copy of the Metal plug-in with a small library registered a decoder that logs and refuses, for one start.

- Not claiming hardware: Safari's GPU process asked it for `vp09` and `avc1` on a local page, and for `vp09` on YouTube.
  After the refusal the local videos played with the next decoder. The YouTube video did not start (the known audio limit).
- Claiming hardware for VP9: asked as well, and the local videos still played. Safari kept reporting 4K60 VP9 as neither
  smooth nor power efficient, so it probably looked for hardware before the plug-in was loaded.
- Safari reports AV1 as unsupported.

## Open

- How can the plug-in be there before WebKit asks for VP9 hardware? WebKit keeps the answer.
- WebKit registers its software decoder only when it finds no VP9 hardware. If ours claims to be hardware and then fails,
  nothing may be left to play the video. It needs a switch, and must not claim hardware it does not have.
- The SC8280XP video block itself: firmware start under our EL2 stub, interface, memory. Not examined here.

Next: a small software decoder behind the registration, to check the picture.
