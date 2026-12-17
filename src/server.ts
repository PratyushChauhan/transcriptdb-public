import type { Database } from 'bun:sqlite'
import { existsSync } from 'node:fs'
import { homedir, hostname } from 'node:os'
import { join } from 'node:path'
import { ADAPTERS } from './adapters'
import { DIST_DIR, hashToken, load, takeOnboarding, type ServerConfig } from './core/config'
import { log } from './core/log'
import { checkIn, initSentry } from './core/sentry'
import { flowSnapshot, noteBatch, passes, type Pass } from './flow'
import { applyBatch, ingest, type Batch } from './ingest'
import flowHtml from './ui/flow.html' with { type: 'text' }

const VERSION = '0.1.0'
const json = (v: unknown, status = 200) => Response.json(v, { status })

/**
 * Starts the HTTP server collectors upload to, and optionally a local ingest loop for this machine.
 * Binds to localhost by default; expose it to the tailnet with `tailscale serve`.
 *
 * Routes:
 *   GET  /v1/health        liveness + version (no auth)
 *   GET  /v1/dist/<file>   collector binaries from DIST_DIR (no auth; they contain no secrets)
 *   GET  /v1/onboard/<code>.sh|.ps1  one-time setup script (deleted on first fetch, 24h expiry)
 *   POST /v1/ingest        one Batch, zstd-compressed when `x-tdb-encoding: zstd`; Bearer token required
 *   POST /v1/heartbeat     a collector's pass result (Pass); Bearer token required
 *   GET  /                 flow view: where data is and whether each step works (reads GET /v1/flow)
 *   GET  /v1/flow          data for the flow view: counts, names and paths only (no auth; tailnet only)
 *
 * Args:
 *   db: Open transcriptdb database.
 *   opts.port, opts.host: Listen address.
 *   opts.every: Seconds between local ingest passes (0 disables).
 */
export function serve(db: Database, opts: { port: number; host: string; every: number }) {
  const sentry = initSentry(VERSION)
  /** Returns the machine a request's Bearer token belongs to, or undefined. */
  const auth = (req: Request) => load<ServerConfig>('server.json', { tokens: {} }).tokens[hashToken(req.headers.get('authorization')?.replace(/^Bearer\s+/i, '') ?? '')]
  const server = Bun.serve({
    port: opts.port,
    hostname: opts.host,
    maxRequestBodySize: 1 << 30,
    async fetch(req) {
      const url = new URL(req.url)
      try {
        if (req.method === 'GET' && url.pathname === '/v1/health') return json({ ok: true, version: VERSION })
        if (req.method === 'GET' && url.pathname === '/') return new Response(flowHtml as unknown as string, { headers: { 'content-type': 'text/html; charset=utf-8' } })
        if (req.method === 'GET' && url.pathname === '/v1/flow') return json(flowSnapshot(db, db.filename, VERSION, sentry))
        if ((req.method === 'GET' || req.method === 'HEAD') && url.pathname.startsWith('/v1/dist/')) {
          const name = url.pathname.slice('/v1/dist/'.length)
          const path = join(DIST_DIR, name)
          return /^[\w.-]+$/.test(name) && existsSync(path) ? new Response(Bun.file(path)) : json({ error: 'not found' }, 404)
        }
        if (req.method === 'GET' && url.pathname.startsWith('/v1/onboard/')) {
          const script = takeOnboarding(url.pathname.slice('/v1/onboard/'.length))
          log.info('serve', script ? 'onboarding script served (now deleted)' : 'onboarding request refused', { ip: server.requestIP(req)?.address })
          return script ? new Response(script, { headers: { 'content-type': 'text/plain' } }) : json({ error: 'not found or expired' }, 404)
        }
        const host = req.method === 'POST' ? auth(req) : undefined
        if (req.method === 'POST' && !host) {
          log.warn('serve', 'rejected request: unknown token', { path: url.pathname, ip: server.requestIP(req)?.address })
          return json({ error: 'unauthorized' }, 401)
        }
        if (host && url.pathname === '/v1/heartbeat') {
          const p = { ...((await req.json()) as Pass), at: Date.now() }
          passes.set(host, p)
          for (const e of p.errors.slice(0, 10)) log.error('collect', 'source failed on collector', { host, ...e })
          checkIn(`collect-${host}`, !p.failed, p.every / 60)
          return json({ ok: true })
        }
        if (host && url.pathname === '/v1/ingest') {
          let body = Buffer.from(await req.arrayBuffer())
          if (req.headers.get('x-tdb-encoding') === 'zstd') body = Buffer.from(Bun.zstdDecompressSync(body))
          const batch = JSON.parse(body.toString('utf8')) as Batch
          const out = await applyBatch(db, host, batch).catch((e) => {
            noteBatch({ host, adapter: batch.source.adapter, records: 0, error: String((e as Error)?.message ?? e) })
            throw e
          })
          noteBatch({ host, adapter: batch.source.adapter, records: out.added })
          if (out.added || batch.final) log.info('serve', 'batch stored', { host, adapter: batch.source.adapter, path: batch.source.path, final: batch.final, ...out })
          return json(out)
        }
        return json({ error: 'not found' }, 404)
      } catch (e) {
        log.error('serve', 'request failed', { path: url.pathname, error: e })
        return json({ error: String((e as Error)?.message ?? e) }, 500)
      }
    },
  })
  log.info('serve', 'listening', { url: server.url.href, every: opts.every })
  if (opts.every > 0)
    void (async () => {
      for (;;) {
        const at = Date.now()
        const t = await ingest(db, ADAPTERS, homedir()).catch((e) => (log.error('serve', 'local ingest pass failed', { error: String(e) }), { sources: 0, added: 0, failed: 1 }))
        passes.set(hostname(), { at, every: opts.every, sources: t.sources, records: t.added, failed: t.failed, errors: [] })
        checkIn(`ingest-${hostname()}`, !t.failed, opts.every / 60)
        await Bun.sleep(opts.every * 1000)
      }
    })()
  return server
}
