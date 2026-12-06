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
let selectLiveLevel
let VariantSettings
let StreamSettings
let Player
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
  selectLiveLevel = (await server.ssrLoadModule('/src/lib/live-quality.ts')).selectLiveLevel
  VariantSettings = (await server.ssrLoadModule('/src/components/Live.tsx')).VariantSettings
  StreamSettings = (await server.ssrLoadModule('/src/components/Live.tsx')).StreamSettings
  Player = (await server.ssrLoadModule('/src/components/Player.tsx')).default
})
after(async () => { await server?.close() })

test('running stream keeps name editable while URL and output settings require stopping', () => {
  const stream = {
    id: 'camera', name: 'Lobby', record: false, source_type: 'rtsp',
    rtsp_transport: 'tcp', rtsp_latency_ms: 200, output_height: 0, output_fps: 0
  }
  for (const active of [true, false]) {
    const html = renderToStaticMarkup(createElement(StreamSettings, {
      stream, active, client: {}, onRefresh: () => {}
    }))
    assert.match(html, /<input value="Lobby"/)
    assert.ok(html.indexOf('<input value="Lobby"') < html.indexOf('<fieldset'))
    assert.match(html, /Replace RTSP URL/)
    assert.match(html, active ? /<fieldset disabled="" / : /<fieldset class=/)
    assert.ok(html.includes(active ? 'Save name' : 'Save settings'))
  }
})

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

test('live quality chooses real pairs, retains compatible choices and resets global Auto', () => {
  const levels = [
    { height: 360, frameRate: 10 }, { height: 360, frameRate: 15 },
    { height: 720, frameRate: 15 }, { height: 720, frameRate: 30 }
  ]
  assert.equal(selectLiveLevel(levels, 1, 'height', 720), 2)
  assert.equal(selectLiveLevel(levels, 2, 'height', 360), 1)
  assert.equal(selectLiveLevel(levels, 0, 'frameRate', 30), 3)
  assert.equal(selectLiveLevel(levels, 3, 'height', 360), 0)
  assert.equal(selectLiveLevel(levels, -1, 'frameRate', 15), 1)
  for (const dimension of ['height', 'frameRate'])
    assert.equal(selectLiveLevel(levels, 3, dimension, -1), -1)
  assert.equal(selectLiveLevel([], -1, 'height', 720), -1)
  assert.equal(selectLiveLevel(levels, 1, 'height', 1080), -1)
})

test('fixed variant editor exposes pairs and encoder cost', () => {
  const html = renderToStaticMarkup(createElement(VariantSettings, {
    variants: [{ height: 360, fps: 10 }, { height: 360, fps: 15 }], onChange: () => {}
  }))
  assert.match(html, /360p \/ 10 FPS/)
  assert.match(html, /360p \/ 15 FPS/)
  assert.match(html, /own H.264 encoder/)
  assert.match(html, /override the single-output/)
})

test('live selectors appear in grid and full player, VOD keeps its quality control', () => {
  const item = { id: 'camera', title: 'Camera', playback_url: '/hls/master.m3u8', live: true, renditions: [] }
  for (const embedded of [true, false]) {
    const html = renderToStaticMarkup(createElement(Player, { client: { url: (s) => s }, item, embedded, onClose: () => {} }))
    assert.match(html, /aria-label="Camera resolution"/)
    assert.match(html, /aria-label="Camera FPS"/)
    assert.ok(html.indexOf('Auto FPS') > (embedded ? html.indexOf('</video>') : -1))
  }
  const vod = renderToStaticMarkup(createElement(Player, { client: { url: (s) => s }, item: { ...item, live: false }, onClose: () => {} }))
  assert.doesNotMatch(vod, /Auto FPS/)
})
