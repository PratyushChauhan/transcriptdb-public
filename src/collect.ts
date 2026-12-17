import { existsSync } from 'node:fs'
import { platform } from 'node:os'
import { capture, type Sink } from './core/capture'
import { load, save, STATE_DIR, type CollectorConfig, type CollectorState } from './core/config'
import { log } from './core/log'
import type { Adapter, Source } from './core/normalize'
import { KEY_PATH } from './core/redact'
import type { NewRecord } from './core/store'
import type { Batch } from './ingest'

const BATCH_BYTES = 8 << 20

/** Buffers one source's redacted records and uploads them in ~8 MB zstd-compressed batches. */
class Uploader implements Sink {
  private records: Batch['records'] = []
  private size = 0
  sent = 0

  constructor(
    private cfg: CollectorConfig,
    private source: Batch['source'],
  ) {}

  async add(r: NewRecord) {
    this.records.push({ key: r.key, seq: r.seq, data: Buffer.from(r.bytes).toString('base64'), hits: r.hits })
    this.size += r.bytes.length
    if (this.size >= BATCH_BYTES) await this.send(false)
  }

  /** Sends the final batch (which commits the cursor server-side) if anything was captured. */
  async finish(cursor: unknown) {
    if (this.sent || this.records.length) await this.send(true, cursor)
  }

  private async send(final: boolean, cursor?: unknown) {
    const batch: Batch = { os: platform(), source: this.source, records: this.records, cursor, final }
    const body = Bun.zstdCompressSync(Buffer.from(JSON.stringify(batch)), { level: 3 })
    const res = await fetch(new URL('/v1/ingest', this.cfg.server), {
      method: 'POST',
      headers: { authorization: `Bearer ${this.cfg.token}`, 'content-type': 'application/json', 'x-tdb-encoding': 'zstd' },
      body: new Uint8Array(body),
    })
    if (!res.ok) throw new Error(`server ${res.status}: ${(await res.text()).slice(0, 300)}`)
    const out = (await res.json()) as { added: number; skipped: number }
    log.debug('collect', 'batch sent', { path: this.source.path, records: this.records.length, bytes: body.length, final, ...out })
    this.sent += this.records.length
    this.records = []
    this.size = 0
  }
}

/**
 * Runs one collection pass: captures new records from every discovered source (redacting locally), uploads
 * them, and commits each source's cursor locally only after the server acknowledged its final batch.
 *
 * Returns:
 *   Counts of sources seen, sources that uploaded records, records sent, and failures (with their errors).
 *   The same result goes to the server as a heartbeat; `every` (seconds, 0 for a one-off) tells it when to
 *   expect the next one.
 */
export async function collectOnce(cfg: CollectorConfig, adapters: Adapter[], home: string, every = 0) {
  if (!existsSync(KEY_PATH)) throw new Error(`no redaction key at ${KEY_PATH}; run "transcriptdb setup" with the server's key first`)
  const state = load<CollectorState>('collector-state.json', { cursors: {} }, STATE_DIR)
  const t = { sources: 0, uploaded: 0, records: 0, failed: 0, errors: [] as { path: string; error: string }[] }
  for (const a of adapters) {
    for (const src of a.discover(home, platform())) {
      t.sources++
      const up = new Uploader(cfg, { ...(src as Source), adapter: a.name })
      try {
        const cursor = await capture(src.kind, src.path, (state.cursors[src.path] as never) ?? null, up, src.tables, src.ignore)
        await up.finish(cursor)
        state.cursors[src.path] = cursor
        save('collector-state.json', state, STATE_DIR)
        if (up.sent) (t.uploaded++, (t.records += up.sent))
      } catch (e) {
        const error = String((e as Error)?.message ?? e)
        t.failed++, t.errors.push({ path: src.path, error })
        log.error('collect', 'source failed; will retry next pass', { adapter: a.name, path: src.path, error })
      }
    }
  }
  log.info('collect', 'pass done', { ...t, errors: t.errors.length })
  const hb = await fetch(new URL('/v1/heartbeat', cfg.server), {
    method: 'POST',
    headers: { authorization: `Bearer ${cfg.token}`, 'content-type': 'application/json' },
    body: JSON.stringify({ ...t, every, errors: t.errors.slice(0, 20) }),
  }).catch((e) => e as Error)
  // Older servers answer 404; the heartbeat is only for the flow view and alerts, so never fail the pass on it.
  if (!(hb instanceof Response && hb.ok)) log.warn('collect', 'heartbeat not accepted', { status: hb instanceof Response ? hb.status : String(hb) })
  return t
}
