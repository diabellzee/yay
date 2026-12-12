// Minimal in-app navigation, replacing vue-router (26 KB of the 216 KB bundle).
//
// This UI has seven flat destinations and no params, guards, nesting or lazy
// routes, so a router is far more machinery than it needs. History-API based,
// like the router it replaces: each navigation pushes a URL (/rules, /net, …),
// the back gesture pops it, unknown paths (incl. the host's /index.html)
// redirect to "/".
//
// Deliberately imports NO views: views import `navigate` from here, so keeping
// the component table out of this file avoids an import cycle. App.vue maps
// `route.value.name` to a component.

import { shallowRef, nextTick } from 'vue'
import { WebUI } from 'webuix'
import { isWebUIX, onHardwareBack } from '@/helpers/bridge'

export const ROUTES = [
  { path: '/', name: 'Home' },
  { path: '/rules', name: 'Rules' },
  { path: '/games', name: 'Games' },
  { path: '/io', name: 'Io' },
  { path: '/log', name: 'Log' },
  { path: '/net', name: 'Net' },
  { path: '/settings', name: 'Settings' },
]

// Top-level destinations: the hardware back gesture exits the UI from these.
export const topLevelRoutes = ROUTES.map((r) => r.path)

const byPath = new Map(ROUTES.map((r) => [r.path, r]))
const HOME = byPath.get('/')

/** Map any URL path to a known route; unknown paths fall back to Home. */
export function resolve(pathname) {
  let p = typeof pathname === 'string' ? pathname : '/'
  const q = p.search(/[?#]/)
  if (q >= 0) p = p.slice(0, q)
  if (p.length > 1 && p.endsWith('/')) p = p.slice(0, -1)
  return byPath.get(p) ?? HOME
}

const hasWindow = typeof window !== 'undefined'

// shallowRef: the value is a plain descriptor, never deeply reactive.
export const route = shallowRef(resolve(hasWindow ? window.location.pathname : '/'))

// First load at an unknown URL (the host serves /index.html): canonicalise it
// without adding a history entry.
if (hasWindow && window.location.pathname !== route.value.path) {
  window.history.replaceState(window.history.state, '', route.value.path)
}

/** Go to `path`. Resolves once the DOM reflects the new route. */
export function navigate(path) {
  const target = resolve(path)
  if (target.path === route.value.path) return Promise.resolve()
  if (hasWindow) window.history.pushState(null, '', target.path)
  route.value = target
  return nextTick()
}

if (hasWindow) {
  window.addEventListener('popstate', () => {
    const target = resolve(window.location.pathname)
    if (target.path !== window.location.pathname) {
      window.history.replaceState(window.history.state, '', target.path)
    }
    route.value = target
  })
}

// ── WebUI X hardware/gesture back-button support ────────────────────────────
// No-op outside WebUI X (plain KernelSU WebUI has its own native back
// handling; a browser tab just uses the browser's back button).
onHardwareBack(() => {
  if (topLevelRoutes.includes(route.value.path)) {
    if (isWebUIX()) {
      try {
        new WebUI().exit()
      } catch (e) {
        console.error('[nav] WebUI.exit() not available:', e)
      }
    }
    return
  }
  navigate('/')
})
