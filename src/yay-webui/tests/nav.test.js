// @vitest-environment jsdom
import { describe, it, expect, vi, beforeEach } from 'vitest'

vi.mock('webuix', () => ({ Intent: class {}, WebUI: class {}, WXEventHandler: class {} }))
vi.mock('kernelsu', () => ({ exec: async () => ({ errno: 0, stdout: '', stderr: '' }), toast: () => {} }))

describe('in-app navigation (replaces vue-router)', () => {
  beforeEach(() => { vi.resetModules() })

  it('resolve(): known paths, trailing slash, query/hash, unknown → Home', async () => {
    const { resolve } = await import('@/router/nav')
    expect(resolve('/rules').name).toBe('Rules')
    expect(resolve('/rules/').name).toBe('Rules')
    expect(resolve('/net?x=1').name).toBe('Net')
    expect(resolve('/log#top').name).toBe('Log')
    expect(resolve('/').name).toBe('Home')
    for (const bad of ['/index.html', '/nope', '/rules/extra', '//', '', undefined, null, 42]) {
      expect(resolve(bad).name).toBe('Home')
    }
  })

  it('every destination is reachable and unique', async () => {
    const { ROUTES, topLevelRoutes } = await import('@/router/nav')
    expect(ROUTES.map((r) => r.name).sort()).toEqual(['Games', 'Home', 'Io', 'Log', 'Net', 'Rules', 'Settings'])
    expect(new Set(ROUTES.map((r) => r.path)).size).toBe(ROUTES.length)
    expect(topLevelRoutes).toEqual(ROUTES.map((r) => r.path))
  })

  it('boots at the host URL /index.html and canonicalises it to / without a history entry', async () => {
    window.history.replaceState(null, '', '/index.html')
    const before = window.history.length
    const { route } = await import('@/router/nav')
    expect(route.value.name).toBe('Home')
    expect(window.location.pathname).toBe('/')
    expect(window.history.length).toBe(before)
  })

  it('boots directly on a deep link', async () => {
    window.history.replaceState(null, '', '/games')
    const { route } = await import('@/router/nav')
    expect(route.value.name).toBe('Games')
  })

  it('navigate(): pushes the URL, updates the route, resolves after the DOM tick, no-ops on same route', async () => {
    window.history.replaceState(null, '', '/')
    const { route, navigate } = await import('@/router/nav')
    const len = window.history.length
    await navigate('/rules')
    expect(route.value.name).toBe('Rules')
    expect(window.location.pathname).toBe('/rules')
    expect(window.history.length).toBe(len + 1)

    await navigate('/rules')                       // same route: nothing pushed
    expect(window.history.length).toBe(len + 1)

    await navigate('/definitely-unknown')          // unknown → Home, never a dead URL
    expect(route.value.name).toBe('Home')
    expect(window.location.pathname).toBe('/')
  })

  it('back gesture (popstate) follows history, and a popped unknown URL is repaired', async () => {
    window.history.replaceState(null, '', '/')
    const { route, navigate } = await import('@/router/nav')
    await navigate('/io')
    await navigate('/log')
    window.history.back()
    await new Promise((r) => setTimeout(r, 30))
    expect(route.value.name).toBe('Io')

    window.history.replaceState(null, '', '/garbage')
    window.dispatchEvent(new PopStateEvent('popstate'))
    expect(route.value.name).toBe('Home')
    expect(window.location.pathname).toBe('/')
  })
})
