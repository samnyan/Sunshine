import assert from 'node:assert/strict'
import { test } from 'node:test'
import { automaticMode } from '../../src_assets/common/assets/web/configs/tabs/audiovideo/console-video-mode.js'
import {
  applyNewProfileDefaults,
  captureDefault,
  draftProfile,
  liveProfileEditResult,
  needsProfileDevices,
  profileMedia,
  profilePayload,
  profileSourcesReady,
  profileState,
} from '../../src_assets/common/assets/web/console-profile.js'

const mode = { input: 1, format: 'YUYV', width: 1920, height: 1080, fps_num: 60000, fps_den: 1001 }
const video = '/dev/v4l/by-id/capture'
const audio = 'plughw:CARD=USB,DEV=0'
const legacyProfile = { id: 'capture', name: 'Capture', host_id: 'ps5', video, audio, mode }

test('new profiles inherit capture quality and older profiles keep their saved mode and controller selection', () => {
  const fresh = draftProfile()
  assert.equal(fresh.mode_default, true)
  assert.equal(fresh.audio_rate, 0)
  assert.deepEqual(fresh.remote_quality, { height: 1080, fps: 60, bitrate_kbps: 0, codec: 'hevc' })
  const legacy = draftProfile(legacyProfile)
  assert.equal(legacy.mode_default, false)
  assert.equal(legacy.control_host, false)
  assert.deepEqual(legacy.mode, mode)
  legacy.mode.width = 1280
  assert.equal(legacyProfile.mode.width, 1920)
})

test('saving uses the selected source for each track and preserves mixed routes', () => {
  const remoteVideo = draftProfile({
    ...legacyProfile,
    remote_video: true,
    audio_rate: 44100,
    remote_quality: { height: 720, fps: 30, bitrate_kbps: 8000, codec: 'h264' },
  })
  const mixed = profilePayload(remoteVideo, false)
  assert.equal(mixed.remote_video, true)
  assert.equal(mixed.video, '')
  assert.deepEqual(mixed.mode, automaticMode)
  assert.equal(mixed.audio, audio)
  assert.equal(mixed.audio_rate, 44100)
  assert.deepEqual(mixed.remote_quality, remoteVideo.remote_quality)
  assert.equal(profilePayload(remoteVideo, true).remote_quality.bitrate_kbps, 0)

  const remoteAudio = draftProfile({ ...legacyProfile, remote_audio: true, audio_rate: 96000 })
  const converse = profilePayload(remoteAudio, true)
  assert.equal(converse.remote_audio, true)
  assert.equal(converse.audio, '')
  assert.equal(converse.audio_rate, 0)
  assert.equal(converse.video, video)
  assert.deepEqual(converse.mode, mode)
})

test('dashboard and muted selections carry no device settings, and clearing PS5 drops remote routes', () => {
  const draft = draftProfile({
    mode,
    remote_video: true,
    remote_audio: true,
    wake: true,
    control_host: true,
    audio_rate: 96000,
    remote_quality: { bitrate_kbps: '' },
  })
  const payload = profilePayload(draft, false)
  for (const field of ['remote_video', 'remote_audio', 'wake', 'control_host']) {
    assert.equal(payload[field], false)
  }
  assert.deepEqual([payload.video, payload.audio], ['', ''])
  assert.deepEqual(payload.mode, automaticMode)
  assert.equal(payload.audio_rate, 0)
  assert.equal(payload.remote_quality.bitrate_kbps, 0)
})

test('capture defaults follow the Audio/Video mode only on the saved device', () => {
  const defaults = { video, mode }
  assert.deepEqual(captureDefault(defaults, video), mode)
  assert.deepEqual(captureDefault(defaults, '/dev/video2'), automaticMode)
  assert.deepEqual(captureDefault({}, ''), automaticMode)
  const payload = profilePayload(draftProfile({ ...legacyProfile, mode_default: true }), true)
  assert.equal(payload.mode_default, true)
  assert.deepEqual(payload.mode, automaticMode)
})

test('new profiles seed untouched capture devices but preserve explicit dashboard and mute selections', () => {
  const profile = draftProfile()
  const defaults = { video, audio, mode }
  applyNewProfileDefaults(profile, defaults, {})
  assert.deepEqual([profile.video, profile.audio], [video, audio])

  profile.video = ''
  profile.audio = ''
  applyNewProfileDefaults(profile, defaults, { video: true, audio: true })
  assert.deepEqual([profile.video, profile.audio], ['', ''])

  const saved = draftProfile({ id: 'dashboard', video: '', audio: '' })
  applyNewProfileDefaults(saved, defaults, {})
  assert.deepEqual([saved.video, saved.audio], ['', ''])
})

test('unavailable defaults require explicit local choices and leave remote sources independent', () => {
  const draft = draftProfile()
  assert.deepEqual([draft.video, draft.audio], [null, null])
  assert.equal(needsProfileDevices(draft), true)
  assert.equal(profileSourcesReady(draft, true), false)

  draft.video = ''
  assert.equal(needsProfileDevices(draft), true)
  draft.host_id = 'ps5'
  draft.remote_audio = true
  assert.equal(needsProfileDevices(draft), false)
  assert.deepEqual([profilePayload(draft, true).video, profilePayload(draft, true).audio], ['', ''])

  draft.remote_video = true
  draft.remote_audio = false
  assert.equal(needsProfileDevices(draft), true)
  draft.audio = ''
  assert.equal(needsProfileDevices(draft), false)
  assert.equal(profileSourcesReady(draft, false), true)

  const omitted = draftProfile()
  applyNewProfileDefaults(omitted, {}, {})
  assert.equal(needsProfileDevices(omitted), false)
  assert.equal(needsProfileDevices(draftProfile(legacyProfile)), false)
})

test('only local capture with custom quality requires a valid capture mode', () => {
  const draft = draftProfile(legacyProfile)
  assert.equal(profileSourcesReady(draft, false), false)
  assert.equal(profileSourcesReady(draft, true), true)
  draft.mode_default = true
  assert.equal(profileSourcesReady(draft, false), true)
  draft.mode_default = false
  draft.video = ''
  assert.equal(profileSourcesReady(draft, false), true)
})

test('route state reports switching, failure, local activation and the selected PS5 state', () => {
  const local = draftProfile(legacyProfile)
  const remote = draftProfile({ ...legacyProfile, remote_audio: true })
  const session = { host_id: remote.host_id, state: 'reconnecting' }
  assert.equal(profileState(local, { selected: local.id, switching: true }, session), 'switching')
  assert.equal(profileState(local, { selected: local.id, error: 'offline' }, session), 'failed')
  assert.equal(profileState(local, { selected: local.id, edit_failed: true, error: 'mode rejected' }, session), 'failed')
  assert.equal(profileState(local, { active: local.id, selected: local.id, downstream_connected: true, edit_failed: true, error: 'mode rejected' }, session), 'connected')
  assert.equal(profileState(local, {}, session), 'inactive')
  assert.equal(profileState(local, { active: local.id, downstream_connected: true }, session), 'connected')
  assert.equal(profileState(local, { active: local.id, downstream_connected: false }, session), 'waiting_downstream')
  assert.equal(profileState({ ...local, control_host: true }, { active: local.id }, { ...session, state: 'connected' }), 'waiting_downstream')
  assert.equal(profileState(remote, { active: remote.id }, session), 'reconnecting')
  assert.equal(profileState(remote, { active: remote.id }, { ...session, state: 'connected' }), 'connected')
  assert.equal(profileState(remote, { active: remote.id }, { host_id: 'another-ps5' }), 'disconnected')
  assert.equal(profileState(remote, { active: remote.id }, { host_id: remote.host_id }), 'pending')
})

test('the editor waits for its own live change and keeps the draft after failure or supersession', () => {
  assert.equal(liveProfileEditResult({ revision: 2, switching: false }, 3), 'pending')
  assert.equal(liveProfileEditResult({ revision: 3, switching: true }, 3), 'pending')
  assert.equal(liveProfileEditResult({ revision: 3, switching: false, error: 'mode rejected' }, 3), 'failed')
  assert.equal(liveProfileEditResult({ revision: 3, switching: false, error: '' }, 3), 'ready')
  assert.equal(liveProfileEditResult({ revision: 4, switching: true }, 3), 'superseded')
})

test('actual media stays with the active route and device generation', () => {
  const profile = draftProfile(legacyProfile)
  const capture = { route_generation: 8, path: video, actual: mode, delivered_fps: 59.94 }
  const remoteActual = { width: 1920, height: 1080, fps: 59.94, codec: 'H.264' }
  const audioActual = { device: audio, sample_rate: 44100 }
  const snapshot = {
    active: profile.id,
    generation: 8,
    downstream_connected: true,
    remote_actual: remoteActual,
    capture_audio: audioActual,
  }
  assert.deepEqual(profileMedia(profile, snapshot, capture), {
    remote: remoteActual,
    video: capture,
    audio: audioActual,
  })
  assert.deepEqual(profileMedia(profile, { ...snapshot, active: 'other' }, capture), {})
  assert.deepEqual(profileMedia(profile, { ...snapshot, selected: profile.id, reconfiguring: true }, capture), {})
  assert.equal(profileMedia(profile, { ...snapshot, generation: 9 }, capture).video, null)
  assert.equal(profileMedia(profile, { ...snapshot, generation: undefined }, { ...capture, route_generation: undefined }).video, null)
  assert.equal(profileMedia({ ...profile, video: '/dev/video2' }, snapshot, capture).video, null)
  assert.equal(profileMedia({ ...profile, audio: 'default' }, snapshot, capture).audio, null)
  assert.deepEqual(profileMedia(profile, { ...snapshot, downstream_connected: false }, capture), {
    remote: remoteActual,
    video: null,
    audio: null,
  })
  assert.equal(profileMedia(profile, { active: profile.id }).video, null)
})
