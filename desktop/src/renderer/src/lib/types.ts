export type VideoStatus = 'created' | 'uploading' | 'uploaded' | 'queued' | 'processing' | 'ready' | 'failed'

export interface TranscodeOptions {
  trim_start_ms: number
  trim_end_ms: number
  renditions: string[]
  audio_bitrate_kbps: number
  keep_source: boolean
}

export interface Rendition {
  name: string
  kind: 'video' | 'audio'
  width: number
  height: number
  fps?: number
  bitrate_kbps: number
  measured_bandwidth: number
  measured_avg_bandwidth: number
  codecs: string
  path: string
}

export interface Video {
  id: string
  title: string
  description: string
  original_filename: string
  size_bytes: number
  status: VideoStatus
  duration_ms: number
  width: number
  height: number
  fps: number
  video_codec: string
  audio_codec: string
  options: TranscodeOptions
  renditions: Rendition[]
  has_thumbnail: boolean
  encoder_used: string
  error: string
  progress: number
  playback_url: string
  thumbnail_url: string
  created_at: string
  updated_at: string
  upload_url?: string
}

export interface Job {
  id: string
  video_id: string
  type: string
  status: 'queued' | 'running' | 'done' | 'failed' | 'cancelled'
  progress: number
  stage: string
  fps: number
  encoder: string
  error: string
  created_at: string
  started_at: string
  finished_at: string
}

export interface LadderStep {
  name: string
  height: number
  bitrate_kbps: number
}

export interface SystemInfo {
  version: string
  video_encoder: { id: string; element: string; hardware: boolean }
  audio_encoder: string
  candidates: { id: string; element: string; hardware: boolean; usable: boolean; note: string }[]
  segment_duration_ms: number
  part_duration_ms: number
  audio_bitrate_kbps: number
  ladder: LadderStep[]
  observability?: {
    metrics_path: string
    tracing: boolean
    otlp_endpoint: string
    otlp_endpoint_public?: string
  }
  live?: {
    enabled: boolean
    sources?: LiveSourceType[]
    reconnect_backoff_max_s?: number
    rtmp_grace_s?: number
    stall_timeout_s?: number
    rtmp_port: number
    rtmp_app: string
    segment_ms: number
    part_ms: number
    passthrough: boolean
    default_renditions: string[]
  }
}

export interface JobProgressEvent {
  job_id: string
  video_id: string
  progress: number
  fps: number
  position_ms: number
  playable: boolean
}

export type LiveStatus = 'idle' | 'connecting' | 'live' | 'reconnecting' | 'error'
export type LiveSourceType = 'rtmp' | 'rtsp'

export interface StageLatency {
  p50_s: number
  last_s: number
  samples: number
}

export interface GpuSample {
  index: number
  name: string
  utilization: number | null
  encoder: number | null
  decoder: number | null
  memory_used: number | null
  memory_total: number | null
  temperature_c: number | null
  encoder_sessions: number | null
}

export interface SystemSample {
  process_cpu_percent: number
  host_cpu_percent: number
  cores: number
  process_rss_bytes: number
  gpu_available: boolean
  gpus: GpuSample[]
  sampled_at: string
}

export interface LiveStats {
  stream_id: string
  state: LiveStatus
  source_type: LiveSourceType
  bytes_in: number
  video_frames: number
  encode_fps: number
  input_fps: number
  nominal_fps?: number
  output_fps?: Record<string, number>
  queued_bytes: number
  gop_s?: number
  dropped_tags?: number
  format_changes?: number
  width?: number
  height?: number
  decoder?: string
  seconds_to_first_frame?: number
  duration_s: number
  uptime_s: number
  connected_s: number
  reconnects: number
  disconnects: number
  attempt: number
  generation: number
  ingest_bps?: number
  /** keys: network, decode, encode/<rendition>, package/<rendition>, e2e/<rendition> */
  latency?: Record<string, StageLatency>
  system?: SystemSample
}

export interface LiveEvent {
  at: string
  level: 'info' | 'warn' | 'error'
  message: string
  stream_id?: string
}

export interface LiveStream {
  id: string
  name: string
  stream_key: string
  source_type: LiveSourceType
  source_url: string
  source_url_masked: string
  rtsp_transport: string
  rtsp_latency_ms: number
  output_height: number
  output_fps: number
  output_variants?: OutputVariant[]
  enabled: boolean
  reconnects: number
  status: LiveStatus
  record: boolean
  renditions: string[]
  current_video_id: string
  last_video_id: string
  publisher: string
  width: number
  height: number
  fps: number
  video_codec: string
  audio_codec: string
  live_renditions: Rendition[]
  playback_url: string
  started_at: string
  ended_at: string
  created_at: string
  updated_at: string
  sessions: number
  error: string
  ingest_url?: string
  ingest_server?: string
  active?: boolean
  stats?: LiveStats | null
}

export interface OutputVariant {
  height: number
  fps: number
}

/** Anything the Player can play: a VOD Video or a LiveStream. */
export interface Playable {
  id: string
  live_stream_id?: string
  title: string
  playback_url: string
  live: boolean
  subtitle?: string
  renditions: Rendition[]
  duration_ms?: number
  status?: string
  progress?: number
}
