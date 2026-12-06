import assert from 'node:assert/strict'
import { readFileSync } from 'node:fs'
import { test } from 'node:test'
import { runInNewContext } from 'node:vm'
import ts from 'typescript'

const source = readFileSync(new URL('../src/renderer/src/components/Player.tsx', import.meta.url), 'utf8')
const compiled = ts.transpileModule(source, {
  compilerOptions: { module: ts.ModuleKind.CommonJS, jsx: ts.JsxEmit.ReactJSX }
}).outputText

function mount(embedded) {
  const effects = []
  const states = []
  const timers = new Set()
  let instance
  const element = { play: () => Promise.resolve() }
  class Hls {
    static isSupported() { return true }
    static Events = Object.fromEntries(['MEDIA_ATTACHED', 'MANIFEST_PARSED', 'LEVEL_SWITCHED', 'LEVEL_LOADED', 'FRAG_BUFFERED', 'ERROR'].map((e) => [e, e]))
    static ErrorTypes = { NETWORK_ERROR: 'network', MEDIA_ERROR: 'media' }
    handlers = new Map()
    constructor() { instance = this }
    on(event, handler) { this.handlers.set(event, handler) }
    attachMedia() {}
    recoverMediaError() {}
    destroy() { this.destroyed = true }
    emit(event, data) { this.handlers.get(event)?.(event, data) }
  }
  const react = {
    useRef: (value) => ({ current: value === null ? element : value }),
    useEffect: (fn) => effects.push(fn),
    useState: (initial) => {
      const index = states.push(initial) - 1
      return [initial, (value) => { states[index] = typeof value === 'function' ? value(states[index]) : value }]
    }
  }
  const exports = {}
  runInNewContext(compiled, {
    exports,
    require: (name) => {
      if (name === 'react') return react
      if (name === 'react/jsx-runtime') return { jsx: () => null, jsxs: () => null }
      if (name === 'hls.js') return { default: Hls }
      if (name === '../lib/qoe') return { PlayerQoe: class { attach() {} stop() {} } }
      if (name === '../lib/format') return { fmtBitrate: String, fmtDuration: String }
      if (name === '../lib/live-quality') return {}
      throw new Error(`Unexpected import: ${name}`)
    },
    localStorage: { getItem: () => null },
    window: { addEventListener() {}, removeEventListener() {} },
    setTimeout: (fn) => { timers.add(fn); return fn },
    clearTimeout: (timer) => timers.delete(timer),
    setInterval: () => 1,
    clearInterval() {}
  })
  exports.default({ client: { url: (s) => s }, item: { id: 'camera', live: true, playback_url: '/master.m3u8', renditions: [] }, embedded, onClose() {} })
  const cleanup = effects[0]()
  return { hls: instance, timers, error: () => states[2], cleanup }
}

test('grid and full player clear recoverable errors only after video buffering succeeds', () => {
  for (const embedded of [true, false]) {
    const player = mount(embedded)
    const { hls } = player
    hls.emit('ERROR', { fatal: true, type: 'network', details: 'levelParsingError' })
    assert.match(player.error(), /levelParsingError/)
    assert.equal(player.timers.size, 1)
    hls.emit('FRAG_BUFFERED', { frag: { type: 'audio' } })
    assert.match(player.error(), /levelParsingError/)
    hls.emit('FRAG_BUFFERED', { frag: { type: 'main' } })
    assert.equal(player.error(), '')
    assert.equal(player.timers.size, 0)
    hls.emit('ERROR', { fatal: true, type: 'media', details: 'decodeError' })
    hls.emit('FRAG_BUFFERED', { frag: { type: 'main' } })
    assert.equal(player.error(), '')
    hls.emit('ERROR', { fatal: true, type: 'network', details: 'offline' })
    hls.emit('ERROR', { fatal: true, type: 'network', details: 'offline' })
    assert.equal(player.timers.size, 1)
    hls.emit('ERROR', { fatal: true, type: 'other', details: 'unrecoverable' })
    hls.emit('FRAG_BUFFERED', { frag: { type: 'main' } })
    assert.match(player.error(), /Fatal: unrecoverable/)
    assert.equal(player.timers.size, 0)
    player.cleanup()
  }
})
