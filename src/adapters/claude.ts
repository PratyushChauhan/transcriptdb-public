import { json, str, ts, type Adapter, type Message, type Part, type Session } from '../core/normalize'
import { find } from './util'

/** Maps one Claude content block to a normalized part. */
function block(b: any): Part {
  switch (b?.type) {
    case 'text':
      return { kind: 'text', text: b.text }
    case 'thinking':
      return { kind: 'reasoning', text: b.thinking || null, opaque: !b.thinking }
    case 'redacted_thinking':
      return { kind: 'reasoning', opaque: true }
    case 'tool_use':
    case 'server_tool_use':
      return { kind: 'tool_call', toolName: b.name, toolCallId: b.id, text: str(b.input), data: b.input }
    case 'tool_result':
    case 'web_search_tool_result':
      return {
        kind: 'tool_result',
        toolCallId: b.tool_use_id,
        text: typeof b.content === 'string' ? b.content : Array.isArray(b.content) ? b.content.map((c: any) => c.text ?? `[${c.type}]`).join('\n') : str(b.content),
        data: b.is_error ? { isError: true } : undefined,
      }
    case 'image':
      return { kind: 'image', data: { mediaType: b.source?.media_type, sourceType: b.source?.type } }
    case 'document':
      return { kind: 'file', data: { mediaType: b.source?.media_type, title: b.title } }
    default:
      return { kind: 'data', text: null, data: b }
  }
}

/**
 * Claude Code: ~/.claude/projects/<cwd>/<session>.jsonl, plus subagent/workflow JSONL under <session>/.
 * Messages keep `uuid`/`parentUuid`, so branches, rewinds and compactions survive. Records such as
 * api-request-blob (exact system prompt + tools) stay in the raw layer.
 */
export const claude: Adapter = {
  name: 'claude',
  agent: 'claude',
  discover: (home) => find(home, 'jsonl', ['.claude/projects/**/*.jsonl']),
  normalize(records, src) {
    const s: Session = { externalId: '', messages: [] }
    let sessionId: string | undefined
    let agentId: string | undefined
    for (const r of records) {
      const o = json(r)
      if (!o) continue
      sessionId ??= o.sessionId
      agentId ??= o.agentId
      s.cwd ??= o.cwd
      s.gitBranch ??= o.gitBranch
      s.agentVersion ??= o.version
      if (o.type === 'ai-title') s.title = o.aiTitle
      if (o.type === 'summary') s.title ??= o.summary
      if (o.type !== 'user' && o.type !== 'assistant' && o.type !== 'system' && o.type !== 'attachment') continue
      const c = o.message?.content
      const parts: Part[] =
        o.type === 'system'
          ? [{ kind: 'system', text: str(o.content), data: o.subtype ? { subtype: o.subtype } : undefined }]
          : o.type === 'attachment'
            ? [{ kind: 'data', text: typeof o.attachment?.content === 'string' ? o.attachment.content : null, data: o.attachment }]
            : typeof c === 'string'
              ? [{ kind: 'text', text: c }]
              : Array.isArray(c)
                ? c.map(block)
                : []
      const meta = Object.fromEntries(['isSidechain', 'isMeta', 'isCompactSummary', 'isApiErrorMessage'].filter((k) => o[k]).map((k) => [k, true]))
      const m: Message = {
        role: o.type === 'assistant' || o.type === 'user' ? (o.message?.role ?? o.type) : o.type,
        externalId: o.uuid,
        parentExternalId: o.parentUuid ?? o.logicalParentUuid ?? null,
        model: o.message?.model,
        createdAt: ts(o.timestamp),
        usage: o.message?.usage,
        meta: Object.keys(meta).length ? meta : undefined,
        recordId: r.id,
        parts,
      }
      s.messages.push(m)
      if (m.model && m.model !== '<synthetic>') s.model = m.model
    }
    if (!sessionId && !s.messages.length) return []
    const base = src.path.split('/').pop()!.replace(/\.jsonl$/, '')
    s.externalId = agentId ? `${sessionId}/${base}` : (sessionId ?? base)
    if (agentId) s.parentExternalId = sessionId
    return [s]
  },
}

/** Claude side files kept raw: spilled tool outputs, subagent metadata, workflow state. */
export const claudeFiles: Adapter = {
  name: 'claude-files',
  agent: 'claude',
  discover: (home) => find(home, 'file', ['.claude/projects/*/*/tool-results/*', '.claude/projects/**/*.meta.json', '.claude/projects/*/*/workflows/*.json']),
}
