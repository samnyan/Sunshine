<script setup>
import { onUnmounted, ref, useId } from 'vue'
import { useI18n } from 'vue-i18n'
import { apiFetch } from './fetch_utils'

const props = defineProps({ host: { type: Object, required: true } })
const emit = defineEmits(['account', 'operation'])
const { t } = useI18n()
const callback = ref('')
const login = ref(null)
const selection = ref(null)
const device = ref('')
const deviceId = useId()
const busy = ref(false)
const message = ref('')
const error = ref('')
const requestErrors = new Set(['busy', 'denied', 'expired', 'failed', 'invalid_callback'])
let request

/** Send a PSN account command through the authenticated API. */
async function send(action, fields, signal) {
  const response = await apiFetch('/api/console/psn-account', {
    method: 'POST',
    headers: { 'Content-Type': 'application/json' },
    body: JSON.stringify({ action, ...fields }),
    signal,
  })
  if (!response.ok) throw new Error('failed')
  const result = await response.json()
  if (requestErrors.has(result.status)) throw new Error(result.status)
  return result
}

async function run(task) {
  request?.abort()
  const controller = new AbortController()
  request = controller
  busy.value = true
  error.value = message.value = ''
  try {
    await task(controller.signal)
  } catch (failure) {
    if (!controller.signal.aborted) {
      const key = requestErrors.has(failure.message) ? failure.message : 'failed'
      error.value = t('psn_account.' + key)
      if (['denied', 'expired', 'failed'].includes(key)) {
        login.value = null
        selection.value = null
      }
    }
  } finally {
    if (request === controller) {
      request = null
      busy.value = false
    }
  }
}

function begin() {
  login.value = null
  selection.value = null
  device.value = ''
  callback.value = ''
  run(async (signal) => {
    const result = await send('begin', { host_id: props.host.id }, signal)
    if (result.status !== 'ready') throw new Error('failed')
    if (!signal.aborted) login.value = result
  })
}

function exchange() {
  const state = login.value.state
  const redirect = callback.value
  callback.value = ''
  run(async (signal) => {
    let result = await send('exchange', { state, callback: redirect }, signal)
    const deadline = Date.now() + 30000
    while (result.status === 'pending' && !signal.aborted && Date.now() < deadline) {
      await new Promise((resolve) => setTimeout(resolve, 500))
      if (signal.aborted) return
      result = await send('poll', { state }, signal)
    }
    if (signal.aborted) return
    if (result.status !== 'complete' || !/^[A-Za-z0-9+/]{11}=$/.test(result.account_id)) {
      throw new Error('failed')
    }
    login.value = null
    emit('account', result.account_id)
    if (result.ticket && result.devices?.length) {
      selection.value = { ticket: result.ticket, devices: result.devices }
    } else {
      message.value = t(result.devices?.length === 0 ? 'psn_account.no_devices' : 'psn_account.devices_unavailable')
    }
  })
}

function register() {
  if (device.value === '') return
  run(async (signal) => {
    const result = await send('register', {
      host_id: props.host.id,
      ticket: selection.value.ticket,
      device: device.value,
    }, signal)
    if (signal.aborted) return
    if (result.status !== 'queued' || !result.operation) throw new Error('failed')
    selection.value = null
    emit('operation', result.operation)
  })
}

onUnmounted(() => request?.abort())
</script>

<template>
  <div class="my-2" aria-live="polite">
    <h6>{{ $t('psn_account.automatic') }}</h6>
    <button type="button" class="btn btn-outline-primary" :disabled="busy" @click="begin">
      {{ $t(login || selection ? 'psn_account.restart' : 'psn_account.start') }}
    </button>
    <form v-if="login" class="mt-2" @submit.prevent="exchange">
      <p class="mb-2">
        <a :href="login.url" target="_blank" rel="noopener noreferrer">{{ $t('psn_account.open') }}</a>
      </p>
      <label class="form-label w-100">
        {{ $t('psn_account.callback') }}
        <input
          v-model.trim="callback"
          class="form-control"
          type="password"
          autocomplete="off"
          spellcheck="false"
          maxlength="4096"
          required
          :disabled="busy"
        />
      </label>
      <p class="form-text">{{ $t('psn_account.callback_help') }}</p>
      <button class="btn btn-primary" :disabled="busy">{{ $t('psn_account.find_devices') }}</button>
    </form>
    <form v-if="selection" class="mt-2" @submit.prevent="register">
      <p class="mb-2">{{ $t('psn_account.bind_to', { name: host.name, address: host.address }) }}</p>
      <div class="d-inline-block">
        <label :for="deviceId" class="form-label">{{ $t('psn_account.device') }}</label>
        <select :id="deviceId" v-model="device" class="form-select" required :disabled="busy">
          <option disabled value="">{{ $t('psn_account.select_device') }}</option>
          <option v-for="(name, index) in selection.devices" :key="index" :value="index">
            {{ name || $t('psn_account.unnamed_device', { number: index + 1 }) }}
          </option>
        </select>
      </div>
      <button class="btn btn-primary ms-2" :disabled="busy || device === ''">
        {{ $t('psn_account.register') }}
      </button>
      <p class="form-text">{{ $t('psn_account.account_ready') }}</p>
    </form>
    <p v-if="busy" class="mt-2 mb-0">{{ $t('psn_account.waiting') }}</p>
    <p v-if="message" class="mt-2 mb-0 text-success">{{ message }}</p>
    <p v-if="error" class="mt-2 mb-0 text-danger" role="alert">{{ error }}</p>
  </div>
</template>
