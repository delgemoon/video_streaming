import { useEffect, useState } from 'react'
import type { VspClient } from '../lib/api'
import type { LiveEvent, LiveSourceType, LiveStats, LiveStream, OutputVariant, Playable, SystemInfo, SystemSample } from '../lib/types'
import { fmtBitrate, fmtMs, fmtRelative } from '../lib/format'
import LiveMetrics from './LiveMetrics'

interface Props {
  client: VspClient
  system: SystemInfo | null
  streams: LiveStream[]
  stats: Map<string, LiveStats>
  events: Map<string, LiveEvent[]>
  systemStats: SystemSample | undefined
  onPlay: (p: Playable) => void
  onRefresh: () => void
}

export function liveToPlayable(s: LiveStream): Playable {
  return {
    id: s.current_video_id || s.id,
    live_stream_id: s.id,
    title: s.name,
    playback_url: s.playback_url,
    live: true,
    subtitle: `${s.width}×${s.height} · ${s.fps.toFixed(2)} fps · ${s.video_codec}${s.audio_codec ? ' · ' + s.audio_codec : ''}`,
    renditions: s.live_renditions
  }
}

const STATE_LABEL: Record<string, string> = {
  idle: 'idle',
  connecting: 'CONNECTING',
  live: 'LIVE',
  reconnecting: 'RECONNECTING',
  error: 'ERROR'
}

export default function Live({ client, system, streams, stats, events, systemStats, onPlay, onRefresh }: Props) {
  const [sourceType, setSourceType] = useState<LiveSourceType>('rtmp')
  const [name, setName] = useState('')
  const [url, setUrl] = useState('')
  const [transport, setTransport] = useState('tcp')
  const [latency, setLatency] = useState(200)
  const [record, setRecord] = useState(true)
  const [outputHeight, setOutputHeight] = useState(0)
  const [outputFps, setOutputFps] = useState(0)
  const [variants, setVariants] = useState<OutputVariant[]>([])
  const [busy, setBusy] = useState('')
  const [revealed, setRevealed] = useState<Set<string>>(new Set())
  const [expanded, setExpanded] = useState<Set<string>>(new Set())
  const [copied, setCopied] = useState('')
  const [pipelines, setPipelines] = useState<Map<string, string[]>>(new Map())
  const enabled = system?.live?.enabled !== false

  // fetch pipeline descriptions for expanded live streams
  useEffect(() => {
    for (const id of expanded) {
      const s = streams.find((x) => x.id === id)
      if (!s || s.status !== 'live') continue
      if (pipelines.has(id)) continue
      client.liveEvents(id).then((r) => setPipelines((m) => new Map(m).set(id, r.pipeline))).catch(() => {})
    }

  }, [expanded, streams, client, pipelines])
  useEffect(() => {
    // drop cached pipeline when a stream leaves the live state (it is rebuilt on reconnect)
    setPipelines((m) => {
      const n = new Map(m)
      for (const id of Array.from(n.keys())) {
        const s = streams.find((x) => x.id === id)
        if (!s || s.status !== 'live') n.delete(id)
      }
      return n.size === m.size ? m : n
    })
  }, [streams])

  const create = async () => {
    if (sourceType === 'rtsp' && (!Number.isInteger(latency) || latency < 0 || latency > 10000)) {
      alert('Jitter buffer must be between 0 and 10000 ms.')
      return
    }
    setBusy('create')
    try {
      await client.createLive({
        name: name.trim() || (sourceType === 'rtsp' ? 'RTSP camera' : 'Live stream'),
        record,
        source_type: sourceType,
        source_url: sourceType === 'rtsp' ? url.trim() : undefined,
        rtsp_transport: sourceType === 'rtsp' ? transport : undefined,
        rtsp_latency_ms: sourceType === 'rtsp' ? latency : undefined,
        output_height: outputHeight,
        output_fps: outputFps,
        output_variants: variants,
        enabled: true
      })
      setName('')
      setUrl('')
      onRefresh()
    } catch (e) {
      alert((e as Error).message)
    } finally {
      setBusy('')
    }
  }
  const act = async (id: string, fn: () => Promise<unknown>) => {
    setBusy(id)
    try {
      await fn()
    } catch (e) {
      alert((e as Error).message)
    } finally {
      setBusy('')
      onRefresh()
    }
  }
  const copy = async (text: string, tag: string) => {
    await navigator.clipboard.writeText(text)
    setCopied(tag)
    setTimeout(() => setCopied(''), 1200)
  }
  const toggle = (set: Set<string>, setter: (s: Set<string>) => void, id: string) => {
    const n = new Set(set)
    if (n.has(id)) n.delete(id)
    else n.add(id)
    setter(n)
  }

  return (
    <section>
      <header className="page-header">
        <h2>Stream configuration</h2>
        <button className="btn" onClick={onRefresh}>Refresh</button>
      </header>

      {!enabled && <div className="banner error">Live ingest is disabled on this server (started with <code>--no-rtmp</code>).</div>}

      <div className="panel">
        <h2>New source</h2>
        <div className="row gap wrap" style={{ marginBottom: 10 }}>
          <div className="seg">
            <button className={`seg-btn ${sourceType === 'rtmp' ? 'on' : ''}`} onClick={() => setSourceType('rtmp')}>RTMP push (OBS)</button>
            <button className={`seg-btn ${sourceType === 'rtsp' ? 'on' : ''}`} onClick={() => setSourceType('rtsp')}>RTSP pull (IP camera)</button>
          </div>
          <input placeholder="Name" value={name} onChange={(e) => setName(e.target.value)} style={{ flex: 1, minWidth: 180 }} />
          <label className="field inline check" style={{ margin: 0 }}>
            <input type="checkbox" checked={record} onChange={(e) => setRecord(e.target.checked)} />
            <span>Record to library</span>
          </label>
        </div>
        {sourceType === 'rtsp' && (
          <div className="row gap wrap" style={{ marginBottom: 10 }}>
            <input placeholder="rtsp://user:pass@camera-ip:554/stream1" value={url} onChange={(e) => setUrl(e.target.value)} style={{ flex: 2, minWidth: 320 }} className="mono" />
            <select className="select" value={transport} onChange={(e) => setTransport(e.target.value)}>
              <option value="auto">Auto (UDP, multicast, TCP)</option>
              <option value="tcp">TCP (interleaved)</option>
              <option value="udp">UDP</option>
              <option value="udp-mcast">UDP multicast</option>
              <option value="tcp+udp">UDP or TCP</option>
              <option value="udp+udp-mcast">UDP or multicast</option>
              <option value="tcp+udp-mcast">Multicast or TCP</option>
            </select>
            <label className="field inline" style={{ margin: 0 }}>
              <span>Jitter buffer</span>
              <input type="number" min={0} max={10000} step={50} value={latency} onChange={(e) => setLatency(Number(e.target.value))} style={{ width: 90 }} /> ms
            </label>
          </div>
        )}
        <VariantSettings variants={variants} onChange={setVariants} />
        {!variants.length && <OutputSettings height={outputHeight} fps={outputFps} onHeight={setOutputHeight} onFps={setOutputFps} />}
        <div className="row gap">
          <button className="btn primary" onClick={create} disabled={busy === 'create' || !enabled || (sourceType === 'rtsp' && !/^rtsps?:\/\//.test(url.trim()))}>
            {sourceType === 'rtsp' ? 'Add camera & start pulling' : 'Create stream key'}
          </button>
          {system?.live && (
            <span className="muted small">
              {sourceType === 'rtsp'
                ? `Auto-reconnects with exponential backoff (max ${system.live.reconnect_backoff_max_s ?? 30}s); stall timeout ${system.live.stall_timeout_s ?? 10}s. Lower jitter buffer = lower latency, less tolerance to network jitter.`
                : `RTMP on port ${system.live.rtmp_port}, app ${system.live.rtmp_app}. Publisher reconnects within ${system.live.rtmp_grace_s ?? 30}s continue the same stream. Keyframe interval ${system.live.segment_ms / 1000}s, zerolatency.`}
            </span>
          )}
        </div>
      </div>

      {streams.length === 0 && <div className="empty"><p>No live sources yet — add an RTSP camera or create an RTMP stream key above.</p></div>}

      <div className="live-list">
        {streams.map((s) => {
          const st = stats.get(s.id) ?? s.stats ?? undefined
          const ev = events.get(s.id) ?? []
          const active = s.status !== 'idle' && s.status !== 'error'
          const isLive = s.status === 'live'
          const canPlay = (isLive || s.status === 'reconnecting') && !!s.playback_url && s.live_renditions.length > 0
          const keyShown = revealed.has(s.id)
          const open = expanded.has(s.id)
          const lastErr = ev.filter((e) => e.level !== 'info').slice(-1)[0]
          const pipe = pipelines.get(s.id)
          return (
            <article key={s.id} className={`panel live-card state-${s.status}`}>
              <div className="row between">
                <div className="row gap">
                  <h3 style={{ margin: 0 }}>{s.name}</h3>
                  <span className={`state-tag ${s.status}`}>{STATE_LABEL[s.status] ?? s.status}</span>
                  <span className="badge">{s.source_type.toUpperCase()}</span>
                  {s.record && <span className="badge">records</span>}
                  {s.source_type === 'rtsp' && s.enabled && !active && <span className="badge">enabled</span>}
                </div>
                <div className="row gap">
                  {canPlay && <button className="btn small primary" onClick={() => onPlay(liveToPlayable(s))}>Watch</button>}
                  {s.source_type === 'rtsp' && !active && (
                    <button className="btn small primary" disabled={busy === s.id} onClick={() => act(s.id, () => client.startLive(s.id))}>Start</button>
                  )}
                  {active && <button className="btn small danger" disabled={busy === s.id} onClick={() => act(s.id, () => client.stopLive(s.id))}>Stop</button>}
                  {s.source_type === 'rtmp' && !active && <button className="btn small" disabled={busy === s.id} onClick={() => act(s.id, () => client.rotateLiveKey(s.id))}>Rotate key</button>}
                  {!active && <button className="btn small danger" disabled={busy === s.id}
                    onClick={() => confirm(`Delete "${s.name}"? Recordings are kept in the library.`) && act(s.id, () => client.deleteLive(s.id))}>Delete</button>}
                  <button className="btn small" onClick={() => toggle(expanded, setExpanded, s.id)}>{open ? 'Less' : 'Details'}</button>
                </div>
              </div>

              {s.source_type === 'rtmp' ? (
                <div className="ingest">
                  <div className="field inline"><span>Server</span>
                    <code className="mono">{s.ingest_server}</code>
                    <button className="link small" onClick={() => copy(s.ingest_server ?? '', s.id + 'srv')}>{copied === s.id + 'srv' ? 'copied' : 'copy'}</button>
                  </div>
                  <div className="field inline"><span>Stream key</span>
                    <code className="mono">{keyShown ? s.stream_key : '•'.repeat(24)}</code>
                    <button className="link small" onClick={() => toggle(revealed, setRevealed, s.id)}>{keyShown ? 'hide' : 'show'}</button>
                    <button className="link small" onClick={() => copy(s.stream_key, s.id + 'key')}>{copied === s.id + 'key' ? 'copied' : 'copy'}</button>
                  </div>
                </div>
              ) : (
                <div className="ingest">
                  <div className="field inline"><span>Camera</span>
                    <code className="mono small">{s.source_url_masked}</code>
                    <span className="muted small">{s.rtsp_transport.toUpperCase()} · {s.rtsp_latency_ms} ms buffer</span>
                  </div>
                </div>
              )}
              <StreamSettings key={`${s.id}:${s.output_height}:${s.output_fps}:${JSON.stringify(s.output_variants)}:${s.rtsp_transport}:${s.rtsp_latency_ms}:${s.record}:${s.name}`}
                stream={s} client={client} active={active} onRefresh={onRefresh} />

              {active && (
                <div className="live-summary mono small">
                  <span>{s.width ? `${s.width}×${s.height} @ ${s.fps.toFixed(2)} fps · ${s.video_codec}${s.audio_codec ? ` · ${s.audio_codec}` : ''}` : 'waiting for video…'}</span>
                  {st && <span>in: {st.input_fps.toFixed(1)} fps · {st.ingest_bps ? fmtBitrate(st.ingest_bps) : '—'}</span>}
                  {st?.latency?.['e2e/source'] && <span>ingest→published: {fmtMs(st.latency['e2e/source'].p50_s)}</span>}
                  {st && st.reconnects > 0 && <span className="warn-text">{st.reconnects} reconnect(s)</span>}
                  {s.status === 'reconnecting' && st && <span className="warn-text">attempt #{st.attempt} · {s.error}</span>}
                  {s.publisher && <span>from {s.publisher}</span>}
                </div>
              )}
              {isLive && s.live_renditions.length > 0 && (
                <div className="muted small">
                  renditions: {s.live_renditions.filter((r) => r.kind === 'video').map((r) => `${r.name} ${r.width}×${r.height} ${fmtBitrate(r.measured_bandwidth)}`).join(' · ')}
                  {s.live_renditions.some((r) => r.kind === 'audio') ? ' · AAC' : ''}
                </div>
              )}
              {!active && (
                <div className="muted small">
                  {s.sessions ? `${s.sessions} session${s.sessions > 1 ? 's' : ''} · last ended ${fmtRelative(s.ended_at)}${s.reconnects ? ` · ${s.reconnects} reconnects total` : ''}` : 'never connected'}
                  {s.error && <span className="error-text"> · {s.error}</span>}
                  {s.last_video_id && <> · <span className="ok-text">last recording in library</span></>}
                </div>
              )}
              {!open && lastErr && active && <div className="small warn-text">⚠ {lastErr.at.slice(11, 19)} {lastErr.message}</div>}

              {open && (
                <div className="live-details">
                  <LiveMetrics stats={active ? st : undefined} system={st?.system ?? systemStats} nominalFps={s.fps} width={s.width} height={s.height} codec={s.video_codec} />
                  {pipe && pipe.length > 0 && (
                    <details className="pipeline-box">
                      <summary>Pipeline ({pipe.length} chains)</summary>
                      <pre className="mono small">{pipe.join('\n')}</pre>
                    </details>
                  )}
                  <div className="event-log">
                    <div className="muted small" style={{ marginBottom: 4 }}>Events</div>
                    {ev.length === 0 && <div className="muted small">no events yet</div>}
                    {ev.slice(-40).reverse().map((e, i) => (
                      <div key={i} className={`ev ev-${e.level} mono small`}>
                        <span className="ev-time">{e.at.slice(11, 23)}</span>
                        <span className="ev-level">{e.level.toUpperCase()}</span>
                        <span>{e.message}</span>
                      </div>
                    ))}
                  </div>
                </div>
              )}
            </article>
          )
        })}
      </div>
    </section>
  )
}

function OutputSettings({ height, fps, onHeight, onFps, variant = false }: {
  height: number
  fps: number
  onHeight: (height: number) => void
  onFps: (fps: number) => void
  variant?: boolean
}) {
  const heights = [240, 360, 480, 720, 1080, 1440, 2160]
  const frameRates = [10, 15, 20, 24, 25, 30, 50, 60]
  return (
    <div className="row gap wrap stream-output-settings">
      <label className="field inline">
        <span>Output resolution</span>
        <select className="select" value={height} onChange={(e) => onHeight(Number(e.target.value))}>
          {!variant && <option value={0}>Automatic</option>}
          {height !== 0 && !heights.includes(height) && <option value={height}>{height}p</option>}
          {heights.map((h) => <option key={h} value={h}>{h}p</option>)}
        </select>
      </label>
      <label className="field inline">
        <span>Output FPS</span>
        <select className="select" value={fps} onChange={(e) => onFps(Number(e.target.value))}>
          {!variant && <option value={0}>Source FPS</option>}
          {fps !== 0 && !frameRates.includes(fps) && <option value={fps}>{fps} fps</option>}
          {frameRates.map((f) => <option key={f} value={f}>{f} fps</option>)}
        </select>
      </label>
      {!variant && <span className="muted small">A custom output is transcoded to one H.264 rendition; width follows the source aspect ratio.</span>}
    </div>
  )
}

export function VariantSettings({ variants, onChange }: {
  variants: OutputVariant[]
  onChange: (variants: OutputVariant[]) => void
}) {
  const [height, setHeight] = useState(360)
  const [fps, setFps] = useState(15)
  const duplicate = variants.some((v) => v.height === height && v.fps === fps)
  return (
    <details className="stream-settings">
      <summary>Fixed resolution / FPS combinations ({variants.length})</summary>
      <p className="muted small">Each pair runs its own H.264 encoder for viewer switching without restarting the source. Nonempty combinations override the single-output settings; removing all restores them. More pairs use more CPU/GPU and bandwidth.</p>
      <div className="row gap wrap">
        <button className="btn small" onClick={() => onChange([
          { height: 360, fps: 10 }, { height: 360, fps: 15 },
          { height: 720, fps: 15 }, { height: 720, fps: 30 }
        ])}>Use 360p/10, 360p/15, 720p/15, 720p/30 preset</button>
        {variants.map((v, i) => <span key={`${v.height}:${v.fps}`} className="row gap">
          {v.height}p / {v.fps} FPS
          <button className="btn small" aria-label={`Remove ${v.height}p ${v.fps} FPS`} onClick={() => onChange(variants.filter((_, index) => index !== i))}>Remove</button>
        </span>)}
      </div>
      <OutputSettings height={height} fps={fps} onHeight={setHeight} onFps={setFps} variant />
      <button className="btn small" disabled={duplicate} onClick={() => onChange([...variants, { height, fps }])}>Add combination</button>
    </details>
  )
}

export function StreamSettings({ stream, client, active, onRefresh }: {
  stream: LiveStream
  client: VspClient
  active: boolean
  onRefresh: () => void
}) {
  const [name, setName] = useState(stream.name)
  const [record, setRecord] = useState(stream.record)
  const [url, setUrl] = useState('')
  const [transport, setTransport] = useState(stream.rtsp_transport)
  const [latency, setLatency] = useState(stream.rtsp_latency_ms)
  const [height, setHeight] = useState(stream.output_height ?? 0)
  const [fps, setFps] = useState(stream.output_fps ?? 0)
  const [variants, setVariants] = useState(stream.output_variants ?? [])
  const [saving, setSaving] = useState(false)

  const save = async () => {
    if (!name.trim()) {
      alert('Enter a stream name.')
      return
    }
    if (!active && url && !/^rtsps?:\/\//.test(url.trim())) {
      alert('The source URL must start with rtsp:// or rtsps://.')
      return
    }
    if (!active && (!Number.isInteger(latency) || latency < 0 || latency > 10000)) {
      alert('Jitter buffer must be between 0 and 10000 ms.')
      return
    }
    setSaving(true)
    try {
      await client.updateLive(stream.id, active ? { name: name.trim() } : {
        name: name.trim(), record, output_height: height, output_fps: fps, output_variants: variants,
        ...(stream.source_type === 'rtsp' ? {
          ...(url.trim() ? { source_url: url.trim() } : {}),
          rtsp_transport: transport, rtsp_latency_ms: latency
        } : {})
      })
      setUrl('')
      onRefresh()
    } catch (e) {
      alert((e as Error).message)
    } finally {
      setSaving(false)
    }
  }

  return (
    <details className="stream-settings">
      <summary>Configure stream</summary>
      {active && <p className="muted small">You can rename the stream while running. Stop it before changing the RTSP URL or other settings.</p>}
        <div>
          <div className="row gap wrap">
            <label className="field inline"><span>Name</span><input value={name} onChange={(e) => setName(e.target.value)} /></label>
          </div>
          <fieldset disabled={active || saving} className="stream-settings-fields">
          <label className="field inline"><input type="checkbox" checked={record} onChange={(e) => setRecord(e.target.checked)} /><span>Record to library</span></label>
          {stream.source_type === 'rtsp' && <div className="row gap wrap">
            <label className="field"><span>Replace RTSP URL (leave blank to keep current)</span>
              <input value={url} onChange={(e) => setUrl(e.target.value)} placeholder="rtsp://camera/stream" />
            </label>
            <label className="field"><span>Transport</span>
              <select className="select" value={transport} onChange={(e) => setTransport(e.target.value)}>
                <option value="auto">Auto (UDP, multicast, TCP)</option>
                <option value="tcp">TCP</option><option value="udp">UDP</option>
                <option value="udp-mcast">UDP multicast</option><option value="tcp+udp">UDP or TCP</option>
                <option value="udp+tcp">UDP + TCP</option>
                <option value="udp+udp-mcast">UDP or multicast</option>
                <option value="tcp+udp-mcast">Multicast or TCP</option>
              </select>
            </label>
            <label className="field"><span>Jitter buffer (ms)</span>
              <input type="number" min={0} max={10000} value={latency} onChange={(e) => setLatency(Number(e.target.value))} />
            </label>
          </div>}
          <VariantSettings variants={variants} onChange={setVariants} />
          {!variants.length && <OutputSettings height={height} fps={fps} onHeight={setHeight} onFps={setFps} />}
          </fieldset>
          <button className="btn small primary" disabled={saving} onClick={save}>{active ? 'Save name' : 'Save settings'}</button>
        </div>
    </details>
  )
}
