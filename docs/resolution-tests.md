# Choosing a screen sharing resolution

Start with the smallest preset that makes your text legible. Check the
**Next start** dimensions, especially on a scaled or ultrawide desktop.
Higher detail costs bandwidth and encoding work. The client sends full
H.264 keyframes. Encoded bytes exclude transport overhead and cannot
establish how the service samples frames or charges for them.

## Current presets (offline)

The table shows frames encoded from a 5297×1490 logical desktop. Each
multiplier applies to both axes before rounding and limits. Max reaches
the long-edge limit on this display.

| Preset | Requested scale | Encoded size | Fixed test frame (bytes) |
| --- | ---: | ---: | ---: |
| Low | 0.25× | 1324×372 | 5,479 |
| Medium | 0.375× | 1986×558 | 9,562 |
| High | 0.5× | 2648×746 | 14,414 |
| Extra high | 0.625× | 3310×932 | 20,494 |
| Max | 0.75× | 3840×1080 | 25,334 |

Run `bash testing/video-size.sh` with the native build dependencies and
ffprobe. The fixture renders the same four codes and checks encoded size
and H.264 level without sending anything to Skydive. Fonts and encoder
versions can affect byte counts.

| Logical display | Requested scale | Encoded size | Constraint |
| --- | ---: | ---: | --- |
| 1920×1080 | 0.25× | 1920×1080 | Small display stays native |
| 2560×1600 | 0.25× | 1280×800 | Long-edge minimum |
| 4000×1000 | 0.25× | 1440×360 | Short-edge minimum |
| 3840×2160 | 0.75× | 2716×1526 | Pixel budget |
| 4096×3072 | 0.75× | 2352×1762 | Pixel budget |
| 4000×4000 | 0.75× | 2036×2036 | Pixel budget |
| 2160×7680 | 0.75× | 1080×3840 | Long-edge maximum |

Several requested scales can yield the same frame. The tray lists each
distinct size once. The upper bounds are conservative client choices based
on the largest successful ultrawide test below. They do not guarantee that
other aspect ratios or H.264 levels will work with the service.

## Earlier live trials at fixed sizes

On Bazzite 45 with KDE Plasma Wayland at 145% scaling, a 7680×2160 panel
reported a 5297×1490 logical desktop. The live comparison used synthetic
frames, simulated devices and fresh in-memory history. Each trial used new
six-digit codes at 160, 64, 32 and 18 source pixels, withheld from the prompt.
Scoring counted exact digit sequences in returned text or commands.

| Encoded size | Exact codes | Separate desktop observation |
| --- | --- | --- |
| 1280×360 | 3/4 | — |
| 1920×540 | 3/4 | — |
| 2560×720 | 4/4 | Small text unreadable |
| 3072×864 | 4/4 | Low confidence |
| 3840×1080 | 4/4 | High confidence |
| 4096×1152, 5296×1490, 5298×1490 | Disconnected before prompt | — |

Each unsuccessful trial reached session creation and a frame request.
There was no explicit resolution error. One trial per size cannot establish
a service limit. The new intermediate sizes above have only been tested
offline.
