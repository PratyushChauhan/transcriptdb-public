import { mkdirSync, writeFileSync } from 'node:fs'
import { homedir, platform } from 'node:os'
import { dirname, join } from 'node:path'
import { log } from './core/log'

/** The command that re-runs this program: the compiled binary itself, or `bun <cli.ts>` from source. */
const self = () => (/[\\/]bun(\.exe)?$/.test(process.execPath) ? [process.execPath, Bun.main] : [process.execPath])

/** Runs a command, logging and throwing on failure. */
async function sh(cmd: string[]) {
  const p = Bun.spawn(cmd, { stdout: 'pipe', stderr: 'pipe' })
  const [out, err, code] = [await new Response(p.stdout).text(), await new Response(p.stderr).text(), await p.exited]
  log.info('service', 'ran', { cmd: cmd.join(' '), code, out: out.trim().slice(0, 300), err: err.trim().slice(0, 300) })
  if (code !== 0) throw new Error(`${cmd[0]} exited ${code}`)
}

const write = (path: string, text: string) => (mkdirSync(dirname(path), { recursive: true }), writeFileSync(path, text), log.info('service', 'wrote', { path }))

/**
 * Installs and starts `transcriptdb <args>` as a per-user background service that restarts on failure.
 *
 * Args:
 *   mode: 'serve' or 'collect'; names the unit/agent/task.
 *   args: Arguments passed to transcriptdb.
 */
export async function installService(mode: string, args: string[]) {
  const cmd = [...self(), ...args]
  const name = `transcriptdb-${mode}`
  const os = platform()
  if (os === 'linux') {
    const q = (s: string) => (/[\s"'\\]/.test(s) ? JSON.stringify(s) : s)
    write(
      join(homedir(), `.config/systemd/user/${name}.service`),
      `[Unit]\nDescription=transcriptdb ${mode}\nAfter=network-online.target\n\n[Service]\nExecStart=${cmd.map(q).join(' ')}\nRestart=always\nRestartSec=30\nEnvironment=LOG_LEVEL=info\n\n[Install]\nWantedBy=default.target\n`,
    )
    await sh(['systemctl', '--user', 'daemon-reload'])
    await sh(['systemctl', '--user', 'enable', '--now', name])
    await sh(['systemctl', '--user', 'restart', name])
    log.info('service', `logs: journalctl --user -u ${name} -f`)
  } else if (os === 'darwin') {
    const label = `dev.transcriptdb.${mode}`
    const plist = join(homedir(), `Library/LaunchAgents/${label}.plist`)
    const logFile = join(homedir(), `Library/Logs/${name}.log`)
    const esc = (s: string) => s.replace(/&/g, '&amp;').replace(/</g, '&lt;')
    write(
      plist,
      `<?xml version="1.0" encoding="UTF-8"?>\n<!DOCTYPE plist PUBLIC "-//Apple//DTD PLIST 1.0//EN" "http://www.apple.com/DTDs/PropertyList-1.0.dtd">\n<plist version="1.0"><dict>\n  <key>Label</key><string>${label}</string>\n  <key>ProgramArguments</key><array>${cmd.map((c) => `<string>${esc(c)}</string>`).join('')}</array>\n  <key>RunAtLoad</key><true/>\n  <key>KeepAlive</key><true/>\n  <key>StandardOutPath</key><string>${esc(logFile)}</string>\n  <key>StandardErrorPath</key><string>${esc(logFile)}</string>\n</dict></plist>\n`,
    )
    await sh(['launchctl', 'unload', plist]).catch(() => {})
    await sh(['launchctl', 'load', '-w', plist])
    log.info('service', `logs: tail -f ${logFile}`)
  } else if (os === 'win32') {
    // An HKCU Run entry starts it at logon without admin rights (schtasks /SC ONLOGON needs them).
    // conhost --headless runs the console program with no window; logs go to a file instead.
    const logFile = join(homedir(), `AppData/Local/transcriptdb/${name}.log`)
    const line = ['--headless', ...cmd, '--log', logFile].map((c) => (/\s/.test(c) ? `"${c}"` : c)).join(' ')
    await sh(['reg', 'add', 'HKCU\\Software\\Microsoft\\Windows\\CurrentVersion\\Run', '/v', name, '/t', 'REG_SZ', '/d', `conhost.exe ${line}`, '/f'])
    // Stop a running copy (other than this process), then start the new one detached.
    const ps = `Get-Process transcriptdb -ErrorAction SilentlyContinue | Where-Object Id -ne ${process.pid} | Stop-Process -Force; Start-Process conhost.exe -WindowStyle Hidden -ArgumentList '${line.replace(/'/g, "''")}'`
    await sh(['powershell', '-NoProfile', '-Command', ps])
    log.info('service', `logs: Get-Content -Wait "${logFile}"`)
  } else throw new Error(`unsupported platform ${os}`)
}
