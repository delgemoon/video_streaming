import { useEffect, useState } from 'react'
import type { VspClient } from '../lib/api'
import type { LiveStats, LiveStream, Playable, SystemSample } from '../lib/types'
import Player from './Player'
import { liveToPlayable } from './Live'
import SystemMetrics from './SystemMetrics'

interface Props {
  client: VspClient
  streams: LiveStream[]
  stats: Map<string, LiveStats>
  system: SystemSample | undefined
  otlpEndpoint?: string
  onPlay: (item: Playable) => void
  onRefresh: () => void
}

interface Selection {
  id: string
  title: string
}

export default function PlaybackGrid({ client, streams, stats, system, otlpEndpoint, onPlay, onRefresh }: Props) {
  const [selected, setSelected] = useState<Selection[]>([])
  const [choice, setChoice] = useState('')
  const [lastPlayable, setLastPlayable] = useState<Map<string, Playable>>(new Map())
  const [busy, setBusy] = useState<Set<string>>(new Set())

  const changeSource = async (stream: LiveStream, start: boolean) => {
    if (!start && !window.confirm(`Stop "${stream.name}"? This disconnects the source for all viewers and stops recording.`)) return
    setBusy((ids) => new Set(ids).add(stream.id))
    try {
      if (start) await client.startLive(stream.id)
      else await client.stopLive(stream.id)
    } catch (e) {
      window.alert((e as Error).message)
    } finally {
      setBusy((ids) => { const next = new Set(ids); next.delete(stream.id); return next })
      onRefresh()
    }
  }

  useEffect(() => {
    setLastPlayable((previous) => {
      const next = new Map<string, Playable>()
      for (const item of selected) {
        const stream = streams.find((s) => s.id === item.id)
        if (stream && (stream.status === 'live' || stream.status === 'reconnecting') && stream.playback_url && stream.live_renditions.length > 0) {
          next.set(item.id, liveToPlayable(stream))
        } else if (stream && (stream.status === 'connecting' || stream.status === 'reconnecting')) {
          const cached = previous.get(item.id)
          if (cached) next.set(item.id, cached)
        }
      }
      return next
    })
  }, [selected, streams])

  const available: Selection[] = streams
    .map((s) => ({ id: s.id, title: s.name }))
    .filter((item) => !selected.some((s) => s.id === item.id))
  const choiceItem = available.find((item) => item.id === choice)

  return (
    <section>
      <header className="page-header">
        <h1>Live</h1>
        {selected.length > 0 && <button className="btn" onClick={() => setSelected([])}>Remove all</button>}
      </header>
      <div className="panel live-resource-summary">
        <SystemMetrics system={system} />
      </div>
      <div className="panel grid-toolbar">
        <label htmlFor="grid-source">Add a live stream</label>
        <div className="row gap wrap">
          <select id="grid-source" className="select" value={choiceItem ? choice : ''} onChange={(e) => setChoice(e.target.value)}>
            <option value="">Select a live stream</option>
            {available.map((item) => (
              <option key={item.id} value={item.id}>
                {item.title}
              </option>
            ))}
          </select>
          <button className="btn primary" disabled={!choiceItem} onClick={() => {
            if (!choiceItem) return
            setSelected((items) => [...items, choiceItem])
            setChoice('')
          }}>Add to grid</button>
        </div>
        <div className="muted small">Streams start muted. Use each player’s controls to enable audio. Playback continues when you visit another view.</div>
      </div>
      {selected.length === 0 && <div className="empty"><p>Select streams above to monitor them together.</p></div>}
      <div className="playback-grid">
        {selected.map((item) => {
          const stream = streams.find((s) => s.id === item.id)
          const playableStream = stream && (stream.status === 'live' || stream.status === 'reconnecting') && stream.playback_url && stream.live_renditions.length > 0
          const previous = lastPlayable.get(item.id)
          const waitingForReconnect = stream && (stream.status === 'reconnecting' || stream.status === 'connecting') &&
            previous && (!stream.current_video_id || stream.current_video_id === previous.id)
          const playable = playableStream ? liveToPlayable(stream) : waitingForReconnect ? previous : undefined
          const remove = () => setSelected((items) => items.filter((s) => s.id !== item.id))
          const active = stream && stream.status !== 'idle' && stream.status !== 'error'
          const st = stream ? stats.get(stream.id) ?? stream.stats : undefined
          const fps = active ? st?.input_fps : undefined
          const resolution = active && stream?.width && stream.height ? `${stream.width}×${stream.height}` : '—'

          return (
            <article className="grid-tile" key={item.id}>
              {playable ? (
                <Player embedded client={client} item={playable}
                  onClose={remove} onOpen={() => onPlay(playable)} streamState={stream?.status} otlpEndpoint={otlpEndpoint} />
              ) : (
                <div className="panel grid-unavailable">
                  <div><strong>{stream?.name ?? item.title}</strong>
                    <p className="muted small">{stream ? `Stream ${stream.status}; waiting for playback.` : 'This stream is no longer available.'}</p>
                  </div>
                  <button className="btn" onClick={remove} aria-label={`Remove ${item.title} from grid`}>Remove</button>
                </div>
              )}
              {stream && <div className="grid-tile-footer">
                <span className="muted small" title="Source resolution and measured input frame rate">
                  Source: {resolution} · {fps !== undefined && Number.isFinite(fps) ? `${fps.toFixed(1)} fps` : '— fps'}
                </span>
                {active ? (
                  <button className="btn small danger" disabled={busy.has(stream.id)} onClick={() => void changeSource(stream, false)}>Stop</button>
                ) : stream.source_type === 'rtsp' ? (
                  <button className="btn small primary" disabled={busy.has(stream.id)} onClick={() => void changeSource(stream, true)}>Start</button>
                ) : <span className="muted small">Start the RTMP publisher</span>}
              </div>}
            </article>
          )
        })}
      </div>
    </section>
  )
}
