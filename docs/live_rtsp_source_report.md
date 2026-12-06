# Live RTSP source: architecture, deployment and operations

## 1. Scope and current support

VSP is an Ubuntu-focused C++23/GStreamer backend with an Electron/React desktop client.
The backend pulls RTSP cameras, also accepts RTMP publishers, and publishes fragmented
MP4/CMAF through **HLS and low-latency HLS (LL-HLS)**. The desktop is a client, not an
RTSP proxy or transcoder. A web client can use the same HTTP API and HLS output.

**DASH is not implemented.** There is no `.mpd` generator, DASH endpoint or DASH player
integration. CMAF fragments are a useful foundation for DASH, but fragments alone are
not a working DASH service. This report describes the current implementation and
separately identifies extension work; it does not claim a verified 32-stream capacity.

Relevant implementation:

- [Backend entry point](../backend/src/main.cpp), [configuration](../backend/src/core/config.hpp).
- [Live manager](../backend/src/live/live_manager.cpp), [pipeline](../backend/src/live/live_pipeline.cpp),
  [persistent output](../backend/src/live/live_output.cpp).
- [CMAF packager](../backend/src/media/cmaf_packager.cpp), [HTTP server](../backend/src/http/server.cpp),
  [live API](../backend/src/http/api.cpp).
- [Desktop application](../desktop/src/renderer/src/App.tsx),
  [stream configuration](../desktop/src/renderer/src/components/Live.tsx),
  [Live grid](../desktop/src/renderer/src/components/PlaybackGrid.tsx).
- [Database schema/repository](../backend/src/storage/database.cpp),
  [models](../backend/src/storage/models.hpp), [observability guide](OBSERVABILITY.md).

## 2. System architecture

```mermaid
flowchart LR
    Camera["Camera / RTSP server"] -->|RTSP control + RTP/RTCP| Source["GStreamer rtspsrc + depayloader"]
    Publisher["RTMP publisher"] -->|RTMP| RTMP["Asio RTMP server + appsrc/flvdemux"]
    Source --> Parsed["Parser + compressed video tee"]
    RTMP --> Parsed
    Parsed -->|H.264 / H.265 passthrough| Mux["Per-rendition mp4mux + appsink"]
    Parsed --> Decode["decodebin3 + raw video tee"]
    Decode --> Encode["Scale / optional videorate / H.264 encoder"]
    Encode --> Mux
    Source --> Audio["AAC passthrough or audio decode / AAC encode"]
    Audio --> Mux
    Mux --> Packager["CmafPackager owned by LiveOutput"]
    Packager --> Disk["CMAF fragments + HLS playlists"]
    Disk --> HTTP["Boost.Beast HTTP + range requests + blocking reload"]
    HTTP -->|HLS over HTTP| Player["Electron / web hls.js player"]
    UI["Settings + Live grid"] -->|HTTP API| Manager["LiveManager"]
    Manager --> Source
    Manager --> DB["SQLite: streams / videos / jobs"]
    Manager -->|SSE stats + events| UI
    Player -->|Player QoE| HTTP
    HTTP -->|/metrics| Prometheus["Prometheus + Alertmanager"]
    Prometheus --> Grafana["Grafana"]
    Manager -->|OTLP traces| Collector["OTel collector + Tempo"]
```

### Backend ownership and lifecycle

`LiveManager` owns one session per active registered stream. A session owns a `LiveOutput`,
a pipeline while connected, reconnect timers, recording ID and a bounded event history.
`LivePipeline` constructs the GStreamer graph and handles media/bus messages.
`LiveOutput` owns packagers **across pipeline reconnects**, so restarting a camera pipeline
does not reset its HLS sequence or recording directory.

Startup creates the encoder selection, database, VOD job workers, Asio executor, live
manager and listeners. RTSP autostart happens after listeners have bound successfully.
The current `rtmp_enabled` setting gates the **whole live manager**, including RTSP:
`--no-rtmp` is not an RTSP-only deployment option.

State transitions are `idle -> connecting -> live`; errors/stalls lead to `reconnecting`,
then `connecting/live` or `error` after a configured limit. A stream becomes `live`
when output initialization/master readiness is reported, not merely when TCP connects.

### Desktop and web playback

Settings contains stream registration, transport, jitter buffer, recording and output
controls. Live contains the selected-player grid, compact source FPS/resolution and
Start/Stop controls. Removing a tile is not stopping its source; stopping affects all
viewers and recording. Idle RTSP sources can be selected and started from the grid.

Each tile has its own hls.js instance and HTML video element, starts muted, enables
low-latency mode and caps adaptive quality to player size. Live playback uses a 6-second
maximum target buffer and 10-second back buffer, and honors the playlist's part hold-back.
Tiles can retain their playable session during reconnects. Playback errors appear below
the video instead of covering it.

The resource summary above the grid reports backend process CPU/RSS, host CPU/core count,
and readable GPU metrics. SSE carries `live.updated`, `live.stats`, `live.event` and
`system.stats`; resource/stat updates are approximately every two seconds. SSE disconnect
or a server switch clears the resource readings. Per-stream Details includes graph,
events and latency metrics.

A separate web application can consume `/api/live`, `/api/events` and the HLS URL with
hls.js/MSE, or native HLS where available. The container does **not** bundle a web UI or
Electron. Browser codec support still matters: source HEVC passthrough may not decode
on every browser, while the encoded tiers use H.264.

## 3. RTSP input and stream configuration

VSP is an **RTSP client/pull receiver**. Register an existing camera URL such as
`rtsp://camera.example:554/stream1`; there is no inbound RTSP listener in VSP.
`rtsps://` URLs are accepted; actual TLS/authentication/codec support depends on the
camera and installed GStreamer plugins.

RTSP negotiates SDP and transport; RTP carries media and RTCP supplies timing/control.
Only audio/video SDP streams are selected. ONVIF/application metadata is ignored.
One video and one audio track are used; additional tracks are ignored with a log message.

### Per-stream API parameters

| Parameter | Default at creation | Behavior |
|---|---|---|
| `source_type` | `rtmp` | Set `rtsp` explicitly for a camera pull. |
| `source_url` | empty | RTSP requires `rtsp://` or `rtsps://`; stored in SQLite. |
| `name` | generated if empty | Use unique stable names for distinguishable stream metric labels. |
| `rtsp_transport` | `tcp` | Allowed lower transports, listed below. |
| `rtsp_latency_ms` | `200` | Integer 0..10000; GStreamer jitter-buffer target, not a complete latency budget. |
| `output_height` | `0` | Automatic, or an even integer 144..2160; encoded width follows source aspect ratio. |
| `output_fps` | `0` | Source rate, or integer 1..60; explicit values add `videorate`. |
| `output_variants` | `[]` | Unique `{height, fps}` pairs: even height 144..2160, integer FPS 1..60. Nonempty overrides single-output settings and automatic tiers. |
| `renditions` | empty | Uses server `live_renditions`; applicable to automatic ABR output. |
| `record` | `true` | Keep session media and finalize a Video; false uses a sliding live window. |
| `enabled` | `true` for POST | Start pulling immediately and resume on server restart. |

The model's `enabled` member defaults false, but the create route defaults POST requests
to true. Set false when registering an offline camera or staging a configuration.
Changing source URL, transport, jitter, output height or output FPS while active returns
HTTP 409. Stop, wait until idle, PATCH, then start. This is not hot configuration.
Source-originated FPS changes are observed while running; resolution/codec changes
rebuild the pipeline with a discontinuity.

Allowed transport values:

- `tcp`: RTP/RTCP interleaved over RTSP TCP; useful through restrictive firewalls, but
  loss/retransmission can cause head-of-line delay.
- `udp`: UDP unicast; requires negotiated RTP/RTCP ports and a reachable return path.
- `udp-mcast`: UDP multicast; requires camera support and multicast network routing.
- `tcp+udp`, `udp+tcp`, `udp+udp-mcast`, `tcp+udp-mcast`: allowed sets.
- `auto`: UDP unicast + multicast + TCP.

GStreamer's negotiation order is UDP unicast, multicast, then TCP among allowed values.
`tcp+udp` is **not** TCP-first fallback. Defaults are not silently migrated to Auto.
VSP/GStreamer opens the negotiated UDP receiver ports; no separate VSP UDP server is needed.

### Register, inspect, change and stop

```bash
curl --fail-with-body -X POST http://127.0.0.1:8080/api/live \
  -H 'Content-Type: application/json' \
  -d '{"name":"Camera 01","source_type":"rtsp",
       "source_url":"rtsp://camera.example:554/stream1",
       "rtsp_transport":"auto","rtsp_latency_ms":200,
       "output_height":360,"output_fps":15,"record":false,"enabled":true}'

# Substitute the id returned above.
curl --fail-with-body http://127.0.0.1:8080/api/live/STREAM_ID
curl --fail-with-body http://127.0.0.1:8080/api/live/STREAM_ID/events
curl --fail-with-body -X POST http://127.0.0.1:8080/api/live/STREAM_ID/stop
# Wait for idle; source teardown/finalization is asynchronous.
curl --fail-with-body -X PATCH http://127.0.0.1:8080/api/live/STREAM_ID \
  -H 'Content-Type: application/json' \
  -d '{"rtsp_transport":"tcp","rtsp_latency_ms":100}'
curl --fail-with-body -X POST http://127.0.0.1:8080/api/live/STREAM_ID/start
```

### Server-wide live controls

These are JSON configuration keys, not all environment variables:

| Key | Code default | Meaning |
|---|---:|---|
| `live_segment_ms` / `live_part_ms` | 2000 / 500 | Segment and mux fragment/part cadence. |
| `live_window_segments` | 10 | Non-recording sliding window; recording retains session history. |
| `live_passthrough` | true | Retain compressed H.264/H.265 source when no custom output is requested. |
| `live_renditions` | 720p, 480p, 360p | Encode tiers below the source when passthrough is used. |
| `live_block_timeout_ms` | 3000 | Maximum blocking playlist wait. |
| `live_connect_timeout_s` | 20 | First-frame watchdog deadline. |
| `live_stall_timeout_s` | 10 | No-video watchdog after initial media. |
| `live_rtsp_timeout_s` | 10 | Network timeout supplied to `rtspsrc`. |
| `live_reconnect_max` | 0 | Unlimited consecutive retries; nonzero sets a limit. |
| `live_reconnect_backoff_max_s` | 30 | Retry delay cap; default progression 1, 2, 4, 8, 16, 30 seconds. |
| `http_threads` | 0 | Auto: max(2, hardware concurrency / 4). |
| `concurrent_jobs` | 0 | VOD workers: one for hardware encoders, two for software. Not a live-stream cap. |

Configuration precedence currently is defaults, CLI, JSON, then environment. JSON can
override CLI; environment wins. Part durations above their segment durations are clamped.
Use `VSP_DATA_DIR=/data` in containers so the mounted volume wins over config paths.

## 4. GStreamer media processing

`rtspsrc` enables RTCP and reference timestamp metadata, sets `drop-on-latency=true`,
uses the configured lower transports/jitter, and supplies TCP/UDP receive timeouts.
`ntp-sync` is false: reference timestamps support observation, not automatic clock alignment.

| RTP encoding | Depayloader / subsequent path |
|---|---|
| H264 / H265 | `rtph264depay` / `rtph265depay`, then codec parser. |
| MP4V-ES / JPEG | `rtpmp4vdepay` / `rtpjpegdepay`, decode and H.264 encode. |
| VP8 / VP9 | `rtpvp8depay` / `rtpvp9depay`, decode and H.264 encode. |
| MPEG4-GENERIC / MP4A-LATM | AAC depayloading, then `aacparse` and audio mux output. |
| PCMA / PCMU / OPUS / L16 / G726(-32) | Corresponding depayloader; non-AAC path decodes/converts to AAC. |
| MPA | `rtpmpadepay`; the current `audio/mpeg` classification follows the AAC-style branch. Do not treat this mapping as verified MP3 interoperability. |

These mappings are implemented, not a certification of every camera/codec profile.
Missing depayloaders and unsupported RTP encodings are logged/ignored; no-video watchdogs
surface sources that cannot produce usable output. Decoder/encoder plugins must be installed.

### Video and audio graph

```text
rtspsrc -> RTP depay -> queue -> h264parse/h265parse -> compressed tee
    +-> queue -> mp4mux -> appsink -> CmafPackager            [source passthrough]
    +-> queue -> decodebin3 -> videoconvert -> raw tee
          +-> queue -> videoscale -> [videorate] -> caps
              -> H.264 encoder -> h264parse -> mp4mux -> appsink -> CmafPackager

AAC -> queue -> aacparse -> mp4mux -> appsink -> audio CmafPackager
other supported audio -> decodebin3 -> audioconvert -> audioresample
                     -> 48 kHz stereo caps -> AAC encoder -> aacparse -> audio output
```

In automatic mode, passthrough avoids decoding/re-encoding the source rendition, **but
additional ABR tiers still require decoding and encoding**. Setting either custom output
height or FPS disables passthrough/ABR and creates one encoded H.264 video rendition.
Alternatively, nonempty `output_variants` creates all configured fixed pairs concurrently,
including multiple rates at one height. The Settings preset is 360p/10, 360p/15, 720p/15
and 720p/30. Paths such as `v_360p_10fps` are unique; each master entry carries its own
`FRAME-RATE`, also retained in rendition JSON for recordings. SQLite stores the pairs in
the additively migrated `output_variants_json` column; existing rows default to `[]`.
The decoder is shared across encoded tiers within a stream; each tier has its own encoder,
muxer and packager. Audio has a separate rendition rather than being duplicated per video tier.

Encoder selection test-runs hardware candidates and falls back to software (`x264enc`).
`decodebin3` chooses a decoder using installed plugins/ranks; the selected decoder is logged.
The existence of the `live_decode_hw` config field is not a guarantee of forced decoder choice.
The default container explicitly selects `x264` and ships software plugins, not a guaranteed
NVENC/NVDEC runtime. Hardware support needs compatible host devices/drivers and image plugins.

For explicit FPS, `videorate` drops/duplicates frames to the requested output rate.
The low-latency encoder GOP target is based on effective FPS times segment duration.
Each fixed branch has its own rate caps and FPS-adjusted GOP. Explicit settings may upscale
and duplicate frames; they do not add camera detail or motion. More pairs multiply encoding,
packaging and storage work (four pairs across 32 sources means 128 video encoders).

The live grid and full player select the already-running master levels using resolution
and FPS controls. Compatible companion choices are retained, otherwise the lowest available
companion is selected. Auto on either control resets both to unrestricted ABR, capped by
tile size in grid mode. Manual switching uses Hls.js immediate level switching rather than
restarting ingest; it can flush buffered video and briefly rebuffer. Aligned GOPs help but
do not guarantee instantaneous switching, particularly across hardware encoders or unusual
segment/FPS combinations. Changing the generated pair list still requires stopping the stream.
Passthrough does not change the camera GOP: long camera keyframe intervals can delay
independent segments and startup. Configure the camera GOP as well as VSP's output.

### HLS packaging and HTTP delivery

`mp4mux` fragments at the part cadence. `appsink` feeds bytes to VSP's own `CmafPackager`;
this is not a `gst-launch` subprocess, `hlssink` pipeline or external FFmpeg service.
The packager parses MP4 boxes, saves initialization and media fragments, groups parts
into keyframe-aligned segments, and atomically replaces playlists.

```text
/data/
  vsp.sqlite3
  uploads/
  media/<session-video-id>/
    master.m3u8
    v_source/ or v_<height>p/
      init.mp4, init_<generation>.mp4, seg_000001.m4s, ..., index.m3u8
    a_128k/
      init.mp4, seg_000001.m4s, ..., index.m3u8
```

The master advertises codec, resolution, bandwidth and frame rate. Rendition playlists
carry byte-range `EXT-X-PART` entries in segment files, initialization maps and LL-HLS
server-control/part information. HTTP supports range serving and `_HLS_msn`/`_HLS_part`
blocking reload through `PlaylistRegistry`; a coroutine waits for publication rather than
busy-polling. Completed recordings receive `EXT-X-ENDLIST`.

Reconnects create a new output generation, init map and HLS discontinuity, while retaining
packagers and monotonically progressing segment IDs. Resolution/codec changes rebuild;
FPS-only caps changes update nominal-rate telemetry without a full pipeline rebuild.
No promise is made that every camera's caps renegotiation behaves identically.

### DASH extension boundary

Adding DASH requires a tested MPD timeline/segment mapping, live availability/update policy,
codec/representation declarations and restart/Period handling, plus a DASH-capable web player
such as dash.js and protocol-specific tests. The existing CMAF output can be evaluated for
reuse; don't publish an MPD until independent segments, timing, byte ranges and reconnects
have been validated. DASH is not added by the Docker work in this change.

## 5. Concurrency, buffering and failure isolation

There are several independent concurrency mechanisms:

1. **Asio/Beast:** one `io_context` with an HTTP/RTMP executor pool. Connections, SSE,
   playlist waits and reconnect timers use asynchronous operations/coroutines, not one
   OS thread per HTTP viewer. Route handlers and filesystem work can still occupy an
   executor thread; asynchronous I/O does not make disk or SQLite free.
2. **Live sessions:** separate GStreamer pipelines per connected source and one bus-monitor
   thread per pipeline. GStreamer `queue` elements and decoder/encoder internals create
   further tasks/threads; there is no global live-stream admission scheduler.
3. **VOD jobs:** a separate condition-variable worker queue; `VSP_JOBS` controls these
   workers only, not RTSP pipeline concurrency.
4. **Shared state:** manager/pipeline mutexes protect session/control snapshots; counters
   use atomics. SQLite uses one mutex-serialized connection. SSE subscriber queues are
   bounded, so slow subscribers cannot accumulate unlimited events.

Queue time bounds are currently approximately 2 seconds at media ingress/decode, 1 second
per encode branch and 3 seconds before a muxer; appsinks have a 64-buffer bound.
These are capacity/backpressure limits, **not a summed latency guarantee**. RTSP jitter
uses `drop-on-latency`; other queues are not universally leaky, so a slow encoded branch
can backpressure the shared tee/source.

RTMP additionally drops whole tags once appsrc backlog exceeds 24 MiB, resuming at a
keyframe below 4 MiB. That tag-drop mechanism is **not** an RTSP overload policy.
RTSP overload diagnosis must use FPS, stage latency, CPU/disk measurements and watchdogs.

Bus errors/EOS, no-first-frame and no-video stalls are surfaced in logs/events and metrics.
RTSP retry timers use exponential backoff; successful reconnection resets the attempt.
RTMP uses a publisher-return grace period (30 seconds by default). Explicit stop disables
RTSP autostart; normal server shutdown preserves enabled pulls. Final fatal source failure
can disable a pull until the operator starts it again.

## 6. Database and durability

SQLite lives at `/data/vsp.sqlite3` in the container. It uses WAL, `synchronous=NORMAL`,
a 5-second busy timeout and a full-mutex connection plus repository mutex.
Hot segment serving does not query SQLite.

| Table | Primary key / relationships | Stored information |
|---|---|---|
| `live_streams` | `id`; unique `stream_key` | Source URL/type, transport/jitter, output FPS/height, enabled/record flags, state/error, counters, current/last video IDs, source metadata and rendition JSON. |
| `videos` | `id`; live recording uses the session video ID | Metadata, source path, status, options/rendition JSON, size/duration, thumbnails, timestamps. |
| `jobs` | `id`; logical `video_id` reference | Queue/running/final status, stage/progress, encoder/FPS/error and timestamps. |

Indexes cover video creation, job creation and job-to-video lookup. The live key has a
unique constraint. Relationships to video IDs are logical: the schema does **not**
declare SQL foreign keys. RTSP/output fields are added during startup migration for
older databases; migration/reopen persistence has regression tests.

Runtime pipelines/timers and event histories are in memory, not SQL. The per-stream event
history is bounded to 200 and is not a durable audit log. Metrics/traces live in the
observability services; media bytes live on disk, not in SQLite BLOBs.

Persist the complete `/data` volume, including media and SQLite/WAL state. `docker compose
down` retains it; `down --volumes` destroys it and must not be used for a normal update.
For backup, use SQLite's online backup mechanism or stop the backend before copying the
database and media consistently. Do not copy only an active main DB file and omit its WAL.
`NORMAL`/atomic rename are not a guarantee against loss of recent writes on power failure.
Recording without a retention policy grows disk usage indefinitely.

Camera URLs can contain credentials. The current database and detail API retain the raw
URL; a masked field and masked pipeline descriptions are provided for display. Restrict
access to API, volumes, backups and debug logs. This deployment is for a trusted network;
it does not add authentication, TLS termination or multi-tenant authorization.

## 7. Observability and what latency actually means

Application logs include timestamp, severity, thread and `[filename:line]`. Original
pipeline event source locations survive the asynchronous manager handoff. Increase
`VSP_LOG_LEVEL` to debug only while investigating; GStreamer `GST_DEBUG` is separate.

| Measurement | Meaning / limitation |
|---|---|
| `vsp_live_input_fps` / `vsp_live_nominal_fps` | Counted arrivals versus SDP/caps rate; nominal 0 means unknown, not necessarily stalled. |
| `vsp_live_output_fps{stream,rendition}` | Per-rendition measured output frames; use this to evaluate encoding throughput. |
| `vsp_live_encode_fps` | Legacy name currently populated from input frame counts; not independent encoder output FPS. |
| `network` stage | RTCP-reference source clock to downstream ingress. Requires usable reference metadata and synchronized clocks; includes upstream buffering before that probe, not pure socket transit. |
| `decode` stage | Parsed input PTS matched to decoded raw frame; includes intervening queue/reorder time. |
| `encode` stage | Decoded-wall reference meta to mux input; includes scaling/rate/encoder/queue time. Missing meta means no valid sample. |
| `package` stage | Latest mux-input stamp to part publication; not residence time of every frame in a fragment. |
| `e2e` / part latency | Latest recorded ingress stamp to part publication on the server; **not camera-to-screen**. |
| Player live latency | hls.js playback distance from its computed live edge; not a synchronized capture-to-display clock. |

Missing stages cannot be treated as zero-cost processing. The server's stage p50s,
latest-stamp measurements and player live-edge latency are not safely additive as a
single glass-to-glass result. For real camera-to-screen latency use a synchronized
source time overlay or timestamped marker and record the display with an external clock.

Prometheus scrapes `/metrics` every five seconds in the provided stack. Grafana covers
live, HTTP, jobs, player, overview and host resources. Alertmanager evaluates
[the existing rules](../deploy/observability/prometheus/alerts.yml), including reconnect,
stall, FPS, stage latency, disk and host resource alerts. Legacy encode/backlog alerts
have the limitations above; a quiet RTSP backlog metric is not proof of no RTSP pressure.

CPU/RSS comes from `/proc`. Process CPU 100% is one core and can exceed 100%.
In a container, core/host CPU readings may describe the host rather than assigned cgroup
quotas; also inspect `docker stats`/cgroup throttling. NVML is loaded dynamically:
absent/unreadable devices produce `gpu_available=false, gpus=[]`; unsupported fields on
readable devices are null and omitted from GPU gauge series/UI. Valid zero is retained.

OTLP/HTTP traces go to the collector/Tempo only when enabled. The Electron endpoint must
be reachable from the desktop machine, which may differ from the backend's collector URL.
Optional exporters remain useful but are not required for ingest or playback.

Useful PromQL for a controlled test:

```promql
vsp_live_input_fps
vsp_live_output_fps
vsp_live_state{state="live"}
sum by (stream, result) (increase(vsp_live_reconnects_total[10m]))
histogram_quantile(0.95, sum by (le, stream, stage, rendition)
  (rate(vsp_live_stage_latency_seconds_bucket[5m])))
vsp_system_cpu_percent{scope="process"}
process_resident_memory_bytes
rate(vsp_media_bytes_total[1m]) * 8
```

## 8. Validation evidence and measured results

### Previously observed native results

These are observations from development, not guarantees for the new image or a 32-camera system:

- All 18 CTest entries passed, including CPU-only software media tests. Five desktop
  rendering tests, TypeScript/build and browser resource-panel checks passed.
- GCC/gcov measured 3215/5589 backend-core executable lines (57.5%) in the prior native
  coverage build. Examples: live output 100%, CMAF packager 94.9%, database 89.6%,
  transcoder 77.5%, live pipeline 65.1%. Socket sessions and real-driver paths remain gaps.
- Software integration tests probed generated fragments to verify 320x240 source
  passthrough and a 192x144 / 15 FPS custom output, with separate AAC output.
- Earlier manual tests observed 426x240 / 15 FPS output and FPS-only 10 FPS output,
  transport negotiation against UDP-only/TCP-only RTSP sources, and source restart/
  format-change handling. These manual scenarios are not all automated CI tests.
- Prior reference-host telemetry in [OBSERVABILITY.md](OBSERVABILITY.md) describes an
  RTX 3060/1080p25 source: decode approximately 35-42 ms, encode 2-5 ms, package about
  0.4 ms. Those stage observations are not a complete camera-to-screen measurement,
  not from this container, and not a 32-stream load benchmark.

The Docker build runs the current CTest suites using Ubuntu 24.04's software plugins.
The publishing workflow also starts the final non-root/read-only image and checks health,
system stats and database creation before publishing. A healthy API does not certify that
all cameras are connected: stream states and advancing playlists must be checked separately.

### Fixed-pair validation performed on 2026-12-05

Native GStreamer 1.28.2 validation passed all 18 CTest entries and eight desktop tests,
plus TypeScript and desktop production builds. CPU media tests encode all four preset
pairs, decode two independently started segments per pair, check dimensions and actual
PTS cadence, and compare cross-variant starts within 34 ms at a 1-second segment cadence.
Storage tests cover the new column migration/reopen and retained rendition FPS; API tests
reject malformed and duplicate pairs without mutation and verify clearing the list.

An isolated video-only VLC UDP RTSP pull produced measured rates of approximately
9.986, 14.979, 14.979 and 29.957 FPS. Browser grid switches observed approximately
0.40 seconds to 360p/10 and 1.73 seconds to 720p/30 (including two selector actions);
the full player requested 720p/15 and reset both selectors on Auto. Video dimensions
changed, while recording ID, session count, reconnect count and pipeline generation
remained unchanged during switching. Active pair reconfiguration returned HTTP 409.
These are local observations, not switching-time guarantees: transient stalls and
playlist retries occurred. The initial AAC fixture hit a browser audio decoder error,
so browser switching was isolated to video; automated CPU tests still cover separate AAC.
TCP negotiation with this VLC fixture failed; Windows, hardware-encoder alignment and
32-camera capacity were not revalidated for this feature.

### Container validation performed on 2026-12-05

The local image built successfully with **GCC 13.3, Boost 1.83 and GStreamer 1.24.2**;
all **18/18 CTest entries passed**. One test initially relied on discoverer's FPS metadata
for a fragmented file, which this GStreamer version reported as unknown. The test now
decodes the fragment and checks strictly increasing frame PTS/cadence, preserving the
actual FPS requirement instead of accepting an unknown/default rate.

The final image is approximately 252 MiB uncompressed, runs as `10001:10001`, and has
no compiler, source/build directory or test NVML library. Linked runtime libraries resolve.
Root Compose was tested with host networking, read-only root, tmpfs, dropped capabilities
and a fresh named data volume on isolated HTTP/RTMP ports 18087/19357.

A host-generated 640x360 / 15 FPS H.264+AAC RTSP source served two concurrent pulls,
one TCP and one UDP. This uses **one shared synthetic source**, not independent cameras,
and is a functional smoke test, not sustained load evidence. With 100 ms configured jitter:

| Pull / configured output | Observed input FPS | Observed output FPS | Decode p50 | Encode p50 | Package p50 | Server latest-ingress-to-part p50 |
|---|---:|---:|---:|---:|---:|---:|
| TCP / 426x240 at 10 FPS | 14.977 | 9.985 | 1.034 ms | 69.060 ms | 0.364 ms | 3.900 ms |
| UDP / 640x360 at 15 FPS | 14.978 | 14.978 | 0.888 ms | 69.174 ms | 0.377 ms | 3.775 ms |

These are short-window snapshots after warmup, not p95s or maximums. The different
timestamp bases/recency explain why the "e2e" numbers are smaller than encode latency;
do not add them or interpret them as camera-to-screen delay. Registration-to-observed-live
was about 1.0 second with one-second polling. One resource snapshot while both streams
were active was 24.0% process CPU (0.24 of one core), 90.8 MiB RSS, and no available GPU.
Source-generation CPU was outside the container and is not included.

Checks performed against the final runtime:

- Health and resource APIs, absent-GPU behavior and Prometheus live FPS series.
- Advancing LL-HLS playlists/parts and HTTP 206 byte-range responses.
- Downloaded initialization + complete fragments, probed as **426x240/10 FPS** and
  **640x360/15 FPS**, and decoded inside the runtime image with exact raw dimension caps.
  The video-only fragment probe reports "partial/no audio" correctly: AAC is separate.
- Compose down/up retained SQLite stream settings and finished recordings, with
  `ENDLIST`; enabled RTSP streams autostarted with new session recording IDs.
- Stopping/restarting only the test camera put both pulls into `reconnecting`, then
  `live`; same session recording IDs were retained while reconnect counters,
  generation numbers, HLS discontinuities and init maps advanced.
- Both Compose files, GitHub Actions/actionlint, and Prometheus config/all 24 alert
  rules validated. The GitHub-hosted job and Docker Hub publication were not executed.

### Repeatable RTSP verification

On a host with Python GI/GstRtspServer and the test-camera plugins available:

```bash
python3 scripts/rtsp-test-camera.py --port 18554 --path /cam \
  --width 640 --height 360 --fps 15 --kbps 800 --keyint-s 2
```

Register `rtsp://127.0.0.1:18554/cam` using the API example and a 360p/15 FPS output.
Root Compose uses host networking, so loopback means the Ubuntu host, not a bridge
container. Wait for `status=live`, fetch the returned `playback_url`, check advancing
rendition playlists, and use the desktop or
[verify-hls.sh](../scripts/verify-hls.sh) to decode output. Inspect actual init+fragment
media with `vsp-probe`, not only the master's declared FPS/resolution.

Then stop/restart the **test camera you launched**, confirm reconnect counters and a new
discontinuity/init generation, and test `--inplace-flip-after` / `--flip-after` separately.
Capture system, stream, player and disk metrics before/during/after each scenario.
Do not kill an existing user's camera or publisher to run a test.

For VLC, a previously stable repeating-file test used:

```bash
cvlc -vvv chair.mp4 --input-repeat=10000 --sout-keep \
  --sout '#rtp{sdp=rtsp://localhost:8555/cam1}'
```

This is finite and source-specific. Plain short-file `--loop` caused session-boundary
disconnects/stalls in previous tests; neither transport changes nor larger jitter alone
fix a publisher that ends/stops delivering media.

## 9. Ubuntu container deployment and Docker Hub automation

The [root Dockerfile](../Dockerfile) builds C++/Boost.Test in a separate Ubuntu 24.04
stage, runs all CTest suites, and copies only installed server/probe binaries into the
runtime stage. Software GStreamer plugins, CA certificates and curl remain in runtime;
compilers, source, tests and fake NVML libraries do not. The image uses UID/GID 10001,
`/data` persistence, a healthcheck and `x264`/one VOD worker defaults.

```bash
# Source build and run on Ubuntu/Linux:
docker compose up --detach --build backend
docker compose ps
docker compose logs --follow backend
curl --fail http://127.0.0.1:8080/api/health

# Once an image has been published to Docker Hub:
docker compose pull backend
docker compose up --detach --no-build backend

# Stop without deleting recordings/SQLite:
docker compose down
```

Host networking is intentional for RTSP UDP/multicast, and means 8080/1935 bind on the
host without Docker `ports` mappings. Do not run a native backend on the same ports.
The defaults bind all interfaces: use a firewall/trusted LAN; `VSP_HOST=127.0.0.1`
limits HTTP, but the RTMP listener's bind address is the JSON `rtmp_host` setting.
The root deployment is Linux-specific, not a tested Docker Desktop configuration.

Use `VSP_PORT`, `VSP_RTMP_PORT`, `VSP_LOG_LEVEL`, `VSP_JOBS`, `VSP_ENCODER` and
`VSP_CONFIG_FILE` to override the Compose defaults. For other controls, copy
`backend/config.example.json` to a private file and set `VSP_CONFIG_FILE` to that path.
The configuration mount is read-only; `/data` is writable, the root filesystem is
read-only, `/tmp` is bounded tmpfs, capabilities are dropped and log files rotate.
Fresh named volumes inherit the image's `/data` ownership. Existing/bind-mounted data
must be writable by UID/GID 10001; never recursively chown unrelated host directories.
The Docker healthcheck uses `VSP_PORT`; if replacing CMD with `--port`, set that env to match.

The existing observability stack works with the root backend's host networking:

```bash
docker compose -f deploy/observability/docker-compose.yml up --detach
VSP_OTLP_ENDPOINT=http://127.0.0.1:4318/v1/traces \
  docker compose up --detach backend
```

Prometheus already targets `host.docker.internal:8080`; update that target if changing
the backend port. Set `VSP_OTLP_ENDPOINT_PUBLIC` to a collector URL reachable from remote
desktop clients. No mandatory tracing collector dependency is introduced.

The [GitHub Actions workflow](../.github/workflows/backend-docker.yml) builds/tests
on backend-related PRs and main pushes, version tags (`v*`) and manual dispatch.
PRs do not log in or publish. Main publishes `latest` and a commit tag; version tags
publish the exact Git tag and a commit tag, without replacing main's `latest`.
It currently targets the GitHub Ubuntu runner's Linux/amd64 platform.

The separate [desktop workflow](../.github/workflows/desktop.yml) uses the npm lockfile
and Node.js 22, runs desktop tests/typechecking on Ubuntu 24.04 and Windows Server 2022,
and packages Linux x64 AppImage/Debian installers and a Windows x64 NSIS `.exe` installer
on desktop-related PRs/main pushes, version tags and manual dispatch. Packages
are uploaded as Actions artifacts for 14 days, not automatically attached to a GitHub
Release. Windows installers are unsigned and may trigger SmartScreen warnings.
The desktop stays separate from the Ubuntu backend Docker image.

Configure GitHub repository **Actions secrets**:

- `DOCKERHUB_USERNAME`: a Docker Hub account authorized to push to
  `delgemoon/video-streaming-backend`.
- `DOCKERHUB_TOKEN`: a Docker Hub access token with write permission to that repository.

Create/authorize the Docker Hub repository and merge/push the workflow when ready.
Never put a token in YAML, an image layer or a committed `.env`. This change creates
the automation; it does not configure secrets, commit/push source or publish an image
without a separate user request. For reproducible deployment, select the published
commit tag/digest instead of relying on a mutable `latest`.

GPU deployment is a separate validated configuration: NVIDIA needs Container Toolkit,
matching driver libraries and usable GStreamer NVENC/NVDEC plugins; VA-API needs device
mapping and appropriate media drivers. No `privileged` mode or mandatory GPU reservation
is added. CPU-only startup and absent-GPU telemetry must remain working.

## 10. Operating and scaling toward 32 streams

### Jitter, bottleneck and failure runbook

| Symptom | Investigate | First controlled change |
|---|---|---|
| No supported RTSP stream | Camera transport, SDP codecs, missing depay/decoder plugins and source logs. | Test Auto/UDP for a UDP-only source; install a known required plugin. |
| TCP stalls despite connectivity | Packet loss, retransmission/head-of-line delay, camera delivery. | Compare UDP on a reachable LAN; do not assume jitter fixes a dead source. |
| UDP corruption/late packets | RTP/RTCP return path, loss, burst jitter, multicast routing. | Increase jitter incrementally (e.g. 100 -> 200 -> 400 ms) and measure output. |
| High decode latency | Queue/reordering, decoder choice, CPU saturation. | Verify logged decoder, reduce source load or validate hardware decode. |
| Low output FPS / rising encode latency | Per-tier output FPS, GPU encode sessions, CPU throttling. | Lower output FPS/height, remove ABR tiers, reduce competing VOD work. |
| High package/write latency | Disk latency/free space, recording amplification, filesystem. | Use adequate local SSD/storage and establish retention; inspect real I/O latency. |
| Good server stages, slow viewers | Player hold-back, network egress, decoder/UI load. | Check player QoE and browser frame drops; use lower grid renditions. |
| Repeated source restarts | Source clip boundaries, network resets, timeouts, caps changes. | Correlate source and `[file:line]` backend events; reproduce with a stable test source. |

Source config changes require stop/PATCH/start. Queue limits, extra RTSP socket controls,
leaky policies or hot jitter changes currently require code/config-surface work and tests;
they are not already exposed switches. Avoid blind timeout increases that merely delay detection.

### Capacity model

32 streams is a target to test, not an implemented capacity guarantee. For an initial
monitoring workload prefer a camera substream or one explicit 360p/15 FPS output,
`record=false`, then increase quality only where needed.

- 32 sources at 6 Mbit/s need about **192 Mbit/s ingress**, before protocol overhead.
- One 2 Mbit/s output viewed once per stream needs about **64 Mbit/s egress**.
  Multiple viewers and ABR audio/output change the total.
- Recording 192 Mbit/s of retained output consumes about **86.4 GB/hour**, or
  **2.07 TB/day**, before extra renditions/audio/filesystem overhead.
  Use sum of retained output bitrates, not camera bitrate alone.
- 32x1080p30 decode is about **1.99 billion source pixels/second** before scale/encode.
- A one-tier custom configuration implies 32 simultaneous video encoders; three
  encoded ABR tiers can imply 96, plus passthrough mux/audio work. Check actual hardware
  session/throughput limits rather than assuming NVENC availability means unlimited scale.
- A 32-tile desktop must also decode/render 32 players; server capacity alone does not
  establish end-user smoothness. Measure client CPU/GPU/frame drops with the actual grid.

### Staged acceptance test

Test 1, 4, 8, 16, then 32 **independent sources** with fixed codec, bitrate, GOP,
resolution/FPS and output policy. Record host CPU/GPU, driver/plugin versions, cgroup
limits, storage, network and exact commit/image digest. A single shared synthetic source
can hide source-server and network bottlenecks; label that limitation if used.

Suggested starting acceptance criteria (targets, not existing results):

1. Sustain requested output FPS within 5% over a one-hour steady-state run, per stream.
2. No unexplained stalls/reconnects/dropped output, OOMs or non-advancing playlists.
3. Keep CPU/GPU/storage/network headroom (initial target at least 20%); no sustained
   cgroup throttling. Choose per-stage p95 and player-latency budgets before the run.
4. Evaluate player rebuffering/dropped frames and external camera-to-screen latency,
   not just server p50s. Repeat with recording and real viewer fanout where required.
5. Exercise camera loss/recovery, format change, backend restart, a slow client and
   storage pressure in isolated test infrastructure; verify other sources remain usable.

Capture a results table for every step: source count, input/output FPS distribution,
stage p50/p95, reconnects, CPU/RSS/GPU, disk write rate/latency, network, active viewers,
player latency/frame drops and test duration. Do not infer success at 32 from tests at 1.

If a single node fails the targets, first reduce avoidable decode/encode work and increase
adequate hardware/storage. Then shard stream ownership across backend instances, each with
its **own SQLite database and media directory**, stable routing and explicit source ownership.
Do not point multiple writers at the same volume/database/recording paths or duplicate
camera pulls unintentionally. Multi-node admission control, ownership/failover, shared
catalogue and CDN/object-storage publishing are future engineering, not current features.

### Remaining work

No DASH implementation, multi-node scheduler, automated 32-camera benchmark, GPU-container
certification, public authentication gateway or retention service is included. The smallest
next step is a reproducible staged load run against the actual cameras/hardware; use its
results to select the bottleneck fix instead of adding infrastructure speculatively.
