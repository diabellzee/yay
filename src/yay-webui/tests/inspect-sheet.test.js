// @vitest-environment jsdom
import { describe, it, expect, vi, afterEach } from 'vitest'
import { mount, flushPromises } from '@vue/test-utils'

vi.mock('webuix', () => ({ Intent: class {}, WebUI: class {}, WXEventHandler: class {} }))
vi.mock('kernelsu', () => ({ exec: async () => ({ errno: 0, stdout: '', stderr: '' }), toast: () => {} }))

const sleep = (ms) => new Promise((r) => setTimeout(r, ms))
async function waitFor(fn, timeout = 4000) {
  const end = Date.now() + timeout
  for (;;) {
    try { return fn() } catch (e) { if (Date.now() > end) throw e }
    await sleep(20)
  }
}

const PKG = 'com.example.app'
const mountSheet = async (props = {}, { waitRows = true } = {}) => {
  const { default: AppInspectSheet } = await import('@/components/ui/AppInspectSheet.vue')
  const w = mount(AppInspectSheet, {
    props: { show: true, pkg: PKG, label: 'Demo', initialTab: 'receiver', ...props },
    global: { stubs: { Teleport: true, Transition: false } },
    attachTo: document.body,
  })
  if (waitRows) await waitFor(() => expect(document.querySelectorAll('.lazy-row').length).toBeGreaterThan(0))
  return w
}
const rowTitles = () => [...document.querySelectorAll('.lazy-row p:first-child')].map((p) => p.textContent.trim())
const buttonByText = (t) => [...document.querySelectorAll('button')].find((b) => b.textContent.trim().startsWith(t))
const toggleRow = (title, on = true) => {
  const row = [...document.querySelectorAll('.lazy-row')].find((r) => r.querySelector('p').textContent.trim() === title)
  const box = row.querySelector('input[type=checkbox]')
  box.checked = on; box.dispatchEvent(new Event('change'))
}

// A failed assertion must not leave its sheet in the document for the next test to trip over.
afterEach(() => { document.body.innerHTML = '' })

describe('AppInspectSheet', () => {
  it('shows every category with counts, and flags what is already a rule', async () => {
    const w = await mountSheet({ existingComponents: new Set([PKG + '.BootReceiver']) })
    const tabs = [...document.querySelectorAll('[role=tab]')].map((t) => t.textContent.trim())
    expect(tabs).toEqual(['Activities3', 'Services2', 'Receivers3', 'Providers2', 'App ops7'])
    expect(document.querySelector('[role=tab][aria-selected=true]').textContent).toContain('Receivers')

    const boot = [...document.querySelectorAll('.lazy-row')].find((r) => r.textContent.includes('BootReceiver'))
    expect(boot.textContent).toContain('In rules')
    expect(boot.querySelector('input').disabled).toBe(true)
    expect(boot.textContent).toContain('BOOT_COMPLETED')           // intent-filter action surfaced
    w.unmount()
  })

  it('filters (trackers / disabled / search), selects all shown, and emits ready-to-store entries', async () => {
    const w = await mountSheet()
    const tab = (name) => [...document.querySelectorAll('[role=tab]')].find((t) => t.textContent.startsWith(name)).click()
    const chip = (name) => buttonByText(name).click()

    chip('Ads & trackers'); await flushPromises()
    expect(rowTitles()).toEqual(['AppLovinBroadcastReceiver'])
    chip('Disabled now'); await flushPromises()
    expect(rowTitles()).toEqual(['AppLovinBroadcastReceiver'])
    chip('All'); await flushPromises()
    expect(rowTitles().length).toBe(3)

    const input = document.querySelector('input[placeholder^="Search"]')
    input.value = 'firebase'; input.dispatchEvent(new Event('input'))
    await sleep(260); await flushPromises()
    expect(rowTitles()).toEqual(['FirebaseInstanceIdReceiver'])
    input.value = ''; input.dispatchEvent(new Event('input')); await sleep(260); await flushPromises()

    chip('Ads & trackers'); await flushPromises()
    buttonByText('Select all shown').click(); await flushPromises()
    expect(buttonByText('Add 1')).toBeTruthy()

    // an app-op, with its own mode, in the same batch
    tab('App ops'); await flushPromises()
    expect(document.querySelectorAll('.lazy-row').length).toBe(7)
    expect([...document.querySelectorAll('p')].some((p) => p.textContent.trim() === 'Camera & Mic')).toBe(true)   // grouped by category
    chip('Changed'); await flushPromises()
    expect(rowTitles().sort()).toEqual(['Camera', 'Coarse location', 'Keep device awake'])
    toggleRow('Camera'); await flushPromises()
    buttonByText('deny').click(); await flushPromises()
    expect(buttonByText('Add 2')).toBeTruthy()

    buttonByText('Add 2').click()
    const [{ components, appops }] = w.emitted('add')[0]
    expect(components).toEqual([{ package: PKG, component: 'com.applovin.impl.sdk.AppLovinBroadcastReceiver', action: 'disable', note: 'Ad SDK' }])
    expect(appops).toEqual([{ package: PKG, op: 'android:camera', mode: 'deny', note: 'Camera' }])
    w.unmount()
  })

  it('"enable" action, and selection is cleared when the sheet is reopened', async () => {
    const w = await mountSheet()
    ;[...document.querySelectorAll('[role=tab]')].find((t) => t.textContent.startsWith('Services')).click()
    await flushPromises()
    toggleRow('BackgroundSyncService'); await flushPromises()
    buttonByText('enable').click(); await flushPromises()
    buttonByText('Add 1').click()
    expect(w.emitted('add')[0][0].components[0]).toMatchObject({ component: PKG + '.BackgroundSyncService', action: 'enable' })

    await w.setProps({ show: false }); await w.setProps({ show: true })
    await waitFor(() => expect(document.querySelectorAll('.lazy-row').length).toBeGreaterThan(0))
    expect(buttonByText('Add').disabled).toBe(true)                  // nothing selected any more
    expect(document.querySelector('[role=tab][aria-selected=true]').textContent).toContain('Receivers')   // back to initial tab
    w.unmount()
  })

  it('shows the error and a retry when inspecting fails', async () => {
    const w = await mountSheet({ pkg: 'x' }, { waitRows: false })    // not a valid package name
    await waitFor(() => expect(document.body.textContent).toContain('invalid package name'))
    expect(buttonByText('Try again')).toBeTruthy()
    w.unmount()
  })
})
