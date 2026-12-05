import assert from 'node:assert/strict'
import { fileURLToPath } from 'node:url'
import { after, before, test } from 'node:test'
import { createElement } from 'react'
import { renderToStaticMarkup } from 'react-dom/server'
import { createServer } from 'vite'
import react from '@vitejs/plugin-react'

let server
let SystemMetrics
let PlaybackGrid
before(async () => {
  server = await createServer({
    configFile: false,
    root: fileURLToPath(new URL('../src/renderer', import.meta.url)),
    plugins: [react()],
    server: { middlewareMode: true, watch: null },
    appType: 'custom'
  })
  SystemMetrics = (await server.ssrLoadModule('/src/components/SystemMetrics.tsx')).default
  PlaybackGrid = (await server.ssrLoadModule('/src/components/PlaybackGrid.tsx')).default
})
after(async () => { await server?.close() })

const sample = {
  process_cpu_percent: 125,
  host_cpu_percent: 40,
  cores: 8,
  process_rss_bytes: 256 * 1024 * 1024,
  gpu_available: false,
  gpus: [],
  sampled_at: '2026-12-04T00:00:00Z'
}
const gpu = {
  index: 0, name: 'Test GPU', utilization: 0.25, encoder: 0.1, decoder: 0,
  memory_used: 1024 * 1024, memory_total: 8 * 1024 ** 3,
  temperature_c: 45, encoder_sessions: 1
}
const render = (system) => renderToStaticMarkup(createElement(SystemMetrics, { system }))

test('waiting for telemetry does not invent CPU or GPU readings', () => {
  const html = render(undefined)
  assert.match(html, /Waiting for server metrics/)
  assert.doesNotMatch(html, /GPU|NaN|undefined/)
})

test('CPU-only telemetry shows process CPU, host CPU and process RSS without GPU cards', () => {
  const html = render(sample)
  for (const text of ['Server CPU', '125%', 'host 40%', '8 cores', '256.0 MB', 'resident memory'])
    assert.ok(html.includes(text), text)
  assert.doesNotMatch(html, /GPU|NaN|undefined/)
})

test('all available GPUs render and a valid zero reading is not hidden', () => {
  const html = render({ ...sample, gpu_available: true, gpus: [gpu, { ...gpu, index: 2, name: 'Second GPU' }] })
  for (const text of ['Test GPU', 'Second GPU', '25%', 'Encode 10%', 'Decode 0%', '1.0 MB', '8.0 GB', '45°C'])
    assert.ok(html.includes(text), text)
})

test('unsupported GPU readings are omitted rather than shown as zero or unavailable errors', () => {
  const html = render({
    ...sample, gpu_available: true,
    gpus: [{ ...gpu, utilization: null, encoder: null, decoder: null, memory_used: null, memory_total: null, temperature_c: null }]
  })
  assert.ok(html.includes('Test GPU'))
  assert.doesNotMatch(html, /Encode|Decode|Memory |°C|NaN|undefined|null/)
})

test('Live resources precede stream controls and the playback grid', () => {
  const html = renderToStaticMarkup(createElement(PlaybackGrid, {
    client: {}, streams: [], stats: new Map(), system: sample,
    onPlay: () => {}, onRefresh: () => {}
  }))
  const metrics = html.indexOf('Server resource usage')
  assert.ok(metrics > html.indexOf('<h1>Live</h1>'))
  assert.ok(metrics < html.indexOf('Add a live stream'))
  assert.ok(metrics < html.indexOf('class="playback-grid"'))
})
