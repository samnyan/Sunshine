<script setup>
import { computed, onMounted, ref } from "vue";
import { apiFetch } from "../../../fetch_utils";
import ConsoleVideoMode from "./ConsoleVideoMode.vue";
import { automaticMode } from "./console-video-mode";

const fields = ["video", "audio"];
const saved = ref({ video: "", audio: "" });
const choices = ref({ video: [], audio: [] });
const mode = ref({ video: "", audio: "" });
const custom = ref({ video: "", audio: "" });
const busy = ref(false);
const ready = ref(false);
const message = ref("");
const detail = ref("");
const error = ref(false);
const captureMode = ref({ ...automaticMode });
const savedMode = ref({ ...automaticMode });
const modeValid = ref(true);
const modeKey = ref(0);
const refreshCount = ref(0);

function resetMode(next) {
  captureMode.value = { ...next };
  modeValid.value = true;
  modeKey.value++;
}

function editDevice(field) {
  message.value = "";
  detail.value = "";
  if (field === "video")
    resetMode(
      value(field) === saved.value.video ? savedMode.value : automaticMode,
    );
}

function value(field) {
  return mode.value[field] === "custom"
    ? custom.value[field].trim()
    : mode.value[field].slice(3);
}
const modeChanged = computed(() =>
  Object.keys(automaticMode).some(
    (key) => captureMode.value[key] !== savedMode.value[key],
  ),
);
const changes = computed(() => {
  const result = {};
  for (const field of fields) {
    if (value(field) !== saved.value[field]) result[field] = value(field);
  }
  if (modeChanged.value || result.video !== undefined) {
    result.mode = captureMode.value;
    result.expected_video = saved.value.video;
    result.expected_mode = savedMode.value;
  }
  return result;
});
const dirty = computed(() => Object.keys(changes.value).length > 0);

function choose(field, id) {
  const listed = choices.value[field].some(([device]) => device === id);
  mode.value[field] = listed || !id ? "id:" + id : "custom";
  custom.value[field] = id;
}

async function load() {
  if (busy.value) return;
  busy.value = true;
  message.value = "";
  detail.value = "";
  try {
    const response = await apiFetch("./api/console/media");
    if (!response.ok) throw new Error();
    const result = await response.json();
    const preserveMode =
      ready.value &&
      (modeChanged.value ||
        !modeValid.value ||
        value("video") !== saved.value.video) &&
      (value("video") !== saved.value.video ||
        saved.value.video === result.video);
    for (const field of fields) {
      const draft =
        ready.value && value(field) !== saved.value[field]
          ? value(field)
          : result[field];
      choices.value[field] = result[field + "s"];
      saved.value[field] = result[field];
      choose(field, draft);
    }
    savedMode.value = { ...automaticMode, ...result.mode };
    if (!preserveMode) resetMode(savedMode.value);
    refreshCount.value++;
    error.value = false;
    ready.value = true;
  } catch {
    error.value = true;
    message.value = "load_failed";
  } finally {
    busy.value = false;
  }
}

/** Apply the device and mode fields edited by the user. */
async function apply() {
  if (busy.value || !dirty.value || !modeValid.value) return;
  const selection = changes.value;
  busy.value = true;
  message.value = "";
  detail.value = "";
  try {
    const response = await apiFetch("./api/console/media", {
      method: "POST",
      headers: { "Content-Type": "application/json" },
      body: JSON.stringify(selection),
    });
    const result = await response.json().catch(() => null);
    if (!response.ok || !result?.status) throw new Error(result?.error || "");
    for (const field of fields) {
      saved.value[field] = result[field];
      choose(field, result[field]);
    }
    savedMode.value = { ...automaticMode, ...result.mode };
    resetMode(savedMode.value);
    refreshCount.value++;
    error.value = false;
    message.value = "applied";
  } catch (failure) {
    error.value = true;
    message.value = "save_failed";
    detail.value = failure.message;
  } finally {
    busy.value = false;
  }
}
onMounted(load);
</script>

<template>
  <fieldset class="mb-4" :disabled="busy">
    <legend>{{ $t("console_media.title") }}</legend>
    <p class="form-text">{{ $t("console_media.defaults_help") }}</p>
    <div v-for="field in fields" :key="field" class="mb-3">
      <label class="form-label" :for="'console-' + field">{{
        $t("console_media." + field)
      }}</label>
      <select
        :id="'console-' + field"
        v-model="mode[field]"
        class="form-select"
        :disabled="!ready"
        @change="editDevice(field)"
      >
        <option value="id:">{{ $t("console_media." + field + "_off") }}</option>
        <option
          v-for="[id, name] in choices[field]"
          :key="id"
          :value="'id:' + id"
        >
          {{ name }} ({{ id }})
        </option>
        <option value="custom">{{ $t("console_media.custom") }}</option>
      </select>
      <input
        v-if="mode[field] === 'custom'"
        v-model="custom[field]"
        class="form-control mt-2"
        :aria-label="$t('console_media.' + field)"
        :placeholder="
          field === 'video' ? '/dev/v4l/by-id/…' : 'plughw:CARD=USB,DEV=0'
        "
        @input="editDevice(field)"
      />
      <ConsoleVideoMode
        v-if="field === 'video' && ready && value('video')"
        :key="modeKey"
        v-model="captureMode"
        :device="value('video')"
        :refresh="refreshCount"
        @valid="modeValid = $event"
      />
      <div v-if="field === 'audio'" class="form-text">
        {{ $t("console_media.audio_help") }}
      </div>
    </div>
    <button
      type="button"
      class="btn btn-primary me-2"
      :disabled="!ready || !dirty || !modeValid"
      @click="apply"
    >
      {{ $t("console_media.apply") }}
    </button>
    <button type="button" class="btn btn-outline-secondary" @click="load">
      {{ $t("console_media.refresh") }}
    </button>
    <div
      v-if="message"
      class="mt-2"
      :class="error ? 'text-danger' : 'text-success'"
      role="status"
    >
      {{ detail || $t("console_media." + message) }}
    </div>
  </fieldset>
</template>
