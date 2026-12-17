import type { Database } from 'bun:sqlite'
import { statSync } from 'node:fs'
import { hostname } from 'node:os'
import { byName } from './adapters'
import { REDACTION_VERSION } from './core/redact'

/** One collector pass, as reported by the collector (remote) or the server's own ingest loop (local). */
export type Pass = { at: number; every: number; sources: number; uploaded?: number; records: number; failed: number; errors: { path: string; error: string }[] }
type Event = { at: number; host: string; adapter: string; records: number; error?: string }

const HOUR = 3600_000
// In-memory activity since the server started: last pass per host and upload events of the last hour.
export const passes = new Map<string, Pass>()
const events: Event[] = []
const startedAt = Date.now()

/** Records one upload (or failed upload) for the flow view. */
export function noteBatch(e: Omit<Event, 'at'>) {
  events.push({ at: Date.now(), ...e })
  while (events.length && events[0]!.at < Date.now() - HOUR) events.shift()
}

let cache: { at: number; v: unknown } | undefined

/**
 * Builds the data behind the flow view: machines and their sources, uploads in the last hour, redaction hits,
 * the raw archive, the normalized layer and the search index. Only counts, names and paths; no transcript text.
 * Cached for 10 seconds; every query here is an index lookup or a small table scan.
 */
export function flowSnapshot(db: Database, dbPath: string, version: string, sentry: boolean) {
  if (cache && Date.now() - cache.at < 10_000) return cache.v
  const q = <T>(sql: string) => db.query(sql).all() as T[]
  const files = q<{ host: string; os: string; adapter: string; files: number; last_seen: number | null }>(
    'select m.hostname host, m.os, f.adapter, count(*) files, max(f.last_seen_at) last_seen from source_files f join machines m on m.id = f.machine_id group by 1, 2, 3',
  )
  // Sources with records that are not yet normalized (raw-only adapters never normalize, so they are skipped).
  const dirty = q<{ host: string; adapter: string; path: string }>(
    `select m.hostname host, f.adapter, f.path from source_files f join machines m on m.id = f.machine_id
     where (select max(id) from records r where r.source_file_id = f.id) > f.normalized_upto`,
  ).filter((d) => byName.get(d.adapter)?.normalize)
  const one = (sql: string) => Object.values(db.query(sql).get() as object)[0] as number
  const machines = new Map<string, { host: string; os: string; pass: Pass | null; adapters: unknown[] }>()
  for (const f of files) {
    const m = machines.get(f.host) ?? { host: f.host, os: f.os, pass: passes.get(f.host) ?? null, adapters: [] }
    const ev = events.filter((e) => e.host === f.host && e.adapter === f.adapter)
    m.adapters.push({ name: f.adapter, files: f.files, lastSeen: f.last_seen, records1h: ev.reduce((n, e) => n + e.records, 0), lastBatch: ev.at(-1)?.at ?? null })
    machines.set(f.host, m)
  }
  const v = {
    now: Date.now(),
    server: { version, startedAt, host: hostname(), sentry },
    machines: [...machines.values()],
    uploads: {
      batches1h: events.filter((e) => !e.error).length,
      records1h: events.reduce((n, e) => n + e.records, 0),
      errors: events.filter((e) => e.error).slice(-20),
    },
    redaction: { version: REDACTION_VERSION, rules: q<{ rule: string; n: number }>('select rule, count(*) n from redactions group by 1 order by 2 desc'), stale: one(`select count(*) from records where redaction_version < ${REDACTION_VERSION}`) },
    archive: { chunks: one('select count(*) from chunks'), records: one('select count(*) from records'), bytes: [dbPath, dbPath + '-wal'].reduce((n, p) => n + (statSync(p, { throwIfNoEntry: false })?.size ?? 0), 0) },
    normalized: { sessions: one('select count(*) from sessions'), messages: one('select count(*) from messages'), parts: one('select count(*) from parts'), dirty: dirty.slice(0, 50), dirtyCount: dirty.length },
    search: { indexed: one('select count(*) from parts_fts_docsize') },
  }
  cache = { at: Date.now(), v }
  return v
}
