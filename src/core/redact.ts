import { createHmac, randomBytes } from 'node:crypto'
import { chmodSync, existsSync, mkdirSync, readFileSync, writeFileSync } from 'node:fs'
import { homedir } from 'node:os'
import { dirname, join } from 'node:path'
import { log } from './log'

/** Bump whenever RULES change, so stored records can be found and rescanned. */
export const REDACTION_VERSION = 3 // v2: transcriptdb tokens and --key arguments; v3: ElevenLabs, env var JSON, API-key UUIDs
export type Hit = { rule: string; tag: string }
type Rule = { name: string; re: RegExp; check?: (secret: string, prefix: string) => boolean }

// Word boundary that also treats JSON escapes (\n \r \t \") as separators, since rules run on raw JSON text.
// Key/value rules accept up to 7 escaping backslashes (JSON nested in JSON strings) and never span newlines.
const B = String.raw`(?:(?<![A-Za-z0-9_])|(?<=\\[nrt"]))`
const rx = (src: string, flags = 'g') => new RegExp(src, flags)

const entropy = (s: string) => {
  const n: Record<string, number> = {}
  for (const c of s) n[c] = (n[c] ?? 0) + 1
  return -Object.values(n).reduce((a, k) => a + (k / s.length) * Math.log2(k / s.length), 0)
}
const UUID = /^[0-9a-f]{8}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{4}-[0-9a-f]{12}$/i
const PLACEHOLDER = /^(?:\$|\{|<|\[|%|process\.env|os\.environ|x{3,}|\*{3,}|\.{3,}|your|example|changeme|redacted|null|undefined)/i
const notPlaceholder = (s: string) => !PLACEHOLDER.test(s)
// Generic key=value hits must look random: digits + letters, high entropy, and not a camelCase identifier.
const looksRandom = (s: string) =>
  notPlaceholder(s) &&
  (s.match(/\d/g)?.length ?? 0) >= 2 &&
  (s.match(/[A-Za-z]/g)?.length ?? 0) >= 2 &&
  entropy(s) >= 3.5 &&
  !/^[A-Za-z_][a-z0-9_]*(?:[A-Z][a-z0-9_]+)+$/.test(s) &&
  !UUID.test(s) // UUIDs are ids, not secrets (unless the key name says API key; see generic_secret)

/** Ordered: earlier rules win. Named group `s` is the secret (else the whole match), `p` is kept verbatim. */
export const RULES: Rule[] = [
  { name: 'private_key', re: /-----BEGIN[A-Z ]{0,30}PRIVATE KEY(?: BLOCK)?-----[^"]{16,16384}?-----END[A-Z ]{0,30}PRIVATE KEY(?: BLOCK)?-----/g },
  { name: 'anthropic_api_key', re: rx(`${B}sk-ant-[a-z]{2,8}\\d{2}-[A-Za-z0-9_-]{40,200}`) },
  { name: 'sk_api_key', re: rx(`${B}sk-(?:proj-|svcacct-|admin-|or-v1-)?(?=[A-Za-z0-9_-]{0,200}\\d)[A-Za-z0-9_-]{32,200}`) },
  { name: 'github_token', re: rx(`${B}(?:(?:ghp|gho|ghu|ghs|ghr)_[A-Za-z0-9]{36,255}|github_pat_[A-Za-z0-9_]{50,255})`) },
  { name: 'gitlab_token', re: rx(`${B}glpat-[A-Za-z0-9_-]{20,64}`) },
  { name: 'aws_access_key_id', re: rx(`${B}(?:AKIA|ASIA|ABIA|ACCA)[A-Z0-9]{16}(?![A-Za-z0-9])`) },
  { name: 'google_api_key', re: rx(`${B}AIza[0-9A-Za-z_-]{35}(?![A-Za-z0-9_-])`) },
  { name: 'slack_token', re: rx(`${B}xox[abposr]-[A-Za-z0-9-]{10,200}`) },
  { name: 'stripe_key', re: rx(`${B}(?:sk|rk)_(?:live|test)_[A-Za-z0-9]{20,200}`) },
  { name: 'elevenlabs_api_key', re: rx(`${B}sk_[0-9a-f]{48}(?![0-9a-f])`) },
  { name: 'huggingface_token', re: rx(`${B}hf_[A-Za-z0-9]{30,64}(?![A-Za-z0-9])`) },
  { name: 'groq_api_key', re: rx(`${B}gsk_[A-Za-z0-9]{40,64}`) },
  { name: 'xai_api_key', re: rx(`${B}xai-[A-Za-z0-9]{40,128}`) },
  { name: 'npm_token', re: rx(`${B}npm_[A-Za-z0-9]{36}(?![A-Za-z0-9])`) },
  { name: 'transcriptdb_token', re: rx(`${B}tdb_[A-Za-z0-9_-]{32}`) },
  { name: 'transcriptdb_key_arg', re: rx(`(?<p>--key[ =]["']?)(?<s>[0-9a-f]{64})`) },
  { name: 'render_api_key', re: rx(`${B}rnd_[A-Za-z0-9]{20,64}`) },
  { name: 'cloudflare_token', re: rx(`${B}cf[a-z]{2}_[A-Za-z0-9_-]{30,128}`) },
  { name: 'telegram_bot_token', re: rx(`${B}\\d{8,10}:AA[A-Za-z0-9_-]{33}(?![A-Za-z0-9_-])`) },
  { name: 'jwt', re: rx(`${B}eyJ[A-Za-z0-9_-]{10,4096}\\.eyJ[A-Za-z0-9_-]{10,8192}\\.[A-Za-z0-9_-]{10,1024}`) },
  { name: 'bearer_token', re: rx(`(?<p>${B}Bearer\\s{1,3})(?<s>(?=[A-Za-z0-9._~+/=-]{0,512}\\d)[A-Za-z0-9._~+/=-]{20,512})`), check: notPlaceholder },
  {
    name: 'url_password',
    re: rx(`(?<p>${B}[a-z][a-z0-9+.-]{1,20}://[^\\s:/@"'<>\\\\]{1,64}:)(?<s>[^\\s@/"'<>\\\\]{3,128})(?=@)`),
    check: (s) => notPlaceholder(s) && !/^(?:pass(?:word)?|pwd|secret|user)$/i.test(s),
  },
  {
    name: 'json_secret_field',
    re: rx(
      `(?<p>\\\\{0,7}"(?:blobEncryptionKey|encryptionKey|apiKey|api_key|accessToken|access_token|refreshToken|refresh_token|clientSecret|client_secret|secretKey|secret_key|privateKey|private_key|password|passwd|authToken|auth_token|sessionToken|session_token)\\\\{0,7}"[ \\t]{0,3}:[ \\t]{0,3}\\\\{0,7}")(?<s>[^"\\\\]{8,4096})`,
    ),
    check: notPlaceholder,
  },
  {
    // Env var lists such as Render/Vercel APIs: {"key":"X_API_KEY","value":"..."}
    name: 'env_var_field',
    re: rx(
      `(?<p>\\\\{0,7}"key\\\\{0,7}"[ \\t]{0,3}:[ \\t]{0,3}\\\\{0,7}"[A-Za-z0-9_]*(?:KEY|TOKEN|SECRET|PASSWORD|PASSWD)[A-Za-z0-9_]*\\\\{0,7}"[ \\t]{0,3},[ \\t]{0,3}\\\\{0,7}"value\\\\{0,7}"[ \\t]{0,3}:[ \\t]{0,3}\\\\{0,7}")(?<s>[^"\\\\]{8,4096})`,
    ),
    check: notPlaceholder,
  },
  {
    name: 'generic_secret',
    re: rx(
      `(?<p>(?:api[_-]?key|secret|token|passw(?:or)?d|private[_-]?key|access[_-]?key|auth[_-]?key)[A-Za-z0-9_]{0,30}(?:\\\\{0,7}["'])?[ \\t]{0,3}[=:][ \\t]{0,3}(?:\\\\{0,7}["'])?)(?<s>[A-Za-z0-9_+/=.~-]{16,256})`,
      'gi',
    ),
    check: (s, p) => looksRandom(s) || (UUID.test(s) && /api[_-]?key/i.test(p)), // e.g. Exa keys are UUIDs
  },
]

let hmacKey: Buffer | undefined
export const KEY_PATH = process.env.TRANSCRIPTDB_REDACTION_KEY ?? join(homedir(), '.config/transcriptdb/redaction.key')

/** Loads (or creates, mode 0600) the local HMAC key used to make stable, non-reversible redaction tags. */
function key(): Buffer {
  if (hmacKey) return hmacKey
  if (!existsSync(KEY_PATH)) {
    mkdirSync(dirname(KEY_PATH), { recursive: true })
    writeFileSync(KEY_PATH, randomBytes(32).toString('hex'), { mode: 0o600 })
    chmodSync(KEY_PATH, 0o600)
    log.warn('redact', 'created new redaction key; copy it to every collector machine so tags match', { path: KEY_PATH })
  }
  return (hmacKey = Buffer.from(readFileSync(KEY_PATH, 'utf8').trim(), 'hex'))
}

const tagFor = (rule: string, secret: string) =>
  `<REDACTED:${rule}:${createHmac('sha256', key()).update(secret).digest('hex').slice(0, 8)}>`

/**
 * Applies every rule to `input`.
 *
 * Args:
 *   input: Text to scan (for binary, a latin1 view of the bytes).
 *   fit: When true, each replacement keeps the secret's exact length (needed inside length-prefixed binary).
 *
 * Returns:
 *   The redacted text and one Hit per replaced secret.
 */
function apply(input: string, fit: boolean): { text: string; hits: Hit[] } {
  const hits: Hit[] = []
  let text = input
  for (const { name, re, check } of RULES) {
    re.lastIndex = 0
    if (!re.test(text)) continue
    re.lastIndex = 0
    text = text.replace(re, (...args) => {
      const m = args[0] as string
      const g = (typeof args.at(-1) === 'object' ? args.at(-1) : undefined) as Record<string, string | undefined> | undefined
      const secret = g?.s ?? m
      if (check && !check(secret, g?.p ?? '')) return m
      let tag = tagFor(name, secret)
      if (fit) tag = secret.length >= tag.length ? tag.slice(0, -1).padEnd(secret.length - 1, '*') + '>' : '*'.repeat(secret.length)
      hits.push({ rule: name, tag })
      return (g?.p ?? '') + tag + (g?.s !== undefined ? m.slice((g.p ?? '').length + secret.length) : '')
    })
  }
  return { text, hits }
}

/** Redacts secrets in text. Tags are JSON-safe, so raw JSON stays valid in the common case. */
export const redactText = (s: string) => apply(s, false)

/**
 * Redacts a JSON document given as text, guaranteeing the output still parses if the input did.
 * Falls back to redacting each decoded string value when a raw-text replacement broke the JSON.
 */
export function redactJson(s: string): { text: string; hits: Hit[] } {
  const r = apply(s, false)
  if (!r.hits.length || parses(r.text) || !parses(s)) return r
  log.debug('redact', 'raw-text redaction broke JSON; falling back to value walk')
  const hits: Hit[] = []
  const walk = (v: unknown): unknown =>
    typeof v === 'string'
      ? ((x) => (hits.push(...x.hits), x.text))(apply(v, false))
      : Array.isArray(v)
        ? v.map(walk)
        : v && typeof v === 'object'
          ? Object.fromEntries(Object.entries(v).map(([k, x]) => [k, walk(x)]))
          : v
  return { text: JSON.stringify(walk(JSON.parse(s))), hits }
}

/** Redacts secrets inside arbitrary bytes without changing their length (keeps protobuf framing valid). */
export function redactBytes(b: Uint8Array): { bytes: Uint8Array; hits: Hit[] } {
  const r = apply(Buffer.from(b).toString('latin1'), true)
  return r.hits.length ? { bytes: Buffer.from(r.text, 'latin1'), hits: r.hits } : { bytes: b, hits: [] }
}

function parses(s: string) {
  try {
    JSON.parse(s)
    return true
  } catch {
    return false
  }
}
