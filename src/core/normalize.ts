import type { Database } from 'bun:sqlite'
import type { SourceKind } from './capture'
import type { StoredRecord } from './store'

export type PartKind = 'text' | 'reasoning' | 'tool_call' | 'tool_result' | 'image' | 'file' | 'system' | 'summary' | 'data'
export type Part = { kind: PartKind; text?: string | null; toolName?: string; toolCallId?: string; data?: unknown; opaque?: boolean }
export type Message = {
  role: string
  externalId?: string
  parentExternalId?: string | null
  model?: string
  createdAt?: number
  usage?: unknown
  meta?: unknown
  recordId?: number
  parts: Part[]
}
export type Session = {
  externalId: string
  parentExternalId?: string
  cwd?: string
  gitBranch?: string
  title?: string
  model?: string
  agentVersion?: string
  startedAt?: number
  endedAt?: number
  meta?: unknown
  messages: Message[]
}
/** `ignore`: sqlite columns left out per table, for values that change without new content (e.g. a last-active time). */
export type Source = { path: string; kind: SourceKind; tables?: string[]; ignore?: Record<string, string[]> }
export type Adapter = {
  /** Unique adapter id, stored on source_files. */
  name: string
  /** Agent label for normalized sessions. */
  agent: string
  /** Lists sources under `home` for the given platform. Paths that don't exist are simply not returned. */
  discover(home: string, platform: NodeJS.Platform): Source[]
  /** Turns all stored records of one source into sessions. Must be deterministic. Omitted = raw-only source. */
  normalize?(records: StoredRecord[], src: { path: string }): Session[]
}

const decoder = new TextDecoder()
/** Parses a record as JSON, returning undefined for non-JSON records. */
export function json<T = any>(r: StoredRecord): T | undefined {
  try {
    return JSON.parse(decoder.decode(r.bytes))
  } catch {
    return undefined
  }
}
export const str = (v: unknown) => (v == null ? null : typeof v === 'string' ? v : JSON.stringify(v))
export const ts = (v: unknown) => (typeof v === 'number' ? v : typeof v === 'string' ? Date.parse(v) || undefined : undefined)
const j = (v: unknown) => (v === undefined ? null : JSON.stringify(v))

/**
 * Replaces every normalized row derived from one source file. Call inside a transaction.
 *
 * Returns:
 *   Counts of inserted sessions, messages and parts.
 */
export function replaceSessions(db: Database, fileId: number, agent: string, sessions: Session[]) {
  db.prepare('delete from sessions where source_file_id = ?').run(fileId)
  const insS = db.prepare(
    `insert into sessions (source_file_id, agent, external_id, parent_external_id, cwd, git_branch, title, model,
       agent_version, started_at, ended_at, meta) values (?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?, ?)`,
  )
  const insM = db.prepare(
    `insert into messages (session_id, seq, external_id, parent_external_id, role, model, created_at, usage, meta, record_id)
     values (?, ?, ?, ?, ?, ?, ?, ?, ?, ?)`,
  )
  const insP = db.prepare(
    'insert into parts (message_id, idx, kind, tool_name, tool_call_id, text, data, opaque) values (?, ?, ?, ?, ?, ?, ?, ?)',
  )
  const n = { sessions: 0, messages: 0, parts: 0 }
  for (const s of sessions) {
    const times = s.messages.map((m) => m.createdAt).filter((t): t is number => !!t)
    const sid = insS.run(
      fileId, agent, s.externalId, s.parentExternalId ?? null, s.cwd ?? null, s.gitBranch ?? null, s.title ?? null,
      s.model ?? null, s.agentVersion ?? null, s.startedAt ?? (times.length ? times.reduce((a, b) => Math.min(a, b)) : null),
      s.endedAt ?? (times.length ? times.reduce((a, b) => Math.max(a, b)) : null), j(s.meta),
    ).lastInsertRowid
    n.sessions++
    s.messages.forEach((m, seq) => {
      const mid = insM.run(
        sid, seq, m.externalId ?? null, m.parentExternalId ?? null, m.role, m.model ?? null, m.createdAt ?? null,
        j(m.usage), j(m.meta), m.recordId ?? null,
      ).lastInsertRowid
      n.messages++
      m.parts.forEach((p, idx) => {
        insP.run(mid, idx, p.kind, p.toolName ?? null, p.toolCallId ?? null, p.text ?? null, j(p.data), p.opaque ? 1 : 0)
        n.parts++
      })
    })
  }
  return n
}
