import { json, str, ts, type Adapter, type Message, type Part, type Session } from '../core/normalize'
import { find } from './util'

/** Maps one Gemini CLI chat message to a normalized message. */
function message(m: any, recordId: number): Message {
  const parts: Part[] = []
  const content = m.content
  if (typeof content === 'string') parts.push({ kind: 'text', text: content })
  else if (Array.isArray(content)) parts.push(...content.map((c: any): Part => (c.text !== undefined ? { kind: 'text', text: c.text } : { kind: 'data', data: c })))
  for (const t of m.thoughts ?? []) parts.unshift({ kind: 'reasoning', text: [t.subject, t.description].filter(Boolean).join(': ') || null })
  for (const c of m.toolCalls ?? []) {
    parts.push({ kind: 'tool_call', toolName: c.name, toolCallId: c.id, text: str(c.args), data: c.args })
    if (c.result !== undefined) parts.push({ kind: 'tool_result', toolName: c.name, toolCallId: c.id, text: str(c.result), data: { status: c.status } })
  }
  return { role: m.type === 'gemini' ? 'assistant' : m.type, externalId: m.id, model: m.model, createdAt: ts(m.timestamp), usage: m.tokens, recordId, parts }
}

/**
 * Gemini CLI: ~/.gemini/tmp/<projectHash>/chats/session-*.json (whole file rewritten on save; the newest stored
 * version wins) or session-*.jsonl (a header line, message lines, and `$set` metadata updates).
 */
export const gemini: Adapter = {
  name: 'gemini',
  agent: 'gemini',
  discover: (home) => [...find(home, 'file', ['.gemini/tmp/*/chats/*.json']), ...find(home, 'jsonl', ['.gemini/tmp/*/chats/*.jsonl'])],
  normalize(records, src) {
    const s: Session = { externalId: src.path.split('/').pop()!.replace(/\.jsonl?$/, ''), messages: [] }
    const head = (o: any) => {
      s.externalId = o.sessionId ?? s.externalId
      s.startedAt = ts(o.startTime) ?? s.startedAt
      s.endedAt = ts(o.lastUpdated) ?? s.endedAt
      s.meta = { projectHash: o.projectHash }
    }
    if (src.path.endsWith('.json')) {
      const last = records.at(-1)
      const o = last && json(last)
      if (!o) return []
      head(o)
      s.messages = (o.messages ?? []).map((m: any) => message(m, last!.id))
    } else {
      const seen = new Map<string, Message>()
      for (const r of records) {
        const o = json(r)
        if (!o) continue
        if (o.$set || o.sessionId) head(o.$set ?? o)
        else if (o.type) seen.set(o.id ?? String(r.id), message(o, r.id))
      }
      s.messages = [...seen.values()]
    }
    s.model = s.messages.findLast((m) => m.model)?.model
    return [s]
  },
}

/** Prompt histories (what was typed, per agent). Raw-only: the transcripts hold the same prompts in context. */
export const history: Adapter = {
  name: 'history',
  agent: 'history',
  discover: (home) => [
    ...find(home, 'jsonl', ['.claude/history.jsonl', '.codex/history.jsonl', '.codex/session_index.jsonl']),
    ...find(home, 'file', ['.config/cursor/prompt_history.json', '.cursor/prompt_history.json', '.gemini/history/**/*']),
  ],
}
