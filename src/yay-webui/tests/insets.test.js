// Contract for edge-to-edge layout. The WebUI draws under the status bar and the
// gesture bar; if any of these slips, content overlaps the system UI again —
// which jsdom cannot show, so the wiring is pinned here instead.
import { describe, it, expect } from 'vitest'
import { readFileSync, readdirSync, statSync } from 'node:fs'
import { join } from 'node:path'

const SRC = new URL('../src/', import.meta.url).pathname
const read = (p) => readFileSync(join(SRC, p), 'utf8')

function walk(dir) {
  return readdirSync(dir).flatMap((n) => {
    const p = join(dir, n)
    return statSync(p).isDirectory() ? walk(p) : [p]
  })
}

describe('system-bar insets', () => {
  const css = read('assets/main.css')

  for (const side of ['top', 'right', 'bottom', 'left']) {
    it(`--inset-${side} takes the largest of every convention hosts use`, () => {
      const def = css.match(new RegExp(`--inset-${side}:\\s*([^;]+);`))?.[1] ?? ''
      expect(def).toContain('max(')
      expect(def).toContain(`--window-inset-${side}`)         // KernelSU / WebUI X
      expect(def).toContain(`--safe-area-inset-${side}`)      // other hosts
      expect(def).toContain(`env(safe-area-inset-${side}`)    // standard, display cutouts
    })
  }

  it('the app shell starts below the status bar and clears the sides', () => {
    const app = read('App.vue')
    expect(app).toContain("paddingTop: 'var(--inset-top)'")
    expect(app).toContain("paddingLeft: 'var(--inset-left)'")
    expect(app).toContain("paddingRight: 'var(--inset-right)'")
  })

  it('bottom bar and bottom sheets clear the gesture bar', () => {
    expect(read('components/ui/Navigation.vue')).toContain("paddingBottom: 'var(--inset-bottom)'")
    const modal = read('components/ui/Modal.vue')
    expect(modal).toContain("paddingBottom: 'var(--inset-bottom)'")
    expect(modal).toContain("paddingTop: 'var(--inset-top)'")
  })

  it('nothing reads a host-specific inset name directly — only the unified --inset-* does', () => {
    const offenders = walk(SRC)
      .filter((f) => /\.(vue|js|css)$/.test(f) && !f.endsWith('main.css'))
      .filter((f) => /--window-inset|--safe-area-inset|safe-area-inset/.test(readFileSync(f, 'utf8')))
    expect(offenders).toEqual([])
  })

  it('floating buttons ride on the measured navbar, not a magic number', () => {
    for (const f of ['views/Rules.vue', 'views/Games.vue']) {
      const v = read(f)
      expect(v).toContain('calc(var(--nav-height, 64px) + 16px)')
      expect(v).not.toContain('bottom-24')
    }
  })
})
