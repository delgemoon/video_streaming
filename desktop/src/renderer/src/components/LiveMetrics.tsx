import type { LiveStats, StageLatency, SystemSample } from '../lib/types'
import { fmtBitrate, fmtBytes, fmtDuration, fmtMs } from '../lib/format'
import SystemMetrics from './SystemMetrics'

interface Props {
  stats: LiveStats | undefined
  system: SystemSample | undefined
  nominalFps: number
  width: number
  height: number
  codec: string
}

/** fps / resolution / per-stage latency / CPU / GPU panel for one live stream. */
export default function LiveMetrics({ stats, system, nominalFps, width, height, codec }: Props) {
  const lat = stats?.latency ?? {}
  const renditions = Array.from(
    new Set(Object.keys(lat).filter((k) => k.includes('/')).map((k) => k.split('/')[1]))
  ).sort((a, b) => (a === 'source' ? -1 : b === 'source' ? 1 : a === 'audio' ? 1 : b === 'audio' ? -1 : b.localeCompare(a)))
  const stage = (name: string): StageLatency | undefined => lat[name]
  const fpsDrift = stats && nominalFps > 0 ? stats.input_fps / nominalFps : 1
  const fpsClass = !stats ? '' : fpsDrift < 0.9 ? 'bad' : fpsDrift < 0.97 ? 'warn' : 'ok'

  return (
    <div className="live-metrics">
      <div className="lm-grid">
        <Metric label="Input fps" value={stats ? stats.input_fps.toFixed(1) : '—'} sub={nominalFps ? `nominal ${nominalFps.toFixed(2)}` : ''} cls={fpsClass} />
        <Metric label="Resolution" value={width ? `${width}×${height}` : '—'} sub={codec} />
        <Metric label="GOP" value={stats?.gop_s ? `${stats.gop_s.toFixed(2)} s` : '—'} sub="keyframe interval" />
        <Metric label="Ingest" value={stats?.ingest_bps ? fmtBitrate(stats.ingest_bps) : '—'} sub={stats ? fmtBytes(stats.bytes_in) : ''} />
        <Metric label="Network" value={fmtMs(stage('network')?.p50_s)} sub="camera → server (RTCP)" />
        <Metric label="Decode" value={fmtMs(stage('decode')?.p50_s)} sub={stats?.decoder || ''} />
        <Metric label="Reconnects" value={stats ? String(stats.reconnects) : '—'} sub={stats?.attempt ? `attempt #${stats.attempt}` : stats ? `${stats.disconnects} disconnect(s)` : ''} cls={stats?.attempt ? 'warn' : ''} />
        <Metric label="Uptime" value={stats ? fmtDuration(stats.connected_s * 1000) : '—'} sub={stats ? `session ${fmtDuration(stats.uptime_s * 1000)} · gen ${stats.generation}` : ''} />
      </div>

      {renditions.length > 0 && (
        <table className="table compact lm-table">
          <thead>
            <tr><th>Rendition</th><th>Out fps</th><th>Encode</th><th>Package</th><th>Ingest→published</th></tr>
          </thead>
          <tbody>
            {renditions.map((r) => (
              <tr key={r}>
                <td className="mono">{r}</td>
                <td>{stats?.output_fps?.[r] !== undefined ? stats.output_fps[r].toFixed(1) : r === 'audio' ? '' : '—'}</td>
                <td>{r === 'source' ? <span className="muted">passthrough</span> : fmtMs(stage(`encode/${r}`)?.p50_s)}</td>
                <td>{fmtMs(stage(`package/${r}`)?.p50_s)}</td>
                <td><b>{fmtMs(stage(`e2e/${r}`)?.p50_s)}</b></td>
              </tr>
            ))}
          </tbody>
        </table>
      )}

      <SystemMetrics system={system} />
    </div>
  )
}

function Metric({ label, value, sub, cls }: { label: string; value: string; sub?: string; cls?: string }) {
  return (
    <div className={`lm-metric ${cls ?? ''}`}>
      <div className="lm-label">{label}</div>
      <div className="lm-value">{value}</div>
      {sub ? <div className="lm-sub">{sub}</div> : null}
    </div>
  )
}
