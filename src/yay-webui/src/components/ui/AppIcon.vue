<template>
  <div class="relative shrink-0 overflow-hidden bg-surface-container-high flex items-center justify-center
              text-on-surface-variant font-medium"
    :style="{ width: size + 'px', height: size + 'px', borderRadius: Math.round(size * 0.28) + 'px' }">
    <span :style="{ fontSize: Math.round(size * 0.42) + 'px' }">{{ initial }}</span>
    <!-- KernelSU serves launcher icons on ksu://icon/<package>; if the host cannot (other
         managers, uninstalled app) the letter underneath simply stays. -->
    <img v-if="pkg && !failed" :src="appIconUrl(pkg)" loading="lazy" decoding="async" alt=""
      class="absolute inset-0 w-full h-full object-cover" @error="failed = true" />
  </div>
</template>

<script setup>
import { ref, computed, watch } from 'vue'
import { appIconUrl } from '@/helpers/bridge'

const props = defineProps({
  pkg: { type: String, default: '' },
  label: { type: String, default: '' },
  size: { type: Number, default: 40 },
})

const failed = ref(false)
watch(() => props.pkg, () => (failed.value = false))
const initial = computed(() => (props.label || props.pkg || '?').charAt(0).toUpperCase())
</script>
