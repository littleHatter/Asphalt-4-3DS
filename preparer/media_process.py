import subprocess


def run_ffmpeg(command):
    result = subprocess.run(
        command, stdin=subprocess.DEVNULL, stdout=subprocess.DEVNULL,
        stderr=subprocess.PIPE, text=True, encoding="utf-8", errors="replace",
        creationflags=getattr(subprocess, "CREATE_NO_WINDOW", 0),
    )
    if result.returncode:
        detail = result.stderr.strip() or f"Exit code {result.returncode}"
        raise ValueError(f"FFmpeg conversion failed: {detail}")
