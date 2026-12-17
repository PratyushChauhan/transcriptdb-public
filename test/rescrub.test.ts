import { expect, test } from 'bun:test'
import { mkdtempSync } from 'node:fs'
import { tmpdir } from 'node:os'
import { join } from 'node:path'

process.env.TRANSCRIPTDB_REDACTION_KEY = join(mkdtempSync(join(tmpdir(), 'tdb-')), 'key')
const { openDb } = await import('../src/core/db')
const { RecordWriter, readRecords } = await import('../src/core/store')
const { rescrub } = await import('../src/ingest')

test('rescrub re-redacts old records, drops duplicates, and keeps other records intact', async () => {
  const db = openDb(':memory:')
  db.exec("insert into machines (hostname, os) values ('t', 'linux')")
  db.exec("insert into source_files (machine_id, adapter, kind, path) values (1, 'x', 'jsonl', '/a.jsonl'), (1, 'y', 'sqlite', '/b.db')")
  const key = 'sk' + '_' + '0123456789abcdef'.repeat(3)
  const bin = Buffer.from(`\x0a\x40x ${key} y`, 'latin1')
  // Simulate records stored by an older rule set that did not know this key format.
  const w1 = new RecordWriter(db, 1)
  w1.add({ key: '0', seq: 0, bytes: Buffer.from('{"plain":"hello"}'), hits: [] })
  w1.add({ key: '1', seq: 1, bytes: Buffer.from(JSON.stringify({ env: `X=${key}` })), hits: [] })
  w1.flush()
  const w2 = new RecordWriter(db, 2)
  w2.add({ key: 'kv:a', seq: 1, bytes: Buffer.from(JSON.stringify({ t: 'kv', r: { k: 'a', v: { $b64: bin.toString('base64') } } })), hits: [] })
  // Short secrets in binary become same-length '*' runs, so these two versions collapse into one.
  const pw = (p: string) => Buffer.from(`\x0a\x20postgres://u:${p}@h/db`, 'latin1').toString('base64')
  w2.add({ key: 'kv:b', seq: 2, bytes: Buffer.from(JSON.stringify({ t: 'kv', r: { k: 'b', v: { $b64: pw('pw1234') } } })), hits: [] })
  w2.add({ key: 'kv:b', seq: 2, bytes: Buffer.from(JSON.stringify({ t: 'kv', r: { k: 'b', v: { $b64: pw('pw5678') } } })), hits: [] })
  w2.flush()
  db.exec('update records set redaction_version = 2')

  expect((await rescrub(db, true)).records).toBe(4)
  expect(readRecords(db, 1).map((r) => Buffer.from(r.bytes).toString()).join()).toContain(key) // dry run wrote nothing

  const t = await rescrub(db)
  expect(t).toMatchObject({ chunks: 2, rewritten: 2, records: 4, dropped: 1, rules: { elevenlabs_api_key: 2, url_password: 2 } })
  const all = [...readRecords(db, 1), ...readRecords(db, 2)].map((r) => Buffer.from(r.bytes))
  expect(all).toHaveLength(4) // 5 stored, 1 dropped
  expect(all.map((b) => b.toString('latin1')).join()).not.toContain(key.slice(3))
  expect(all[0]!.toString()).toBe('{"plain":"hello"}')
  const b64 = Buffer.from(JSON.parse(all[2]!.toString()).r.v.$b64, 'base64')
  expect(b64.length).toBe(bin.length) // binary keeps its length
  expect(db.query('select count(*) n from redactions').get()).toEqual({ n: 3 }) // the dropped record's hit is gone
  expect(db.query('select count(*) n from records where redaction_version < 3').get()).toEqual({ n: 0 })
  expect((await rescrub(db)).chunks).toBe(0) // nothing left to do
})
