<template>
  <div class="page h-full flex flex-col">
    <!-- Header -->
    <div class="sticky top-0 z-10 bg-background">
      <div class="max-w-2xl mx-auto px-5 pt-5 pb-2">
        <div class="flex items-center justify-between">
          <h1 class="text-xl font-semibold text-on-surface">Rules</h1>
          <div class="flex gap-2">
            <button @click="showDryRun" title="Preview"
              class="w-9 h-9 rounded-full bg-surface-container flex items-center justify-center text-on-surface-variant active:bg-surface-container-high transition-colors">
              <EyeIcon />
            </button>
            <button @click="saveAndApply" :disabled="store.saving" title="Save &amp; Apply"
              class="px-3 h-9 rounded-full bg-primary text-on-primary text-sm font-medium flex items-center gap-1.5
                     disabled:opacity-50 active:opacity-80 transition-opacity">
              <PlayIcon />
              Apply
            </button>
          </div>
        </div>
        <!-- Tab bar -->
        <div class="flex mt-3 bg-surface-container rounded-xl p-1 gap-1">
          <button v-for="t in tabs" :key="t.key" @click="tab = t.key"
            class="flex-1 py-1.5 rounded-lg text-sm font-medium transition-colors"
            :class="tab === t.key
              ? 'bg-secondary-container text-on-secondary-container'
              : 'text-on-surface-variant'">
            {{ t.label }}
            <span class="ml-1 text-xs opacity-60">({{ t.count.value }})</span>
          </button>
        </div>
        <!-- Search -->
        <div v-if="tab === 'components'" class="mt-2 bg-surface-container rounded-full flex items-center gap-2 px-3 py-2">
          <SearchIcon class="text-on-surface-variant shrink-0" />
          <input v-model="store.searchQ" placeholder="Search package or component…"
            class="bg-transparent border-none outline-none text-sm text-on-surface placeholder-on-surface-variant flex-1" />
          <button v-if="store.searchQ" @click="store.searchQ = ''" class="text-on-surface-variant">
            <CloseIcon />
          </button>
        </div>
      </div>
    </div>

    <!-- Content -->
    <div class="scrollbar-hidden pb-safe-nav flex-1 min-h-0 overflow-y-auto">
      <div class="max-w-2xl mx-auto px-5 py-2">
        <Skeleton v-if="store.loading" :rows="5" />

        <div v-else-if="store.error" class="text-error text-sm py-4 text-center">{{ store.error }}</div>

        <!-- Components tab -->
        <template v-else-if="tab === 'components'">
          <div class="space-y-1.5">
            <div v-for="c in store.filteredComponents" :key="stableKey(c)" class="md3-list lazy-row">
              <div class="flex items-start px-4 py-3 gap-3">
                <ToggleSwitch :modelValue="c.enabled" @update:modelValue="store.toggleComponent(store.components.indexOf(c))" class="mt-0.5 shrink-0" />
                <div class="flex-1 min-w-0">
                  <p class="text-sm font-medium text-on-surface truncate">{{ shortName(c.component) }}</p>
                  <p class="text-xs text-on-surface-variant truncate mt-0.5">{{ c.package }}</p>
                  <p v-if="c.note" class="text-xs text-primary mt-0.5">{{ c.note }}</p>
                  <span class="inline-block mt-1 text-[10px] px-1.5 py-0.5 rounded-sm font-semibold uppercase"
                    :class="c.action === 'enable'
                      ? 'bg-primary/15 text-primary'
                      : 'bg-error/15 text-error'">
                    {{ c.action }}
                  </span>
                </div>
                <button @click="store.removeComponent(store.components.indexOf(c))"
                  class="p-1.5 rounded-full text-on-surface-variant hover:text-error transition-colors shrink-0 mt-0.5">
                  <TrashIcon />
                </button>
              </div>
            </div>
            <div v-if="store.filteredComponents.length === 0" class="text-center py-8 text-on-surface-variant text-sm">
              No components found
            </div>
          </div>
        </template>

        <!-- Appops tab -->
        <template v-else>
          <div class="space-y-1.5">
            <div v-for="(a, i) in store.appops" :key="stableKey(a)" class="md3-list lazy-row">
              <div class="flex items-start px-4 py-3 gap-3">
                <ToggleSwitch :modelValue="a.enabled" @update:modelValue="store.toggleAppop(i)" class="mt-0.5 shrink-0" />
                <div class="flex-1 min-w-0">
                  <p class="text-sm font-medium text-on-surface">{{ a.package }}</p>
                  <p class="text-xs text-on-surface-variant mt-0.5">op <span class="font-mono">{{ a.op }}</span> → <span class="font-semibold">{{ a.mode }}</span></p>
                  <p v-if="a.note" class="text-xs text-primary mt-0.5">{{ a.note }}</p>
                </div>
                <button @click="store.removeAppop(i)"
                  class="p-1.5 rounded-full text-on-surface-variant hover:text-error transition-colors shrink-0 mt-0.5">
                  <TrashIcon />
                </button>
              </div>
            </div>
            <div v-if="store.appops.length === 0" class="text-center py-8 text-on-surface-variant text-sm">
              No appops overrides
            </div>
          </div>
        </template>
      </div>
    </div>

    <!-- Add: choose an app, then browse its components / app-ops by category -->
    <button @click="openAdd" aria-label="Add rule"
      style="bottom: calc(var(--nav-height, 64px) + 16px)"
      class="fixed right-5 w-14 h-14 bg-primary rounded-2xl flex items-center justify-center
             text-on-primary shadow-lg active:opacity-80 transition-opacity z-10">
      <PlusIcon />
    </button>

    <AppPicker :show="pickerOpen" mode="pick" title="Choose an app"
      description="Next you pick what to disable or override." allow-manual
      @pick="onPick" @manual="openManual" @close="pickerOpen = false" />

    <Modal :show="manualOpen" title="Open by package name" @close="manualOpen = false">
      <div class="px-4 py-2 space-y-2">
        <InputField v-model="manualPkg" label="Package" placeholder="com.example.app" />
        <p v-if="manualPkg && !isValidPackageName(manualPkg)" class="text-[11px] text-error">
          Not a valid Android package name (e.g. com.example.app)
        </p>
      </div>
      <template #actions>
        <button @click="manualOpen = false" class="px-4 py-2 text-sm font-medium text-on-surface-variant">Cancel</button>
        <button @click="confirmManual" :disabled="!isValidPackageName(manualPkg)"
          class="px-4 py-2 text-sm font-medium text-primary disabled:opacity-40">Open</button>
      </template>
    </Modal>

    <AppInspectSheet :show="inspectOpen" :pkg="target.pkg" :label="target.label"
      :initial-tab="tab === 'appops' ? 'appops' : 'receiver'"
      :existing-components="existingComponents" :existing-appops="existingAppops"
      @add="onAdd" @close="inspectOpen = false" />


    <!-- Dry-run modal -->
    <Modal :show="dryRunModal" title="Dry-run preview" @close="dryRunModal = false">
      <div class="px-4 py-2">
        <LoadingSpinner v-if="dryRunLoading" :size="32" />
        <pre v-else class="text-xs text-on-surface font-mono whitespace-pre-wrap break-all max-h-64 overflow-y-auto">{{ dryRunOutput }}</pre>
      </div>
      <template #actions>
        <button @click="dryRunModal = false" class="px-4 py-2 text-sm font-medium text-primary">Close</button>
      </template>
    </Modal>

    <Snackbar :show="!!toast" :message="toast" />
  </div>
</template>

<script setup>
import { ref, computed, onMounted } from 'vue'
import { stableKey } from '@/helpers/stableKey'
import { isValidPackageName } from '@/helpers/bridge'
import { useRulesStore } from '@/stores/rules'
import ToggleSwitch   from '@/components/ui/ToggleSwitch.vue'
import Modal          from '@/components/ui/Modal.vue'
import LoadingSpinner from '@/components/ui/LoadingSpinner.vue'
import Skeleton from '@/components/ui/Skeleton.vue'
import Snackbar       from '@/components/ui/Snackbar.vue'
import SearchIcon     from '@/components/icons/Search.vue'
import CloseIcon      from '@/components/icons/Close.vue'
import PlusIcon       from '@/components/icons/Plus.vue'
import TrashIcon      from '@/components/icons/Trash.vue'
import EyeIcon        from '@/components/icons/Eye.vue'
import PlayIcon       from '@/components/icons/Play.vue'
import InputField     from '@/components/ui/InputField.vue'
import AppPicker      from '@/components/ui/AppPicker.vue'
import AppInspectSheet from '@/components/ui/AppInspectSheet.vue'

const store        = useRulesStore()
const tab          = ref('components')
const toast        = ref('')
const dryRunModal    = ref(false)
const dryRunLoading  = ref(false)
const dryRunOutput   = ref('')

// Add flow: app picker -> (optional manual package) -> inspect sheet
const pickerOpen  = ref(false)
const manualOpen  = ref(false)
const inspectOpen = ref(false)
const manualPkg   = ref('')
const target      = ref({ pkg: '', label: '' })

const tabs = [
  { key: 'components', label: 'Components', count: computed(() => store.components.length) },
  { key: 'appops',     label: 'Appops',     count: computed(() => store.appops.length)     },
]

const shortName = (s) => s.split('.').slice(-2).join('.')

// Mirrors rules_engine.cpp's looks_like_valid_identifier(): letters, digits,
// '.', '_', '$' only; no leading/trailing '.'; no "..". Anything else is
// silently dropped by the backend, so entries are checked before they are added.
function isValidIdentifier(s) {
  if (!s) return false
  if (!/^[A-Za-z0-9._$]+$/.test(s)) return false
  if (s.startsWith('.') || s.endsWith('.')) return false
  if (s.includes('..')) return false
  return true
}

function showToast(msg, ms = 2500) {
  toast.value = msg
  setTimeout(() => (toast.value = ''), ms)
}

onMounted(() => store.load())

async function saveAndApply() {
  const { errno, stderr } = await store.saveAndApply()
  showToast(errno === 0 ? 'Rules applied ✓' : `Error: ${stderr}`)
}

// What this package already has, so the sheet can mark those rows "In rules".
const existingComponents = computed(
  () => new Set(store.components.filter((c) => c.package === target.value.pkg).map((c) => c.component)),
)
const existingAppops = computed(
  () => new Set(store.appops.filter((a) => a.package === target.value.pkg).map((a) => String(a.op))),
)

function openAdd() {
  pickerOpen.value = true
}

function onPick(pkg, label) {
  pickerOpen.value = false
  manualOpen.value = false
  target.value = { pkg, label: label && label !== pkg ? label : '' }
  inspectOpen.value = true
}

function openManual() {
  pickerOpen.value = false
  manualPkg.value = ''
  manualOpen.value = true
}

function confirmManual() {
  const pkg = manualPkg.value.trim()
  if (isValidPackageName(pkg)) onPick(pkg, '')
}

function onAdd({ components, appops }) {
  let added = 0
  let skipped = 0
  for (const c of components) {
    if (!isValidIdentifier(c.package) || !isValidIdentifier(c.component)) { skipped++; continue }
    store.addComponent(c) ? added++ : skipped++
  }
  for (const o of appops) {
    store.addAppop(o) ? added++ : skipped++
  }
  inspectOpen.value = false
  // The tab that just received entries is the one worth looking at.
  if (appops.length && !components.length) tab.value = 'appops'
  else if (components.length) tab.value = 'components'
  showToast(
    added ? `Added ${added} rule${added === 1 ? '' : 's'}${skipped ? ` · ${skipped} skipped` : ''} — Apply to activate`
          : skipped ? 'Nothing added (already in rules, or unsupported name)' : 'Nothing selected',
    3200,
  )
}

async function showDryRun() {
  dryRunModal.value   = true
  dryRunLoading.value = true
  dryRunOutput.value  = ''
  try {
    dryRunOutput.value = await store.previewDryRun()
  } finally {
    dryRunLoading.value = false
  }
}
</script>
