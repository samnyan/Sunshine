import { notifyKey } from './Notification.vue'
import { createCsrfFetch } from './csrf-fetch'

/** Fetch same-origin Web UI APIs with CSRF protection and notifications. */
export const apiFetch = createCsrfFetch(window.fetch.bind(window), window.location.href, () => {
  notifyKey.error('_common.csrf_error_desc', '_common.csrf_error')
})
