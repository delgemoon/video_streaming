# VSP — Video Streaming Platform

High-performance, low-latency video platform for Ubuntu:

- **Backend** — C++23, [GStreamer](https://gstreamer.freedesktop.org/) 1.20+ media core, [Boost.Asio/Beast](https://www.boost.org/doc/libs/release/libs/beast/) coroutine HTTP server, SQLite metadata.
- **Desktop app** — Electron + React + TypeScript (electron-vite), [hls.js](https://github.com/video-dev/hls.js) player.
- **Streaming format** — **LL-HLS / CMAF** (fragmented MP4, byte-range partial segments, blocking playlist reload). VOD content is playable *while it is still being transcoded*.
- **Observability** — Prometheus `/metrics` (55 families, lock-free), OpenTelemetry traces (OTLP/JSON, no SDK dependency), player QoE telemetry, and a one-command Grafana/Tempo/Alertmanager stack with 6 provisioned dashboards and 18 alert rules. See [docs/OBSERVABILITY.md](docs/OBSERVABILITY.md).
- **Live ingest** — native **RTMP server** (no nginx-rtmp/MediaMTX dependency) and **RTSP pull** (IP cameras) → source passthrough + NVENC ABR tiers → LL-HLS with ~2 s glass-to-glass latency, optional record-to-VOD. Auto-reconnect with backoff, on-the-fly format changes, per-stage latency (network / decode / encode / package) measured on real frames.

```
┌──────────────── desktop (Electron) ────────────────┐      ┌─────────────────── backend (C++) ───────────────────┐
│ Upload wizard: probe · trim · poster · ladder      │ PUT  │ Beast HTTP ── streaming upload ──► uploads/<id>/     │
│   └─ XHR streams file from disk (progress)   ──────┼─────►│   └─ JobQueue ─► GStreamer pipeline                   │
│ Library (SSE live updates)                   ◄─────┼─ SSE │        uridecodebin3 ─► tee ─┬► scale ─► enc ─► mp4mux ─► CmafPackager ─► v_1080p/
│ Player (hls.js, LL-HLS, level switch, stats) ◄─────┼─ GET │                             ├► …                              v_720p/ …
└────────────────────────────────────────────────────┘      │                             └► aac ───────────────────────► a_128k/
                                                            │ Range-capable static serving of media/<id>/*.m3u8|m4s │
                                                            └──────────────────────────────────────────────────────┘
```

## Features

**Backend**
- Single-pass **ABR ladder** transcode: one decode, N parallel encoders (2160p→240p, capped at the source height), separate AAC audio rendition (CMAF-style audio group).
- **Encoder auto-detection** by actually test-running each candidate: `nvh264enc` (NVENC) → `vah264enc`/`vaapih264enc` (VA-API) → `qsvh264enc` → `x264enc`. Falls back automatically; `--encoder x264` forces software.
- Custom **CMAF packager** (ISOBMFF parser in `src/media/mp4_box.*`): splits `moof+mdat` fragments into LL-HLS **parts** (`#EXT-X-PART` byte-ranges), groups them into 2 s keyframe-aligned segments, writes `init.mp4`, and rewrites playlists atomically after every fragment (`EVENT` → `VOD` with `#EXT-X-ENDLIST` on completion). Codec strings (`avc1.PPCCLL`, `mp4a.40.2`) and `BANDWIDTH`/`AVERAGE-BANDWIDTH` are derived from the actual output.
- **Trim** (in/out points) applied with an accurate source seek before any data reaches the muxers.
- Client-provided or auto-generated **poster thumbnails**.
- **Streaming uploads**: request bodies are written to disk in 1 MiB chunks, never buffered in memory; `Expect: 100-continue` supported.
- **Range requests** (RFC 7233) for segments, proper MIME types, HLS-aware cache headers, CORS.
- **Server-Sent Events** (`/api/events`) for job progress / video state; crash recovery re-queues interrupted jobs at startup.
- Configurable through JSON file, CLI flags and `VSP_*` environment variables.

**Live (RTMP / RTSP → LL-HLS)**
- Native RTMP ingest written on Boost.Asio coroutines (`src/live/rtmp/`): handshake, chunk-stream demux with extended timestamps, AMF0 commands, acknowledgements, stream-key authentication. Media payloads are assembled straight into GStreamer buffers (one allocation per message, no intermediate FLV file).
- **Source passthrough**: the incoming H.264 is remuxed into the top rendition without decoding; lower ABR tiers are decoded once (NVDEC when available) and encoded in parallel with the low-latency encoder preset. Publisher keyframe interval = segment length keeps all tiers aligned.
- Live packaging: 2 s segments / 500 ms parts, `CAN-BLOCK-RELOAD` with server-side `_HLS_msn`/`_HLS_part` holds (responses release the instant the part is written), `EXT-X-PROGRAM-DATE-TIME`, sliding window or full retention when recording.
- **RTSP sources** (`rtspsrc`, TCP/UDP/multicast, auth, `rtsps://`): registered once, pulled automatically at startup, **reconnected with exponential backoff** (1 → 30 s) after camera/network loss and resumed into the *same* recording with an `EXT-X-DISCONTINUITY` and a fresh init segment — players keep playing. Mid-stream **resolution / codec changes rebuild the ladder in place**, frame-rate changes are tracked without a restart. Stall and connect watchdogs; RTMP publishers get a grace window to reconnect.
- **Full pipeline telemetry**: human-readable pipeline description per stream, event log (SSE + server log), input vs nominal fps, resolution, GOP, bitrate, and **latency per stage** — camera→server (RTCP), decode, encode, package, ingest→published — exported to Prometheus and shown in the desktop app with host CPU and NVENC/NVDEC/GPU load (NVML).
- Finished sessions become ready-to-play Videos in the library (recording) or are discarded.
- Overload protection drops to the next keyframe if encoders fall behind; crash-safe state recovery on restart.

**Desktop**
- **Live**: select streams for a video-first monitoring grid. Tiles start muted and show source resolution and measured input FPS, independent playback controls, stream status, and buttons to open the full player or remove the tile. Start or stop RTSP sources directly; stopping a source affects all viewers and recording. RTMP sources are started by their publisher. Playback continues while navigating the app.
- **Settings → Stream configuration**: add RTSP cameras or create RTMP stream keys, configure output resolution and FPS, and start or stop streams. The per-stream **Details** panel shows fps vs nominal, resolution, GOP, bitrate, stage latencies, reconnects/uptime, server CPU/RSS, GPU + NVENC/NVDEC load, pipeline graph and event log.
- **Live resource summary**: process CPU, host CPU/core count, process resident memory, and available GPU/NVENC/NVDEC readings appear above the stream grid. GPU telemetry is optional: absent or unreadable GPUs are omitted, and unsupported readings are not presented as zero.
- Drag-and-drop upload wizard with **client-side pre-processing**: metadata probe, scrub-and-capture poster frame, trim in/out with range-bound preview, rendition selection, audio bitrate.
- Library with thumbnails, live progress bars and a **LIVE PREVIEW** badge the moment a transcode becomes playable.
- hls.js player in low-latency mode: automatic/manual quality, stats overlay (level, bandwidth estimate, buffer, LL-HLS latency), seamless switch from in-progress EVENT playlist to the final VOD.
- Jobs view with cancel; Settings view showing server capabilities (encoder candidates, ladder).

## Requirements

Ubuntu 24.04+ (developed on 26.04). GStreamer ≥ 1.20, GCC ≥ 13 or Clang ≥ 17 (C++23 `std::expected`), CMake ≥ 3.22, Boost ≥ 1.78. The desktop supports Node.js 22 and 26; `desktop/.nvmrc` selects 26.

```bash
./scripts/setup-ubuntu.sh        # apt packages + Node LTS via nvm
```

For NVENC install the NVIDIA driver; `nvh264enc` ships in `gstreamer1.0-plugins-bad`. For Intel/AMD, `gstreamer1.0-vaapi` or the `va` plugin (plugins-bad) plus `libva` drivers.

## Build & run

```bash
# backend
./scripts/build-backend.sh                           # cmake + ninja + CTest → backend/build/vsp-server, vsp-probe
backend/build/vsp-server --data-dir ./data           # http://0.0.0.0:8080

# desktop (in another terminal)
cd desktop
nvm install && nvm use                              # Node 26; skip if already using a supported Node without nvm
npm ci && npm run dev                               # Electron, connects to http://127.0.0.1:8080

# or both at once
./scripts/dev.sh

# optional: Prometheus + Grafana + Tempo
./scripts/observability-up.sh && backend/build/vsp-server --otlp-endpoint http://127.0.0.1:4318/v1/traces
```

If `npm: command not found` after setup, Node was installed via nvm which only loads in new shells: open a new terminal or `source ~/.nvm/nvm.sh`.

### Optional ONNX Runtime GPU dependency

The backend can be built with ONNX Runtime available for future inference code. This
does **not** implement YOLO inference or enable GPU processing by itself. The default
build remains unchanged. The following setup is for Linux x86-64 with a compatible
NVIDIA driver; it installs CUDA and cuDNN libraries locally, not system-wide.

From the repository root:

```bash
mkdir -p backend/build/onnxruntime
curl -fL -o backend/build/onnxruntime-gpu.nupkg \
  https://api.nuget.org/v3-flatcontainer/microsoft.ml.onnxruntime.gpu.linux/1.22.1/microsoft.ml.onnxruntime.gpu.linux.1.22.1.nupkg
unzip -o backend/build/onnxruntime-gpu.nupkg \
  'buildTransitive/native/include/*' 'runtimes/linux-x64/native/*' -d backend/build/onnxruntime
ln -sfn libonnxruntime.so backend/build/onnxruntime/runtimes/linux-x64/native/libonnxruntime.so.1
python3 -m venv backend/build/onnxruntime-venv
env -u PYTHONPATH backend/build/onnxruntime-venv/bin/python -m pip install -r backend/requirements-onnxruntime-cuda.txt

cmake -S backend -B backend/build-onnx -G Ninja \
  -DVSP_ENABLE_ONNXRUNTIME=ON -DVSP_ONNXRUNTIME_ROOT="$PWD/backend/build/onnxruntime"
cmake --build backend/build-onnx
ctest --test-dir backend/build-onnx --output-on-failure
```

In each shell that runs an ONNX-enabled executable, expose the locally installed
libraries before starting it:

```bash
for lib in backend/build/onnxruntime-venv/lib/python*/site-packages/nvidia/*/lib; do
  export LD_LIBRARY_PATH="$PWD/$lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"
done
export LD_LIBRARY_PATH="$PWD/backend/build/onnxruntime/runtimes/linux-x64/native:$LD_LIBRARY_PATH"
backend/build-onnx/vsp-server --data-dir ./data
```

These paths are relative to the repository root. See the [ONNX Runtime CUDA
requirements](https://onnxruntime.ai/docs/execution-providers/CUDA-ExecutionProvider.html#requirements)
for driver and library compatibility. The package and virtual environment are build
outputs; deleting `backend/build/` removes them.

If startup reports **`Electron uninstall`**, the Electron binary or its `path.txt` marker
is missing. From `desktop/`, install the updated locked dependencies and verify the runtime:

```bash
npm ci
node -e "console.log(require('electron'))"            # must print the installed executable path
npm run dev
```

If a newer npm blocks lifecycle scripts, approve the required scripts using that npm
version's install-script policy before rebuilding (`npm rebuild electron --foreground-scripts`).
The original Node 26 failure was ZIP extraction, not checksum validation: `extract-zip`
used `yauzl@2.10.0`, whose legacy stream handling left extraction unfinished. A scoped
npm override selects `yauzl@3.4.0` for `extract-zip`; checksum, entry-size and path
validation remain enabled. The lockfile carries this fix to Linux and Windows.
Do not manually create `path.txt` or disable checksum verification.

Package the desktop app: `cd desktop && npm run package` (AppImage + deb on Linux,
NSIS `.exe` installer on Windows, written to `desktop/release/`).

The [desktop workflow](.github/workflows/desktop.yml) installs locked dependencies
with Node.js 22 and 26 and runs tests/typechecking on Ubuntu 24.04 and Windows Server 2022.
It builds Linux x64 AppImage/Debian packages and a Windows x64 NSIS `.exe` installer
on their respective runners.
It runs on desktop-related PRs/main pushes, `v*` tags and manual dispatch. Download the
packages from **Actions → Desktop app packages → Artifacts** (separate Linux/Windows
artifacts per Node version, retained for 14 days).
Packages are build artifacts, not automatically published GitHub Releases; no signing or
release credentials are required. Windows packages are unsigned and may trigger
SmartScreen warnings until code signing is configured.

### Backend Docker deployment (Ubuntu/Linux)

```bash
docker compose up -d --build backend
curl --fail http://127.0.0.1:8080/api/health
docker compose logs -f backend
docker compose down                            # keeps the named data volume
```

The multi-stage Ubuntu 24.04 image runs all CTest suites before producing a non-root
runtime with software GStreamer plugins. It defaults to `x264` and one VOD worker;
GPUs are optional, not required. Root Compose uses **Linux host networking** for RTSP
UDP/multicast and persists SQLite/media in `vsp-data`. Ports 8080/1935 must be free;
the API is for a trusted network (no authentication/TLS is added). Do not use
`down --volumes` unless intentionally deleting data.

The GitHub workflow builds/tests PRs and publishes `delgemoon/video-streaming-backend`
on main/version-tag pushes after a runtime smoke test. Configure Actions secrets
`DOCKERHUB_USERNAME` and `DOCKERHUB_TOKEN` with push permission first.
After publication, use `docker compose pull backend` and `docker compose up -d --no-build backend`.

See [Live RTSP source report](docs/live_rtsp_source_report.md) for architecture, camera
parameters, database design, HLS versus unimplemented DASH, observability, container
configuration and a measured-capacity plan toward 32 streams.

### Backend configuration

| JSON key / flag / env            | default   | notes |
|----------------------------------|-----------|-------|
| `host` / `--host` / `VSP_HOST`   | `0.0.0.0` | |
| `port` / `--port` / `VSP_PORT`   | `8080`    | |
| `data_dir` / `--data-dir` / `VSP_DATA_DIR` | `./data` | `uploads/`, `media/`, `vsp.sqlite3` |
| `encoder` / `--encoder` / `VSP_ENCODER` | `auto` | `auto` · `nvenc` · `vaapi` · `qsv` · `x264` |
| `concurrent_jobs` / `--jobs`     | `0`       | 0 = 1 for hardware encoders, 2 for x264 |
| `http_threads`                   | `0`       | 0 = cores/4 (min 2) |
| `segment_duration_ms`            | `2000`    | HLS segment / keyframe interval |
| `part_duration_ms`               | `1000`    | LL-HLS part duration; `0` disables parts |
| `audio_bitrate_kbps`             | `128`     | |
| `cors_origin`                    | `*`       | |
| `log_level`                      | `info`    | trace/debug/info/warn/error |
| `rtmp_enabled` / `--no-rtmp`     | `true`    | |
| `rtmp_port` / `--rtmp-port` / `VSP_RTMP_PORT` | `1935` | |
| `rtmp_app`                       | `live`    | publishers push to `rtmp://host:1935/live/<stream-key>` |
| `live_segment_ms` / `live_part_ms` | `2000` / `500` | LL-HLS segment and part length for live |
| `live_window_segments`           | `10`      | sliding window when the stream is not recorded |
| `live_passthrough`               | `true`    | top rendition = source H.264 remuxed (no re-encode) |
| `live_renditions`                | `["720p","480p","360p"]` | encoded ABR tiers (only those below the source height are built) |
| `live_block_timeout_ms`          | `3000`    | max hold for `_HLS_msn` blocking reloads |
| `live_reconnect_max`             | `0`       | RTSP: give up after N consecutive failed reconnects (0 = forever) |
| `live_reconnect_backoff_max_s`   | `30`      | RTSP: backoff cap (1, 2, 4, … s) |
| `live_rtmp_grace_s`              | `30`      | RTMP: keep the session open this long for the publisher to come back |
| `live_stall_timeout_s`           | `10`      | restart the source when no video frames arrive for this long |
| `live_connect_timeout_s`         | `20`      | connect / first-frame deadline per attempt |
| `live_rtsp_timeout_s`            | `10`      | `rtspsrc` receive timeout (TCP keep-alive / UDP) |
| `otlp_endpoint` / `--otlp-endpoint` | *(off)* | OTLP/HTTP traces endpoint, e.g. `http://127.0.0.1:4318/v1/traces` |

`vsp-server --config config.json` (see `backend/config.example.json`; a `config.json` in the CWD is picked up automatically).

## HTTP API

| Method | Path | Description |
|--------|------|-------------|
| GET | `/api/health` | liveness, selected encoder, queue depth |
| GET | `/metrics` | Prometheus exposition |
| POST | `/api/metrics/player` | player QoE batch (startup, rebuffer, level switches, live latency) |
| GET | `/api/system` | encoder candidates, ladder, packaging settings |
| POST | `/api/videos` | create: `{title, description, filename, size_bytes, options}` → video + `upload_url` |
| PUT | `/api/videos/{id}/source` | **streaming** raw body upload; on completion a transcode job is queued |
| PUT | `/api/videos/{id}/thumbnail` | JPEG poster (≤ 10 MB) |
| GET | `/api/videos[?status=]` · `/api/videos/{id}` | list / detail |
| PATCH / DELETE | `/api/videos/{id}` | edit title/description · delete video + files |
| POST | `/api/videos/{id}/transcode` | re-transcode (optionally with new `options`) |
| GET | `/api/jobs` · `/api/jobs/{id}` · POST `/api/jobs/{id}/cancel` | job tracking |
| GET / POST | `/api/live` | list streams · create `{name, record, renditions?, source_type?: "rtmp"\|"rtsp", source_url?, rtsp_transport?, rtsp_latency_ms?, output_height?, output_fps?, output_variants?: [{height, fps}], enabled?}` → stream with `stream_key`, `ingest_url` (RTMP) or a pull that starts immediately (RTSP) |
| GET / PATCH / DELETE | `/api/live/{id}` | detail (incl. live `stats`: state, fps, resolution, bitrate, per-stage `latency`, reconnects, `system`) · edit (source and output fields only while stopped) · delete (when idle) |
| POST | `/api/live/{id}/key` | rotate the stream key |
| POST | `/api/live/{id}/start` | RTSP: (re)enable and start pulling |
| POST | `/api/live/{id}/stop` | disconnect the publisher / stop pulling and disable autostart |
| GET | `/api/live/{id}/events` | last 200 events (`{at, level, message}`) + human-readable pipeline description |
| GET | `/api/system/stats` | host/process CPU, RSS, GPU + NVENC/NVDEC utilisation (NVML) |
| GET | `/api/events` | SSE: `video.updated`, `video.deleted`, `job.updated`, `job.progress`, `live.updated`, `live.deleted`, `live.stats` (2 s), `live.event`, `system.stats` (2 s) |
| GET | `/media/{id}/master.m3u8` | HLS master; renditions at `/media/{id}/v_720p/index.m3u8`, `…/a_128k/index.m3u8` |

`options`: `{ trim_start_ms, trim_end_ms (0 = end), renditions: ["1080p","720p"] (empty = auto), audio_bitrate_kbps (0 = default), keep_source }`.

Example with curl:

```bash
V=$(curl -s -XPOST localhost:8080/api/videos -H 'Content-Type: application/json' \
      -d '{"title":"Demo","filename":"demo.mp4","options":{"trim_start_ms":3000}}')
ID=$(echo "$V" | jq -r .id)
curl -s -XPUT "localhost:8080/api/videos/$ID/source" --data-binary @demo.mp4 | jq .job.status
curl -s "localhost:8080/api/videos/$ID" | jq '{status, progress, playback_url}'
```

## Live streaming (RTMP push / RTSP pull)

### RTMP (OBS, ffmpeg, hardware encoders)

```bash
# 1. create a stream key
curl -s -XPOST localhost:8080/api/live -H 'Content-Type: application/json' -d '{"name":"Studio A","record":true}' | jq '{ingest_url, stream_key}'
# 2. publish from OBS (Settings → Stream → Custom): Server rtmp://<host>:1935/live  Key <stream_key>
#    or from the command line:
./scripts/publish-test-stream.sh rtmp://127.0.0.1:1935/live/<stream_key> 120 1920 1080 30 6000
# 3. watch: /media/<current_video_id>/master.m3u8 (or select it in the desktop Live view)
```

Encoder settings for the lowest latency: **keyframe interval 2 s** (= `live_segment_ms`), **zerolatency / no B-frames**, CBR. With the defaults (500 ms parts, `PART-HOLD-BACK` = 3 parts) hls.js reports ≈ 2.3 s glass-to-glass; a part is published ≈ 0.5 s after its first frame is captured, and blocking playlist reloads hold exactly until that moment.

What happens per publisher: `RTMP session → FLV tags → appsrc → flvdemux → h264parse → tee` → passthrough `mp4mux` (source tier) and `decodebin3 → videoconvert → tee → N × (scale → encoder → mp4mux)`; AAC audio is remuxed as-is (other codecs are re-encoded). The pipeline is built on the fly when the first video caps arrive so the ABR ladder matches the actual source.

Media is served from `media/<recording-id>/`; when the publisher disconnects the playlists are finalised (`EXT-X-ENDLIST`) and a Video is created if `record` is on, otherwise the directory is removed.

### RTSP (IP cameras, NVRs, encoders)

```bash
# register a camera — it starts pulling immediately and again on every server start while "enabled"
curl -s -XPOST localhost:8080/api/live -H 'Content-Type: application/json' -d '{
  "name":"Lobby cam","source_type":"rtsp","source_url":"rtsp://user:pass@192.168.1.20:554/Streaming/Channels/101",
  "rtsp_transport":"tcp","rtsp_latency_ms":200,"record":true}' | jq '{id,status,source_url_masked}'
curl -s localhost:8080/api/live/<id> | jq '.stats | {state, input_fps, nominal_fps, width, height, latency}'
curl -s localhost:8080/api/live/<id>/events | jq '.pipeline, .events[-5:]'
curl -s -XPOST localhost:8080/api/live/<id>/stop        # stop + disable;  …/start to resume
```

Behaviour on failure: a dropped camera is detected within `live_rtsp_timeout_s` (or by the stall watchdog), the stream goes **reconnecting** and is retried with exponential backoff (1, 2, 4 … `live_reconnect_backoff_max_s`). When media flows again the packagers continue the *same* recording — new `init_N.mp4`, `EXT-X-DISCONTINUITY`, `EXT-X-DISCONTINUITY-SEQUENCE` — so players (hls.js, Safari, hlsdemux2) carry on without a reload, even if the camera came back with a different resolution or frame rate; the ABR ladder is rebuilt to match. Every state change, format change and reconnect is an event (`GET …/events`, SSE `live.event`, server log) and a Prometheus series (`vsp_live_state`, `vsp_live_disconnects_total{reason}`, `vsp_live_reconnects_total{result}`, `vsp_live_reconnect_attempt`).

`rtsp_latency_ms` is the jitter buffer: 0–100 ms on a wired LAN, 200 ms default, 500–1000 ms over Wi-Fi/WAN. `rtsp_transport: tcp` is the robust default (NAT/firewall friendly); `udp` saves a little latency on a clean LAN. The API also returns the original `source_url`, which may contain credentials; restrict access to the server and its database. `source_url_masked` is available for display.

For a camera that rejects TCP, stop it in **Settings → Stream configuration**, choose **Auto (UDP, multicast, TCP)** or its required transport, save, then start it. The API accepts `auto`, `tcp`, `udp`, `udp-mcast`, `tcp+udp`, `udp+tcp`, `udp+udp-mcast` and `tcp+udp-mcast`. These are allowed transport sets, not priority settings: GStreamer tries UDP unicast, UDP multicast, then TCP among the allowed choices, and can retry TCP after a UDP receive timeout. Existing streams and the default remain TCP-only. Automatic negotiation does not add unsupported codecs, resolve authentication problems or install missing plugins; check stream events and GStreamer logs if the camera still fails.

For VLC's RTP output with an RTSP control endpoint, for example:

```bash
cvlc -vvv chair.mp4 --input-repeat=10000 --sout-keep \
  --sout '#rtp{sdp=rtsp://localhost:8555/cam1}'
```

In VSP add `rtsp://localhost:8555/cam1` as an RTSP source and select **UDP** or **Auto**.
VLC's `#rtp` output sends media over UDP; a TCP-only VSP setting fails with “No supported stream
was found”. VSP's RTSP client negotiates and opens the UDP receiver ports; no separate VSP UDP
server needs to be started. If VLC and VSP run on different machines, use VLC's reachable host
address instead of `localhost`, and ensure the RTSP control connection and negotiated RTP/RTCP
UDP traffic can pass the network firewall. The file's video and audio codecs must also be supported
for live RTP ingest; the command does not transcode them.

For a repeating single-file test, `--input-repeat=10000` repeats the input without recreating
the playlist item, and `--sout-keep` keeps the output open. This is a finite repetition count,
not an infinite live source. With VLC 3.0.23 and a short MP4, `--loop` without `--sout-keep`
repeatedly closed the RTSP session at the loop boundary; `--sout-keep` with `--loop` alone still
stalled in testing. VLC output behavior can vary by version and input. For longer-running tests,
the synthetic RTSP camera below is another option.

An RTSP source may not advertise its nominal frame rate in its caps; VSP can then show `0 fps`
at startup even when video is flowing. Check the measured **input fps** in stream Details instead.

### Output settings

In **Settings → Stream configuration**, stop a stream before editing its source or output settings, save the changes, and start it again (for RTMP, reconnect the publisher). These settings affect VSP's output, not the camera itself. The API accepts `output_height` as 0 (automatic) or an even height from 144 to 2160, and `output_fps` as 0 (source rate) or an integer from 1 to 60. With both set to 0, the existing passthrough/ABR behavior is unchanged. Setting either produces a single transcoded H.264 rendition instead of passthrough/ABR; the width follows the source aspect ratio. Transcoding can increase CPU or GPU use.

Expand **Configure stream** to edit its display **Name** at any time, including while
running, then choose **Save name**. Renaming does not restart playback. To replace the
RTSP URL, stop the stream, enter the new URL in **Replace RTSP URL**, **Save settings**,
then start it again. Leaving the URL blank preserves the current URL and credentials.

For pre-running resolution/FPS combinations, expand **Fixed resolution / FPS combinations**
and add pairs or use the **360p/10, 360p/15, 720p/15, 720p/30** preset.
POST/PATCH accepts `output_variants`, for example:

```json
{"output_variants":[{"height":360,"fps":10},{"height":360,"fps":15},{"height":720,"fps":15},{"height":720,"fps":30}]}
```

Each pair must be unique, with an even height 144..2160 and integer FPS 1..60.
Nonempty combinations override the legacy single-output settings and automatic tiers;
`[]` restores them. Existing streams default to `[]` and are unchanged. Width follows the
source aspect ratio; explicit settings can upscale or duplicate frames but cannot create
new source detail/motion. Each pair adds an encoder, muxer and packager (audio remains shared).

The live grid and full player have separate resolution and FPS selectors. Manual choices
switch to an already-running HLS variant without restarting ingest. A compatible choice
in the other selector is retained; otherwise its lowest available value is selected.
**Auto on either selector resets both to unrestricted adaptive playback** (grid Auto still
caps by tile size). Manual switching flushes buffered video and may briefly rebuffer;
keyframes, segment cadence and network conditions determine visible switching time.
VOD retains its existing quality selector.

Recoverable player error messages clear automatically once video fragments buffer
successfully again. Audio-only progress does not hide a video failure; unrecoverable
errors remain visible.

A test camera is included: `scripts/rtsp-test-camera.py --port 8554 --path /cam --width 1280 --height 720 --fps 30 [--flip-after 20]` (the flag switches to 1080p25 after 20 s to exercise the format-change path).

### Measuring latency

`GET /api/live/<id>` → `stats.latency` and **Settings → Stream configuration → Details** break the server's contribution down per stage, all measured on real frames (see [docs/OBSERVABILITY.md](docs/OBSERVABILITY.md#stage-latency-where-the-milliseconds-go)): `network` (camera clock → server, from RTCP sender reports), `decode`, `encode/<tier>`, `package/<tier>`, `e2e/<tier>` (ingress → part on disk). Reference numbers (RTX 3060, 1080p25): 1 / 40 / 2–5 / 0.4 / 4–7 ms. The player adds the LL-HLS hold-back (≈ 3 parts) on top; the desktop stats overlay and `vsp_player_live_latency_seconds` report the resulting glass-to-glass figure.

Known interop note: GStreamer's own `hlsdemux2` (≤ 1.28) rejects `EXT-X-PART` lines with the spec-mandated quoted `BYTERANGE` while a stream is live; it plays the finished recordings. hls.js, Safari and ExoPlayer are fine.

## Output layout

```
data/media/<video_id>/
├── master.m3u8                # EXT-X-STREAM-INF per video rendition + EXT-X-MEDIA audio group
├── thumbnail.jpg
├── v_source/ …                # live only: passthrough of the publisher's H.264
├── v_1080p/ init.mp4  seg_000001.m4s …  index.m3u8
├── v_720p/  …
└── a_128k/  init.mp4  seg_00001.m4s …  index.m3u8
```

While transcoding (or live), `index.m3u8` carries `#EXT-X-PART … BYTERANGE` entries for the most recent segments plus `#EXT-X-PART-INF` / `#EXT-X-SERVER-CONTROL` (`CAN-BLOCK-RELOAD=YES` for live); at completion it becomes `VOD` with `#EXT-X-ENDLIST`. Segments always start on a keyframe (`EXT-X-INDEPENDENT-SEGMENTS`); parts may not.

## Testing

Backend application logs include `[source_file.cpp:line]` after the thread ID, including
live pipeline events forwarded through the stream manager. For example:
`[2026-12-04 15:52:29.626] [warning] [3322165] [live_manager.cpp:420] [live Camera] disconnected ...`.
Debug/trace messages remain controlled by `--log-level`; source locations are included in Release builds too.

The C++ suites use **Boost.Test**, built from the existing Boost headers (no downloaded
framework or separate test library package). CTest runs the unit suites and a short,
CPU-only GStreamer integration suite. `build-backend.sh` runs all suites after building.

```bash
cmake -S backend -B backend/build -G Ninja -DBUILD_TESTING=ON
cmake --build backend/build -j 4
ctest --test-dir backend/build --output-on-failure
ctest --test-dir backend/build -L unit --output-on-failure
ctest --test-dir backend/build -L integration --output-on-failure
backend/build/vsp-core-tests --run_test=filenames_and_path_validation --log_level=test_suite
cd desktop && npm test && cd ..                # resource-summary rendering/placement regression tests
./scripts/make-test-clip.sh .testdata 30        # synthetic 1080p30 clip with audio (no external media)
./scripts/verify-hls.sh http://127.0.0.1:8080/media/<id>/master.m3u8 data/media/<id>   # hlsdemux2 playback + decode of every rendition
```

Coverage includes utilities, routing, models/database migrations and CRUD, live API validation,
AMF/RTMP chunks, MP4 parsing, CMAF segments/discontinuities, SSE fanout and blocking playlist
reload, metrics/tracing encodings, RTSP transport flags and resource sampling.
The integration suite generates its own H.264/AAC fixtures and exercises probing, thumbnails,
VOD transcoding, live passthrough and custom output, including probing the actual generated
fragments to check resolution/FPS. It requires the normal software GStreamer plugins installed
by the Ubuntu setup script, but no GPU, camera, media download or running server.

GPU tests use a **test-only** fake NVML library in isolated test processes to cover initialization
failure, no devices, unsupported/partial readings and device loss. Encoder tests remove hardware
factories from their own process registry to verify software fallback; installed plugins and
other processes are untouched. Do not put `build/test-libs` on the normal server's library path.
Use `-DBUILD_TESTING=OFF` to exclude test targets from a production build.

### Backend line coverage

Use GCC with its matching `gcov` and Python 3.9+ (standard library only):

```bash
cmake -S backend -B backend/build-coverage -G Ninja \
  -DCMAKE_BUILD_TYPE=Debug -DVSP_ENABLE_COVERAGE=ON -DBUILD_TESTING=ON
cmake --build backend/build-coverage -j 4
ctest --test-dir backend/build-coverage --output-on-failure
python3 scripts/coverage-backend.py backend/build-coverage
```

The report includes **all `vsp_core` production sources**, including unexecuted files, and writes
`backend/build-coverage/coverage-summary.json`. It excludes tests, dependency headers and the
CLI entry points. Coverage accumulates within a build directory; use a fresh directory for an
independent baseline. These tests are not exhaustive: socket-level HTTP/RTMP sessions, real
RTSP negotiation/reconnects and hardware-driver paths still need end-to-end testing.

`scripts/electron-cdp-check.mjs` / `electron-cdp-upload.mjs` / `electron-cdp-live.mjs` drive the running Electron app over CDP (`npm run dev -- -- --remote-debugging-port=9333`) to assert real playback: VOD, the upload → live preview → VOD flow, and RTMP live playback with latency readout. `scripts/publish-test-stream.sh` is a synthetic RTMP publisher.

## `vsp-probe` — media compatibility scanner

Scans files or whole directory trees and tells you which ones the platform can ingest, using the *same* GStreamer probe the server uses. Every file is probed in its own child process, so a crashing demuxer only fails that file instead of the scan.

```bash
backend/build/vsp-probe /path/to/archive                 # metadata probe (fast, I/O bound)
backend/build/vsp-probe -d /path/to/archive              # + decode the first 3 s of each file (catches broken essence)
backend/build/vsp-probe -p -d --json out.json --csv out.csv /path/to/archive   # only problems, with exports
backend/build/vsp-probe file1.mxf file2.mov              # individual files
```

| verdict | meaning |
|---------|---------|
| `supported` | transcodes as-is |
| `partial` | transcodes with caveats: no audio, interlaced source, >60 fps (capped), >8-bit (output is 8-bit H.264), extra audio/video tracks (first used) |
| `unsupported` | probe or decode failed — the reason is printed (missing decoder, demuxer crash, corrupt file, timeout) |
| `not-video` | audio-only essence (Avid/P2 `A01…` sidecars), raw camera frame sequences (`.ari`, `.dng`, `.dpx`…), stills |

The report ends with a per-codec and per-container tally and a ranked list of failure reasons. Exit status is 1 if anything is `unsupported`. Default parallelism is low (2–6) because probing is disk-seek bound; raise `-j` on SSDs.

### Broadcast/pro-format support

The full matrix of containers, video/audio codecs and how source properties are handled is in **[docs/SUPPORTED_FORMATS.md](docs/SUPPORTED_FORMATS.md)**.


Tested against a 129 GB broadcast test corpus (Avid, Panasonic P2, Sony XDCAM/XDCAM-EX, ARRI, Canon, GoPro, FCP exports — see [docs/editshare-compatibility-report.txt](docs/editshare-compatibility-report.txt)). **614 of 614 video files that probe also decode and transcode**: DNxHD, Apple ProRes, AVC-Intra 50/100 (Avid OP-Atom and P2), XDCAM-HD 422, IMX/D-10, DV/DVCPRO, MPEG-2, uncompressed 4:2:2, H.264 (GoPro/Canon/phones), MJPEG/animation.

Two platform fixes came out of that run and apply to the server as well as the probe:
- **`avdemux_mxf` is preferred over `mxfdemux`** (`src/media/gst_init.cpp`). GStreamer's own MXF demuxer rejects Avid OP-Atom files and aborts on Panasonic P2 index tables.
- **AVC-Intra caps fix-up** (`src/media/mxf_fixup.cpp`). libav's MXF demuxer advertises AVC-Intra as `stream-format=avc` with Annex-B SPS/PPS in `codec_data`, which `h264parse` refuses; a pad probe rewrites the caps to byte-stream and injects the SPS/PPS in-band.

Still unsupported in that corpus (71 files): Avid 2.8-era JFIF/15:1s MXF, Grass Valley `gfcam` AUDIO/ANC sidecars, a few Avid 10-bit uncompressed OP-Atom clips (`v210` essence key not recognised), Convergent Design 720p50 MOVs with an unknown FourCC, and `dvhp`/`dvhq` (DVCPRO HD in MOV) which has no GStreamer decoder.

## Project layout

```
backend/src/
  core/      config, logging, utils
  storage/   models + SQLite repository
  media/     gst_init · mxf_fixup · encoder_detect · probe (GstDiscoverer) · ladder · mp4_box (ISOBMFF) · cmaf_packager · transcoder · thumbnail
backend/tools/
  probe_main.cpp   vsp-probe compatibility scanner
  jobs/      worker pool running transcode jobs
  live/      live_manager (sessions, state machine, reconnect/grace, events, record-to-VOD) · live_pipeline (RTMP/RTSP source → passthrough + ABR → packagers, stage probes, watchdogs) · live_output (packagers shared across reconnects)
    rtmp/    amf0 · chunk (stream (de)mux) · session (handshake, commands, acks) · server (Asio acceptor)
  http/      Beast coroutine server · router · static file serving (Range) · SSE broker · playlist_registry (LL-HLS blocking reload) · API handlers
  observability/  metrics registry + Prometheus exposition · vsp_metrics (all families) · tracing (OTLP/JSON exporter) · system_stats (CPU from /proc, GPU via NVML)
desktop/src/
  main/      Electron main (window, dialogs)
  preload/   context bridge
  renderer/  React app: Library · UploadWizard · Live · Player · Jobs · Settings
scripts/     setup-ubuntu.sh · build-backend.sh · dev.sh · observability-up.sh · make-test-clip.sh · verify-hls.sh · publish-test-stream.sh · rtsp-test-camera.py · electron-cdp-*.mjs
deploy/observability/  docker-compose (Prometheus, Grafana, Tempo, otel-collector, Alertmanager, node_exporter) · dashboards generator · alert rules · GPU exporter
```

## Roadmap / known limitations (v1)

- No authentication beyond RTMP stream keys; no multi-tenancy; intended for a trusted network.
- `EXT-X-PRELOAD-HINT` and `CAN-SKIP-UNTIL` (delta playlists) are not implemented.
- RTMP and RTSP only: RTMPS/TLS, enhanced-RTMP (HEVC/AV1 in FLV), SRT and WHIP ingest are next. H.265 RTSP sources are transcoded (no HEVC passthrough tier yet). Split-essence audio sidecars are not merged.
- Uploads are single-request (not resumable); disk I/O is synchronous on the HTTP threads (io_uring via `asio::stream_file` is a natural next step).
- H.264 only; HEVC/AV1 ladders and DASH output are the next milestones.
- Interlaced sources are encoded as-is (no deinterlacer in the pipeline yet); >8-bit sources are converted to 8-bit.
