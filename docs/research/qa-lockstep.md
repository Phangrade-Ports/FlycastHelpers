# Dreamcast QA checkpoints and PVR passes

The Windows headless helper uses the single-threaded interpreter and DX11 WARP
for machine-state runs. GPU packs use hardware DX11 per-pixel sorting.
Supply the disc on every run, including when loading a checkpoint. Use a fresh
export directory for each run. State files, dumps and output metadata can contain
media data and local paths. Keep them private.

## Record and resume

~~~text
FlycastHelpers.exe --qa-headless --qa-export-dir first --qa-export all --qa-input play.ptrec --qa-save-state-vblanks 300,600 --qa-stop-vblank 610 --qa-pass-dump-frame 608 disc.cue
FlycastHelpers.exe --qa-headless --qa-export-dir replay --qa-export all --qa-load-state first/states/vblank_000600.state --qa-input play.ptrec --qa-input-offset-vblank 600 --qa-step-frames 10 --qa-pass-dump-frame 8 disc.cue
~~~

The loader runs after disc initialization and before starting the CPU.
Use the input offset to skip completed vblanks in a full PORTREC1 recording.
Leave it at zero for an already sliced recording. Exported vblanks are relative
to the load point. A QA checkpoint includes the completed vblank number in
an optional suffix so the replay reports snapshot_base_vblank in metadata.
Ordinary Flycast states default to a base of zero. They may lack the held
image and submission-time data for lists already in flight.

The pass option accepts the same positive indices, inclusive ranges and
every:N syntax as the capture option. Selecting the passes export without
a separate range follows the capture range. Each target is read at native
size. The pass manifest counts changed RGB pixels relative to the previous
readback of that target, starting immediately before the clear. An empty
list can have zero draws and changes. A vblank with no TA submission has
an empty pass array. The final RTT record precedes texture transfer.
Draw records identify the hardware list and separately record the region
pass. Geometry payloads start with 16 XMTRX floats when QA_MATRICES is
set. The matrix is the SH-4 bank at submission and may differ from a matrix
used earlier to transform the vertices.

## GPU packs

~~~text
FlycastHelpers.exe --qa-headless --qa-export-dir replay --qa-load-snapshot scene.qasnap --qa-step-frames 5 --qa-export all --qa-pass-dump-frame 5 disc.cue
~~~

The reader verifies the QASNAP01 directory and SHA-256 trailer before
applying a Dreamcast tier 2 pack. Each zero-based region contains GPU0,
8 MiB VRAM, 2 MiB ARAM and a FIFO of DCTA v1 or v2 submissions. A zero-pass
submission holds the display. An optional 64 KiB MMIO chunk per region maps
guest address 0x005f0000. Replay reads the framebuffer, sync, video output
and scaler registers from the PVR block at offset 0x8000. Frames without
MMIO default to 640×480 progressive RGB565 with no line doubling or scaling.
AUD0 may provide AICA registers and 64 envelope records. Replay uses the TA
decoder and renderer and runs 735 AICA samples per
vblank. The pack omits initial voice sample cursors and full DSP history,
so audio can differ for sustained notes. Input can be reported from PADS or
an external recording. Recorded commands are fixed. The CPU and main RAM
streams are disabled for GPU replay. Tier 1 machine snapshots are unsupported.
Use native Flycast checkpoints for CPU stepping.

Snapshot replay requests a hardware DX11 adapter with feature level 11 or
higher. Completed metadata reports `d3d11_oit_hidden`, the adapter name and
OIT settings. Autosorted regions use per-pixel sorting and translucent
modifier volumes. Presorted lists retain their recorded order. The helper
allocates a 2 GiB fragment pool and accepts up to 256 layers per pixel.
Overflow fails the export. Compare captures on the same GPU and driver
when investigating small rasterization or filtering differences.

OIT applies opaque shadows during shading. With pass dumps enabled, the
helper also renders unshadowed opaque and punch-through lists into private
targets when a volume list is present. The `modvol` image contains the
shaded result and `translucent` includes the resolved transparent fragments.
Isolated channels show individual draw inputs before volume resolution.

The DX11 vertex shaders clamp 1/w to 1e18 before the depth divide, the same
cap the port applies (`PVR_DEPTH_TOP`). Some HUD sprites carry 1/w near
1.5e37 (Spawn). Above about 1e19 a hardware GPU drops the polygon, while
WARP keeps it. Palette textures are always twiddled, so their TCW bit 26
is a palette selector bit. `IsMipmapped()` ignores that bit for them, and
mip-mapped PAL8 textures with an odd selector keep their mip chain
(Vigilante 8 2nd Offense terrain).

### Isolated DX11 channels

~~~text
FlycastHelpers.exe --qa-headless --qa-load-snapshot scene.qasnap --qa-pass-dump-frame 1 --qa-channel-dump opaque,translucent --qa-channel-dir channels disc.cue
~~~

Select `opaque`, `punch_through`, `translucent` or `all`. For a single frame,
each selected list writes six 640×480 RGB8 files directly in the channel
directory. Multiple frame selections use one `frame_000001` style subdirectory
per vblank. The regular exports go to `--qa-export-dir` or, when omitted,
the `replay` subdirectory of the channel directory.

Each tap starts on transparent black with a private copy of the depth and
stencil at list entry. Draws retain their clipping, depth and alpha tests,
with blending disabled. Regions and submissions in one vblank contribute to
the same images. Empty lists produce black images. Held frames without a TA
submission have no channels. Render-to-texture targets are excluded.

| File suffix after `pass_<list>_` | RGB values |
| --- | --- |
| `isolated.png` | Final shaded color before blending |
| `tex.png` | Sampled texture color, white for untextured pixels |
| `base_col.png` | Interpolated vertex diffuse color |
| `offset_col.png` | Interpolated vertex offset color |
| `fog.png` | Fog factor as grayscale, black when disabled |
| `alpha.png` | Final pixel alpha as grayscale |

## Loopback control

Start with --qa-start-paused and --qa-control tcp:127.0.0.1:PORT.
Send one JSON request per line. The following requests set player one's
active-high buttons and signed stick axes, step two vblanks and pause,
and capture the current image without advancing time.

~~~jsonl
{"cmd":"set_pad","args":{"player":0,"buttons":4,"lx":0,"ly":-32,"lt":0,"rt":0}}
{"cmd":"step_vblanks","args":{"count":2,"capture":true}}
{"cmd":"capture_now"}
{"cmd":"savestate","args":{"path":"probe.state"}}
{"cmd":"loadstate","args":{"path":"probe.state"}}
{"cmd":"exit"}
~~~

A live load keeps the export timeline moving forward. For a new comparison
starting at relative vblank 1, launch a new process with --qa-load-state.
The control endpoint also retains the existing numbered slots.
The integration test in tools/research/qa_lockstep_test.py requires Pillow
and takes the helper executable and a disc path. It generates two-frame GPU
packs and checks the position of a diagonal strip on every scanline.
