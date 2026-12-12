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
// Modals are fixed overlays; the last one in the DOM is the one on top.
const topModal = () => [...document.querySelectorAll('.fixed.inset-0')].filter((e) => e.className.includes('z-[100]')).at(-1)
const within = (sel) => topModal()?.querySelector(sel)
const withinAll = (sel) => [...(topModal()?.querySelectorAll(sel) ?? [])]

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
    const nav = await import('@/router/nav')
    const { default: App } = await import('@/App.vue')
    await nav.navigate('/')
    const pinia = createPinia()
    const w = mount(App, { global: { plugins: [pinia] }, attachTo: document.body })

    // Home: version injected from module.prop (mocked define = 9.9.9), data arrived
    await waitFor(() => {
      expect(w.text()).toContain('yay v9.9.9')
      expect(w.find('.skeleton').exists()).toBe(false)           // skeleton gone once data landed
      expect(w.text()).toMatch(/\d+ components · \d+ appops/)
    })

    const tabs = [['/rules', 'Rules'], ['/games', 'Games'], ['/net', 'Network'], ['/io', 'I/O'], ['/log', 'Log'], ['/', 'Home'], ['/net', 'Network'], ['/rules', 'Rules']]
    for (const [path, label] of tabs) {
      await nav.navigate(path)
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

    // Edge-to-edge: the page must start BELOW the status bar and clear the gesture bar
    const appStyle = document.querySelector('#app').getAttribute('style')
    expect(appStyle).toContain('padding-top: var(--inset-top)')
    expect(document.querySelector('nav').getAttribute('style')).toContain('padding-bottom: var(--inset-bottom)')

    // Rules: + -> app picker -> categories of that app -> rules
    const { useRulesStore } = await import('@/stores/rules')
    const rules = useRulesStore(pinia)
    await waitFor(() => expect(document.querySelector('button[aria-label="Add rule"]')).not.toBeNull())
    const before = rules.components.length
    document.querySelector('button[aria-label="Add rule"]').click()
    await waitFor(() => expect(document.body.textContent).toContain('Choose an app'))
    const appRow = await waitFor(() => {
      const r = withinAll('.lazy-row').find((x) => x.textContent.includes('com.mobile.legends'))
      expect(r).toBeTruthy(); return r
    })
    appRow.click()
    await waitFor(() => expect(within('[role=tab]')).not.toBeNull())
    await waitFor(() => expect(withinAll('.lazy-row').length).toBeGreaterThan(0))
    expect(topModal().textContent).toContain('Receivers')
    const firstRow = within('.lazy-row input[type=checkbox]')
    firstRow.checked = true; firstRow.dispatchEvent(new Event('change'))
    await flushPromises()
    withinAll('button').find((b) => b.textContent.trim() === 'Add 1').click()
    await waitFor(() => expect(rules.components.length).toBe(before + 1))
    expect(rules.components.at(-1).package).toBe('com.mobile.legends')
    expect(rules.components.at(-1).action).toBe('disable')

    // Games: + -> app picker -> the usual form, already filled in
    await nav.navigate('/games')
    await waitFor(() => expect(document.querySelectorAll('main .page').length).toBe(1))
    const gamesBtn = await waitFor(() => { const b = document.querySelector('button[aria-label="Add game"]'); expect(b).not.toBeNull(); return b })
    gamesBtn.click()
    await waitFor(() => expect(document.body.textContent).toContain('Choose a game'))
    const gRow = await waitFor(() => { const r = withinAll('.lazy-row').find((x) => x.textContent.includes('com.whatsapp')); expect(r).toBeTruthy(); return r })
    gRow.click()
    await waitFor(() => expect(topModal()?.textContent).toContain('com.whatsapp'))
    const { useGamesStore } = await import('@/stores/games')
    const games = useGamesStore(pinia)
    const gBefore = games.games.length
    withinAll('button').find((b) => b.textContent.trim() === 'Add').click()
    await waitFor(() => expect(games.games.length).toBe(gBefore + 1))
    expect(games.games.at(-1).package).toBe('com.whatsapp')

    // Network tab: Private DNS lives here now, engine off by default
    await nav.navigate('/net')
    await waitFor(() => {
      expect(document.body.textContent).toContain('Auto Private DNS')
      expect(document.body.textContent).toContain('Wi-Fi provider preset')
      expect(document.body.textContent).toContain('Network engine')
      expect(document.body.textContent).toContain('Smart Auto')
      expect(document.body.textContent).toContain('Disable IPv6')
      expect(document.querySelector('.skeleton')).toBeNull()
    })
    // The two toggles that can add jitter in games carry a visible caution
    // (and only those two).
    const cautions = [...document.querySelectorAll('[data-test="toggle-caution"]')].map((e) => e.textContent)
    expect(cautions.length).toBe(2)
    expect(cautions.some((c) => c.includes('main and render threads'))).toBe(true)
    expect(cautions.some((c) => c.includes('preempt game threads'))).toBe(true)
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
    await nav.navigate('/settings')
    await waitFor(() => {
      expect(document.querySelectorAll('main .page').length).toBe(1)
      expect(document.body.textContent).toContain('Diagnostics')
    })
    expect(document.body.textContent).not.toContain('Auto Private DNS')

    w.unmount()
    expect(warnings).toEqual([])                                 // zero Vue warnings / console errors
  })
})
