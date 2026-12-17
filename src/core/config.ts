import { createHash, randomBytes } from 'node:crypto'
import { existsSync, mkdirSync, readFileSync, statSync, unlinkSync, writeFileSync } from 'node:fs'
import { homedir } from 'node:os'
import { dirname, join } from 'node:path'

export const CONFIG_DIR = process.env.TRANSCRIPTDB_CONFIG ?? join(homedir(), '.config/transcriptdb')
export const STATE_DIR = join(homedir(), '.local/state/transcriptdb')
export const DIST_DIR = process.env.TRANSCRIPTDB_DIST ?? join(homedir(), '.local/share/transcriptdb/dist')
export const DEFAULT_PORT = 7745

/** Server: token hashes -> machine hostname. Raw tokens are shown once at creation and never stored. */
export type ServerConfig = { tokens: Record<string, string>; sentryDsn?: string }
/** Collector: where to send records and how to authenticate. */
export type CollectorConfig = { server: string; token: string }
/** Collector: last committed cursor per source path. */
export type CollectorState = { cursors: Record<string, unknown> }

/** Reads a JSON config file, returning `fallback` when it doesn't exist. */
export function load<T>(name: string, fallback: T, dir = CONFIG_DIR): T {
  const p = join(dir, name)
  return existsSync(p) ? (JSON.parse(readFileSync(p, 'utf8')) as T) : fallback
}

/** Writes a JSON config file with mode 0600 (it may hold a token). */
export function save(name: string, value: unknown, dir = CONFIG_DIR) {
  const p = join(dir, name)
  mkdirSync(dirname(p), { recursive: true })
  writeFileSync(p, JSON.stringify(value, null, 2) + '\n', { mode: 0o600 })
}

export const hashToken = (t: string) => createHash('sha256').update(t).digest('hex')

/** Creates a token for `host`, stores its hash in server.json, and returns the raw token. */
export function addToken(host: string): string {
  const token = 'tdb_' + randomBytes(24).toString('base64url')
  const cfg = load<ServerConfig>('server.json', { tokens: {} })
  cfg.tokens[hashToken(token)] = host
  save('server.json', cfg)
  return token
}

export const ONBOARD_DIR = join(CONFIG_DIR, 'onboard')
const ONBOARD_TTL_MS = 24 * 3600 * 1000

/**
 * Creates a token for `host` and writes one-time setup scripts (POSIX sh + PowerShell) that download the right
 * binary, configure it with the token and redaction key, upload everything once, and install the service.
 *
 * Returns:
 *   The random code; the server serves /v1/onboard/<code>.sh|.ps1 once, within 24 hours.
 */
export function createOnboarding(host: string, server: string, key: string): string {
  const token = addToken(host)
  const code = randomBytes(12).toString('base64url')
  const sh = `#!/bin/sh
# transcriptdb collector setup for ${host} (one-time; contains a secret token)
set -e
S=${server}
case "$(uname -s)-$(uname -m)" in
  Darwin-arm64) B=transcriptdb-darwin-arm64 ;; Darwin-x86_64) B=transcriptdb-darwin-x64 ;;
  Linux-x86_64) B=transcriptdb-linux-x64 ;; *) echo "unsupported platform $(uname -sm)"; exit 1 ;;
esac
mkdir -p "$HOME/.local/bin"
echo "[onboard] downloading $B"
curl -fsSL "$S/v1/dist/$B" -o "$HOME/.local/bin/transcriptdb"
chmod +x "$HOME/.local/bin/transcriptdb"
[ "$(uname -s)" = Darwin ] && codesign --force -s - "$HOME/.local/bin/transcriptdb" 2>/dev/null || true
"$HOME/.local/bin/transcriptdb" setup --server "$S" --token "${token}" --key "${key}"
echo "[onboard] first upload (can take a while)"
"$HOME/.local/bin/transcriptdb" collect || echo "[onboard] some sources failed; the service will retry"
"$HOME/.local/bin/transcriptdb" install-service collect
echo "[onboard] done: collector runs every 5 minutes"
`
  const ps1 = `# transcriptdb collector setup for ${host} (one-time; contains a secret token)
$ErrorActionPreference = "Stop"
$ProgressPreference = "SilentlyContinue"  # the progress bar makes Invoke-WebRequest very slow
$S = "${server}"
$D = Join-Path $env:USERPROFILE ".local\\bin"
New-Item -ItemType Directory -Force $D | Out-Null
Get-Process transcriptdb -ErrorAction SilentlyContinue | Stop-Process -Force  # a running exe cannot be replaced
Write-Host "[onboard] downloading transcriptdb-windows-x64.exe"
Invoke-WebRequest "$S/v1/dist/transcriptdb-windows-x64.exe" -OutFile "$D\\transcriptdb.exe"
& "$D\\transcriptdb.exe" setup --server $S --token "${token}" --key "${key}"
if ($LASTEXITCODE) { throw "[onboard] setup failed" }
Write-Host "[onboard] first upload (can take a while)"
& "$D\\transcriptdb.exe" collect
& "$D\\transcriptdb.exe" install-service collect
Write-Host "[onboard] done: collector runs at logon, every 5 minutes"
`
  mkdirSync(ONBOARD_DIR, { recursive: true })
  writeFileSync(join(ONBOARD_DIR, `${code}.sh`), sh, { mode: 0o600 })
  writeFileSync(join(ONBOARD_DIR, `${code}.ps1`), ps1, { mode: 0o600 })
  return code
}

/** Returns a one-time onboarding script and deletes both variants; null if unknown or older than 24h. */
export function takeOnboarding(file: string): string | null {
  const m = /^([\w-]{16})\.(sh|ps1)$/.exec(file)
  if (!m) return null
  const paths = ['sh', 'ps1'].map((e) => join(ONBOARD_DIR, `${m[1]}.${e}`))
  const p = join(ONBOARD_DIR, file)
  if (!existsSync(p)) return null
  const fresh = Date.now() - statSync(p).mtimeMs < ONBOARD_TTL_MS
  const text = readFileSync(p, 'utf8')
  for (const x of paths) if (existsSync(x)) unlinkSync(x)
  return fresh ? text : null
}
