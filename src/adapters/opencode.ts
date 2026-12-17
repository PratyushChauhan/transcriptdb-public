import { latestByKey } from '../core/store'
import { json, str, type Adapter, type Message, type Part, type Session } from '../core/normalize'
import { find } from './util'

const parse = (v: unknown) => (typeof v === 'string' ? JSON.parse(v) : (v ?? {}))

/** Maps one OpenCode part (v1 `part.data` or v2 content item) to normalized parts. */
function parts(p: any): Part[] {
  switch (p.type) {
    case 'text':
      return [{ kind: 'text', text: p.text, data: p.synthetic ? { synthetic: true } : undefined }]
    case 'reasoning':
      return [{ kind: 'reasoning', text: p.text || null, opaque: !p.text }]
    case 'tool': {
      const st = p.state ?? {}
      const input = st.input ?? p.input
      const out = st.output ?? st.error ?? p.output ?? p.result
      const call: Part = { kind: 'tool_call', toolName: p.tool ?? p.name, toolCallId: p.callID ?? p.id, text: str(input), data: input }
      return out === undefined ? [call] : [call, { kind: 'tool_result', toolName: p.tool ?? p.name, toolCallId: p.callID ?? p.id, text: str(out), data: { status: st.status, title: st.title } }]
    }
    case 'file':
      return [{ kind: 'file', data: { mime: p.mime, filename: p.filename, url: String(p.url ?? '').startsWith('data:') ? undefined : p.url } }]
    case 'compaction':
      return [{ kind: 'summary', text: str(p.summary ?? null), data: p }]
    case 'subtask':
      return [{ kind: 'data', text: p.prompt ?? null, data: p }]
    case 'step-start':
    case 'step-finish':
      return [] // usage is folded into the message
    default:
      return [{ kind: 'data', data: p }]
  }
}

/**
 * OpenCode: one SQLite db holding every session. v1 schema (session/message/part) is primary; sessions that
 * exist only in the v2 schema (session_v2/session_message) are normalized from there. Credential and account
 * tables are never captured.
 */
export const opencode: Adapter = {
  name: 'opencode',
  agent: 'opencode',
  discover: (home) =>
    find(home, 'sqlite', ['.local/share/opencode/opencode.db'], {
      tables: ['project', 'session', 'message', 'part', 'todo', 'session_v2', 'session_message', 'session_part'],
      // The opencode server bumps a project's time_active whenever a client connects; alone it is not new content.
      ignore: { project: ['time_active'] },
    }),
  normalize(records) {
    const rows: Record<string, any[]> = {}
    for (const r of latestByKey(records)) {
      const o = json(r)
      if (o) (rows[o.t] ??= []).push({ ...o.r, __rid: r.id })
    }
    const byTime = (a: any, b: any) => a.time_created - b.time_created || String(a.id).localeCompare(String(b.id))
    const partsByMsg = Map.groupBy((rows.part ?? []).sort(byTime), (p) => p.message_id)
    const msgsBySession = Map.groupBy((rows.message ?? []).sort(byTime), (m) => m.session_id)
    const v2BySession = Map.groupBy((rows.session_message ?? []).sort((a, b) => a.seq - b.seq), (m) => m.session_id)
    const sessions: Session[] = []
    const base = (s: any): Session => ({
      externalId: s.id,
      parentExternalId: s.parent_id ?? undefined,
      cwd: s.directory,
      title: s.title ?? undefined,
      agentVersion: s.version,
      startedAt: s.time_created,
      endedAt: s.time_updated,
      meta: { slug: s.slug, projectId: s.project_id },
      messages: [],
    })
    for (const s of rows.session ?? []) {
      const out = base(s)
      for (const m of msgsBySession.get(s.id) ?? []) {
        const d = parse(m.data)
        const ps = (partsByMsg.get(m.id) ?? []).map((p) => parse(p.data))
        const finish = ps.filter((p) => p.type === 'step-finish')
        out.messages.push({
          role: d.role,
          externalId: m.id,
          parentExternalId: d.parentID ?? null,
          model: d.modelID ?? d.model?.modelID,
          createdAt: m.time_created,
          usage: d.tokens ?? (finish.length ? finish.map((p) => p.tokens) : undefined),
          meta: { agent: d.agent, provider: d.providerID ?? d.model?.providerID, cost: d.cost },
          recordId: m.__rid,
          parts: ps.flatMap(parts),
        } as Message)
      }
      out.model = out.messages.findLast((m) => m.model)?.model
      sessions.push(out)
    }
    const v1 = new Set((rows.session ?? []).map((s) => s.id))
    for (const s of (rows.session_v2 ?? []).filter((s) => !v1.has(s.id))) {
      const out = base(s)
      out.meta = { ...(out.meta as object), v2: true, cost: s.cost }
      for (const m of v2BySession.get(s.id) ?? []) {
        const d = parse(m.data)
        const ps: Part[] = [...(d.text ? [{ kind: (m.type === 'system' ? 'system' : 'text') as Part['kind'], text: d.text }] : []), ...(d.content ?? []).flatMap(parts)]
        out.messages.push({ role: m.type, externalId: m.id, model: d.model?.id, createdAt: m.time_created, usage: d.tokens, recordId: m.__rid, parts: ps })
      }
      out.model = out.messages.findLast((m) => m.model)?.model
      sessions.push(out)
    }
    return sessions
  },
}

/** OpenCode per-session diff files, kept raw. */
export const opencodeFiles: Adapter = {
  name: 'opencode-files',
  agent: 'opencode',
  discover: (home) => find(home, 'file', ['.local/share/opencode/storage/session_diff/**/*.json']),
}
