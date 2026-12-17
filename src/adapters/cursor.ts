import { decodeValue } from '../core/capture'
import { log } from '../core/log'
import { json, str, type Adapter, type Message, type Part, type Session } from '../core/normalize'
import { find } from './util'

type Field = { f: number; w: number; v: number | Uint8Array }

/** Decodes one level of protobuf wire format. Throws on malformed input. */
export function protoFields(b: Uint8Array): Field[] {
  const out: Field[] = []
  let i = 0
  const varint = () => {
    let r = 0
    for (let s = 0; ; s += 7) {
      if (i >= b.length) throw new Error('truncated varint')
      const x = b[i++]!
      r += (x & 0x7f) * 2 ** s
      if (x < 0x80) return r
    }
  }
  while (i < b.length) {
    const k = varint()
    const w = k & 7
    if (w === 0) out.push({ f: Math.floor(k / 8), w, v: varint() })
    else if (w === 2) {
      const n = varint()
      if (i + n > b.length) throw new Error('length overrun')
      out.push({ f: Math.floor(k / 8), w, v: b.subarray(i, (i += n)) })
    } else if (w === 1 || w === 5) out.push({ f: Math.floor(k / 8), w, v: b.subarray(i, (i += w === 1 ? 8 : 4)) })
    else throw new Error(`wire type ${w}`)
  }
  return out
}

const hex = (b: Uint8Array) => Buffer.from(b).toString('hex')
const utf8 = (b: Uint8Array) => Buffer.from(b).toString('utf8')

/** Maps one Cursor (AI SDK style) content part to a normalized part. */
function part(c: any): Part & { model?: string } {
  const model = c?.providerOptions?.cursor?.modelName
  switch (c?.type) {
    case 'text':
      return { kind: 'text', text: c.text, model }
    case 'reasoning':
      return { kind: 'reasoning', text: c.text || null, opaque: !c.text, model }
    case 'redacted-reasoning':
      return { kind: 'reasoning', opaque: true, model }
    case 'tool-call':
      return { kind: 'tool_call', toolName: c.toolName, toolCallId: c.toolCallId, text: str(c.args ?? c.input), data: c.args ?? c.input, model }
    case 'tool-result':
      return { kind: 'tool_result', toolName: c.toolName, toolCallId: c.toolCallId, text: str(c.result ?? c.output), data: c.isError ? { isError: true } : undefined }
    case 'image':
      return { kind: 'image', data: { mimeType: c.mimeType ?? c.mediaType } }
    case 'file':
      return { kind: 'file', data: { mimeType: c.mimeType ?? c.mediaType, filename: c.filename } }
    default:
      return { kind: 'data', data: c }
  }
}

/**
 * Cursor CLI chat store (`store.db`): `meta` holds hex-encoded JSON with `latestRootBlobId`; `blobs` is
 * content-addressed (id = sha256(data)). JSON blobs are messages; binary blobs are protobuf nodes. A "root"
 * node lists the context window's message ids in field 1. Compaction starts new windows, so the full history
 * is the union of every root. Roots sharing a non-system message form one conversation (subagents form their
 * own); messages are ordered by blob rowid, i.e. creation order.
 */
export const cursorCli: Adapter = {
  name: 'cursor-cli',
  agent: 'cursor-cli',
  discover: (home) =>
    find(home, 'sqlite', ['.config/cursor/chats/*/*/store.db', '.config/cursor/acp-sessions/*/store.db', '.cursor/chats/*/*/store.db', '.cursor/acp-sessions/*/store.db'], {
      tables: ['meta', 'blobs'],
    }),
  normalize(records, src) {
    let meta: any = {}
    const msgs = new Map<string, { seq: number; recordId: number; o: any }>()
    const roots: { id: string; seq: number; ids: string[]; fields: Field[] }[] = []
    const binary: { id: string; seq: number; b: Uint8Array }[] = []
    for (const r of records) {
      const row = json(r)
      if (row?.t === 'meta' && row.r.key === '0') meta = JSON.parse(String(decodeValue(row.r.value)))
      if (row?.t !== 'blobs') continue
      const d = decodeValue(row.r.data)
      if (typeof d === 'string') {
        try {
          const o = JSON.parse(d)
          if (o && typeof o === 'object' && 'role' in o) msgs.set(row.r.id, { seq: r.seq, recordId: r.id, o })
        } catch {
          // JSON-looking blob that isn't a message (tool payloads, logs): raw only.
        }
      } else binary.push({ id: row.r.id, seq: r.seq, b: d as Uint8Array })
    }
    for (const { id, seq, b } of binary) {
      try {
        const fields = protoFields(b)
        const ids = fields.filter((x) => x.f === 1 && x.w === 2 && (x.v as Uint8Array).length === 32).map((x) => hex(x.v as Uint8Array))
        if (ids.length && ids.every((i) => msgs.has(i))) roots.push({ id, seq, ids, fields })
      } catch {
        // Not a protobuf node we understand; stays raw.
      }
    }
    // Union-find roots that share any non-system message.
    const parent = roots.map((_, i) => i)
    const findRoot = (i: number): number => (parent[i] === i ? i : (parent[i] = findRoot(parent[i]!)))
    const owner = new Map<string, number>()
    roots.forEach((root, i) =>
      root.ids.forEach((m) => {
        if (msgs.get(m)!.o.role === 'system') return
        const j = owner.get(m)
        if (j === undefined) owner.set(m, i)
        else parent[findRoot(i)] = findRoot(j)
      }),
    )
    const groups = new Map<number, number[]>()
    roots.forEach((_, i) => groups.set(findRoot(i), [...(groups.get(findRoot(i)) ?? []), i]))
    const latestIdx = roots.findIndex((r) => r.id === meta.latestRootBlobId)
    const mainGroup = latestIdx >= 0 ? findRoot(latestIdx) : [...groups.entries()].sort((a, b) => b[1].length - a[1].length)[0]?.[0]
    const agentId = meta.agentId ?? src.path.split('/').at(-2)
    if (latestIdx < 0) log.debug('cursor', 'latest root not found; using largest conversation as main', { path: src.path })

    const sessions: Session[] = []
    for (const [g, idxs] of groups) {
      const ids = [...new Set(idxs.flatMap((i) => roots[i]!.ids))].sort((a, b) => msgs.get(a)!.seq - msgs.get(b)!.seq)
      const newest = idxs.map((i) => roots[i]!).sort((a, b) => b.seq - a.seq)[0]!
      const ws = newest.fields.find((x) => x.f === 21 && x.w === 2)
      const wsf = ws ? protoFields(ws.v as Uint8Array) : []
      const messages: Message[] = ids.map((id) => {
        const { o, recordId } = msgs.get(id)!
        const parts = typeof o.content === 'string' ? [{ kind: 'text' as const, text: o.content }] : (o.content ?? []).map(part)
        const model = parts.find((p: { model?: string }) => p.model)?.model
        return { role: o.role, externalId: id, model, recordId, parts: parts.map(({ model: _, ...p }: any) => p) }
      })
      const main = g === mainGroup
      const firstOwn = ids.find((i) => msgs.get(i)!.o.role !== 'system') ?? ids[0]!
      sessions.push({
        externalId: main ? agentId : `${agentId}/sub-${firstOwn.slice(0, 12)}`,
        parentExternalId: main ? undefined : agentId,
        title: main ? meta.name : undefined,
        model: main ? meta.lastUsedModel : messages.findLast((m) => m.model)?.model,
        startedAt: main ? meta.createdAt : undefined,
        cwd: wsf.find((x) => x.f === 1 && x.w === 2) ? utf8(wsf.find((x) => x.f === 1)!.v as Uint8Array) : undefined,
        gitBranch: wsf.find((x) => x.f === 2 && x.w === 2) ? utf8(wsf.find((x) => x.f === 2)!.v as Uint8Array) : undefined,
        meta: main ? { mode: meta.mode, approvalMode: meta.approvalMode, roots: idxs.length } : { roots: idxs.length },
        messages,
      })
    }
    return sessions
  },
}

/**
 * Cursor's own JSONL export (~/.cursor/projects/<ws>/agent-transcripts). Lossy: no tool results, reasoning,
 * timestamps or model. Normalized as cursor-cli sessions flagged `lossy`, so chats without a store.db
 * (e.g. other machines) still appear; prefer the store-based session when both exist.
 */
export const cursorTranscripts: Adapter = {
  name: 'cursor-transcripts',
  agent: 'cursor-cli',
  discover: (home) => find(home, 'jsonl', ['.cursor/projects/*/agent-transcripts/**/*.jsonl']),
  normalize(records, src) {
    const messages: Message[] = []
    for (const r of records) {
      const o = json(r)
      if (!o?.role) continue
      const c = o.message?.content
      const parts: Part[] = typeof c === 'string' ? [{ kind: 'text', text: c }] : (c ?? []).map((b: any): Part =>
        b.type === 'tool_use' ? { kind: 'tool_call', toolName: b.name, toolCallId: b.id, text: str(b.input), data: b.input } : b.type === 'text' ? { kind: 'text', text: b.text } : { kind: 'data', data: b },
      )
      messages.push({ role: o.role, recordId: r.id, parts })
    }
    const id = src.path.split('/').pop()!.replace(/\.jsonl$/, '')
    return messages.length ? [{ externalId: id, meta: { lossy: true, workspace: src.path.split('/').at(-4) }, messages }] : []
  },
}

/** Cursor SDK agent store (used by T3): runs + stream events. Raw-only until its format is mapped. */
export const cursorSdk: Adapter = {
  name: 'cursor-sdk',
  agent: 'cursor-cli',
  discover: (home) => find(home, 'sqlite', ['.cursor/projects/*/sdk-agent-store/**/*.db']),
}

/**
 * Cursor IDE global state. Only chat-related cursorDiskKV keys are relevant, but the table is captured whole;
 * ItemTable is excluded because it holds auth tokens. Raw-only until composerData/bubbleId are mapped.
 */
export const cursorIde: Adapter = {
  name: 'cursor-ide',
  agent: 'cursor-ide',
  discover: (home, platform) =>
    find(
      home,
      'sqlite',
      [platform === 'darwin' ? 'Library/Application Support/Cursor/User/globalStorage/state.vscdb' : platform === 'win32' ? 'AppData/Roaming/Cursor/User/globalStorage/state.vscdb' : '.config/Cursor/User/globalStorage/state.vscdb'],
      { tables: ['cursorDiskKV', 'composerHeaders'] },
    ),
}
