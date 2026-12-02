"""生成基准测试用的视频片段到 samples/（不进 git）。

用 FFmpeg 包里的 ffmpeg.exe（third_party/ 下，首次 ./build.sh 时下载）：
测试图案 testsrc2 + 正弦波音频，覆盖短 / 长 GOP、B 帧、4K60 HEVC 10bit、AV1、VP9、无音轨。
硬件编码器按显卡选（AMD amf / NVIDIA nvenc / Intel qsv），都不可用时退到软件编码或跳过。

    python tools/gen_samples.py            # 生成缺少的
    python tools/gen_samples.py --force    # 全部重新生成
"""

import glob
import os
import subprocess
import sys

ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
OUT = os.path.join(ROOT, "samples")


def ffmpeg_exe():
    hits = glob.glob(os.path.join(ROOT, "third_party", "ffmpeg-*", "bin", "ffmpeg.exe"))
    if not hits:
        sys.exit("third_party/ffmpeg-*/bin/ffmpeg.exe not found; run ./build.sh first")
    return hits[0]


FF = ffmpeg_exe()


def encoders():
    out = subprocess.run([FF, "-hide_banner", "-encoders"], capture_output=True, text=True).stdout
    return {line.split()[1] for line in out.splitlines() if line.startswith(" V") or line.startswith(" A")}


def works(enc, extra=()):
    """硬件编码器出现在列表里不代表这台机器能用，试编 5 帧。"""
    cmd = [FF, "-hide_banner", "-loglevel", "error", "-f", "lavfi", "-i", "testsrc2=s=1280x720:r=30:d=0.2",
           *extra, "-c:v", enc, "-f", "null", "-"]
    return subprocess.run(cmd, capture_output=True).returncode == 0


def pick(cands, extra=()):
    have = encoders()
    for c in cands:
        if c in have and works(c, extra):
            return c
    return None


def video_src(w, h, fps, sec):
    return ["-f", "lavfi", "-i", f"testsrc2=s={w}x{h}:r={fps}:d={sec}"]


def audio_src(sec):
    return ["-f", "lavfi", "-i", f"sine=frequency=440:beep_factor=4:sample_rate=48000:d={sec}"]


def gop_args(enc, gop, bframes):
    a = ["-g", str(gop)]
    if enc.endswith("_amf"):
        a += ["-bf", str(bframes)] if enc.startswith("h264") else []
        a += ["-rc", "cqp", "-qp_i", "24", "-qp_p", "26"] + (["-qp_b", "28"] if enc.startswith("h264") else [])
    elif enc.endswith("_nvenc"):
        a += ["-bf", str(bframes), "-preset", "p4"]
    elif enc.endswith("_qsv"):
        a += ["-bf", str(bframes)]
    elif enc == "libopenh264":
        a += ["-b:v", "8M"]
    elif enc == "libsvtav1":
        a += ["-preset", "10", "-crf", "35"]
    elif enc == "libvpx-vp9":
        a += ["-deadline", "realtime", "-cpu-used", "8", "-b:v", "4M", "-row-mt", "1"]
    return a


def make(name, w, h, fps, sec, venc, gop, bframes=0, audio="aac", tenbit=False, force=False):
    path = os.path.join(OUT, name)
    if os.path.exists(path) and not force:
        print(f"  exists  {name}")
        return
    if not venc:
        print(f"  SKIP    {name}: no usable encoder")
        return
    cmd = [FF, "-hide_banner", "-loglevel", "error", "-y", *video_src(w, h, fps, sec)]
    if audio:
        cmd += audio_src(sec)
    if tenbit:
        cmd += ["-pix_fmt", "p010le", "-profile:v", "main10"]
    else:
        cmd += ["-pix_fmt", "nv12" if not venc.startswith("lib") else "yuv420p"]
    cmd += ["-c:v", venc, *gop_args(venc, gop, bframes)]
    if audio:
        cmd += ["-c:a", audio, "-b:a", "128k"]
    else:
        cmd += ["-an"]
    if name.endswith(".mp4"):
        cmd += ["-movflags", "+faststart"]
    cmd += [path]
    print(f"  encode  {name} ({venc}) ...", flush=True)
    r = subprocess.run(cmd)
    if r.returncode != 0:
        print(f"  FAILED  {name}")
        if os.path.exists(path):
            os.remove(path)


def main():
    force = "--force" in sys.argv
    os.makedirs(OUT, exist_ok=True)
    h264_b = pick(["h264_amf", "h264_nvenc", "h264_qsv"])  # 带 B 帧的 H.264 需要硬件编码器
    h264 = h264_b or pick(["libopenh264"])
    hevc10 = pick(["hevc_amf", "hevc_nvenc", "hevc_qsv"], ["-pix_fmt", "p010le", "-profile:v", "main10"])
    av1 = pick(["av1_amf", "av1_nvenc", "av1_qsv", "libsvtav1"])
    vp9 = pick(["libvpx-vp9"])
    print(f"encoders: h264={h264} hevc10={hevc10} av1={av1} vp9={vp9}")

    make("h264_1080p30_gop1s.mp4", 1920, 1080, 30, 120, h264, gop=30, bframes=0, force=force)
    make("h264_1080p30_gop10s.mp4", 1920, 1080, 30, 120, h264, gop=300, bframes=0, force=force)
    make("h264_1080p30_bframes.mp4", 1920, 1080, 30, 120, h264_b, gop=60, bframes=2, force=force)
    make("h264_720p30_noaudio.mp4", 1280, 720, 30, 60, h264, gop=60, audio=None, force=force)
    make("hevc10_2160p60.mp4", 3840, 2160, 60, 60, hevc10, gop=120, tenbit=True, force=force)
    make("av1_1080p30.mp4", 1920, 1080, 30, 60, av1, gop=60, force=force)
    make("vp9_1080p30.webm", 1920, 1080, 30, 30, vp9, gop=60, audio="libopus", force=force)


if __name__ == "__main__":
    main()
