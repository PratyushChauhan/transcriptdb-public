import * as Sentry from '@sentry/bun'
import { hostname } from 'node:os'
import { load, type ServerConfig } from './config'
import { log, onLog } from './log'
import { redactJson } from './redact'

let on = false

/**
 * Starts Sentry on the server when a DSN is set ($SENTRY_DSN or `sentryDsn` in server.json).
 *
 * - Errors: every `log.error` becomes an issue, grouped by scope, message, host and adapter; uncaught errors too.
 * - Logs: every log line at or above LOG_LEVEL goes to Sentry Logs with its fields as attributes.
 * - Tracing: Bun.serve requests at $SENTRY_TRACES_SAMPLE_RATE (default 0.1); the flow view's polling is not traced.
 * - Privacy: no request bodies (uploads carry transcripts), headers (tokens), query strings or user info, and every
 *   event and log passes through the redaction rules before it leaves the machine.
 *
 * Returns:
 *   Whether Sentry is on.
 */
export function initSentry(release: string): boolean {
  const dsn = process.env.SENTRY_DSN ?? load<ServerConfig>('server.json', { tokens: {} }).sentryDsn
  if (!dsn) return (log.info('sentry', 'off: no SENTRY_DSN or sentryDsn in server.json'), false)
  const rate = Number(process.env.SENTRY_TRACES_SAMPLE_RATE ?? 0.1)
  const scrub = <T>(v: T): T => JSON.parse(redactJson(JSON.stringify(v)).text)
  Sentry.init({
    dsn,
    release: `transcriptdb@${release}`,
    environment: process.env.SENTRY_ENVIRONMENT ?? 'production',
    serverName: hostname(),
    tracesSampler: ({ name }) => (/\/v1\/(flow|health)|^GET \/$/.test(name) ? 0 : rate),
    dataCollection: { userInfo: false, httpHeaders: false, httpBodies: [], urlQueryParams: false, cookies: false },
    beforeSend: scrub,
    beforeSendLog: scrub,
  })
  onLog((level, scope, msg, data) => {
    const attrs = { scope, ...Object.fromEntries(Object.entries(data ?? {}).map(([k, v]) => [k, v instanceof Error ? (v.stack ?? String(v)) : typeof v === 'object' ? JSON.stringify(v) : v])) }
    Sentry.logger[level](`[${scope}] ${msg}`, attrs)
    if (level !== 'error') return
    const ctx = { tags: { scope, host: String(data?.host ?? hostname()), adapter: String(data?.adapter ?? '') }, extra: data }
    // A real Error keeps its stack trace; anything else becomes a message grouped by where it was logged.
    if (data?.error instanceof Error) Sentry.captureException(data.error, ctx)
    else Sentry.captureMessage(`[${scope}] ${msg}`, { ...ctx, level: 'error', fingerprint: [scope, msg, ctx.tags.host, ctx.tags.adapter] })
  })
  log.info('sentry', 'on', { release, tracesSampleRate: rate })
  return (on = true)
}

/**
 * Sends a Sentry cron check-in for one recurring job (a collector pass or the server's local ingest pass).
 * Sentry creates the monitor on first use and opens an issue after two missed or failed passes.
 *
 * Args:
 *   slug: Monitor name, e.g. `collect-windows-desktop`.
 *   ok: Whether the pass had no failures.
 *   everyMin: Expected minutes between passes.
 */
export function checkIn(slug: string, ok: boolean, everyMin: number) {
  if (!on || everyMin <= 0) return
  const m = Math.max(1, Math.round(everyMin))
  Sentry.captureCheckIn({ monitorSlug: slug, status: ok ? 'ok' : 'error' }, { schedule: { type: 'interval', value: m, unit: 'minute' }, checkinMargin: m, maxRuntime: 60, failureIssueThreshold: 2, recoveryThreshold: 1 })
}
