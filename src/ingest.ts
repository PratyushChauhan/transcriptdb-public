import type { Database } from 'bun:sqlite'
import { hostname, platform } from 'node:os'
import { byName } from './adapters'
import { capture, reredact, type SourceKind } from './core/capture'
import { log } from './core/log'
import { replaceSessions, type Adapter, type Source } from './core/normalize'
import { REDACTION_VERSION, type Hit } from './core/redact'
import { readRecords, RecordWriter, ZSTD_LEVEL } from './core/store'
import { noteBatch } from './flow'

type FileRow = { id: number; cursor: string | null; adapter: string; path: string; normalized_upto: number }
const ZERO = { sessions: 0, messages: 0, parts: 0 }

// One writer at a time: local ingest transactions span awaits, and the server handles batches concurrently.
let chain: Promise<unknown> = Promise.resolve()
/** Runs `fn` after every previously queued database job. */
export function withDb<T>(fn: () => Promise<T> | T): Promise<T> {
  const run = chain.then(fn, fn)
  chain = run.catch(() => {})
  return run
}

/** Runs `fn` in an IMMEDIATE transaction that may await (bun:sqlite's transaction() is sync-only). */
async function tx<T>(db: Database, fn: () => Promise<T> | T): Promise<T> {
  db.exec('begin immediate')
  try {
    const out = await fn()
    db.exec('commit')
    return out
  } catch (e) {
    db.exec('rollback')
    throw e
  }
}

/** Ensures a machine row exists and returns its id. */
export function machineId(db: Database, host: string, os: string): number {
  db.prepare('insert into machines (hostname, os) values (?, ?) on conflict (hostname) do update set os = excluded.os').run(host, os)
  return (db.query('select id from machines where hostname = ?').get(host) as { id: number }).id
}

/** Ensures a source_files row exists for (machine, path) and returns it. */
export function sourceFile(db: Database, machine: number, adapter: string, kind: SourceKind, path: string): FileRow {
  return db
    .prepare(
      `insert into source_files (machine_id, adapter, kind, path) values (?, ?, ?, ?)
       on conflict (machine_id, path) do update set adapter = excluded.adapter, kind = excluded.kind
       returning id, cursor, adapter, path, normalized_upto`,
    )
    .get(machine, adapter, kind, path) as FileRow
}

/**
 * Re-normalizes one source file if records arrived since its last normalization. Call inside a transaction.
 *
 * Returns:
 *   Counts of the rows now derived from this file (zeros when nothing changed or the adapter is raw-only).
 */
export function normalizeIfDirty(db: Database, file: FileRow, adapter: Adapter | undefined, force = false) {
  const { max } = db.query('select coalesce(max(id), 0) max from records where source_file_id = ?').get(file.id) as { max: number }
  if (!adapter?.normalize || (!force && max <= file.normalized_upto)) return ZERO
  const started = performance.now()
  const n = replaceSessions(db, file.id, adapter.agent, adapter.normalize(readRecords(db, file.id), { path: file.path }))
  db.prepare('update source_files set normalized_upto = ? where id = ?').run(max, file.id)
  log.debug('normalize', 'file normalized', { adapter: adapter.name, path: file.path, ...n, ms: Math.round(performance.now() - started) })
  return n
}

/**
 * Captures new records from every source the given adapters discover on this machine, then re-normalizes
 * each source that gained records. Each source file commits atomically with its cursor.
 *
 * Args:
 *   db: Open transcriptdb database.
 *   adapters: Adapters to run.
 *   home: Home directory to discover sources under.
 *
 * Returns:
 *   Totals across all sources, including failures (which are logged and retried next run).
 */
export async function ingest(db: Database, adapters: Adapter[], home: string) {
  const os = platform()
  const machine = machineId(db, hostname(), os)
  const total = { sources: 0, changed: 0, added: 0, skipped: 0, sessions: 0, messages: 0, parts: 0, failed: 0 }
  for (const a of adapters) {
    const sources = a.discover(home, os)
    const t = { sources: sources.length, changed: 0, added: 0, skipped: 0, sessions: 0, messages: 0, parts: 0, failed: 0 }
    const started = performance.now()
    for (const src of sources) {
      try {
        await withDb(() =>
          tx(db, async () => {
            const file = sourceFile(db, machine, a.name, src.kind, src.path)
            const w = new RecordWriter(db, file.id)
            const cursor = await capture(src.kind, src.path, file.cursor ? JSON.parse(file.cursor) : null, w, src.tables, src.ignore)
            w.flush()
            // last_seen_at: when new records were last stored, so an unchanged source keeps its old time.
            db.prepare('update source_files set cursor = ?, last_seen_at = coalesce(?, last_seen_at) where id = ?').run(JSON.stringify(cursor), w.added ? Date.now() : null, file.id)
            t.skipped += w.skipped
            if (w.added) (t.changed++, (t.added += w.added))
            const n = normalizeIfDirty(db, file, a)
            ;(t.sessions += n.sessions), (t.messages += n.messages), (t.parts += n.parts)
          }),
        )
      } catch (e) {
        t.failed++
        noteBatch({ host: hostname(), adapter: a.name, records: 0, error: String((e as Error)?.message ?? e) })
        log.error('ingest', 'source failed; will retry next run', { adapter: a.name, path: src.path, error: String((e as Error)?.stack ?? e) })
      }
    }
    if (t.changed) noteBatch({ host: hostname(), adapter: a.name, records: t.added })
    if (t.changed || t.failed) log.info('ingest', 'adapter done', { adapter: a.name, ...t, s: +((performance.now() - started) / 1000).toFixed(1) })
    for (const k of Object.keys(t) as (keyof typeof t)[]) total[k] += t[k]
  }
  return total
}

/** One upload from a collector: redacted records for a single source, plus its cursor on the final batch. */
export type Batch = {
  os: string
  source: Source & { adapter: string }
  records: { key: string; seq: number; data: string; hits: Hit[] }[]
  cursor?: unknown
  final: boolean
}

/**
 * Stores one collector batch for `host` (the machine its token belongs to). On the final batch of a source,
 * saves the cursor and normalizes. Idempotent: re-sent records dedupe by (key, content hash).
 */
export function applyBatch(db: Database, host: string, b: Batch) {
  const adapter = byName.get(b.source.adapter)
  if (!adapter) throw new Error(`unknown adapter ${b.source.adapter}`)
  return withDb(() =>
    tx(db, () => {
      const file = sourceFile(db, machineId(db, host, b.os), adapter.name, b.source.kind, b.source.path)
      const w = new RecordWriter(db, file.id)
      for (const r of b.records) w.add({ key: r.key, seq: r.seq, bytes: Buffer.from(r.data, 'base64'), hits: r.hits })
      w.flush()
      let n = ZERO
      if (b.final) {
        db.prepare('update source_files set cursor = ?, last_seen_at = coalesce(?, last_seen_at) where id = ?').run(JSON.stringify(b.cursor ?? null), w.added ? Date.now() : null, file.id)
        n = normalizeIfDirty(db, file, adapter)
      }
      return { added: w.added, skipped: w.skipped, ...n }
    }),
  )
}

/** Re-normalizes every stored source (optionally only some adapters) without touching the raw archive. */
export async function rebuild(db: Database, only?: string[]) {
  const files = db.query('select id, cursor, adapter, path, normalized_upto from source_files order by id').all() as FileRow[]
  const total = { files: 0, sessions: 0, messages: 0, parts: 0, failed: 0 }
  for (const f of files) {
    const a = byName.get(f.adapter)
    if (!a?.normalize || (only && !only.includes(a.name))) continue
    try {
      const n = await withDb(() => db.transaction(() => normalizeIfDirty(db, f, a, true))())
      total.files++
      ;(total.sessions += n.sessions), (total.messages += n.messages), (total.parts += n.parts)
    } catch (e) {
      total.failed++
      log.error('rebuild', 'normalize failed', { adapter: f.adapter, path: f.path, error: String((e as Error)?.stack ?? e) })
    }
  }
  log.info('rebuild', 'done', total)
  return total
}

/**
 * Re-applies the current redaction rules to records stored under an older REDACTION_VERSION. A chunk is
 * rewritten only when one of its records changes; then the affected source files are re-normalized, so the
 * search index loses the old text too. Run `VACUUM` afterwards to drop the old pages from the database file.
 *
 * Args:
 *   db: Open transcriptdb database (stop `serve` first; this takes the write lock per chunk).
 *   dryRun: Count what would change without writing.
 *
 * Returns:
 *   Totals: chunks scanned and rewritten, records changed or dropped as duplicates, hits by rule.
 */
export async function rescrub(db: Database, dryRun = false) {
  const ids = (db.query('select distinct chunk_id id from records where redaction_version < ? order by 1').all(REDACTION_VERSION) as { id: number }[]).map((r) => r.id)
  const recs = db.prepare(
    'select r.id, r.off, r.len, r.key, r.source_file_id fid, f.kind, f.path from records r join source_files f on f.id = r.source_file_id where r.chunk_id = ? order by r.off',
  )
  const dup = db.prepare('select id from records where source_file_id = ? and key = ? and sha256 = ? and id != ?')
  const t = { chunks: ids.length, rewritten: 0, records: 0, dropped: 0, rules: {} as Record<string, number> }
  const files = new Set<number>()
  for (const [i, chunkId] of ids.entries()) {
    const buf = Bun.zstdDecompressSync((db.query('select data from chunks where id = ?').get(chunkId) as { data: Uint8Array }).data)
    const rows = (recs.all(chunkId) as { id: number; off: number; len: number; key: string; fid: number; kind: SourceKind; path: string }[]).map((r) => ({
      ...r,
      ...reredact(r.kind, r.path, buf.subarray(r.off, r.off + r.len)),
    }))
    const changed = rows.filter((r) => r.hits.length)
    for (const r of changed) for (const h of r.hits) t.rules[h.rule] = (t.rules[h.rule] ?? 0) + 1
    if (!changed.length || dryRun) {
      if (!dryRun) db.prepare('update records set redaction_version = ? where chunk_id = ?').run(REDACTION_VERSION, chunkId)
      t.records += changed.length
      continue
    }
    db.transaction(() => {
      const keep = []
      const seen = new Set<string>() // new hashes in this chunk; the db still holds the old ones until updated
      for (const r of rows) {
        const sha = new Bun.CryptoHasher('sha256').update(r.bytes).digest()
        const id = `${r.fid}\0${r.key}\0${sha.toString('hex')}`
        // Two versions that differed only in a secret are now the same record: keep the older one.
        if (r.hits.length && (seen.has(id) || dup.get(r.fid, r.key, sha, r.id))) {
          db.prepare('delete from redactions where record_id = ?').run(r.id)
          db.prepare('delete from records where id = ?').run(r.id)
          t.dropped++
        } else keep.push({ ...r, sha }), seen.add(id)
      }
      let off = 0
      for (const r of keep) {
        db.prepare('update records set off = ?, len = ?, sha256 = ?, redaction_version = ? where id = ?').run(off, r.bytes.length, r.sha, REDACTION_VERSION, r.id)
        for (const h of r.hits) db.prepare('insert into redactions (record_id, rule, tag) values (?, ?, ?)').run(r.id, h.rule, h.tag)
        off += r.bytes.length
      }
      const raw = Buffer.concat(keep.map((r) => r.bytes))
      db.prepare('update chunks set data = ?, raw_size = ?, n = ? where id = ?').run(Bun.zstdCompressSync(raw, { level: ZSTD_LEVEL }), raw.length, keep.length, chunkId)
    })()
    t.rewritten++
    t.records += changed.length
    changed.forEach((r) => files.add(r.fid))
    log.info('rescrub', 'chunk rewritten', { chunk: chunkId, changed: changed.length, progress: `${i + 1}/${ids.length}` })
  }
  if (!dryRun)
    for (const f of db.query(`select id, cursor, adapter, path, normalized_upto from source_files where id in (${[...files].join(',') || 0})`).all() as FileRow[])
      db.transaction(() => normalizeIfDirty(db, f, byName.get(f.adapter), true))()
  log.info('rescrub', dryRun ? 'dry run done' : 'done', { ...t, files: files.size, version: REDACTION_VERSION })
  return t
}
