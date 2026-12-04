<script setup>
import { computed, nextTick, onMounted, onUnmounted, ref, useId } from 'vue'
import { useI18n } from 'vue-i18n'
import { apiFetch } from './fetch_utils'
import ConsoleVideoMode from './configs/tabs/audiovideo/ConsoleVideoMode.vue'
import { rateLabel, sizeLabel } from './configs/tabs/audiovideo/console-video-mode'
import {
  applyNewProfileDefaults,
  audioRates,
  captureDefault,
  draftProfile,
  liveProfileEditResult,
  needsProfileDevices,
  profileMedia,
  profilePayload,
  profileSourcesReady,
  profileState,
  remoteHeights,
  remoteRates,
} from './console-profile'

const props = defineProps({
  hosts: { type: Array, default: () => [] },
  session: { type: Object, default: () => ({}) },
})
const { t } = useI18n()
const id = useId()
const section = ref(null)
const dialog = ref(null)
const editorOpen = ref(false)
const draft = ref(draftProfile())
const deviceEdited = ref({ video: false, audio: false })
const snapshot = ref({ profiles: [] })
const devices = ref({ videos: [], audios: [] })
const capture = ref(null)
const bitrateAuto = ref(true)
const modeValid = ref(true)
const customModeOpened = ref(false)
const customMode = ref(null)
const busy = ref(false)
const ready = ref(false)
const deviceLoading = ref(false)
const deviceError = ref(false)
const loadError = ref('')
const actionError = ref('')
const editorError = ref('')
const applyingRevision = ref(null)
const registeredHosts = computed(() => props.hosts.filter((host) => host.registered))
const active = computed(() => snapshot.value.profiles.find((row) => row.id === snapshot.value.active))
const encoderLabels = {
  nvenc: 'config.category_nvidia_nvenc_encoder',
  vaapi: 'config.category_vaapi_encoder',
  software: 'config.category_software_encoder',
  vulkan: 'config.category_vulkan_encoder',
}
const outputSummary = computed(() => {
  const encoder = snapshot.value.output_encoder
  if (!encoder) return ''
  const label = encoderLabels[encoder.backend]
  const fps = Number((encoder.fps_num / encoder.fps_den).toFixed(2))
  return [
    label ? t(label) : encoder.backend,
    encoder.codec,
    `${encoder.width} × ${encoder.height}`,
    t('capture_quality.fps', { rate: fps }),
  ].join(' · ')
})
const editingSelected = computed(() => [snapshot.value.active, snapshot.value.selected].some((id) => id && id === draft.value.id))
const editingLocked = computed(() => applyingRevision.value !== null || (editingSelected.value && snapshot.value.switching))
const transitionLabel = computed(() => t(`console_profiles.stage_${snapshot.value.stage || 'preparing'}`))
const defaultMode = computed(() => captureDefault(devices.value, draft.value.video))
const captureMode = computed({
  get: () => customMode.value ?? defaultMode.value,
  set: (mode) => { customMode.value = mode },
})
const needsDevices = computed(() => needsProfileDevices(draft.value))
const saveDisabled = computed(() => busy.value || editingLocked.value || !profileSourcesReady(draft.value, modeValid.value))
const request = new AbortController()
let timer
let refreshVersion = 0

/** Match a stable device ID to the label from the current device list. */
function deviceName(choices, device) {
  return choices.find(([id]) => id === device)?.[1] || device
}

/** Keep a saved selection visible when a capture device is unplugged. */
function missingDevice(choices, device) {
  return device && !choices.some(([id]) => id === device)
}

/** Render an exact V4L2 mode including fractional frame rates. */
function modeSummary(mode) {
  const size = sizeLabel(mode.width, mode.height).replace('x', ' × ')
  const fps = rateLabel(mode.fps_num, mode.fps_den)
  return [
    mode.input != null && t('console_profiles.input_number', { input: mode.input }),
    mode.format,
    size,
    fps && t('capture_quality.fps', { rate: fps }),
  ].filter(Boolean).join(' · ')
}

/** Display the requested video settings for a saved card. */
function configuredVideo(row) {
  if (row.remote_video) {
    const { height, fps, bitrate_kbps, codec } = row.remote_quality
    return [
      codec === 'h264' ? 'H.264' : 'HEVC',
      `${height}p`,
      t('capture_quality.fps', { rate: fps }),
      bitrate_kbps ? t('console_profiles.bitrate_value', { bitrate: bitrate_kbps }) : t('console_profiles.bitrate_auto'),
    ].join(' · ')
  }
  if (!row.video) return ''
  const mode = row.mode_default ? captureDefault(devices.value, row.video) : row.mode
  return modeSummary(mode) || t('_common.auto')
}

/** Show measured Remote Play values as they become available. */
function remoteVideoSummary(actual) {
  const pending = t('console_profiles.pending')
  return [
    actual?.width && actual.height ? `${actual.width} × ${actual.height}` : pending,
    actual?.fps ? t('capture_quality.fps', { rate: Number(actual.fps.toFixed(1)) }) : t('console_profiles.fps_pending'),
    actual?.bitrate_kbps ? t('console_profiles.bitrate_value', { bitrate: actual.bitrate_kbps }) : t('console_profiles.bitrate_pending'),
    actual?.codec,
    actual?.format,
  ].filter(Boolean).join(' · ')
}

/** Show the mode negotiated with the capture device and its observed delivery rate. */
function captureSummary(runtime) {
  if (!runtime?.actual) return t('console_profiles.pending')
  return [
    modeSummary(runtime.actual),
    !runtime.actual.fps_num && t('console_profiles.fps_pending'),
    runtime.delivered_fps != null && t('capture_quality.delivered_fps', { fps: runtime.delivered_fps.toFixed(1) }),
    runtime.dequeue_max_age_ms != null && t('capture_quality.dequeue_age', { ms: runtime.dequeue_max_age_ms.toFixed(1) }),
    runtime.dequeue_skipped != null && t('capture_quality.dequeue_skipped', { count: runtime.dequeue_skipped }),
  ].filter(Boolean).join(' · ')
}

/** Show the device sample rate and channel count reported by the audio source. */
function audioSummary(actual) {
  if (!actual?.sample_rate) return t('console_profiles.pending')
  return [
    t('console_profiles.sample_rate_value', { rate: actual.sample_rate }),
    actual.channels && t('console_profiles.channels_value', { channels: actual.channels }),
  ].filter(Boolean).join(' · ')
}

const cards = computed(() => snapshot.value.profiles.map((row) => {
  const profile = draftProfile(row)
  const media = profileMedia(profile, snapshot.value, capture.value)
  return {
    ...profile,
    state: profileState(profile, snapshot.value, props.session),
    hostName: props.hosts.find((host) => host.id === profile.host_id)?.name || profile.host_id || t('console_profiles.no_host'),
    videoName: profile.remote_video
      ? t('console_profiles.remote_video')
      : deviceName(devices.value.videos, profile.video) || t('console_profiles.dashboard'),
    audioName: profile.remote_audio
      ? t('console_profiles.remote_audio')
      : deviceName(devices.value.audios, profile.audio) || t('console_profiles.mute'),
    videoSettings: configuredVideo(profile),
    audioSettings: profile.audio && (profile.audio_rate
      ? t('console_profiles.sample_rate_value', { rate: profile.audio_rate })
      : t('console_profiles.sample_rate_default')),
    actualVideo: profile.remote_video ? remoteVideoSummary(media.remote) : captureSummary(media.video),
    actualAudio: audioSummary(profile.remote_audio ? media.remote : media.audio),
    captureError: media.video?.error,
  }
}))

/** Read the list of capture devices and the saved Audio/Video defaults. */
async function loadDevices() {
  if (deviceLoading.value) return
  deviceLoading.value = true
  try {
    const response = await apiFetch('./api/console/media', { cache: 'no-store', signal: request.signal })
    if (!response.ok) throw new Error()
    devices.value = await response.json()
    deviceError.value = false
    if (editorOpen.value) applyNewProfileDefaults(draft.value, devices.value, deviceEdited.value)
  } catch {
    if (!request.signal.aborted) deviceError.value = true
  } finally {
    deviceLoading.value = false
  }
}

/** Open a fresh editor without resetting it when status polls arrive. */
async function edit(row) {
  draft.value = draftProfile(row)
  deviceEdited.value = { video: false, audio: false }
  customModeOpened.value = !draft.value.mode_default
  customMode.value = draft.value.mode_default ? null : draft.value.mode
  bitrateAuto.value = !draft.value.remote_quality.bitrate_kbps
  if (bitrateAuto.value) draft.value.remote_quality.bitrate_kbps = 10000
  modeValid.value = true
  editorError.value = ''
  editorOpen.value = true
  loadDevices()
  await nextTick()
  dialog.value?.showModal()
}

/** Forget an editor's pending display state when the user dismisses it. */
function closeEditor() {
  editorOpen.value = false
  applyingRevision.value = null
}

/** Open the linked profile after the first successful load of the catalog. */
async function openLinkedProfile(profiles) {
  const hash = window.location.hash
  if (!hash.startsWith('#profile-') && hash !== '#profiles') return
  const profile = profiles.find((row) => hash === `#profile-${row.id}`)
  await nextTick()
  const target = profile && document.getElementById(`profile-${profile.id}`)
  const anchor = target || section.value
  anchor?.scrollIntoView()
  if (profile && !editorOpen.value) await edit(profile)
}

/** Selecting a PS5 enables controller forwarding and clearing it selects local sources. */
function changeHost() {
  draft.value.control_host = Boolean(draft.value.host_id)
  if (draft.value.host_id) return
  draft.value.wake = false
  draft.value.remote_video = false
  draft.value.remote_audio = false
}

/** A custom mode starts from the defaults of its selected device. */
function changeVideoDevice() {
  deviceEdited.value.video = true
  customMode.value = null
  customModeOpened.value = !draft.value.mode_default
  modeValid.value = true
}

/** Keep the custom editor mounted when switching back to inherited settings. */
function changeQuality() {
  deviceEdited.value.video = true
  if (!draft.value.mode_default) customModeOpened.value = true
}

/** Update route status and reject capture data that arrived after a command replaced the route. */
async function refresh() {
  const version = ++refreshVersion
  try {
    const response = await apiFetch('./api/console/profiles', { cache: 'no-store', signal: request.signal })
    if (!response.ok) throw new Error()
    const result = await response.json()
    if (request.signal.aborted || version !== refreshVersion) return
    const firstLoad = !ready.value
    snapshot.value = result
    ready.value = true
    loadError.value = ''
    if (applyingRevision.value !== null) {
      const editResult = liveProfileEditResult(result, applyingRevision.value)
      if (editResult !== 'pending') {
        applyingRevision.value = null
        if (editResult === 'ready') dialog.value?.close()
        else editorError.value = editResult === 'failed' ? result.error : t('console_profiles.edit_superseded')
      }
    }
    if (firstLoad) await openLinkedProfile(result.profiles)
    if (!result.downstream_connected || !active.value?.video || active.value.remote_video) {
      capture.value = null
      return
    }
    const status = await apiFetch('./api/console/media/status', { cache: 'no-store', signal: request.signal })
      .then((response) => response.ok ? response.json() : null)
      .catch(() => null)
    if (!request.signal.aborted && version === refreshVersion) {
      capture.value = status
    }
  } catch {
    if (!request.signal.aborted && version === refreshVersion) loadError.value = t('console_profiles.read_failed')
  }
}

/** Poll quickly during a route change and use the normal interval after it settles. */
function schedulePoll() {
  clearTimeout(timer)
  if (request.signal.aborted) return
  timer = setTimeout(poll, snapshot.value.switching ? 500 : 3000)
}

/** Refresh live data without interfering with a write in progress. */
async function poll() {
  if (!busy.value) await refresh()
  schedulePoll()
}

/** Apply a profile change and refresh its status after the server accepts it. */
async function command(action, fields = {}, fromEditor = false) {
  if (busy.value) return
  if (action === 'save' && saveDisabled.value) return
  busy.value = true
  refreshVersion++
  const error = fromEditor ? editorError : actionError
  error.value = ''
  try {
    const response = await apiFetch('./api/console/profiles', {
      method: 'POST',
      headers: { 'Content-Type': 'application/json' },
      body: JSON.stringify({ action, ...fields }),
      signal: request.signal,
    })
    const result = await response.json().catch(() => null)
    if (!response.ok || !result?.status) throw new Error(result?.error)
    if (request.signal.aborted) return
    if (action === 'save' && result.pending) applyingRevision.value = result.revision
    else if (action === 'save' || action === 'remove') dialog.value?.close()
    await refresh()
  } catch (failure) {
    if (!request.signal.aborted) error.value = failure.message || t('console_profiles.command_failed')
  } finally {
    busy.value = false
    schedulePoll()
  }
}

/** Save the edited capture mode when the profile selects custom quality. */
function saveProfile() {
  return command('save', profilePayload({ ...draft.value, mode: captureMode.value }, bitrateAuto.value), true)
}

onMounted(() => {
  poll()
  loadDevices()
})
onUnmounted(() => {
  request.abort()
  clearTimeout(timer)
})
</script>

<template>
  <section id="profiles" ref="section" class="my-4" :aria-labelledby="`${id}-title`">
    <header class="d-flex flex-wrap align-items-center justify-content-between gap-3 mb-3">
      <div>
        <h2 :id="`${id}-title`" class="h4 mb-1">{{ t('console_profiles.title') }}</h2>
        <div v-if="ready" class="small text-body-secondary" role="status">
          <template v-if="snapshot.switching">{{ transitionLabel }}</template>
          <template v-else>
            {{ t('console_profiles.active') }} ·
            {{ active?.name || t(snapshot.manual ? 'console_profiles.manual' : 'console_profiles.dashboard') }}
          </template>
        </div>
        <div v-if="outputSummary" class="small mt-1">Moonlight · {{ outputSummary }}</div>
      </div>
      <div class="d-flex flex-wrap gap-2">
        <button
          v-if="ready && !snapshot.manual"
          type="button"
          class="btn btn-outline-secondary"
          :disabled="busy || snapshot.switching"
          @click="command('activate', { id: '' })"
        >
          {{ t('console_profiles.use_defaults') }}
        </button>
        <button type="button" class="btn btn-primary" :disabled="busy" @click="edit()">
          {{ t('console_profiles.new') }}
        </button>
      </div>
    </header>

    <div v-if="actionError || loadError || snapshot.error" class="alert alert-danger" role="alert">
      {{ actionError || loadError || snapshot.error }}
    </div>
    <p v-if="!ready && !loadError" class="text-body-secondary" role="status">{{ t('_common.loading') }}</p>
    <div v-else-if="ready && !cards.length" class="border rounded-3 p-3 text-body-secondary">
      {{ t('console_profiles.empty') }}
    </div>

    <div class="row g-3">
      <div v-for="row in cards" :key="row.id" class="col-12 col-xl-6">
        <article :id="`profile-${row.id}`" class="card h-100" :class="{ 'border-primary': snapshot.active === row.id }">
          <div class="card-body">
            <div class="d-flex align-items-start justify-content-between gap-2 mb-3">
              <h3 class="h5 mb-0 text-break">{{ row.name }}</h3>
              <span
                class="badge rounded-pill"
                :class="{
                  connected: 'text-bg-success',
                  failed: 'text-bg-danger',
                  switching: 'text-bg-warning',
                  connecting: 'text-bg-warning',
                  reconnecting: 'text-bg-warning',
                  waiting_downstream: 'text-bg-warning',
                }[row.state] || 'text-bg-secondary'"
              >{{ t(`console_profiles.state_${row.state}`) }}</span>
            </div>
            <dl class="row gy-2 mb-0 small">
              <dt class="col-4">{{ t('console_profiles.host') }}</dt>
              <dd class="col-8 mb-0 text-break">{{ row.hostName }}</dd>
              <dt class="col-4">{{ t('console_profiles.video') }}</dt>
              <dd class="col-8 mb-0 text-break">{{ row.videoName }}</dd>
              <template v-if="row.videoSettings">
                <dt class="col-4">{{ t('console_profiles.quality') }}</dt>
                <dd class="col-8 mb-0 text-break">{{ row.videoSettings }}</dd>
              </template>
              <dt class="col-4">{{ t('console_profiles.audio') }}</dt>
              <dd class="col-8 mb-0 text-break">
                {{ row.audioName }}
                <div v-if="row.audioSettings" class="text-body-secondary">{{ row.audioSettings }}</div>
              </dd>
            </dl>
            <div v-if="snapshot.active === row.id && !snapshot.reconfiguring && (row.remote_audio || row.remote_video || row.video || row.audio)" class="border-top mt-3 pt-3 small">
              <h4 class="h6 mb-2">{{ t('console_profiles.live_parameters') }}</h4>
              <dl class="row gy-1 mb-0">
                <template v-if="row.video || row.remote_video">
                  <dt class="col-4">{{ t('console_profiles.video') }}</dt>
                  <dd class="col-8 mb-0 text-break">
                    {{ row.actualVideo }}
                    <div v-if="row.captureError" class="text-body-secondary">{{ row.captureError }}</div>
                  </dd>
                </template>
                <template v-if="row.audio || row.remote_audio">
                  <dt class="col-4">{{ t('console_profiles.audio') }}</dt>
                  <dd class="col-8 mb-0 text-break">{{ row.actualAudio }}</dd>
                </template>
              </dl>
            </div>
          </div>
          <div class="card-footer d-flex flex-wrap justify-content-end gap-2">
            <button
              v-if="snapshot.selected === row.id"
              type="button"
              class="btn btn-sm btn-outline-danger"
              :disabled="busy"
              @click="command('disconnect', { id: row.id, revision: snapshot.revision })"
            >
              {{ t('console_profiles.disconnect') }}
            </button>
            <button
              v-if="snapshot.selected !== row.id || ['failed', 'disconnected', 'inactive'].includes(row.state)"
              type="button"
              class="btn btn-sm btn-outline-primary"
              :disabled="busy"
              @click="command('activate', { id: row.id })"
            >
              {{ t(row.state === 'failed' ? 'console_profiles.retry' : 'console_profiles.activate') }}
            </button>
            <button type="button" class="btn btn-sm btn-outline-secondary" :disabled="busy" @click="edit(snapshot.profiles.find((profile) => profile.id === row.id))">
              {{ t('console_profiles.edit') }}
            </button>
          </div>
        </article>
      </div>
    </div>

    <dialog ref="dialog" class="profile-dialog card p-0" :aria-labelledby="`${id}-dialog-title`" @close="closeEditor" @cancel="busy && $event.preventDefault()">
      <form v-if="editorOpen" @submit.prevent="saveProfile">
        <header class="card-header d-flex justify-content-between align-items-center gap-2 py-3">
          <h3 :id="`${id}-dialog-title`" class="h5 mb-0">{{ t(draft.id ? 'console_profiles.edit_title' : 'console_profiles.new') }}</h3>
          <button type="button" class="btn-close" :aria-label="t('_common.close')" :disabled="busy" @click="dialog.close()"></button>
        </header>
        <div class="card-body">
          <p v-if="editingLocked" class="alert alert-info py-2 mb-3" role="status">{{ transitionLabel }}</p>
          <p v-if="editorError" class="alert alert-danger py-2 mb-3" role="alert">{{ editorError }}</p>
          <p v-if="needsDevices && deviceLoading" class="text-body-secondary small" role="status">{{ t('console_profiles.loading_devices') }}</p>
          <div v-if="deviceError" class="alert alert-warning py-2 mb-3 d-flex justify-content-between align-items-center gap-2" role="alert">
            {{ t('console_profiles.device_failed') }}
            <button type="button" class="btn btn-sm btn-outline-secondary" :disabled="deviceLoading" @click="loadDevices">{{ t('console_media.refresh') }}</button>
          </div>
          <fieldset :disabled="busy || editingLocked">
            <div class="row g-3">
              <label class="col-sm-6">
                <span class="form-label">{{ t('console_profiles.name') }}</span>
                <input v-model.trim="draft.name" class="form-control" required maxlength="96" autofocus />
              </label>
              <div class="col-sm-6">
                <label :for="`${id}-host`" class="form-label">{{ t('console_profiles.host') }}</label>
                <select :id="`${id}-host`" v-model="draft.host_id" class="form-select" :aria-describedby="`${id}-host-help`" @change="changeHost">
                  <option value="">{{ t('console_profiles.no_host') }}</option>
                  <option v-if="draft.host_id && !registeredHosts.some((host) => host.id === draft.host_id)" :value="draft.host_id">{{ draft.host_id }}</option>
                  <option v-for="host in registeredHosts" :key="host.id" :value="host.id">{{ host.name }}</option>
                </select>
              </div>
            </div>
            <p :id="`${id}-host-help`" class="form-text mb-0">{{ t('console_profiles.host_help') }}</p>
            <div v-if="draft.host_id" class="d-flex flex-wrap gap-3 mt-3">
              <label class="form-check">
                <input v-model="draft.control_host" type="checkbox" class="form-check-input" />
                <span class="form-check-label">{{ t('console_profiles.control_host') }}</span>
              </label>
              <label class="form-check">
                <input v-model="draft.wake" type="checkbox" class="form-check-input" />
                <span class="form-check-label">{{ t('console_profiles.wake') }}</span>
              </label>
            </div>

            <fieldset class="border-top mt-3 pt-3">
              <legend class="h6 float-none w-auto pe-2 mb-0">{{ t('console_profiles.video') }}</legend>
              <div class="d-flex flex-wrap gap-3 mb-2">
                <label class="form-check">
                  <input v-model="draft.remote_video" :value="false" :name="`${id}-video`" type="radio" class="form-check-input" />
                  <span class="form-check-label">{{ t('console_profiles.capture') }}</span>
                </label>
                <label class="form-check">
                  <input v-model="draft.remote_video" :value="true" :name="`${id}-video`" type="radio" class="form-check-input" :disabled="!draft.host_id || snapshot.remote_play_media === false" />
                  <span class="form-check-label">{{ t('console_profiles.remote_play') }}</span>
                </label>
              </div>
              <div v-if="draft.remote_video" class="row g-2">
                <div class="col-sm-3">
                  <label :for="`${id}-remote-codec`" class="form-label">{{ t('console_profiles.video_codec') }}</label>
                  <select :id="`${id}-remote-codec`" v-model="draft.remote_quality.codec" class="form-select">
                    <option value="hevc">HEVC (H.265)</option>
                    <option value="h264">H.264</option>
                  </select>
                </div>
                <div class="col-sm-3">
                  <label :for="`${id}-remote-size`" class="form-label">{{ t('console_profiles.resolution') }}</label>
                  <select :id="`${id}-remote-size`" v-model="draft.remote_quality.height" class="form-select">
                    <option v-for="height in remoteHeights" :key="height" :value="height">{{ height }}p</option>
                  </select>
                </div>
                <div class="col-sm-3">
                  <label :for="`${id}-remote-rate`" class="form-label">{{ t('console_profiles.fps') }}</label>
                  <select :id="`${id}-remote-rate`" v-model="draft.remote_quality.fps" class="form-select">
                    <option v-for="rate in remoteRates" :key="rate" :value="rate">{{ t('capture_quality.fps', { rate }) }}</option>
                  </select>
                </div>
                <div class="col-sm-3">
                  <label :for="`${id}-bitrate-mode`" class="form-label">{{ t('console_profiles.bitrate') }}</label>
                  <select :id="`${id}-bitrate-mode`" v-model="bitrateAuto" class="form-select">
                    <option :value="true">{{ t('_common.auto') }}</option>
                    <option :value="false">{{ t('capture_quality.custom') }}</option>
                  </select>
                </div>
                <label v-if="!bitrateAuto" class="col-sm-5 ms-sm-auto">
                  <span class="form-label">{{ t('console_profiles.bitrate_input') }}</span>
                  <input v-model.number="draft.remote_quality.bitrate_kbps" type="number" class="form-control" min="1000" max="100000" step="1" required />
                </label>
              </div>
              <template v-else>
                <div>
                  <label :for="`${id}-capture-device`" class="form-label">{{ t('console_profiles.video_device') }}</label>
                  <select :id="`${id}-capture-device`" v-model="draft.video" class="form-select" @change="changeVideoDevice">
                      <option v-if="draft.video === null" :value="null" disabled>{{ t('console_profiles.choose_device') }}</option>
                    <option value="">{{ t('console_profiles.dashboard') }}</option>
                    <option v-if="missingDevice(devices.videos, draft.video)" :value="draft.video">{{ draft.video }}</option>
                    <option v-for="[device, name] in devices.videos" :key="device" :value="device">{{ name }} ({{ device }})</option>
                  </select>
                </div>
                <template v-if="draft.video">
                  <div class="mt-2">
                    <label :for="`${id}-quality`" class="form-label">{{ t('console_profiles.quality') }}</label>
                    <select :id="`${id}-quality`" v-model="draft.mode_default" class="form-select" @change="changeQuality">
                      <option :value="true">{{ t('console_profiles.capture_default') }}</option>
                      <option :value="false">{{ t('capture_quality.custom') }}</option>
                    </select>
                  </div>
                  <dl v-if="draft.mode_default" class="row g-2 mt-1 mb-0 small text-body-secondary">
                    <div class="col-6 col-sm-3">
                      <dt>{{ t('capture_quality.port') }}</dt>
                      <dd class="mb-0">{{ defaultMode.input ?? t('capture_quality.current_port') }}</dd>
                    </div>
                    <div class="col-6 col-sm-3">
                      <dt>{{ t('capture_quality.format') }}</dt>
                      <dd class="mb-0">{{ defaultMode.format || t('_common.auto') }}</dd>
                    </div>
                    <div class="col-6 col-sm-3">
                      <dt>{{ t('capture_quality.size') }}</dt>
                      <dd class="mb-0">{{ sizeLabel(defaultMode.width, defaultMode.height).replace('x', ' × ') || t('_common.auto') }}</dd>
                    </div>
                    <div class="col-6 col-sm-3">
                      <dt>{{ t('capture_quality.rate') }}</dt>
                      <dd class="mb-0">{{ rateLabel(defaultMode.fps_num, defaultMode.fps_den) || t('_common.auto') }}</dd>
                    </div>
                  </dl>
                  <ConsoleVideoMode
                    v-if="customModeOpened"
                    v-show="!draft.mode_default"
                    :key="draft.video"
                    v-model="captureMode"
                    :device="draft.video"
                    :refresh="0"
                    embedded
                    @valid="modeValid = $event"
                  />
                </template>
              </template>
            </fieldset>

            <fieldset class="border-top mt-3 pt-3">
              <legend class="h6 float-none w-auto pe-2 mb-0">{{ t('console_profiles.audio') }}</legend>
              <div class="d-flex flex-wrap gap-3 mb-2">
                <label class="form-check">
                  <input v-model="draft.remote_audio" :value="false" :name="`${id}-audio`" type="radio" class="form-check-input" />
                  <span class="form-check-label">{{ t('console_profiles.local_audio') }}</span>
                </label>
                <label class="form-check">
                  <input v-model="draft.remote_audio" :value="true" :name="`${id}-audio`" type="radio" class="form-check-input" :disabled="!draft.host_id || snapshot.remote_play_media === false" />
                  <span class="form-check-label">{{ t('console_profiles.remote_play') }}</span>
                </label>
              </div>
              <div v-if="!draft.remote_audio" class="row g-2">
                <div class="col-sm-7">
                  <label :for="`${id}-audio-device`" class="form-label">{{ t('console_profiles.audio_device') }}</label>
                  <select :id="`${id}-audio-device`" v-model="draft.audio" class="form-select" @change="deviceEdited.audio = true">
                    <option v-if="draft.audio === null" :value="null" disabled>{{ t('console_profiles.choose_device') }}</option>
                    <option value="">{{ t('console_profiles.mute') }}</option>
                    <option v-if="missingDevice(devices.audios, draft.audio)" :value="draft.audio">{{ draft.audio }}</option>
                    <option v-for="[device, name] in devices.audios" :key="device" :value="device">{{ name }} ({{ device }})</option>
                  </select>
                </div>
                <div v-if="draft.audio" class="col-sm-5">
                  <label :for="`${id}-sample-rate`" class="form-label">{{ t('console_profiles.sample_rate') }}</label>
                  <select :id="`${id}-sample-rate`" v-model="draft.audio_rate" class="form-select" @change="deviceEdited.audio = true">
                    <option :value="0">{{ t('console_profiles.sample_rate_default') }}</option>
                    <option v-for="rate in audioRates" :key="rate" :value="rate">{{ t('console_profiles.sample_rate_value', { rate }) }}</option>
                  </select>
                </div>
              </div>
            </fieldset>
            <label class="form-check mt-3 mb-0">
              <input v-model="draft.source_hud" type="checkbox" class="form-check-input" />
              <span class="form-check-label">{{ t('console_profiles.source_hud') }}</span>
            </label>
          </fieldset>
        </div>
        <footer class="card-footer d-flex flex-wrap align-items-center justify-content-end gap-2">
          <button v-if="draft.id && !editingSelected" type="button" class="btn btn-outline-danger me-auto" :disabled="busy || editingLocked" @click="command('remove', { id: draft.id }, true)">
            {{ t('console_profiles.remove') }}
          </button>
          <button type="button" class="btn btn-outline-secondary" :disabled="busy" @click="dialog.close()">{{ t('_common.cancel') }}</button>
          <button type="submit" class="btn btn-primary" :disabled="saveDisabled">{{ t(editingSelected ? 'console_profiles.apply' : 'console_profiles.save') }}</button>
        </footer>
      </form>
    </dialog>
  </section>
</template>

<style scoped>
.profile-dialog {
  position: fixed;
  inset: 0;
  margin: auto;
  width: min(42rem, calc(100% - 2rem));
  height: fit-content;
  max-height: calc(100% - 2rem);
  overflow: auto;
  color: var(--bs-body-color);
}

.profile-dialog:not([open]) {
  display: none;
}

.profile-dialog::backdrop {
  background: rgba(0, 0, 0, 0.55);
}
</style>
