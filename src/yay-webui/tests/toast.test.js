// @vitest-environment jsdom
import { describe, it, expect, vi, afterEach } from 'vitest'
import { mount } from '@vue/test-utils'
import { defineComponent, h } from 'vue'
import { useToast } from '@/helpers/useToast'

function host(ms) {
  let api
  const C = defineComponent({
    setup() { api = useToast(ms); return () => h('div', api.toast.value) },
  })
  return { wrapper: mount(C), get api() { return api } }
}

describe('useToast', () => {
  afterEach(() => vi.useRealTimers())

  it('shows a message and clears it after the default duration', () => {
    vi.useFakeTimers()
    const { api } = host(2500)
    api.showToast('hello')
    expect(api.toast.value).toBe('hello')
    vi.advanceTimersByTime(2499); expect(api.toast.value).toBe('hello')
    vi.advanceTimersByTime(2);    expect(api.toast.value).toBe('')
  })

  it('a newer toast is NOT dismissed early by the previous toast\'s timer', () => {
    vi.useFakeTimers()
    const { api } = host(2500)
    api.showToast('first')
    vi.advanceTimersByTime(2000)
    api.showToast('second')                       // would have been cleared at t=2500 before the fix
    vi.advanceTimersByTime(1000)                  // t=3000
    expect(api.toast.value).toBe('second')
    vi.advanceTimersByTime(1600)                  // t=4600 > 2000+2500
    expect(api.toast.value).toBe('')
  })

  it('honours a per-call duration and cancels its timer on unmount', () => {
    vi.useFakeTimers()
    const h1 = host(2500)
    h1.api.showToast('long', 6000)
    vi.advanceTimersByTime(5000); expect(h1.api.toast.value).toBe('long')
    h1.wrapper.unmount()
    expect(vi.getTimerCount()).toBe(0)
  })
})
