import assert from "node:assert/strict";
import { test } from "node:test";
import {
  fitsRate,
  fitsSize,
  parseRate,
  parseSize,
  rateChoices,
  rateLabel,
  recommendMode,
  sizeChoices,
} from "../../src_assets/common/assets/web/configs/tabs/audiovideo/console-video-mode.js";

const discreteRate = (secondsNum, secondsDen) => ({
  type: "discrete",
  num: secondsNum,
  den: secondsDen,
});
const discreteSize = (width, height, ...intervals) => ({
  type: "discrete",
  width,
  height,
  intervals,
});
const stepwiseSize = {
  type: "stepwise",
  min_width: 640,
  min_height: 480,
  max_width: 1920,
  max_height: 1080,
  step_width: 16,
  step_height: 8,
};

test("manual dimensions and frame-rate fractions preserve the capture API bounds", () => {
  assert.deepEqual(parseSize(" 1920 × 1080 "), [1920, 1080]);
  assert.deepEqual(parseSize(" "), [0, 0]);
  for (const input of ["1920x", "0x0", "8193x1080", "-1920x1080"])
    assert.equal(parseSize(input), null);
  assert.deepEqual(parseRate("60000/1001"), [60000, 1001]);
  assert.deepEqual(parseRate("59.94"), [5994, 100]);
  assert.deepEqual(parseRate(""), [0, 0]);
  for (const input of ["0", "60/0", "1e2", "2147483648", "1.1234567"])
    assert.equal(parseRate(input), null);
  assert.equal(rateLabel(120000, 2002), "60000/1001");
});

test("resolution choices use the discrete or aligned sizes reported by the selected format", () => {
  assert.equal(fitsSize([1920, 1080], stepwiseSize), true);
  assert.equal(fitsSize([1919, 1080], stepwiseSize), false);
  assert.equal(fitsSize([1920, 1079], stepwiseSize), false);
  assert.equal(
    fitsSize([1921, 1080], { ...stepwiseSize, type: "continuous" }),
    false,
  );
  assert.equal(
    fitsSize([1919, 1079], { ...stepwiseSize, type: "continuous" }),
    true,
  );
  assert.deepEqual(
    sizeChoices([discreteSize(640, 480), discreteSize(640, 480)]),
    [[640, 480]],
  );
  const choices = sizeChoices([stepwiseSize], { width: 1440, height: 960 });
  assert.ok(
    choices.some(([width, height]) => width === 1440 && height === 960),
  );
  assert.ok(choices.every((size) => fitsSize(size, stepwiseSize)));
});

test("frame-rate ranges use exact steps in seconds per frame", () => {
  const interval = {
    type: "stepwise",
    min: { num: 1001, den: 60000 },
    max: { num: 1001, den: 15000 },
    step: { num: 1001, den: 60000 },
  };
  assert.equal(fitsRate([60000, 1001], interval), true);
  assert.equal(fitsRate([30000, 1001], interval), true);
  assert.equal(fitsRate([5994, 100], interval), false);
  assert.equal(fitsRate([60, 1], interval), false);
  assert.equal(fitsRate([30, 1], interval), false);
  assert.equal(fitsRate([30, 1], { ...interval, type: "continuous" }), true);
  assert.equal(fitsRate([0, 0], discreteRate(1, 60)), false);
  assert.deepEqual(rateChoices([interval, discreteRate(2002, 120000)]), [
    [60000, 1001],
    [30000, 1001],
    [15000, 1001],
  ]);
});

test("recommendation uses explicit device capabilities and preserves unsupported or unspecified rates", () => {
  const caps = {
    preferred_formats: ["NV12", "YUYV", "MJPG"],
    signal: { width: 1280, height: 720, interlaced: false },
    formats: [
      {
        format: "MJPG",
        supported: true,
        sizes: [discreteSize(1280, 720, discreteRate(1, 60))],
      },
      {
        format: "ABCD",
        supported: false,
        sizes: [discreteSize(1280, 720, discreteRate(1, 120))],
      },
      {
        format: "NV12",
        supported: true,
        sizes: [
          discreteSize(1280, 720, discreteRate(1001, 60000)),
          discreteSize(1920, 1080),
        ],
      },
    ],
  };
  assert.deepEqual(recommendMode(caps), {
    format: "NV12",
    width: 1280,
    height: 720,
    fps_num: 60000,
    fps_den: 1001,
  });
  assert.deepEqual(recommendMode({ ...caps, signal: null }), {
    format: "NV12",
    width: 1920,
    height: 1080,
    fps_num: 0,
    fps_den: 0,
  });
  assert.equal(
    recommendMode({ ...caps, error: "Only the current input can be queried" }),
    null,
  );
  assert.equal(recommendMode({ ...caps, formats: [caps.formats[1]] }), null);
});
