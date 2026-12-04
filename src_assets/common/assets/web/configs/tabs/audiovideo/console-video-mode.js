/** Automatic capture leaves the physical input and all V4L2 constraints unspecified. */
export const automaticMode = {
  input: null,
  format: "",
  width: 0,
  height: 0,
  fps_num: 0,
  fps_den: 0,
};

const standardSizes = [
  [3840, 2160],
  [2560, 1440],
  [1920, 1080],
  [1600, 900],
  [1280, 720],
  [1024, 768],
  [720, 480],
  [640, 480],
];
const standardRates = [
  [120, 1],
  [60000, 1001],
  [60, 1],
  [50, 1],
  [30000, 1001],
  [30, 1],
  [25, 1],
  [24000, 1001],
  [24, 1],
  [15, 1],
];
const maxInteger = 2147483647;

/** Format a resolution with an ASCII separator for editing and comparison. */
export function sizeLabel(width, height) {
  return width && height ? `${width}x${height}` : "";
}

/** Show whole rates as integers and preserve exact fractional rates. */
export function rateLabel(num, den) {
  if (!num || !den) return "";
  let a = num;
  let b = den;
  while (b) [a, b] = [b, a % b];
  return den === a ? String(num / a) : `${num / a}/${den / a}`;
}

/** Read optional dimensions within the capture backend's 8192-pixel axis limit. */
export function parseSize(text) {
  if (!text.trim()) return [0, 0];
  const match = text.trim().match(/^(\d+)\s*[x×]\s*(\d+)$/i);
  if (!match) return null;
  const size = match.slice(1).map(Number);
  return size.every((value) => value > 0 && value <= 8192) ? size : null;
}

/** Read an FPS value as a pair of positive integers without rounding. */
export function parseRate(text) {
  if (!text.trim()) return [0, 0];
  const match = text.trim().match(/^(\d+)(?:\/(\d+)|\.(\d{1,6}))?$/);
  if (!match) return null;
  const num = Number(match[1] + (match[3] || ""));
  const den = match[3] ? 10 ** match[3].length : Number(match[2] || 1);
  return [num, den].every((value) => value > 0 && value <= maxInteger)
    ? [num, den]
    : null;
}

/** Match a discrete size or the driver's independent alignment on each axis. */
export function fitsSize([width, height], size) {
  if (size.type === "discrete")
    return width === size.width && height === size.height;
  if (size.type !== "continuous" && size.type !== "stepwise") return false;
  const within = (value, min, max, step) =>
    value >= min && value <= max && (!step || (value - min) % step === 0);
  return (
    within(
      width,
      size.min_width,
      size.max_width,
      size.type === "stepwise" ? size.step_width : 0,
    ) &&
    within(
      height,
      size.min_height,
      size.max_height,
      size.type === "stepwise" ? size.step_height : 0,
    )
  );
}

/** Compare FPS against V4L2 seconds per frame, including exact interval steps. */
export function fitsRate([num, den], interval) {
  if (!num || !den) return false;
  const secondsNum = BigInt(den);
  const secondsDen = BigInt(num);
  if (interval.type === "discrete") {
    return (
      secondsNum * BigInt(interval.den) === secondsDen * BigInt(interval.num)
    );
  }
  if (
    !interval.min?.num ||
    !interval.min.den ||
    !interval.max?.num ||
    !interval.max.den
  )
    return false;
  const minOffset =
    secondsNum * BigInt(interval.min.den) -
    secondsDen * BigInt(interval.min.num);
  const maxOffset =
    secondsNum * BigInt(interval.max.den) -
    secondsDen * BigInt(interval.max.num);
  if (minOffset < 0n || maxOffset > 0n) return false;
  if (interval.type === "continuous") return true;
  if (interval.type !== "stepwise" || !interval.step?.num || !interval.step.den)
    return false;
  return (
    (minOffset * BigInt(interval.step.den)) %
      (secondsDen * BigInt(interval.min.den) * BigInt(interval.step.num)) ===
    0n
  );
}

/** List exact device sizes and common sizes that fit advertised ranges. */
export function sizeChoices(sizes, signal) {
  const choices = sizes
    .filter((size) => size.type === "discrete")
    .map((size) => [size.width, size.height]);
  const candidates =
    signal?.width && !signal.interlaced
      ? [[signal.width, signal.height], ...standardSizes]
      : standardSizes;
  for (const dimensions of candidates) {
    if (
      sizes.some(
        (size) => size.type !== "discrete" && fitsSize(dimensions, size),
      )
    )
      choices.push(dimensions);
  }
  const unique = new Map(choices.map((size) => [sizeLabel(...size), size]));
  return [...unique.values()].sort((a, b) => b[0] * b[1] - a[0] * a[1]);
}

/** List exact rates and standard FPS values confirmed by the advertised interval ranges. */
export function rateChoices(intervals) {
  const choices = intervals
    .filter((interval) => interval.type === "discrete")
    .map((interval) => [interval.den, interval.num]);
  for (const interval of intervals.filter(
    (entry) => entry.type !== "discrete",
  )) {
    const bounds = [interval.min, interval.max]
      .filter((bound) => bound?.num && bound.den)
      .map(({ num, den }) => [den, num]);
    choices.push(
      ...[...standardRates, ...bounds].filter((rate) =>
        fitsRate(rate, interval),
      ),
    );
  }
  const supported = choices
    .map((rate) => rateLabel(...rate))
    .filter((rate) => rate && parseRate(rate));
  return [...new Set(supported)]
    .map(parseRate)
    .sort((a, b) => b[0] / b[1] - a[0] / a[1]);
}

/** Prefer the active signal's size, or the closest advertised size to 1080p. */
export function recommendMode(caps) {
  if (!caps || caps.error) return null;
  const signal = caps.signal;
  const target =
    signal?.width && signal.height && !signal.interlaced
      ? [signal.width, signal.height]
      : [1920, 1080];
  const distance = ([width, height]) =>
    Math.abs(width - target[0]) + Math.abs(height - target[1]);
  let best = null;
  for (const info of caps.formats.filter((entry) => entry.supported)) {
    const index = caps.preferred_formats?.indexOf(info.format) ?? -1;
    const order = index < 0 ? Number.MAX_SAFE_INTEGER : index;
    for (const dimensions of sizeChoices(info.sizes, signal)) {
      const [width, height] = dimensions;
      const intervals =
        info.sizes.find(
          (size) => size.type === "discrete" && fitsSize(dimensions, size),
        )?.intervals ?? [];
      const rate = rateChoices(intervals).find(
        ([num, den]) => num <= 60 * den,
      ) ?? [0, 0];
      const score = [
        distance(dimensions),
        rate[0] ? -Math.round(rate[0] / rate[1]) : 0,
        order,
      ];
      if (!best || compareScore(score, best.score) < 0) {
        best = {
          score,
          mode: {
            format: info.format,
            width,
            height,
            fps_num: rate[0],
            fps_den: rate[1],
          },
        };
      }
    }
  }
  return best?.mode ?? null;
}

/** Compare ordered recommendation priorities. */
function compareScore(a, b) {
  const difference = a.findIndex((value, index) => value !== b[index]);
  return difference < 0 ? 0 : a[difference] - b[difference];
}
