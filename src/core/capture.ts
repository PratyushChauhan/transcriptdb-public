import { Database } from 'bun:sqlite'
import { isUtf8 } from 'node:buffer'
import { copyFileSync, existsSync, mkdtempSync, rmSync, statSync } from 'node:fs'
import { tmpdir } from 'node:os'
import { join } from 'node:path'
import { log } from './log'
import { redactBytes, redactJson, redactText, type Hit } from './redact'
import type { NewRecord } from './store'

/** Where captured records go: the local store (RecordWriter) or a collector's uploader. */
export type Sink = { add(r: NewRecord): void | Promise<void> }

export type SourceKind = 'jsonl' | 'file' | 'sqlite'
type JsonlCursor = { ino: number; off: number }
type FileCursor = { mtime: number; size: number }
type SqliteCursor = { mtime: number; tables: Record<string, number> }
export type Cursor = JsonlCursor | FileCursor | SqliteCursor | null

const FULL_SCAN_MAX_ROWS = 5000 // small tables are re-read whole each time; dedup makes that free

/**
 * Captures complete new lines appended since `cursor`. A replaced or truncated file restarts at 0;
 * re-read lines dedupe by (offset key, content hash). A trailing partial line waits for the next run.
 */
async function captureJsonl(path: string, cursor: JsonlCursor | null, w: Sink): Promise<JsonlCursor> {
  const st = statSync(path)
  let start = cursor && cursor.ino === st.ino && cursor.off <= st.size ? cursor.off : 0
  if (start === st.size) return { ino: st.ino, off: start }
  const buf = Buffer.from(await Bun.file(path).slice(start).arrayBuffer())
  let pos = 0
  for (let nl = buf.indexOf(10); nl !== -1; pos = nl + 1, nl = buf.indexOf(10, pos)) {
    const line = buf.subarray(pos, nl)
    if (!line.length) continue
    const text = line.toString('utf8')
    const r = isUtf8(line) ? redactJson(text) : null
    const red = r ? { bytes: Buffer.from(r.text), hits: r.hits } : redactBytes(line)
    await w.add({ key: String(start + pos), seq: start + pos, ...red })
  }
  return { ino: st.ino, off: start + pos }
}

/** Captures a whole file as one record per distinct content (rewritten files keep every version). */
async function captureFile(path: string, cursor: FileCursor | null, w: Sink): Promise<FileCursor> {
  const st = statSync(path)
  const next = { mtime: st.mtimeMs, size: st.size }
  if (cursor && cursor.mtime === next.mtime && cursor.size === next.size) return next
  const buf = Buffer.from(await Bun.file(path).arrayBuffer())
  const r = isUtf8(buf) ? (path.endsWith('.json') ? redactJson : redactText)(buf.toString('utf8')) : null
  await w.add({ key: 'file', seq: Math.trunc(st.mtimeMs), ...(r ? { bytes: Buffer.from(r.text), hits: r.hits } : redactBytes(buf)) })
  return next
}

/** Encodes one SQLite value as JSON-safe data, redacting secrets. Binary keeps its length (see redactBytes). */
function encodeValue(v: unknown, hits: Hit[]): unknown {
  if (v instanceof Uint8Array) {
    if ((v[0] === 0x7b || v[0] === 0x5b) && isUtf8(v)) {
      const r = redactJson(Buffer.from(v).toString('utf8'))
      return hits.push(...r.hits), { $utf8: r.text }
    }
    const r = redactBytes(v)
    return hits.push(...r.hits), { $b64: Buffer.from(r.bytes).toString('base64') }
  }
  if (typeof v === 'string') {
    // Hex-encoded JSON (Cursor's meta table): decode so redaction can see inside.
    if (v.length > 8 && v.startsWith('7b22') && /^[0-9a-f]+$/.test(v)) {
      const r = redactJson(Buffer.from(v, 'hex').toString('utf8'))
      return hits.push(...r.hits), { $hexjson: r.text }
    }
    const r = v.startsWith('{') || v.startsWith('[') ? redactJson(v) : redactText(v)
    return hits.push(...r.hits), r.text
  }
  return typeof v === 'bigint' ? v.toString() : v
}

/**
 * Captures rows from a SQLite database opened read-only. Each row becomes `{t: table, r: row}`, keyed by
 * table + primary key. Large tables are read incrementally by `time_updated` when present, else by rowid.
 */
async function captureSqlite(path: string, tables: string[] | undefined, cursor: SqliteCursor | null, w: Sink, ignore: Record<string, string[]> = {}): Promise<SqliteCursor> {
  const mtime = Math.max(...[path, path + '-wal'].map((p) => statSync(p, { throwIfNoEntry: false })?.mtimeMs ?? 0))
  if (cursor && cursor.mtime === mtime) return cursor
  const { src, tmp } = openReadonly(path)
  const next: SqliteCursor = { mtime, tables: { ...cursor?.tables } }
  try {
    const all = (src.query("select name, sql from sqlite_master where type = 'table' and name not like 'sqlite_%'").all() as {
      name: string
      sql: string
    }[]).filter((t) => (tables ? tables.includes(t.name) : !/VIRTUAL TABLE/i.test(t.sql)))
    for (const { name, sql } of all) {
      const cols = src.query(`pragma table_info("${name}")`).all() as { name: string; pk: number }[]
      const pk = cols.filter((c) => c.pk).sort((a, b) => a.pk - b.pk).map((c) => c.name)
      const rowid = !/WITHOUT\s+ROWID/i.test(sql)
      const byTime = cols.some((c) => c.name === 'time_updated')
      const count = (src.query(`select count(*) n from "${name}"`).get() as { n: number }).n
      const last = count > FULL_SCAN_MAX_ROWS ? (next.tables[name] ?? -1) : -1
      const sel = rowid ? `select rowid as __rowid, * from "${name}"` : `select * from "${name}"`
      const where = last < 0 ? '' : byTime ? ' where time_updated >= ?' : rowid ? ' where rowid > ?' : ''
      let max = last
      for (const row of src.query(sel + where).iterate(...(where ? [last] : [])) as Iterable<Record<string, unknown>>) {
        const seq = Number(row.__rowid ?? 0)
        delete row.__rowid
        for (const c of ignore[name] ?? []) delete row[c]
        max = Math.max(max, Number(byTime ? row.time_updated : seq))
        const hits: Hit[] = []
        const r = Object.fromEntries(Object.entries(row).map(([k, v]) => [k, encodeValue(v, hits)]))
        const key = `${name}:${pk.length ? pk.map((c) => String(row[c])).join('|') : seq}`
        await w.add({ key, seq, bytes: Buffer.from(JSON.stringify({ t: name, r })), hits })
      }
      if (byTime || rowid) next.tables[name] = max
      log.debug('capture', 'sqlite table', { path, table: name, rows: count, from: last })
    }
  } finally {
    src.close()
    if (tmp) rmSync(tmp, { recursive: true, force: true })
  }
  return next
}

/**
 * Opens a SQLite file read-only. Some WAL databases cannot be opened read-only: the folder is not writable (no
 * -shm file can be made), or the -wal file is missing and the SQLite build will not create it read-only (macOS
 * system SQLite). Then this opens a temporary copy of the database and its -wal file read-write instead.
 *
 * Returns:
 *   The open database and, for a copy, the temp folder to delete after use.
 */
function openReadonly(path: string): { src: Database; tmp?: string } {
  let src: Database | undefined
  try {
    src = new Database(path, { readonly: true })
    src.query('select 1 from sqlite_master').get() // a WAL db opens the -shm file on the first read
    return { src }
  } catch (e) {
    src?.close()
    const tmp = mkdtempSync(join(tmpdir(), 'tdb-copy-'))
    try {
      for (const s of ['', '-wal']) if (existsSync(path + s)) copyFileSync(path + s, join(tmp, 'db' + s))
    } catch (c) {
      rmSync(tmp, { recursive: true, force: true })
      throw c
    }
    log.warn('capture', 'cannot open sqlite in place; reading a temp copy', { path, error: String(e) })
    return { src: new Database(join(tmp, 'db')), tmp } // read-write is safe: it is our own copy
  }
}

/**
 * Captures new records from one source into `w`.
 *
 * Args:
 *   kind: Reader type for the source.
 *   path: Absolute source path.
 *   cursor: Position returned by the previous capture of this source (null for first run).
 *   w: Sink receiving redacted records (local RecordWriter or remote uploader).
 *   tables: For sqlite sources, the allowlist of tables to read (never credential tables).
 *   ignore: For sqlite sources, columns to leave out per table (so they alone never make a new version).
 *
 * Returns:
 *   The cursor to persist once the writer's records are committed.
 */
export async function capture(kind: SourceKind, path: string, cursor: Cursor, w: Sink, tables?: string[], ignore?: Record<string, string[]>): Promise<Cursor> {
  if (kind === 'jsonl') return captureJsonl(path, cursor as JsonlCursor | null, w)
  if (kind === 'file') return captureFile(path, cursor as FileCursor | null, w)
  return captureSqlite(path, tables, cursor as SqliteCursor | null, w, ignore)
}

/** Decodes an encoded SQLite value back to its original form (string or bytes). */
export const decodeValue = (v: unknown): unknown =>
  v && typeof v === 'object'
    ? '$utf8' in v
      ? (v as { $utf8: string }).$utf8
      : '$hexjson' in v
        ? (v as { $hexjson: string }).$hexjson
        : '$b64' in v
          ? Buffer.from((v as { $b64: string }).$b64, 'base64')
          : v
    : v

/**
 * Re-applies the current rules to one stored record that an older rule set redacted, the same way its reader
 * redacted it at capture time. Tags from the older pass are left as they are.
 *
 * Args:
 *   kind: Reader type of the record's source.
 *   path: Source path (a `file` source is JSON when it ends in `.json`).
 *   b: Stored record bytes.
 *
 * Returns:
 *   The new bytes and the new hits (empty when nothing changed; then `bytes` is `b`).
 */
export function reredact(kind: SourceKind, path: string, b: Uint8Array): { bytes: Uint8Array; hits: Hit[] } {
  if (!isUtf8(b)) return redactBytes(b)
  const text = Buffer.from(b).toString('utf8')
  if (kind !== 'sqlite') {
    const r = kind === 'file' && !path.endsWith('.json') ? redactText(text) : redactJson(text)
    return r.hits.length ? { bytes: Buffer.from(r.text), hits: r.hits } : { bytes: b, hits: [] }
  }
  const hits: Hit[] = []
  const add = <T>(r: { hits: Hit[] } & T) => (hits.push(...r.hits), r)
  const row = JSON.parse(text) as { t: string; r: Record<string, unknown> }
  for (const [k, v] of Object.entries(row.r)) {
    const o = v as Record<string, string>
    row.r[k] =
      typeof v === 'string' ? add(v.startsWith('{') || v.startsWith('[') ? redactJson(v) : redactText(v)).text
      : !v || typeof v !== 'object' ? v
      : '$utf8' in o ? { $utf8: add(redactJson(o.$utf8!)).text }
      : '$hexjson' in o ? { $hexjson: add(redactJson(o.$hexjson!)).text }
      : '$b64' in o ? { $b64: Buffer.from(add(redactBytes(Buffer.from(o.$b64!, 'base64'))).bytes).toString('base64') }
      : v
  }
  return hits.length ? { bytes: Buffer.from(JSON.stringify(row)), hits } : { bytes: b, hits: [] }
}
