import { json, str, ts, type Adapter, type Message, type Part, type Session } from '../core/normalize'
import { find } from './util'

/** Maps one Codex `response_item` payload to a role + parts. Returns null for items with no content. */
function item(p: any): { role: string; parts: Part[] } | null {
  switch (p.type) {
    case 'message':
      return {
        role: p.role,
        parts: (p.content ?? []).map((c: any): Part =>
          c.type === 'input_image' ? { kind: 'image', data: { url: String(c.image_url ?? '').slice(0, 64) } } : { kind: 'text', text: c.text ?? str(c) },
        ),
      }
    case 'function_call':
    case 'custom_tool_call':
    case 'local_shell_call':
      return { role: 'assistant', parts: [{ kind: 'tool_call', toolName: p.name ?? p.type, toolCallId: p.call_id, text: str(p.arguments ?? p.input ?? p.action), data: p.status ? { status: p.status } : undefined }] }
    case 'function_call_output':
    case 'custom_tool_call_output':
      return { role: 'tool', parts: [{ kind: 'tool_result', toolCallId: p.call_id, text: typeof p.output === 'string' ? p.output : str(p.output?.content ?? p.output) }] }
    case 'web_search_call':
      return { role: 'assistant', parts: [{ kind: 'tool_call', toolName: 'web_search', text: str(p.action), data: { status: p.status } }] }
    case 'reasoning': {
      const text = [...(p.summary ?? []), ...(p.content ?? [])].map((x: any) => x.text).filter(Boolean).join('\n\n')
      return { role: 'assistant', parts: [{ kind: 'reasoning', text: text || null, opaque: !text && !!p.encrypted_content }] }
    }
    default:
      return { role: 'assistant', parts: [{ kind: 'data', data: p }] }
  }
}

/**
 * Codex CLI: ~/.codex/sessions/YYYY/MM/DD/rollout-*.jsonl (`{timestamp, type, payload}` lines).
 * `response_item` lines are the model-visible conversation; `event_msg` lines duplicate them for the UI
 * and stay raw-only. `base_instructions` becomes the leading system message.
 */
export const codex: Adapter = {
  name: 'codex',
  agent: 'codex',
  discover: (home) => find(home, 'jsonl', ['.codex/sessions/**/*.jsonl', '.codex/archived_sessions/**/*.jsonl']),
  normalize(records, src) {
    const s: Session = { externalId: src.path.split('/').pop()!.replace(/\.jsonl$/, ''), messages: [] }
    for (const r of records) {
      const o = json(r)
      const p = o?.payload
      if (!p) continue
      const at = ts(o.timestamp)
      if (o.type === 'session_meta') {
        Object.assign(s, { externalId: p.id ?? s.externalId, cwd: p.cwd, agentVersion: p.cli_version, gitBranch: p.git?.branch })
        s.meta = { originator: p.originator, source: p.source, git: p.git, modelProvider: p.model_provider }
        const text = p.base_instructions?.text ?? p.instructions
        if (text) s.messages.push({ role: 'system', createdAt: at, recordId: r.id, parts: [{ kind: 'system', text }] })
      } else if (o.type === 'turn_context') {
        s.model = p.model ?? s.model
      } else if (o.type === 'compacted') {
        s.messages.push({ role: 'system', createdAt: at, recordId: r.id, parts: [{ kind: 'summary', text: str(p.message) }] })
      } else if (o.type === 'response_item') {
        const x = item(p)
        if (x) s.messages.push({ ...x, model: x.role === 'assistant' ? s.model : undefined, createdAt: at, recordId: r.id } as Message)
      }
    }
    return s.messages.length || s.cwd ? [s] : []
  },
}
