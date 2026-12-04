/** Error messages emitted by the Web UI before a CSRF-protected write is executed. */
const csrfErrors = new Set(['Missing CSRF token', 'Invalid CSRF token', 'CSRF token expired'])

/**
 * Add a CSRF header to same-origin Web UI API writes.
 * @param {typeof fetch} fetchRequest The browser's fetch function.
 * @param {string} pageUrl The current Web UI page URL.
 * @param {Function} notifyCsrfError Called if a request is rejected by CSRF protection.
 * @returns {Function} A fetch wrapper for the Web UI's current origin.
 */
export function createCsrfFetch(fetchRequest, pageUrl, notifyCsrfError) {
  const { origin } = new URL(pageUrl)
  const tokens = new Map()

  function tokenRequest(endpoint) {
    if (!tokens.has(endpoint)) {
      const pending = fetchRequest(endpoint, {
        cache: 'no-store', credentials: 'same-origin', redirect: 'error',
      }).then(async response => {
        if (!response.ok) throw new Error('Could not get a CSRF token')
        const { csrf_token: token } = await response.json()
        if (typeof token !== 'string' || !token) throw new Error('Missing CSRF token')
        return token
      })
      tokens.set(endpoint, pending)
      pending.catch(() => invalidate(endpoint, pending))
    }
    return tokens.get(endpoint)
  }

  function invalidate(endpoint, pending) {
    if (tokens.get(endpoint) === pending) tokens.delete(endpoint)
  }

  async function csrfRejected(response) {
    if (response.status !== 400) return false
    const body = await response.clone().json().catch(() => null)
    return csrfErrors.has(body?.error)
  }

  return async function apiFetch(url, options, { initialSetup = false } = {}) {
    const destination = new URL(url, pageUrl)
    const method = (options?.method ?? 'GET').toUpperCase()
    const write = !['GET', 'HEAD', 'OPTIONS'].includes(method)
    const headers = new Headers(options?.headers)
    if (!write || destination.origin !== origin || !destination.pathname.startsWith('/api/')) {
      if (!headers.has('X-CSRF-Token')) return fetchRequest(url, options)
      headers.delete('X-CSRF-Token')
      return fetchRequest(url, { ...options, headers })
    }

    // Keep the token on this origin even if a write receives a redirect.
    const request = { ...options, headers, redirect: 'manual' }
    const suppliedToken = headers.has('X-CSRF-Token')
    const endpoint = initialSetup && destination.pathname === '/api/password' ? '/api/setup-csrf-token' : '/api/csrf-token'
    let pending
    if (!suppliedToken) {
      pending = tokenRequest(endpoint)
      headers.set('X-CSRF-Token', await pending)
    }
    let response = await fetchRequest(url, request)
    if (!(await csrfRejected(response))) return response

    if (!suppliedToken && !(options?.body instanceof ReadableStream)) {
      invalidate(endpoint, pending)
      headers.set('X-CSRF-Token', await tokenRequest(endpoint))
      response = await fetchRequest(url, request)
      if (!(await csrfRejected(response))) return response
    }
    notifyCsrfError()
    return response
  }
}
