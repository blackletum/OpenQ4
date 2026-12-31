#!/usr/bin/env python3
"""Vulkan frame pacing: every stall is timed under its cause, and none returns.

Source contracts for the rules that keep a frame from waiting where it need
not, and for the always-on account of the waits that remain (com_hitchLog,
src/renderer/FrameStall.h). docs/dev/vulkan-frame-pacing.md has the history.
"""

from __future__ import annotations

from pathlib import Path
import re

from filesystem_case_segments import function_body

ROOT = Path(__file__).resolve().parents[2]
VULKAN = ROOT / "src" / "renderer" / "Vulkan"


def read(relative_path: str) -> str:
    return (ROOT / relative_path).read_text(encoding="utf-8")


def require(source: str, snippet: str, context: str) -> None:
    if snippet not in source:
        raise AssertionError(f"Missing {snippet!r} in {context}")


def without_comments(source: str) -> str:
    return re.sub(r"//[^\n]*|/\*.*?\*/", "", source, flags=re.S)


def enclosing_function(source: str, offset: int) -> str:
    """The name of the function a line belongs to: the last one opened at column 0."""
    names = re.findall(r"^[A-Za-z_][\w:<>\*&\s]*?\b(\w+)\s*\([^;{]*\)\s*(?:const\s*)?\{", source[:offset], flags=re.M)
    return names[-1] if names else ""


def test_device_waits_name_their_reason() -> None:
    """A bare vkDeviceWaitIdle is a stall no log can attribute. Teardown may use it."""
    callers = []
    for path in sorted(VULKAN.glob("*.cpp")):
        source = without_comments(path.read_text(encoding="utf-8"))
        for match in re.finditer(r"\bvkDeviceWaitIdle\s*\(", source):
            callers.append((path.name, enclosing_function(source, match.start())))
        for match in re.finditer(r"\bVK_Device_WaitIdle\s*\(([^)]*)\)", source):
            argument = match.group(1).strip()
            if argument != "const char *reason" and not re.fullmatch(r'"[^"]+"', argument):
                raise AssertionError(f"{path.name}: VK_Device_WaitIdle({argument}) needs a literal reason")
    if ("VulkanDevice.cpp", "VK_Device_WaitIdle") not in callers:
        raise AssertionError(f"VK_Device_WaitIdle no longer waits for the device: {callers}")
    for name, function in callers:
        if function != "VK_Device_WaitIdle" and not function.endswith("Shutdown"):
            raise AssertionError(f"{name}: {function} waits for the device without VK_Device_WaitIdle( reason )")


def test_stalls_are_counted() -> None:
    interface = read("src/renderer/RenderSystem.h")
    enum = interface[interface.index("enum renderStall_t {"):]
    kinds = re.findall(r"^\t(RENDER_STALL_\w+)", enum[:enum.index("};")], flags=re.M)
    kinds.remove("RENDER_STALL_COUNT")
    log = read("src/framework/HitchLog.cpp")
    table = log[log.index("hitchStallNames[] = {"):]
    names = re.findall(r'"([^"]+)"', table[:table.index("};")])
    if len(names) != len(kinds):
        raise AssertionError(f"{len(kinds)} kinds of stall, {len(names)} names: {kinds} {names}")
    recorded = "".join(path.read_text(encoding="utf-8") for path in VULKAN.glob("*.cpp"))
    recorded += read("src/renderer/Image_load.cpp")
    for kind in kinds:
        if not re.search(rf"(?:frameStallScope_t \w+\(|R_FrameStall_Add\() {kind}\b", recorded):
            raise AssertionError(f"nothing records {kind}")
    # taken every frame, or a hitch would report the waits of the frames before it
    end = function_body(log, "void HitchLog_EndFrame(")
    if end.index("TakeFrameStalls(") > end.index("if ( !hitchTimer.End("):
        raise AssertionError("HitchLog_EndFrame must take the renderer's stalls before any early return")
    require(log, 'com_hitchLog( "com_hitchLog", "1"', "the hitch log is on by default")
    frame = function_body(read("src/framework/Common.cpp"), "void idCommonLocal::Frame( void )")
    require(frame, "HitchLog_BeginFrame(", "idCommonLocal::Frame")
    require(frame, "HitchLog_EndFrame(", "idCommonLocal::Frame")
    require(frame, "HitchLog_AbortFrame();", "idCommonLocal::Frame's error path")
    # behind com_speeds these read 0 in every player's log
    require(function_body(read("src/framework/Session.cpp"), "void idSessionLocal::UpdateScreen( bool outOfSequence )"),
            "renderSystem->EndFrame( &time_frontend, &time_backend );", "the front and back end times of a hitch")
    if end.index("HitchLog_ThreadMsec(") > end.index("if ( !hitchTimer.End("):
        raise AssertionError("processor time covers one frame only when it is read at the end of every frame")
    # a GPU that takes long because its memory ran out looks like any other long wait
    take = function_body(read("src/renderer/RenderSystem.cpp"), "void idRenderSystemLocal::TakeFrameStalls(")
    if not 0 <= take.find("R_FrameStall_Take( out );") < take.find("VK_Device_ExplainLongWait( out );"):
        raise AssertionError("a long wait for the GPU must carry the video memory in use")
    require(function_body(read("src/renderer/Vulkan/VulkanDevice.cpp"), "void VK_Device_ExplainLongWait("),
            "VK_Image_GetDeviceLocalBudget(", "the explanation of a long wait")
    begin = function_body(read("src/renderer/Vulkan/vk_GuiExecutor.cpp"), "bool VK_GuiExecutor_BeginFrame(")
    for snippet in ("RENDER_STALL_FRAME_FENCE", "RENDER_STALL_ACQUIRE"):
        require(begin, snippet, "VK_GuiExecutor_BeginFrame")


def test_checkpoint_writes_in_the_background() -> None:
    """A checkpoint falls in smooth play: the frame may start the write, not make it."""
    device = read("src/renderer/Vulkan/VulkanDevice.cpp")
    checkpoint = function_body(device, "void VK_Device_CheckpointPipelineCache( void )")
    require(checkpoint, "!VK_PipelineCacheStore_Busy() && VK_Device_BeginPipelineCacheWrite()", "the checkpoint")
    require(device, 'r_vkPipelineCacheCheckpoint( "r_vkPipelineCacheCheckpoint", "2"', "background writes by default")
    # The driver synchronizes a cache for reading and for creating pipelines.
    # Destroying it, or merging into it, needs the writer to be done.
    shutdown = function_body(device, "void VK_Device_Shutdown( void )")
    finish = "VK_Device_FinishPipelineCacheWrite( true );"
    if not (0 <= shutdown.find(finish) < shutdown.find("VK_GuiExecutor_StopAsyncPipelineWarmup( true );")):
        raise AssertionError("shutdown merges the warm-up while the cache may still be read")
    if not (0 <= shutdown.rfind(finish) < shutdown.find("vkDestroyPipelineCache(")
            and shutdown.count(finish) == 2):
        raise AssertionError("shutdown destroys the pipeline cache while it may still be read")
    require(function_body(device, "static void VK_Device_SavePipelineCache( void )"), finish, "the direct write")
    executor = read("src/renderer/Vulkan/vk_GuiExecutor.cpp")
    poll = function_body(executor, "void VK_GuiExecutor_PollAsyncPipelineWarmup( void )")
    require(poll[:poll.index("vkMergePipelineCaches(")], "VK_PipelineCacheStore_Busy()", "the warm-up merge")


def test_refused_reflex_rebuilds_once() -> None:
    device = read("src/renderer/Vulkan/VulkanDevice.cpp")
    changed = function_body(device, "bool VK_Device_LowLatencySwapchainChanged( void )")
    require(changed, "!= vkCtx.lowLatencySwapchainCreated", "the low-latency rebuild check")
    begin = function_body(device, "VK_LowLatency_BeginFrame( ")
    require(begin, "&& requested != vkLowLatencyRefusedMode )", "a refused sleep mode")
    require(function_body(device, "static void VK_LowLatency_ResetPublishedCVars( void )"),
            "vkLowLatencyRefusedMode = -1;", "a new device")


def test_vsync_returns_under_the_loading_screen() -> None:
    """Vulkan rebuilds its swapchain to change V-Sync, which must not wait for the first frame of play."""
    session = read("src/framework/Session.cpp")
    update = function_body(session, "void idSessionLocal::UpdateScreen( bool outOfSequence )")
    require(update, "SetLoadingScreenSwapIntervalBypass( insideExecuteMapChange && !loadingVSyncRestored );",
            "the loading screen's swap interval")
    restore = session.index("loadingVSyncRestored = pct >= 1.0f;")
    present = session.index("UpdateScreen();", restore)
    if not session.rfind("\t\tdo {", 0, restore) < present < session.index("} while ( pct < 1.0f );", restore):
        raise AssertionError("the full loading bar must be presented after V-Sync is restored, however full it was")


def test_input_is_read_after_the_waits() -> None:
    """The waits that precede input: the limiter, the GPU's, the driver's. Then the frame's clock starts."""
    frame = function_body(read("src/framework/Common.cpp"), "void idCommonLocal::Frame( void )")
    order = [frame.index(step) for step in ("openQ4_BeginPresentationFrame();", "Common_BeginLowLatencyFrame();", "Sys_GenerateEvents();")]
    if order != sorted(order):
        raise AssertionError("input must be read after every wait that can come before it")
    device = read("src/renderer/Vulkan/VulkanDevice.cpp")
    begin = function_body(device, "int VK_LowLatency_BeginFrame( ")
    if not 0 <= begin.find("VK_Device_WaitFrameSlotBeforeInput()") < begin.find("vkLatencySleepNV( "):
        raise AssertionError("the driver's low latency sleep must come after the wait for the GPU")
    wait = function_body(device, "static bool VK_Device_WaitFrameSlotBeforeInput( void )")
    require(wait, "!vkInputWaitOpen.load(", "the wait moves only while the GPU limits the frame rate")
    if not 0 <= wait.find('R_RenderThread_Sync( "input" );') < wait.find("vkWaitForFences( "):
        raise AssertionError("a render thread may still own the frame slots")
    require(function_body(read("src/renderer/Vulkan/vk_GuiExecutor.cpp"), "bool VK_GuiExecutor_BeginFrame("),
            "VK_Device_NoteFrameSlotWait(", "the wait where the frame is recorded")


def test_one_pacer_keeps_the_cap() -> None:
    """While Reflex keeps the frame cap the limiter does not wait too, and takes over once it does not."""
    device = read("src/renderer/Vulkan/VulkanDevice.cpp")
    apply = function_body(device, "static bool VK_LowLatency_ApplySleepMode( ")
    require(apply, "sleepMode.minimumIntervalUs = VK_LowLatency_WantedIntervalUs( clamped );", "the driver's frame cap")
    begin = function_body(device, "int VK_LowLatency_BeginFrame( ")
    kept = begin[begin.index("vkWaitSemaphores("):begin.index("LOW_LATENCY_CAP_KEPT")]
    for condition in ("waited == VK_SUCCESS", "presentationCap > 0",
                      "vkLowLatencyAppliedIntervalUs == VK_FrameCapIntervalMicroseconds( presentationCap )"):
        require(kept, condition, "when the driver's wait counts as the frame cap")
    common = read("src/framework/Common.cpp")
    throttle = function_body(common, "static void Common_ThrottlePresentationFrame( void )")
    # consumed every frame: a frame without the renderer's wait gets the limiter's back
    if not 0 <= throttle.find("commonRendererKeepsCap && cap == commonLastPresentationCap") \
            < throttle.find("commonRendererKeepsCap = false;") < throttle.find("if ( capKept ) {"):
        raise AssertionError("the limiter may stand back for one frame at a time only")
    hook = function_body(common, "static void Common_BeginLowLatencyFrame( void )")
    for snippet in ("commonPresentationFrameStartClock = Common_GetPresentationClockNow();",
                    "commonNextPresentationFrameClock = commonPresentationFrameStartClock"):
        require(hook, snippet, "a held frame starts when its wait ends")


def test_pipelines_of_earlier_launches_are_replayed() -> None:
    executor = read("src/renderer/Vulkan/vk_GuiExecutor.cpp")
    create = function_body(executor, "bool depthOnly, bool colorWriteOff, const vkPipelineTarget_t &target,\n"
                                     "\t\tbool enableDepthClamp = false,")
    # only a frame's own pipelines: a replayed one would otherwise keep itself in the list for ever
    require(create, "if ( !isWarmup && r_vkPipelineReplay.GetBool() ) {\n\t\tVK_Exec_NotePipelineRecipe(", "what is recorded")
    note = function_body(executor, "static void VK_Exec_NotePipelineRecipe(")
    replay = function_body(executor, "static VkPipeline VK_Exec_ReplayPipeline(")
    for flag in sorted(set(re.findall(r"\bVK_RECIPE_(?!MAX_)\w+", create + note))):
        require(replay, flag, "what a replayed pipeline is built from")
    # every field that tells one pipeline target from another
    header = executor[executor.index("typedef struct vkPipelineTarget_s {"):executor.index("} vkPipelineTarget_t;")]
    for field in re.findall(r"(\w+)\s*(?:\[[^\]]*\])?;", without_comments(header)):
        for body, context in ((note, "a recipe"), (replay, "a replayed pipeline")):
            require(body, f"target.{field}", context)
    device = read("src/renderer/Vulkan/VulkanDevice.cpp")
    if not 0 <= device.find("volkLoadDevice( vkCtx.device );") < device.find("VK_PipelineReplay_Attach(") \
            < device.find("vkCtx.depthClipNegativeOneToOne = depthClipControl;"):
        raise AssertionError("shaders and layouts created before the attach have no name")
    persist = function_body(device, "void VK_Device_PersistPipelineCache( const char *reason )")
    if not 0 <= persist.find("VK_PipelineReplay_Save(") < persist.find("pipelineCreationsSincePersist <= 0"):
        raise AssertionError("a background checkpoint clears the count, and the list would never be written")


def main() -> None:
    test_device_waits_name_their_reason()
    test_stalls_are_counted()
    test_checkpoint_writes_in_the_background()
    test_refused_reflex_rebuilds_once()
    test_vsync_returns_under_the_loading_screen()
    test_input_is_read_after_the_waits()
    test_one_pacer_keeps_the_cap()
    test_pipelines_of_earlier_launches_are_replayed()
    print("renderer_vulkan_frame_pacing: ok")


if __name__ == "__main__":
    main()
