import { appendFileSync, mkdirSync } from 'node:fs'
import { dirname } from 'node:path'

/** Minimal leveled logger. Writes one line per event to stderr (or a file); level set by LOG_LEVEL (debug|info|warn|error). */
const LEVELS = { debug: 10, info: 20, warn: 30, error: 40 } as const
type Level = keyof typeof LEVELS
type Fn = (scope: string, msg: string, data?: Record<string, unknown>) => void

const min = LEVELS[process.env.LOG_LEVEL as Level] ?? LEVELS.info
let file: string | undefined
let sink: ((level: Level, ...a: Parameters<Fn>) => void) | undefined

/** Also passes every written log line to `fn` (used to forward logs and errors to Sentry). */
export const onLog = (fn: typeof sink) => (sink = fn)

/** Appends every later log line to `path` instead of stderr (for services that have no console, e.g. on Windows). */
export const logTo = (path: string) => (mkdirSync(dirname(path), { recursive: true }), (file = path))

export const log = Object.fromEntries(
  (Object.keys(LEVELS) as Level[]).map((level) => [
    level,
    ((scope, msg, data) => {
      if (LEVELS[level] < min) return
      const extra = data ? ' ' + JSON.stringify(data, (_, v) => (v instanceof Error ? (v.stack ?? String(v)) : v)) : ''
      const line = `${new Date().toISOString()} ${level.toUpperCase().padEnd(5)} [${scope}] ${msg}${extra}\n`
      file ? appendFileSync(file, line) : process.stderr.write(line)
      sink?.(level, scope, msg, data)
    }) as Fn,
  ]),
) as Record<Level, Fn>
