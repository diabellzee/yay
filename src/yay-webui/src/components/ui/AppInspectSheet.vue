<template>
  <Modal :show="show" :title="label || pkg" :description="label ? pkg : ''" @close="$emit('close')">
    <!-- Controls stay put while the list scrolls -->
    <div class="sticky top-0 z-10 bg-surface px-2 pb-2">
      <div class="flex gap-1.5 overflow-x-auto scrollbar-hidden pb-2" role="tablist">
        <button v-for="t in TABS" :key="t.key" role="tab" :aria-selected="tab === t.key" @click="setTab(t.key)"
          class="shrink-0 rounded-full px-3 h-8 text-xs font-medium"
          :class="tab === t.key ? 'bg-secondary-container text-on-surface' : 'bg-surface-container text-on-surface-variant'">
          {{ t.label }}<span class="ml-1 opacity-70">{{ counts[t.key] }}</span>
        </button>
      </div>

      <div class="bg-surface-container rounded-full flex items-center gap-2 px-3 py-2">
        <SearchIcon class="text-on-surface-variant shrink-0" />
        <input v-model="rawQuery" :placeholder="`Search ${currentTab.label.toLowerCase()}…`"
          class="bg-transparent border-none outline-none text-sm text-on-surface placeholder-on-surface-variant flex-1" />
      </div>

      <div class="flex items-center gap-1.5 mt-2">
        <button v-for="f in filters" :key="f.key" @click="filter = f.key"
          class="shrink-0 rounded-full px-2.5 h-7 text-[11px] font-medium border"
          :class="filter === f.key ? 'border-primary text-primary bg-primary/10' : 'border-outline-variant text-on-surface-variant'">
          {{ f.label }}
        </button>
        <button v-if="selectableCount" @click="toggleAllShown" class="ml-auto shrink-0 text-xs font-medium text-primary px-1">
          {{ allShownSelected ? 'Clear shown' : 'Select all shown' }}
        </button>
      </div>
    </div>

    <Skeleton v-if="loading" :rows="6" />

    <div v-else-if="error" class="px-4 py-8 text-center">
      <p class="text-sm text-error break-words">{{ error }}</p>
      <button @click="load" class="mt-3 px-4 h-9 rounded-full bg-surface-container text-sm text-primary font-medium">Try again</button>
    </div>

    <div v-else-if="!rows.length" class="text-on-surface-variant text-sm py-10 text-center px-4">
      {{ query || filter !== 'all' ? 'Nothing matches' : `This app declares no ${currentTab.label.toLowerCase()}` }}
    </div>

    <div v-else class="pb-2">
      <template v-for="r in rows" :key="r.key">
        <p v-if="r.header" class="px-3 pt-3 pb-1 text-[11px] font-medium uppercase tracking-wide text-primary">{{ r.header }}</p>

        <label v-else class="lazy-row flex items-start gap-3 px-3 py-2.5 rounded-xl cursor-pointer"
          :class="r.inRules ? 'opacity-55 pointer-events-none' : ''">
          <div class="min-w-0 flex-1">
            <p class="text-sm text-on-surface break-all" :class="r.selected ? 'font-medium' : ''">{{ r.title }}</p>
            <p class="text-[11px] text-on-surface-variant break-all">{{ r.subtitle }}</p>
            <div class="flex flex-wrap gap-1 mt-1">
              <span v-for="b in r.badges" :key="b.text" class="rounded px-1.5 py-0.5 text-[10px] font-medium" :class="b.cls">{{ b.text }}</span>
              <span v-if="r.inRules" class="rounded px-1.5 py-0.5 text-[10px] font-medium bg-surface-container-high text-on-surface-variant">In rules</span>
            </div>
            <p v-if="r.detail" class="mt-1 text-[11px] text-on-surface-variant break-all">{{ r.detail }}</p>
          </div>
          <ToggleSwitch class="shrink-0 mt-0.5" :modelValue="r.selected" :disabled="r.inRules"
            @update:modelValue="(v) => select(r.key, v)" />
        </label>
      </template>
    </div>

    <template #actions>
      <div class="w-full space-y-3">
        <div v-if="hasSelectedComponents" class="flex items-center gap-2">
          <span class="text-xs text-on-surface-variant">Components</span>
          <div class="grid grid-cols-2 rounded-full bg-surface-container p-0.5 text-xs font-medium ml-auto">
            <button v-for="a in ['disable', 'enable']" :key="a" @click="componentAction = a"
              class="rounded-full px-3 py-1.5 capitalize"
              :class="componentAction === a ? 'bg-secondary-container text-on-surface' : 'text-on-surface-variant'">{{ a }}</button>
          </div>
        </div>
        <div v-if="hasSelectedOps" class="flex items-center gap-2">
          <span class="text-xs text-on-surface-variant">App ops</span>
          <div class="grid grid-cols-4 rounded-full bg-surface-container p-0.5 text-xs font-medium ml-auto">
            <button v-for="m in OP_MODES" :key="m" @click="opMode = m"
              class="rounded-full px-2.5 py-1.5"
              :class="opMode === m ? 'bg-secondary-container text-on-surface' : 'text-on-surface-variant'">{{ m }}</button>
          </div>
        </div>
        <div class="flex justify-end gap-2">
          <button @click="$emit('close')" class="px-4 h-10 rounded-full text-sm font-medium text-on-surface-variant">Cancel</button>
          <button @click="add" :disabled="!selectedCount"
            class="px-4 h-10 rounded-full bg-primary text-on-primary text-sm font-medium disabled:opacity-40">
            {{ selectedCount ? `Add ${selectedCount}` : 'Add' }}
          </button>
        </div>
      </div>
    </template>
  </Modal>
</template>

<script setup>
import { ref, reactive, computed, watch, onBeforeUnmount } from 'vue'
import Modal from '@/components/ui/Modal.vue'
import ToggleSwitch from '@/components/ui/ToggleSwitch.vue'
import Skeleton from '@/components/ui/Skeleton.vue'
import SearchIcon from '@/components/icons/Search.vue'
import { inspectApp } from '@/helpers/bridge'

const props = defineProps({
  show: Boolean,
  pkg: { type: String, default: '' },
  label: { type: String, default: '' },
  initialTab: { type: String, default: 'receiver' },
  // What the Rules list already holds for THIS package, so those rows read
  // "In rules" instead of being added twice.
  existingComponents: { type: Object, default: () => new Set() },
  existingAppops: { type: Object, default: () => new Set() },
})
const emit = defineEmits(['add', 'close'])

const TABS = [
  { key: 'activity', label: 'Activities' },
  { key: 'service', label: 'Services' },
  { key: 'receiver', label: 'Receivers' },
  { key: 'provider', label: 'Providers' },
  { key: 'appops', label: 'App ops' },
]
const OP_MODES = ['ignore', 'deny', 'allow', 'default']

const tab = ref('receiver')
const filter = ref('all')
const rawQuery = ref('')
const query = ref('')
const loading = ref(false)
const error = ref('')
const data = ref(null)
const selected = reactive(new Set())   // "c:<class>" | "o:<op>"
const componentAction = ref('disable')
const opMode = ref('ignore')

let debounce = null
watch(rawQuery, (v) => {
  clearTimeout(debounce)
  debounce = setTimeout(() => (query.value = v.trim().toLowerCase()), 180)
})
onBeforeUnmount(() => clearTimeout(debounce))

let token = 0
async function load() {
  const mine = ++token
  loading.value = true
  error.value = ''
  try {
    const d = await inspectApp(props.pkg)
    if (mine === token) data.value = d
  } catch (e) {
    if (mine === token) error.value = e.message
  } finally {
    if (mine === token) loading.value = false
  }
}

// Every time the sheet opens (or targets another app) start clean and re-read:
// component state can have changed since the last look.
watch(() => [props.show, props.pkg], ([shown, pkg]) => {
  if (!shown || !pkg) return
  data.value = null
  selected.clear()
  rawQuery.value = ''
  query.value = ''
  filter.value = 'all'
  tab.value = TABS.some((t) => t.key === props.initialTab) ? props.initialTab : 'receiver'
  componentAction.value = 'disable'
  opMode.value = 'ignore'
  load()
}, { immediate: true })

const currentTab = computed(() => TABS.find((t) => t.key === tab.value))

function setTab(key) {
  tab.value = key
  filter.value = 'all'
}

const filters = computed(() =>
  tab.value === 'appops'
    ? [{ key: 'all', label: 'All' }, { key: 'changed', label: 'Changed' }]
    : [
        { key: 'all', label: 'All' },
        { key: 'tracker', label: 'Ads & trackers' },
        { key: 'exported', label: 'Exported' },
        { key: 'disabled', label: 'Disabled now' },
      ],
)

const counts = computed(() => {
  const c = { activity: 0, service: 0, receiver: 0, provider: 0, appops: data.value?.appops?.length ?? 0 }
  for (const x of data.value?.components ?? []) c[x.type]++
  return c
})

const shortActions = (actions) =>
  (actions ?? []).slice(0, 2).map((a) => a.replace(/^android\.intent\.action\./, '')).join(' · ')

const MODE_CLASS = {
  allow: 'bg-primary/15 text-primary',
  ignore: 'bg-error/15 text-error',
  deny: 'bg-error/15 text-error',
  foreground: 'bg-secondary-container text-on-surface',
}

function componentRow(c) {
  const cut = c.name.lastIndexOf('.')
  const key = `c:${c.name}`
  const badges = []
  if (c.state === 'disabled') badges.push({ text: 'disabled', cls: 'bg-error/15 text-error' })
  else if (c.state === 'enabled') badges.push({ text: 'enabled by override', cls: 'bg-primary/15 text-primary' })
  else if (!c.enabled_known) badges.push({ text: 'default set by app', cls: 'bg-surface-container-high text-on-surface-variant' })
  if (c.tracker) badges.push({ text: c.tracker === 'ads' ? 'ads' : 'analytics', cls: 'bg-error/15 text-error' })
  if (c.launcher) badges.push({ text: 'launcher', cls: 'bg-secondary-container text-on-surface' })
  if (c.exported) badges.push({ text: 'exported', cls: 'bg-surface-container-high text-on-surface-variant' })
  const bits = [shortActions(c.actions), c.process && `process ${c.process}`, c.authorities && c.authorities.split(';')[0]].filter(Boolean)
  return {
    key,
    title: c.name.slice(cut + 1),
    subtitle: cut > 0 ? c.name.slice(0, cut) : '',
    badges,
    detail: bits.join(' · '),
    inRules: props.existingComponents.has(c.name),
    selected: selected.has(key),
    raw: c,
  }
}

function opRow(o) {
  const key = `o:${o.op}`
  const badges = [{ text: o.mode, cls: MODE_CLASS[o.mode] ?? 'bg-surface-container-high text-on-surface-variant' }]
  if (o.uid_mode) badges.push({ text: 'uid', cls: 'bg-surface-container-high text-on-surface-variant' })
  return {
    key,
    title: o.label,
    subtitle: o.op,
    badges,
    detail: '',
    inRules: props.existingAppops.has(o.op),
    selected: selected.has(key),
    raw: o,
  }
}

const shown = computed(() => {
  const d = data.value
  if (!d) return []
  const q = query.value
  if (tab.value === 'appops') {
    return d.appops
      .filter((o) => (filter.value !== 'changed' || o.touched) &&
        (!q || o.op.toLowerCase().includes(q) || o.label.toLowerCase().includes(q) || o.category.toLowerCase().includes(q)))
      .map(opRow)
  }
  return d.components
    .filter((c) => c.type === tab.value)
    .filter((c) => {
      if (filter.value === 'tracker' && !c.tracker) return false
      if (filter.value === 'exported' && !c.exported) return false
      if (filter.value === 'disabled' && c.state !== 'disabled') return false
      return !q || c.name.toLowerCase().includes(q) || (c.actions ?? []).some((a) => a.toLowerCase().includes(q))
    })
    .map(componentRow)
})

// What the template renders: the same rows, with category headers on App ops.
const rows = computed(() => {
  if (tab.value !== 'appops') return shown.value
  const byCat = new Map()
  for (const r of shown.value) {
    const cat = r.raw.category
    if (!byCat.has(cat)) byCat.set(cat, [])
    byCat.get(cat).push(r)
  }
  const out = []
  for (const cat of [...byCat.keys()].sort((a, b) => (a === 'Other') - (b === 'Other') || a.localeCompare(b))) {
    out.push({ key: `h:${cat}`, header: cat })
    out.push(...byCat.get(cat).sort((a, b) => a.title.localeCompare(b.title)))
  }
  return out
})

const selectable = computed(() => shown.value.filter((r) => !r.inRules))
const selectableCount = computed(() => selectable.value.length)
const allShownSelected = computed(() => selectable.value.length > 0 && selectable.value.every((r) => r.selected))

function select(key, on) {
  if (on) selected.add(key)
  else selected.delete(key)
}

function toggleAllShown() {
  const on = !allShownSelected.value
  for (const r of selectable.value) select(r.key, on)
}

const selectedCount = computed(() => selected.size)
const hasSelectedComponents = computed(() => [...selected].some((k) => k.startsWith('c:')))
const hasSelectedOps = computed(() => [...selected].some((k) => k.startsWith('o:')))

function add() {
  const d = data.value
  if (!d || !selected.size) return
  const components = d.components
    .filter((c) => selected.has(`c:${c.name}`))
    .map((c) => ({
      package: props.pkg,
      component: c.name,
      action: componentAction.value,
      note: c.tracker ? (c.tracker === 'ads' ? 'Ad SDK' : 'Analytics SDK') : '',
    }))
  const appops = d.appops
    .filter((o) => selected.has(`o:${o.op}`))
    .map((o) => ({ package: props.pkg, op: o.op, mode: opMode.value, note: o.label }))
  emit('add', { components, appops })
}
</script>
