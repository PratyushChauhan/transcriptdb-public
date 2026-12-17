import { expect, test } from 'bun:test'
import { mkdtempSync } from 'node:fs'
import { tmpdir } from 'node:os'
import { join } from 'node:path'

const home = mkdtempSync(join(tmpdir(), 'tdb-home-'))
process.env.TRANSCRIPTDB_CONFIG = join(home, 'config') // never the real server.json
process.env.TRANSCRIPTDB_REDACTION_KEY = join(home, 'key')
delete process.env.SENTRY_DSN
const { addToken } = await import('../src/core/config')
const { openDb } = await import('../src/core/db')
const { serve } = await import('../src/server')

test('heartbeats and uploads show up in the flow view data', async () => {
  const token = addToken('mac')
  const db = openDb(':memory:')
  const server = serve(db, { port: 0, host: '127.0.0.1', every: 0 })
  const call = (path: string, body?: unknown, auth = true) =>
    fetch(new URL(path, server.url), body === undefined ? {} : { method: 'POST', headers: auth ? { authorization: `Bearer ${token}` } : {}, body: JSON.stringify(body) })
  try {
    expect((await call('/v1/heartbeat', {}, false)).status).toBe(401)
    const batch = { os: 'darwin', source: { adapter: 'history', kind: 'jsonl', path: '/h.jsonl' }, records: [{ key: '0', seq: 0, data: Buffer.from('{"a":1}').toString('base64'), hits: [] }], cursor: { off: 8 }, final: true }
    expect((await call('/v1/ingest', batch)).status).toBe(200)
    const seen = () => (db.query('select last_seen_at t from source_files').get() as { t: number }).t
    const first = seen()
    await Bun.sleep(5)
    expect((await call('/v1/ingest', batch)).status).toBe(200) // same record again: nothing new stored
    expect(seen()).toBe(first)
    const pass = { every: 300, sources: 3, uploaded: 1, records: 1, failed: 1, errors: [{ path: '/x.db', error: 'locked' }] }
    expect((await call('/v1/heartbeat', pass)).status).toBe(200)

    const flow = await (await call('/v1/flow')).json()
    const mac = flow.machines.find((m: { host: string }) => m.host === 'mac')
    expect(mac).toMatchObject({ os: 'darwin', pass: { every: 300, failed: 1, errors: [{ path: '/x.db', error: 'locked' }] } })
    expect(mac.adapters).toEqual([expect.objectContaining({ name: 'history', files: 1, records1h: 1 })])
    expect(flow).toMatchObject({ archive: { records: 1, chunks: 1 }, server: { sentry: false }, uploads: { records1h: 1, errors: [] } })
    expect(await (await call('/')).text()).toContain('transcriptdb <span>flow</span>')
  } finally {
    server.stop(true)
  }
})
