import { ref, onBeforeUnmount } from 'vue'

/**
 * One toast per view. Each new message restarts the timer: with the previous
 * copy-pasted `setTimeout(() => toast = '')`, an earlier toast's timer would
 * dismiss a later toast early.
 */
export function useToast(defaultMs = 2500) {
  const toast = ref('')
  let timer

  function showToast(msg, ms = defaultMs) {
    toast.value = msg
    clearTimeout(timer)
    timer = setTimeout(() => {
      toast.value = ''
    }, ms)
  }

  onBeforeUnmount(() => clearTimeout(timer))
  return { toast, showToast }
}
