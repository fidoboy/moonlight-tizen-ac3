#!/usr/bin/env python3
"""Verify the EMSS direct callback remains byte-for-byte the 29e3f23 implementation."""

from pathlib import Path
import subprocess
import sys

ROOT = Path(__file__).resolve().parents[1]
BASELINE = "29e3f23d62ed679a5c75cddb8047060485f7837a"


def git_show(path: str) -> str:
    return subprocess.run(
        ["git", "show", f"{BASELINE}:{path}"],
        cwd=ROOT, check=True, text=True, capture_output=True,
    ).stdout


def extract_function(source: str, signature: str) -> str:
    start = source.find(signature)
    if start < 0:
        raise AssertionError(f"function not found: {signature}")
    opening = source.find("{", start)
    if opening < 0:
        raise AssertionError(f"function body not found: {signature}")
    depth = 0
    for pos in range(opening, len(source)):
        if source[pos] == "{":
            depth += 1
        elif source[pos] == "}":
            depth -= 1
            if depth == 0:
                return source[start:pos + 1]
    raise AssertionError(f"unterminated function: {signature}")


def main() -> int:
    baseline_auddec = git_show("wasm/auddec.cpp")
    candidate_auddec = (ROOT / "wasm/auddec.cpp").read_text()
    signature = "void MoonlightInstance::AudDecDecodeAndPlaySample("
    baseline_callback = extract_function(baseline_auddec, signature)
    candidate_callback = extract_function(candidate_auddec, signature)

    request_block = """  // Only AudioRecv consumes the UI request. The callback ID is published last
  // with release semantics, so a positive ID makes the requested value visible.
  if (upmixCallbackId > 0) {
    AudDecSetSurroundUpmixEnabled(
      g_SurroundUpmixRequested.load(std::memory_order_acquire));
  }
"""
    if request_block not in candidate_callback:
        raise AssertionError("request application is not isolated at the AudioRecv callback boundary")
    candidate_direct = candidate_callback.replace(request_block, "", 1)
    if candidate_direct != baseline_callback:
        raise AssertionError(
            "EMSS direct callback body differs from 29e3f23 after removing request-boundary handling"
        )

    baseline_init = extract_function(
        baseline_auddec, "int MoonlightInstance::AudDecInit("
    )
    candidate_init = extract_function(
        candidate_auddec, "int MoonlightInstance::AudDecInit("
    )
    if candidate_init != baseline_init:
        raise AssertionError(
            "AudDecInit differs from 29e3f23; dormant queue/worker initialization is forbidden"
        )

    main_source = (ROOT / "wasm/main.cpp").read_text()
    setter = extract_function(main_source, "void setSurroundUpmixEnabled(")
    if "AudDecSetSurroundUpmixEnabled(" in setter:
        raise AssertionError("UI thread still applies the transcoder upmix flag instead of only publishing request atomics")
    for required in (
        "g_SurroundUpmixRequested.store(active, std::memory_order_release);",
        "g_SurroundUpmixCallbackId.store(callbackId, std::memory_order_release);",
    ):
        if required not in setter:
            raise AssertionError(f"UI request publication missing: {required}")

    audio_stream = (ROOT / "moonlight-common-c/src/AudioStream.c").read_text()
    if "else {\n                decodeInputData(packet);\n            }" not in audio_stream:
        raise AssertionError("CAPABILITY_DIRECT_SUBMIT no longer calls the callback synchronously from AudioRecv")
    if "else {\n                        decodeInputData(queuedPacket);\n                        free(queuedPacket);" not in audio_stream:
        raise AssertionError("FEC-recovered direct-submit packets no longer run on AudioRecv")

    print("PASS: EMSS direct callback body is identical to 29e3f23")
    print("PASS: UI only publishes atomics; AudioRecv applies the request")
    print("PASS: direct and FEC-recovered callbacks remain synchronous on AudioRecv")
    return 0


if __name__ == "__main__":
    try:
        raise SystemExit(main())
    except (AssertionError, subprocess.CalledProcessError) as error:
        print(f"FAIL: {error}", file=sys.stderr)
        raise SystemExit(1)
