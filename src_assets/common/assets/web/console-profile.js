import { automaticMode } from './configs/tabs/audiovideo/console-video-mode.js'

export const remoteHeights = [360, 540, 720, 1080]
export const remoteRates = [30, 60]
export const audioRates = [44100, 48000, 96000]

const remoteDefaults = { height: 1080, fps: 60, bitrate_kbps: 0, codec: 'hevc' }

/** Keep a profile editor independent of the snapshot refreshed in the background. */
export function draftProfile(profile) {
  return {
    id: '',
    name: '',
    host_id: '',
    control_host: false,
    wake: false,
    source_hud: false,
    video: profile ? '' : null,
    audio: profile ? '' : null,
    audio_rate: 0,
    remote_video: false,
    remote_audio: false,
    ...profile,
    mode_default: profile?.mode_default ?? !profile,
    mode: { ...automaticMode, ...profile?.mode },
    remote_quality: { ...remoteDefaults, ...profile?.remote_quality },
  }
}

/** Wait for a default or an explicit selection for each local track. */
export function needsProfileDevices(draft) {
  return (!draft.remote_video && draft.video === null) || (!draft.remote_audio && draft.audio === null)
}

/** Validate a custom capture mode only when the profile uses it. */
export function profileSourcesReady(draft, videoModeValid) {
  if (needsProfileDevices(draft)) return false
  return draft.remote_video || !draft.video || draft.mode_default || videoModeValid
}

/** Keep only the source selected for each track in the profile command. */
export function profilePayload(draft, automaticBitrate) {
  const remote_video = Boolean(draft.host_id && draft.remote_video)
  const remote_audio = Boolean(draft.host_id && draft.remote_audio)
  const video = remote_video ? '' : draft.video ?? ''
  const audio = remote_audio ? '' : draft.audio ?? ''
  const bitrate = draft.remote_quality.bitrate_kbps
  return {
    id: draft.id,
    name: draft.name,
    host_id: draft.host_id,
    control_host: Boolean(draft.host_id && draft.control_host),
    wake: Boolean(draft.host_id && draft.wake),
    source_hud: draft.source_hud,
    remote_video,
    remote_audio,
    video,
    audio,
    audio_rate: audio ? draft.audio_rate : 0,
    mode_default: draft.mode_default,
    mode: video && !draft.mode_default ? draft.mode : { ...automaticMode },
    remote_quality: {
      ...draft.remote_quality,
      bitrate_kbps: !automaticBitrate && Number.isInteger(bitrate) && bitrate >= 1000 && bitrate <= 100000 ? bitrate : 0,
    },
  }
}

/** Use the Audio/Video mode for its saved device and auto-negotiate other devices. */
export function captureDefault(media, device) {
  return { ...automaticMode, ...(device && device === media.video ? media.mode : null) }
}

/** Start new profiles from the saved devices without replacing any user selections. */
export function applyNewProfileDefaults(draft, media, edited) {
  if (draft.id) return
  const { video = '', audio = '' } = media
  if (!edited.video) draft.video = video
  if (!edited.audio) draft.audio = audio
}

/** Combine route activation with the state of the PS5 session used by this profile. */
export function profileState(profile, snapshot, session) {
  if (snapshot.selected === profile.id) {
    if (snapshot.switching) return 'switching'
    if (snapshot.error && (!snapshot.edit_failed || snapshot.active !== profile.id)) return 'failed'
  }
  if (snapshot.active !== profile.id) return 'inactive'
  if (profile.control_host || profile.remote_video || profile.remote_audio) {
    if (session.host_id !== profile.host_id) return 'disconnected'
    if (session.state !== 'connected') return session.state || 'pending'
  }
  return snapshot.downstream_connected || profile.remote_video || profile.remote_audio ? 'connected' : 'waiting_downstream'
}

/** Resolve the result for the specific edit accepted by the server. */
export function liveProfileEditResult(snapshot, revision) {
  if (snapshot.revision > revision) return 'superseded'
  if (snapshot.revision !== revision || snapshot.switching) return 'pending'
  return snapshot.error ? 'failed' : 'ready'
}

/** Tie capture status to the route generation and device, so old modes cannot fill an inactive card. */
export function profileMedia(profile, snapshot, capture) {
  if (snapshot.active !== profile.id || (snapshot.reconfiguring && snapshot.selected === profile.id)) return {}
  return {
    remote: snapshot.remote_actual,
    video:
      snapshot.downstream_connected && capture?.route_generation != null && capture.route_generation === snapshot.generation && capture.path === profile.video
        ? capture
        : null,
    audio: snapshot.downstream_connected && snapshot.capture_audio?.device === profile.audio ? snapshot.capture_audio : null,
  }
}
