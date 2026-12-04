import assert from 'node:assert/strict'
import { test } from 'node:test'
import { createCsrfFetch } from '../../src_assets/common/assets/web/csrf-fetch.js'

const nas = 'https://sunshine-nas.test:47990'
const post = { method: 'POST', headers: { 'Content-Type': 'application/json' }, body: '{}' }
const json = (value, status = 200) => Response.json(value, { status })

test('setup and authenticated writes fetch separate same-origin tokens', async () => {
  const calls = []
  const apiFetch = createCsrfFetch(async (url, options) => {
    calls.push({ url, options, token: new Headers(options.headers).get('X-CSRF-Token') })
    return json({ csrf_token: url, status: true })
  }, `${nas}/welcome`, assert.fail)

  await apiFetch('./api/password', post, { initialSetup: true })
  await apiFetch('./api/config', post)
  await apiFetch('./api/pin', post)
  assert.deepEqual(calls.map(call => [call.url, call.token]), [
    ['/api/setup-csrf-token', null], ['./api/password', '/api/setup-csrf-token'],
    ['/api/csrf-token', null], ['./api/config', '/api/csrf-token'], ['./api/pin', '/api/csrf-token'],
  ])
  assert.equal(calls[0].options.cache, 'no-store')
  assert.equal(calls[0].options.credentials, 'same-origin')
  assert.equal(calls[1].options.redirect, 'manual')
})

test('concurrent rejected writes share a token refresh and keep their request bodies', async () => {
  let issued = 0
  let initialWrites = 0
  let allowFirstAttempts
  const bothStarted = new Promise(resolve => { allowFirstAttempts = resolve })
  const writes = []
  const apiFetch = createCsrfFetch(async (url, options) => {
    if (url === '/api/csrf-token') return json({ csrf_token: `token-${++issued}` })
    const token = options.headers.get('X-CSRF-Token')
    writes.push([url, token, options.body])
    if (token === 'token-1') {
      if (++initialWrites === 2) allowFirstAttempts()
      await bothStarted
      return json({ error: 'CSRF token expired' }, 400)
    }
    return json({ status: true })
  }, `${nas}/config`, assert.fail)

  const results = await Promise.all([
    apiFetch('./api/config', { ...post, body: '{"first":1}' }),
    apiFetch('./api/pin', { ...post, body: '{"second":2}' }),
  ])
  assert.equal(issued, 2)
  assert.equal(results.every(response => response.ok), true)
  assert.deepEqual(writes.filter(([, token]) => token === 'token-2'), [
    ['./api/config', 'token-2', '{"first":1}'], ['./api/pin', 'token-2', '{"second":2}'],
  ])
})

test('GETs and other origins never receive a CSRF token', async () => {
  const calls = []
  const apiFetch = createCsrfFetch(async (url, options) => {
    calls.push([url, new Headers(options?.headers).get('X-CSRF-Token')])
    return json({ status: true })
  }, `${nas}/config`, assert.fail)

  const explicit = { ...post, headers: { 'X-CSRF-Token': 'private-token' } }
  await apiFetch('https://other.invalid:47990/api/config', explicit)
  await apiFetch('https://sunshine-nas.test:47991/api/config', post)
  await apiFetch('./api/config', { headers: explicit.headers })
  assert.deepEqual(calls, [
    ['https://other.invalid:47990/api/config', null],
    ['https://sunshine-nas.test:47991/api/config', null],
    ['./api/config', null],
  ])
})

test('an explicit invalid token is rejected without replacing it', async () => {
  let requests = 0
  let notifications = 0
  const apiFetch = createCsrfFetch(async (url, options) => {
    ++requests
    assert.equal(url, '/api/config')
    assert.equal(options.headers.get('X-CSRF-Token'), 'wrong-token')
    return json({ error: 'Invalid CSRF token' }, 400)
  }, `${nas}/config`, () => { ++notifications })

  const response = await apiFetch('/api/config', { ...post, headers: { 'X-CSRF-Token': 'wrong-token' } })
  assert.equal(response.status, 400)
  assert.equal(requests, 1)
  assert.equal(notifications, 1)
})
