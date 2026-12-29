# godot_streaming

Live video streaming for Godot 4: stream any **viewport, camera or texture** as H.264, HEVC, AV1 or MJPEG over
**SRT, UDP (multicast), RTP, RTSP, RTMP or WebRTC (WHIP)**, or record it to **.mkv / .mp4 / .ts**. Every
stream is independent, with its own source, size, frame rate, codec and destination. It is a C++ GDExtension on
top of FFmpeg's libraries, for **Windows x64 and Linux x86_64**.

```gdscript
var s := Streamer.create_stream(get_tree().root)    # the game window
s.start()                                           # SRT listener on port 9000, H.264, hardware encoder
# watch it: ffplay -fflags nobuffer -flags low_delay -framedrop "srt://127.0.0.1:9000"
```

It is generic: it knows nothing about any one game or simulator. It was written for the
[Iris](https://github.com/Sanmopre/Iris) image generator, which uses it as a submodule.

## What it does

- **Captures on the GPU, without stalling the game.** A compute shader converts the source's RGBA pixels to
  YUV 4:2:0 (NV12 or I420, BT.709) on the GPU, scaling to the stream's size, and reads the result back
  asynchronously (`RenderingDevice.buffer_get_data_async`). At 1.5 bytes per pixel, that's 2.7× less than RGBA.
  It works with Vulkan and Direct3D 12 (Forward+ and Mobile). With the Compatibility renderer (OpenGL) it falls
  back to a synchronous read and converts on the encoder thread.
- **Encodes on hardware when it can.** At first use it opens every candidate encoder with a test frame and keeps
  the ones that work on this machine: NVENC, Intel Quick Sync, AMD AMF, VAAPI (Linux), Media Foundation
  (Windows), VideoToolbox, then software (OpenH264, SVT-AV1, libaom). MJPEG always works.
- **Never stalls the simulation.** Capture → a lock-free ring of 4 preallocated frames → the encoder thread → a
  bounded packet queue → the network/file thread. If the encoder or the network is slow, *stream* frames are
  dropped (the oldest first, then up to the next keyframe), never game frames.
- **Good defaults with no tuning.** `FAST_GOOD` means H.264 High, low-latency tuning, no B-frames, a 2 s GOP
  (fast joins) and VBR at width × height × fps × 0.07 bits (8.7 Mbit/s at 1080p60). It's adjusted per encoder
  family (NVENC p4/ll, QSV, AMF, VAAPI, MF, x264...). Other presets: `ULTRA_LOW_LATENCY` (CBR, one-frame VBV,
  intra refresh, slices), `HIGH_QUALITY` and `LOW_BANDWIDTH`. Any FFmpeg option can be passed through
  `extra_options`.
- **Changes settings without restarting.** `request_keyframe()`, `set_bitrate()` (in place on NVENC, else an
  encoder reopen at the next frame), `pause()` / `resume()`.
- **Handles connections.** Listeners (SRT `mode=listener`) wait for a client and take the next one after a
  disconnect. Callers (SRT caller, RTSP, RTMP, WHIP) reconnect with backoff. Every (re)connection starts at a
  keyframe.
- **Attaches per-frame metadata.** A callback returns bytes, a string or a dictionary for each frame; it goes
  into the video as an H.264/HEVC SEI "user data unregistered" message (sim time, camera pose...). NVENC, x264
  and x265 write it.
- **Carries KLV.** `frame_klv_provider` returns a KLV packet (SMPTE 336M, such as a MISB ST 0601 local set) for each
  frame. In MPEG-TS (SRT, UDP, TCP, `.ts`) it goes out as a KLV stream next to the video (MISB ST 1402, the asynchronous
  kind) with the frame's time stamp, with every encoder. The plugin does not look inside the packets.
- **Reads streams back.** `Streamer.inspect(url)` decodes a recording or a live stream: codec, size, frames,
  keyframes, fps, the SEI metadata, the KLV packets, and a frame as an `Image`. It's for tests, tools and health checks.
- **Limits NVENC sessions.** It counts NVENC sessions (GeForce cards allow few) and moves to the next encoder
  past the limit, with a `warning` signal.
- **Comes with editor and debugging tools.** A **Streams** bottom panel (encoders, running streams), class
  reference in the editor's Help, and an optional frame counter burned into the picture (for latency measurement
  and checking for lost or duplicated frames).

## Install

1. Get the addon: either the release zip (`addons/godot_streaming`, with FFmpeg's libraries) or a
   [build](#build).
2. Copy `addons/godot_streaming` into your project. The extension registers the `Streamer` singleton itself: no
   autoload, nothing written to `project.godot`. Optionally enable the plugin (Project Settings → Plugins) for
   the Streams panel.
3. Exports take the FFmpeg libraries along (the `[dependencies]` of `godot_streaming.gdextension`).

Removing the folder removes the feature. Code that must keep working without it should not name its classes:

```gdscript
if Engine.has_singleton("Streamer"):
    var settings = ClassDB.instantiate("StreamSettings")
    settings.url = "udp://239.0.0.1:5000"
    Engine.get_singleton("Streamer").create_stream($Camera3D, settings).start()
```

## Use

```gdscript
# Each camera on its own multicast group, 720p60
for i in cameras.size():
    var st := StreamSettings.new()
    st.url = "udp://239.0.0.%d:5000" % (i + 1)
    st.size = Vector2i(1280, 720)
    st.fps = 60
    var out := Streamer.create_stream(cameras[i], st)
    out.error.connect(func(m): push_warning("camera %d: %s" % [i, m]))
    out.start()

# HEVC, ultra low latency, to an RTSP server (MediaMTX: many viewers, WebRTC in the browser)
var st := StreamSettings.new()
st.codec = StreamSettings.CODEC_HEVC
st.quality_mode = StreamSettings.QUALITY_ULTRA_LOW_LATENCY
st.bitrate_kbps = 6000
st.extra_options = {"preset": "p2"}
st.url = "rtsp://127.0.0.1:8554/game/eo"
var out := Streamer.create_stream($EOCamera, st)
out.frame_metadata_provider = func(frame): return {"t": sim_time, "frame": frame}   # SEI per frame
out.start()

# Record the window
var rec := Streamer.create_stream(get_tree().root, StreamSettings.new())
rec.get_settings().url = "user://session.mkv"
rec.start()
```

With no code at all: add a **StreamSource** node with a `source` (Camera3D / Viewport) and `settings`. It
starts on ready.

### Sources

| Source | What is streamed | Extra render cost |
|---|---|---|
| `get_tree().root` (the window), any `Viewport` / `SubViewport` | what it shows | none: its texture is reused |
| `Camera3D` | the camera's world, rendered in a `SubViewport` the stream owns, following the camera every frame (transform, projection, environment, compositor) | one more render of the scene, **only at the stream's frame rate** |
| `Texture2D` (`ViewportTexture`, `Texture2DRD`, `ImageTexture`...) | the texture | none |

The stream's frame rate is independent of the game's. A 15 fps camera stream renders its viewport 15 times a
second, not 60.

### Outputs

| URL | Container | Notes |
|---|---|---|
| `srt://0.0.0.0:9000?mode=listener` / `srt://host:9000?mode=caller&latency=50000` | MPEG-TS | Best point-to-point default: retransmission, encryption (`passphrase=`) |
| `udp://239.0.0.1:5000` | MPEG-TS | Multicast to many receivers on a LAN; `pkt_size=1316` added. No loss recovery: use intra refresh |
| `rtp://host:5004` + `sdp_path` | RTP | `get_sdp()` / the SDP file for the receiver |
| `rtsp://server:8554/path` | RTSP (publish) | To an RTSP server such as [MediaMTX](docs/mediamtx.yml), which serves any number of viewers (RTSP, WebRTC, HLS) |
| `rtmp://server/app/key` | FLV | YouTube, Twitch, nginx-rtmp... |
| `whip+http://server:8889/path/whip` | WebRTC (WHIP) | Sub-second latency in a browser, through MediaMTX or any WHIP endpoint |
| `user://a.mkv`, `C:/rec/a.mp4`, `/tmp/a.ts` | from the extension | `.mkv` and `.ts` survive a crash; `.mp4` needs a clean stop |

AV1 over MPEG-TS is new and few receivers read it: prefer RTSP, WHIP or `.mkv` for AV1.

Watching:

```
ffplay -fflags nobuffer -flags low_delay -framedrop "srt://game-host:9000"
ffplay -fflags nobuffer -flags low_delay "udp://239.0.0.1:5000"
ffplay -protocol_whitelist file,udp,rtp stream.sdp
VLC, OBS (Media Source), GStreamer; browsers through MediaMTX (WebRTC / HLS)
```

### API

The full reference is in the editor's Help (`Streamer`, `StreamSettings`, `StreamOutput`, `StreamSource`).

- **Streamer** (singleton): `create_stream(source, settings)`, `get_streams()`, `stop_all()`,
  `get_available_encoders()` → `[{codec, name, hardware}]`, `get_default_encoder(codec)`,
  `is_codec_supported(codec)`, `get_protocols()`, `get_ffmpeg_version()`, `inspect(url, ...)`,
  `is_gpu_capture()`, `nvenc_session_limit`, `ffmpeg_log_level`.
- **StreamSettings** (Resource): `url`, `format`, `output_options`, `sdp_path`, `size`, `fps`, `codec`,
  `encoder_name`, `encoder_pref`, `quality_mode`, `rate_control`, `bitrate_kbps`, `max_bitrate_kbps`, `qp`,
  `gop_seconds`, `b_frames`, `full_range`, `intra_refresh`, `slices`, `profile`, `extra_options`,
  `source_color_space`, `flip_vertical`, `burn_in_frame_counter`, and for camera sources `render_scale`,
  `msaa_3d`, `screen_space_aa`, `use_taa`, `environment_override`, `copy_camera_effects`.
- **StreamOutput**: `start()`, `stop()`, `pause()`, `resume()`, `request_keyframe()`, `set_bitrate(kbps)`,
  `is_running()`, `get_stats()`, `get_source_viewport()`, `get_encoder_name()`, `get_output_size()`,
  `get_sdp()`, `frame_metadata_provider`, `frame_klv_provider`. Signals: `started`, `stopped`, `error(message)`,
  `warning(message)`, `client_connected(url)`, `client_disconnected(url)`.
- **StreamSource** (Node): `source`, `settings`, `autostart`, `start()`, `stop()`, `get_output()`.

`get_stats()` returns: `fps_captured`, `fps_encoded`, `frames_captured`, `frames_encoded`, `dropped_frames`,
`dropped_packets`, `encode_ms_avg`, `bitrate_kbps_actual`, `bitrate_kbps_target`, `queue_depth`,
`encoder_name`, `hardware`, `connected`, `reconnects`, `bytes_sent`, `uptime_s`, `gpu_capture`,
`metadata_supported`, `klv`, `error`, `encoder_notes`.

## Performance

Measured on an RTX 2080 Ti with Godot 4.7.2 (`project/tests/test_streaming.gd`, "frame cost"):

| | |
|---|---|
| Game-side cost of a captured 1280×720 frame (GPU conversion + async readback copy) | 0.2–1.3 ms (Vulkan, D3D12; varies between runs) |
| NVENC H.264 encode, 720p, on the stream's own thread | ~2.9 ms |
| Frames dropped at 720p60 | 0 |
| Readback bandwidth (NV12) | 1080p60: ~187 MB/s, a few % of PCIe 3.0 ×16 |

The real cost of extra *camera* streams is rendering the scene again. Lower it with the stream's `size`, `fps`
and `render_scale`, or a cheaper `environment_override`. Window and SubViewport sources cost no extra render.

## Build

Requirements: CMake 3.24+, Ninja, a C++20 compiler (Visual Studio 2022+ on Windows, GCC 11+ or Clang on Linux),
Python 3 (godot-cpp's binding generator) and git.

```bash
git clone --recurse-submodules https://github.com/Sanmopre/godot_streaming
cd godot_streaming
tools/fetch_ffmpeg.sh            # FFmpeg 8.1, LGPL, shared (BtbN builds) -> third_party/ffmpeg
build.bat                        # Windows (finds Visual Studio itself)
./build.sh                       # Linux
```

The library and FFmpeg's shared libraries land in `project/addons/godot_streaming/bin`. On Linux, the extension
finds them next to itself (`$ORIGIN` rpath). It is built once for the editor and both export templates, against
the Godot 4.4 API (`compatibility_minimum = "4.4"`).

Layout:

```
src/core/        encoder (FFmpeg), presets, pipeline (threads, muxing, reconnects), frame ring, inspector: no Godot
src/godot/       Streamer, StreamSettings, StreamOutput, StreamSource; the RGBA -> YUV compute shader
project/addons/godot_streaming/   the addon (gdextension, editor plugin, doc_classes, bin/ after a build)
project/tests/   Godot tests        project/demo/   demo: 3 cameras, codec / URL / start-stop per stream, stats
tests/unit/      C++ unit tests (no Godot, no GPU needed)
tools/           fetch_ffmpeg.sh, install_godot.sh, run_godot_tests.sh
docs/            mediamtx.yml (many viewers, WebRTC)
```

## Tests

```bash
build/gs_unit_tests                         # C++: frame ring (threads), presets, URL mapping, encoder probe,
                                            # every working encoder -> file -> decode (colours, keyframes, SEI),
                                            # runtime bitrate/keyframe/pause, UDP / RTP (SDP) / SRT loopback
GODOT=/path/to/godot tools/run_godot_tests.sh --rendering-driver vulkan    # all of it, in Godot
GODOT=... tools/run_godot_tests.sh --rendering-driver d3d12                # Windows
GODOT=... tools/run_godot_tests.sh --rendering-driver opengl3              # the CPU fallback
GODOT=... tools/run_godot_tests.sh --headless                              # API, encoders, errors only
```

The Godot tests cover:
- the window, SubViewport, Camera3D and Texture2D sources, checked by decoding the output: size, frame count,
  frame rate, colours and orientation;
- that the camera stream follows its camera;
- the burned-in counter (consecutive frames carry consecutive numbers);
- SEI metadata from `frame_metadata_provider`;
- UDP, and SRT with client connect / disconnect / reconnect;
- pause, `set_bitrate`, `request_keyframe`, and three simultaneous streams with different sizes, rates and codecs;
- errors: unknown encoder, unknown option, unwritable file;
- 80 start/stop cycles with no object growth, and no leaks at exit;
- the frame cost.

CI (GitHub Actions) builds on Windows and Linux and runs the unit tests and the headless Godot tests. On Linux it
also runs the Vulkan (lavapipe) and OpenGL (llvmpipe) tests under Xvfb. It uploads the addon zip on every push
and publishes it as a GitHub Release for every tag.

RTSP, RTMP and WHIP publishing need a server and are not covered by the tests (see
[docs/mediamtx.yml](docs/mediamtx.yml) to try them).

## Limits and later work

- **Zero-copy GPU → encoder** (Vulkan → CUDA/NVENC, DMA-BUF → VAAPI, D3D12 shared handles) is not done. The
  readback path costs about 1 ms per 720p frame, which is fine for a handful of HD streams.
- **No audio.** It's video only, with no input back-channel and no adaptive bitrate negotiation.
- **KLV (MISB ST 0601) metadata** streams in MPEG-TS are not done. SEI user data carries per-frame metadata
  instead.
- **macOS** is not built (VideoToolbox presets exist but are untested).
- **Bitrate changes on files** that store global headers (.mkv/.mp4) only work in place on NVENC.

## Licence

godot_streaming is Apache-2.0 ([LICENSE](LICENSE)). It links FFmpeg dynamically, using an LGPL build without
GPL or non-free parts: no x264/x265. Third-party licences are in [THIRD_PARTY_NOTICES.txt](THIRD_PARTY_NOTICES.txt).
