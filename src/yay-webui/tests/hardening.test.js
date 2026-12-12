import { describe, it, expect, vi, beforeAll } from 'vitest'
import { readdirSync, readFileSync, statSync } from 'node:fs'
import { join } from 'node:path'

const ctl = vi.hoisted(() => ({ cmds: [] }))
vi.mock('kernelsu', () => ({
  toast: () => {},
  exec: async (cmd) => { ctl.cmds.push(cmd); return { errno: 0, stdout: '', stderr: '' } },
}))
vi.mock('webuix', () => ({ Intent: class {}, WebUI: class {}, WXEventHandler: class {} }))
globalThis.window = { ksu: {} }

let b
beforeAll(async () => { b = await import('@/helpers/bridge') })

describe('shell-injection guards in the bridge', () => {
  const hostile = [
    '/data/adb/yay/x"; rm -rf /; echo "', '/data/adb/yay/$(reboot)', '/data/adb/yay/`id`',
    '/data/adb/yay/a b', '/data/adb/yay/a\nb', '/data/adb/yay/../../etc/shadow', 'relative/path',
    '', null, undefined, 7, '/data/adb/yay/a\\b', "/data/adb/yay/a'b",
  ]

  it('assertSafePath accepts the real config paths and rejects everything hostile', () => {
    for (const ok of [
      '/data/adb/yay/config/rules.json', '/data/adb/yay/run.log.1', '/data/adb/yay/cache/rules.preview.json',
      '/data/adb/yay/enable_watch', '/data/adb/modules/yay/bin/yay_apply',
    ]) expect(b.assertSafePath(ok)).toBe(ok)
    for (const bad of hostile) expect(() => b.assertSafePath(bad)).toThrow(/unsafe path/)
  })

  it('readFile / writeFile / fileExists refuse hostile paths WITHOUT reaching the shell', async () => {
    ctl.cmds.length = 0
    for (const bad of hostile) {
      await expect(b.readFile(bad)).rejects.toThrow(/unsafe path/)
      await expect(b.writeFile(bad, 'x')).rejects.toThrow(/unsafe path/)
      await expect(b.fileExists(bad)).rejects.toThrow(/unsafe path/)
      await expect(b.dryRunRules(bad === '' || bad == null ? 'x"' : bad)).rejects.toThrow(/unsafe path/)
    }
    expect(ctl.cmds).toEqual([])
  })

  it('openWebsite only takes plain http(s) URLs', async () => {
    ctl.cmds.length = 0
    for (const bad of ['javascript:alert(1)', 'https://x.y/a"; reboot; "', 'https://x.y/`id`', 'https://x.y/$(id)',
                       'file:///data/adb', 'https://x.y/a b', 'https://x.y/a\\b', '', null, 5]) {
      await expect(b.openWebsite(bad)).rejects.toThrow(/unsafe link/)
    }
    expect(ctl.cmds).toEqual([])
    await b.openWebsite('https://github.com/user/repo?tab=readme#top')
    expect(ctl.cmds.at(-1)).toContain('https://github.com/user/repo?tab=readme#top')
  })

  it('applyRules only accepts "" or --force', async () => {
    ctl.cmds.length = 0
    for (const bad of ['--dry-run', '; reboot', '--force; reboot', ' --force', '--config /x', null, 5]) {
      await expect(b.applyRules(bad)).rejects.toThrow(/unsupported option/)
    }
    expect(ctl.cmds).toEqual([])
    await b.applyRules()
    await b.applyRules('--force')
    expect(ctl.cmds.length).toBe(2)
  })
})

describe('static guards on the UI source', () => {
  const walk = (dir) => readdirSync(dir).flatMap((f) => {
    const p = join(dir, f)
    return statSync(p).isDirectory() ? walk(p) : /\.(vue|js)$/.test(f) ? [p] : []
  })
  const files = walk(new URL('../src', import.meta.url).pathname)
  const src = (p) => readFileSync(p, 'utf8')

  it('no code path that could turn untrusted strings (app labels, component names) into markup/code', () => {
    // Package/component names come from third-party APK manifests: render
    // them as text only.
    const sinks = /v-html|innerHTML|outerHTML|insertAdjacentHTML|document\.write|\beval\(|new Function\(/
    expect(files.filter((f) => sinks.test(src(f)))).toEqual([])
  })

  it('Composition-API only — required for __VUE_OPTIONS_API__=false in the production build', () => {
    // If this fails, either port the component to <script setup> or drop the
    // define in vite.config.js; the build would otherwise silently break it.
    const options = /export default\s*\{|\bmethods\s*:\s*\{|\bdata\s*\(\s*\)\s*\{|\bmixins\s*:|\bcomputed\s*:\s*\{|\bwatch\s*:\s*\{|\bbeforeCreate\b|\bcreated\s*\(|\bmounted\s*\(\s*\)\s*\{/
    const offenders = files.filter((f) => f.endsWith('.vue') && options.test(src(f)))
    expect(offenders).toEqual([])
  })

  it('no vue-router left, and nothing interpolates into a shell command outside the bridge', () => {
    expect(files.filter((f) => /vue-router|\$router/.test(src(f)) && !f.endsWith('nav.js'))).toEqual([])
    const outside = files.filter((f) => !f.endsWith('bridge.js') && !f.includes('devMock') && /\bexec\(\s*`[^`]*\$\{/.test(src(f)))
    // Views may build the log-export command (constants + a timestamp only).
    expect(outside.map((f) => f.split('/src/').pop())).toEqual(['views/Settings.vue'])
  })
})
