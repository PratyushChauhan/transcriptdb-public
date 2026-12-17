import { expect, test } from 'bun:test'
import { mkdtempSync } from 'node:fs'
import { tmpdir } from 'node:os'
import { join } from 'node:path'

process.env.TRANSCRIPTDB_REDACTION_KEY = join(mkdtempSync(join(tmpdir(), 'tdb-')), 'key')
const { redactText, redactJson, redactBytes } = await import('../src/core/redact')

// Fake secrets are generated at runtime so no secret-shaped literal lives in the repo.
let seed = 7
const rand = (n: number, abc = 'ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789') =>
  Array.from({ length: n }, () => abc[(seed = (seed * 1103515245 + 12345) % 2 ** 31) % abc.length]).join('')
const anthropic = 'sk-ant-' + 'api03-' + rand(90)
const openai = 'sk-' + 'proj-' + rand(48)
const github = 'gh' + 'p_' + rand(36)
const generic = rand(32)

test('known key formats are replaced with stable tags', () => {
  const r = redactText(`a=${anthropic} b=${openai} c=${github} again ${anthropic}`)
  expect(r.text).not.toContain(anthropic)
  expect(r.text).not.toContain(openai)
  expect(r.text).not.toContain(github)
  expect(r.hits.map((h) => h.rule)).toEqual(['anthropic_api_key', 'anthropic_api_key', 'sk_api_key', 'github_token'])
  expect(r.hits[0]!.tag).toMatch(/^<REDACTED:anthropic_api_key:[0-9a-f]{8}>$/)
  expect(r.hits[0]!.tag).toBe(r.hits[1]!.tag)
})

test('secrets right after a JSON escape are caught and JSON stays valid', () => {
  const raw = JSON.stringify({ text: `line1\n${openai}\nOPENAI_API_KEY="${generic}"\tnext` })
  const r = redactJson(raw)
  expect(JSON.parse(r.text).text).not.toContain(openai)
  expect(JSON.parse(r.text).text).not.toContain(generic)
  expect(r.hits.map((h) => h.rule).sort()).toEqual(['generic_secret', 'sk_api_key'])
})

test('JSON nested in JSON strings (double-escaped) is still redacted', () => {
  const token = rand(43)
  const inner = JSON.stringify({ provider: 'x', access_token: token })
  const raw = JSON.stringify({ output: JSON.stringify({ file: inner }) })
  const r = redactJson(raw)
  expect(r.text).not.toContain(token)
  expect(r.hits.map((h) => h.rule)).toEqual(['json_secret_field'])
  expect(JSON.parse(JSON.parse(JSON.parse(r.text).output).file).access_token).toMatch(/^<REDACTED:json_secret_field:/)
})

test('code and identifiers are left alone', () => {
  const code = [
    'const tokenCount = estimateTokens(text)',
    'password: string',
    'max_tokens: 4096',
    'API_KEY=${API_KEY}',
    'token = process.env.GITHUB_TOKEN',
    'commit 3f9a2c1b7e4d5a6f8b9c0d1e2f3a4b5c6d7e8f90',
    'id: 1c00da1c-6b4a-4523-80c5-d73343fdf76c',
    '{"service_token": {"token_id": "6e4f0c1a-2b3c-4d5e-8f90-a1b2c3d4e5f6"}}',
    'secretManagerClient = createSecretManagerClient2()',
    'Authorization: Bearer $TOKEN',
    'postgres://user:password@localhost/db',
    'APIFY_TOKEN=\n PROXY_SETTINGS_URL_2024_VALUE_X9=1',
    JSON.stringify('MCP_API_KEY_PEPPER=\nMCP_SERVER_URL_2024_A1B2C3D4E5F6=x'),
    '{"access_token": "[REDACTED_BY_AGENT_42]"}',
  ].join('\n')
  expect(redactText(code).hits).toEqual([])
})

test('url passwords, bearer tokens, private keys and JSON secret fields', () => {
  const pw = 'Pw' + rand(14)
  const bearer = rand(40)
  const pem = `-----BEGIN RSA PRIVATE KEY-----\n${rand(64)}\n-----END RSA PRIVATE KEY-----`
  const r = redactText(`postgres://admin:${pw}@db:5432/x Authorization: Bearer ${bearer} ${pem} {"blobEncryptionKey":"${rand(64, '0123456789abcdef')}"}`)
  expect(r.text).toContain('postgres://admin:<REDACTED:url_password:')
  expect(r.text).toContain('Bearer <REDACTED:bearer_token:')
  expect(r.text).not.toContain('PRIVATE KEY-----\n')
  expect(r.text).toContain('"blobEncryptionKey":"<REDACTED:json_secret_field:')
  expect(r.hits).toHaveLength(4)
})

test('binary redaction preserves length so protobuf framing survives', () => {
  const payload = Buffer.from(`key ${openai} end`)
  const buf = Buffer.concat([Buffer.from([0x0a, payload.length]), payload, Buffer.from([0x10, 0x01])])
  const r = redactBytes(buf)
  expect(r.bytes.length).toBe(buf.length)
  expect(Buffer.from(r.bytes).toString('latin1')).not.toContain(openai)
  expect(r.bytes[1]).toBe(payload.length)
  expect(r.hits[0]!.rule).toBe('sk_api_key')
})

test('transcriptdb tokens and --key arguments are redacted', () => {
  const tok = 'tdb' + '_' + rand(32, 'ABCDEFGHIJKLMNOPQRSTUVWXYZabcdefghijklmnopqrstuvwxyz0123456789_-')
  const key = rand(64, '0123456789abcdef')
  const r = redactText(`transcriptdb setup --server https://x --token "${tok}" --key "${key}"`)
  expect(r.text).not.toContain(tok)
  expect(r.text).not.toContain(key)
  expect(r.hits.map((h) => h.rule)).toEqual(['transcriptdb_token', 'transcriptdb_key_arg'])
})

test('v3: ElevenLabs keys, env var JSON values and UUID API keys', () => {
  const eleven = 'sk' + '_' + rand(48, '0123456789abcdef')
  const render = rand(40)
  const uuid = [8, 4, 4, 4, 12].map((n) => rand(n, '0123456789abcdef')).join('-')
  const raw = JSON.stringify({ envVars: [{ key: 'ELEVENLABS_API_KEY', value: eleven }, { key: 'RENDER_TOKEN', value: render }, { key: 'PORT', value: '8080' }] })
  const r = redactJson(raw)
  expect(r.text).not.toContain(eleven)
  expect(r.text).not.toContain(render)
  expect(r.text).toContain('"value":"8080"')
  expect(r.hits.map((h) => h.rule)).toEqual(['elevenlabs_api_key', 'env_var_field'])
  const e = redactText(`EXA_API_KEY=${uuid}\nbuild_id=${uuid}`)
  expect(e.text).toBe(`EXA_API_KEY=${e.hits[0]!.tag}\nbuild_id=${uuid}`)
  expect(redactText(JSON.stringify({ key: 'GEMINI_API_KEY', value: 'your-gemini-key' })).hits).toEqual([])
})
