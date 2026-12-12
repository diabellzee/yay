/**
 * Dual bridge: KernelSU WebUI + MMRL / WebUI X.
 *
 * Uses the official `kernelsu` and `webuix` npm packages (same approach as
 * Encore) rather than touching `window.ksu` / `window.webui` directly —
 * those packages already guard against the global being undefined and
 * expose a typed, promise-based API.
 *
 * WebUI X's file interface name is NOT a fixed global. Per MMRL's docs, a
 * module's own JS interfaces are exposed as `window.$<sanitizedModId>`
 * (fully deterministic — e.g. `yay` -> `window.$yay`), but its *file*
 * interface uses a short, host-assigned prefix (Encore -> `$EnFile`,
 * bindhosts -> `$BiFile`) that isn't derivable from modId by any documented
 * rule. So instead of guessing a prefix, we scan `window` for the
 * `$<Xx>File` pattern at runtime — exactly what `webuix`'s own internal
 * `WXClass` helper does — which works regardless of what prefix this
 * install happens to assign.
 *
 * Falls back to an in-memory mock when opened outside both bridges (e.g.
 * `vite dev` in a plain browser tab), so the whole UI stays clickable/
 * demoable without a rooted device.
 */

import { exec as ksuExec, toast as ksuToast } from 'kernelsu'
import { Intent, WebUI, WXEventHandler } from 'webuix'
import { mockFs, mockDelay } from './devMock'

const MOD_ID = 'yay'

// ── Runtime detection ───────────────────────────────────────────────────────

/** True when running inside KernelSU's (or a KSU-compatible) WebUI. */
export const isKSU = () => typeof window !== 'undefined' && typeof window.ksu !== 'undefined'

/**
 * True when running inside MMRL's WebUI X, detected via this module's own
 * scoped interface (`window.$yay`) — the one thing that's guaranteed to
 * exist under our exact module id, per MMRL's sanitizedModId contract.
 */
export const isWebUIX = () =>
  typeof window !== 'undefined' &&
  typeof window[`$${MOD_ID}`] !== 'undefined' &&
  Object.keys(window[`$${MOD_ID}`] ?? {}).length > 0

export const isLive = () => isKSU() || isWebUIX()

/** Human-readable bridge name for a small debug/status line in Settings. */
export function bridgeName() {
  if (isWebUIX()) return 'MMRL (WebUI X)'
  if (isKSU()) return 'KernelSU'
  return 'Browser (dev)'
}

// ── WebUI X file interface discovery ────────────────────────────────────────
// Mirrors webuix's own WXClass: find whichever `window.$XxFile` key exists,
// rather than assuming a specific prefix. Cached after first successful scan
// since the interface can't change mid-session.
let _fileInterfaceCache
function findFileInterface() {
  if (_fileInterfaceCache !== undefined) return _fileInterfaceCache
  if (typeof window === 'undefined') return (_fileInterfaceCache = null)

  const key = Object.keys(window).find((k) => /^\$\w{2}File$/.test(k))
  _fileInterfaceCache = key ? window[key] : null
  return _fileInterfaceCache
}

// ── exec ─────────────────────────────────────────────────────────────────
/**
 * Runs a shell command as root. Works when either bridge exposes a
 * KSU-compatible `window.ksu.exec` (true for KernelSU WebUI, and also true
 * for some MMRL WebView configurations) — falls back to a dev mock
 * otherwise so nothing throws outside a module context.
 */
const DEFAULT_EXEC_TIMEOUT_MS = 60_000
// A full apply can legitimately run for minutes (hundreds of `cmd` calls).
const APPLY_TIMEOUT_MS = 330_000

export async function exec(cmd, { timeout = DEFAULT_EXEC_TIMEOUT_MS } = {}) {
  if (isKSU()) {
    // Never let a wedged command freeze the UI forever: race it against a
    // timer. (The command itself keeps running; we just stop waiting.)
    let timer
    try {
      const run = Promise.resolve().then(() => ksuExec(cmd))
      run.catch(() => {}) // a late rejection after the timeout must not go unhandled
      const guard = new Promise((_, reject) => {
        timer = setTimeout(
          () => reject(new Error(`timed out after ${Math.round(timeout / 1000)}s`)),
          timeout,
        )
      })
      const { errno, stdout, stderr } = await Promise.race([run, guard])
      return { errno, stdout: stdout ?? '', stderr: stderr ?? '' }
    } catch (e) {
      return { errno: -1, stdout: '', stderr: String(e?.message ?? e) }
    } finally {
      clearTimeout(timer)
    }
  }

  console.debug('[bridge:dev] exec:', cmd)
  await mockDelay()
  return { errno: 0, stdout: '', stderr: '' }
}

/** Best-effort toast; silently does nothing outside KSU/dev. */
export function toast(message) {
  if (isKSU()) {
    try {
      ksuToast(message)
      return
    } catch (e) {
      console.warn('[bridge] toast failed:', e)
    }
  }
  console.debug('[bridge:dev] toast:', message)
}

/** Base64 chars per exec when staging a large file (argv limit is ~128 KiB). */
const WRITE_CHUNK = 48_000

/** Base64 helpers used to move file content across the exec boundary safely. */
function toBase64(str) {
  return btoa(unescape(encodeURIComponent(str)))
}
function fromBase64(b64) {
  return decodeURIComponent(escape(atob(b64)))
}

// ── File I/O ──────────────────────────────────────────────────────────────
/**
 * Every path that is ever interpolated into a root shell command goes through
 * here first. Config paths are constants today, but a command line is the one
 * place where a future mistake becomes code execution as root — so only plain
 * absolute paths (letters, digits, `.` `_` `-` `/`) are accepted: no quotes,
 * `$`, backticks, backslashes, whitespace, newlines or `..`.
 */
const SAFE_PATH = /^\/[A-Za-z0-9._/-]+$/
export function assertSafePath(path) {
  if (typeof path !== 'string' || !SAFE_PATH.test(path) || path.includes('..')) {
    throw new Error(`unsafe path rejected: ${JSON.stringify(path)}`)
  }
  return path
}

// http(s) URL made only of characters that are inert inside a double-quoted
// shell string (no quotes, `$`, backticks, backslashes, whitespace).
const SAFE_URL = /^https?:\/\/[A-Za-z0-9._~:/?#@!&*+,;=%-]+$/

export async function readFile(path) {
  assertSafePath(path)
  const fi = findFileInterface()
  if (fi) {
    if (!fi.exists(path)) throw new Error(`readFile: not found: ${path}`)
    const content = fi.read(path)
    if (content === null) throw new Error(`readFile: failed to read: ${path}`)
    return content
  }

  if (isKSU()) {
    // base64 round-trip avoids any shell-quoting corruption on read.
    const { errno, stdout, stderr } = await exec(
      `[ -f "${path}" ] && base64 -w0 "${path}" || exit 3`,
    )
    if (errno !== 0) throw new Error(`readFile: not found: ${path}${stderr ? ` (${stderr})` : ''}`)
    try {
      return fromBase64(stdout.trim())
    } catch {
      const raw = await exec(`cat "${path}"`)
      if (raw.errno !== 0) throw new Error(`readFile: ${raw.stderr}`)
      return raw.stdout
    }
  }

  return mockFs.read(path)
}

export async function writeFile(path, content) {
  assertSafePath(path)
  const fi = findFileInterface()
  if (fi) {
    fi.write(path, content)
    return
  }

  if (isKSU()) {
    const dir = path.slice(0, path.lastIndexOf('/'))
    const b64 = toBase64(content)
    const tmp = `${path}.tmp.web`
    // Decode base64 into a temp file next to the target, then rename it into
    // place: the config file is never observed truncated or half-written (the
    // inotify watcher and yay_apply may read it at any moment), and a failed
    // write leaves the previous version intact. base64 also avoids every
    // shell-quoting pitfall for JSON with quotes/newlines/backslashes.
    //
    // A single argv is capped at ~128 KiB by the kernel, so a large file is
    // staged in chunks instead of one giant `echo '<b64>'`.
    if (b64.length <= WRITE_CHUNK) {
      const { errno, stderr } = await exec(
        `mkdir -p "${dir}" 2>/dev/null; printf '%s' '${b64}' | base64 -d > "${tmp}" ` +
          `&& chmod 600 "${tmp}" && mv -f "${tmp}" "${path}" || { rm -f "${tmp}"; exit 1; }`,
      )
      if (errno !== 0) throw new Error(`writeFile: ${stderr}`)
      return
    }

    const staged = `${path}.b64.web`
    for (let i = 0; i < b64.length; i += WRITE_CHUNK) {
      const part = b64.slice(i, i + WRITE_CHUNK)
      const redirect = i === 0 ? '>' : '>>'
      const { errno, stderr } = await exec(
        `mkdir -p "${dir}" 2>/dev/null; printf '%s' '${part}' ${redirect} "${staged}"`,
      )
      if (errno !== 0) {
        await exec(`rm -f "${staged}"`)
        throw new Error(`writeFile: ${stderr}`)
      }
    }
    const { errno, stderr } = await exec(
      `base64 -d "${staged}" > "${tmp}" && chmod 600 "${tmp}" && mv -f "${tmp}" "${path}"; ` +
        `rc=$?; rm -f "${staged}" "${tmp}"; exit $rc`,
    )
    if (errno !== 0) throw new Error(`writeFile: ${stderr}`)
    return
  }

  return mockFs.write(path, content)
}

export async function fileExists(path) {
  assertSafePath(path)
  const fi = findFileInterface()
  if (fi) return fi.exists(path)

  if (isKSU()) {
    const { errno } = await exec(`[ -f "${path}" ]`)
    return errno === 0
  }

  return mockFs.exists(path)
}

/**
 * Open a URL in the external browser. Prefers WebUI X's native Intent API
 * when available, falls back to `am start` via exec, then a plain
 * `window.open` in dev.
 */
export async function openWebsite(link) {
  if (typeof link !== 'string' || !SAFE_URL.test(link)) {
    throw new Error(`unsafe link rejected: ${JSON.stringify(link)}`)
  }
  if (isWebUIX()) {
    try {
      const webui = new WebUI()
      const intent = new Intent(Intent.ACTION_VIEW)
      intent.setData(link)
      webui.startActivity(intent)
      return
    } catch (e) {
      console.error('[bridge] openWebsite via WebUI X failed:', e)
    }
  }
  if (isKSU()) {
    const { errno } = await exec(`am start -a android.intent.action.VIEW -d "${link}"`)
    if (errno === 0) return
  }
  if (typeof window !== 'undefined') window.open(link, '_blank')
}

/**
 * List installed 3rd-party packages, for the "add game/app" pickers.
 * Returns [{ packageName }] — label is resolved lazily per-row via
 * getAppLabel, since batch label lookup differs a lot bridge-to-bridge.
 */
export async function listApps() {
  if (isKSU() && typeof window.ksu.listUserPackages === 'function') {
    try {
      return JSON.parse(window.ksu.listUserPackages()).map((packageName) => ({ packageName }))
    } catch (e) {
      console.error('[bridge] listUserPackages failed:', e)
    }
  }

  const { errno, stdout, stderr } = await exec('pm list packages -3')
  if (errno !== 0) throw new Error(`listApps: ${stderr}`)
  return stdout
    .split('\n')
    .map((l) => l.trim())
    .filter((l) => l.startsWith('package:'))
    .map((l) => ({ packageName: l.slice(8).trim() }))
    .filter((p) => p.packageName)
}

/** Best-effort app label lookup; falls back to the package name. */
export async function getAppLabel(packageName) {
  try {
    if (isKSU() && typeof window.ksu.getPackagesInfo === 'function') {
      const result = JSON.parse(window.ksu.getPackagesInfo(JSON.stringify([packageName])))
      if (result?.[0] && !result[0].error) return result[0].appLabel || packageName
    }
  } catch (e) {
    console.warn('[bridge] getAppLabel failed for', packageName, e)
  }
  return packageName
}

/**
 * Registers a hardware/gesture back handler via WebUI X's WXEventHandler.
 * No-op (returns a no-op unsubscribe) outside WebUI X.
 * @param {() => void} onBack
 * @returns {() => void} unsubscribe
 */
export function onHardwareBack(onBack) {
  if (!isWebUIX() || typeof window === 'undefined') return () => {}
  try {
    const handler = new WXEventHandler()
    return handler.on(window, 'back', onBack)
  } catch (e) {
    console.debug('[bridge] WXEventHandler back listener not available:', e)
    return () => {}
  }
}

// ── yay-specific helpers ────────────────────────────────────────────────────
const CONFIG = '/data/adb/yay/config'
const LOG = '/data/adb/yay/run.log'
const LOG1 = '/data/adb/yay/run.log.1'
const BIN = '/data/adb/modules/yay/bin/yay_apply'
const CACHE = '/data/adb/yay/cache/rules.hash'
// Persistent across module updates. The pre-1.4 location inside the module
// directory is wiped by every update; it is still honoured (read, and removed
// on disable) so a not-yet-migrated install keeps showing the right state.
const WATCH_FLAG = '/data/adb/yay/enable_watch'
const WATCH_FLAG_LEGACY = '/data/adb/modules/yay/enable_watch'

// Unsaved rules.json drafts for --dry-run live OUTSIDE the watched config dir.
export const PREVIEW_RULES = '/data/adb/yay/cache/rules.preview.json'

export const PATHS = { CONFIG, LOG, LOG1, BIN, CACHE, WATCH_FLAG, PREVIEW_RULES }

// ── Config snapshot: ONE root exec for everything ───────────────────────────
// On KernelSU every readFile()/fileExists() is its own root-shell spawn
// (tens of ms each). Opening each tab used to cost its own spawn(s) —
// ~11 in total across the app, each one a visible "loading…" the first time
// a tab was opened. Instead the whole config set + the watcher flag is read
// in a single exec at startup (primeConfigs) and served from memory.
//
// `configCache` always holds "the last known on-disk text" per file
// (null = file missing). It is refreshed by every batch read and updated by
// every writeConfig, so readConfig() never returns something older than the
// app itself last wrote or read. The only thing it cannot see is someone
// editing the files from a terminal while the WebUI is open — a restart of
// the WebUI re-reads.
const CONFIG_FILES = [
  'rules.json',
  'game_config.json',
  'io_config.json',
  'dns_config.json',
  'net_config.json',
]

const configCache = new Map()
let watcherCache = null
let primePromise = null

function parseBatch(stdout) {
  const configs = new Map()
  let watcher = false
  let current = null
  for (const line of stdout.split('\n')) {
    if (line.startsWith('@@F ')) {
      current = line.slice(4).trim()
      configs.set(current, '') // present; content follows (empty file => '')
    } else if (line.startsWith('@@M ')) {
      configs.set(line.slice(4).trim(), null) // missing
      current = null
    } else if (line.startsWith('@@W ')) {
      watcher = line.slice(4).trim() === '1'
      current = null
    } else if (current && line) {
      try {
        configs.set(current, fromBase64(line.trim()))
      } catch {
        configs.set(current, null)
      }
      current = null
    }
  }
  return { configs, watcher }
}

async function batchRead(names) {
  const fi = findFileInterface()

  if (!fi && isKSU()) {
    const loop = names
      .map(
        (n) =>
          `if [ -f "${n}" ]; then echo "@@F ${n}"; base64 -w0 "${n}"; echo; else echo "@@M ${n}"; fi`,
      )
      .join('; ')
    const { errno, stdout } = await exec(
      `cd "${CONFIG}" 2>/dev/null || exit 4; ${loop}; ` +
        `if [ -f "${WATCH_FLAG}" ] || [ -f "${WATCH_FLAG_LEGACY}" ]; then echo "@@W 1"; else echo "@@W 0"; fi`,
    )
    if (errno === 0) return parseBatch(stdout)
    // fall through to per-file reads if the combined command failed
  }

  // WebUI X (synchronous file interface) / dev mock: reads are cheap and
  // involve no root shell, so per-file is fine.
  const configs = new Map()
  await Promise.all(
    names.map(async (n) => {
      try {
        configs.set(n, await readFile(`${CONFIG}/${n}`))
      } catch {
        configs.set(n, null)
      }
    }),
  )
  const watcher =
    (await fileExists(WATCH_FLAG).catch(() => false)) ||
    (await fileExists(WATCH_FLAG_LEGACY).catch(() => false))
  return { configs, watcher }
}

function absorb({ configs, watcher }) {
  for (const [name, text] of configs) configCache.set(name, text)
  watcherCache = watcher
}

/**
 * Kick off the single startup read. Fire-and-forget: it never rejects, and
 * any readConfig()/readSnapshot() that arrives while it is in flight simply
 * waits for it instead of spawning its own exec.
 */
export function primeConfigs() {
  if (!primePromise) {
    primePromise = batchRead(CONFIG_FILES).then(absorb, () => {})
  }
  return primePromise
}

/**
 * Parsed config objects (null = missing/unreadable) + watcher flag.
 * `fresh: true` forces a new batch read (one exec) — used to refresh Home;
 * otherwise the primed/cached data is returned without touching disk.
 */
export async function readSnapshot(names, { fresh = false } = {}) {
  if (!fresh) {
    await primePromise
    if (names.every((n) => configCache.has(n)) && watcherCache !== null) {
      return snapshotOf(names)
    }
  }
  absorb(await batchRead(CONFIG_FILES))
  return snapshotOf(names)
}

function parseOrNull(text) {
  if (text == null) return null
  try {
    return JSON.parse(text)
  } catch {
    return null
  }
}

function snapshotOf(names) {
  const configs = {}
  for (const n of names) configs[n] = parseOrNull(configCache.get(n))
  return { configs, watcher: watcherCache === true }
}

export async function readConfig(name) {
  await primePromise
  if (configCache.has(name)) {
    const text = configCache.get(name)
    if (text === null) throw new Error(`readFile: not found: ${CONFIG}/${name}`)
    return JSON.parse(text)
  }
  const raw = await readFile(`${CONFIG}/${name}`)
  configCache.set(name, raw)
  return JSON.parse(raw)
}

// All config writes go through one queue, so two quick saves (rules + games,
// or a double tap) can never interleave their shell commands. The JSON text
// is snapshotted at call time, so each save writes exactly what was current
// when it was requested.
let writeChain = Promise.resolve()

export async function writeConfig(name, obj) {
  // `async` so a serialisation error becomes a rejection like every other
  // failure; the snapshot below still happens synchronously, at call time.
  const text = JSON.stringify(obj, null, 2)
  const run = writeChain.then(async () => {
    await writeFile(`${CONFIG}/${name}`, text)
    configCache.set(name, text)
  })
  writeChain = run.catch(() => {})
  return run
}

// yay_apply exit codes: 0 ok, 1 ran but something failed, 2 config unreadable
// or invalid, 64 bad usage, 75 busy (another apply holds the lock).
export async function applyRules(extra = '') {
  // The only option ever passed through; anything else never reaches the shell.
  if (extra !== '' && extra !== '--force') throw new Error(`unsupported option: ${JSON.stringify(extra)}`)
  return exec(`${BIN} --rules ${extra}`.trim(), { timeout: APPLY_TIMEOUT_MS })
}

export async function applyGame() {
  return exec(`${BIN} --game`, { timeout: APPLY_TIMEOUT_MS })
}

export async function applyIO() {
  return exec(`${BIN} --io`, { timeout: APPLY_TIMEOUT_MS })
}

export async function applyFull() {
  return exec(`${BIN} --full`, { timeout: APPLY_TIMEOUT_MS })
}

/**
 * Preview rules.json (or an unsaved copy at `configPath`) without changing
 * anything on the device. Returns the plan printed by `yay_apply --dry-run`.
 */
export async function dryRunRules(configPath) {
  const cfg = configPath ? ` --config "${assertSafePath(configPath)}"` : ''
  const { stdout, stderr } = await exec(`${BIN} --rules --dry-run${cfg} 2>&1`, {
    timeout: APPLY_TIMEOUT_MS,
  })
  return stdout || stderr
}

/** One-line toast text for a finished yay_apply run. */
export function describeApply({ errno, stdout, stderr }, okText = 'Applied ✓') {
  const lines = String(stdout || '')
    .trim()
    .split('\n')
    .filter(Boolean)
  const last = lines[lines.length - 1] || ''
  if (errno === 0) return okText
  if (errno === 1) return `Applied with errors${last ? ` — ${last}` : ''} (see Log)`
  if (errno === 2) return 'Config error — see Log'
  if (errno === 75) return 'Busy — another apply is running, try again'
  return `Error: ${String(stderr || last || errno).trim()}`
}

export async function readLog() {
  try {
    return await readFile(LOG)
  } catch {
    return ''
  }
}

export async function readPrevLog() {
  try {
    return await readFile(LOG1)
  } catch {
    return ''
  }
}

/** Whether the inotify watcher is enabled (presence of a flag file). */
export async function isWatcherEnabled() {
  await primePromise
  if (watcherCache !== null) return watcherCache
  try {
    return (await fileExists(WATCH_FLAG)) || (await fileExists(WATCH_FLAG_LEGACY))
  } catch {
    return false
  }
}

// The watcher daemon is started/stopped immediately (no reboot needed); the
// flag file only decides whether service.sh starts it at boot.
const WATCH_BIN = '/data/adb/modules/yay/bin/yay_watch'

export async function setWatcherEnabled(enabled) {
  if (enabled) {
    await writeFile(WATCH_FLAG, '')
    await exec(`${WATCH_BIN} --start`)
  } else {
    await exec(`rm -f "${WATCH_FLAG}" "${WATCH_FLAG_LEGACY}"; ${WATCH_BIN} --stop`)
  }
  watcherCache = enabled
}

// ── Auto Private DNS (yay_dns) ──────────────────────────────────────────────
// The daemon owns its own lifecycle: `--start` detaches it (or makes an
// already-running one reload dns_config.json), `--stop` stops it. Both are
// idempotent, so the UI just calls them after every save.
const DNS_BIN = '/data/adb/modules/yay/bin/yay_dns'

export const DNS_DEFAULT_MOBILE_HOST = '1dot1dot1dot1.cloudflare-dns.com'

/**
 * Same rule as valid_hostname() in src/dns_policy.cpp: >= 2 labels of
 * [a-z0-9-] (1..63 chars, no leading/trailing '-'), total <= 253, and a TLD
 * containing a letter (rejects IP literals — Private DNS needs a hostname).
 */
export function isValidDnsHost(host) {
  const h = String(host ?? '').trim().toLowerCase()
  if (h.length < 1 || h.length > 253) return false
  const labels = h.split('.')
  if (labels.length < 2) return false
  if (!labels.every((l) => /^[a-z0-9]([a-z0-9-]{0,61}[a-z0-9])?$/.test(l))) return false
  return /[a-z]/.test(labels[labels.length - 1])
}

/** Start the daemon, or make a running one reload its config. */
export async function startDnsDaemon() {
  const { errno, stderr } = await exec(`${DNS_BIN} --start`)
  if (errno !== 0) throw new Error(stderr.trim() || `yay_dns --start failed (${errno})`)
}

export async function stopDnsDaemon() {
  await exec(`${DNS_BIN} --stop`)
}

/**
 * Live state straight from the binary: { running, enabled, network,
 * current: {mode, host}, wifi_host, mobile_host } — or null if unavailable
 * (older install without yay_dns, dev browser, unparsable output).
 */
export async function getDnsStatus() {
  try {
    const { errno, stdout } = await exec(`${DNS_BIN} --status`)
    if (errno !== 0) return null
    return JSON.parse(stdout)
  } catch {
    return null
  }
}

// ── Network engine (yay_net) ────────────────────────────────────────────────
// Same contract as yay_dns: `--start` detaches it or makes a running one
// reload net_config.json (idempotent), `--restore` stops it AND puts every
// value back to what the device had.
const NET_BIN = '/data/adb/modules/yay/bin/yay_net'

export async function startNetDaemon() {
  const { errno, stderr } = await exec(`${NET_BIN} --start`)
  if (errno !== 0) throw new Error(stderr.trim() || `yay_net --start failed (${errno})`)
}

export async function restoreNet() {
  await exec(`${NET_BIN} --restore`)
}

/** { running, enabled, profile, foreground, events_ok, tcp, rules, … } or null. */
export async function getNetStatus() {
  try {
    const { errno, stdout } = await exec(`${NET_BIN} --status`)
    if (errno !== 0) return null
    return JSON.parse(stdout)
  } catch {
    return null
  }
}

/** Does this ROM emit the logcat events Smart Auto depends on? */
export async function netSelftest() {
  try {
    const { stdout } = await exec(`${NET_BIN} --selftest`)
    return JSON.parse(stdout)
  } catch {
    return null
  }
}

// ── App lists for the Boost / Isolate pickers ───────────────────────────────

const DEV_APPS = {
  user: ['com.mobile.legends', 'com.android.chrome', 'org.telegram.messenger', 'com.whatsapp', 'com.spotify.music'],
  system: ['com.android.settings', 'com.android.systemui', 'com.google.android.gms'],
}

/** Package names for the 'user' or 'system' tab. */
export async function listAppsDetailed(kind = 'user') {
  if (!isLive()) return DEV_APPS[kind].map((packageName) => ({ packageName }))

  if (isKSU()) {
    try {
      const raw =
        kind === 'system' && typeof window.ksu.listSystemPackages === 'function'
          ? window.ksu.listSystemPackages()
          : kind === 'user' && typeof window.ksu.listUserPackages === 'function'
            ? window.ksu.listUserPackages()
            : null
      if (raw) return JSON.parse(raw).map((packageName) => ({ packageName }))
    } catch (e) {
      console.error('[bridge] listPackages failed:', e)
    }
  }
  const { errno, stdout, stderr } = await exec(`pm list packages ${kind === 'system' ? '-s' : '-3'}`)
  if (errno !== 0) throw new Error(`listApps: ${stderr}`)
  return stdout
    .split('\n')
    .map((l) => l.trim())
    .filter((l) => l.startsWith('package:'))
    .map((l) => ({ packageName: l.slice(8).trim() }))
    .filter((p) => p.packageName)
}

/**
 * Resolve display labels in small batches, yielding to the event loop between
 * them: getPackagesInfo is a synchronous JNI call, and doing 300 packages at
 * once would freeze the picker as it opens. `onChunk({pkg: label})` fires per
 * batch so labels appear progressively.
 */
export async function getAppLabels(names, onChunk) {
  if (!(isKSU() && typeof window.ksu.getPackagesInfo === 'function')) return
  const BATCH = 40
  for (let i = 0; i < names.length; i += BATCH) {
    const slice = names.slice(i, i + BATCH)
    try {
      const res = JSON.parse(window.ksu.getPackagesInfo(JSON.stringify(slice)))
      const chunk = {}
      res.forEach((x, idx) => {
        const name = x?.packageName || slice[idx]
        if (name && x && !x.error) chunk[name] = x.appLabel || name
      })
      onChunk(chunk)
    } catch (e) {
      console.warn('[bridge] getAppLabels batch failed:', e)
    }
    await new Promise((r) => setTimeout(r, 0))
  }
}

/** KernelSU serves launcher icons itself; the <img> falls back to a letter. */
export const appIconUrl = (packageName) => `ksu://icon/${packageName}`

// ── yay_inspect: the "add rule" app inspector ───────────────────────────────
// One read-only call per picked app, run lazily when the user chooses an app —
// never during boot apply. `yay_inspect --app` returns, in one JSON object, the
// app's activities / services / receivers / providers (from the manifests of
// ALL its APKs, with their CURRENT enabled state) and every app-op with its
// current mode. See src/main_inspect.cpp for the exact shape.
const INSPECT_BIN = '/data/adb/modules/yay/bin/yay_inspect'

// Android package-name shape. The native side validates again and never goes
// through a shell for this argument; this just rejects obvious typos before a
// process is spawned.
const PACKAGE_RE = /^[A-Za-z][A-Za-z0-9_]*(\.[A-Za-z0-9_]+)+$/

export const isValidPackageName = (s) => PACKAGE_RE.test(String(s ?? '').trim())

/**
 * @returns {Promise<{
 *   package: string, apks: number, target_sdk: number, app_state: string,
 *   components: Array<{type: 'activity'|'service'|'receiver'|'provider', name: string,
 *     exported: boolean, exported_explicit: boolean, state: 'default'|'enabled'|'disabled',
 *     enabled: boolean, enabled_known: boolean, launcher: boolean,
 *     permission?: string, process?: string, authorities?: string,
 *     tracker?: 'ads'|'analytics', actions?: string[]}>,
 *   appops: Array<{op: string, label: string, category: string, mode: string, touched: boolean}>,
 *   sources: {manifest: boolean, state: boolean, appops: boolean}
 * }>}
 */
export async function inspectApp(packageName) {
  const pkg = String(packageName ?? '').trim()
  if (!PACKAGE_RE.test(pkg)) throw new Error(`invalid package name: ${pkg}`)

  if (!isLive()) {
    await mockDelay(350)
    return mockInspectApp(pkg)
  }

  const { errno, stdout, stderr } = await exec(`${INSPECT_BIN} --app "${pkg}"`)
  if (errno !== 0) throw new Error(stderr.trim() || 'yay_inspect failed')

  let parsed
  try {
    parsed = JSON.parse(stdout)
  } catch {
    throw new Error('could not parse yay_inspect output')
  }
  if (parsed.error) throw new Error(parsed.error)
  return parsed
}

// Representative data, same shape as the real thing, so the whole flow is
// clickable in a plain browser tab and testable without a device.
function mockInspectApp(pkg) {
  const c = (type, name, extra = {}) => ({
    type, name: name.startsWith('.') ? pkg + name : name,
    exported: false, exported_explicit: false, state: 'default', enabled: true, enabled_known: true,
    launcher: false, ...extra,
  })
  return {
    package: pkg, apks: 2, target_sdk: 31, app_state: 'default',
    components: [
      c('activity', '.MainActivity', { exported: true, exported_explicit: true, launcher: true, actions: ['android.intent.action.MAIN'] }),
      c('activity', '.SettingsActivity'),
      c('activity', 'com.google.android.gms.ads.AdActivity', { exported: true, exported_explicit: true, tracker: 'ads' }),
      c('service', '.BackgroundSyncService', { state: 'disabled', enabled: false, process: ':sync' }),
      c('service', 'androidx.work.impl.background.systemalarm.SystemAlarmService', { enabled_known: false }),
      c('receiver', '.BootReceiver', { exported: true, exported_explicit: true, actions: ['android.intent.action.BOOT_COMPLETED', 'android.intent.action.MY_PACKAGE_REPLACED'] }),
      c('receiver', 'com.google.firebase.iid.FirebaseInstanceIdReceiver', { exported: true, exported_explicit: true, permission: 'com.google.android.c2dm.permission.SEND' }),
      c('receiver', 'com.applovin.impl.sdk.AppLovinBroadcastReceiver', { tracker: 'ads', state: 'disabled', enabled: false }),
      c('provider', '.DataProvider', { authorities: pkg + '.data' }),
      c('provider', 'com.google.firebase.provider.FirebaseInitProvider', { tracker: 'analytics', authorities: pkg + '.firebaseinitprovider' }),
    ],
    appops: [
      { op: 'android:coarse_location', label: 'Coarse location', category: 'Location', mode: 'foreground', touched: true },
      { op: 'android:fine_location', label: 'Fine location', category: 'Location', mode: 'default', touched: false },
      { op: 'android:camera', label: 'Camera', category: 'Camera & Mic', mode: 'ignore', touched: true },
      { op: 'android:record_audio', label: 'Record audio', category: 'Camera & Mic', mode: 'default', touched: false },
      { op: 'android:wake_lock', label: 'Keep device awake', category: 'Usage & Background', mode: 'allow', touched: true },
      { op: 'android:get_usage_stats', label: 'Get usage stats', category: 'Usage & Background', mode: 'default', touched: false },
      { op: 'android:system_alert_window', label: 'Draw over other apps', category: 'UI & Windows', mode: 'default', touched: false },
    ],
    sources: { manifest: true, state: true, appops: true },
  }
}

let lastErrorToast = 0

/** User-visible error, rate-limited so a failure loop can't spam the toast. */
export function notifyError(message) {
  const now = Date.now()
  if (now - lastErrorToast < 5000) return
  lastErrorToast = now
  try {
    toast(message)
  } catch {
    /* toast is best-effort */
  }
}
