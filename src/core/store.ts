import type { Database, Statement } from 'bun:sqlite'
import { log } from './log'
import { REDACTION_VERSION, type Hit } from './redact'

const CHUNK_TARGET = 4 << 20 // ~4 MiB of raw records per zstd frame: big enough to catch cross-record repetition.
export const ZSTD_LEVEL = 9

export type NewRecord = { key: string; seq: number; bytes: Uint8Array; hits: Hit[] }
export type StoredRecord = { id: number; key: string; seq: number; bytes: Uint8Array }

const sha256 = (b: Uint8Array) => new Bun.CryptoHasher('sha256').update(b).digest() as Uint8Array

/**
 * Buffers redacted records for one source file, skips ones already stored (same key + content hash),
 * and packs the rest into zstd chunks. Call inside a transaction; `flush()` before committing.
 */
export class RecordWriter {
  private pending: (NewRecord & { sha: Uint8Array })[] = []
  private size = 0
  private seen = new Set<string>()
  private exists: Statement
  added = 0
  skipped = 0

  constructor(
    private db: Database,
    private fileId: number,
  ) {
    this.exists = db.prepare('select 1 from records where source_file_id = ? and key = ? and sha256 = ?')
  }

  /** Queues one record unless an identical (key, content) record already exists for this file. */
  add(r: NewRecord) {
    const sha = sha256(r.bytes)
    const id = r.key + '\0' + Buffer.from(sha).toString('hex')
    if (this.seen.has(id) || this.exists.get(this.fileId, r.key, sha)) return void this.skipped++
    this.seen.add(id)
    this.pending.push({ ...r, sha })
    this.size += r.bytes.length
    if (this.size >= CHUNK_TARGET) this.flush()
  }

  /** Compresses queued records into one chunk and inserts their index rows. */
  flush() {
    if (!this.pending.length) return
    const raw = Buffer.concat(this.pending.map((r) => r.bytes))
    const data = Bun.zstdCompressSync(raw, { level: ZSTD_LEVEL })
    const chunkId = Number(
      this.db.prepare('insert into chunks (data, raw_size, n) values (?, ?, ?)').run(data, raw.length, this.pending.length).lastInsertRowid,
    )
    const ins = this.db.prepare(
      `insert into records (source_file_id, key, seq, sha256, chunk_id, off, len, observed_at, redaction_version)
       values (?, ?, ?, ?, ?, ?, ?, ?, ?)`,
    )
    const insHit = this.db.prepare('insert into redactions (record_id, rule, tag) values (?, ?, ?)')
    const now = Date.now()
    let off = 0
    for (const r of this.pending) {
      const id = ins.run(this.fileId, r.key, r.seq, r.sha, chunkId, off, r.bytes.length, now, REDACTION_VERSION).lastInsertRowid
      for (const h of r.hits) insHit.run(id, h.rule, h.tag)
      off += r.bytes.length
    }
    log.debug('store', 'chunk written', { chunkId, records: this.pending.length, raw: raw.length, stored: data.length })
    this.added += this.pending.length
    this.pending = []
    this.size = 0
  }
}

/**
 * Reads every stored record of a source file in source order (seq, then arrival).
 * Keeps a few decompressed chunks cached, since records of one file are mostly contiguous.
 */
export function readRecords(db: Database, fileId: number): StoredRecord[] {
  const cache = new Map<number, Buffer>()
  const chunk = db.prepare('select data from chunks where id = ?')
  const rows = db
    .query('select id, key, seq, chunk_id, off, len from records where source_file_id = ? order by seq, id')
    .all(fileId) as { id: number; key: string; seq: number; chunk_id: number; off: number; len: number }[]
  return rows.map((r) => {
    let buf = cache.get(r.chunk_id)
    if (!buf) {
      buf = Buffer.from(Bun.zstdDecompressSync((chunk.get(r.chunk_id) as { data: Uint8Array }).data))
      if (cache.size >= 8) cache.delete(cache.keys().next().value!)
      cache.set(r.chunk_id, buf)
    }
    return { id: r.id, key: r.key, seq: r.seq, bytes: buf.subarray(r.off, r.off + r.len) }
  })
}

/** Keeps only the newest stored version of each key (rows that were updated in place at the source). */
export const latestByKey = (records: StoredRecord[]) => [...new Map(records.map((r) => [r.key, r])).values()].sort((a, b) => a.seq - b.seq || a.id - b.id)
