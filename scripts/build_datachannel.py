"""build the WebRTC transport outside WebKit, with C++ exceptions enabled"""
import os
from pathlib import Path
import shlex
import subprocess
import sys
import tempfile
import urllib.request
import zipfile

from apply_core_patches import apply
from fetch_core import HTTPSRedirectHandler, ROOT, extract, verify_archive

VERSION = "v0.25.0"
ARCHIVE = f"libdatachannel-{VERSION}.zip"
SOURCE = {"size": 66324071, "sha256": "237bef682765b9cdc455b705618e2bae9468bb68673ce5c4b1c510dad978beff"}


def fetch(name, url, pin):
    cache = Path(os.environ.get("YOZORA_WEB_CACHE", ROOT / "build/cache/webcore")).resolve()
    cache.mkdir(parents=True, exist_ok=True)
    archive = cache / name
    if not archive.exists():
        opener = urllib.request.build_opener(HTTPSRedirectHandler())
        with tempfile.TemporaryDirectory(dir=cache) as stage:
            partial = Path(stage) / name
            with opener.open(url, timeout=90) as response, partial.open("wb") as output:
                remaining = pin["size"] + 1
                while remaining:
                    data = response.read(min(remaining, 65536))
                    if not data:
                        break
                    output.write(data)
                    remaining -= len(data)
            verify_archive(partial, pin)
            partial.replace(archive)
    verify_archive(archive, pin)
    return archive


def prepare():
    archive = fetch(ARCHIVE, f"https://github.com/paullouisageneau/libdatachannel/releases/download/{VERSION}/{ARCHIVE}", SOURCE)
    sources = Path(os.environ.get("YOZORA_CORE_SOURCES", ROOT / "build/sources")).resolve()
    sources.mkdir(parents=True, exist_ok=True)
    source = sources / archive.stem
    if not source.exists():
        with tempfile.TemporaryDirectory(dir=sources) as stage, zipfile.ZipFile(archive) as package:
            tree = Path(stage) / archive.stem
            package.extractall(tree)
            apply(tree, "datachannel-ios")
            try:
                tree.rename(source)
            except OSError:
                if not source.is_dir():
                    raise
    apply(source, "datachannel-ios")
    return source


def codecs(target, jobs, source):
    opus = {"directory": "opus-1.6.1", "size": 10472813,
            "sha256": "6ffcb593207be92584df15b32466ed64bbec99109f007c82205f0194572411a1"}
    vpx = {"directory": "libvpx-1.17.0", "size": 5670546,
           "sha256": "1020f184046187baa2985dbde38e0691f49c44088bca7a1842b0236c6081dc0a"}
    audio = extract(fetch("opus-1.6.1.tar.gz", "https://downloads.xiph.org/releases/opus/opus-1.6.1.tar.gz", opus), opus, source.parent)
    video = extract(fetch("libvpx-1.17.0.tar.gz", "https://codeload.github.com/webmproject/libvpx/tar.gz/refs/tags/v1.17.0", vpx), vpx, source.parent)
    directory = Path(target)
    options = ["-DCMAKE_BUILD_TYPE=Release", "-DOPUS_DISABLE_INTRINSICS=ON"]
    env = dict(os.environ, CC=os.environ.get("YOZORA_CORE_CC", "clang"), AR=os.environ.get("YOZORA_CORE_AR", "llvm-ar"))
    if len(sys.argv) > 3:
        options += [f"-DCMAKE_TOOLCHAIN_FILE={ROOT}/core/IOSToolchain.cmake", "-DCMAKE_TRY_COMPILE_TARGET_TYPE=STATIC_LIBRARY"]
        arch = env["YOZORA_SLICE"]
        sdk = env["YOZORA_SLICE_SDK"]
        flags = ["-target", f"{arch}-apple-ios{env['YOZORA_SLICE_MIN']}", "-isysroot", sdk]
        link = [*flags, "-B", env["YOZORA_TC"], "-mlinker-version=253"]
        if arch == "armv7":
            link += ["-nostartfiles", env.get("YOZORA_CRT_V7", sdk + "/usr/lib/crt1.3.1.o")]
        env.update(LD=env["CC"], CFLAGS=shlex.join([*flags, "-include", str(ROOT / "core/darwin/yozora_vpx_time.h")]), LDFLAGS=shlex.join(link))
    subprocess.run(["cmake", "-S", audio, "-B", directory / "opus", "-G", "Ninja", *options], check=True)
    subprocess.run(["cmake", "--build", directory / "opus", "--target", "opus", "--parallel", jobs], check=True)
    out = directory / "vpx"
    out.mkdir(exist_ok=True)

    command = [str(video / "configure"), "--target=generic-gnu", "--disable-examples", "--disable-tools",
               "--disable-unit-tests", "--disable-docs", "--disable-vp9", "--disable-webm-io", "--disable-libyuv",
               "--disable-runtime-cpu-detect", "--disable-multithread",
               "--enable-realtime-only", "--size-limit=1280x1280"]
    stamp = out / "yozora-config"
    config = repr((command, [env.get(k) for k in ("CC", "AR", "LD", "CFLAGS", "LDFLAGS")]))
    if not stamp.exists() or stamp.read_text() != config:
        subprocess.run(command, cwd=out, env=env, check=True)
        stamp.write_text(config)
    # GNU strip replaces the Mach-O index with a GNU index that ld64 skips
    subprocess.run(["make", "-j" + jobs, "libvpx_g.a"], cwd=out, env=env, check=True)
    (directory / "includes.txt").write_text(f"{source}/include;{audio}/include;{video}")


def build(target, jobs):
    source = prepare()
    codecs(target, jobs, source)
    options = ["-DNO_EXAMPLES=ON", "-DNO_TESTS=ON", "-DNO_WEBSOCKET=ON", "-DBUILD_SHARED_LIBS=OFF",
               "-DCMAKE_BUILD_TYPE=Release", "-DCMAKE_POLICY_VERSION_MINIMUM=3.5"]
    if len(sys.argv) > 3:
        web, flags = sys.argv[3:]
        options += [f"-DCMAKE_TOOLCHAIN_FILE={ROOT}/core/IOSToolchain.cmake", f"-DCMAKE_CXX_FLAGS={flags}",
                    "-DCMAKE_TRY_COMPILE_TARGET_TYPE=STATIC_LIBRARY", f"-DOPENSSL_ROOT_DIR={web}",
                    "-DOPENSSL_USE_STATIC_LIBS=ON", f"-DZLIB_LIBRARY_RELEASE={web}/lib/libz.a",
                    f"-DZLIB_INCLUDE_DIR={web}/include"]
    else:
        options += [f"-DCMAKE_C_COMPILER={os.environ.get('YOZORA_CORE_CC', 'clang')}",
                    f"-DCMAKE_CXX_COMPILER={os.environ.get('YOZORA_CORE_CXX', 'clang++')}"]
    subprocess.run(["cmake", "-S", source, "-B", target, "-G", "Ninja", *options], check=True)
    subprocess.run(["cmake", "--build", target, "--target", "datachannel", "--parallel", jobs], check=True)


if __name__ == "__main__":
    build(*sys.argv[1:3])
