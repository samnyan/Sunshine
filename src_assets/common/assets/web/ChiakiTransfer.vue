<script setup>
import { computed, ref } from 'vue'
import { useI18n } from 'vue-i18n'
import { apiFetch } from './fetch_utils'
import { readChiakiHosts, writeChiakiHosts } from './chiaki-import'

const props = defineProps({ hosts: Array, discovered: Array })
const emit = defineEmits(['imported'])
const { t } = useI18n()
const rows = ref([])
const busy = ref(false)
const error = ref('')
const message = ref('')
const selected = computed(() => rows.value.filter((row) => row.selected))

/** @brief Only send selected registration fields to the authenticated management endpoint. */
async function transfer(action, fields = {}) {
  const response = await apiFetch('/api/console/hosts', {
    method: 'POST',
    cache: 'no-store',
    headers: { 'Content-Type': 'application/json' },
    body: JSON.stringify({ action, ...fields }),
  })
  const result = await response.json()
  if (!response.ok || !result.status) throw new Error(result.error || t('console_hosts.failed'))
  return result
}

async function preview(event) {
  const file = event.target.files[0]
  event.target.value = ''
  rows.value = []
  message.value = error.value = ''
  if (!file) return
  busy.value = true
  try {
    if (file.size > 1024 * 1024) throw new Error()
    rows.value = readChiakiHosts(await file.text()).map((host) => {
      const found = props.discovered.find(
        (row) => row.id.replace(/[:-]/g, '').toLowerCase() === host.credentials.mac,
      )
      const saved = props.hosts.find((row) => row.discovery_id?.toLowerCase() === host.credentials.mac)
      return { ...host, address: found?.address || host.address || saved?.address || '', selected: true }
    })
  } catch {
    error.value = t('console_hosts.import_error')
  } finally {
    busy.value = false
  }
}

async function save() {
  busy.value = true
  message.value = error.value = ''
  try {
    const hosts = selected.value.map(({ name, address, credentials }) => ({ name, address, credentials }))
    const result = await transfer('import_registrations', { hosts })
    rows.value = []
    message.value = t('chiaki_transfer.imported', { count: hosts.length })
    emit('imported', result.id)
  } catch (e) {
    error.value = e.message
  } finally {
    busy.value = false
  }
}

async function download() {
  busy.value = true
  message.value = error.value = ''
  try {
    const { hosts } = await transfer('export_registrations')
    const url = URL.createObjectURL(new Blob([writeChiakiHosts(hosts)], { type: 'application/octet-stream' }))
    const link = document.createElement('a')
    link.href = url
    link.download = 'sunshine-console-chiaki.ini'
    link.click()
    setTimeout(() => URL.revokeObjectURL(url), 1000)
  } catch (e) {
    error.value = e.message
  } finally {
    busy.value = false
  }
}
</script>

<template>
  <details class="mb-4">
    <summary>{{ $t('chiaki_transfer.title') }}</summary>
    <fieldset :disabled="busy" class="my-3">
      <p class="form-text">{{ $t('chiaki_transfer.private') }}</p>
      <label class="form-label"
        >{{ $t('console_hosts.ini') }}
        <input type="file" accept=".ini" class="form-control" @change="preview" />
      </label>
      <form v-if="rows.length" @submit.prevent="save">
        <div v-for="row in rows" :key="row.credentials.mac" class="row g-2 align-items-center my-2">
          <label class="col-md-5"
            ><input v-model="row.selected" type="checkbox" class="form-check-input me-2" />{{ row.name }} ·
            {{ row.credentials.mac }}</label
          >
          <label class="col-md-5"
            >{{ $t('console_hosts.address') }}
            <input
              v-model.trim="row.address"
              :disabled="!row.selected"
              :required="row.selected"
              class="form-control"
              placeholder="192.168.1.20"
            />
          </label>
        </div>
        <button class="btn btn-primary me-2" :disabled="!selected.length">
          {{ $t('chiaki_transfer.import_selected') }}
        </button>
        <button type="button" class="btn btn-outline-secondary" @click="rows = []">
          {{ $t('_common.cancel') }}
        </button>
      </form>
      <button
        type="button"
        class="btn btn-outline-secondary d-block mt-3"
        :disabled="!hosts.some((h) => h.registered)"
        @click="download"
      >
        {{ $t('chiaki_transfer.export') }}
      </button>
    </fieldset>
    <p v-if="message" role="status" class="text-success">{{ message }}</p>
    <p v-if="error" role="alert" class="text-danger">{{ error }}</p>
  </details>
</template>
