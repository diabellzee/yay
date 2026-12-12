<template>
  <div id="app" class="h-screen flex flex-col bg-background text-on-surface overflow-hidden"
    :style="{ paddingTop: 'var(--inset-top)', paddingLeft: 'var(--inset-left)', paddingRight: 'var(--inset-right)' }">
    <main class="main-content flex-1 min-h-0 md:ml-20 overflow-hidden relative">
      <!-- Every destination (tabs and Settings) is a sibling: fade-through. -->
      <transition name="tab">
        <keep-alive>
          <component :is="views[route.name]" :key="route.name" />
        </keep-alive>
      </transition>
    </main>
    <Navigation />
  </div>
</template>

<script setup>
import Navigation from '@/components/ui/Navigation.vue'
import { route } from '@/router/nav'
// Deliberately NOT code-split. On KernelSU the WebUI's assets are served from
// the module directory through a root file read, so every extra chunk is
// another round-trip — and a tab tapped before its chunk arrived would stall
// with no visual feedback. One JS + one CSS file is the cheaper, smoother shape
// for this host.
import Home from '@/views/Home.vue'
import Rules from '@/views/Rules.vue'
import Games from '@/views/Games.vue'
import Io from '@/views/Io.vue'
import Log from '@/views/Log.vue'
import Network from '@/views/Network.vue'
import Settings from '@/views/Settings.vue'

const views = { Home, Rules, Games, Io, Log, Net: Network, Settings }
</script>
