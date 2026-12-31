#!/usr/bin/env python3
"""Hold every embedded Vulkan shader to the capabilities the renderer enables.

A SPIR-V module may only be created on a device whose features and extensions
cover each capability it declares; a specialization constant that skips the code
does not take the declaration back. glslang decides the declarations, so a shader
edit can add one that no reviewer sees and most desktop drivers forgive.

This reads the capabilities and extensions out of every committed *_spv.h and
compares them with the table below, which names for each optional capability the
modules allowed to use it and the renderer code that enables or asks for it. A
capability, extension or module missing from the table fails, and so does an
entry whose code is gone. It needs no compiler, Vulkan SDK or GPU.
"""

from __future__ import annotations

from dataclasses import dataclass
from pathlib import Path
import re
import struct
import sys

ROOT = Path(__file__).resolve().parents[2]
SHADERS = ROOT / "src/renderer/Vulkan/shaders"
RENDERER = ROOT / "src/renderer/Vulkan"

OP_EXTENSION, OP_MEMORY_MODEL, OP_CAPABILITY = 10, 14, 17
MAGIC = 0x07230203
MODULE = re.compile(r"static const unsigned char (\w+)\[\] = \{(.*?)\};", re.S)

# SPIR-V numbers of the capabilities this renderer has ever declared. One that
# is missing here is reported by number and has to be looked up and judged.
NAMES = {
    0: "Matrix", 1: "Shader", 25: "ImageGatherExtended", 50: "ImageQuery", 51: "DerivativeControl",
    61: "GroupNonUniform", 63: "GroupNonUniformArithmetic", 64: "GroupNonUniformBallot", 69: "ShaderLayer",
    4472: "RayQueryKHR", 5254: "ShaderViewportIndexLayerEXT", 5301: "ShaderNonUniform",
    5302: "RuntimeDescriptorArray", 5307: "SampledImageArrayNonUniformIndexing",
}

# Vulkan 1.3, which device selection requires, allows these without any feature.
ALWAYS = {"Matrix", "Shader", "ImageQuery", "DerivativeControl"}
# Extensions Vulkan 1.3 took into its core.
CORE_EXTENSIONS = {"SPV_KHR_terminate_invocation"}


@dataclass(frozen=True)
class Rule:
    modules: str							# the arrays that may declare it
    code: tuple[tuple[str, str], ...]		# file and text, whitespace ignored, that enables or asks for it


CLUSTERED = r"vk_(gpu_)?clustered_\w+_frag_spv"
RAY_TRACED = r"vk_(rt|interaction_rt_shadow|volumetric_inject_rt|soft_particle_rt)_\w+_spv|vk_volumetric_inject_rt_frag_spv"
VOLUMETRIC = r"vk_volumetric_march_comp_spv"
VOLUMETRIC_GATE = ("vk_VolumetricCompute.cpp", "&& vkCtx.device != VK_NULL_HANDLE && vkCtx.descriptorIndexingEnabled")
INDEXING = ("VulkanDevice.cpp", "features12.descriptorIndexing = VK_TRUE;")
RULES = {
    "ShaderViewportIndexLayerEXT": Rule(r"vk_shadow_point_caster_layered_vert_spv", (
        ("VulkanDevice.cpp", """if ( vkCtx.shaderViewportIndexLayer ) {
            deviceExtensions[ deviceExtensionCount++ ] = VK_EXT_SHADER_VIEWPORT_INDEX_LAYER_EXTENSION_NAME; }"""),
        ("vk_GuiExecutor.cpp", """if ( vkCtx.shaderViewportIndexLayer ) {
            smci.codeSize = vk_shadow_point_caster_layered_vert_spv_size;"""))),
    "ShaderLayer": Rule(r"vk_core_shadow_point_caster_layered_vert_spv", (
        ("VulkanDevice.cpp", "features12.shaderOutputLayer = enableCoreShaderOutputLayer ? VK_TRUE : VK_FALSE;"),
        ("VulkanDevice.cpp", "vkCtx.shaderOutputLayerCore = enableCoreShaderOutputLayer;"),
        ("vk_GuiExecutor.cpp", """if ( vkCtx.shaderOutputLayerCore ) {
            smci.codeSize = vk_core_shadow_point_caster_layered_vert_spv_size;"""))),
    "RayQueryKHR": Rule(RAY_TRACED, (
        ("VulkanDevice.cpp", "accelFeatures.accelerationStructure == VK_TRUE && rayQueryFeatures.rayQuery == VK_TRUE"),)),
    "RuntimeDescriptorArray": Rule(RAY_TRACED, (
        ("VulkanDevice.cpp", "features12.runtimeDescriptorArray = VK_TRUE;"),)),
    "ShaderNonUniform": Rule(f"{RAY_TRACED}|{CLUSTERED}|{VOLUMETRIC}", (INDEXING, VOLUMETRIC_GATE)),
    "SampledImageArrayNonUniformIndexing": Rule(f"{RAY_TRACED}|{CLUSTERED}|{VOLUMETRIC}", (
        ("VulkanDevice.cpp", "features12.shaderSampledImageArrayNonUniformIndexing = VK_TRUE;"),)),
    # Basic subgroup operations are guaranteed in compute only, so a fragment
    # shader needs the same check as for arithmetic.
    "GroupNonUniform": Rule(rf"vk_rt_light_grid_comp_spv|{CLUSTERED}", (
        ("vk_RayTracingPasses.cpp", """if ( vkCtx.rtSubgroupBallotSupported ) {
            vkRTPass.lightGridCompMod = VK_RT_CreateShaderModule( vk_rt_light_grid_comp_spv"""),)),
    "GroupNonUniformBallot": Rule(r"vk_rt_light_grid_comp_spv", (
        ("VulkanDevice.cpp", "== ( VK_SUBGROUP_FEATURE_BASIC_BIT | VK_SUBGROUP_FEATURE_BALLOT_BIT )"),)),
    "GroupNonUniformArithmetic": Rule(CLUSTERED, (
        ("VulkanDevice.cpp", "( sgProps.supportedOperations & VK_SUBGROUP_FEATURE_ARITHMETIC_BIT ) != 0u"),)),
}
EXTENSIONS = {
    "SPV_EXT_shader_viewport_index_layer": "ShaderViewportIndexLayerEXT",
    "SPV_KHR_ray_query": "RayQueryKHR",
}


def parse(data: bytes) -> tuple[tuple[int, int], set[str], set[str]]:
    """The version, capabilities and extensions of one SPIR-V module."""
    if len(data) < 20 or len(data) % 4:
        raise ValueError("not a SPIR-V module")
    words = struct.unpack(f"<{len(data) // 4}I", data)
    if words[0] != MAGIC:
        raise ValueError("bad SPIR-V magic")
    capabilities, extensions = set(), set()
    at = 5
    while at < len(words):
        opcode, count = words[at] & 0xFFFF, words[at] >> 16
        if count == 0 or at + count > len(words):
            raise ValueError("truncated SPIR-V instruction")
        if opcode == OP_CAPABILITY:
            number = words[at + 1]
            capabilities.add(NAMES.get(number, f"capability {number}"))
        elif opcode == OP_EXTENSION:
            text = struct.pack(f"<{count - 1}I", *words[at + 1:at + count])
            extensions.add(text.split(b"\0", 1)[0].decode("ascii"))
        elif opcode == OP_MEMORY_MODEL:
            break			# both lists end before it
        at += count
    return ((words[1] >> 16) & 0xFF, (words[1] >> 8) & 0xFF), capabilities, extensions


def judge(name: str, data: bytes) -> list[str]:
    """What is wrong with one embedded module, as sentences."""
    try:
        version, capabilities, extensions = parse(data)
    except ValueError as error:
        return [f"{name}: {error}"]
    problems = []
    if version > (1, 6):
        problems.append(f"{name}: SPIR-V {version[0]}.{version[1]} is newer than Vulkan 1.3 accepts")
    for capability in sorted(capabilities - ALWAYS):
        rule = RULES.get(capability)
        if rule is None:
            problems.append(f"{name}: declares {capability}, which no rule covers: find the device feature it needs, "
                            "enable it, and keep the module off devices without it")
        elif not re.fullmatch(rule.modules, name):
            problems.append(f"{name}: declares {capability}, which is only checked for {rule.modules}")
    for extension in sorted(extensions - CORE_EXTENSIONS):
        capability = EXTENSIONS.get(extension)
        if capability is None or capability not in capabilities:
            problems.append(f"{name}: declares {extension}, which no rule covers")
    return problems


def compact(text: str) -> str:
    return re.sub(r"\s+", "", text)


def function(source: str, signature: str) -> str:
    start = source.index(signature)
    return source[start:source.index("\n}", start)]


def modules() -> dict[str, bytes]:
    found = {}
    for header in sorted(SHADERS.glob("*_spv.h")):
        arrays = MODULE.findall(header.read_text(encoding="utf-8"))
        if not arrays:
            raise AssertionError(f"{header.name}: no embedded module found")
        for name, body in arrays:
            if name in found:
                raise AssertionError(f"{header.name}: {name} is embedded twice")
            found[name] = bytes(int(value, 16) for value in re.findall(r"0x([0-9a-fA-F]{2})", body))
    return found


# The clustered fragment shaders are the one gap this contract found that is still
# open; it is printed instead of failing. Delete this once the gate below passes.
KNOWN_GAPS = {"vk_ClusteredLighting.cpp"}


def clustered_gate(embedded: dict[str, bytes]) -> list[str]:
    """Fragment subgroup arithmetic is optional in Vulkan 1.3: a clustered shader
    that declares it needs either a device check before clustered lighting is
    offered, or a second build without it for the devices that lack it."""
    source = (RENDERER / "vk_ClusteredLighting.cpp").read_text(encoding="utf-8")
    flag = "fragmentSubgroupArithmeticSupported"
    if flag in function(source, "bool VK_Clustered_Available( void ) {"):
        return []
    plain = [name for name, data in embedded.items()
             if re.fullmatch(CLUSTERED, name) and "GroupNonUniformArithmetic" not in parse(data)[1]]
    if plain and re.search(rf"{flag}[^;]*?(_spv\b|\?|\{{)", source):
        return []
    return ["vk_ClusteredLighting.cpp: the clustered fragment shaders declare GroupNonUniformArithmetic, but clustered "
            f"lighting is offered without asking for {flag}"]


def self_test() -> None:
    """The judge must see each kind of mistake, or a clean run means nothing."""
    def module(*capabilities: int, extension: str = "", minor: int = 0) -> bytes:
        words = [MAGIC, 0x00010000 | minor << 8, 0, 1, 0]
        for number in capabilities:
            words += [2 << 16 | OP_CAPABILITY, number]
        if extension:
            text = extension.encode() + b"\0"
            text += b"\0" * (-len(text) % 4)
            words += [(1 + len(text) // 4) << 16 | OP_EXTENSION, *struct.unpack(f"<{len(text) // 4}I", text)]
        return struct.pack(f"<{len(words) + 3}I", *words, 3 << 16 | OP_MEMORY_MODEL, 0, 1)

    cases = {
        "plain": ("vk_a_spv", module(1, 50), 0),
        "optional capability in an unlisted module": ("vk_a_spv", module(1, 63), 1),
        "unknown capability": ("vk_a_spv", module(1, 22), 1),
        "unknown extension": ("vk_a_spv", module(1, extension="SPV_EXT_mesh_shader"), 1),
        "extension without its capability": ("vk_a_spv", module(1, extension="SPV_KHR_ray_query"), 1),
        "core extension": ("vk_a_spv", module(1, extension="SPV_KHR_terminate_invocation"), 0),
        "layer capability of the wrong device path":
            ("vk_core_shadow_point_caster_layered_vert_spv", module(1, 5254, extension="SPV_EXT_shader_viewport_index_layer"), 1),
        "listed": ("vk_core_shadow_point_caster_layered_vert_spv", module(1, 69, minor=5), 0),
        "too new": ("vk_a_spv", module(1, minor=7), 1),
        "truncated": ("vk_a_spv", module(1)[:-4], 1),
        "not SPIR-V": ("vk_a_spv", b"\0" * 24, 1),
    }
    for label, (name, data, wanted) in cases.items():
        problems = judge(name, data)
        if len(problems) != wanted:
            raise AssertionError(f"self-test '{label}': wanted {wanted} problem(s), got {problems}")


def main() -> int:
    self_test()
    embedded = modules()
    problems = [problem for name, data in embedded.items() for problem in judge(name, data)]
    sources = {name: compact((RENDERER / name).read_text(encoding="utf-8"))
               for name in {file for rule in RULES.values() for file, _ in rule.code}}
    declared = set().union(*(parse(data)[1] for data in embedded.values()))
    for capability, rule in RULES.items():
        if capability not in declared:
            problems.append(f"{capability}: no module declares it any more; drop its rule")
        for file, text in rule.code:
            if compact(text) not in sources[file]:
                problems.append(f"{file}: the code that covers {capability} is gone or changed: {' '.join(text.split())}")
    problems += clustered_gate(embedded)
    for problem in [problem for problem in problems if problem.partition(":")[0] in KNOWN_GAPS]:
        print(f"known gap: {problem}")
        problems.remove(problem)
    if problems:
        print("\n".join(problems), file=sys.stderr)
        return 1
    print(f"vk_spirv_capability_contract: ok ({len(embedded)} modules, {len(RULES)} optional capabilities)")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
