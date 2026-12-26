#!/usr/bin/env python3
"""Generate the six local A/V test assets consumed by EMSS and ESPlus.

Requires FFmpeg/FFprobe on PATH. The source MP4 is never modified. All
intermediates live in a temporary directory outside res/ and are removed.
"""
from __future__ import annotations

import argparse
import json
import os
import re
import shutil
import subprocess
import sys
import tempfile
from decimal import Decimal, ROUND_HALF_UP
from fractions import Fraction
from pathlib import Path
from typing import Any

ROOT = Path(__file__).resolve().parents[1]
DEFAULT_SOURCE = ROOT / "res" / "test_video" / "LFE-SBR.mp4"
RES_DIR = ROOT / "res"


def run(command: list[str], *, capture: bool = False) -> str:
    if capture:
        result = subprocess.run(command, check=True, text=True, stdout=subprocess.PIPE,
                                stderr=subprocess.PIPE, encoding="utf-8", errors="replace")
        return result.stdout
    subprocess.run(command, check=True)
    return ""


def probe_json(ffprobe: str, *args: str) -> dict[str, Any]:
    output = run([ffprobe, "-v", "error", *args, "-of", "json"], capture=True)
    try:
        return json.loads(output)
    except json.JSONDecodeError as exc:
        raise RuntimeError(f"FFprobe devolvió JSON inválido: {exc}") from exc


def parse_fraction(value: str | None, label: str) -> Fraction:
    if not value or value in {"0/0", "N/A"}:
        raise RuntimeError(f"No se pudo determinar {label} a partir del MP4")
    try:
        result = Fraction(value)
    except (ValueError, ZeroDivisionError) as exc:
        raise RuntimeError(f"Valor inválido para {label}: {value}") from exc
    if result <= 0:
        raise RuntimeError(f"Valor no positivo para {label}: {value}")
    return result


def ticks_to_us(value: Any, time_base: Fraction, label: str) -> int:
    if value is None or value == "N/A":
        raise RuntimeError(f"Falta {label} en un paquete de entrada")
    exact = Fraction(int(value)) * time_base * 1_000_000
    rounded = (Decimal(exact.numerator) / Decimal(exact.denominator)).to_integral_value(
        rounding=ROUND_HALF_UP)
    return int(rounded)


def parse_ffprobe_hex_dump(text: str) -> bytes:
    """Parse FFprobe's offset-prefixed hex dump, including a partial final byte."""
    chunks: list[str] = []
    for line in text.splitlines():
        match = re.match(r"^\s*[0-9a-fA-F]+:\s*(.*)$", line)
        if not match:
            continue
        # FFprobe separates the optional ASCII column with two spaces.
        hex_column = match.group(1).split("  ", 1)[0]
        compact = re.sub(r"\s+", "", hex_column)
        if not compact:
            continue
        if len(compact) % 2 or not re.fullmatch(r"[0-9a-fA-F]+", compact):
            raise RuntimeError("Volcado hexadecimal de FFprobe no válido")
        chunks.append(compact)
    if not chunks:
        raise RuntimeError("No se pudo interpretar la extradata hexadecimal de Opus")
    return bytes.fromhex("".join(chunks))


def ffprobe_extradata_hex(stream: dict[str, Any]) -> bytes:
    text = stream.get("extradata")
    if not text:
        raise RuntimeError("FFprobe no ha proporcionado extradata para la pista Opus")
    data = parse_ffprobe_hex_dump(text)
    if not data.startswith(b"OpusHead") or len(data) < 19:
        raise RuntimeError("La extradata de Opus no contiene un OpusHead válido")
    channels, mapping_family = data[9], data[18]
    expected_size = 19 if mapping_family == 0 else (
        21 + channels if mapping_family == 1 else -1)
    if expected_size < 0 or len(data) != expected_size:
        raise RuntimeError(
            f"OpusHead truncado o no compatible: {len(data)} bytes; "
            f"se esperaban {expected_size}")
    return data


def packet_side_data(packet: dict[str, Any]) -> list[dict[str, Any]]:
    return [{str(k): v for k, v in item.items()}
            for item in packet.get("side_data_list", [])]


def packet_valid_duration_us(coded_duration_us: int,
                             side_data: list[dict[str, Any]],
                             sample_rate: int, label: str) -> tuple[int, int]:
    """Return presentation duration and end-trim sample count for one packet."""
    discard_padding = sum(
        int(item.get("discard_padding", 0) or 0)
        for item in side_data
        if item.get("side_data_type") == "Skip Samples"
    )
    if discard_padding == 0:
        return coded_duration_us, 0
    if sample_rate <= 0 or coded_duration_us <= 0 or (
        discard_padding * 1_000_000 >= coded_duration_us * sample_rate
    ):
        raise RuntimeError(
            f"Recorte final no válido en {label}: "
            f"{discard_padding} muestras para {coded_duration_us} us")
    valid_duration = coded_duration_us - (
        discard_padding * 1_000_000 + sample_rate // 2
    ) // sample_rate
    if valid_duration <= 0:
        raise RuntimeError(f"Duración presentada no positiva en {label}")
    return valid_duration, discard_padding


def extract_copy_stream(ffmpeg: str, source: Path, stream_index: int,
                        destination: Path) -> None:
    run([ffmpeg, "-hide_banner", "-loglevel", "error", "-y", "-i", str(source),
         "-map", f"0:{stream_index}", "-c", "copy", "-f", "data", str(destination)])


def transcode_audio_asset(ffmpeg: str, source: Path, stream: dict[str, Any],
                         codec: str, destination: Path) -> None:
    """Create the required 48 kHz 5.1 test track from the source AAC track."""
    stream_index = int(stream["index"])
    encoder = "ac3" if codec == "ac3" else "libopus"
    command = [ffmpeg, "-hide_banner", "-loglevel", "error", "-y", "-i", str(source),
               "-map", f"0:{stream_index}", "-vn", "-sn", "-dn", "-ar", "48000",
               "-ac", "6", "-c:a", encoder]
    if codec == "ac3":
        # Vibeshine's default (high_quality_audio disabled) for AC-3 5.1.
        command += ["-b:a", "384k"]
    else:
        # ESPlus advertises direct submit without arbitrary-duration support;
        # Moonlight therefore negotiates 5 ms Opus packets on this route.
        # Leave bitrate unset so libopus uses its native multistream default.
        command += ["-mapping_family", "1", "-frame_duration", "5"]
    command += ["-f", "matroska", str(destination)]
    run(command)


def build_audio_asset(ffmpeg: str, ffprobe: str, source: Path, stream: dict[str, Any],
                      codec: str, temp_dir: Path, output_name: str) -> tuple[Path, dict[str, Any]]:
    stream_index = int(stream["index"])
    time_base = parse_fraction(stream.get("time_base"), f"time_base de {codec}")
    packet_info = probe_json(ffprobe, "-select_streams", str(stream_index),
                             "-show_packets", "-show_entries",
                             "packet=pts,dts,duration,size,flags,side_data_list", str(source))
    source_packets = packet_info.get("packets", [])
    if not source_packets:
        raise RuntimeError(f"La pista {codec} no contiene paquetes")

    payload = temp_dir / output_name
    extract_copy_stream(ffmpeg, source, stream_index, payload)
    media_size = payload.stat().st_size
    expected_size = sum(int(packet["size"]) for packet in source_packets)
    if media_size != expected_size:
        raise RuntimeError(
            f"La extracción {codec} no conserva los paquetes: FFprobe={expected_size} bytes, "
            f"salida={media_size} bytes")

    entries = []
    offset = 0
    for number, packet in enumerate(source_packets):
        size = int(packet["size"])
        if size <= 0:
            raise RuntimeError(f"Paquete {number} de {codec} con tamaño no válido")
        pts = ticks_to_us(packet.get("pts"), time_base, f"PTS {codec}[{number}]")
        dts = ticks_to_us(packet.get("dts"), time_base, f"DTS {codec}[{number}]")
        coded_duration = ticks_to_us(packet.get("duration"), time_base,
                                     f"duración {codec}[{number}]")
        side_data = packet_side_data(packet)
        sample_rate = int(stream.get("sample_rate", 0) or 0)
        duration, discard_padding = packet_valid_duration_us(
            coded_duration, side_data, sample_rate, f"{codec}[{number}]")
        entry = {"pos": offset, "size": size, "pts_us": pts, "dts_us": dts,
                 "duration_us": duration, "coded_duration_us": coded_duration,
                 "flags": packet.get("flags", "")}
        if discard_padding:
            entry["discard_padding_samples"] = discard_padding
        if side_data:
            entry["side_data"] = side_data
        entries.append(entry)
        offset += size

    index: dict[str, Any] = {
        "codec": codec,
        "time_unit": "microseconds",
        "media_size": media_size,
        "packet_count": len(entries),
        "source_stream_index": stream_index,
        "source_time_base": str(time_base),
        "sample_rate": int(stream.get("sample_rate", 0)),
        "channels": int(stream.get("channels", 0)),
        "bit_rate": int(stream.get("bit_rate", 0) or 0),
        "channel_layout": stream.get("channel_layout"),
        "initial_padding": int(stream.get("initial_padding", 0) or 0),
        "start_pts": stream.get("start_pts"),
        "packets": entries,
    }
    if codec == "opus":
        opus_head = ffprobe_extradata_hex(stream)
        index["codec_data_hex"] = opus_head.hex()
        index["codec_data_size"] = len(opus_head)
        if len(opus_head) >= 19:
            index["opus_head"] = {
                "version": opus_head[8],
                "channels": opus_head[9],
                "pre_skip": int.from_bytes(opus_head[10:12], "little"),
                "input_sample_rate": int.from_bytes(opus_head[12:16], "little"),
                "output_gain": int.from_bytes(opus_head[16:18], "little", signed=True),
                "mapping_family": opus_head[18],
            }
            if opus_head[18] != 0 and len(opus_head) >= 21 + opus_head[9]:
                index["opus_head"].update({
                    "stream_count": opus_head[19],
                    "coupled_count": opus_head[20],
                    "channel_mapping": list(opus_head[21:21 + opus_head[9]]),
                })
    return payload, index


def build_video_asset(ffmpeg: str, ffprobe: str, source: Path, stream: dict[str, Any],
                      temp_dir: Path) -> tuple[Path, dict[str, Any]]:
    stream_index = int(stream["index"])
    source_frames = probe_json(
        ffprobe, "-select_streams", str(stream_index), "-show_frames", "-show_entries",
        "frame=best_effort_timestamp,pkt_duration,key_frame", str(source)).get("frames", [])
    if not source_frames:
        raise RuntimeError("FFprobe no ha encontrado frames de vídeo")

    time_base = parse_fraction(stream.get("time_base"), "time_base del vídeo")
    frame_rate = parse_fraction(stream.get("avg_frame_rate") or stream.get("r_frame_rate"),
                                "cadencia media del vídeo")
    frame_rate_int = max(1, int((Decimal(frame_rate.numerator) /
                                Decimal(frame_rate.denominator)).to_integral_value(
                                    rounding=ROUND_HALF_UP)))
    raw_video = temp_dir / "LFE-SBR-video.h264"

    # No B-frames: output access-unit order is also DTS order. passthrough
    # preserves the source cadence; negate makes the test pattern black/white inverted.
    run([ffmpeg, "-hide_banner", "-loglevel", "error", "-y", "-i", str(source),
         "-map", f"0:{stream_index}", "-an", "-vf", "negate", "-fps_mode", "passthrough",
         "-c:v", "libx264", "-preset", "medium", "-crf", "18", "-pix_fmt", "yuv420p",
         "-bf", "0", "-g", str(frame_rate_int), "-keyint_min", str(frame_rate_int),
         "-sc_threshold", "0", "-x264-params", "repeat-headers=1:annexb=1",
         "-f", "h264", str(raw_video)])

    output_packets = probe_json(ffprobe, "-f", "h264", "-framerate", str(frame_rate),
                                "-show_packets", "-show_entries", "packet=size,flags",
                                str(raw_video)).get("packets", [])
    if len(output_packets) != len(source_frames):
        raise RuntimeError(
            f"El vídeo transformado contiene {len(output_packets)} paquetes, pero el original "
            f"tiene {len(source_frames)} frames; no se puede establecer una correspondencia 1:1")

    pts_values = [ticks_to_us(frame.get("best_effort_timestamp"), time_base,
                              f"timestamp del frame {i}")
                  for i, frame in enumerate(source_frames)]
    if any(pts_values[i] > pts_values[i + 1] for i in range(len(pts_values) - 1)):
        raise RuntimeError("La secuencia de frames decodificados no tiene PTS monótonos")

    default_duration = int((Decimal(1_000_000 * frame_rate.denominator) /
                            Decimal(frame_rate.numerator)).to_integral_value(
                                rounding=ROUND_HALF_UP))
    entries = []
    offset = 0
    for i, packet in enumerate(output_packets):
        size = int(packet["size"])
        if size <= 0:
            raise RuntimeError(f"Paquete H.264 {i} con tamaño no válido")
        if i + 1 < len(pts_values):
            duration = pts_values[i + 1] - pts_values[i]
        else:
            raw_duration = source_frames[i].get("pkt_duration")
            duration = (ticks_to_us(raw_duration, time_base, f"duración del frame {i}")
                        if raw_duration not in (None, "N/A", 0, "0") else default_duration)
        if duration <= 0:
            raise RuntimeError(f"Duración no válida en el frame de vídeo {i}")
        entries.append({"pos": offset, "size": size, "pts_us": pts_values[i],
                        "dts_us": pts_values[i], "duration_us": duration,
                        "flags": packet.get("flags", "")})
        offset += size

    media_size = raw_video.stat().st_size
    if offset != media_size:
        raise RuntimeError(f"Índice H.264 suma {offset} bytes, pero el fichero tiene {media_size}")
    index = {
        "codec": "h264", "time_unit": "microseconds", "media_size": media_size,
        "packet_count": len(entries), "source_stream_index": stream_index,
        "source_time_base": str(time_base), "width": int(stream["width"]),
        "height": int(stream["height"]), "frame_rate": str(frame_rate),
        "packets": entries,
    }
    return raw_video, index


def write_json(path: Path, value: dict[str, Any]) -> None:
    path.write_text(json.dumps(value, ensure_ascii=False, indent=2) + "\n", encoding="utf-8")


def validate_audio_stream(stream: dict[str, Any], codec: str) -> None:
    channels = int(stream.get("channels", 0))
    sample_rate = int(stream.get("sample_rate", 0))
    if channels != 6 or sample_rate != 48000:
        raise RuntimeError(
            f"La pista {codec} no es 5.1/48 kHz: {channels} canales, {sample_rate} Hz")


def main() -> int:
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument("--source", type=Path, default=DEFAULT_SOURCE,
                        help="MP4 de origen (por defecto res/test_video/LFE-SBR.mp4)")
    parser.add_argument("--ffmpeg", default=os.environ.get("FFMPEG", "ffmpeg"))
    parser.add_argument("--ffprobe", default=os.environ.get("FFPROBE", "ffprobe"))
    args = parser.parse_args()

    ffmpeg = shutil.which(args.ffmpeg)
    ffprobe = shutil.which(args.ffprobe)
    if not ffmpeg or not ffprobe:
        raise RuntimeError("Se necesitan ffmpeg y ffprobe disponibles en PATH")
    source = args.source.resolve()
    if not source.is_file():
        raise RuntimeError(f"No existe el MP4 de origen: {source}")

    metadata = probe_json(ffprobe, "-show_streams", "-show_format", "-show_data", str(source))
    streams = metadata.get("streams", [])
    videos = [s for s in streams if s.get("codec_type") == "video" and s.get("codec_name") == "h264"]
    aacs = [s for s in streams if s.get("codec_type") == "audio" and s.get("codec_name") == "aac"]
    if len(videos) != 1 or len(aacs) != 1:
        inventory = [
            {"index": stream.get("index"), "codec_type": stream.get("codec_type"),
             "codec_name": stream.get("codec_name"), "codec_tag_string": stream.get("codec_tag_string"),
             "sample_rate": stream.get("sample_rate"), "channels": stream.get("channels"),
             "channel_layout": stream.get("channel_layout")}
            for stream in streams
        ]
        raise RuntimeError(
            f"Se esperaba una pista H.264 y una AAC de origen; encontradas: "
            f"H.264={len(videos)}, AAC={len(aacs)}. "
            f"Inventario FFprobe: {json.dumps(inventory, ensure_ascii=False)}")
    source_audio = aacs[0]
    if int(source_audio.get("channels", 0)) != 6:
        raise RuntimeError(
            f"La pista AAC de origen debe ser 5.1 (6 canales); tiene "
            f"{source_audio.get('channels')} canales")
    if source_audio.get("channel_layout") not in {"5.1", "5.1(side)"}:
        raise RuntimeError(
            f"No se puede confirmar el orden de canales 5.1 de la pista AAC: "
            f"{source_audio.get('channel_layout')}")

    RES_DIR.mkdir(parents=True, exist_ok=True)
    output_names = {
        "video": "LFE-SBR-video.h264", "ac3": "LFE-SBR-audio.ac3",
        "opus": "LFE-SBR-audio.opus", "video_index": "LFE-SBR-video-index.json",
        "ac3_index": "LFE-SBR-ac3-index.json", "opus_index": "LFE-SBR-opus-index.json",
    }
    with tempfile.TemporaryDirectory(prefix="moonlight-local-test-media-") as temp_name:
        temp_dir = Path(temp_name)
        video_data, video_index = build_video_asset(ffmpeg, ffprobe, source, videos[0], temp_dir)
        ac3_container = temp_dir / "generated-ac3.mka"
        opus_container = temp_dir / "generated-opus.mka"
        transcode_audio_asset(ffmpeg, source, source_audio, "ac3", ac3_container)
        transcode_audio_asset(ffmpeg, source, source_audio, "opus", opus_container)
        ac3_streams = probe_json(ffprobe, "-show_streams", "-show_data", str(ac3_container)).get("streams", [])
        opus_streams = probe_json(ffprobe, "-show_streams", "-show_data", str(opus_container)).get("streams", [])
        if len(ac3_streams) != 1 or ac3_streams[0].get("codec_name") != "ac3":
            raise RuntimeError("FFmpeg no ha generado una única pista AC-3 válida")
        if len(opus_streams) != 1 or opus_streams[0].get("codec_name") != "opus":
            raise RuntimeError("FFmpeg no ha generado una única pista Opus válida")
        validate_audio_stream(ac3_streams[0], "AC-3 generado")
        validate_audio_stream(opus_streams[0], "Opus generado")
        ac3_data, ac3_index = build_audio_asset(ffmpeg, ffprobe, ac3_container, ac3_streams[0],
                                                "ac3", temp_dir, output_names["ac3"])
        opus_data, opus_index = build_audio_asset(ffmpeg, ffprobe, opus_container, opus_streams[0],
                                                  "opus", temp_dir, output_names["opus"])
        write_json(temp_dir / output_names["video_index"], video_index)
        write_json(temp_dir / output_names["ac3_index"], ac3_index)
        write_json(temp_dir / output_names["opus_index"], opus_index)

        staged = {
            "video": video_data, "ac3": ac3_data, "opus": opus_data,
            "video_index": temp_dir / output_names["video_index"],
            "ac3_index": temp_dir / output_names["ac3_index"],
            "opus_index": temp_dir / output_names["opus_index"],
        }
        # Publish only after every stream and index has passed validation.
        for key, name in output_names.items():
            target = RES_DIR / name
            shutil.copyfile(staged[key], target)
            print(f"{target.relative_to(ROOT)}: {target.stat().st_size} bytes")

    print("Generación completada. Los seis recursos finales están en res/.")
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except (RuntimeError, subprocess.CalledProcessError, OSError, KeyError, ValueError) as exc:
        print(f"ERROR: {exc}", file=sys.stderr)
        raise SystemExit(1)
