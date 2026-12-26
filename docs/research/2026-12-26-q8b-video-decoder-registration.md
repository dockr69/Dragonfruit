# Can macOS use a video decoder of ours on the Q8B?

VideoToolbox accepts one. Whether Safari then uses it for VP9 on the board is open; nothing here ran on the board.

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

## Open

- Does the supplemental call open `vp09` on the board, which has no Apple VP9 hardware?
- Is the plug-in loaded before WebKit asks for VP9 hardware? WebKit keeps the answer.
- WebKit registers its software decoder only when it finds no VP9 hardware. If ours claims to be hardware and then fails,
  nothing may be left to play the video. It needs a switch, and must not claim hardware it does not have.
- The SC8280XP video block itself: firmware start under our EL2 stub, interface, memory. Not examined here.

Next: the same measurement on the board, then a decoder in the plug-in that only logs and refuses, to see whether Safari asks it.
