<template>
  <div class="bg-surface-container rounded-2xl" data-test="dns-card">
    <div class="flex items-center justify-between px-4 py-4 gap-4">
      <div class="min-w-0 flex-1">
        <p class="text-sm font-medium text-on-surface">Auto Private DNS</p>
        <p class="text-xs text-on-surface-variant mt-1">
          Wi-Fi uses your NextDNS host; mobile data switches to Cloudflare, which carrier
          filtering doesn't block. Event-driven (no polling). If you change Private DNS
          yourself it stays untouched until you set it back to one of these two hosts,
          or reboot.
        </p>
      </div>
      <LoadingSpinner v-if="dns.saving" :size="20" class="shrink-0" />
      <ToggleSwitch v-else :key="toggleKey" :modelValue="dns.enabled" :disabled="dns.loading"
        @update:modelValue="toggle" class="shrink-0" />
    </div>

    <div class="px-4 pb-4 pt-4 space-y-3 border-t border-outline-variant/15">
      <div class="-mx-4 rounded-xl overflow-hidden">
        <SelectField label="Wi-Fi provider preset" :modelValue="presetFor(dns.wifiHost)"
          :options="PRESET_OPTIONS" @update:modelValue="pickPreset('wifiHost', $event)" />
      </div>
      <InputField v-model="dns.wifiHost" label="Wi-Fi host (your NextDNS endpoint)"
        placeholder="abc123.dns.nextdns.io" />
      <div class="-mx-4 rounded-xl overflow-hidden">
        <SelectField label="Mobile data provider preset" :modelValue="presetFor(dns.mobileHost)"
          :options="PRESET_OPTIONS" @update:modelValue="pickPreset('mobileHost', $event)" />
      </div>
      <InputField v-model="dns.mobileHost" label="Mobile data host"
        placeholder="1dot1dot1dot1.cloudflare-dns.com" />

      <p v-if="statusLine" class="text-xs text-on-surface-variant break-all">{{ statusLine }}</p>

      <div class="flex justify-end">
        <button @click="save" :disabled="dns.saving || dns.loading"
          class="px-4 h-9 rounded-full bg-primary text-on-primary text-sm font-medium
                 disabled:opacity-50 active:opacity-80 transition-opacity">
          Save
        </button>
      </div>
    </div>
  </div>
</template>

<script setup>
import { ref, computed, onActivated } from 'vue'
import { useDnsStore } from '@/stores/dns'
import { DNS_PROVIDERS } from '@/helpers/dnsProviders'
import ToggleSwitch from '@/components/ui/ToggleSwitch.vue'
import SelectField from '@/components/ui/SelectField.vue'
import InputField from '@/components/ui/InputField.vue'
import LoadingSpinner from '@/components/ui/LoadingSpinner.vue'

const emit = defineEmits(['toast'])
const dns = useDnsStore()

// Config loads once (re-reading would clobber unsaved typing); only the
// read-only status line refreshes when the tab is shown again.
dns.load()
onActivated(() => {
  if (dns.loaded) dns.refreshStatus()
})

// Presets only FILL the host field; typing a custom host (your personal
// NextDNS endpoint) always works, and then the preset reads "Custom".
const PRESET_OPTIONS = [
  { value: '', label: 'Custom (type below)' },
  ...DNS_PROVIDERS.map((p) => ({ value: p.host, label: p.label, hint: p.host })),
]
const norm = (host) => String(host).trim().toLowerCase()
const presetFor = (host) => (DNS_PROVIDERS.some((p) => p.host === norm(host)) ? norm(host) : '')
function pickPreset(field, value) {
  if (value) dns[field] = value // '' = "Custom": leave whatever is typed
}

const NET_LABEL = { wifi: 'Wi-Fi', cellular: 'Mobile data', none: 'No network' }

const statusLine = computed(() => {
  const st = dns.status
  if (!st) return ''
  const parts = [st.running ? 'Daemon running' : 'Daemon not running']
  if (st.network) parts.push(NET_LABEL[st.network] ?? st.network)
  const cur = st.current
  if (cur) {
    parts.push(cur.mode === 'hostname' ? `Private DNS: ${cur.host}` : `Private DNS: ${cur.mode || 'unset'}`)
  }
  if (st.config_error) parts.push(`Config error: ${st.config_error}`)
  return parts.join(' · ')
})

const toggleKey = ref(0) // bump to force the switch back to the real state

async function toggle(value) {
  try {
    await dns.save(value)
    emit('toast', value ? 'Auto Private DNS enabled' : 'Auto Private DNS disabled')
  } catch (e) {
    // dns.enabled is only committed on success; re-mount the switch so the
    // native checkbox can't stay visually flipped when validation failed.
    toggleKey.value++
    emit('toast', e.message)
  }
}

async function save() {
  try {
    await dns.save()
    emit('toast', dns.enabled ? 'Saved — applied' : 'Saved (feature is off)')
  } catch (e) {
    emit('toast', e.message)
  }
}
</script>
