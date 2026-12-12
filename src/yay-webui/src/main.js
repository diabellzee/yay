import './assets/main.css'

import { createApp } from 'vue'
import { createPinia } from 'pinia'
import App from './App.vue'
import './router/nav' // registers the history + hardware-back handling
import { primeConfigs, notifyError } from './helpers/bridge'

// Start the single root-shell read of all configs NOW — before Vue even
// builds the component tree — so it overlaps with startup instead of
// following it. Every store read waits on this one promise.
primeConfigs()

const app = createApp(App)

// Nothing may fail silently into a blank/stuck UI: log it (console.error is
// kept in production builds) and tell the user once in a while.
app.config.errorHandler = (err, _instance, info) => {
  console.error(`[yay] error in ${info}:`, err)
  notifyError('Unexpected error — see Log')
}
window.addEventListener('unhandledrejection', (e) => {
  console.error('[yay] unhandled rejection:', e.reason)
  notifyError('Unexpected error — see Log')
})

app.use(createPinia())
app.mount('#app')
