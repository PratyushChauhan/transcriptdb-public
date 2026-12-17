#!/usr/bin/env bun
import { existsSync, readFileSync, writeFileSync } from 'node:fs'
import { homedir } from 'node:os'
import { parseArgs } from 'node:util'
import { ADAPTERS } from './adapters'
import { collectOnce } from './collect'
import { addToken, createOnboarding, DEFAULT_PORT, load, save, type CollectorConfig, type ServerConfig } from './core/config'
import { DEFAULT_DB, openDb } from './core/db'
import { log, logTo } from './core/log'
import { KEY_PATH, redactText } from './core/redact'
import { readRecords } from './core/store'
import { ingest, rebuild, rescrub } from './ingest'
import { installService } from './service'

const USAGE = `transcriptdb <command> [options]

  ingest   [--adapter a,b] [--home DIR]   capture new records from this machine and normalize them
  rebuild  [--adapter a,b]                re-derive sessions/messages/parts from the raw archive
  stats                                   per-adapter counts, storage and redactions
  search   <fts query> [--limit N]        full-text search over message parts
  verify                                  check chunk/record integrity and scan for unredacted secrets
  rescrub  [--dry-run]                    re-redact records stored under older rules (stop serve first; VACUUM after)

server (archlinux):
  serve    [--port ${DEFAULT_PORT}] [--host 127.0.0.1] [--every 300]   accept collector uploads + ingest this machine
  token    add <hostname> | list          per-machine upload tokens
  key                                     print the redaction key (collectors need the same one)
  onboard  <hostname> [--server URL]     token + one-time setup script URL for a new machine

collector (other machines):
  setup    --server URL --token T --key HEX   write collector config and redaction key
  collect  [--every SECONDS]              upload new records once, or forever every N seconds

  install-service serve|collect           run as a systemd user unit / launchd agent / Windows logon entry

  --db PATH   database (default ${DEFAULT_DB})
  --log FILE  append logs to FILE instead of stderr`

const { values: opt, positionals } = parseArgs({
  allowPositionals: true,
  options: {
    db: { type: 'string' }, adapter: { type: 'string' }, home: { type: 'string' }, limit: { type: 'string' }, help: { type: 'boolean', short: 'h' },
    port: { type: 'string' }, host: { type: 'string' }, every: { type: 'string' }, server: { type: 'string' }, token: { type: 'string' },
    key: { type: 'string' }, force: { type: 'boolean' }, 'dry-run': { type: 'boolean' }, log: { type: 'string' },
  },
})
if (opt.log) logTo(opt.log)
const [cmd, ...rest] = positionals
if (!cmd || opt.help) {
  console.log(USAGE)
  process.exit(cmd ? 0 : 1)
}
const only = opt.adapter?.split(',')
const adapters = ADAPTERS.filter((a) => !only || only.includes(a.name))
// Collector-side commands never open the archive database.
const db = ['setup', 'collect', 'token', 'key', 'install-service', 'onboard'].includes(cmd) ? (undefined as never) : openDb(opt.db)
const fmt = (n: number) => (n >= 1 << 30 ? `${(n / (1 << 30)).toFixed(2)} GB` : `${(n / (1 << 20)).toFixed(1)} MB`)

switch (cmd) {
  case 'ingest': {
    const unknown = only?.filter((n) => !ADAPTERS.some((a) => a.name === n))
    if (unknown?.length) throw new Error(`unknown adapter(s): ${unknown.join(', ')}`)
    const started = performance.now()
    const t = await ingest(db, adapters, opt.home ?? homedir())
    log.info('ingest', 'finished', { ...t, s: +((performance.now() - started) / 1000).toFixed(1) })
    process.exitCode = t.failed ? 1 : 0
    break
  }
  case 'rebuild':
    process.exitCode = (await rebuild(db, only)).failed ? 1 : 0
    break
  case 'rescrub':
    await rescrub(db, opt['dry-run'])
    break
  case 'serve': {
    const { serve } = await import('./server')
    serve(db, { port: Number(opt.port ?? DEFAULT_PORT), host: opt.host ?? '127.0.0.1', every: Number(opt.every ?? 300) })
    break
  }
  case 'token':
    if (rest[0] === 'add' && rest[1]) {
      console.log(addToken(rest[1]))
      log.info('token', 'created; it is shown only once', { host: rest[1] })
    } else if (rest[0] === 'list') console.log(Object.values(load<ServerConfig>('server.json', { tokens: {} }).tokens).join('\n'))
    else throw new Error('usage: token add <hostname> | token list')
    break
  case 'onboard': {
    if (!rest[0]) throw new Error('usage: onboard <hostname> [--server URL]')
    if (!existsSync(KEY_PATH)) throw new Error(`no redaction key at ${KEY_PATH}`)
    let server = opt.server
    if (!server) {
      const st = JSON.parse(await new Response(Bun.spawn(['tailscale', 'status', '--json']).stdout).text())
      server = `https://${String(st.Self.DNSName).replace(/\.$/, '')}:${DEFAULT_PORT}`
    }
    const code = createOnboarding(rest[0], server, readFileSync(KEY_PATH, 'utf8').trim())
    console.log(`macOS/Linux:  curl -fsSL ${server}/v1/onboard/${code}.sh | sh`)
    console.log(`Windows:      irm ${server}/v1/onboard/${code}.ps1 | iex`)
    console.log('One-time and valid for 24 hours; fetching either variant deletes both.')
    break
  }
  case 'key':
    if (!existsSync(KEY_PATH)) throw new Error(`no redaction key at ${KEY_PATH}; run ingest once to create it`)
    console.log(readFileSync(KEY_PATH, 'utf8').trim())
    break
  case 'setup': {
    if (!opt.server || !opt.token || !opt.key || !/^[0-9a-f]{64}$/.test(opt.key)) throw new Error('usage: setup --server URL --token T --key <64 hex chars>')
    if (existsSync(KEY_PATH) && readFileSync(KEY_PATH, 'utf8').trim() !== opt.key && !opt.force)
      throw new Error(`a different redaction key already exists at ${KEY_PATH}; pass --force to replace it`)
    save('collector.json', { server: opt.server, token: opt.token } satisfies CollectorConfig)
    const { mkdirSync } = await import('node:fs')
    mkdirSync(KEY_PATH.replace(/[\\/][^\\/]+$/, ''), { recursive: true })
    writeFileSync(KEY_PATH, opt.key, { mode: 0o600 })
    const health = await fetch(new URL('/v1/health', opt.server)).then((r) => r.json()).catch((e) => ({ error: String(e) }))
    log.info('setup', 'collector configured', { server: opt.server, health })
    break
  }
  case 'collect': {
    const cfg = load<CollectorConfig | null>('collector.json', null)
    if (!cfg) throw new Error('not configured; run "transcriptdb setup" first')
    if (opt.server) cfg.server = opt.server
    const every = Number(opt.every ?? 0)
    for (;;) {
      const t = await collectOnce(cfg, adapters, opt.home ?? homedir(), every).catch((e) => (log.error('collect', 'pass failed', { error: String(e) }), { failed: 1 }))
      if (!every) {
        process.exitCode = t.failed ? 1 : 0
        break
      }
      await Bun.sleep(every * 1000)
    }
    break
  }
  case 'install-service': {
    const mode = rest[0]
    if (mode !== 'serve' && mode !== 'collect') throw new Error('usage: install-service serve|collect')
    await installService(mode, mode === 'serve' ? ['serve', '--every', opt.every ?? '300'] : ['collect', '--every', opt.every ?? '300'])
    break
  }
  case 'stats': {
    console.table(
      db
        .query(
          `select f.adapter, count(distinct f.id) files,
             (select count(*) from records r join source_files x on x.id = r.source_file_id where x.adapter = f.adapter) records,
             (select sum(len) from records r join source_files x on x.id = r.source_file_id where x.adapter = f.adapter) raw_bytes,
             (select count(*) from sessions s join source_files x on x.id = s.source_file_id where x.adapter = f.adapter) sessions,
             (select count(*) from messages m join sessions s on s.id = m.session_id join source_files x on x.id = s.source_file_id where x.adapter = f.adapter) messages
           from source_files f group by f.adapter order by raw_bytes desc`,
        )
        .all()
        .map((r: any) => ({ ...r, raw_bytes: fmt(r.raw_bytes ?? 0) })),
    )
    const s = db.query('select sum(raw_size) raw, sum(length(data)) stored, count(*) chunks from chunks').get() as any
    const page = db.query('select page_count * page_size b from pragma_page_count(), pragma_page_size()').get() as any
    console.log(`archive: ${fmt(s.raw ?? 0)} raw -> ${fmt(s.stored ?? 0)} in ${s.chunks} zstd chunks; db file ${fmt(page.b)}`)
    console.table(db.query('select rule, count(*) n, count(distinct tag) distinct_secrets from redactions group by rule order by n desc').all())
    break
  }
  case 'search': {
    const q = rest.join(' ')
    if (!q) throw new Error('search needs a query')
    const rows = db
      .query(
        `select s.agent, s.external_id, s.title, s.cwd, m.role, m.created_at, p.kind,
           snippet(parts_fts, 0, char(27) || '[1;33m', char(27) || '[0m', ' ... ', 24) snip
         from parts_fts join parts p on p.id = parts_fts.rowid join messages m on m.id = p.message_id
         join sessions s on s.id = m.session_id where parts_fts match ? order by rank limit ?`,
      )
      .all(q, Number(opt.limit ?? 20)) as any[]
    for (const r of rows)
      console.log(`\x1b[36m${r.agent}\x1b[0m ${r.external_id} ${r.created_at ? new Date(r.created_at).toISOString().slice(0, 16) : ''} ${r.role}/${r.kind}  ${r.title ?? r.cwd ?? ''}\n  ${String(r.snip).replace(/\s+/g, ' ')}\n`)
    console.log(`${rows.length} result(s)`)
    break
  }
  case 'verify': {
    let bad = 0
    const chunks = db.query('select id, raw_size from chunks').all() as { id: number; raw_size: number }[]
    const recs = db.prepare('select sha256, off, len from records where chunk_id = ?')
    const data = db.prepare('select data from chunks where id = ?')
    let nrec = 0
    for (const c of chunks) {
      const buf = Bun.zstdDecompressSync((data.get(c.id) as any).data)
      if (buf.length !== c.raw_size) bad++, log.error('verify', 'chunk size mismatch', { chunk: c.id })
      for (const r of recs.all(c.id) as any[]) {
        nrec++
        const h = new Bun.CryptoHasher('sha256').update(buf.subarray(r.off, r.off + r.len)).digest('hex')
        if (h !== Buffer.from(r.sha256).toString('hex')) bad++, log.error('verify', 'record hash mismatch', { chunk: c.id, off: r.off })
      }
    }
    log.info('verify', 'archive integrity', { chunks: chunks.length, records: nrec, failures: bad })
    const leaks: Record<string, number> = {}
    for (const p of db.query("select id, text from parts where text is not null and text != ''").iterate() as Iterable<{ id: number; text: string }>)
      for (const h of redactText(p.text).hits) {
        leaks[h.rule] = (leaks[h.rule] ?? 0) + 1
        if (leaks[h.rule]! <= 3) log.warn('verify', 'unredacted secret pattern in normalized text', { part: p.id, rule: h.rule })
      }
    log.info('verify', 'secret scan of normalized text', { leaks })
    let drift = 0
    for (const f of db.query('select f.id, f.adapter, f.path, count(s.id) n from source_files f left join sessions s on s.source_file_id = f.id group by f.id order by random() limit 25').all() as any[]) {
      const a = ADAPTERS.find((x) => x.name === f.adapter)
      if (!a?.normalize) continue
      const n = a.normalize(readRecords(db, f.id), { path: f.path }).length
      if (n !== f.n) drift++, log.error('verify', 'normalize drift (stored sessions != fresh normalize)', { path: f.path, stored: f.n, fresh: n })
    }
    log.info('verify', 'normalization spot-check', { sampled: 25, drift })
    process.exitCode = bad || drift || Object.keys(leaks).length ? 1 : 0
    break
  }
  default:
    console.log(USAGE)
    process.exitCode = 1
}
