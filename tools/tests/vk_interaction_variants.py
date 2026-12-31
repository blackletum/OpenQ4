#!/usr/bin/env python3
"""The Vulkan interaction shaders as the pipeline without specialization
constants runs them, and the contract between those constants and the renderer
(r_vkInteractionVariants).

as_uniforms() writes the variant macros of interaction_variant.glsl out as the
uniform tests they stand for, so the receiver contracts can go on reading the
lighting code itself.
"""

from __future__ import annotations

import re
from pathlib import Path


ROOT = Path(__file__).resolve().parents[2]
SHADERS = ROOT / "src/renderer/Vulkan/shaders"
VARIANT_SHADERS = ("interaction.frag", "interaction_shadow.frag", "interaction_shadow_point.frag")
DEFINE = re.compile(r"^#define (\w+)(?:\(([\w, ]+)\))? (.+)$", re.M)


def read(path: Path) -> str:
    return path.read_text(encoding="utf-8").replace("\r\n", "\n")


def _arguments(text: str, start: int) -> tuple[list[str], int]:
    depth, parts, begin = 0, [], start + 1
    for index in range(start, len(text)):
        if text[index] in "([":
            depth += 1
        elif text[index] in ")]":
            depth -= 1
            if depth == 0:
                return [*parts, text[begin:index].strip()], index + 1
        elif text[index] == "," and depth == 1:
            parts.append(text[begin:index].strip())
            begin = index + 1
    raise AssertionError("unbalanced variant macro")


def _expand(source: str, name: str, form) -> str:
    at = 0
    while match := re.search(rf"\b{name}\(", source[at:]):
        start = at + match.start()
        values, end = _arguments(source, start + len(name))
        text = form(*values)
        # keep the brackets where an operator or a list holds the test
        if source[:start].rstrip()[-1:] in "!&|" or source[end:].lstrip()[:2] in ("&&", "||", "? "):
            text = f"({text})"
        source = source[:start] + text + source[end:]
        at = start
    return source


def as_uniforms(source: str) -> str:
    source = source.replace("\r\n", "\n")
    # what a receiver defines from kShadowFilter for itself
    for name, parameters, body in DEFINE.findall(source):
        if "kShadowFilter" not in body:
            continue
        source = source.replace(f"#define {name}{f'({parameters})' if parameters else ''} {body}\n", "")
        if parameters:
            source = _expand(source, name, lambda kernel, uniforms: uniforms)
        elif body.startswith("(kShadowFilter != 0 ? "):
            source = re.sub(rf"\b{name}\b", body.rpartition(" : ")[2][:-1], source)
        else:
            source = re.sub(rf"\b{name}\b", body.rpartition(" || ")[2][:-1], source)
    union = re.search(r"^#define SHADOW_UNION INTER_HAS\(INTER_UNION, (.+)\)$\n", source, re.M)
    if union:
        source = source.replace(union[0], "").replace("SHADOW_UNION", union[1])
    source = _expand(source, "INTER_HAS", lambda feature, test: test)
    source = re.sub(r"\(true\) \? (.+) : -?1;", r"\1;", source)
    source = _expand(source, "INTER_MODE_ABOVE", lambda mode: f"pc.d.x > {mode}")
    return re.sub(r"\bINTER_NATIVE_PBR\b", "pc.d.x > 0.5", source)


def main() -> None:
    shared = read(SHADERS / "interaction_variant.glsl")
    header = read(ROOT / "src/renderer/Vulkan/VulkanInteractionVariant.h")
    glsl = {name: int(value) for name, value in re.findall(r"^#define INTER_(\w+)\s+(\d+)\b", shared, re.M)}
    cpp = {name: 1 << int(bit) for name, bit in
           re.findall(r"^static const int VK_INTER_FEATURE_(\w+)\s*= 1 << (\d+);", header, re.M)}
    if not glsl or glsl != cpp:
        raise AssertionError(f"the feature bits differ: {glsl} in GLSL, {cpp} in C++")
    bits = int(re.search(r"VK_INTER_FEATURE_BITS\s*= (\d+);", header)[1])
    if max(cpp.values()) != 1 << (bits - 1):
        raise AssertionError("VK_INTER_FEATURE_BITS does not end at the last feature")
    for name, constant in (("kInterMode", 1), ("kInterFeatures", 2), ("kShadowFilter", 3)):
        if not re.search(rf"layout\(constant_id = {constant}\) const int {name} = (?:0|-1);", shared):
            raise AssertionError(f"{name} must be constant {constant} and keep the uniforms' choice by default")
    executor = read(ROOT / "src/renderer/Vulkan/vk_GuiExecutor.cpp")
    for token in ("job.spec.values[ 1 ] = variant.nativePBR ? VK_INTER_MODE_NATIVE_PBR : VK_INTER_MODE_CLASSIC;",
                  "job.spec.values[ 2 ] = variant.features;", "job.spec.values[ 3 ] = variant.shadowFilter;"):
        if token not in executor:
            raise AssertionError(f"missing {token!r} in the variant job")
    interactions = read(ROOT / "src/renderer/Vulkan/vk_Interactions.cpp")
    for name in cpp:
        if f"VK_INTER_FEATURE_{name}" not in interactions:
            raise AssertionError(f"no draw ever asks for {name}: a variant would drop it")
    # A kernel's number does not say whether its disc turns, so that stays a test.
    rotation = "    if (shadow.filterParams.z < 0.5) {"
    # A raw test beside the macros would work, but only in the pipeline that
    # keeps everything; the driver could drop nothing for it.
    raw = re.compile(r"\bpc\.d\.x [<>]|fx\.(?:decalParams|sssParams|csParams0)\.x [<>]|inter\.localLightOrigin\.w >"
                     r"|inter\.flatDiffuseParams\.x [<>]|shadow\.momentAtlas\.x [<>]|shadow\.filterParams\.[yzw] [<>]")
    for name in VARIANT_SHADERS:
        source = read(SHADERS / name)
        if name == "interaction_shadow_point.frag":
            source = source.replace(rotation, "", 1)
        if "#define VK_INTERACTION_VARIANTS 1\n" not in source:
            raise AssertionError(f"{name} takes no variant constants")
        for number, line in enumerate(source.split("\n"), 1):
            if raw.search(line.partition("//")[0]) and not re.search(r"INTER_HAS\(|POINT_KERNEL\(|^ {12}&&", line):
                raise AssertionError(f"{name}:{number} tests a uniform a variant fixes: {line.strip()}")
    print("vk_interaction_variants: ok")


if __name__ == "__main__":
    main()
