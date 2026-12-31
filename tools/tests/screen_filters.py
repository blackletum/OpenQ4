#!/usr/bin/env python3
"""Screen filters (r_chromaticAberration, r_vhs): one picture on both renderers.

The OpenGL and Vulkan shaders must share their bodies word for word, both back
ends must take their numbers from ScreenFilters.h, the passes must keep their
places in the frame, and the compiled header must give the two Vulkan pipelines
separate cache keys. Small native checks cover the clamps, the tape clock and the
tape's sound (native/SoundTapeTest.cpp).
"""
from __future__ import annotations

import argparse
import os
from pathlib import Path
import re
import shutil
import subprocess
import tempfile

ROOT = Path(__file__).resolve().parents[2]
PROGRAMS = ROOT / "content/baseoq4/pak0/glprogs"
SHADERS = ROOT / "src/renderer/Vulkan/shaders"
PAIRS = (
    ("chromaticaberration.fs", "post_chromatic_aberration.frag", "AberratedScene"),
    ("vhs.fs", "post_vhs.frag", "TapeScene"),
)

NATIVE = r'''
#include <cmath>
#include <cstdio>
#include <limits>
#define ID_INLINE inline
#include "src/renderer/ScreenFilters.h"
static int failures = 0;
#define CHECK( c ) do { if ( !( c ) ) { std::printf( "%d: %s\n", __LINE__, #c ); ++failures; } } while ( 0 )
int main() {
	const float nan = std::numeric_limits<float>::quiet_NaN();
	CHECK( R_ScreenChromaticAberration( false, 1.0f ) == 0.0f );
	CHECK( R_ScreenChromaticAberration( true, 0.0f ) == 0.0f );
	CHECK( R_ScreenChromaticAberration( true, nan ) == 0.0f );
	CHECK( R_ScreenChromaticAberration( true, 1.5f ) == 1.5f );
	CHECK( R_ScreenChromaticAberration( true, 99.0f ) == 4.0f );
	screenVHSParms_t p;
	CHECK( !R_ScreenVHSParms( false, 1, 1, 1, 1, 0, p ) );
	CHECK( !R_ScreenVHSParms( true, 0, 1, 1, 1, 0, p ) );
	CHECK( !R_ScreenVHSParms( true, nan, 1, 1, 1, 0, p ) );
	CHECK( R_ScreenVHSParms( true, 9, 9, nan, -1, 1500, p ) );
	CHECK( p.tape[0] == 1.0f && p.tape[1] == 2.0f && p.tape[2] == 0.0f && p.tape[3] == 0.0f );
	CHECK( std::fabs( p.clock[0] - 1.5f ) < 1e-5f && p.clock[1] == 45.0f );
	// the clock follows time, never the frame rate, and never goes negative or stale
	float field = -1.0f;
	for ( int msec = 0; msec < SCREEN_VHS_CLOCK_WRAP_MSEC; msec += 7 ) {
		R_ScreenVHSParms( true, 1, 1, 1, 1, msec, p );
		CHECK( p.clock[1] >= field && p.clock[1] - field <= 1.0f && p.clock[1] == std::floor( p.clock[1] ) );
		field = p.clock[1];
	}
	R_ScreenVHSParms( true, 1, 1, 1, 1, SCREEN_VHS_CLOCK_WRAP_MSEC, p );
	CHECK( p.clock[0] == 0.0f && p.clock[1] == 0.0f );
	R_ScreenVHSParms( true, 1, 1, 1, 1, -5, p );
	CHECK( p.clock[0] == 0.0f );
	R_ScreenVHSParms( true, 1, 1, 1, 1, std::numeric_limits<int>::max(), p );
	CHECK( p.clock[0] >= 0.0f && p.clock[0] < 1024.0f && p.clock[1] < 30720.0f );
	return failures != 0;
}
'''


def read(path: str | Path) -> str:
    return (ROOT / path).read_text(encoding="utf-8").replace("\r\n", "\n")


def shared_body(path: Path) -> str:
    match = re.search(r"// ---- shared body:[^\n]*\n(.*?)// ---- end of shared body ----", read(path), re.S)
    assert match, f"{path.name}: shared-body markers are missing"
    return match.group(1)


def function(source: str, signature: str) -> str:
    start = source.index(signature)
    return source[start:source.index("\n}\n", start)]


def test_shared_bodies() -> None:
    for gl, vk, entry in PAIRS:
        body = shared_body(PROGRAMS / gl)
        assert body == shared_body(SHADERS / vk), f"{gl} and {vk} draw different pictures"
        assert f"vec4 {entry}( vec2 uv )" in body
        # the engine loads GLSL in pairs, and a lone .fs only fails in the game
        vertex = read((PROGRAMS / gl).with_suffix(".vs"))
        assert "gl_Position = ftransform();" in vertex and "gl_TexCoord[0] = gl_MultiTexCoord0;" in vertex, gl
        for path in (PROGRAMS / gl, SHADERS / vk):
            tail = read(path).split("// ---- end of shared body ----")[1]
            assert entry in tail, f"{path.name} does not draw {entry}"


def test_one_source_of_numbers() -> None:
    gl = read("src/renderer/draw_common.cpp")
    vk = read("src/renderer/Vulkan/vk_PostProcess.cpp")
    for source, name in ((gl, "OpenGL"), (vk, "Vulkan")):
        assert '#include "ScreenFilters.h"' in source or '#include "../ScreenFilters.h"' in source, name
        assert "R_ScreenChromaticAberration( r_chromaticAberration.GetBool(), r_chromaticAberrationAmount.GetFloat() )" in source, name
        call = re.search(r"R_ScreenVHSParms\((.*?)\)\s*\n?\s*(?:\|\||&&)", source, re.S)
        assert call, f"{name}: VHS settings"
        assert re.findall(r"r_vhs\w*|backEnd\.frameTimeMsec", call.group(1)) == [
            "r_vhs", "r_vhsAmount", "r_vhsColorBleed", "r_vhsNoise", "r_vhsWobble", "backEnd.frameTimeMsec"], name


def test_frame_order() -> None:
    draw = function(read("src/renderer/draw_common.cpp"), "void\tRB_STD_DrawView( void ) {")
    assert draw.index("RB_STD_Underwater();") < draw.index("RB_STD_ChromaticAberration();") < draw.index("RB_RenderDebugTools(")
    executor = read("src/renderer/Vulkan/vk_GuiExecutor.cpp")
    assert executor.index("VK_PostProcess_DrawUnderwater( viewDef );") < executor.index("VK_PostProcess_DrawChromaticAberration( viewDef );")
    back = function(read("src/renderer/Vulkan/vk_PostProcess.cpp"), "void VK_PostProcess_ApplyBackBuffer( void ) {")
    assert back.index("VK_Post_DrawVHS(") < back.index("VK_Post_DrawCRT(")
    for path in ("src/renderer/tr_backend.cpp", "src/renderer/OpenGL/gl_VRPresentation.cpp"):
        source = read(path)
        assert re.search(r"RB_ApplyVHSToBackBuffer\(\);\n\s*RB_ApplyCRTToBackBuffer\(\);", source), path


def test_pipeline_keys() -> None:
    source = read("src/renderer/Vulkan/vk_PostProcess.cpp")
    helper = function(source, "static VkPipeline VK_Post_ScreenFilterPipeline(")
    assert "{ 1, { which, 0, 0, 0 } }" in helper and "VK_Exec_PostPipelineSpecialized( VK_POST_SCREEN_FILTER" in helper
    # the kind on its own is not a key: both filters use it, on one target format
    assert source.count("VK_POST_SCREEN_FILTER,") == 1
    for module in ("VHS", "CHROMATIC_ABERRATION"):
        assert f"VK_Post_ScreenFilterPipeline( VK_POST_MODULE_{module}, module )" in source
    for _, vk, _ in PAIRS:
        assert "constant_id" not in read(SHADERS / vk), f"{vk} would read the pipeline key as a setting"


def test_sound_hooks() -> None:
    system = function(read("src/sound/snd_system.cpp"), "void idSoundSystemLocal::Render()")
    assert system.index("SoundTape_Render();") < system.index("if( s_noSound.GetBool() )"), "the hiss must stop with s_noSound"
    hardware = read("src/sound/OpenAL/AL_SoundHardware.cpp")
    shutdown = function(hardware, "void idSoundHardware_OpenAL::Shutdown()")
    assert shutdown.index("SoundTape_Shutdown();") < shutdown.index("voices.Clear();")
    assert "SoundTape_OutputInterrupted();" in function(hardware, "void idSoundHardware_OpenAL::SimulateOutputInterruption(")
    emitter = read("src/sound/snd_emitter.cpp")
    # wow and flutter reach the source only: the sample clock keeps the nominal rate
    assert emitter.count("SoundTape_Speed()") == 1
    assert "SetPitch( SoundChannelPlaybackRate( this ) * SoundTape_Speed() );" in emitter
    routing = function(read("src/sound/OpenAL/AL_SoundVoice.cpp"), "void idSoundVoice_OpenAL::ApplyWetDryRouting()")
    assert routing.count("* tapeGainHF;") == 3, "direct path and both reverb sends"


def test_native(compiler: str | None) -> None:
    compiler = compiler or next((c for c in ("clang++", "g++", "c++", "cl") if shutil.which(c)), None)
    if compiler is None:
        print("screen_filters: no C++ compiler, native check skipped")
        return
    (ROOT / ".tmp").mkdir(exist_ok=True)
    with tempfile.TemporaryDirectory(prefix="screen-filters-", dir=ROOT / ".tmp") as scratch:
        filters = Path(scratch) / "ScreenFiltersTest.cpp"
        filters.write_text(NATIVE, encoding="utf-8")
        for source in (filters, ROOT / "tools/tests/native/SoundTapeTest.cpp"):
            run_native(compiler, source, Path(scratch))


def run_native(compiler: str, source: Path, scratch: Path) -> None:
    exe = scratch / (source.stem + ".exe")
    if Path(compiler).name.lower() in ("cl", "cl.exe"):
        command = [compiler, "/nologo", "/std:c++20", "/EHsc", "/O2", "/W4", "/WX", "/I" + str(ROOT), str(source),
                   "/Fe:" + str(exe), "/Fo:" + str(scratch) + os.sep]
    else:
        command = [compiler, "-std=c++20", "-O2", "-Wall", "-Wextra", "-Werror", "-I", str(ROOT), str(source), "-o", str(exe)]
    for step in (command, [str(exe)]):
        done = subprocess.run(step, cwd=scratch, stdout=subprocess.PIPE, stderr=subprocess.STDOUT, text=True, errors="replace")
        assert done.returncode == 0, f"{source.name}: {done.stdout}"


def main() -> int:
    parser = argparse.ArgumentParser()
    parser.add_argument("--compiler")
    args = parser.parse_args()
    test_shared_bodies()
    test_one_source_of_numbers()
    test_frame_order()
    test_pipeline_keys()
    test_sound_hooks()
    test_native(args.compiler)
    print("screen_filters: ok")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
