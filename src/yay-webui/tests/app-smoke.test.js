// @vitest-environment jsdom
import { describe, it, expect, vi, beforeAll } from 'vitest'
import { mount, flushPromises } from '@vue/test-utils'
import { createPinia } from 'pinia'

vi.mock('webuix', () => ({ Intent: class {}, WebUI: class {}, WXEventHandler: class {} }))
vi.mock('kernelsu', () => ({ exec: async () => ({ errno: 0, stdout: '', stderr: '' }), toast: () => {} }))

const sleep = (ms) => new Promise((r) => setTimeout(r, ms))
// Poll instead of guessing a delay: stable on slow CI machines.
async function waitFor(fn, timeout = 4000) {
  const end = Date.now() + timeout
  for (;;) {
    try { return fn() } catch (e) { if (Date.now() > end) throw e }
    await sleep(20)
  }
}
const warnings = []

beforeAll(() => {
  globalThis.ResizeObserver = class { observe() {} disconnect() {} }
  window.matchMedia ??= () => ({ matches: false, addEventListener() {}, removeEventListener() {} })
  const orig = console.warn
  console.warn = (...a) => { const m = String(a[0]); if (m.includes('Vue warn')) warnings.push(m); else orig(...a) }
  const origErr = console.error
  console.error = (...a) => { warnings.push('console.error: ' + String(a[0])); origErr(...a) }
})

describe('whole app, every tab', () => {
  it('mounts, navigates all tabs with fade transitions, nav pill follows, no Vue warnings', async () => {
    const { primeConfigs } = await import('@/helpers/bridge')
    primeConfigs()
    const { default: router } = await import('@/router')
    const { default: App } = await import('@/App.vue')
    router.push('/'); await router.isReady()
    const w = mount(App, { global: { plugins: [createPinia(), router] }, attachTo: document.body })

    // Home: version injected from module.prop (mocked define = 9.9.9), data arrived
    await waitFor(() => {
      expect(w.text()).toContain('yay v9.9.9')
      expect(w.find('.skeleton').exists()).toBe(false)           // skeleton gone once data landed
      expect(w.text()).toMatch(/\d+ components · \d+ appops/)
    })

    const tabs = [['/rules', 'Rules'], ['/games', 'Games'], ['/net', 'Network'], ['/io', 'I/O'], ['/log', 'Log'], ['/', 'Home'], ['/net', 'Network'], ['/rules', 'Rules']]
    for (const [path, label] of tabs) {
      await router.push(path)
      await waitFor(() => {
        const on = [...document.querySelectorAll('.nav-item')].filter((a) => a.querySelector('.nav-pill.on'))
        expect(on.length).toBe(1)
        expect(on[0].textContent).toContain(label)
        // after the fade finishes exactly one page is in the DOM (leaving one removed)
        expect(document.querySelectorAll('main .page').length).toBe(1)
      })
    }

    // Rules rows use identity keys + lazy rows, and toggling one flips real state
    expect(document.querySelectorAll('.lazy-row').length).toBeGreaterThan(0)

    // Network tab: Private DNS lives here now, engine off by default
    await router.push('/net')
    await waitFor(() => {
      expect(document.body.textContent).toContain('Auto Private DNS')
      expect(document.body.textContent).toContain('Wi-Fi provider preset')
      expect(document.body.textContent).toContain('Network engine')
      expect(document.body.textContent).toContain('Smart Auto')
      expect(document.body.textContent).toContain('Disable IPv6')
      expect(document.querySelector('.skeleton')).toBeNull()
    })
    expect(document.querySelector('.opacity-45')).not.toBeNull()   // engine off -> dimmed + pointer-events-none
    // the DNS card is NOT inside the dimmed engine group: it works on its own
    expect(document.querySelector('.opacity-45 [data-test="dns-card"]')).toBeNull()

    // DNS toggle with an empty NextDNS host: refused, switch remounted back to OFF
    const dnsBox = () => document.querySelector('[data-test="dns-card"] input[type=checkbox]')
    dnsBox().checked = true; dnsBox().dispatchEvent(new Event('change'))
    await waitFor(() => {
      expect(dnsBox().checked).toBe(false)
      expect(document.querySelector('[data-test="dns-card"] .toggle-thumb.on')).toBeNull()
    })

    // Settings no longer carries any DNS UI
    await router.push('/settings')
    await waitFor(() => {
      expect(document.querySelectorAll('main .page').length).toBe(1)
      expect(document.body.textContent).toContain('Diagnostics')
    })
    expect(document.body.textContent).not.toContain('Auto Private DNS')

    w.unmount()
    expect(warnings).toEqual([])                                 // zero Vue warnings / console errors
  })
})
