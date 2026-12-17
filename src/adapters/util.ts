import type { SourceKind } from '../core/capture'
import type { Source } from '../core/normalize'

/**
 * Expands home-relative glob patterns into sources of one kind.
 *
 * Args:
 *   home: Home directory to scan from.
 *   kind: Reader type for every match.
 *   patterns: Bun glob patterns relative to `home`.
 *   extra: Fields merged into each source (e.g. sqlite table allowlist).
 */
export function find(home: string, kind: SourceKind, patterns: string[], extra: Partial<Source> = {}): Source[] {
  const out = new Set<string>()
  for (const p of patterns) {
    try {
      // Forward slashes everywhere so normalizers can split paths the same way on Windows.
      for (const f of new Bun.Glob(p).scanSync({ cwd: home, absolute: true, dot: true, onlyFiles: true })) out.add(f.replaceAll('\\', '/'))
    } catch {
      // Base directory missing on this machine: nothing to collect.
    }
  }
  return [...out].sort().map((path) => ({ path, kind, ...extra }))
}
