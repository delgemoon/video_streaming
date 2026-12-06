import assert from 'node:assert/strict'
import { createRequire } from 'node:module'
import { mkdtemp, readFile, rm, writeFile } from 'node:fs/promises'
import { existsSync } from 'node:fs'
import { tmpdir } from 'node:os'
import { join } from 'node:path'
import { test } from 'node:test'
import { randomBytes } from 'node:crypto'
import { crc32, deflateRawSync } from 'node:zlib'

const require = createRequire(import.meta.url)
const electronRequire = createRequire(require.resolve('electron/package.json'))
const extract = electronRequire('extract-zip')

test('Electron ZIP extractor finishes a compressed entry on the current Node runtime', { timeout: 5000 }, async () => {
  const dir = await mkdtemp(join(tmpdir(), 'vsp-electron-zip-'))
  try {
    // Compressed input must exceed one 64 KiB read to reproduce the legacy reader failure.
    const payload = randomBytes(131072)
    const compressed = deflateRawSync(payload)
    assert.ok(compressed.length > 65536)
    const name = Buffer.from('runtime-marker.bin')
    const local = Buffer.alloc(30)
    local.writeUInt32LE(0x04034b50, 0)
    local.writeUInt16LE(20, 4)
    local.writeUInt16LE(8, 8)
    local.writeUInt32LE(crc32(payload), 14)
    local.writeUInt32LE(compressed.length, 18)
    local.writeUInt32LE(payload.length, 22)
    local.writeUInt16LE(name.length, 26)
    const central = Buffer.alloc(46)
    central.writeUInt32LE(0x02014b50, 0)
    local.copy(central, 6, 4, 30)
    const end = Buffer.alloc(22)
    end.writeUInt32LE(0x06054b50, 0)
    end.writeUInt16LE(1, 8)
    end.writeUInt16LE(1, 10)
    end.writeUInt32LE(central.length + name.length, 12)
    end.writeUInt32LE(local.length + name.length + compressed.length, 16)
    const fixture = Buffer.concat([local, name, compressed, central, name, end])
    const zip = join(dir, 'runtime.zip')
    await writeFile(zip, fixture)
    await extract(zip, { dir: join(dir, 'runtime') })
    assert.deepEqual(await readFile(join(dir, 'runtime/runtime-marker.bin')), payload)
    await writeFile(zip, fixture.subarray(0, 32))
    await assert.rejects(extract(zip, { dir: join(dir, 'invalid') }))
  } finally {
    await rm(dir, { recursive: true, force: true })
  }
})

test('Electron installation resolves to an existing runtime executable', () => {
  assert.ok(existsSync(require('electron')), 'Electron runtime download/extraction did not complete')
})
