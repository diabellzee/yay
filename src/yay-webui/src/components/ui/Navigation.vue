<template>
  <nav ref="navEl"
    class="fixed bottom-0 left-0 right-0 flex items-end
           bg-surface-container shadow-lg z-50
           md:left-0 md:top-0 md:bottom-0 md:right-auto md:w-20 md:h-full md:flex-col md:justify-center"
    :style="{
      paddingBottom: 'var(--inset-bottom)',
    }">
    <div class="w-full h-16 flex items-center justify-around md:h-auto md:flex-col md:gap-2 md:py-6">
      <a v-for="item in items" :key="item.path" :href="item.path"
        :aria-current="active(item) ? 'page' : undefined"
        @click.prevent="navigate(item.path)"
        class="nav-item flex-1 flex flex-col items-center justify-center gap-1 py-1 md:flex-none md:w-full
               text-xs font-medium transition-colors duration-200 no-underline"
        :class="active(item) ? 'text-on-surface' : 'text-on-surface-variant'">
        <div class="nav-icon relative h-8 w-14 flex items-center justify-center">
          <span class="nav-pill" :class="{ on: active(item) }" />
          <component :is="item.icon" :active="active(item)" class="relative" />
        </div>
        <span>{{ item.label }}</span>
      </a>
    </div>
  </nav>
</template>

<script setup>
import { ref, onMounted, onBeforeUnmount } from 'vue'
import { route, navigate } from '@/router/nav'
import IconHome from '@/components/icons/Home.vue'
import IconRules from '@/components/icons/Rules.vue'
import IconGame from '@/components/icons/Game.vue'
import IconIo from '@/components/icons/Io.vue'
import IconLog from '@/components/icons/Log.vue'
import IconNet from '@/components/icons/Network.vue'

const navEl = ref(null)
let ro = null

const items = [
  { path: '/', label: 'Home', icon: IconHome },
  { path: '/rules', label: 'Rules', icon: IconRules },
  { path: '/games', label: 'Games', icon: IconGame },
  { path: '/net', label: 'Network', icon: IconNet },
  { path: '/io', label: 'I/O', icon: IconIo },
  { path: '/log', label: 'Log', icon: IconLog },
]

const active = (item) =>
  item.path === '/' ? route.value.path === '/' : route.value.path.startsWith(item.path)

onMounted(() => {
  ro = new ResizeObserver(([e]) => {
    const h = e.borderBoxSize?.[0]?.blockSize ?? e.target.offsetHeight
    document.documentElement.style.setProperty('--nav-height', `${h}px`)
  })
  ro.observe(navEl.value)
})
onBeforeUnmount(() => ro?.disconnect())
</script>
