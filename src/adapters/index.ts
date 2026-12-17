import type { Adapter } from '../core/normalize'
import { claude, claudeFiles } from './claude'
import { codex } from './codex'
import { cursorCli, cursorIde, cursorSdk, cursorTranscripts } from './cursor'
import { gemini, history } from './gemini'
import { opencode, opencodeFiles } from './opencode'

/** Every known source, in ingest order (main dataset first). */
export const ADAPTERS: Adapter[] = [cursorCli, cursorTranscripts, cursorSdk, cursorIde, claude, claudeFiles, codex, opencode, opencodeFiles, gemini, history]
export const byName = new Map(ADAPTERS.map((a) => [a.name, a]))
