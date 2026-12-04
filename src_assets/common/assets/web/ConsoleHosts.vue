<script setup>
import { AudioLines, Gamepad2, Monitor, Plus, Radar, Settings } from '@lucide/vue'
import { computed, nextTick, onMounted, onUnmounted, ref, watch } from 'vue'
import { useI18n } from 'vue-i18n'
import { apiFetch } from './fetch_utils'
import ChiakiTransfer from './ChiakiTransfer.vue'
import ConsoleProfiles from './ConsoleProfiles.vue'
import ConsolePsnAccount from './ConsolePsnAccount.vue'

const { t, te } = useI18n()
const hosts = ref([])
const session = ref({})
const discovered = ref([])
const idleSeconds = ref(null)
const savedIdleSeconds = ref(null)
const loaded = ref(false)
const busy = ref(false)
const loadError = ref('')
const error = ref('')
const operation = ref(null)
const dialog = ref(null)
const view = ref('')
const dialogError = ref('')
const message = ref('')
const hostForm = ref(null)
const draft = ref(null)
const pin = ref('')
const passcode = ref('')
const tracks = [
  { label: 'video', flag: 'video_connected', icon: Monitor },
  { label: 'audio', flag: 'audio_connected', icon: AudioLines },
  { label: 'controller', flag: 'controller_connected', icon: Gamepad2 },
]
const powerColors = { on: 'text-bg-success', standby: 'text-bg-warning', unknown: 'text-bg-secondary' }
const dialogTitle = computed(() => {
  if (view.value === 'edit') return draft.value?.id ? 'edit_host' : 'new'
  return view.value === 'scan' ? 'discover' : 'settings'
})
const pending = computed(() => ['queued', 'running'].includes(operation.value?.state))
const canCancelOperation = computed(() => pending.value && operation.value.action !== 'disconnect' && !operation.value.reused)
const sessionTransition = computed(() => ['connecting', 'reconnecting', 'stopping'].includes(session.value.state))
const liveHost = computed(() =>
  sessionTransition.value || session.value.state === 'connected'
    ? session.value.host_id
    : '',
)
const savedHost = computed(() => hosts.value.find((host) => host.id === draft.value?.id))
const editingLiveHost = computed(() => Boolean(liveHost.value && liveHost.value === draft.value?.id))
const canSignIn = computed(
  () => savedHost.value && draft.value.name === savedHost.value.name && draft.value.address === savedHost.value.address,
)
const ipCheck = computed(() =>
  operation.value?.action === 'discover' && operation.value.address === draft.value?.address
    ? operation.value
    : null,
)
let timer
const request = new AbortController()
let refreshSequence = 0

watch(() => session.value.login_pin_required ? session.value.host_id : null, () => {
  passcode.value = ''
})

function failureText(code) {
  if (te('console_hosts.errors.' + code)) return t('console_hosts.errors.' + code)
  if (te('chiaki_transfer.' + code)) return t('chiaki_transfer.' + code)
  return code || t('console_hosts.failed')
}

async function showDialog(mode) {
  view.value = mode
  if (mode === 'settings') idleSeconds.value = savedIdleSeconds.value
  dialogError.value = message.value = ''
  await nextTick()
  if (!dialog.value?.open) dialog.value?.showModal()
}

function resetDialog() {
  if (dialog.value?.open) return
  view.value = ''
  draft.value = null
  pin.value = dialogError.value = message.value = ''
}

async function requestHost(action, fields = {}) {
  const response = await apiFetch('/api/console/hosts', {
    method: 'POST',
    cache: 'no-store',
    headers: { 'Content-Type': 'application/json' },
    body: JSON.stringify({ action, ...fields }),
    signal: request.signal,
  })
  const result = await response.json().catch(() => ({}))
  if (!response.ok || !result.status) throw new Error(failureText(result.error))
  return result
}

/** Poll in-flight commands until their terminal result is available. */
async function refresh() {
  const sequence = ++refreshSequence
  const previous = pending.value ? operation.value : null
  const path = previous ? `/api/console/hosts?operation=${previous.id}` : '/api/console/hosts'
  let result
  try {
    const response = await apiFetch(path, { cache: 'no-store', signal: request.signal })
    result = await response.json().catch(() => ({}))
    if (sequence !== refreshSequence || request.signal.aborted) return
    if (!response.ok || !Array.isArray(result.hosts) || !result.session) {
      if (response.status === 400 && previous) {
        operation.value = null
        const target = dialog.value?.open ? dialogError : error
        target.value = failureText(result.error)
      } else {
        loadError.value = failureText(result.error)
      }
      return
    }
  } catch (failure) {
    if (sequence === refreshSequence && !request.signal.aborted) loadError.value = failure.message
    return
  }
  loadError.value = ''
  hosts.value = result.hosts
  session.value = result.session
  if (idleSeconds.value === null) idleSeconds.value = result.idle_seconds
  savedIdleSeconds.value = result.idle_seconds
  loaded.value = true
  if (!previous || !result.operation) return
  operation.value = { ...previous, ...result.operation }
  if (previous.action === 'discover' && !previous.address) discovered.value = result.operation.found || []
  if (previous.state === result.operation.state) return
  if (result.operation.state === 'succeeded' && previous.action === 'pair' && draft.value?.id === previous.hostId) {
    message.value = t('console_hosts.paired')
  }
  const connectionFailure = ['connect', 'reconnect'].includes(previous.action) && session.value.state === 'failed' && session.value.host_id === previous.hostId
  if (result.operation.state === 'failed' && !connectionFailure) {
    const target = dialog.value?.open ? dialogError : error
    target.value = failureText(result.operation.error)
  }
}

async function poll() {
  if (!busy.value) await refresh()
  schedulePoll()
}

/** Sample operation progress promptly without keeping overlapping poll timers. */
function schedulePoll() {
  clearTimeout(timer)
  if (!request.signal.aborted) timer = setTimeout(poll, pending.value || sessionTransition.value ? 700 : 3000)
}

function trackOperation(id, action, fields = {}, reused = false) {
  operation.value = { id, action, hostId: fields.id, address: fields.address, state: 'queued', reused }
}

async function run(task) {
  if (busy.value) return
  busy.value = true
  refreshSequence++
  const target = dialog.value?.open ? dialogError : error
  target.value = message.value = ''
  try {
    await task()
  } catch (failure) {
    if (!request.signal.aborted) target.value = failure.message
  } finally {
    if (!request.signal.aborted) await refresh()
    busy.value = false
    schedulePoll()
  }
}

function command(action, fields = {}) {
  return run(async () => {
    const result = await requestHost(action, fields)
    if (result.operation) trackOperation(result.operation, action, fields, result.operation_reused === true)
    if (action === 'discover' && !fields.address) discovered.value = []
    if (action === 'login_pin') passcode.value = ''
    if (action === 'retention') message.value = t('console_hosts.settings_saved')
  })
}

async function editHost(host, address = host?.address || '') {
  draft.value = {
    id: host?.id || '',
    name: host?.name || '',
    address,
    account: '',
    accountReady: !host?.id,
  }
  pin.value = ''
  const form = draft.value
  await showDialog('edit')
  if (!form.id) return
  try {
    const result = await requestHost('details', { id: form.id })
    if (draft.value !== form || form.accountReady) return
    form.account = result.account_id
    form.accountReady = true
  } catch (failure) {
    if (draft.value === form) dialogError.value = failure.message
  }
}

function chooseDiscovered(host) {
  const id = host.id.replace(/[:-]/g, '').toLowerCase()
  const saved =
    hosts.value.find((row) => row.discovery_id?.toLowerCase() === id) ||
    hosts.value.find((row) => !row.registered && row.address === host.address)
  editHost(saved || { name: host.name || host.address }, host.address)
}

async function scan() {
  await showDialog('scan')
  await command('discover')
}

function saveHost(pair = false) {
  if (!hostForm.value?.reportValidity()) return
  const form = draft.value
  return run(async () => {
    const fields = { id: form.id, name: form.name, address: form.address }
    const changed = !savedHost.value || form.name !== savedHost.value.name || form.address !== savedHost.value.address
    if (!pair || changed) {
      if (!pair && form.accountReady) fields.account_id = form.account
      const result = await requestHost('save', fields)
      form.id = result.id
    }
    if (pair) {
      const code = pin.value
      pin.value = ''
      const result = await requestHost('pair', { id: form.id, account_id: form.account, pin: code })
      trackOperation(result.operation, 'pair', { id: form.id })
    } else {
      dialog.value?.close()
    }
  })
}

function confirmAction(action, host) {
  if (!window.confirm(t('console_hosts.confirm_' + action, { name: host.name }))) return
  if (action === 'remove') {
    return run(async () => {
      await requestHost(action, { id: host.id })
      dialog.value?.close()
    })
  }
  return command(action, { id: host.id, confirmed: true })
}

async function trackPsnRegistration(id) {
  trackOperation(id, 'pair', { id: draft.value?.id })
  await refresh()
  schedulePoll()
}

onMounted(poll)
onUnmounted(() => {
  request.abort()
  clearTimeout(timer)
})
</script>

<template>
  <section class="mb-4" aria-labelledby="remote-play-hosts-heading">
    <header class="d-flex flex-wrap align-items-center justify-content-between gap-2 mb-3">
      <h2 id="remote-play-hosts-heading" class="h4 mb-0">{{ $t('console_hosts.hosts') }}</h2>
      <button type="button" class="btn btn-outline-secondary" :disabled="busy" @click="showDialog('settings')">
        <Settings :size="16" class="me-1" aria-hidden="true" />
        {{ $t('console_hosts.settings') }}
      </button>
    </header>

    <div class="d-flex flex-wrap gap-2 mb-3">
      <button type="button" class="btn btn-primary" :disabled="busy || pending" @click="scan">
        <Radar :size="18" class="me-1" aria-hidden="true" />
        {{ $t('console_hosts.discover') }}
      </button>
      <button type="button" class="btn btn-outline-secondary" :disabled="busy || pending" @click="editHost()">
        <Plus :size="18" class="me-1" aria-hidden="true" />
        {{ $t('console_hosts.new') }}
      </button>
    </div>

    <div v-if="error" class="alert alert-danger d-flex justify-content-between align-items-start gap-2" role="alert">
      <span>{{ error }}</span>
      <button class="btn-close" type="button" :aria-label="$t('_common.dismiss')" @click="error = ''"></button>
    </div>
    <p v-if="loadError" class="alert alert-danger" role="alert">{{ loadError }}</p>
    <p v-else-if="!loaded" class="text-body-secondary" role="status">{{ $t('_common.loading') }}</p>
    <p v-if="pending && view === ''" class="d-flex flex-wrap align-items-center gap-2" role="status">
      {{ $t(operation.action === 'discover' ? 'chiaki_transfer.searching' : 'console_hosts.working') }}
      <button
        v-if="canCancelOperation"
        class="btn btn-sm btn-outline-secondary"
        :disabled="busy"
        @click="command('cancel', { operation: operation.id })"
      >
        {{ $t('_common.cancel') }}
      </button>
    </p>

    <div v-if="hosts.length" class="row g-3">
      <div v-for="host in hosts" :key="host.id" class="col-12 col-sm-6 col-lg-4 col-xl-3">
        <article class="card h-100 shadow-sm">
          <div class="card-body d-flex flex-column">
            <div class="d-flex flex-wrap gap-2 align-items-start justify-content-between">
              <h3 class="h5 card-title text-break mb-0">{{ host.name }}</h3>
              <span class="badge" :class="powerColors[host.power] || powerColors.unknown">
                {{ $t('console_hosts.power.' + (host.power || 'unknown')) }}
              </span>
            </div>
            <p class="card-subtitle text-body-secondary mt-1 mb-3">{{ host.address }}</p>
            <ul class="list-unstyled mb-2">
              <li v-for="track in tracks" :key="track.flag" class="d-flex align-items-center gap-2 py-1">
                <component :is="track.icon" :size="16" aria-hidden="true" />
                <span>{{ $t('console_hosts.tracks.' + track.label) }}</span>
                <span
                  class="badge ms-auto"
                  :class="session.host_id === host.id && session[track.flag] ? 'text-bg-success' : 'text-bg-secondary'"
                >
                  {{
                    $t(
                      session.host_id === host.id && session[track.flag]
                        ? 'console_hosts.connected'
                        : 'console_hosts.disconnected',
                    )
                  }}
                </span>
              </li>
            </ul>
            <p v-if="!host.registered" class="form-text mb-2">{{ $t('console_hosts.unpaired') }}</p>
            <p
              v-else-if="session.host_id === host.id && ['connecting', 'reconnecting', 'stopping', 'failed'].includes(session.state)"
              class="form-text mb-2"
              role="status"
            >
              {{ session.state === 'failed' && session.error ? failureText(session.error) : $t('console_hosts.states.' + session.state) }}
              <span v-if="session.state === 'reconnecting' && session.error">{{ failureText(session.error) }}</span>
            </p>
            <div class="mt-auto d-flex flex-wrap gap-2 pt-2">
              <button
                v-if="host.registered && (liveHost !== host.id || session.state !== 'connected')"
                type="button"
                class="btn btn-sm btn-outline-secondary"
                :disabled="busy || pending || host.power === 'on'"
                @click="command('wake', { id: host.id })"
              >
                {{ $t('console_hosts.wake') }}
              </button>
              <button
                v-if="host.registered && liveHost === host.id && session.state === 'connected'"
                type="button"
                class="btn btn-sm btn-outline-warning"
                :disabled="busy || pending || !session.controller_connected"
                @click="confirmAction('standby', host)"
              >
                {{ $t('console_hosts.standby') }}
              </button>
              <button
                v-if="host.registered && liveHost === host.id"
                type="button"
                class="btn btn-sm btn-outline-primary"
                :disabled="busy || session.state === 'stopping'"
                @click="command('disconnect', { id: host.id })"
              >
                {{ $t('console_hosts.disconnect') }}
              </button>
              <button
                v-else-if="host.registered"
                type="button"
                class="btn btn-sm btn-primary"
                :disabled="busy || pending || Boolean(liveHost)"
                @click="command('connect', { id: host.id, media: true })"
              >
                {{ $t('console_hosts.connect') }}
              </button>
              <button type="button" class="btn btn-sm btn-outline-secondary" :disabled="busy" @click="editHost(host)">
                {{ $t('console_hosts.edit') }}
              </button>
            </div>
            <form
              v-if="session.login_pin_required && session.host_id === host.id"
              class="mt-3"
              @submit.prevent="command('login_pin', { id: host.id, pin: passcode })"
            >
              <label class="form-label w-100">
                {{ $t('console_hosts.login') }}
                <input
                  v-model="passcode"
                  type="password"
                  class="form-control"
                  required
                  inputmode="numeric"
                  pattern="[0-9]{4}"
                  maxlength="4"
                  autocomplete="off"
                />
              </label>
              <button class="btn btn-sm btn-primary" :disabled="busy">{{ $t('_common.apply') }}</button>
            </form>
          </div>
        </article>
      </div>
    </div>
    <div v-else-if="loaded" class="card">
      <p class="card-body text-center text-body-secondary py-5 mb-0">{{ $t('console_hosts.empty') }}</p>
    </div>

    <dialog ref="dialog" class="host-dialog" aria-labelledby="host-dialog-heading" @close="resetDialog" @cancel="busy && $event.preventDefault()">
      <div class="host-dialog-header d-flex align-items-center justify-content-between gap-3 border-bottom">
        <h3 id="host-dialog-heading" class="h5 mb-0">
          {{ $t('console_hosts.' + dialogTitle) }}
        </h3>
        <button type="button" class="btn-close" :aria-label="$t('_common.close')" :disabled="busy" @click="dialog.close()"></button>
      </div>
      <div class="host-dialog-body">
        <p v-if="dialogError" class="alert alert-danger" role="alert">{{ dialogError }}</p>
        <p v-if="message" class="alert alert-success" role="status">{{ message }}</p>
        <div v-if="pending" class="d-flex flex-wrap align-items-center gap-2 mb-3" role="status">
          {{ $t(operation.action === 'discover' ? 'chiaki_transfer.searching' : 'console_hosts.working') }}
          <button
            v-if="canCancelOperation"
            type="button"
            class="btn btn-sm btn-outline-secondary"
            :disabled="busy"
            @click="command('cancel', { operation: operation.id })"
          >
            {{ $t('_common.cancel') }}
          </button>
        </div>

        <template v-if="view === 'scan'">
          <div v-if="discovered.length" class="list-group mb-3">
            <button
              v-for="host in discovered"
              :key="host.id"
              type="button"
              class="list-group-item list-group-item-action d-flex flex-wrap align-items-center justify-content-between gap-2"
              @click="chooseDiscovered(host)"
            >
              <span>
                <span class="fw-medium">{{ host.name || host.address }}</span>
                <span v-if="host.name" class="d-block text-body-secondary small">{{ host.address }}</span>
              </span>
              <span class="badge" :class="powerColors[host.power] || powerColors.unknown">
                {{ $t('console_hosts.power.' + (host.power || 'unknown')) }}
              </span>
            </button>
          </div>
          <p v-else-if="operation?.action === 'discover' && operation.state === 'succeeded'" role="status">
            {{ $t('chiaki_transfer.empty') }}
          </p>
          <div class="d-flex flex-wrap gap-2">
            <button type="button" class="btn btn-outline-secondary" :disabled="busy || pending" @click="command('discover')">
              {{ $t('console_hosts.rescan') }}
            </button>
            <button type="button" class="btn btn-primary" :disabled="busy || pending" @click="editHost()">
              {{ $t('console_hosts.new') }}
            </button>
          </div>
        </template>

        <template v-else-if="view === 'edit' && draft">
          <p v-if="editingLiveHost" class="form-text">{{ $t('console_hosts.disconnect_to_edit') }}</p>
          <fieldset :disabled="busy || pending || editingLiveHost">
            <form ref="hostForm" class="mb-4" @submit.prevent="saveHost()">
              <div class="row g-3 mb-3">
                <label class="col-md-6">
                  {{ $t('console_hosts.name') }}
                  <input v-model.trim="draft.name" class="form-control" required maxlength="96" />
                </label>
                <label class="col-md-6">
                  {{ $t('console_hosts.address') }}
                  <input v-model.trim="draft.address" class="form-control" required maxlength="15" />
                </label>
                <label class="col-12">
                  {{ $t('console_hosts.account') }}
                  <input
                    v-model.trim="draft.account"
                    class="form-control"
                    :disabled="!draft.accountReady"
                    pattern="[A-Za-z0-9+\/]{11}="
                    maxlength="12"
                    autocomplete="off"
                    spellcheck="false"
                  />
                </label>
              </div>
              <p v-if="ipCheck?.state === 'succeeded'" class="form-text" role="status">
                {{ $t(ipCheck.found?.length ? 'console_hosts.ip_found' : 'console_hosts.ip_empty') }}
              </p>
              <div class="d-flex flex-wrap gap-2">
                <button class="btn btn-primary">{{ $t('console_hosts.save') }}</button>
                <button
                  type="button"
                  class="btn btn-outline-secondary"
                  :disabled="!draft.address"
                  @click="command('discover', { address: draft.address })"
                >
                  {{ $t('chiaki_transfer.check_ip') }}
                </button>
                <button
                  v-if="savedHost"
                  type="button"
                  class="btn btn-outline-danger ms-auto"
                  @click="confirmAction('remove', savedHost)"
                >
                  {{ $t('console_hosts.remove') }}
                </button>
              </div>
            </form>

            <section class="border-top pt-3" aria-labelledby="host-registration-heading">
              <h4 id="host-registration-heading" class="h6">
                {{ $t(savedHost?.registered ? 'console_hosts.repair' : 'console_hosts.registration') }}
              </h4>
              <form class="row g-2 align-items-end mb-2" @submit.prevent="saveHost(true)">
                <label class="col-md-6">
                  {{ $t('console_hosts.pin') }}
                  <input
                    v-model="pin"
                    class="form-control"
                    type="password"
                    inputmode="numeric"
                    pattern="[0-9]{8}"
                    maxlength="8"
                    required
                    autocomplete="off"
                  />
                </label>
                <div class="col-auto">
                  <button class="btn btn-outline-primary" :disabled="!draft.account">
                    {{ $t(savedHost?.registered ? 'console_hosts.repair' : 'console_hosts.pair') }}
                  </button>
                </div>
              </form>
              <p class="form-text">{{ $t('psn_account.pin_help') }}</p>
              <ConsolePsnAccount
                v-if="canSignIn"
                :key="savedHost.id"
                :host="savedHost"
                @account="draft.account = $event; draft.accountReady = true"
                @operation="trackPsnRegistration"
              />
              <p v-else class="form-text mb-0">{{ $t('console_hosts.save_to_sign_in') }}</p>
            </section>
          </fieldset>
        </template>

        <template v-else-if="view === 'settings'">
          <ChiakiTransfer :hosts="hosts" :discovered="discovered" @imported="refresh" />
          <form class="border-top pt-3 mb-3" @submit.prevent="command('retention', { idle_seconds: idleSeconds })">
            <label class="form-label me-2">
              {{ $t('console_hosts.idle') }}
              <input
                v-model.number="idleSeconds"
                type="number"
                min="0"
                max="4294967295"
                required
                class="form-control"
              />
            </label>
            <button class="btn btn-outline-primary align-baseline" :disabled="busy">{{ $t('_common.apply') }}</button>
          </form>
        </template>
      </div>
    </dialog>
  </section>

  <ConsoleProfiles :hosts="hosts" :session="session" />
</template>

<style scoped>
.host-dialog {
  width: min(45rem, calc(100vw - 2rem));
  max-height: calc(100dvh - 2rem);
  padding: 0;
  color: var(--bs-body-color);
  background: var(--bs-body-bg);
  border: var(--bs-border-width) solid var(--bs-border-color);
  border-radius: var(--bs-border-radius-lg);
  box-shadow: var(--bs-box-shadow);
}

.host-dialog[open] {
  display: flex;
  flex-direction: column;
}

.host-dialog::backdrop {
  background: rgb(0 0 0 / 55%);
}

.host-dialog-header,
.host-dialog-body {
  padding: 1rem 1.25rem;
}

.host-dialog-body {
  overflow: auto;
}
</style>
