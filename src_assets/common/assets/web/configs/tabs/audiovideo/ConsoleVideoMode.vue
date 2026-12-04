<script setup>
import {
  computed,
  onBeforeUnmount,
  ref,
  shallowRef,
  toRaw,
  useId,
  watch,
} from "vue";
import { apiFetch } from "../../../fetch_utils";
import {
  automaticMode,
  fitsRate,
  fitsSize,
  parseRate,
  parseSize,
  rateChoices,
  rateLabel,
  recommendMode,
  sizeChoices,
  sizeLabel,
} from "./console-video-mode";

const props = defineProps({ device: String, refresh: Number, embedded: Boolean });
const draft = defineModel({ type: Object, required: true });
const emit = defineEmits(["valid"]);
const id = useId();
const status = ref(null);
const sizeText = ref("");
const rateText = ref("");
const customSize = ref(false);
const customRate = ref(false);
const savedMode = shallowRef({ ...draft.value });
let localUpdate;

function syncText(mode = draft.value) {
  sizeText.value = sizeLabel(mode.width, mode.height);
  rateText.value = rateLabel(mode.fps_num, mode.fps_den);
  customSize.value = false;
  customRate.value = false;
}

syncText();
watch(draft, (mode) => {
  if (toRaw(mode) !== localUpdate) {
    savedMode.value = { ...mode };
    syncText();
  }
});

function update(fields) {
  localUpdate = { ...draft.value, ...fields };
  draft.value = localUpdate;
  return localUpdate;
}

function chooseInput(input) {
  syncText(update({ ...automaticMode, input }));
}

function chooseFormat(format) {
  syncText(update({ ...automaticMode, input: draft.value.input, format }));
}

function editSize(text) {
  sizeText.value = text;
  const dimensions = parseSize(text);
  if (
    dimensions &&
    (dimensions[0] !== draft.value.width ||
      dimensions[1] !== draft.value.height)
  ) {
    update({
      width: dimensions[0],
      height: dimensions[1],
      fps_num: 0,
      fps_den: 0,
    });
    rateText.value = "";
    customRate.value = false;
  }
}

function editRate(text) {
  rateText.value = text;
  const rate = parseRate(text);
  if (rate) update({ fps_num: rate[0], fps_den: rate[1] });
}

function chooseSize(value) {
  customSize.value = value === "custom";
  if (!customSize.value) editSize(value);
}

function chooseRate(value) {
  customRate.value = value === "custom";
  if (!customRate.value) editRate(value);
}

function useRecommendation(mode) {
  syncText(update(mode));
}

/** Report a capability result only while its device, port and dimensions are still selected. */
function queryModes(detailed) {
  const query = computed(() => {
    const { input, format, width, height } = draft.value;
    if (!props.device || (detailed && (!format || !width || !height)))
      return "";
    const args = new URLSearchParams({
      path: props.device,
      refresh: props.refresh ?? 0,
    });
    if (input != null) args.set("input", input);
    if (detailed) {
      args.set("format", format);
      args.set("width", width);
      args.set("height", height);
    }
    return args.toString();
  });
  const response = ref(null);
  watch(
    query,
    (key, _, cleanup) => {
      if (!key) return;
      const controller = new AbortController();
      const timer = setTimeout(async () => {
        try {
          const result = await apiFetch(`./api/console/media/modes?${key}`, {
            signal: controller.signal,
          });
          if (!result.ok) throw new Error();
          const data = await result.json();
          if (!controller.signal.aborted) response.value = { key, data };
        } catch {
          if (!controller.signal.aborted)
            response.value = { key, data: { error: true } };
        }
      }, 150);
      cleanup(() => {
        clearTimeout(timer);
        controller.abort();
      });
    },
    { immediate: true },
  );
  return {
    data: computed(() =>
      response.value?.key === query.value ? response.value.data : null,
    ),
    loading: computed(() =>
      Boolean(query.value && response.value?.key !== query.value),
    ),
  };
}

const { data: caps, loading } = queryModes(false);
const { data: details, loading: loadingRates } = queryModes(true);
const foreignPort = computed(
  () =>
    caps.value?.current_input != null &&
    draft.value.input != null &&
    caps.value.current_input !== draft.value.input,
);
const recommendation = computed(() => recommendMode(caps.value));
const formatInfo = computed(() =>
  caps.value?.formats?.find((entry) => entry.format === draft.value.format),
);
const sizes = computed(() => formatInfo.value?.sizes ?? []);
const selectedSize = computed(() =>
  sizes.value.find(
    (size) =>
      size.type === "discrete" &&
      fitsSize([draft.value.width, draft.value.height], size),
  ),
);
const intervals = computed(() =>
  details.value && !details.value.error
    ? details.value.intervals
    : (selectedSize.value?.intervals ?? []),
);
const resolutions = computed(() =>
  sizeChoices(sizes.value, caps.value?.signal).map((size) =>
    sizeLabel(...size),
  ),
);
const rates = computed(() =>
  rateChoices(intervals.value).map(([num, den]) => ({
    exact: rateLabel(num, den),
    decimal: Number((num / den).toFixed(3)),
    fractional: num % den !== 0,
  })),
);
const sizeSelection = computed(() =>
  customSize.value ||
  (sizeText.value && !resolutions.value.includes(sizeText.value))
    ? "custom"
    : sizeText.value,
);
const rateSelection = computed(() => {
  const rate = rateLabel(draft.value.fps_num, draft.value.fps_den);
  return customRate.value ||
    (rateText.value && !rates.value.some(({ exact }) => exact === rate))
    ? "custom"
    : rate;
});
const sizeRange = computed(() =>
  sizes.value.find((size) => size.type !== "discrete"),
);
const rateRange = computed(() =>
  intervals.value.find((interval) => interval.type !== "discrete"),
);
const rateListComplete = computed(() =>
  details.value
    ? !details.value.error && !details.value.truncated
    : !caps.value?.truncated && !loadingRates.value,
);
const formats = computed(() => {
  const reported = caps.value?.formats ?? [];
  const preferred = caps.value?.preferred_formats;
  // Older servers omit the supported-format list when probing fails.
  const fallback = preferred ?? [
    "NV12",
    "YUYV",
    "UYVY",
    "YU12",
    "RGB3",
    "BGR3",
    "XR24",
    "XB24",
    "MJPG",
  ];
  const unavailable =
    caps.value?.error || !reported.length || caps.value?.truncated;
  const list = [...reported];
  if (unavailable) {
    list.push(
      ...fallback
        .filter((format) => !reported.some((entry) => entry.format === format))
        .map((format) => ({ format, supported: true })),
    );
  }
  const current = draft.value.format;
  if (current && !list.some((entry) => entry.format === current)) {
    list.push({ format: current, supported: false });
  }
  return list;
});

const issue = computed(() => {
  const size = parseSize(sizeText.value);
  const rate = parseRate(rateText.value);
  if (!size) return "size_invalid";
  if (!rate) return "rate_invalid";
  if (!caps.value || caps.value.error) return "";
  if (
    draft.value.format &&
    (formatInfo.value?.supported === false ||
      (!formatInfo.value && !caps.value.truncated && caps.value.formats.length))
  )
    return "format_unavailable";
  if (
    size[0] &&
    (sizeRange.value || !caps.value.truncated) &&
    sizes.value.length &&
    !sizes.value.some((entry) => fitsSize(size, entry))
  )
    return "size_unavailable";
  if (
    rate[0] &&
    rateListComplete.value &&
    intervals.value.length &&
    !intervals.value.some((entry) => fitsRate(rate, entry))
  )
    return "rate_unavailable";
  return "";
});
const modeEdited = computed(() =>
  Object.keys(automaticMode).some(
    (key) => draft.value[key] !== savedMode.value[key],
  ),
);
const savedUnavailable = computed(
  () => issue.value.endsWith("_unavailable") && !modeEdited.value,
);
const awaitingRate = computed(
  () =>
    loadingRates.value &&
    !foreignPort.value &&
    !caps.value?.error &&
    Boolean(draft.value.fps_num) &&
    modeEdited.value,
);
const valid = computed(
  () => (!issue.value || savedUnavailable.value) && !awaitingRate.value,
);
watch(valid, (value) => emit("valid", value), {
  immediate: true,
  flush: "sync",
});

let stopped = false;
let pollTimer;
const statusRequest = new AbortController();
async function pollStatus() {
  if (document.hidden) {
    pollTimer = setTimeout(pollStatus, 2500);
    return;
  }
  try {
    const response = await apiFetch("./api/console/media/status", {
      signal: statusRequest.signal,
    });
    if (response.ok && !stopped) status.value = await response.json();
  } catch {
    if (!stopped) status.value = null;
  } finally {
    if (!stopped) pollTimer = setTimeout(pollStatus, 2500);
  }
}
if (!props.embedded) pollStatus();
onBeforeUnmount(() => {
  stopped = true;
  clearTimeout(pollTimer);
  statusRequest.abort();
});
</script>

<template>
  <fieldset class="mb-3 mt-3">
    <legend v-if="!embedded" class="h6 mb-2">{{ $t("capture_quality.title") }}</legend>
    <div class="d-flex flex-wrap gap-2 mb-2">
      <button
        type="button"
        class="btn btn-outline-secondary btn-sm"
        @click="chooseFormat('')"
      >
        {{ $t("capture_quality.use_auto") }}
      </button>
      <button
        v-if="recommendation"
        type="button"
        class="btn btn-outline-primary btn-sm"
        @click="useRecommendation(recommendation)"
      >
        {{
          recommendation.fps_num
            ? $t("capture_quality.use_recommended", {
                format: recommendation.format,
                size: sizeLabel(recommendation.width, recommendation.height),
                rate: rateLabel(recommendation.fps_num, recommendation.fps_den),
              })
            : $t("capture_quality.use_recommended_size", {
                format: recommendation.format,
                size: sizeLabel(recommendation.width, recommendation.height),
              })
        }}
      </button>
    </div>
    <div class="row g-2">
      <div class="col-md-6">
        <label :for="`${id}-port`" class="form-label">{{
          $t("capture_quality.port")
        }}</label>
        <select
          :id="`${id}-port`"
          class="form-select"
          :value="draft.input ?? ''"
          @change="
            chooseInput(
              $event.target.value === '' ? null : Number($event.target.value),
            )
          "
        >
          <option value="">{{ $t("capture_quality.current_port") }}</option>
          <option
            v-if="
              draft.input != null &&
              !caps?.inputs?.some((entry) => entry.index === draft.input)
            "
            :value="draft.input"
          >
            {{ draft.input }}
          </option>
          <option
            v-for="entry in caps?.inputs ?? []"
            :key="entry.index"
            :value="entry.index"
          >
            {{ entry.index }} · {{ entry.name }}
          </option>
        </select>
      </div>
      <div class="col-md-6">
        <label :for="`${id}-format`" class="form-label">{{
          $t("capture_quality.format")
        }}</label>
        <select
          :id="`${id}-format`"
          class="form-select"
          :value="draft.format"
          :aria-invalid="issue === 'format_unavailable' && !savedUnavailable"
          @change="chooseFormat($event.target.value)"
        >
          <option value="">{{ $t("capture_quality.auto") }}</option>
          <option
            v-for="entry in formats"
            :key="entry.format"
            :value="entry.format"
            :disabled="!entry.supported"
          >
            {{ entry.format
            }}{{ entry.description ? ` · ${entry.description}` : ""
            }}{{
              entry.supported ? "" : ` · ${$t("capture_quality.unavailable")}`
            }}
          </option>
        </select>
      </div>
      <div class="col-md-6">
        <label :for="`${id}-size`" class="form-label">{{
          $t("capture_quality.size")
        }}</label>
        <select
          :id="`${id}-size`"
          class="form-select"
          :value="sizeSelection"
          @change="chooseSize($event.target.value)"
        >
          <option value="">{{ $t("capture_quality.auto") }}</option>
          <option v-for="value in resolutions" :key="value" :value="value">
            {{ value.replace("x", " × ") }}
          </option>
          <option
            v-if="
              sizeSelection === 'custom' ||
              !resolutions.length ||
              sizeRange ||
              caps?.truncated
            "
            value="custom"
          >
            {{ $t("capture_quality.custom") }}
          </option>
        </select>
        <input
          v-if="sizeSelection === 'custom'"
          class="form-control mt-2"
          :value="sizeText"
          :aria-label="$t('capture_quality.custom_size')"
          :aria-invalid="issue.startsWith('size_') && !savedUnavailable"
          placeholder="1920x1080"
          @input="editSize($event.target.value)"
        />
        <div v-if="sizeRange" class="form-text">
          {{
            $t("capture_quality.size_range", {
              min: sizeLabel(sizeRange.min_width, sizeRange.min_height),
              max: sizeLabel(sizeRange.max_width, sizeRange.max_height),
            })
          }}
          <span v-if="sizeRange.type === 'stepwise'">{{
            $t("capture_quality.size_step", {
              width: sizeRange.step_width,
              height: sizeRange.step_height,
            })
          }}</span>
        </div>
      </div>
      <div class="col-md-6">
        <label :for="`${id}-rate`" class="form-label">{{
          $t("capture_quality.rate")
        }}</label>
        <select
          :id="`${id}-rate`"
          class="form-select"
          :value="rateSelection"
          @change="chooseRate($event.target.value)"
        >
          <option value="">{{ $t("capture_quality.auto") }}</option>
          <option v-for="rate in rates" :key="rate.exact" :value="rate.exact">
            {{
              rate.fractional
                ? $t("capture_quality.fps_fraction", {
                    fps: rate.decimal,
                    rate: rate.exact,
                  })
                : $t("capture_quality.fps", { rate: rate.exact })
            }}
          </option>
          <option
            v-if="
              rateSelection === 'custom' ||
              !rates.length ||
              rateRange ||
              !rateListComplete
            "
            value="custom"
          >
            {{ $t("capture_quality.custom") }}
          </option>
        </select>
        <input
          v-if="rateSelection === 'custom'"
          class="form-control mt-2"
          :value="rateText"
          :aria-label="$t('capture_quality.custom_rate')"
          :aria-invalid="issue.startsWith('rate_') && !savedUnavailable"
          placeholder="60000/1001"
          @input="editRate($event.target.value)"
        />
        <div v-if="rateRange" class="form-text">
          {{
            $t("capture_quality.rate_range", {
              min: rateLabel(rateRange.max.den, rateRange.max.num),
              max: rateLabel(rateRange.min.den, rateRange.min.num),
            })
          }}
          <span v-if="rateRange.type === 'stepwise' && rateRange.step?.num">
            {{
              $t("capture_quality.rate_step", {
                interval: rateLabel(rateRange.step.num, rateRange.step.den),
              })
            }}
          </span>
        </div>
      </div>
    </div>
    <div
      v-if="issue"
      class="form-text"
      :class="{ 'text-danger': !savedUnavailable }"
      role="status"
    >
      {{ $t(`capture_quality.${issue}`) }}
      <span v-if="savedUnavailable">{{
        $t("capture_quality.saved_mode")
      }}</span>
    </div>
    <div v-if="loading || awaitingRate" class="form-text" role="status">
      {{ $t("capture_quality.loading") }}
    </div>
    <div v-else-if="foreignPort" class="form-text">
      {{ $t("capture_quality.other_port") }}
    </div>
    <div v-else-if="caps?.error || details?.error" class="form-text">
      {{ $t("capture_quality.probe_failed") }}
    </div>
    <div v-else-if="caps?.truncated || details?.truncated" class="form-text">
      {{ $t("capture_quality.truncated") }}
    </div>
    <div v-if="caps?.signal?.width && !foreignPort" class="form-text">
      {{
        $t("capture_quality.signal", {
          size: sizeLabel(caps.signal.width, caps.signal.height),
          scan: caps.signal.interlaced ? "i" : "p",
        })
      }}
    </div>
    <div
      v-if="status && status.path === device && status.state !== 'idle'"
      class="form-text"
      role="status"
    >
      {{ $t(`capture_quality.state_${status.state}`) }}
      <template v-if="status.actual">
        · {{ status.actual.format }}
        {{ sizeLabel(status.actual.width, status.actual.height) }}
        <span v-if="status.actual.fps_num"
          >·
          {{
            $t("capture_quality.fps", {
              rate: rateLabel(status.actual.fps_num, status.actual.fps_den),
            })
          }}</span
        >
      </template>
      <span v-if="status.delivered_fps != null"
        >·
        {{
          $t("capture_quality.delivered_fps", {
            fps: status.delivered_fps.toFixed(1),
          })
        }}</span
      >
      <span v-if="status.error">· {{ status.error }}</span>
    </div>
  </fieldset>
</template>
