"""Decode benchmark outputs and compare each frame with its rendered identity and source clock."""
import argparse
from fractions import Fraction
import json
import math
from pathlib import Path
import shutil
import subprocess
import sys
import wave

sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "host"))
import uecap_agent as host


def run(*args):
    return subprocess.check_output([str(arg) for arg in args], timeout=240, creationflags=subprocess.CREATE_NO_WINDOW)


def frame_hashes(path):
    rows = run("ffmpeg", "-v", "error", "-i", path, "-map", "0:v:0", "-fps_mode",
               "passthrough", "-enc_time_base", "demux", "-f", "framemd5", "-").decode("ascii").splitlines()
    return [row.split(",")[-1].strip() for row in rows if row and not row.startswith("#")]


def pixels(path, vf):
    return run("ffmpeg", "-v", "error", "-i", path, "-vf", vf, "-fps_mode", "passthrough",
               "-enc_time_base", "demux", "-f", "rawvideo", "-")


def video(path, pattern, count, timing):
    hashes = frame_hashes(path)
    assert len(hashes) == len(set(hashes)) == count, (path.name, len(hashes), len(set(hashes)), count)
    samples = []
    color_errors = []
    if pattern in ("marker", "pq_to_sdr", "locked_pq", "skip"):
        raw = pixels(path, "crop=iw:ih/8:0:0,scale=8:1:flags=area,format=gray")
        samples = [sum((v >= 128) << b for b, v in enumerate(raw[i:i+8])) for i in range(0, len(raw), 8)]
        first = 3 if pattern == "skip" else 0
        assert samples == list(range(first, first + count)), (path.name, "decoded frame identities", samples)
        if pattern == "pq_to_sdr":
            # The bright source has PQ code 0.82 (~1850 nits). ACES at 200 nit paper white
            # produces a near-white SDR sample. Simply dropping the low bits gives ~209.
            assert all(v >= 248 for v in raw if v >= 128), list(raw)
            rgb = pixels(path, "crop=8:8:iw-10:ih-10,scale=1:1:flags=area,format=rgb24")
            def pq(code):
                x = code ** (1 / 78.84375)
                return 10000 * (max(0, x - .8359375) / (18.8515625 - 18.6875*x)) ** (1 / .1593017578125) / 200
            def sdr(value):
                x = max(0, value)
                x = min(1, x*(2.51*x+.03)/(x*(2.43*x+.59)+.14))
                return 255 * (4.5*x if x < .018 else 1.099*x**.45 - .099)
            for i in range(count):
                phase = i/count
                r, g, b = (pq(v) for v in (.15+.75*phase, .5+.25*math.sin(phase*6.28318), .85-.65*phase))
                expected_rgb = [sdr(1.660491*r-.587641*g-.072850*b), sdr(-.124550*r+1.132900*g-.008349*b),
                                sdr(-.018151*r-.100579*g+1.118730*b)]
                error = max(abs(x-y) for x,y in zip(rgb[3*i:3*i+3], expected_rgb))
                color_errors.append(round(error, 3))
                assert error <= 7, (i, list(rgb[3*i:3*i+3]), expected_rgb, error)
        if pattern == "locked_pq":
            # After the switch, sRGB .82 at 200 nit paper white maps to ~0.53 PQ.
            upper = raw[8*(count//2):]
            assert all(128 <= v <= 145 for v in upper if v >= 128), list(upper)
    elif pattern == "ramp":
        raw = pixels(path, "crop=8:8,scale=1:1:flags=area,format=rgb24")
        samples = [list(raw[i:i+3]) for i in range(0, len(raw), 3)]
        for i, (r, g, b) in enumerate(samples):
            t = i / count
            assert max(abs(r - 255*(.1+.85*t)), abs(g - 255*.35), abs(b - 255*.9*(1-t))) < 5, (i, samples[i])
            if i:
                assert r > samples[i-1][0] and b < samples[i-1][2], (i, samples[i-1:i+1])

    stream = json.loads(run("ffprobe", "-v", "error", "-select_streams", "v:0", "-show_entries",
                            "stream=codec_name,width,height,pix_fmt,color_range,color_space,color_transfer,color_primaries,r_frame_rate",
                            "-of", "json", path))["streams"][0]
    cfr_fps = Fraction(stream.pop("r_frame_rate", "60/1"))
    pts, duration, tick = host._video_timeline("ffprobe", path)
    assert len(pts) == count
    if timing == "vfr":
        qpc = [int(x) for x in Path(str(path) + ".qpc.txt").read_text().splitlines()]
        assert len(qpc) == count
        expected = [Fraction(q-qpc[0], 1000000) for q in qpc]
    else:
        expected = [Fraction(i, 1) / cfr_fps for i in range(count)]
    errors = [abs(a-b)*1000000 for a, b in zip(pts, expected)]
    # Media SDK / oneVPL returns frame timestamps in 90 kHz ticks. Its nearest tick
    # differs from the input QPC by at most 1/180000 s, plus MP4 rounding to microseconds.
    tolerance = Fraction(1000000, 180000) + Fraction(1, 2) if path.stem == "test13_qsv_vfr" else (
        Fraction(1) if timing == "vfr" else tick * 1000000)
    assert max(errors) <= tolerance, (path.name, float(max(errors)), [float(t) for t in pts[:8]])
    if timing == "vfr" and path.suffix.lower() == ".mp4":
        pkt_info = json.loads(run("ffprobe", "-v", "error", "-select_streams", "v:0",
                                  "-show_entries", "packet=duration", "-of", "json", path)).get("packets") or []
        last_dur = int(pkt_info[-1].get("duration") or 0) if pkt_info else 0
        assert last_dur > 1, (path.name, "degenerate_vfr_last_packet_duration", last_dur)
    if "p010" in path.stem:
        assert "10" in stream["pix_fmt"] and stream["color_transfer"] == "smpte2084", stream
    result = dict(file=path.name, frames=count, unique=len(set(hashes)), **stream,
                  time_base=str(tick), duration_s=float(duration), frame_md5=hashes,
                  decoded_samples=samples, tone_map_rgb_error_codes=color_errors, pts_us=[float(t*1000000) for t in pts],
                  expected_pts_us=[float(t*1000000) for t in expected], max_pts_error_us=float(max(errors)), pts_limit_us=float(tolerance))
    path.with_suffix(".verification.json").write_text(json.dumps(result, indent=2), encoding="utf-8")
    print(f"{path.name}: {count} decoded, {result['unique']} unique, maximum PTS error {float(max(errors)):.3f} us", flush=True)


def short_audio(source):
    before, duration, _ = host._video_timeline("ffprobe", source)
    expected_hashes = frame_hashes(source)
    assert duration > Fraction(1, 4)

    # 1. Full-coverage WAV aligned at negative (-15ms) and positive (+20ms) QPC offsets MUST mux cleanly!
    full_samples = round(duration * 48000)
    full_audio = source.parent / "full_48k.wav"
    with wave.open(str(full_audio), "wb") as wav:
        wav.setparams((1, 2, 48000, 0, "NONE", "not compressed"))
        wav.writeframes(b"\x00\x10" * full_samples)
    for offset in (-15000, 20000):
        dest = source.with_name(f"short_wav_{offset}.mp4")
        shutil.copyfile(source, dest)
        assert host.mux_qpc_aligned_audio(str(dest), dict(output_path=str(full_audio), frames_written=full_samples,
                                                         start_qpc_us=1000000+offset), 1000000), dest
        after, out_duration, _ = host._video_timeline("ffprobe", dest)
        assert after == before and duration == out_duration and frame_hashes(dest) == expected_hashes
        audio_seconds = Fraction(run("ffprobe", "-v", "error", "-select_streams", "a:0", "-show_entries",
                                "stream=duration", "-of", "csv=p=0", dest).decode().strip())
        assert abs(audio_seconds-duration) <= Fraction(1024, 48000)
        result = dict(source=source.name, offset_us=offset, wav_samples=full_samples, audio_s=float(audio_seconds),
                      video_duration_s=float(duration), frames_before=len(before), frames_after=len(after),
                      frame_md5=expected_hashes, pts_us=[float(t*1000000) for t in after], max_pts_error_us=0)
        dest.with_suffix(".verification.json").write_text(json.dumps(result, indent=2), encoding="utf-8")
        print(f"{dest.name}: {len(after)}/{len(before)} frames, identical timestamps and decoded pixels")

    # 2. Truncated WAV (50 ms against >1 s video) MUST be rejected rather than silently padded with `apad` silence!
    trunc_audio = source.parent / "short_48k.wav"
    with wave.open(str(trunc_audio), "wb") as wav:
        wav.setparams((1, 2, 48000, 0, "NONE", "not compressed"))
        wav.writeframes(b"\x00\x10" * 2400)
    trunc_dest = source.with_name("truncated_wav_rejected.mp4")
    shutil.copyfile(source, trunc_dest)
    assert not host.mux_qpc_aligned_audio(str(trunc_dest), dict(output_path=str(trunc_audio), frames_written=2400,
                                                                start_qpc_us=1000000), 1000000), (
        "Truncated 50ms audio was falsely muxed with silence padding!"
    )
    assert frame_hashes(trunc_dest) == expected_hashes, "Rejected truncated mux altered destination MP4!"
    trunc_dest.unlink(missing_ok=True)
    print(f"truncated_audio_rejected: 2400-sample WAV rejected against {float(duration):.3f}s video")


if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    modes = parser.add_subparsers(dest="mode", required=True)
    v = modes.add_parser("video")
    v.add_argument("file", type=Path)
    v.add_argument("pattern", choices=["marker", "ramp", "unique", "pq_to_sdr", "locked_pq", "skip"])
    v.add_argument("count", type=int)
    v.add_argument("timing", choices=["cfr", "vfr"])
    modes.add_parser("audio").add_argument("file", type=Path)
    args = parser.parse_args()
    if args.mode == "video":
        video(args.file, args.pattern, args.count, args.timing)
    else:
        short_audio(args.file)
