#!/usr/bin/env python3
"""Generate a flash/tone reference and measure A/V sync in a client recording."""

import argparse
import bisect
from collections import deque
import json
import math
from pathlib import Path
import random
import re
import struct
import subprocess
import sys
import tempfile


TONE_HZ = 1000
SOURCE_SAMPLE_RATE = 48000
ANALYSIS_SAMPLE_RATE = 8000
AUDIO_WINDOW_S = 0.01
MARKER_S = 0.24
MIN_MARKER_S = 0.06
MATCH_TOLERANCE_S = 0.25
MAX_CLOCK_ERROR = 0.01
SCHEMA_VERSION = 1


class SyncError(Exception):
    """The input or available evidence cannot produce a measurement."""


def make_schedule(duration, fps, interval, seed):
    """Return the frame numbers of a reproducible, irregular marker sequence."""
    rng = random.Random(seed)
    duration_frames = round(duration * fps)
    marker_frames = round(MARKER_S * fps)
    next_frame = round(min(interval, 3) * fps)
    frames = []
    while next_frame + marker_frames + fps <= duration_frames:
        frames.append(next_frame)
        next_frame += round(rng.uniform(0.55, 1.55) * interval * fps)
    return duration_frames, marker_frames, frames


def write_repeat(stream, unit, count):
    """Write a repeated PCM sample or video frame in bounded chunks."""
    chunk_size = 65536
    chunk = unit * min(chunk_size, count)
    while count >= chunk_size:
        stream.write(chunk)
        count -= chunk_size
    if count:
        stream.write(chunk[: count * len(unit)])


def write_track(stream, frames, duration_frames, marker_frames, units_per_frame, background, marker):
    """Write a raw track with aligned runs of background and marker data."""
    next_frame = 0
    for frame in frames:
        write_repeat(stream, background, (frame - next_frame) * units_per_frame)
        stream.write(marker)
        next_frame = frame + marker_frames
    write_repeat(stream, background, (duration_frames - next_frame) * units_per_frame)


def generate(args):
    """Write the reference MP4 and the matching JSON event manifest."""
    output = args.output
    manifest = args.manifest or output.with_suffix(".events.json")
    if output.suffix.lower() != ".mp4" or manifest.resolve() == output.resolve():
        raise SyncError("Choose an .mp4 output and a separate manifest path.")
    for path in (output, manifest):
        if path.exists():
            raise SyncError(f"Output already exists: {path}")
    if args.width < 32 or args.height < 32 or args.width % 2 or args.height % 2:
        raise SyncError("The reference dimensions must both be even and at least 32 pixels.")
    if not 10 <= args.fps <= 120 or SOURCE_SAMPLE_RATE % args.fps:
        raise SyncError("Use an integer fps from 10 to 120 that divides 48000 (e.g. 25, 30, 60).")
    if not math.isfinite(args.duration) or not 0 < args.duration <= 14400:
        raise SyncError("The reference duration must be between 0 and 14400 seconds.")
    if not math.isfinite(args.interval) or args.interval < 1:
        raise SyncError("The nominal marker interval must be at least one second.")
    duration_frames, marker_frames, frames = make_schedule(args.duration, args.fps, args.interval, args.seed)
    if not 5 <= len(frames) <= 400:
        raise SyncError(f"The reference would have {len(frames)} markers. Adjust --interval or --duration for 5 to 400.")

    samples_per_frame = SOURCE_SAMPLE_RATE // args.fps
    tone_period = SOURCE_SAMPLE_RATE // TONE_HZ
    tone = b"".join(struct.pack("<h", round(16000 * math.sin(2 * math.pi * sample / tone_period))) for sample in range(tone_period))
    marker_samples = marker_frames * samples_per_frame
    marker_audio = (tone * math.ceil(marker_samples / tone_period))[: 2 * marker_samples]
    event_times = [frame / args.fps for frame in frames]

    with tempfile.TemporaryDirectory(dir=output.parent) as tmp_dir:
        temporary_media = Path(tmp_dir) / "reference.mp4"
        raw_video = Path(tmp_dir) / "flashes.yuv"
        # A 2x2 limited-range YUV420 frame has four luma samples and neutral chroma.
        # Scaling these flat frames keeps the input under 3 MB even at 120 fps for an hour.
        dark_frame = b"\x20" * 4 + b"\x80\x80"
        white_frame = b"\xeb" * 4 + b"\x80\x80"
        with raw_video.open("wb") as stream:
            write_track(stream, frames, duration_frames, marker_frames, 1, dark_frame, white_frame * marker_frames)
        command = [
            args.ffmpeg, "-hide_banner", "-nostdin", "-loglevel", "error",
            "-f", "rawvideo", "-pixel_format", "yuv420p", "-video_size", "2x2", "-framerate", str(args.fps), "-i", str(raw_video),
            "-f", "s16le", "-ar", str(SOURCE_SAMPLE_RATE), "-ac", "1", "-i", "pipe:0",
            "-vf", f"scale={args.width}:{args.height}:flags=neighbor",
            "-c:v", "libx264", "-preset", "ultrafast", "-pix_fmt", "yuv420p",
            "-c:a", "aac", "-b:a", "96k", "-movflags", "+faststart", str(temporary_media),
        ]
        with subprocess.Popen(command, stdin=subprocess.PIPE) as ffmpeg:
            with ffmpeg.stdin as stream:
                write_track(stream, frames, duration_frames, marker_frames, samples_per_frame, b"\0\0", marker_audio)
            if ffmpeg.wait():
                raise SyncError("FFmpeg could not encode the reference.")
        manifest.write_text(json.dumps({
            "version": SCHEMA_VERSION,
            "fps": args.fps,
            "duration_s": duration_frames / args.fps,
            "marker_duration_s": marker_frames / args.fps,
            "tone_hz": TONE_HZ,
            "events_s": event_times,
        }, indent=2) + "\n", encoding="utf-8")
        temporary_media.rename(output)
    print(f"Wrote {output} and {manifest} ({len(frames)} flash/tone markers).")


def ffmpeg_lines(command, from_stderr=False):
    """Stream one FFmpeg descriptor and retain a short error context."""
    recent = deque(maxlen=8)
    with subprocess.Popen(
        command, stdout=subprocess.DEVNULL if from_stderr else subprocess.PIPE,
        stderr=subprocess.PIPE if from_stderr else None, text=True, encoding="utf-8", errors="replace",
    ) as process:
        stream = process.stderr if from_stderr else process.stdout
        with stream:
            for line in stream:
                recent.append(line.strip())
                yield line
        if process.wait():
            context = " ".join(recent) if from_stderr else "See FFmpeg's error output above."
            raise SyncError(f"FFmpeg could not decode the recording. {context}")


def video_samples(command, threshold):
    """Yield the original presentation time and brightness test for each frame."""
    timebase = None
    for line in ffmpeg_lines(command, from_stderr=True):
        if "showinfo" not in line:
            continue
        config = re.search(r"config in time_base: (\d+)/(\d+)", line)
        if config:
            numerator, denominator = map(int, config.groups())
            timebase = numerator / denominator
        frame = re.search(r"\bpts:\s*(-?\d+)\s.*\bmean:\[\s*(\d+)\]", line)
        if frame and timebase is not None:
            pts, brightness = map(int, frame.groups())
            yield pts * timebase, brightness >= threshold


def audio_samples(command, threshold):
    """Yield signal level tests using exact 10 ms window presentation times."""
    pts = None
    for line in ffmpeg_lines(command):
        timestamp = re.search(r"\bpts:\s*(-?\d+)\s", line)
        if timestamp:
            pts = int(timestamp[1])
        elif line.startswith("lavfi.astats.Overall.RMS_level=") and pts is not None:
            level = float(line.strip().split("=", 1)[1])
            yield pts / ANALYSIS_SAMPLE_RATE, level >= threshold
            pts = None


def detect_markers(samples, track):
    """Find sustained onsets with an observed quiet or dark leading edge."""
    markers = []
    first_pts = previous_pts = start = None
    for pts, active in samples:
        if first_pts is None:
            first_pts = pts
        if previous_pts is not None and pts < previous_pts:
            raise SyncError(f"The decoded {track} timestamps go backwards.")
        if active:
            if previous_pts is not None and not previous_active:
                start = pts
            if start is not None and pts - start >= MIN_MARKER_S - 1e-9:
                markers.append(start)
                start = None
        else:
            start = None
        previous_pts, previous_active = pts, active
    if first_pts is None:
        raise SyncError(f"No timestamped {track} data was decoded.")
    return first_pts, markers


def fit_line(points):
    """Return the intercept and slope of a least-squares line."""
    x_mean = sum(x for x, _ in points) / len(points)
    y_mean = sum(y for _, y in points) / len(points)
    slope = sum((x - x_mean) * (y - y_mean) for x, y in points) / sum((x - x_mean) ** 2 for x, _ in points)
    return y_mean - slope * x_mean, slope


def nearest_markers(reference, observed, intercept, rate):
    """Find one-to-one reference identities within the timing tolerance."""
    matches = {}
    last_reference_index = -1
    for index, pts in enumerate(observed):
        time = (pts - intercept) / rate
        closest = bisect.bisect_left(reference, time, lo=last_reference_index + 1)
        candidates = [pos for pos in (closest - 1, closest) if last_reference_index < pos < len(reference)]
        if candidates:
            match = min(candidates, key=lambda pos: abs(reference[pos] - time))
            if abs(intercept + rate * reference[match] - pts) <= MATCH_TOLERANCE_S:
                matches[index] = match
                last_reference_index = match
    return matches


def alignment_candidates(reference, observed):
    """Seed clock fits from pairs near the first and last observed markers."""
    # Consider several edge markers so a stray flash or beep can be skipped.
    edge_count = min(4, len(observed) // 2)
    for left in range(edge_count):
        for right in range(len(observed) - edge_count, len(observed)):
            if observed[right] - observed[left] < (observed[-1] - observed[0]) / 2:
                continue
            elapsed = observed[right] - observed[left]
            min_span = (elapsed - 2 * MATCH_TOLERANCE_S) / (1 + MAX_CLOCK_ERROR)
            max_span = (elapsed + 2 * MATCH_TOLERANCE_S) / (1 - MAX_CLOCK_ERROR)
            for i, start in enumerate(reference):
                first = bisect.bisect_left(reference, start + min_span, lo=i + 1)
                last = bisect.bisect_right(reference, start + max_span, lo=first)
                for end in reference[first:last]:
                    rate = elapsed / (end - start)
                    yield observed[left] - rate * start, rate


def align_track(reference, observed, track, min_events):
    """Identify each observed marker or fail when competing alignments fit."""
    if len(observed) < min_events:
        raise SyncError(f"Insufficient {track} markers: detected {len(observed)}, need at least {min_events}.")
    required = max(min_events, math.ceil(len(observed) * 0.60))
    candidates = {}
    examined = set()
    for intercept, rate in alignment_candidates(reference, observed):
        matches = nearest_markers(reference, observed, intercept, rate)
        signature = tuple(matches.items())
        if len(matches) < 3 or signature in examined:
            continue
        examined.add(signature)
        intercept, rate = fit_line([(reference[ref], observed[obs]) for obs, ref in matches.items()])
        if abs(rate - 1) > MAX_CLOCK_ERROR:
            continue
        matches = nearest_markers(reference, observed, intercept, rate)
        if len(matches) >= required:
            candidates[tuple(matches.items())] = matches
    if not candidates:
        raise SyncError(f"No reliable {track} alignment for {len(observed)} detected markers. Check the manifest and recording.")

    ordered = sorted(candidates.values(), key=len, reverse=True)
    best = ordered[0]
    for alternative in ordered[1:]:
        if len(alternative) + max(1, len(best) // 10) < len(best):
            break
        common = best.keys() & alternative.keys()
        if not common or any(best[index] != alternative[index] for index in common):
            raise SyncError(f"Ambiguous {track} event alignment. Use a longer recording of the irregular reference.")
    return {ref: observed[obs] for obs, ref in best.items()}


def measure(reference, video, audio, min_events, min_span, max_jitter_ms):
    """Estimate audio minus video over shared, identified reference events."""
    video_matches = align_track(reference, video, "video", min_events)
    audio_matches = align_track(reference, audio, "audio", min_events)
    shared = sorted(video_matches.keys() & audio_matches.keys())
    if len(shared) < min_events:
        raise SyncError(f"Insufficient shared A/V markers: matched {len(shared)}, need at least {min_events}.")
    first_video = video_matches[shared[0]]
    points = [(video_matches[key] - first_video, audio_matches[key] - video_matches[key]) for key in shared]
    span = points[-1][0]
    if span < min_span:
        raise SyncError(f"Insufficient span: shared A/V markers cover {span:.2f}s, need at least {min_span:g}s.")
    offset, drift = fit_line(points)
    residuals = [(offset + drift * elapsed - delta) * 1000 for elapsed, delta in points]
    peak_jitter = max(map(abs, residuals))
    if peak_jitter > max_jitter_ms:
        raise SyncError(f"Shared events deviate from a linear drift by up to {peak_jitter:.1f} ms (limit {max_jitter_ms:g} ms).")
    return {
        "offset_at_first_marker_ms": offset * 1000,
        "offset_at_last_marker_ms": (offset + drift * span) * 1000,
        "drift_ms_per_minute": drift * 60000,
        "span_s": span,
        "first_shared_video_pts_s": first_video,
        "rms_residual_ms": math.sqrt(sum(residual * residual for residual in residuals) / len(residuals)),
        "max_residual_ms": peak_jitter,
        "shared_events": len(shared),
        "reference_events_in_shared_span": shared[-1] - shared[0] + 1,
        "video_detected_events": len(video),
        "audio_detected_events": len(audio),
        "video_matched_events": len(video_matches),
        "audio_matched_events": len(audio_matches),
        "events": [
            {"reference_s": reference[key], "video_pts_s": video_matches[key], "audio_pts_s": audio_matches[key]}
            for key in shared
        ],
    }


def load_manifest(path):
    """Read the generated event grid and validate marker spacing."""
    data = json.loads(path.read_text(encoding="utf-8"))
    if not isinstance(data, dict) or data.get("version") != SCHEMA_VERSION or data.get("tone_hz") != TONE_HZ:
        raise SyncError("Unsupported event manifest. Generate it with this tool.")
    events = data.get("events_s")
    if not isinstance(events, list) or not 5 <= len(events) <= 400 or any(
        not isinstance(t, (int, float)) or not math.isfinite(t) or t < 0 for t in events
    ) or any(b - a <= 2 * MATCH_TOLERANCE_S for a, b in zip(events, events[1:])):
        raise SyncError("Invalid event manifest: marker times must be finite, ordered, and more than 0.5s apart.")
    return events


def analyze(args):
    """Decode the selected tracks on their common media timeline."""
    if args.min_events < 5 or args.video_track < 0 or args.audio_track < 0:
        raise SyncError("Use at least five shared events and zero-based, nonnegative track indices.")
    if not math.isfinite(args.min_span) or args.min_span <= 0:
        raise SyncError("--min-span must be a positive number of seconds.")
    if not math.isfinite(args.max_jitter_ms) or args.max_jitter_ms <= 0:
        raise SyncError("--max-jitter-ms must be positive.")
    if not 0 < args.video_threshold <= 255 or not -100 < args.audio_threshold < 0:
        raise SyncError("Use a video threshold from 1 to 255 and an audio threshold between -100 and 0 dBFS.")
    reference = load_manifest(args.manifest)
    if len(reference) < args.min_events or reference[-1] - reference[0] < args.min_span:
        raise SyncError("The manifest itself has insufficient marker count or span for the requested thresholds.")

    probe = subprocess.run([
        args.ffprobe, "-v", "error", "-show_entries", "stream=codec_type", "-of", "json", str(args.recording),
    ], capture_output=True, text=True, encoding="utf-8", errors="replace", check=True)
    track_types = [stream["codec_type"] for stream in json.loads(probe.stdout)["streams"]]
    if args.video_track >= track_types.count("video") or args.audio_track >= track_types.count("audio"):
        raise SyncError("The requested video or audio track is missing from the recording.")

    source = [args.ffmpeg, "-hide_banner", "-nostdin", "-nostats", "-copyts"]
    sink = ["-f", "null", "-"]
    video_command = source + [
        "-loglevel", "info", "-i", str(args.recording), "-map", f"0:v:{args.video_track}", "-an", "-sn", "-dn",
        "-vf", "crop=iw/2:ih/2,scale=16:16:flags=fast_bilinear,format=gray,showinfo", "-fps_mode", "passthrough",
    ] + sink
    audio_filter = (
        f"aresample={ANALYSIS_SAMPLE_RATE},aformat=channel_layouts=mono,bandpass=f={TONE_HZ}:t=h:w=160,"
        f"asetnsamples=n={round(ANALYSIS_SAMPLE_RATE * AUDIO_WINDOW_S)}:p=0,asettb=1/{ANALYSIS_SAMPLE_RATE},"
        "astats=metadata=1:reset=1:measure_perchannel=none:measure_overall=RMS_level,"
        "ametadata=mode=print:key=lavfi.astats.Overall.RMS_level:file=-"
    )
    audio_command = source + [
        "-loglevel", "error", "-i", str(args.recording), "-map", f"0:a:{args.audio_track}", "-vn", "-sn", "-dn",
        "-af", audio_filter,
    ] + sink
    first_video, video = detect_markers(video_samples(video_command, args.video_threshold), "video")
    first_audio, audio = detect_markers(audio_samples(audio_command, args.audio_threshold), "audio")
    result = measure(reference, video, audio, args.min_events, args.min_span, args.max_jitter_ms)
    result.update(video_first_pts_s=first_video, audio_first_pts_s=first_audio)
    if args.json:
        print(json.dumps(result, indent=2))
    else:
        print("Positive offset means audio is later than video.")
        print(f"Offset at first shared marker: {result['offset_at_first_marker_ms']:+.1f} ms")
        print(f"Offset at last shared marker:  {result['offset_at_last_marker_ms']:+.1f} ms")
        print(f"Drift: {result['drift_ms_per_minute']:+.2f} ms/min")
        print(f"Shared markers: {result['shared_events']}/{result['reference_events_in_shared_span']} over {result['span_s']:.2f} s")
        print(f"Fit residual: {result['rms_residual_ms']:.1f} ms RMS, {result['max_residual_ms']:.1f} ms peak")
        print(f"First decoded PTS: video {first_video:.6f} s, audio {first_audio:.6f} s")


def main():
    """Run the requested command and provide one error on unsuccessful evidence."""
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--ffmpeg", default="ffmpeg", help="path to FFmpeg (default: on PATH)")
    parser.add_argument("--ffprobe", default="ffprobe", help="path to ffprobe (default: on PATH)")
    commands = parser.add_subparsers(dest="command", required=True)

    create = commands.add_parser("generate", help="create an MP4 and event manifest")
    create.add_argument("output", type=Path, help="output MP4 path")
    create.add_argument("--manifest", type=Path, help="event JSON output (default: next to the MP4)")
    create.add_argument("--duration", type=float, default=3600, help="duration in seconds (default: 3600)")
    create.add_argument("--interval", type=float, default=30, help="nominal event spacing in seconds (default: 30)")
    create.add_argument("--fps", type=int, default=30, help="reference frame rate (default: 30)")
    create.add_argument("--width", type=int, default=1280, help="reference width (default: 1280)")
    create.add_argument("--height", type=int, default=720, help="reference height (default: 720)")
    create.add_argument("--seed", type=int, default=4270, help="event sequence seed (default: 4270)")
    create.set_defaults(run=generate)

    inspect = commands.add_parser("analyze", help="measure recorded audio minus video")
    inspect.add_argument("recording", type=Path, help="client recording with the flash and tone tracks")
    inspect.add_argument("manifest", type=Path, help="event JSON from the reference generator")
    inspect.add_argument("--video-track", type=int, default=0, help="zero-based video track (default: 0)")
    inspect.add_argument("--audio-track", type=int, default=0, help="zero-based audio track (default: 0)")
    inspect.add_argument("--min-events", type=int, default=5, help="required shared events (default: 5)")
    inspect.add_argument("--min-span", type=float, default=60, help="required shared marker span in seconds (default: 60)")
    inspect.add_argument("--max-jitter-ms", type=float, default=120, help="peak residual allowed in the linear fit (default: 120)")
    inspect.add_argument("--video-threshold", type=int, default=180, help="flash threshold in the central half of the frame (default: 180/255)")
    inspect.add_argument("--audio-threshold", type=float, default=-32, help="tone RMS threshold after a 1 kHz bandpass in dBFS (default: -32)")
    inspect.add_argument("--json", action="store_true", help="return results and matched timestamps as JSON")
    inspect.set_defaults(run=analyze)

    args = parser.parse_args()
    try:
        args.run(args)
    except subprocess.CalledProcessError as error:
        parser.exit(2, f"A/V sync: {error.stderr.strip() or error}\n")
    except (OSError, ValueError, SyncError) as error:
        parser.exit(2, f"A/V sync: {error}\n")


if __name__ == "__main__":
    main()
