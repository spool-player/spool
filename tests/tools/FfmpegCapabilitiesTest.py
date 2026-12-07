#!/usr/bin/env python3
from __future__ import annotations

import json
import os
import subprocess
import sys
import tempfile
from pathlib import Path


def run(script: Path, manifest: Path, *args: str, expected: int = 0) -> subprocess.CompletedProcess[str]:
    result = subprocess.run(
        [sys.executable, str(script), "--manifest", str(manifest), *args],
        text=True,
        capture_output=True,
        check=False,
    )
    if result.returncode != expected:
        raise AssertionError(
            f"command returned {result.returncode}, expected {expected}: {' '.join(args)}\n"
            f"stdout:\n{result.stdout}\nstderr:\n{result.stderr}"
        )
    return result


def main() -> int:
    if len(sys.argv) != 3:
        raise SystemExit("usage: FfmpegCapabilitiesTest.py <generator> <manifest>")
    script = Path(sys.argv[1])
    manifest = Path(sys.argv[2])

    run(script, manifest, "validate")
    required = {
        "--disable-everything",
        "--disable-gpl",
        "--disable-version3",
        "--disable-nonfree",
        "--disable-autodetect",
    }
    always_on_filters = {"abuffer", "abuffersink", "buffer", "buffersink"}
    all_platforms = ("android", "ios", "linux", "macos", "tvos", "webos", "windows")
    for platform in all_platforms:
        flags = set(run(script, manifest, "configure", "--platform", platform).stdout.splitlines())
        assert required <= flags, (platform, required - flags)
        # The app is MPL-2.0 and nothing in the component set is GPL-only, so
        # FFmpeg builds as LGPL-2.1-or-later. That is also what lets it link
        # the OpenSSL the cross builds already carry: FFmpeg refuses OpenSSL
        # under --enable-gpl without --enable-version3.
        assert "--enable-gpl" not in flags, platform
        assert not ({"--enable-version3", "--enable-nonfree"} & flags), platform
        assert "--enable-decoder=mjpeg" not in flags, platform
        assert "--enable-decoder=png" not in flags, platform
        assert "--enable-decoder=webp" not in flags, platform
        # FFmpeg's four always-on graph endpoint filters have no --enable-filter
        # configure option and no CONFIG_*_FILTER macro.
        for endpoint in always_on_filters:
            assert f"--enable-filter={endpoint}" not in flags, (platform, endpoint)
        # Night mode needs both the compressor and libavfilter's automatic PCM format conversion.
        assert {"--enable-filter=acompressor", "--enable-filter=aresample"} <= flags, platform
        # lavf's HLS demuxer resolves segment URLs by protocol name before mpv's
        # libcurl backend is consulted, so every platform has to register these.
        assert {"--enable-protocol=https", "--enable-protocol=tls"} <= flags, platform

    for platform in ("android", "webos", "linux", "macos", "windows"):
        flags = set(run(script, manifest, "configure", "--platform", platform).stdout.splitlines())
        assert ("--enable-bsf=dovi_split" in flags) == (platform in ("linux", "macos", "windows"))
    windows = set(run(script, manifest, "configure", "--platform", "windows").stdout.splitlines())
    assert {"--enable-nvdec", "--enable-hwaccel=av1_nvdec", "--enable-hwaccel=hevc_d3d12va"} <= windows

    with tempfile.TemporaryDirectory() as directory:
        config = Path(directory) / "config.log"
        components = Path(directory) / "config_components.h"
        config.write_text(" ".join(sorted(required)) + "\n", encoding="utf-8")
        # A platform may add protocols of its own -- Windows needs udp so the
        # port's Schannel backend links -- so the fixture has to be built for
        # the platform being audited rather than from the shared list alone.
        manifest_data = json.loads(manifest.read_text(encoding="utf-8"))

        def protocol_defines(platform: str) -> str:
            names = sorted(
                set(manifest_data["protocols"]) | set(manifest_data["platforms"][platform].get("protocols", []))
            )
            text = "".join(f"#define CONFIG_{name.upper()}_PROTOCOL 1\n" for name in names)
            for key, suffix in (("bitstreamFilters", "BSF"), ("filters", "FILTER"), ("hardwareAccelerators", "HWACCEL")):
                values = set(manifest_data.get(key, [])) | set(manifest_data["platforms"][platform].get(key, []))
                if key == "filters":
                    values -= always_on_filters
                text += "".join(f"#define CONFIG_{name.upper()}_{suffix} 1\n" for name in sorted(values))
            return text

        enabled_protocols = protocol_defines("webos")
        components.write_text(
            "#define CONFIG_H264_DECODER 1\n" + enabled_protocols,
            encoding="utf-8",
        )

        # The GPL branch has no platform using it any more, so exercise it
        # against a manifest that opts one in rather than letting it rot.
        gpl_manifest = Path(directory) / "ffmpeg-capabilities-gpl.json"
        gpl_data = json.loads(manifest.read_text(encoding="utf-8"))
        gpl_data["platforms"]["macos"]["gpl"] = True
        gpl_manifest.write_text(json.dumps(gpl_data), encoding="utf-8")
        gpl_flags = set(run(script, gpl_manifest, "configure", "--platform", "macos").stdout.splitlines())
        assert "--disable-gpl" in gpl_flags
        assert "--enable-gpl" in gpl_flags
        gpl_header = Path(directory) / "FfmpegCapabilitiesGpl.h"
        run(script, gpl_manifest, "cpp-header", "--platform", "macos", "--output", str(gpl_header))
        assert "inline constexpr bool kGplEnabled = true;" in gpl_header.read_text(encoding="utf-8")
        lgpl_header = Path(directory) / "FfmpegCapabilities.h"
        run(script, manifest, "cpp-header", "--platform", "macos", "--output", str(lgpl_header))
        assert "inline constexpr bool kGplEnabled = false;" in lgpl_header.read_text(encoding="utf-8")
        run(script, manifest, "audit-config", "--platform", "webos", str(config), str(components))
        for platform in all_platforms:
            platform_components = Path(directory) / f"config_components_{platform}.h"
            platform_components.write_text(
                "#define CONFIG_H264_DECODER 1\n" + protocol_defines(platform), encoding="utf-8"
            )
            run(script, manifest, "audit-components", "--platform", platform, str(platform_components))
        without_fel = Path(directory) / "without_fel.h"
        without_fel.write_text(protocol_defines("windows").replace("#define CONFIG_DOVI_SPLIT_BSF 1\n", ""))
        missing_fel = run(script, manifest, "audit-components", "--platform", "windows", str(without_fel), expected=1)
        assert "missing bsf: dovi_split" in missing_fel.stderr
        without_aformat = Path(directory) / "without_aformat.h"
        without_aformat.write_text(protocol_defines("webos").replace("#define CONFIG_AFORMAT_FILTER 1\n", ""))
        missing_filter = run(
            script, manifest, "audit-components", "--platform", "webos", str(without_aformat), expected=1
        )
        assert "missing filter: aformat" in missing_filter.stderr
        # Staged webOS binaries embed FFmpeg's configure string; reject stale
        # donor libraries that predate filters required by the manifest.
        webos_flags = run(script, manifest, "configure", "--platform", "webos").stdout.splitlines()
        fresh_binary = Path(directory) / "libavfilter-fresh.so"
        fresh_binary.write_bytes(b"\x7fELF\x00" + " ".join(webos_flags).encode("utf-8") + b"\x00trailing")
        run(script, manifest, "audit-binary", "--platform", "webos", str(fresh_binary))
        legacy_binary = Path(directory) / "libavfilter-legacy-endpoints.so"
        legacy_flags = webos_flags + [f"--enable-filter={name}" for name in sorted(always_on_filters)]
        legacy_binary.write_bytes(b"\x7fELF\x00" + " ".join(legacy_flags).encode("utf-8") + b"\x00trailing")
        run(script, manifest, "audit-binary", "--platform", "webos", str(legacy_binary))
        stale_binary = Path(directory) / "libavfilter-stale.so"
        stale_flags = [flag for flag in webos_flags if flag not in ("--enable-filter=aformat", "--enable-filter=volume")]
        stale_binary.write_bytes(b"\x7fELF\x00" + " ".join(stale_flags).encode("utf-8") + b"\x00trailing")
        stale_result = run(script, manifest, "audit-binary", "--platform", "webos", str(stale_binary), expected=1)
        assert "missing filter: aformat, volume" in stale_result.stderr
        # Verify audit-source enforces FFmpeg's find_filters_extern() rule:
        # every filter emitted/audited must be a single-spaced selectable extern
        # in libavfilter/allfilters.c, never a double-spaced always-on endpoint.
        fake_allfilters = Path(directory) / "allfilters.c"
        selectable_lines = [
            f"extern const FFFilter ff_{'vf' if name == 'bwdif' else 'af'}_{name};"
            for name in sorted(set(manifest_data["filters"]) - always_on_filters)
        ]
        endpoint_lines = [
            "extern  const FFFilter ff_asrc_abuffer;",
            "extern  const FFFilter ff_vsrc_buffer;",
            "extern  const FFFilter ff_asink_abuffer;",
            "extern  const FFFilter ff_vsink_buffer;",
        ]
        fake_allfilters.write_text("\n".join(selectable_lines + endpoint_lines) + "\n", encoding="utf-8")
        for platform in all_platforms:
            run(script, manifest, "audit-source", "--platform", platform, str(fake_allfilters))
        bogus_manifest = Path(directory) / "ffmpeg-capabilities-bogus-filter.json"
        bogus_data = json.loads(manifest.read_text(encoding="utf-8"))
        bogus_data["filters"] = sorted(set(bogus_data["filters"]) | {"not_a_real_filter"})
        bogus_manifest.write_text(json.dumps(bogus_data), encoding="utf-8")
        bogus_result = run(script, bogus_manifest, "audit-source", "--platform", "windows", str(fake_allfilters), expected=1)
        assert "not_a_real_filter" in bogus_result.stderr
        non_selectable_allfilters = Path(directory) / "allfilters-double-space.c"
        non_selectable_allfilters.write_text(
            fake_allfilters.read_text(encoding="utf-8").replace(
                "extern const FFFilter ff_af_aformat;", "extern  const FFFilter ff_af_aformat;"
            ),
            encoding="utf-8",
        )
        non_selectable_result = run(
            script, manifest, "audit-source", "--platform", "windows", str(non_selectable_allfilters), expected=1
        )
        assert "aformat" in non_selectable_result.stderr
        # When an extracted FFmpeg source tree is present, validate directly against it.
        source_candidates = [
            Path(os.environ["FFMPEG_SOURCE_DIR"]) if "FFMPEG_SOURCE_DIR" in os.environ else None,
            manifest.resolve().parents[2] / "build" / "ffmpeg-src",
        ]
        for candidate in source_candidates:
            if candidate and (candidate / "libavfilter" / "allfilters.c").is_file():
                for platform in all_platforms:
                    run(script, manifest, "audit-source", "--platform", platform, str(candidate))
                break
        # A build that quietly drops https keeps playing direct streams and
        # fails every transcode, so the audit has to reject it as loudly as it
        # rejects a feature nobody asked for.
        without_https = Path(directory) / "config_components_no_https.h"
        without_https.write_text(
            protocol_defines("windows").replace("#define CONFIG_HTTPS_PROTOCOL 1\n", ""), encoding="utf-8"
        )
        missing = run(
            script,
            manifest,
            "audit-components",
            "--platform",
            "windows",
            str(without_https),
            expected=1,
        )
        assert "missing protocols: https" in missing.stderr
        components.write_text("#define CONFIG_MJPEG_DECODER 1\n" + enabled_protocols, encoding="utf-8")
        rejected = run(
            script,
            manifest,
            "audit-config",
            "--platform",
            "webos",
            str(config),
            str(components),
            expected=1,
        )
        assert "unlisted features" in rejected.stderr

    return 0


if __name__ == "__main__":
    raise SystemExit(main())
