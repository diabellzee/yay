import { describe, it, expect, vi, beforeAll } from 'vitest'
import { execFile } from 'node:child_process'
import { mkdirSync, mkdtempSync, readFileSync, readdirSync, statSync, existsSync } from 'node:fs'
import { tmpdir } from 'node:os'
import { join } from 'node:path'

// Same approach as bridge-batch: real `sh`, /data/adb redirected to a temp dir.
const ctl = vi.hoisted(() => ({ n: 0, cmds: [], root: '', hang: false, gate: null }))
vi.mock('kernelsu', () => ({
  toast: () => {},
  exec: (cmd) => new Promise((res) => {
    ctl.n++; ctl.cmds.push(cmd)
    if (ctl.hang) return                       // never resolves: simulates a wedged command
    const run = () => execFile('sh', ['-c', cmd.split('/data/adb').join(ctl.root)], { maxBuffer: 1 << 26 }, (err, stdout, stderr) =>
      res({ errno: err ? (err.code ?? 1) : 0, stdout, stderr }))
    ctl.gate ? ctl.gate.then(run) : run()
  }),
}))
vi.mock('webuix', () => ({ Intent: class {}, WebUI: class {}, WXEventHandler: class {} }))
globalThis.window = { ksu: {} }

let CFG
beforeAll(() => {
  ctl.root = mkdtempSync(join(tmpdir(), 'yay-webui-w-'))
  CFG = `${ctl.root}/yay/config`
  mkdirSync(CFG, { recursive: true })
})

describe('atomic config writes', () => {
  it('writes via temp file + rename, leaving no temp files behind', async () => {
    const b = await import('@/helpers/bridge')
    await b.writeConfig('rules.json', { a: 1, note: `quote " ' \\ ünïcode 🎮` })
    expect(JSON.parse(readFileSync(`${CFG}/rules.json`, 'utf8')).note).toBe(`quote " ' \\ ünïcode 🎮`)
    expect(readdirSync(CFG).filter((f) => f.includes('.web'))).toEqual([])
    expect(statSync(`${CFG}/rules.json`).mode & 0o777).toBe(0o600)
    expect(ctl.cmds.at(-1)).toContain('mv -f')   // rename, never `> target`
  })

  it('a config larger than one argv is staged in chunks and arrives intact', async () => {
    const b = await import('@/helpers/bridge')
    const big = { components: Array.from({ length: 1500 }, (_, i) => ({
      package: `com.example.app${i}`, component: `com.example.app${i}.SomeVeryLongServiceName${i}`,
      action: 'disable', enabled: true, note: 'x'.repeat(40),
    })) }
    const text = JSON.stringify(big, null, 2)
    expect(text.length).toBeGreaterThan(130_000)       // beyond a single ~128 KiB argv
    const before = ctl.n
    await b.writeConfig('big.json', big)
    expect(ctl.n - before).toBeGreaterThan(2)          // really chunked
    expect(readFileSync(`${CFG}/big.json`, 'utf8')).toBe(text)
    expect(readdirSync(CFG).filter((f) => f.includes('.web'))).toEqual([])
    expect(Math.max(...ctl.cmds.map((c) => c.length))).toBeLessThan(100_000)
  })

  it('overlapping saves are serialised: last write wins, nothing interleaves', async () => {
    const b = await import('@/helpers/bridge')
    let release
    ctl.gate = new Promise((r) => { release = r })     // hold the first write's shell
    const p1 = b.writeConfig('q.json', { v: 1 })
    const p2 = b.writeConfig('q.json', { v: 2 })
    const p3 = b.writeConfig('q.json', { v: 3 })
    await new Promise((r) => setTimeout(r, 30))
    expect(ctl.cmds.filter((c) => c.includes('q.json')).length).toBe(1)   // only the first started
    ctl.gate = null
    release()
    await Promise.all([p1, p2, p3])
    expect(JSON.parse(readFileSync(`${CFG}/q.json`, 'utf8')).v).toBe(3)
  })

  it('a failed write rejects and leaves the previous file untouched', async () => {
    const b = await import('@/helpers/bridge')
    await b.writeConfig('keep.json', { ok: true })
    const circular = {}; circular.self = circular
    await expect(b.writeConfig('keep.json', circular)).rejects.toThrow()
    expect(JSON.parse(readFileSync(`${CFG}/keep.json`, 'utf8')).ok).toBe(true)
    await b.writeConfig('after.json', { still: 'works' })   // queue not poisoned by the failure
    expect(existsSync(`${CFG}/after.json`)).toBe(true)
  })
})

describe('exec timeout', () => {
  it('stops waiting for a wedged command instead of hanging the UI', async () => {
    const b = await import('@/helpers/bridge')
    ctl.hang = true
    const t0 = Date.now()
    const r = await b.exec('sleep 1000', { timeout: 150 })
    ctl.hang = false
    expect(r.errno).toBe(-1)
    expect(r.stderr).toMatch(/timed out/)
    expect(Date.now() - t0).toBeLessThan(2000)
  })
})

describe('describeApply', () => {
  it('maps yay_apply exit codes to a useful one-liner', async () => {
    const { describeApply } = await import('@/helpers/bridge')
    expect(describeApply({ errno: 0, stdout: '', stderr: '' }, 'Rules applied ✓')).toBe('Rules applied ✓')
    expect(describeApply({ errno: 1, stdout: 'rules: applied=3 reverted=0 kept=9 failed=2\n', stderr: '' }))
      .toMatch(/Applied with errors — rules: applied=3.*failed=2/)
    expect(describeApply({ errno: 2, stdout: '', stderr: '' })).toMatch(/Config error/)
    expect(describeApply({ errno: 75, stdout: '', stderr: '' })).toMatch(/Busy/)
    expect(describeApply({ errno: -1, stdout: '', stderr: 'timed out after 330s' })).toMatch(/timed out/)
  })
})
