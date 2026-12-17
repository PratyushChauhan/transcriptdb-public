import { Database } from 'bun:sqlite'
import { expect, test } from 'bun:test'
import { appendFileSync, chmodSync, copyFileSync, mkdirSync, mkdtempSync, writeFileSync } from 'node:fs'
import { tmpdir } from 'node:os'
import { join } from 'node:path'

const dir = mkdtempSync(join(tmpdir(), 'tdb-'))
process.env.TRANSCRIPTDB_REDACTION_KEY = join(dir, 'key')
const { openDb } = await import('../src/core/db')
const { capture } = await import('../src/core/capture')
const { RecordWriter, readRecords, latestByKey } = await import('../src/core/store')

const db = openDb(':memory:')
db.exec("insert into machines (hostname, os) values ('t', 'linux')")
const file = (path: string, kind: string) =>
  Number(db.prepare("insert into source_files (machine_id, adapter, kind, path) values (1, 'x', ?, ?)").run(kind, path).lastInsertRowid)

/** Captures one source in a transaction and returns [cursor, added]. */
async function run(id: number, kind: 'jsonl' | 'sqlite', path: string, cursor: any) {
  const w = new RecordWriter(db, id)
  const next = await capture(kind, path, cursor, w)
  w.flush()
  return [next, w.added] as const
}

test('jsonl capture is incremental, waits for complete lines, and dedupes re-reads', async () => {
  const p = join(dir, 's.jsonl')
  writeFileSync(p, '{"a":1}\n{"a":2}\n{"a":')
  const id = file(p, 'jsonl')
  let [c, added] = await run(id, 'jsonl', p, null)
  expect(added).toBe(2)
  appendFileSync(p, '3}\n{"a":4}\n')
  ;[c, added] = await run(id, 'jsonl', p, c)
  expect(added).toBe(2)
  ;[, added] = await run(id, 'jsonl', p, null) // full re-read from scratch
  expect(added).toBe(0)
  expect(readRecords(db, id).map((r) => Buffer.from(r.bytes).toString())).toEqual(['{"a":1}', '{"a":2}', '{"a":3}', '{"a":4}'])
})

test('sqlite capture keeps every version of an updated row; latestByKey picks the newest', async () => {
  const p = join(dir, 'src.db')
  const src = new Database(p)
  src.exec("create table kv (k text primary key, v blob); insert into kv values ('a', 'one'), ('b', x'0a0201ff')")
  const id = file(p, 'sqlite')
  let [c, added] = await run(id, 'sqlite', p, null)
  expect(added).toBe(2)
  src.exec("update kv set v = 'two' where k = 'a'")
  src.close()
  ;[c, added] = await run(id, 'sqlite', p, { ...(c as object), mtime: 0 })
  expect(added).toBe(1)
  const rows = latestByKey(readRecords(db, id)).map((r) => JSON.parse(Buffer.from(r.bytes).toString()))
  // An in-place UPDATE keeps the rowid, so 'a' still sorts first.
  expect(rows).toEqual([
    { t: 'kv', r: { k: 'a', v: 'two' } },
    { t: 'kv', r: { k: 'b', v: { $b64: Buffer.from([0x0a, 0x02, 0x01, 0xff]).toString('base64') } } },
  ])
})

test('a WAL sqlite file in a read-only folder is read from a temp copy', async () => {
  const p = join(dir, 'wal.db')
  const src = new Database(p)
  src.exec("pragma journal_mode = wal; pragma wal_autocheckpoint = 0; create table kv (k text primary key, v text); insert into kv values ('a', 'in-wal')")
  // Copy the db and its -wal (no -shm) into a folder SQLite cannot write to, like some Cursor chat folders on macOS.
  const ro = join(dir, 'ro')
  mkdirSync(ro)
  copyFileSync(p, join(ro, 'store.db'))
  copyFileSync(p + '-wal', join(ro, 'store.db-wal'))
  src.close()
  chmodSync(ro, 0o555)
  try {
    const [, added] = await run(file(join(ro, 'store.db'), 'sqlite'), 'sqlite', join(ro, 'store.db'), null)
    expect(added).toBe(1)
  } finally {
    chmodSync(ro, 0o755)
  }
})

test('ignored sqlite columns never make a new version on their own', async () => {
  const p = join(dir, 'oc.db')
  const src = new Database(p)
  src.exec("create table project (id text primary key, worktree text, time_active integer); insert into project values ('p1', '/w', 1)")
  const id = file(p, 'sqlite')
  const go = async (c: any) => {
    const w = new RecordWriter(db, id)
    const next = await capture('sqlite', p, c, w, ['project'], { project: ['time_active'] })
    w.flush()
    return [next, w.added] as const
  }
  let [c, added] = await go(null)
  expect(added).toBe(1)
  src.exec("update project set time_active = 2") // the opencode server bumps this on every client connect
  ;[c, added] = await go({ ...c, mtime: 0 })
  expect(added).toBe(0)
  src.exec("update project set worktree = '/w2'")
  ;[c, added] = await go({ ...c, mtime: 0 })
  expect(added).toBe(1)
  expect(readRecords(db, id).map((r) => JSON.parse(Buffer.from(r.bytes).toString()).r)).toEqual([{ id: 'p1', worktree: '/w' }, { id: 'p1', worktree: '/w2' }])
  src.close()
})
