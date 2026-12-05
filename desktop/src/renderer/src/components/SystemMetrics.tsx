import type { SystemSample } from '../lib/types'
import { fmtBytes, fmtPct } from '../lib/format'

export default function SystemMetrics({ system }: { system: SystemSample | undefined }) {
  return (
    <div className="lm-grid lm-system" aria-label="Server resource usage">
      <div className="lm-metric">
        <div className="lm-label">Server CPU</div>
        <div className="lm-value">{system ? `${system.process_cpu_percent.toFixed(0)}%` : '—'}</div>
        <div className="lm-sub">{system ? `host ${system.host_cpu_percent.toFixed(0)}% · ${system.cores} cores` : 'Waiting for server metrics'}</div>
      </div>
      <div className="lm-metric">
        <div className="lm-label">Server memory</div>
        <div className="lm-value">{system ? fmtBytes(system.process_rss_bytes) : '—'}</div>
        <div className="lm-sub">vsp-server resident memory (RSS)</div>
      </div>
      {system?.gpu_available && system.gpus.map((gpu) => (
        <div className="lm-metric" key={gpu.index}>
          <div className="lm-label">GPU {gpu.index} · {gpu.name}</div>
          {gpu.utilization != null && <div className="lm-value">{fmtPct(gpu.utilization)}</div>}
          {(gpu.encoder != null || gpu.decoder != null) && <div className="lm-sub">
            {[gpu.encoder != null ? `Encode ${fmtPct(gpu.encoder)}` : '', gpu.decoder != null ? `Decode ${fmtPct(gpu.decoder)}` : ''].filter(Boolean).join(' · ')}
          </div>}
          {gpu.memory_used != null && <div className="lm-sub">
            Memory {fmtBytes(gpu.memory_used)}{gpu.memory_total != null ? ` / ${fmtBytes(gpu.memory_total)}` : ''}
          </div>}
          {gpu.temperature_c != null && <div className="lm-sub">{gpu.temperature_c}°C</div>}
        </div>
      ))}
    </div>
  )
}
