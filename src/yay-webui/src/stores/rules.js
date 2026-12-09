import { defineStore } from 'pinia'
import { useHomeStore } from '@/stores/home'
import { ref, computed } from 'vue'
import {
  readConfig, writeConfig, writeFile, applyRules, dryRunRules, PREVIEW_RULES,
} from '@/helpers/bridge'

export const useRulesStore = defineStore('rules', () => {
  const components = ref([])
  const appops     = ref([])
  const loading    = ref(false)
  const saving     = ref(false)
  const error      = ref('')
  const searchQ    = ref('')

  const filteredComponents = computed(() => {
    const q = searchQ.value
    if (!q) return components.value
    const lq = q.toLowerCase()
    return components.value.filter(c =>
      c.package.toLowerCase().includes(lq) ||
      c.component.toLowerCase().includes(lq) ||
      (c.note ?? '').toLowerCase().includes(lq)
    )
  })

  async function load() {
    loading.value = true
    error.value   = ''
    try {
      const cfg = await readConfig('rules.json')
      components.value = cfg.components ?? []
      appops.value     = cfg.appops     ?? []
    } catch (e) {
      error.value = e.message
    } finally {
      loading.value = false
    }
  }

  // Disabled or removed entries are REVERTED on the next apply (component back
  // to its default state, appops reset) — yay_apply keeps a journal of what it
  // changed, so toggling a rule off really undoes it.
  const document = () => ({
    _comment: 'yay rules config. enabled:false or deleting an entry reverts it on the next apply.',
    version: 1,
    components: components.value,
    appops:     appops.value,
  })

  async function save() {
    saving.value = true
    try {
      await writeConfig('rules.json', document())
      useHomeStore().invalidate()
    } finally {
      saving.value = false
    }
  }

  // Incremental: only new/changed entries run, removed ones are reverted.
  // (When the watcher is on it fires the same apply — yay_apply's lock makes
  // the second one a no-op instead of a duplicate run.)
  async function saveAndApply() {
    await save()
    return applyRules()
  }

  // Previews the CURRENT (possibly unsaved) list from a draft file outside the
  // watched config dir: nothing is saved, nothing is applied.
  async function previewDryRun() {
    await writeFile(PREVIEW_RULES, JSON.stringify(document(), null, 2))
    return dryRunRules(PREVIEW_RULES)
  }

  const hasComponent = (pkg, comp) => components.value.some((c) => c.package === pkg && c.component === comp)

  /** @returns {boolean} false when an entry for this package+component already exists */
  function addComponent(entry) {
    if (hasComponent(entry.package, entry.component)) return false
    components.value.push({
      package: entry.package,
      component: entry.component,
      action: entry.action ?? 'disable',
      enabled: true,
      note: entry.note ?? '',
    })
    return true
  }

  function removeComponent(idx) { components.value.splice(idx, 1) }
  function toggleComponent(idx) {
    components.value[idx].enabled = !components.value[idx].enabled
  }

  /** @returns {boolean} false when an override for this package+op already exists */
  function addAppop(entry) {
    const trimmedOp = String(entry.op).trim()
    const numericOp = /^-?\d+$/.test(trimmedOp) ? parseInt(trimmedOp, 10) : trimmedOp
    if (appops.value.some((a) => a.package === entry.package && a.op === numericOp)) return false
    appops.value.push({
      package: entry.package,
      op:      numericOp,
      mode:    entry.mode ?? 'ignore',
      enabled: true,
      note:    entry.note ?? '',
    })
    return true
  }

  function removeAppop(idx) { appops.value.splice(idx, 1) }
  function toggleAppop(idx) {
    appops.value[idx].enabled = !appops.value[idx].enabled
  }

  return {
    components, appops, loading, saving, error, searchQ,
    filteredComponents,
    load, save, saveAndApply, previewDryRun,
    addComponent, removeComponent, toggleComponent,
    addAppop, removeAppop, toggleAppop,
  }
})
